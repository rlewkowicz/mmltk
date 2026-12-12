#include "performance_audit.h"
#include "src/backend/media/live/live_measurement.h"
#include "src/test_support/sample_quantiles.h"
#include "src/common/io/scoped_fd.h"
#include "src/common/system/time_utils.h"
#include "src/frameworks/process/subprocess_utils.h"
#include <chrono>
#include <charconv>
#include <cerrno>
#include <cmath>
#include <memory>
#include <cstdlib>
#include <array>
#include <algorithm>
#include <sstream>
#include <vector>
#include <string>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include "src/backend/media/capture/video_device_inventory.h"
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <sys/mman.h>
#include <unistd.h>
namespace mmltk::acceptance::wayland {
namespace {
template<class T> std::optional<T> integer(std::string_view text) {
 T value{};
 if (text.empty()) return {};
 const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
 if (error != std::errc{} || end != text.data() + text.size()) return {};
 return value;
}
std::uint64_t cgroup_cpu_us() {
 std::ifstream input("/sys/fs/cgroup/cpu.stat");
 std::string key;
 std::uint64_t value{};
 while (input >> key >> value) if (key == "usage_usec") return value;
 return 0;
}
}
nlohmann::json PerformanceAudit::source_extent(std::string_view label, bool screen) {
 const std::string_view prefix = screen ? "Screen · " : "Capture resolution · ";
 constexpr std::string_view times = " × ";
 if (!label.starts_with(prefix)) return nullptr;
 label.remove_prefix(prefix.size());
 const auto split = label.find(times);
 if (split == label.npos) return nullptr;
 const auto w = integer<std::uint32_t>(label.substr(0, split)), h = integer<std::uint32_t>(label.substr(split + times.size()));
 if (!w || !h || !*w || !*h) return nullptr;
 return {*w, *h};
}
nlohmann::json PerformanceAudit::observed_crop(const nlohmann::json& editor) {
 const auto& extent = editor.at("source_extent"), &image = editor.at("image_bounds"), &selection = editor.at("selection_bounds");
 if (extent.size() != 2 || image.size() != 4 || selection.size() != 4 || editor.at("regions") != nlohmann::json::array({"live.crop.select.0"})) return nullptr;
 std::array<std::int64_t, 4> crop{};
 const auto& fields = editor.at("fields");
 for (unsigned axis = 0; axis < 2; ++axis) {
  const auto size = integer<std::uint32_t>(fields.value(axis ? "height" : "width", std::string{}));
  const auto offset = integer<std::int32_t>(fields.value(axis ? "y" : "x", std::string{}));
  const auto source = extent.at(axis).get<std::uint32_t>();
  if (!size || !*size || *size > source || !offset) return nullptr;
  const auto room = source - *size;
  const auto origin = std::int64_t(room / 2) + *offset;
  if (origin < 0 || origin > room) return nullptr;
  const auto scale = image.at(axis + 2).get<double>() / source;
  if (scale <= 0 || std::abs(selection.at(axis).get<double>() - (image.at(axis).get<double>() + origin * scale)) > 0.05 ||
      std::abs(selection.at(axis + 2).get<double>() - *size * scale) > 0.05) return nullptr;
  crop[axis] = origin;
  crop[axis + 2] = *size;
 }
 return crop;
}
CanvasSubmission CanvasSubmission::from_words(const nlohmann::json& words) {
 if (!words.is_array() || words.size() != 7) return {};
 for (const auto& word : words) if (!word.is_number_integer() || word < 0 || word > UINT32_MAX) return {};
 const auto pair = [&](unsigned i){return (words.at(i).get<std::uint64_t>() << 32) | words.at(i + 1).get<std::uint32_t>();};
 const CanvasSubmission mark{pair(0),pair(2),pair(4)};
 return mark.peer && mark.session && mark.revision ? mark : CanvasSubmission{};
}
bool PerformanceAudit::advancing_analysis(const nlohmann::json& previous, const nlohmann::json& current) {
 const auto analyzed = [](const nlohmann::json& state) {
  return state.at("model") == "Model ready" && state.at("running") == true && state.at("editing") == false &&
         state.at("processing") == true && state.at("hold_drawn_enabled") == true && state.at("submissions").at("capture_changed") == false &&
         state.at("initial_decision_fps").is_number() && state.at("initial_decision_fps").get<double>() > 0 &&
         state.at("producer_ready_fps").is_number() && state.at("producer_ready_fps").get<double>() > 0;
 };
 if (!analyzed(previous) || !analyzed(current) || previous.at("source_extent").is_null() || previous.at("source_extent") != current.at("source_extent")) return false;
 const auto a = CanvasSubmission::from_words(previous.at("submissions").at("last")), b = CanvasSubmission::from_words(current.at("submissions").at("last"));
 return a.same_capture(b) && b.revision > a.revision;
}
bool PerformanceAudit::held_selection(const nlohmann::json& state, CanvasSubmission capture) {
 const auto& marks = state.at("submissions");
 const auto first = CanvasSubmission::from_words(marks.at("first")), last = CanvasSubmission::from_words(marks.at("last"));
 return state.at("running") == true && state.at("processing") == true && state.at("held") == true && state.at("resume_enabled") == true &&
        state.at("waiting_for_held_draw") == false && first.same_capture(capture) && first.same_capture(last) &&
        marks.at("before_layout") != 0 && marks.at("after_layout") != 0 && marks.at("capture_changed") == false &&
        marks.at("revision_changed") == false && first.revision == last.revision;
}
void PerformanceAudit::finish_workspace_encoder(nlohmann::json& observation, double expected_scale, std::optional<CanvasSubmission> held) {
 bool observed = false, separate = false;
 bool complete = observation.at("device_pixel_ratio") == expected_scale && !observation.contains("instrumentation_error");
 for (auto& frame : observation.at("frames")) {
  const auto& passes = frame.at("pass_records");
  const auto& submission = frame.at("submission");
  const auto& texture = frame.at("canvas_texture_at_submit");
  const bool observed_submit = submission.is_number_integer() && submission > 0 && texture.is_number_integer() && texture > 0;
  unsigned image_passes = 0, image_draws = 0, inline_draws = 0, canvas_draws = 0;
  bool separate_on_canvas = false;
  for (const auto& pass : passes) {
   const bool dedicated = pass.at("label") == "mmltk presentation pass", inline_pass = pass.at("label") == "iced_wgpu render pass";
   const auto draws = pass.at("image_draws").get<unsigned>();
   image_passes += dedicated;
   image_draws += draws;
   if (inline_pass) inline_draws += draws;
   const auto& target = pass.at("canvas_target");
   if (!observed_submit || target.is_null() || target.at("texture") != texture || !target.at("view").is_number_integer() || target.at("view") <= 0) continue;
   canvas_draws += draws;
   separate_on_canvas |= dedicated || (draws && !inline_pass);
  }
  frame.update({{"passes", passes.size()}, {"image_passes", image_passes}, {"image_draws", image_draws}, {"inline_draws", inline_draws},
                {"canvas_image_draws", canvas_draws}});
  if (!canvas_draws) continue;
  observed = true;
  separate |= separate_on_canvas;
  complete &= frame.at("encode_ms").is_number() && frame.at("encode_ms").get<double>() >= 0;
  if (held) {
   const auto mark = CanvasSubmission::from_words(frame.at("canvas_mark"));
   complete &= mark.same_capture(*held) && mark.revision == held->revision;
  }
 }
 // Null means the required canvas submission or held identity was unobserved.
 observation["all_canvas_draws_inline"] = observed && complete ? nlohmann::json(!separate) : nlohmann::json(nullptr);
}
std::optional<WorkloadIssue> PerformanceAudit::window_issue(std::string_view stage, const nlohmann::json& browser, CanvasSubmission capture) {
 if (!browser.is_object() || browser.contains("instrumentation_error")) return WorkloadIssue{"inspection_failure","Could not observe the scheduled browser interval"};
 if (stage == "static" || stage == "analysis-control") return {};
 if (!browser.at("workspace_marks").is_number()) return WorkloadIssue{"inspection_failure","Instrumented window has no submission observation"};
 const auto first = CanvasSubmission::from_words(browser.at("first_workspace_mark")), last = CanvasSubmission::from_words(browser.at("last_workspace_mark"));
 if (browser.at("capture_session_changed") == true || (first.revision && !first.same_capture(capture)) || (last.revision && !last.same_capture(capture)))
  return WorkloadIssue{"capture_loss","Submission peer or capture session replaced during the measured window"};
 if (browser.at("marks_before_window_start") == 0 || browser.at("marks_after_window_end") == 0)
  return WorkloadIssue{"endpoint_missing","No workspace submission at a measurement boundary"};
 if (!first.revision || !last.revision) return WorkloadIssue{"inspection_failure","Invalid workspace submission identity at a measured boundary"};
 if (stage == "analysis" && (browser.at("active_workspace_advances") == 0 || last.revision <= first.revision))
  return WorkloadIssue{"endpoint_missing","Canvas product revision did not advance during active analysis"};
 if (stage == "held" && first.revision != capture.revision) return WorkloadIssue{"endpoint_missing","Held window did not retain the admitted selection"};
 return {};
}
nlohmann::json PerformanceAudit::display_evidence(const nlohmann::json& native, const nlohmann::json& clock) {
 if (!native.is_object()) return nullptr;
 const auto& loss = native.at("overlapping_loss_reports"), &invalid = native.at("invalid_display_clocks");
 nlohmann::json result{{"clock",clock},{"overlapping_loss_reports",loss},{"invalid_display_clocks",invalid},{"coverage_complete",loss == 0 && invalid == 0},
                       {"first_visible_source_count",nullptr},{"first_visible_source_overflow",nullptr},{"analyzed_product_receipts",nullptr},{"observed",false}};
 if (clock != "confirmed" && clock != "estimated") return result;
 const bool estimated = clock == "estimated";
 const auto& first = native.at(estimated ? "estimated_source_timestamp_to_visible_commit" : "source_timestamp_to_visible_commit");
 const auto& analyzed = native.at(estimated ? "estimated_analyzed_products" : "presented_analyzed_products");
 result.update({{"first_visible_source_count",first.at("count")},{"first_visible_source_overflow",first.at("overflow")},
                {"analyzed_product_receipts",analyzed},{"observed",first.at("count").get<unsigned>() != 0 && !first.at("overflow").get<bool>() && analyzed.get<unsigned>() != 0}});
 return result;
}
nlohmann::json PerformanceAudit::camera_mode(const char* path) {
 nlohmann::json result{{"path",path},{"rate",nullptr}};
 const auto missing = [&](const char* operation) {
  const auto error = errno;
  result["unavailable"] = std::string(operation) + ": " + std::generic_category().message(error);
  return result;
 };
 common::io::ScopedFd fd{::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
 if (fd.get() < 0) return missing("open active camera");
 const auto facts = backend::media::capture::inspect_video_device(fd.get(),path,{});
 result["usb_path"] = facts.link.usb_path;
 result["usb_mbps"] = facts.link.speed_mbps ? nlohmann::json(*facts.link.speed_mbps) : nlohmann::json(nullptr);
 v4l2_format format{};
 format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
 if (::ioctl(fd.get(),VIDIOC_G_FMT,&format)) return missing("VIDIOC_G_FMT");
 const auto& pix = format.fmt.pix;
 result.update({{"format",pix.pixelformat},{"width",pix.width},{"height",pix.height},{"stride",pix.bytesperline},{"colorspace",pix.colorspace},
                {"quantization",pix.quantization},{"ycbcr_enc",pix.ycbcr_enc},{"xfer_func",pix.xfer_func}});
 v4l2_streamparm rate{};
 rate.type = format.type;
 if (::ioctl(fd.get(),VIDIOC_G_PARM,&rate)) return missing("VIDIOC_G_PARM");
 const auto& interval = rate.parm.capture.timeperframe;
 if (interval.numerator && interval.denominator) result["rate"] = {interval.denominator,interval.numerator};
 return result;
}
nlohmann::json PerformanceAudit::platform(int host_pid) {
 namespace fs = std::filesystem;
 auto line = [](const fs::path& path) -> nlohmann::json {
  std::ifstream file(path);
  std::string text;
  return std::getline(file, text) ? nlohmann::json(text) : nlohmann::json(nullptr);
 };
 const fs::path cpus = "/sys/devices/system/cpu", cgroup = "/sys/fs/cgroup";
 auto command = [](std::string program, std::vector<std::string> arguments) -> nlohmann::json {
  namespace child = frameworks::process;
  const child::ArgvBuffer args{arguments};
  char* const* argv = args.data();
  try {
   const auto receipt = child::run_captured_child_process("Performance conditions", program, [&](int output, int setup) {
    child::prepare_captured_output_child(output, setup);
    ::execvp(argv[0], argv);
    child::fail_child_setup(setup, child::ChildSetupStage::Exec);
   }, {}, std::chrono::seconds(5), -1, false, 256*1024);
   if (receipt.status || receipt.setup_failure) return {{"unavailable",receipt.output},{"exit",receipt.status}};
   return {{"rows", receipt.output}};
  } catch (const child::CapturedChildAborted& error) { return {{"unavailable",error.what()}}; }
 };
 const auto gpu = [&](const std::string& fields) {
  auto result=command("nvidia-smi",{"nvidia-smi","--query-gpu="+fields,"--format=csv,noheader,nounits"});
  result["columns"]=fields;
  return result;
 };
 const auto display=command("wayland-info",{"wayland-info"});
 nlohmann::json outputs=nlohmann::json::array();
 if (display.contains("rows")) {
  std::istringstream lines(display.at("rows").get<std::string>());
  std::string line, name, mode;
  bool output=false;
  while (std::getline(lines,line)) {
   if (line.starts_with("interface:")) {output=line.starts_with("interface: 'wl_output'"); name.clear(); mode.clear();}
   if (!output) continue;
   auto start=line.find_first_not_of(" \t"); if(start==std::string::npos) continue;
   const auto field=line.substr(start);
   if (field.starts_with("name: ")) name=field.substr(6);
   if (field.starts_with("width: ")) mode=field;
   if (field.starts_with("flags:") && field.find("current")!=std::string::npos && !mode.empty()) outputs.push_back({{"name",name},{"current_mode",mode}});
  }
 }
 nlohmann::json policy = {{"wayland_current_outputs",outputs},{"kernel",line("/proc/sys/kernel/osrelease")},{"preempt_rt",line("/sys/kernel/realtime")},{"isolated",line(cpus / "isolated")},
  {"rt_runtime_us",line("/proc/sys/kernel/sched_rt_runtime_us")},{"rt_period_us",line("/proc/sys/kernel/sched_rt_period_us")},
  {"cpuset_effective",line(cgroup / "cpuset.cpus.effective")},{"cpuset_partition",line(cgroup / "cpuset.cpus.partition")},
  {"p_core_mask",line("/sys/bus/event_source/devices/cpu_core/cpus")},{"gpu",gpu("uuid,driver_version,power.limit,clocks.max.graphics,clocks.max.memory")}};
 if (const char* camera = std::getenv("MMLTK_LIVE_CAMERA_PATH"); camera && *camera) policy["camera"] = camera_mode(camera);
 for (const auto& entry : fs::directory_iterator(cpus)) {
  const auto id = entry.path().filename().string();
  if (!id.starts_with("cpu") || id.size() < 4 || id.find_first_not_of("0123456789", 3) != std::string::npos) continue;
  policy["cpus"][id] = {{"core",line(entry.path() / "topology/core_id")},{"package",line(entry.path() / "topology/physical_package_id")},
                      {"siblings",line(entry.path() / "topology/thread_siblings_list")},{"governor",line(entry.path() / "cpufreq/scaling_governor")}};
 }
 nlohmann::json workers = nlohmann::json::array();
 const auto threads = fs::path("/proc") / std::to_string(host_pid) / "task";
 for (const auto& entry : fs::directory_iterator(threads)) {
  std::ifstream stat(entry.path() / "stat");
  std::string value;
  if (!std::getline(stat, value)) continue;
  const auto end = value.rfind(')'), begin = value.find('(');
  if (end == std::string::npos || begin == std::string::npos || begin >= end) continue;
  std::istringstream columns(value.substr(end + 1));
  std::array<std::string, 39> fields{};
  for (auto& field : fields) columns >> field;
  if (!columns) continue;
  std::ifstream status(entry.path() / "status");
  std::string mask;
  while (std::getline(status, mask) && !mask.starts_with("Cpus_allowed_list:")) {}
  workers.push_back({{"tid",entry.path().filename().string()},{"name",value.substr(begin + 1, end - begin - 1)},{"cpus_allowed",mask},
   {"start_ticks",fields[19]}, {"user_ticks",fields[11]},{"system_ticks",fields[12]},{"last_cpu",fields[36]},{"rt_priority",fields[37]},{"policy",fields[38]}});
 }
 return {{"clock_policy",std::move(policy)},{"threads",std::move(workers)},{"ticks_per_second",::sysconf(_SC_CLK_TCK)},
  {"observed_ns",common::system::steady_clock_now_ns()},{"gpu_conditions",gpu("uuid,pstate,clocks.current.graphics,clocks.current.memory,temperature.gpu,power.draw")}};
}
nlohmann::json PerformanceAudit::common(const nlohmann::json& before, const nlohmann::json& after) {
 // These labels and rounded values are the external product interface in both immutable packages.
 auto number = [](const nlohmann::json& card,const char* label,std::string_view unit) -> nlohmann::json {
  const auto it=card.at("rows").find(label);
  if (it==card.at("rows").end() || !it->is_string()) return nullptr;
  auto value=it->get<std::string>();
  if (value.starts_with("≈ ")) value.erase(0,std::string("≈ ").size());
  if (value=="—") return nullptr;
  if (!value.ends_with(unit)) throw std::runtime_error(std::string("Invalid timing-card unit in ")+label+": "+value);
  value.resize(value.size()-unit.size());
  double parsed{};
  auto [end,error]=std::from_chars(value.data(),value.data()+value.size(),parsed);
  if (error!=std::errc{} || end!=value.data()+value.size() || !std::isfinite(parsed)) throw std::runtime_error(std::string("Invalid timing-card number in ")+label+": "+value);
  return parsed;
 };
 nlohmann::json result={{"card_observed_before_ns",before.at("observed_ns")},{"card_observed_after_ns",after.at("observed_ns")},
  {"last_frame_window",after.at("last_frame_window")},{"two_second_window_ns",2'000'000'000ULL},
  {"counter_coverage","difference of displayed Start counters at boundary reads; active detailed snapshot refreshes each two seconds"},
  {"age_coverage","display and delivery interval are rounded means of the last reported two-second interval; rolling rates and Capture → GPU describe the last frame window"}};
 auto& values=result["values"]=nlohmann::json::object();
 values["capture_to_gpu_rolling_ms"]=number(after,"Capture → GPU"," ms");
 values["capture_rolling_fps"]=number(after,"Capture"," FPS");
 values["initial_decision_rolling_fps"]=number(after,"Initial decision"," FPS");
 values["product_rolling_fps"]=number(after,"Producer ready"," FPS");
 values["source_to_product_rolling_ms"]=number(after,"Source → producer ready"," ms");
 values["arrival_interval_2s_ms"]=number(after,"Time between frames"," ms");
 values["product_to_display_2s_ms"]=number(after,"Time to screen"," ms");
 const auto budget=number(after,"Frame budget post display"," ms");
 const auto& interval=values.at("arrival_interval_2s_ms");
 values["arrival_to_display_2s_ms"]=interval.is_number() && budget.is_number() ? nlohmann::json(interval.get<double>()-budget.get<double>()) : nlohmann::json(nullptr);
 const auto& rows=after.at("rows");
 result["display_clock"]=values.at("arrival_to_display_2s_ms").is_number() ? (rows.at("Frame budget post display").get<std::string>().starts_with("≈") ? "estimated":"confirmed") : "unavailable";
 for (const auto& [label,key] : {std::pair{"Capture drops","capture_drops"},{"GPU drops","gpu_drops"},{"Model drops","model_drops"},{"Consumer drops","consumer_drops"}}) {
  const auto old=number(before,label,""), current=number(after,label,"");
  values[key]=old.is_number() && current.is_number() && current.get<double>() >= old.get<double>() ? nlohmann::json(current.get<double>()-old.get<double>()) : nlohmann::json(nullptr);
 }
 return result;
}
PerformanceAudit::PerformanceAudit(const std::filesystem::path& path) {
 common::io::ScopedFd file{::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600)};
 if (file.get() < 0 || ::ftruncate(file.get(), sizeof(Measurement))) throw std::runtime_error("Cannot create Live measurement file");
 void* data = ::mmap(nullptr, sizeof(Measurement), PROT_READ | PROT_WRITE, MAP_SHARED, file.get(), 0);
 if (data == MAP_FAILED) throw std::runtime_error("Cannot map Live measurement file");
 shared_ = std::construct_at(static_cast<Measurement*>(data));
}
PerformanceAudit::~PerformanceAudit() { ::munmap(shared_, sizeof(Measurement)); }
bool PerformanceAudit::attached() const { return shared_->attached.load(std::memory_order_acquire); }
void PerformanceAudit::arm(std::string_view label, bool instrumented, std::uint64_t begin_ns, std::uint64_t end_ns) {
 if (index_ >= shared_->windows.size()) throw std::logic_error("Live measurement window limit exceeded");
 windows_.push_back({{"stage", label}, {"instrumented", instrumented}});
 auto& window = shared_->windows[index_++];
 window.begin_ns = begin_ns;
 if (begin_ns >= end_ns || common::system::steady_clock_now_ns() >= begin_ns) throw std::runtime_error("Native fixture missed sampling interval");
 window.end_ns = end_ns;
 window.instrumented = instrumented;
 shared_->published.store(index_, std::memory_order_release);
 if (instrumented) shared_->selected.store(index_, std::memory_order_release);
}
void PerformanceAudit::begin_observation() {
 cpu_before_ = cgroup_cpu_us();
 fixture_begin_ns_ = common::system::steady_clock_now_ns();
}
void PerformanceAudit::end(std::optional<std::uint64_t> produced, std::optional<std::uint64_t> allocations, std::optional<std::uint64_t> ticks, std::optional<std::uint64_t> missed) {
 auto& window = shared_->windows.at(index_ - 1);
 const auto end = common::system::steady_clock_now_ns();

 shared_->selected.store(0, std::memory_order_release);
 const auto cpu = cgroup_cpu_us();
 windows_.back().update({{"begin_ns", window.begin_ns}, {"end_ns", window.end_ns}, {"fixture_read_begin_ns",fixture_begin_ns_}, {"fixture_read_end_ns", end}, {"wall_ns", end - fixture_begin_ns_}, {"native_interval_ns",window.end_ns-window.begin_ns},
  {"producer_fps", produced ? nlohmann::json(double(*produced) * 1e9 / double(end - fixture_begin_ns_)) : nlohmann::json(nullptr)}, {"fixture_cgroup_cpu_cores", cpu_before_ && cpu >= cpu_before_ ? nlohmann::json(double(cpu-cpu_before_)*1000/double(end-fixture_begin_ns_)) : nlohmann::json(nullptr)},
  {"fixture_cgroup_cpu_us", cpu_before_ && cpu >= cpu_before_ ? nlohmann::json(cpu - cpu_before_) : nlohmann::json(nullptr)},
  {"source_ticks", ticks ? nlohmann::json(*ticks) : nlohmann::json(nullptr)}, {"missed_source_ticks", missed ? nlohmann::json(*missed) : nlohmann::json(nullptr)},
  {"served_source_ticks", ticks && missed && *missed <= *ticks ? nlohmann::json(*ticks - *missed) : nlohmann::json(nullptr)},
  {"source_tick_scope", "closed scheduling intervals; the current in-progress interval is excluded"},
  {"producer_frames", produced ? nlohmann::json(*produced) : nlohmann::json(nullptr)}, {"producer_allocations", allocations ? nlohmann::json(*allocations) : nlohmann::json(nullptr)}});
}
nlohmann::json PerformanceAudit::duration_summary_ns(std::span<std::uint64_t> samples, std::uint64_t period_ns) {
 std::ranges::sort(samples);
 nlohmann::json summary{{"count", samples.size()}};
 for (const auto& [p, value] : testsupport::sample_quantiles(samples))
  if (value) summary["p" + std::to_string(p) + "_ns"] = *value;
 if (period_ns && !samples.empty()) summary["older_than_period"] = samples.end() - std::ranges::upper_bound(samples, period_ns);
 return summary;
}
void PerformanceAudit::finish_submission_intervals(nlohmann::json& observation) {
 const auto transfer = observation.find("submission_intervals_ms");
 if (transfer == observation.end()) return; // The inspector can return a failure without measurements.
 auto samples = transfer->get<std::vector<double>>();
 observation.erase(transfer);
 std::ranges::sort(samples);
 for (const auto& [p, value] : testsupport::sample_quantiles(samples))
  observation["p" + std::to_string(p) + "_interval_ms"] = value;
}
nlohmann::json PerformanceAudit::report(std::uint64_t period) const {
 auto result = windows_;
 for (unsigned i = 0; i < index_; ++i) {
  auto& row = result.at(i);
  auto& probe = row["native"];
  row["display_evidence"] = nullptr;
  if (!attached() || !row.at("instrumented").get<bool>()) { probe = nullptr; continue; }
  const auto& w = shared_->windows[i];
  w.durations.for_each([&](auto metric, const Measurement::Samples& sample) {
   const auto count = sample.count.load();
   auto& summary = probe[metric.name];
   if (count > sample.ns.size()) {
    summary = {{"count", count}, {"overflow", true}};
    return;
   }
   std::vector<std::uint64_t> values(sample.ns.begin(), sample.ns.begin() + count);
   summary = duration_summary_ns(values, measures_source_age(metric.value) ? period : 0);
   summary["overflow"] = false;
  });
  w.counters.for_each([&](auto metric, const auto& counter) { probe[metric.name] = counter.load(); });
  auto& copies = probe["copies"];
  w.copies.for_each([&](auto metric, const Measurement::Rectangles& copied) {
   copies[metric.name] = {{"bytes", copied.bytes.load()}, {"rectangles", copied.count.load()}};
  });
  row["display_evidence"] = display_evidence(probe, row.at("browser").at("product").at("display_clock"));
 }
 return result;
}
}
