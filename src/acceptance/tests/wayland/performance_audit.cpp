#include "performance_audit.h"
#include "src/common/io/scoped_fd.h"
#include "src/common/system/time_utils.h"
#include "src/frameworks/process/subprocess_utils.h"
#include <chrono>
#include <charconv>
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
#include <sys/mman.h>
#include <unistd.h>
namespace mmltk::acceptance::wayland {
namespace {
std::uint64_t cgroup_cpu_us() {
 std::ifstream input("/sys/fs/cgroup/cpu.stat");
 std::string key;
 std::uint64_t value{};
 while (input >> key >> value) if (key == "usage_usec") return value;
 return 0;
}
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
 if (const char* camera = std::getenv("MMLTK_LIVE_CAMERA_PATH"); camera && *camera) {
  common::io::ScopedFd fd{::open(camera, O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
  if (fd.get() < 0) throw std::runtime_error("Active camera mode is unavailable for comparison");
  const auto facts = backend::media::capture::inspect_video_device(fd.get(), camera, {});
  v4l2_format format{}; format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  v4l2_streamparm rate{}; rate.type = format.type;
  if (::ioctl(fd.get(), VIDIOC_G_FMT, &format) || ::ioctl(fd.get(), VIDIOC_G_PARM, &rate)) throw std::runtime_error("Cannot verify active camera format and delivery interval");
  const auto& pix = format.fmt.pix;
  const auto& frame_period = rate.parm.capture.timeperframe;
  if (!frame_period.numerator || !frame_period.denominator) throw std::runtime_error("Active camera frame interval unavailable");
  policy["camera"] = {{"path",camera},{"usb_path",facts.link.usb_path},{"usb_mbps",facts.link.speed_mbps ? nlohmann::json(*facts.link.speed_mbps) : nlohmann::json(nullptr)},
   {"format",pix.pixelformat},{"width",pix.width},{"height",pix.height},{"stride",pix.bytesperline},{"colorspace",pix.colorspace},{"quantization",pix.quantization},{"ycbcr_enc",pix.ycbcr_enc},{"xfer_func",pix.xfer_func},
   {"rate", {frame_period.denominator,frame_period.numerator}}};
 }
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
nlohmann::json PerformanceAudit::report(std::uint64_t period) const {
 auto result = windows_;
 for (unsigned i = 0; i < index_; ++i) {
  auto& row = result.at(i);
  auto& probe = row["native"];
  if (!shared_->attached.load(std::memory_order_acquire) || !row.at("instrumented").get<bool>()) { probe = nullptr; continue; }
  const auto& w = shared_->windows[i];
  const auto distribution = [](const Measurement::Samples& sample, std::uint64_t period_ns) {
   const auto count = sample.count.load();
   nlohmann::json json{{"count", count}, {"overflow", count > sample.ns.size()}};
   if (!count || count > sample.ns.size()) return json;
   std::vector<std::uint64_t> values(sample.ns.begin(), sample.ns.begin() + count);
   std::ranges::sort(values);
   for (unsigned p : {50U, 95U, 99U}) {
    if ((100 - p) * count >= 100 || p == 50) json["p" + std::to_string(p) + "_ns"] = values[(p * count + 99) / 100 - 1];
   }
   if (period_ns) json["older_than_period"] = values.end() - std::upper_bound(values.begin(), values.end(), period_ns);
   return json;
  };
  probe = {{"source_timestamp_to_gpu", distribution(w.source_to_gpu, period)}, {"arrival_to_visible_commit", distribution(w.arrival_to_display, 0)}, {"source_timestamp_to_visible_commit", distribution(w.source_to_display, period)},
           {"estimated_source_timestamp_to_visible_commit", distribution(w.estimated_source_to_display, period)},
           {"estimated_arrival_to_visible_commit", distribution(w.estimated_arrival_to_display, 0)}, {"physical_detector_span", distribution(w.detector, 0)}, {"complete_provider_wall", distribution(w.provider_wall, 0)},
           {"unavailable_source_timestamps", w.missing_source.load()}, {"invalid_source_clocks",w.invalid_source_clock.load()}, {"missing_display_source",w.missing_display_source.load()}, {"invalid_display_clocks",w.invalid_display_clock.load()}, {"invalid_provider_clocks",w.invalid_provider_clock.load()}, {"untimed_feedback_at_notice",w.feedback_without_timestamp.load()}, {"overlapping_loss_reports",w.lost_coverage.load()}, {"discarded", w.discarded.load()}, {"hidden", w.hidden.load()},
           {"unavailable_feedback", w.unavailable_feedback.load()}, {"presented_analyzed_products", w.presented_analysis.load()}, {"estimated_analyzed_products", w.estimated_analysis.load()}, {"capture_drops_observed", w.capture_dropped.load()}, {"ingress_drops", w.ingress_dropped.load()},
           {"model_drops", w.model_dropped.load()}, {"ingress_slot_allocations", w.ingress_allocations.load()}, {"ingress_occupancy_peak_at_publication", w.ingress_peak.load()}, {"ingress_replaced", w.ingress_replaced.load()}};
  auto rectangles = [](const auto& rects) { return nlohmann::json{{"bytes", rects.bytes.load()}, {"rectangles", rects.count.load()}}; };
  probe["copies"] = {{"camera_h2d", rectangles(w.camera_h2d)}, {"screen_shm_h2d", rectangles(w.screen_h2d)}, {"screen_dma_d2d", rectangles(w.screen_d2d)},
                     {"receiver_clean", rectangles(w.receiver_clean)}, {"receiver_semantic", rectangles(w.receiver_semantic)}};
 }
 return result;
}
}
