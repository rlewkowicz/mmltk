#include "performance_audit.h"
#include "src/backend/media/capture/capture_transport.h"
#include "src/test_support/sample_quantiles.h"
#include "src/common/io/scoped_fd.h"
#include "src/common/system/capture_placement_protocol.h"
#include "src/common/system/time_utils.h"
#include "src/common/system/cpu_partition.h"
#include "src/common/system/cpu_affinity.h"
#include "src/common/system/capture_worker_placement.h"
#include <sched.h>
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
#include <set>
#include <vector>
#include <limits>
#include <string>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include "src/backend/media/capture/video_device_inventory.h"
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
namespace mmltk::acceptance::wayland {
namespace {
using backend::media::capture::CaptureTransport;
CaptureTransport requested_transport() {
 const auto* name = std::getenv("MMLTK_CAPTURE_TRANSPORT");
 return name && *name ? frameworks::reflection::enum_from_name<CaptureTransport>(name) : CaptureTransport::V4l2;
}
template<class T> std::optional<T> integer(std::string_view text) {
 T value{};
 if (text.empty()) return {};
 const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
 if (error != std::errc{} || end != text.data() + text.size()) return {};
 return value;
}
std::filesystem::path observed_cgroup(int tid) {
 try { return common::system::unified_cgroup(tid); }
 catch (const std::exception&) { return {}; }
}
std::uint64_t cgroup_cpu_us() {
 const auto cgroup=observed_cgroup(::gettid());
 if (cgroup.empty()) return 0;
 std::ifstream input(cgroup / "cpu.stat");
 std::string key;
 std::uint64_t value{};
 while (input >> key >> value) if (key == "usage_usec") return value;
 return 0;
}
nlohmann::json negotiated_screen_mode(const backend::media::capture::test_support::ScreenFixtureMode& mode) {
 const auto& format = mode.format;
 return {{"transport",format.modifier ? "dma-buf" : "shm"},{"spa_video_format",format.spa_format},{"modifier",format.modifier ? nlohmann::json(*format.modifier) : nlohmann::json(nullptr)},
         {"planes",mode.planes},{"rate",{format.rate.numerator,format.rate.denominator}},{"geometry",{format.width,format.height}}};
}
}
std::optional<WorkloadIssue> WorkloadIssue::prefer(std::optional<WorkloadIssue> first, std::optional<WorkloadIssue> next) {
 const auto priority = [](std::string_view kind) {
  if (kind == "restoration_failure") return 4;
  if (kind == "model_failure" || kind == "capture_loss") return 3;
  if (kind == "inspection_failure") return 2;
  if (kind == "mode_changed" || kind == "geometry_unverified" || kind == "admission_unavailable") return 1;
  return 0;
 };
 if (next && (!first || priority(next->observation) > priority(first->observation))) return next;
 return first;
}
nlohmann::json PerformanceAudit::screen_mode(const backend::media::capture::test_support::ScreenFixtureObservations& facts) {
 const auto* mode = facts.active_mode();
 return mode ? negotiated_screen_mode(*mode) : nlohmann::json(nullptr);
}
nlohmann::json PerformanceAudit::screen_observation(const backend::media::capture::test_support::ScreenFixtureObservations& facts) {
 const auto encode = [](const auto& mode) { return mode ? negotiated_screen_mode(*mode) : nlohmann::json(nullptr); };
 return {{"negotiated",encode(facts.negotiation.last_format)},{"last_granted",encode(facts.negotiation.last_granted)},
         {"format_current",facts.negotiation.format_current},{"streaming",facts.producer_streaming},{"registered",facts.producer_registered},
         {"producer_error",facts.producer_error},{"mode_changes",facts.negotiation.changes},{"published",facts.published},{"recycled",facts.recycled},{"allocations",facts.allocations},
         {"source_ticks",facts.source_ticks},{"served_ticks",facts.served_ticks},{"missed_ticks",facts.missed_ticks},{"format_offers",facts.format_offers},
         {"calls",facts.calls},{"request_closes",facts.request_closes},{"session_closes",facts.session_closes},{"monitor_selections",facts.monitor_selections},
         {"targeted_by_serial",facts.targeted_by_serial}};
}
void PerformanceAudit::unavailable(const nlohmann::json& facts) {
 if (const char* path = std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT")) {
  std::ofstream file(path);
  file.exceptions(std::ios::badbit | std::ios::failbit);
  file << facts.dump(2) << '\n';
 }
}
std::optional<WorkloadIssue> PerformanceAudit::screen_issue(const backend::media::capture::test_support::MonitorPattern& requested,
 const backend::media::capture::test_support::ScreenFixtureObservations& observed, const backend::media::capture::test_support::ScreenFixtureNegotiation* admitted, bool require_mode) {
 if (!observed.producer_error.empty()) return WorkloadIssue{"capture_loss",observed.producer_error};
 if (!require_mode) return {};
 const auto* mode = observed.active_mode();
 if (!mode) return WorkloadIssue{"endpoint_missing","No active negotiated private monitor configuration"};
 if (admitted && (admitted->changes != observed.negotiation.changes || admitted->last_granted != *mode))
  return WorkloadIssue{"mode_changed","Private monitor configuration changed after preview admission"};
 const auto& format = mode->format;
 if (!admitted && !requested.render_node.empty() && !format.modifier) return WorkloadIssue{"admission_unavailable","Private monitor negotiated SHM for the requested DMA-BUF workload"};
 if (format.modifier.has_value() != !requested.render_node.empty() || format.spa_format != requested.layout().spa_format ||
     format.rate != requested.rate.normalized_cap() || format.width != requested.width || format.height != requested.height)
  return WorkloadIssue{"mode_changed","Private monitor transport, pixel layout, rate or dimensions differ from the requested workload"};
 return {};
}
bool PerformanceAudit::active_window(std::string_view stage) { return stage == "preview" || stage == "analysis" || stage == "analysis-control" || stage == "held"; }
std::optional<WorkloadIssue> PerformanceAudit::process_issue(int status, bool requested_shutdown) {
 if (requested_shutdown && status == 0) return {};
 const auto reason = WIFEXITED(status) ? "exit status " + std::to_string(WEXITSTATUS(status)) :
                     WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status)) : "wait status " + std::to_string(status);
 return WorkloadIssue{"capture_loss","Packaged browser host terminated with " + reason};
}
std::optional<WorkloadIssue> PerformanceAudit::live_issue(const nlohmann::json& state, bool expect_running) {
 if (!state.contains("truncated") || !state.contains("model") || !state.contains("stopped")) return WorkloadIssue{"inspection_failure","Live inspector did not return the workload layout"};
 if (state.at("truncated") == true) return WorkloadIssue{"inspection_failure","Incomplete Live inspector layout"};
 if (state.at("model") == "Model failed") return WorkloadIssue{"model_failure","Live model preparation failed"};
 if (expect_running && (state.at("stopped") == true || state.at("model") == "Stopping Live…")) return WorkloadIssue{"capture_loss","Live capture stopped during the active workload"};
 return {};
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
void PerformanceAudit::finish_control_canvas(nlohmann::json& observation,CanvasSubmission expected) {
 finish_workspace_encoder(observation,observation.at("device_pixel_ratio").get<double>(),{});
 unsigned marks=0,advances=0;
 bool changed=false;
 std::uint64_t last_revision{};
 observation["first"]=observation["last"]=nullptr;
 for(const auto& frame:observation.at("frames")) {
  if(frame.at("canvas_image_draws")==0 || frame.at("canvas_mark").is_null()) continue;
  const auto& words=frame.at("canvas_mark");
  const auto mark=CanvasSubmission::from_words(words);
  changed|=!expected.same_capture(mark) || (last_revision && mark.revision<last_revision);
  if(!marks++) observation["first"]=words;
  if(last_revision && mark.revision>last_revision) ++advances;
  last_revision=mark.revision;observation["last"]=words;
 }
 observation.update({{"marks",marks},{"advances",advances},{"changed",changed}});
}
std::optional<WorkloadIssue> PerformanceAudit::capture_failure() const {
 using enum backend::media::live::performance::UsbCaptureMeasurement::Failure;
 switch(usb_->failure.load(std::memory_order_acquire)) {
  case None:return {};
  case Unavailable:return WorkloadIssue{"admission_unavailable",usb_->failure_reason.data()};
  case Capture:return WorkloadIssue{"capture_loss",usb_->failure_reason.data()};
  case Restoration:return WorkloadIssue{"restoration_failure",usb_->failure_reason.data()};
 }
 return {};
}
std::optional<WorkloadIssue> PerformanceAudit::window_issue(std::string_view stage, const nlohmann::json& browser, CanvasSubmission capture) {
 if (!browser.is_object()) return WorkloadIssue{"inspection_failure","Could not observe the scheduled browser interval"};
 if (browser.contains("instrumentation_error")) return WorkloadIssue{"inspection_failure",browser.at("instrumentation_error").is_string() ?
   browser.at("instrumentation_error").get<std::string>() : "Could not observe the scheduled browser interval"};
 if (stage == "static" || stage == "analysis-control") return {};
 if (!browser.contains("workspace_marks") || !browser.at("workspace_marks").is_number()) return WorkloadIssue{"inspection_failure","Instrumented window has no submission observation"};
 for (const auto key : {"first_workspace_mark","last_workspace_mark","capture_session_changed","marks_before_window_start","marks_after_window_end","active_workspace_advances"})
  if (!browser.contains(key)) return WorkloadIssue{"inspection_failure",std::string("Incomplete submission observation: ") + key};
 const auto first = CanvasSubmission::from_words(browser.at("first_workspace_mark")), last = CanvasSubmission::from_words(browser.at("last_workspace_mark"));
 if (browser.at("capture_session_changed") == true || (first.revision && !first.same_capture(capture)) || (last.revision && !last.same_capture(capture)))
  return WorkloadIssue{"capture_loss","Submission peer or capture session replaced during the measured window"};
 if (browser.at("marks_before_window_start") == 0 || browser.at("marks_after_window_end") == 0)
  return WorkloadIssue{"endpoint_missing","No workspace submission at a measurement boundary"};
 if (!first.revision || !last.revision) return WorkloadIssue{"inspection_failure","Invalid workspace submission identity at a measured boundary"};
 if ((stage == "analysis" || stage == "preview") && (browser.at("active_workspace_advances") == 0 || last.revision <= first.revision))
  return WorkloadIssue{"endpoint_missing","Canvas product revision did not advance during active capture"};
 if (stage == "held" && first.revision != capture.revision) return WorkloadIssue{"endpoint_missing","Held window did not retain the admitted selection"};
 return {};
}
nlohmann::json PerformanceAudit::display_evidence(const nlohmann::json& native, const nlohmann::json& clock, bool arrival) {
 if (!native.is_object()) return nullptr;
 const auto& loss = native.at("overlapping_loss_reports"), &invalid = native.at("invalid_display_clocks");
 nlohmann::json result{{"clock",clock},{"origin",arrival?"host arrival of a validated frame":"driver or producer source timestamp"},{"overlapping_loss_reports",loss},{"invalid_display_clocks",invalid},{"coverage_complete",loss == 0 && invalid == 0},
                       {"first_visible_source_count",nullptr},{"first_visible_source_overflow",nullptr},{"analyzed_product_receipts",nullptr},{"observed",false}};
 if (clock != "confirmed" && clock != "estimated") return result;
 const bool estimated = clock == "estimated";
 const auto& first = arrival ? native.at(estimated ? "estimated_arrival_to_visible_commit" : "arrival_to_visible_commit") : native.at(estimated ? "estimated_source_timestamp_to_visible_commit" : "source_timestamp_to_visible_commit");
 const auto& analyzed = native.at(estimated ? "estimated_analyzed_products" : "presented_analyzed_products");
 result.update({{"first_visible_source_count",first.at("count")},{"first_visible_source_overflow",first.at("overflow")},
                {"analyzed_product_receipts",analyzed},{"observed",first.at("count").get<unsigned>() != 0 && !first.at("overflow").get<bool>() && analyzed.get<unsigned>() != 0}});
 return result;
}
bool PerformanceAudit::direct_requested() {
 return requested_transport() != CaptureTransport::V4l2;
}
nlohmann::json PerformanceAudit::v4l2_camera_mode(const char* path) {
 nlohmann::json result{{"path",path},{"rate",nullptr},{"usb_path",nullptr},{"transport",frameworks::reflection::enum_name(CaptureTransport::V4l2)}};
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
 if(!facts.link.usb_path.empty()) {
  const auto root=std::filesystem::path("/sys/bus/usb/devices")/facts.link.usb_path;
  for(auto key:{"idVendor","idProduct","busnum","devnum","bcdDevice","serial"}) {
   std::ifstream file(root/key);std::string value;
   result["identity"][key]=std::getline(file,value)?nlohmann::json(value):nlohmann::json(nullptr);
  }
  for(const auto& entry:std::filesystem::directory_iterator(root)) {
   std::ifstream cls(entry.path()/"bInterfaceClass");std::string value;
   if(std::getline(cls,value) && value=="0e") {
    std::error_code ec;auto driver=std::filesystem::canonical(entry.path()/"driver",ec);
    result["video_drivers"][entry.path().filename().string()]=ec?"":driver.filename().string();
   }
  }
 }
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
 if (interval.numerator && interval.denominator) {
  const auto rate=backend::media::capture::SourceRate::from(interval.denominator,interval.numerator);
  result["rate"]={rate.numerator,rate.denominator};
 }
 return result;
}
void PerformanceAudit::observe_usb_mode(nlohmann::json& record, const backend::media::live::performance::UsbCaptureMeasurement::Mode& m) {
 record.update({{"transport",frameworks::reflection::enum_name(m.transport)},{"format",m.fourcc},{"width",m.width},{"height",m.height},{"stride",m.stride},
   {"colorspace",m.colorspace},{"quantization",m.quantization},{"ycbcr_enc",m.encoding},{"xfer_func",m.transfer},{"rate",{m.rate.numerator,m.rate.denominator}},
   {"usb_mbps",m.speed ? nlohmann::json(m.speed) : nlohmann::json(nullptr)},{"request_bytes",m.request_bytes},{"request_depth",m.depth},{"persistent_dma",m.persistent},{"cuda_registered",m.registered}});
}
nlohmann::json PerformanceAudit::camera_mode(const char* path) const {
 const auto requested=requested_transport();
 if(requested==CaptureTransport::V4l2) {
  auto camera=v4l2_camera_mode(path);
  if(std::getenv("MMLTK_COMPARE_USB") && camera.contains("unavailable"))
   throw WorkloadIssue{"endpoint_missing","V4L2 camera mode observation unavailable"};
  return camera;
 }
 const auto count=usb_->published.load(std::memory_order_acquire);
 if(!count || count>usb_->modes.size() || !selected_camera_.contains("identity") || !selected_camera_.contains("video_drivers"))
  throw WorkloadIssue{"endpoint_missing","No native USB admission matched the selected camera"};
 const auto& m=usb_->modes[count-1];
 if(m.transport!=requested || selected_camera_.at("usb_path")!=m.port.data())
  throw WorkloadIssue{"mode_changed","Direct USB admission differs from the selected camera"};
 const auto root=std::filesystem::path("/sys/bus/usb/devices")/m.port.data();
 for(const auto& [key,expected]:selected_camera_.at("identity").items()) {
  std::string now;std::ifstream file(root/key);
  if((std::getline(file,now)?nlohmann::json(now):nlohmann::json(nullptr))!=expected)
   throw WorkloadIssue{"capture_loss","Selected physical USB device disappeared or changed"};
 }
 if(std::getenv("MMLTK_COMPARE_USB") && m.speed>0) {
  double live_speed{};
  if(!(std::ifstream(root/"speed")>>live_speed) || !std::isfinite(live_speed) || live_speed<=0)
   throw WorkloadIssue{"endpoint_missing","Current physical USB link speed unavailable"};
  if(live_speed!=m.speed) throw WorkloadIssue{"mode_changed","Physical USB link speed differs from capture admission"};
 }
 auto record=selected_camera_;
 for(auto& [name,driver]:record.at("video_drivers").items()) {
  std::error_code ec;auto active=std::filesystem::canonical(root/name/"driver",ec);
  if(ec || active.filename()!="usbfs") throw WorkloadIssue{"mode_changed","Selected video function is no longer claimed by usbfs"};
  driver="usbfs";
 }
 observe_usb_mode(record,m);
 return record;
}
bool PerformanceAudit::restored(const char* path) const {
 if(!direct_requested()) return true;
 if(!path || !*path || !selected_camera_.contains("identity") || !selected_camera_.contains("video_drivers")) return false;
 const auto now=v4l2_camera_mode(path);
 return now.contains("identity") && now.contains("format") && now.contains("video_drivers") &&
        now.at("identity")==selected_camera_.at("identity") && now.at("video_drivers")==selected_camera_.at("video_drivers");
}
nlohmann::json PerformanceAudit::platform(int host_pid) const {
 namespace fs = std::filesystem;
 auto line = [](const fs::path& path) -> nlohmann::json {
  if (!path.is_absolute()) return nullptr;
  std::ifstream file(path);
  std::string text;
  return std::getline(file, text) ? nlohmann::json(text) : nlohmann::json(nullptr);
 };
 const fs::path cpus = "/sys/devices/system/cpu", cgroup = observed_cgroup(host_pid);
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
 const bool observe_controls=std::getenv("MMLTK_CAPTURE_RT_COMPARE")!=nullptr;
 auto observe=[&](const fs::path& path) {
  std::error_code error;
  const auto canonical=fs::canonical(path,error);
  if(!error) policy["capture_controls"][canonical.string()]=line(canonical);
  return canonical;
 };
 nlohmann::json controller=nullptr;
 if(observe_controls) {
  policy["capture_controls"]=nlohmann::json::object();
  for(const auto& item:fs::directory_iterator("/proc/irq")) observe(item.path()/"smp_affinity_list");
  if(policy.contains("camera") && policy.at("camera").at("usb_path").is_string()) {
   const auto name=policy.at("camera").at("usb_path").get<std::string>();
   std::error_code error;
   const auto usb=fs::canonical(fs::path("/sys/bus/usb/devices")/name,error);
   if(!error && !name.empty()) {
    const auto power_control=observe(usb/"power/control");
    if(std::getenv("MMLTK_COMPARE_USB") && !power_control.empty()) policy["usb_power_control"]=power_control.string();
    for(auto parent=usb;parent!=parent.root_path();parent=parent.parent_path()) {
     if(fs::canonical(parent/"driver",error).filename()!="xhci_hcd" || error) continue;
     std::vector<std::string> irqs;
     if(fs::is_directory(parent/"msi_irqs")) for(const auto& file:fs::directory_iterator(parent/"msi_irqs")) irqs.push_back(file.path().filename().string());
     else if(auto irq=line(parent/"irq");irq.is_string()) irqs.push_back(irq.get<std::string>());
     std::ranges::sort(irqs);
     controller={{"pci",parent.filename().string()},{"irqs",irqs},{"usb",name}};
     break;
    }
   }
  }
  policy["capture_controller"]=controller;
 }
 for (const auto& entry : fs::directory_iterator(cpus)) {
  const auto id = entry.path().filename().string();
  if (!id.starts_with("cpu") || id.size() < 4 || id.find_first_not_of("0123456789", 3) != std::string::npos) continue;
  if(observe_controls) {
   observe(entry.path()/"cpufreq/scaling_governor");observe(entry.path()/"cpufreq/energy_performance_preference");
   const auto idle=entry.path()/"cpuidle";
   if(fs::is_directory(idle)) for(const auto& state:fs::directory_iterator(idle)) observe(state.path()/"disable");
  }
  policy["cpus"][id] = {{"core",line(entry.path() / "topology/core_id")},{"package",line(entry.path() / "topology/physical_package_id")},
                      {"siblings",line(entry.path() / "topology/thread_siblings_list")},{"governor",line(entry.path() / "cpufreq/scaling_governor")}};
  if(observe_controls && fs::exists(entry.path()/"cpufreq/scaling_governor")) policy["cpus"][id]["governor_control"]=fs::canonical(entry.path()/"cpufreq/scaling_governor").string();
 }
 nlohmann::json scheduling{{"mode","ordinary-event-driven"},{"verified",false},{"all_four_active",false},{"active_workers",nlohmann::json::array()}};
 const char* directory=std::getenv(common::system::capture_evidence_variable);
 if (common::system::capture_partition_requested()) {
  const bool compare_usb=std::getenv("MMLTK_COMPARE_USB")!=nullptr;
  if (!directory) {
   if(compare_usb) throw WorkloadIssue{"endpoint_missing","Isolated run has no supervisor evidence directory"};
   throw std::runtime_error("isolated run has no supervisor evidence");
  }
  std::ifstream evidence(fs::path(directory)/"observed.json");
  if(compare_usb && !evidence) throw WorkloadIssue{"endpoint_missing","Isolated supervisor worker observation unavailable"};
  evidence >> scheduling;
  const fs::path partition=scheduling.at("partition").get<std::string>();
  namespace sys=common::system;
  const auto& assigned=scheduling.at("worker_cpus");
  const sys::CaptureCorePlacement placement{
   .node=scheduling.at("node").get<int>(),
   .workers=assigned.get<decltype(sys::CaptureCorePlacement::workers)>(),
   .reserved=scheduling.at("reserved").get<std::vector<int>>()};
  bool valid=assigned.size()==placement.workers.size();
  try {
   sys::CpuPartition::inspect(partition,placement);
   sys::verify_online_capture_siblings(placement);
  } catch(const std::exception& error) {
   valid=false;
   scheduling["partition_error"]=error.what();
  }
  std::set<int> tids;
  std::set<sys::CaptureWorkerRole> roles;
  for (const auto& worker:scheduling.at("active_workers")) {
   const int tid=worker.at("tid"), ordinal=worker.at("role"), cpu=worker.at("cpu");
   if(ordinal<0 || static_cast<std::size_t>(ordinal)>=sys::capture_worker_roles.size()) {
    valid=false;
    continue;
   }
   const auto role=sys::capture_worker_roles[ordinal];
   const auto path=fs::path("/proc")/std::to_string(host_pid)/"task"/std::to_string(tid);
   common::io::ScopedFd task(::open(path.c_str(),O_PATH|O_DIRECTORY|O_CLOEXEC));
   if(worker.at("pid")!=host_pid || task.get()<0) {
    valid=false;
    continue;
   }
   const auto pinned=fs::path("/proc/self/fd")/std::to_string(task.get());
   sched_param params{};
   valid &= placement.workers[ordinal]==cpu && worker.at("numa_node")==placement.node &&
    sys::unified_cgroup(pinned)==partition && tids.insert(tid).second && roles.insert(role).second &&
    worker.at("scheduler")==sys::capture_worker_scheduling.policy && ::sched_getscheduler(tid)==sys::capture_worker_scheduling.policy &&
    worker.at("priority")==sys::capture_worker_scheduling.priority && ::sched_getparam(tid,&params)==0 && params.sched_priority==sys::capture_worker_scheduling.priority;
   std::ifstream status(pinned/"status");
   bool mask=false;
   for (std::string field; std::getline(status,field);) if (field.starts_with("Cpus_allowed_list:"))
    mask=sys::parse_cpu_list(field.substr(field.find(':')+1))==std::vector<int>{cpu};
   valid &= mask && fs::exists(pinned/"status");
  }
  std::istringstream members(sys::read_kernel_value(partition/"cgroup.threads"));
  std::set<int> observed; int tid{};
  while (members>>tid) observed.insert(tid);
  scheduling["verified"]=valid && observed==tids && roles.contains(sys::CaptureWorkerRole::Readiness);
  scheduling["all_four_active"]=scheduling.at("verified")==true && roles.size()==sys::capture_worker_roles.size();
  scheduling["controller_observed"]=controller;
  const auto& host=scheduling.at("host");
  if(compare_usb && (!controller.is_object() || controller.at("irqs").empty() ||
     !host.contains("controller") || !host.contains("usb_device") || !host.contains("xhci_irqs") || host.at("xhci_irqs").empty()))
   throw WorkloadIssue{"endpoint_missing","Controller or admitted IRQ route observation unavailable"};
  scheduling["irq_route_verified"]=controller.is_object() && host.contains("controller") &&
    controller.at("pci")==host.at("controller") && controller.at("usb")==host.at("usb_device") &&
    !controller.at("irqs").empty() && controller.at("irqs").size()==host.at("xhci_irqs").size();
  scheduling["xhci_interrupts"]=nlohmann::json::object();
  if (host.contains("xhci_irqs")) for (const auto& [key,affinity]:host.at("xhci_irqs").items()) {
   const auto irq=fs::path("/sys/kernel/irq")/key;
   auto& observation=scheduling["xhci_interrupts"][key];
   observation["actions"]=line(irq/"actions");
   observation["effective_cpus"]=line(fs::path("/proc/irq")/key/"effective_affinity_list");
   const auto& mask=observation.at("effective_cpus");
   if(compare_usb && (!mask.is_string() || mask=="" || !affinity.is_string() || affinity==""))
    throw WorkloadIssue{"endpoint_missing","Effective capture IRQ CPU observation unavailable"};
   if(!controller.is_object() || !std::ranges::contains(controller.at("irqs"),key) || !mask.is_string() ||
      !common::system::capture_irq_route_matches(placement.reserved,affinity.get<std::string>(),mask.get<std::string>())) scheduling["irq_route_verified"]=false;
   observation["count"]=nullptr;
   if (auto counts=line(irq/"per_cpu_count"); counts.is_string()) {
    auto text=counts.get<std::string>(); std::ranges::replace(text,',',' ');
    std::istringstream values(text);
    std::uint64_t value{},total{};std::size_t columns{};
    while(values>>value) {if(value>std::numeric_limits<std::uint64_t>::max()-total) break;total+=value;++columns;}
    if(columns && values.eof()) observation["count"]=total;
   }
  }
 }
 nlohmann::json kernel_contexts=nlohmann::json::array(),cpu_conditions=nlohmann::json::object();
 if (directory && scheduling.at("host").contains("xhci_irqs")) {
  for (const auto& item:fs::directory_iterator("/host/proc",fs::directory_options::skip_permission_denied)) {
   const auto pid=item.path().filename().string();
   if (pid.empty() || pid.find_first_not_of("0123456789")!=pid.npos) continue;
   const auto observed=line(item.path()/"comm");
   if (!observed.is_string()) continue;
   const auto name=observed.get<std::string>();
   bool controller=false;
   for (const auto& [irq,mask]:scheduling.at("host").at("xhci_irqs").items()) controller |= name.starts_with("irq/"+irq+"-");
   const bool uvc=name.starts_with("kworker") && name.find("uvcvideo")!=name.npos;
   if (controller || uvc) kernel_contexts.push_back({{"host_tid",pid},{"name",name},{"stat",line(item.path()/"stat")},
     {"scope",controller?"selected controller IRQ thread":"UVC workqueue worker; device attribution unavailable"}});
  }
  for (int cpu:scheduling.at("reserved")) {
   const auto dir=cpus/("cpu"+std::to_string(cpu));
   cpu_conditions[std::to_string(cpu)]={{"reported_khz",line(dir/"cpufreq/scaling_cur_freq")},{"core_throttles",line(dir/"thermal_throttle/core_throttle_count")}};
  }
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
  const auto name=value.substr(begin+1,end-begin-1);
  if (!directory && (name=="capture" || name=="live-ingress")) {
   const auto group=observed_cgroup(std::stoi(entry.path().filename().string()));
   scheduling["active_workers"].push_back({{"name",name},{"tid",entry.path().filename().string()},{"start_ticks",fields[19]},{"allowed",mask},{"policy",fields[38]},
    {"priority",fields[37]},{"partition",line(group/"cpuset.cpus.partition")},{"effective",line(group/"cpuset.cpus.effective")}});
  }
  workers.push_back({{"tid",entry.path().filename().string()},{"name",value.substr(begin + 1, end - begin - 1)},{"cpus_allowed",mask},
   {"start_ticks",fields[19]}, {"user_ticks",fields[11]},{"system_ticks",fields[12]},{"last_cpu",fields[36]},{"rt_priority",fields[37]},{"policy",fields[38]}});
 }
 if(!common::system::capture_partition_requested()) {
  auto& roles=scheduling["active_workers"];
  std::ranges::sort(roles.get_ref<nlohmann::json::array_t&>(),[](const auto& a,const auto& b){return a.at("name")<b.at("name");});
  scheduling["verified"]=std::ranges::count_if(roles,[](const auto& worker){
   return worker.at("name")=="capture" && worker.at("policy")==std::to_string(common::system::capture_worker_scheduling.policy) &&
     worker.at("priority")==std::to_string(common::system::capture_worker_scheduling.priority) &&
     !worker.at("allowed").template get<std::string>().empty() && worker.at("effective").is_string() && worker.at("partition").is_string() && worker.at("partition")!="isolated";
  })==1;
 }
 return {{"clock_policy",std::move(policy)},{"capture_scheduling",std::move(scheduling)},
  {"kernel_contexts",std::move(kernel_contexts)},{"cpu_conditions",std::move(cpu_conditions)},
  {"gpu_clock_reasons",gpu("uuid,clocks_event_reasons.active")},{"gpu_configured_clocks",gpu("pci.bus_id,persistence_mode,clocks.applications.memory,clocks.applications.graphics")},{"threads",std::move(workers)},{"ticks_per_second",::sysconf(_SC_CLK_TCK)},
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
namespace {
template<class Mapping> Mapping* create_measurement(const std::filesystem::path& path) {
 common::io::ScopedFd file{::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600)};
 if (file.get() < 0 || ::ftruncate(file.get(), sizeof(Mapping))) throw std::runtime_error("Cannot create Live measurement file");
 void* data = ::mmap(nullptr, sizeof(Mapping), PROT_READ | PROT_WRITE, MAP_SHARED, file.get(), 0);
 if (data == MAP_FAILED) throw std::runtime_error("Cannot map Live measurement file");
 return std::construct_at(static_cast<Mapping*>(data));
}
}
PerformanceAudit::PerformanceAudit(const std::filesystem::path& path) : shared_(create_measurement<Measurement>(path)) {
 try {
  if(direct_requested()) {
   const auto* camera=std::getenv("MMLTK_LIVE_CAMERA_PATH");
   if(camera && *camera) selected_camera_=v4l2_camera_mode(camera);
  }
  capture_=create_measurement<backend::media::live::performance::CaptureNotificationMeasurement>(path.string()+".capture");
  if (const char* camera=std::getenv("MMLTK_LIVE_CAMERA_PATH"); !camera || !*camera)
   screen_pack_=create_measurement<backend::media::live::performance::ScreenPackMeasurement>(path.string()+".screen");
  usb_=create_measurement<backend::media::live::performance::UsbCaptureMeasurement>(path.string()+".usb");
 } catch (...) { if(screen_pack_) ::munmap(screen_pack_,sizeof(*screen_pack_)); if(capture_) ::munmap(capture_,sizeof(*capture_)); ::munmap(shared_,sizeof(Measurement)); throw; }
}
PerformanceAudit::~PerformanceAudit() { if(screen_pack_) ::munmap(screen_pack_,sizeof(*screen_pack_)); ::munmap(usb_,sizeof(*usb_)); ::munmap(capture_,sizeof(*capture_)); ::munmap(shared_, sizeof(Measurement)); }
void PerformanceAudit::arm_control_delay(std::uint64_t begin_ns,std::uint64_t end_ns) {
 if(!usb_) throw std::runtime_error("USB control-delay fixture storage unavailable");
 arm("withheld-control",true,begin_ns,end_ns);
}
std::uint64_t PerformanceAudit::finish_control_delay() {
 shared_->selected.store(0,std::memory_order_release);
 return usb_->windows.at(index_-1).frames.load(std::memory_order_acquire);
}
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
 if (!samples.empty()) summary["maximum_observed_ns"]=samples.back();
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
  if(row.at("stage")=="withheld-control") continue;
  auto& probe = row["native"];
  row["display_evidence"] = nullptr;
  if (!attached() || !row.at("instrumented").get<bool>()) { probe = nullptr; continue; }
  const auto& w = shared_->windows[i];
  const auto distribution = [&](const Measurement::Samples& sample, std::uint64_t threshold) -> nlohmann::json {
   const auto count = sample.count.load();
   if (count > sample.ns.size()) return {{"count",count},{"overflow",true}};
   std::vector<std::uint64_t> values(sample.ns.begin(), sample.ns.begin() + count);
   auto summary = duration_summary_ns(values,threshold);
   summary["overflow"] = false;
   return summary;
  };
  if (screen_pack_) {
   const auto& sample = screen_pack_->windows[i];
   auto& pack = probe["screen_pack"];
   if (sample.count.load()) {
    pack = distribution(sample,0);
    pack["scope"] = "DMA-BUF uses GL_TIME_ELAPSED for the packing draw. SHM uses host monotonic time for packing rows.";
   }
  }
  w.durations.for_each([&](auto metric, const Measurement::Samples& sample) {
   probe[metric.name] = distribution(sample, measures_source_age(metric.value) ? period : 0);
  });
  w.counters.for_each([&](auto metric, const auto& counter) { probe[metric.name] = counter.load(); });
  const auto& notifications = capture_->windows.at(i);
  const auto count = notifications.count.load();
  auto& summary = probe["v4l2_dequeue_to_exact_ingress_acquisition"];
  if (!count) summary = {{"count",0},{"unavailable","no matching dequeue and acquisition samples"}};
  else if (count > notifications.ns.size()) summary = {{"overflow",true},{"count",count}};
  else {
   std::vector<std::uint64_t> values(notifications.ns.begin(), notifications.ns.begin()+count);
   summary = duration_summary_ns(values,period);
   summary["deadline_misses"] = summary.at("older_than_period");
   summary["threshold_ns"] = period;
   summary["overflow"] = false;
   summary["scope"] = "Userspace dequeue to acquisition of the same frame; deadline is one negotiated delivery period";
  }
  if (direct_requested()) {
   const auto& usb=usb_->windows.at(i);
   auto& intervals=probe["usb"];
   intervals={{"frames",usb.frames.load()},{"drops",usb.drops.load()},{"corrupt",usb.corrupt.load()},{"writer_bytes",usb.bytes.load()}};
   if(usb.minimum_unreaped.load()!=UINT32_MAX) intervals["submitted_unreaped_after_reap"]={{"minimum",usb.minimum_unreaped.load()},{"maximum",usb.maximum_unreaped.load()}};
   intervals["uvc_device_clock"]={{"frames_with_pts",usb.pts_frames.load()},{"frames_with_scr",usb.scr_frames.load()},
    {"last_pts",usb.pts_frames.load()?nlohmann::json(usb.last_pts.load()):nlohmann::json(nullptr)},
    {"last_scr",usb.scr_frames.load()?nlohmann::json(usb.last_scr.load()):nlohmann::json(nullptr)},
    {"last_usb_sof",usb.scr_frames.load()?nlohmann::json(usb.last_sof.load()):nlohmann::json(nullptr)},{"host_correlation",nullptr}};
   usb.work.for_each([&](auto kind,const Measurement::Rectangles& work) {
    intervals["work"][kind.name]={{"bytes",work.bytes.load()},{"operations",work.count.load()}};
   });
   usb.timing.for_each([&](auto metric,const Measurement::Samples& sample){
    const auto count=sample.count.load();
    if(count>sample.ns.size()) intervals[metric.name]={{"count",count},{"overflow",true}};
    else {
     std::vector<std::uint64_t> values(sample.ns.begin(),sample.ns.begin()+count);
     intervals[metric.name]=duration_summary_ns(values);
     intervals[metric.name]["overflow"]=false;
    }
    using enum backend::media::live::performance::UsbDuration;
    if(metric.value==write_before_final_request || metric.value==physical_completion_before_final_request)
     intervals[metric.name]["positive"]=metric.value==write_before_final_request?usb.early_submissions.load():usb.early_completions.load();
   });
  }
  auto& copies = probe["copies"];
  w.copies.for_each([&](auto metric, const Measurement::Rectangles& copied) {
   const auto bytes = copied.bytes.load(), count = copied.count.load();
   auto& observation = copies[metric.name];
   observation = {{"bytes",bytes},{"rectangles",count}};
   using enum backend::media::live::performance::CopyMetric;
   if (screen_pack_ && (metric.value == screen_shm_h2d || metric.value == screen_dma_d2d))
    observation["mean_active_bytes_per_copy"] = count ? nlohmann::json(double(bytes) / double(count)) : nlohmann::json(nullptr);
  });
  row["display_evidence"] = display_evidence(probe, row.at("browser").at("product").at("display_clock"),direct_requested() || std::getenv("MMLTK_COMPARE_USB"));
 }
 result.erase(std::remove_if(result.begin(),result.end(),[](const auto& row){return row.at("stage")=="withheld-control";}),result.end());
 return result;
}
}
