#include "performance_audit.h"
#include "backend/media/live/live_analysis_measurement.h"
#include "backend/media/live/live_dispatch.h"
#include "backend/media/live/live_capture_geometry.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <cuda.h>
#include "backend/ml/runtime/analysis_ranking.h"
#include "common/io/file_digest.h"
#include "common/types/string_utils.h"
#include "common/types/byte_encoding.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "audits/surface_audit.h"
#include "audit_facts.h"
#include "controller/contracts/visual_source.h"
#include "backend/media/capture/capture_transport.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "test_support/profile/sample_quantiles.h"
#include "common/io/scoped_fd.h"
#include "common/system/capture_placement_protocol.h"
#include "common/system/time_utils.h"
#include "common/system/cpu_partition.h"
#include "common/system/cpu_affinity.h"
#include "common/system/capture_worker_placement.h"
#include "pch_linux.h"
#include "frameworks/process/subprocess_utils.h"
#include "pch_std.h"
#include <sys/ioctl.h>
#include "backend/media/capture/video_device_inventory.h"

namespace mmltk::acceptance::wayland {
namespace {
using backend::media::capture::CaptureTransport;
using common::types::parse_integer;

bool usb_transport(CaptureTransport transport) {
  return transport != CaptureTransport::Auto && transport != CaptureTransport::V4l2;
}

CaptureTransport requested_transport() {
  const auto transport = backend::media::capture::selected_transport(
      CaptureTransport::Auto, std::getenv("MMLTK_CAPTURE_TRANSPORT"));
  return transport == CaptureTransport::Auto ? CaptureTransport::V4l2 : transport;
}

std::filesystem::path observed_cgroup(int tid) {
  try {
    return common::system::unified_cgroup(tid);
  } catch (const std::exception&) {
    return {};
  }
}

std::uint64_t cgroup_cpu_us() {
  const auto cgroup = observed_cgroup(::gettid());
  if (cgroup.empty())
    return 0;
  std::ifstream input(cgroup / "cpu.stat");
  std::string key;
  std::uint64_t value{};
  while (input >> key >> value)
    if (key == "usage_usec")
      return value;
  return 0;
}

nlohmann::json negotiated_screen_mode(
    const backend::media::capture::test_support::ScreenFixtureMode& mode) {
  const auto& format = mode.format;
  return {
    {"transport", format.modifier ? "dma-buf" : "shm"},
    {"spa_video_format", format.spa_format},
    {"modifier", format.modifier ? nlohmann::json(*format.modifier) : nlohmann::json(nullptr)},
    {"planes", mode.planes},
    {"rate", {format.rate.numerator, format.rate.denominator}},
    {"geometry", {format.width, format.height}}};
}
}  // namespace

std::optional<WorkloadIssue> WorkloadIssue::prefer(std::optional<WorkloadIssue> first,
                                                   std::optional<WorkloadIssue> next) {
  if (!first)
    return next;
  if (!next)
    return first;
  const auto rank = [](const WorkloadIssue& issue) {
    // An inspector's own failure outranks a malformed reply, then an absent layout.
    const unsigned detail = issue.kind != WorkloadIssueKind::inspection_failure || !issue.inspector
                                ? 0
                            : issue.inspector->contains("instrumentation_error") ? 2
                                                                                 : 1;
    return std::pair{classification(issue.kind).priority, detail};
  };
  if (rank(*next) > rank(*first))
    return next;
  return first;
}

nlohmann::json WorkloadIssue::report() const {
  nlohmann::json result{{"workload_issue", frameworks::reflection::enum_name(kind)},
                        {"reason", reason}};
  if (inspector)
    result["inspector"] = *inspector;
  return result;
}

std::optional<WorkloadIssue> PerformanceAudit::inspector_failure(
    const nlohmann::json& observation) {
  const auto error = observation.find("instrumentation_error");
  if (error == observation.end()) {
    const auto unavailable = observation.find("instrumentation_unavailable");
    if (unavailable == observation.end())
      return {};
    if (!unavailable->is_string() || unavailable->get_ref<const std::string&>().empty())
      return WorkloadIssue{WorkloadIssueKind::inspection_failure,
                           "Malformed inspector endpoint availability", std::optional{observation}};
    return WorkloadIssue{WorkloadIssueKind::endpoint_missing, unavailable->get<std::string>(),
                         std::optional{observation}};
  }
  std::string reason = error->is_string() ? error->get<std::string>() : error->dump();
  for (auto field : {"setup_stage", "setup_errno", "command_status", "output"}) {
    const auto detail = observation.find(field);
    if (detail != observation.end())
      reason += " [" + std::string(field) + "=" + detail->dump() + "]";
  }
  return WorkloadIssue{WorkloadIssueKind::inspection_failure, std::move(reason),
                       std::optional{observation}};
}

nlohmann::json PerformanceAudit::screen_mode(
    const backend::media::capture::test_support::ScreenFixtureObservations& facts) {
  const auto* mode = facts.active_mode();
  return mode ? negotiated_screen_mode(*mode) : nlohmann::json(nullptr);
}

nlohmann::json PerformanceAudit::screen_observation(
    const backend::media::capture::test_support::ScreenFixtureObservations& facts) {
  const auto encode = [](const auto& mode) {
    return mode ? negotiated_screen_mode(*mode) : nlohmann::json(nullptr);
  };
  return {{"negotiated", encode(facts.negotiation.last_format)},
          {"last_granted", encode(facts.negotiation.last_granted)},
          {"format_current", facts.negotiation.format_current},
          {"streaming", facts.producer_streaming},
          {"registered", facts.producer_registered},
          {"producer_error", facts.producer_error},
          {"mode_changes", facts.negotiation.changes},
          {"published", facts.published},
          {"recycled", facts.recycled},
          {"allocations", facts.allocations},
          {"source_ticks", facts.source_ticks},
          {"served_ticks", facts.served_ticks},
          {"missed_ticks", facts.missed_ticks},
          {"format_offers", facts.format_offers},
          {"calls", facts.calls},
          {"request_closes", facts.request_closes},
          {"session_closes", facts.session_closes},
          {"monitor_selections", facts.monitor_selections},
          {"targeted_by_serial", facts.targeted_by_serial}};
}

void PerformanceAudit::unavailable(const nlohmann::json& facts) {
  if (const char* path = std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT")) {
    std::ofstream file(path);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << facts.dump(2) << '\n';
  }
}

bool PerformanceAudit::unsupported_faster_mode(
    const backend::media::capture::test_support::MonitorPattern& request,
    const backend::media::capture::test_support::ScreenFixtureObservations& observed,
    bool explicit_rate, bool admitted) {
  using backend::media::capture::SourceRate;
  const auto* granted = observed.active_mode();
  if (explicit_rate || admitted || !granted || !observed.producer_error.empty() ||
      request.render_node.empty() || request.rate.normalized_cap() != SourceRate{240, 1})
    return false;
  const auto& mode = granted->format;
  return mode.modifier && mode.spa_format == request.layout().spa_format &&
         mode.width == request.width && mode.height == request.height && mode.rate.numerator &&
         mode.rate.denominator && mode.rate.numerator < 240ULL * mode.rate.denominator;
}

std::optional<WorkloadIssue> PerformanceAudit::screen_issue(
    const backend::media::capture::test_support::MonitorPattern& requested,
    const backend::media::capture::test_support::ScreenFixtureObservations& observed,
    const backend::media::capture::test_support::ScreenFixtureNegotiation* admitted,
    bool require_mode) {
  if (!observed.producer_error.empty())
    return WorkloadIssue{WorkloadIssueKind::capture_loss, observed.producer_error};
  if (!require_mode)
    return {};
  const auto* mode = observed.active_mode();
  if (!mode)
    return WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                         "No active negotiated private monitor configuration"};
  if (admitted &&
      (admitted->changes != observed.negotiation.changes || admitted->last_granted != *mode))
    return WorkloadIssue{WorkloadIssueKind::mode_changed,
                         "Private monitor configuration changed after preview admission"};
  const auto& format = mode->format;
  if (!admitted && !requested.render_node.empty() && !format.modifier)
    return WorkloadIssue{WorkloadIssueKind::admission_unavailable,
                         "Private monitor negotiated SHM for the requested DMA-BUF workload"};
  if (format.modifier.has_value() != !requested.render_node.empty() ||
      format.spa_format != requested.layout().spa_format ||
      format.rate != requested.rate.normalized_cap() || format.width != requested.width ||
      format.height != requested.height)
    return WorkloadIssue{WorkloadIssueKind::mode_changed,
                         "Private monitor transport, pixel layout, rate or dimensions differ from "
                         "the requested workload"};
  return {};
}

std::optional<WorkloadIssue> PerformanceAudit::process_issue(int status, bool requested_shutdown) {
  if (requested_shutdown && status == 0)
    return {};
  const auto reason = WIFEXITED(status)     ? "exit status " + std::to_string(WEXITSTATUS(status))
                      : WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status))
                                            : "wait status " + std::to_string(status);
  return WorkloadIssue{WorkloadIssueKind::capture_loss,
                       "Packaged browser host terminated with " + reason};
}

std::optional<WorkloadIssue> PerformanceAudit::live_issue(const nlohmann::json& state,
                                                          bool expect_running) {
  if (state.contains("model") && state.at("model") == "Model failed")
    return WorkloadIssue{WorkloadIssueKind::model_failure, "Live model preparation failed"};
  if (expect_running && ((state.contains("stopped") && state.at("stopped") == true) ||
                         (state.contains("model") && state.at("model") == "Stopping Live…")))
    return WorkloadIssue{WorkloadIssueKind::capture_loss,
                         "Live capture stopped during the active workload"};
  if (!state.contains("truncated") || !state.contains("model") || !state.contains("stopped"))
    return WorkloadIssue{WorkloadIssueKind::inspection_failure,
                         "Live inspector did not return the workload layout"};
  if (state.at("truncated") == true)
    return WorkloadIssue{WorkloadIssueKind::inspection_failure, "Incomplete Live inspector layout",
                         std::optional{state}};
  return {};
}

PerformanceAudit::TimingCard PerformanceAudit::timing_card(const nlohmann::json& tree) try {
  if (auto issue = inspector_failure(tree))
    throw *issue;
  nlohmann::json result = {{"observed_ns", common::system::steady_clock_now_ns()},
                           {"last_frame_window", nullptr},
                           {"rows", nlohmann::json::object()}};
  const auto& nodes = tree.at("nodes").get_ref<const nlohmann::json::array_t&>();
  for (std::size_t j = 0; j < nodes.size(); ++j) {
    const auto& label = nodes[j];
    if (label.at("kind") != "text" || !label.at("text").is_string() || j + 1 == nodes.size())
      continue;
    const auto& amount = nodes[j + 1];
    if (label.at("text").get<std::string>().starts_with("Last ") &&
        label.at("text").get<std::string>().ends_with(" frames"))
      result["last_frame_window"] = label.at("text");
    if (amount.at("kind") != "text" || amount.at("parent") != label.at("parent"))
      continue;
    auto parent = label.at("parent");
    for (std::size_t depth = 0; !parent.is_null(); ++depth) {
      if (!parent.is_number_unsigned() && (!parent.is_number_integer() || parent < 0))
        throw WorkloadIssue{WorkloadIssueKind::inspection_failure,
                            "Invalid timing-card parent index", std::optional{tree}};
      const auto index = parent.get<std::uint64_t>();
      if (index >= nodes.size() || depth >= nodes.size())
        throw WorkloadIssue{WorkloadIssueKind::inspection_failure, "Invalid timing-card ancestry",
                            std::optional{tree}};
      const auto& ancestor = nodes[index];
      if (ancestor.at("id") == "live.card.ttd")
        break;
      parent = ancestor.at("parent");
    }
    if (!parent.is_null())
      result["rows"][label.at("text").get<std::string>()] = amount.at("text");
  }
  // These labels and rounded values are the external product interface in both immutable packages.
  const auto& rows = result.at("rows");
  const auto number = [&](const char* label, std::string_view unit) -> nlohmann::json {
    const auto it = rows.find(label);
    if (it == rows.end() || it->is_null())
      return nullptr;
    auto value = it->get<std::string>();
    if (value.starts_with("≈ "))
      value.erase(0, std::string("≈ ").size());
    if (value == "—")
      return nullptr;
    if (!value.ends_with(unit))
      throw WorkloadIssue{WorkloadIssueKind::inspection_failure,
                          std::string("Invalid timing-card unit in ") + label + ": " + value,
                          std::optional{tree}};
    value.resize(value.size() - unit.size());
    double parsed{};
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(parsed))
      throw WorkloadIssue{WorkloadIssueKind::inspection_failure,
                          std::string("Invalid timing-card number in ") + label + ": " + value,
                          std::optional{tree}};
    return parsed;
  };
  auto values = nlohmann::json::object();
  values["capture_to_gpu_rolling_ms"] = number("Capture → GPU", " ms");
  values["capture_rolling_fps"] = number("Capture", " FPS");
  values["initial_decision_rolling_fps"] = number("Initial decision", " FPS");
  values["product_rolling_fps"] = number("Producer ready", " FPS");
  values["source_to_product_rolling_ms"] = number("Source → producer ready", " ms");
  values["arrival_interval_2s_ms"] = number("Time between frames", " ms");
  values["product_to_display_2s_ms"] = number("Time to screen", " ms");
  const auto budget = number("Frame budget post display", " ms");
  const auto& interval = values.at("arrival_interval_2s_ms");
  values["arrival_to_display_2s_ms"] =
      interval.is_number() && budget.is_number()
          ? nlohmann::json(interval.get<double>() - budget.get<double>())
          : nlohmann::json(nullptr);
  const std::string_view display_clock =
      values.at("arrival_to_display_2s_ms").is_number()
          ? (rows.at("Frame budget post display").get<std::string>().starts_with("≈") ? "estimated"
                                                                                      : "confirmed")
          : "unavailable";
  auto counters = nlohmann::json::object();
  for (const auto& [label, key] : {std::pair{"Capture drops", "capture_drops"},
                                   {"GPU drops", "gpu_drops"},
                                   {"Model drops", "model_drops"},
                                   {"Consumer drops", "consumer_drops"}}) {
    counters[key] = number(label, "");
  }
  return {std::move(result), std::move(values), std::move(counters), display_clock};
} catch (const nlohmann::json::exception& error) {
  throw WorkloadIssue{WorkloadIssueKind::inspection_failure, error.what(), std::optional{tree}};
}

std::optional<WorkloadIssue> PerformanceAudit::observe_layout(const nlohmann::json& layout,
                                                              bool screen, bool include_rates,
                                                              bool expect_running,
                                                              nlohmann::json& state) {
  state = nullptr;
  auto issue = inspector_failure(layout);
  if (!layout.contains("nodes") || !layout.at("nodes").is_array())
    return WorkloadIssue::prefer(std::move(issue), live_issue(state, expect_running));
  try {
    const auto& nodes = layout.at("nodes");
    const auto has = [&](const char* id, const char* kind = "container") {
      return std::ranges::any_of(
          nodes, [&](const auto& n) { return n.at("id") == id && n.at("kind") == kind; });
    };
    nlohmann::json result{{"running", has("live.primary.stop")},
                          {"stopped", has("live.primary.start")},
                          {"model", nullptr},
                          {"editing", has("live.crop.apply")},
                          {"processing", has("live.crop.begin")},
                          {"apply_enabled", has("live.crop.apply", "focusable")},
                          {"hold_drawn_enabled", has("live.sample.hold", "focusable")},
                          {"resume_enabled", has("live.sample.resume", "focusable")},
                          {"held", false},
                          {"waiting_for_held_draw", false},
                          {"truncated", layout.at("truncated")},
                          {"source_extent", nullptr},
                          {"source_label", nullptr},
                          {"image_bounds", nullptr},
                          {"selection_bounds", nullptr},
                          {"submissions", layout.value("submissions", nlohmann::json(nullptr))}};
    for (const auto& node : nodes) {
      if (node.at("id") == "live.crop.image")
        result["image_bounds"] = node.at("bounds");
      if (node.at("id") == "live.crop.rectangle")
        result["selection_bounds"] = node.at("bounds");
      if (node.at("kind") != "text" || !node.at("text").is_string())
        continue;
      const auto& label = node.at("text").get_ref<const std::string&>();
      if (label == "Model ready" || label == "Model failed" || label == "Preparing model…" ||
          label == "Model disabled" || label == "Stopping Live…")
        result["model"] = label;
      if (label == "Held")
        result["held"] = true;
      if (label == "Waiting for the held frame to be drawn")
        result["waiting_for_held_draw"] = true;
      if (label.starts_with("Screen · ") || label.starts_with("Capture resolution · ")) {
        result["source_label"] = label;
        result["source_extent"] = PerformanceAudit::source_extent(label, screen);
      }
    }
    state = std::move(result);
    issue = WorkloadIssue::prefer(std::move(issue), live_issue(state, expect_running));
    if (include_rates) {
      const auto card = timing_card(layout);
      state["initial_decision_fps"] = card.values.at("initial_decision_rolling_fps");
      state["producer_ready_fps"] = card.values.at("product_rolling_fps");
    }
    return issue;
  } catch (const WorkloadIssue& malformed) {
    return WorkloadIssue::prefer(std::move(issue), malformed);
  } catch (const nlohmann::json::exception& error) {
    return WorkloadIssue::prefer(
        std::move(issue),
        WorkloadIssue{WorkloadIssueKind::inspection_failure, error.what(), std::optional{layout}});
  }
}

nlohmann::json PerformanceAudit::source_extent(std::string_view label, bool screen) {
  const std::string_view prefix = screen ? "Screen · " : "Capture resolution · ";
  constexpr std::string_view times = " × ";
  if (!label.starts_with(prefix))
    return nullptr;
  label.remove_prefix(prefix.size());
  const auto split = label.find(times);
  if (split == label.npos)
    return nullptr;
  const auto w = parse_integer<std::uint32_t>(label.substr(0, split)),
             h = parse_integer<std::uint32_t>(label.substr(split + times.size()));
  if (!w || !h || !*w || !*h)
    return nullptr;
  return {*w, *h};
}

nlohmann::json PerformanceAudit::observed_crop(const nlohmann::json& editor) {
  const auto &extent = editor.at("source_extent"), &image = editor.at("image_bounds"),
             &selection = editor.at("selection_bounds");
  if (extent.size() != 2 || image.size() != 4 || selection.size() != 4)
    return nullptr;
  const auto& regions = editor.at("regions");
  const auto ordinal = editor.value("selected_region", 0u);
  if (!regions.is_array() || ordinal >= regions.size() ||
      (!editor.contains("selected_region") && regions.size() != 1))
    return nullptr;
  for (std::size_t i = 0; i < regions.size(); ++i)
    if (regions[i] != "live.crop.select." + std::to_string(i))
      return nullptr;
  std::array<std::int64_t, 4> crop{};
  const auto& fields = editor.at("fields");
  for (unsigned axis = 0; axis < 2; ++axis) {
    const auto size =
        parse_integer<std::uint32_t>(fields.value(axis ? "height" : "width", std::string{}));
    const auto offset = parse_integer<std::int32_t>(fields.value(axis ? "y" : "x", std::string{}));
    const auto source = extent.at(axis).get<std::uint32_t>();
    if (!size || !*size || *size > source || !offset)
      return nullptr;
    const auto room = source - *size;
    const auto origin = std::int64_t(room / 2) + *offset;
    if (origin < 0 || origin > room)
      return nullptr;
    const auto scale = image.at(axis + 2).get<double>() / source;
    if (scale <= 0 ||
        std::abs(selection.at(axis).get<double>() -
                 (image.at(axis).get<double>() + static_cast<double>(origin) * scale)) > 0.05 ||
        std::abs(selection.at(axis + 2).get<double>() - *size * scale) > 0.05)
      return nullptr;
    crop[axis] = origin;
    crop[axis + 2] = *size;
  }
  return crop;
}

CanvasSubmission CanvasSubmission::from_words(const nlohmann::json& words) {
  if (!words.is_array() || words.size() != 9)
    return {};
  for (const auto& word : words)
    if (!word.is_number_integer() || word < 0 || word > UINT32_MAX)
      return {};
  const auto pair = [&](unsigned i) {
    return (words.at(i).get<std::uint64_t>() << 32) | words.at(i + 1).get<std::uint32_t>();
  };
  const CanvasSubmission mark{pair(0), pair(2), pair(4), pair(6)};
  return mark.session && mark.revision && mark.publication ? mark : CanvasSubmission{};
}

bool PerformanceAudit::advancing_analysis(const nlohmann::json& previous,
                                          const nlohmann::json& current) {
  const auto analyzed = [](const nlohmann::json& state) {
    return state.at("model") == "Model ready" && state.at("running") == true &&
           state.at("editing") == false && state.at("processing") == true &&
           state.at("hold_drawn_enabled") == true &&
           state.at("submissions").at("capture_changed") == false &&
           state.at("initial_decision_fps").is_number() &&
           state.at("initial_decision_fps").get<double>() > 0 &&
           state.at("producer_ready_fps").is_number() &&
           state.at("producer_ready_fps").get<double>() > 0;
  };
  if (!analyzed(previous) || !analyzed(current) || previous.at("source_extent").is_null() ||
      previous.at("source_extent") != current.at("source_extent"))
    return false;
  const auto a = CanvasSubmission::from_words(previous.at("submissions").at("last")),
             b = CanvasSubmission::from_words(current.at("submissions").at("last"));
  return a.same_capture(b) && b.revision > a.revision;
}

bool PerformanceAudit::held_selection(const nlohmann::json& state, CanvasSubmission capture) {
  const auto& marks = state.at("submissions");
  const auto first = CanvasSubmission::from_words(marks.at("first")),
             last = CanvasSubmission::from_words(marks.at("last"));
  return state.at("running") == true && state.at("processing") == true &&
         state.at("held") == true && state.at("resume_enabled") == true &&
         state.at("waiting_for_held_draw") == false && first.same_capture(capture) &&
         first.same_capture(last) && marks.at("before_layout") != 0 &&
         marks.at("after_layout") != 0 && marks.at("capture_changed") == false &&
         marks.at("revision_changed") == false && first.revision == last.revision;
}

namespace {
constexpr auto live_source =
    controller::presentation_source_session(controller::PresentationSourceKind::Live);

bool page_count(const nlohmann::json& value) {
  // Counters and local identities arrive as JavaScript Numbers. Larger integral
  // values cannot distinguish adjacent observations on the producer.
  return value.is_number_integer() &&
         (value.is_number_unsigned() || value.get<std::int64_t>() >= 0) &&
         value.get<std::uint64_t>() <= (1ULL << 53) - 1;
}

bool page_time(const nlohmann::json& value) {
  return value.is_number() && std::isfinite(value.get<double>()) && value.get<double>() >= 0;
}

bool valid_canvas_product(const nlohmann::json& product) {
  const auto kind = scalar(product, "kind");
  const auto run = parse_integer<std::uint64_t>(textual(product, "run")),
             sequence = parse_integer<std::uint64_t>(textual(product, "sequence"));
  return product.is_object() &&
         std::ranges::any_of(controller::presentation_source_metadata,
                             [&](const auto& source) { return kind && source.session == kind; }) &&
         product.at("kind").is_string() && product.at("source").is_string() &&
         product.at("publication").is_string() && scalar(product, "source") &&
         scalar(product, "publication") && run && sequence &&
         (kind != live_source || ((*run == 0U) == (*sequence == 0U))) &&
         SurfaceAudit::valid_identity(textual(product, "arena")) &&
         SurfaceAudit::valid_identity(textual(product, "backing")) &&
         product.at("slot").is_number_integer() && product.at("slot") >= 0 &&
         product.at("slot") <= 1 &&
         (!product.contains("fd_verified") || product.at("fd_verified").is_boolean()) &&
         (!product.contains("control") || product.at("control").is_string());
}

bool matches_mark(const nlohmann::json& product, CanvasSubmission mark) {
  return mark.revision && scalar(product, "kind") == live_source &&
         scalar(product, "run") == mark.session && scalar(product, "source") == mark.revision &&
         scalar(product, "publication") == mark.publication;
}
}  // namespace

void PerformanceAudit::finish_workspace_encoder(nlohmann::json& observation, double expected_scale,
                                                std::optional<CanvasSubmission> held) try {
  if (auto failure = inspector_failure(observation))
    throw *failure;
  const auto invalid = [&](const char* reason) {
    throw WorkloadIssue{WorkloadIssueKind::inspection_failure, reason, std::optional{observation}};
  };
  if (!observation.is_object() || !observation.at("frames").is_array())
    invalid("Canvas observation requires a frames array");
  const auto& scale = observation.at("device_pixel_ratio");
  if (!scale.is_number() || !std::isfinite(expected_scale) || expected_scale <= 0 ||
      scale != expected_scale)
    invalid("Unexpected canvas observation scale");
  // Publish derived fields only after the entire raw reply has been checked.
  auto annotations = nlohmann::json::array();
  bool observed = false, separate = false;
  const auto identity = [](const nlohmann::json& value) {
    return page_count(value) && value != 0;
  };
  for (const auto& frame : observation.at("frames")) {
    const auto& passes = frame.at("pass_records");
    const auto& submission = frame.at("submission");
    const auto& texture = frame.at("canvas_texture_at_submit");
    if (!passes.is_array() || !(submission.is_null() || identity(submission)) ||
        !(texture.is_null() || identity(texture)))
      invalid("Invalid canvas pass list or submission identity");
    const auto duration = frame.find("encode_ms"), submitted_at = frame.find("submitted_at");
    if (duration != frame.end() && !duration->is_null() && !page_time(*duration))
      invalid("Invalid canvas encoding interval");
    if (submitted_at != frame.end() && !(submission.is_null() && submitted_at->is_null()) &&
        !page_time(*submitted_at))
      invalid("Invalid canvas submission time");
    const bool observed_submit = !submission.is_null() && !texture.is_null();
    CanvasSubmission mark{};
    if (const auto words = frame.find("canvas_mark"); words != frame.end() && !words->is_null()) {
      mark = CanvasSubmission::from_words(*words);
      if (!mark.revision)
        invalid("Malformed submitted canvas mark");
    }
    const auto selected = frame.find("selected_draw");
    if (selected != frame.end() && (!selected->is_array() || selected->size() != 2 ||
                                    !std::ranges::all_of(*selected, page_count)))
      invalid("Invalid submitted draw coordinates");
    const nlohmann::json *marked_product = nullptr, *selected_product = nullptr;
    const bool per_draw = !passes.empty() && passes.front().contains("products");
    std::uint64_t image_passes = 0, image_draws = 0, inline_draws = 0, canvas_draws = 0,
                  product_count = 0;
    bool separate_on_canvas = false;
    for (std::size_t pass_index = 0; pass_index < passes.size(); ++pass_index) {
      const auto& pass = passes.at(pass_index);
      const auto &label = pass.at("label"), &count = pass.at("image_draws"),
                 &target = pass.at("canvas_target");
      if (!label.is_string() || !count.is_number_integer() || count < 0 || count > UINT32_MAX ||
          (!target.is_null() &&
           (!identity(target.at("texture")) || !identity(target.at("view")) ||
            ((per_draw || target.contains("attachment")) && target.at("attachment") != "color" &&
             target.at("attachment") != "resolve"))))
        invalid("Invalid canvas pass, draw count or attachment");
      const bool dedicated = label == "mmltk presentation pass",
                 inline_pass = label == "iced_wgpu render pass";
      const auto draws = count.get<std::uint32_t>();
      image_passes += dedicated;
      image_draws += draws;
      if (inline_pass)
        inline_draws += draws;
      const bool on_canvas =
          observed_submit && !target.is_null() && target.at("texture") == texture;
      if (pass.contains("products") != per_draw)
        invalid("Incomplete per-pass workspace product observation");
      if (const auto products = pass.find("products"); products != pass.end()) {
        if (!products->is_array() || products->size() > draws ||
            (submission.is_null() && !products->empty()))
          invalid("Invalid submitted products for the recorded pass");
        product_count += products->size();
        for (std::size_t index = 0; index < products->size(); ++index) {
          const auto& product = products->at(index);
          if (!valid_canvas_product(product) || !product.contains("fd_verified") ||
              !product.contains("control"))
            invalid("Malformed submitted workspace product");
          if (!on_canvas)
            continue;
          if (matches_mark(product, mark))
            marked_product = &product;
          if (selected != frame.end() && selected->at(0) == pass_index && selected->at(1) == index)
            selected_product = &product;
        }
      }
      if (!on_canvas)
        continue;
      canvas_draws += draws;
      separate_on_canvas |= dedicated || (draws && !inline_pass);
    }
    // A buffer outside the synchronous product hook can have zero products.
    // Once callbacks are observed, each counted workspace draw must have its own.
    if (product_count && product_count != image_draws)
      invalid("Incomplete submitted workspace draw associations");
    if (const auto legacy = frame.find("product"); legacy != frame.end()) {
      if (per_draw || selected != frame.end() || !valid_canvas_product(*legacy))
        invalid("Malformed singular workspace product");
      // The old observer saved one product from a draw on the submitted canvas.
      if (canvas_draws == 1) {
        selected_product = &*legacy;
        if (matches_mark(*legacy, mark))
          marked_product = &*legacy;
      }
    }
    if (selected != frame.end() && !selected_product)
      invalid("Selected workspace draw has no submitted canvas product");
    const auto* product = selected_product ? selected_product : marked_product;
    annotations.push_back({{"passes", passes.size()},
                           {"image_passes", image_passes},
                           {"image_draws", image_draws},
                           {"inline_draws", inline_draws},
                           {"canvas_image_draws", canvas_draws},
                           {"canvas_product", product ? *product : nlohmann::json(nullptr)}});
    if (!canvas_draws)
      continue;
    if (duration == frame.end() || duration->is_null())
      invalid("Submitted canvas command buffer lacks its encoding interval");
    if (held) {
      const bool matches =
          marked_product && mark.same_capture(*held) && mark.revision == held->revision;
      annotations.back()["held_sample_matched"] = matches;
      if (!matches)
        continue;
    }
    observed = true;
    separate |= separate_on_canvas;
  }
  auto& frames = observation.at("frames");
  for (std::size_t i = 0; i < frames.size(); ++i)
    frames[i].update(annotations[i]);
  observation["all_canvas_draws_inline"] =
      observed ? nlohmann::json(!separate) : nlohmann::json(nullptr);
} catch (const nlohmann::json::exception& error) {
  throw WorkloadIssue{WorkloadIssueKind::inspection_failure, error.what(),
                      std::optional{observation}};
}

void PerformanceAudit::finish_control_canvas(nlohmann::json& raw, CanvasSubmission expected) try {
  if (auto failure = inspector_failure(raw))
    throw *failure;
  const auto invalid = [&](const char* reason) {
    throw WorkloadIssue{WorkloadIssueKind::inspection_failure, reason, std::optional{raw}};
  };
  if (!raw.is_object())
    invalid("Control interval requires a browser observation object");
  for (const auto key : {"withheld", "blocked_writes", "bytes"})
    if (!page_count(raw.at(key)))
      invalid("Invalid control interval counter");
  if (!raw.at("overflow").is_boolean())
    invalid("Invalid control interval overflow status");
  const auto& scale = raw.at("device_pixel_ratio");
  const auto &close_time = raw.at("closed_at"), &restore_time = raw.at("restored_at");
  if (!scale.is_number() || !page_time(close_time) || !page_time(restore_time) ||
      restore_time < close_time)
    invalid("Invalid control interval scale or time boundaries");
  const auto closed = close_time.get<double>(), restored = restore_time.get<double>();
  const auto& peers = raw.at("peer_history");
  if (!peers.is_array() || !std::ranges::all_of(peers, [](const nlohmann::json& peer) {
        return peer.is_string() &&
               parse_integer<std::uint64_t>(peer.get_ref<const std::string&>()).has_value();
      }))
    invalid("Malformed control peer history");
  const auto& frames = raw.at("frames");
  if (!frames.is_array())
    invalid("Control interval requires submitted frames");
  std::uint64_t last_serial = 0;
  double last_submit_time = 0;
  for (const auto& frame : frames) {
    if (!frame.contains("canvas_mark") || frame.at("canvas_mark").is_null())
      continue;
    // This observer is called once per marked, accepted command buffer and
    // collects the entire interval on one queue hook, including offscreen marks.
    const auto &serial = frame.at("submission"), &time = frame.at("submitted_at");
    if (!page_count(serial) || serial.get<std::uint64_t>() <= last_serial || !page_time(time) ||
        time.get<double>() < last_submit_time)
      invalid(
          "Marked control submissions require strictly increasing serials and ordered timestamps");
    last_serial = serial.get<std::uint64_t>();
    last_submit_time = time.get<double>();
  }
  // Derive from the validated interval and commit only after its encoder
  // evidence has also passed. Errors always carry the original browser return.
  auto observation = raw;
  finish_workspace_encoder(observation, scale.get<double>(), {});
  const auto original = std::to_string(expected.peer);
  bool changed = peers.size() != 3U || peers.at(0) != original || peers.at(1) != "0" ||
                 peers.at(2) == original;
  const auto replacement =
      changed ? 0U : parse_integer<std::uint64_t>(peers.at(2).get<std::string>()).value_or(0U);
  changed |= !replacement || !expected.peer;
  std::array<unsigned, 3> progress{};
  std::array<std::uint64_t, 3> previous_sequence{};
  std::set<std::string> arenas;
  std::map<std::pair<std::string, unsigned>, std::uint64_t> slots;
  std::optional<std::uint64_t> lifetime;
  unsigned marks = 0, advances = 0, previous_phase = 0;
  bool reused = false;
  std::uint64_t revision = 0, sequence = 0, publication = 0;
  observation["first"] = observation["last"] = nullptr;
  for (const auto& frame : observation.at("frames")) {
    if (frame.at("canvas_image_draws") == 0 || !frame.contains("canvas_mark") ||
        frame.at("canvas_mark").is_null())
      continue;
    const auto& words = frame.at("canvas_mark");
    const auto mark = CanvasSubmission::from_words(words);
    const auto at = frame.at("submitted_at").get<double>();
    const auto phase = mark.peer == expected.peer ? 0U : mark.peer == 0U ? 1U : 2U;
    changed |= phase < previous_phase || (phase == 1U && at < closed) ||
               (phase == 2U && (mark.peer != replacement || at < restored));
    // Closing a WebSocket is asynchronous. A last submission on the old peer
    // during close cannot count as progress during the withheld-before-close interval.
    const auto& product = frame.at("canvas_product");
    if (product.is_null() || !matches_mark(product, mark) || !product.value("fd_verified", false)) {
      changed = true;
      continue;
    }
    const auto capture_sequence = scalar(product, "sequence"),
               transfer = scalar(product, "publication");
    const auto arena = product.at("arena").get<std::string>();
    const auto slot = product.at("slot").get<unsigned>();
    changed |= mark.session != expected.session || mark.revision < revision ||
               capture_sequence < sequence || transfer < publication;
    if (!lifetime)
      lifetime = words.at(8).get<std::uint64_t>();
    changed |= words.at(8) != *lifetime;
    if ((phase != 0U || at < closed) && (phase != 1U || at < restored)) {
      if (previous_sequence[phase] && capture_sequence > previous_sequence[phase] &&
          mark.revision > revision)
        ++progress[phase];
      previous_sequence[phase] = capture_sequence;
    }
    arenas.insert(arena);
    auto& prior = slots[{arena, slot}];
    reused |= prior && transfer > prior;
    prior = transfer;
    observation["submitted_publications"][std::to_string(phase)][std::to_string(transfer)] =
        mark.revision;
    if (!marks++)
      observation["first"] = words;
    if (revision && mark.revision > revision)
      ++advances;
    sequence = capture_sequence;
    publication = transfer;
    revision = mark.revision;
    previous_phase = phase;
    observation["last"] = words;
  }
  changed |= arenas.size() > 3U;
  const bool verified = raw.at("withheld") != 0 && raw.at("blocked_writes") != 0 &&
                        raw.at("overflow") == false && !changed && slots.size() >= 2 && reused &&
                        std::ranges::all_of(progress, [](unsigned count) { return count > 0; });
  observation.update({{"marks", marks},
                      {"advances", advances},
                      {"changed", changed},
                      {"physical_slots", slots.size()},
                      {"reused_slot", reused},
                      {"withheld_advances", progress[0]},
                      {"disconnected_advances", progress[1]},
                      {"reconnected_advances", progress[2]},
                      {"control_progress_verified", verified}});
  raw = std::move(observation);
} catch (const nlohmann::json::exception& error) {
  throw WorkloadIssue{WorkloadIssueKind::inspection_failure, error.what(), std::optional{raw}};
}

std::optional<WorkloadIssue> PerformanceAudit::capture_failure() const {
  using enum backend::media::live::performance::UsbCaptureMeasurement::Failure;
  switch (usb_->failure.load(std::memory_order_acquire)) {
    case None:
      return {};
    case Unavailable:
      return WorkloadIssue{WorkloadIssueKind::admission_unavailable, usb_->failure_reason.data()};
    case Capture:
      return WorkloadIssue{WorkloadIssueKind::capture_loss, usb_->failure_reason.data()};
    case Restoration:
      return WorkloadIssue{WorkloadIssueKind::restoration_failure, usb_->failure_reason.data()};
  }
  return {};
}

std::optional<WorkloadIssue> PerformanceAudit::window_issue(WorkloadStage stage,
                                                            const nlohmann::json& browser,
                                                            CanvasSubmission capture) {
  if (!browser.is_object())
    return WorkloadIssue{WorkloadIssueKind::inspection_failure,
                         "Could not observe the scheduled browser interval",
                         std::optional{browser}};
  auto inspector = inspector_failure(browser);
  if (stage == WorkloadStage::Static || !requirements(stage).instrumented())
    return inspector;
  const auto mark = [&](const char* name) {
    const auto words = browser.find(name);
    return words == browser.end() ? CanvasSubmission{} : CanvasSubmission::from_words(*words);
  };
  const auto first = mark("first_workspace_mark"), last = mark("last_workspace_mark");
  if ((browser.contains("capture_session_changed") &&
       browser.at("capture_session_changed") == true) ||
      (first.revision && !first.same_capture(capture)) ||
      (last.revision && !last.same_capture(capture)))
    return WorkloadIssue{WorkloadIssueKind::capture_loss,
                         "Submission peer or capture session replaced during the measured window"};
  if (inspector)
    return inspector;
  if (!browser.contains("workspace_marks") || !browser.at("workspace_marks").is_number())
    return WorkloadIssue{WorkloadIssueKind::inspection_failure,
                         "Instrumented window has no submission observation",
                         std::optional{browser}};
  for (const auto key :
       {"first_workspace_mark", "last_workspace_mark", "capture_session_changed",
        "marks_before_window_start", "marks_after_window_end", "active_workspace_advances"})
    if (!browser.contains(key))
      return WorkloadIssue{WorkloadIssueKind::inspection_failure,
                           std::string("Incomplete submission observation: ") + key,
                           std::optional{browser}};
  if (browser.at("marks_before_window_start") == 0 || browser.at("marks_after_window_end") == 0)
    return WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                         "No workspace submission at a measurement boundary"};
  if (!first.revision || !last.revision)
    return WorkloadIssue{WorkloadIssueKind::inspection_failure,
                         "Invalid workspace submission identity at a measured boundary",
                         std::optional{browser}};
  if (requirements(stage).advancing_product() &&
      (browser.at("active_workspace_advances") == 0 || last.revision <= first.revision))
    return WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                         "Canvas product revision did not advance during active capture"};
  if (stage == WorkloadStage::Held && first.revision != capture.revision)
    return WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                         "Held window did not retain the admitted selection"};
  return {};
}

nlohmann::json PerformanceAudit::display_evidence(const nlohmann::json& native,
                                                  const nlohmann::json& clock, bool arrival) {
  if (!native.is_object())
    return nullptr;
  const auto &loss = native.at("overlapping_loss_reports"),
             &invalid = native.at("invalid_display_clocks");
  nlohmann::json result{{"clock", clock},
                        {"origin", arrival ? "host arrival of a validated frame"
                                           : "driver or producer source timestamp"},
                        {"overlapping_loss_reports", loss},
                        {"invalid_display_clocks", invalid},
                        {"coverage_complete", loss == 0 && invalid == 0},
                        {"first_visible_source_count", nullptr},
                        {"first_visible_source_overflow", nullptr},
                        {"analyzed_product_receipts", nullptr},
                        {"observed", false}};
  if (clock != "confirmed" && clock != "estimated")
    return result;
  const bool estimated = clock == "estimated";
  const auto& first = arrival ? native.at(estimated ? "estimated_arrival_to_visible_commit"
                                                    : "arrival_to_visible_commit")
                              : native.at(estimated ? "estimated_source_timestamp_to_visible_commit"
                                                    : "source_timestamp_to_visible_commit");
  const auto& analyzed =
      native.at(estimated ? "estimated_analyzed_products" : "presented_analyzed_products");
  result.update(
      {{"first_visible_source_count", first.at("count")},
       {"first_visible_source_overflow", first.at("overflow")},
       {"analyzed_product_receipts", analyzed},
       {"observed", first.at("count").get<unsigned>() != 0 && !first.at("overflow").get<bool>() &&
                        analyzed.get<unsigned>() != 0}});
  return result;
}

bool PerformanceAudit::direct_requested() {
  return requested_transport() != CaptureTransport::V4l2;
}

nlohmann::json PerformanceAudit::v4l2_camera_mode(const char* path) {
  nlohmann::json result{{"path", path},
                        {"rate", nullptr},
                        {"usb_path", nullptr},
                        {"transport", frameworks::reflection::enum_name(CaptureTransport::V4l2)}};
  const auto missing = [&](const char* operation) {
    const auto error = errno;
    result["unavailable"] = std::string(operation) + ": " + std::generic_category().message(error);
    return result;
  };
  common::io::ScopedFd fd{::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
  if (fd.get() < 0)
    return missing("open active camera");
  const auto facts = backend::media::capture::inspect_video_device(fd.get(), path, {});
  result["usb_path"] = facts.link.usb_path;
  result["usb_mbps"] =
      facts.link.speed_mbps ? nlohmann::json(*facts.link.speed_mbps) : nlohmann::json(nullptr);
  if (!facts.link.usb_path.empty()) {
    const auto root = std::filesystem::path("/sys/bus/usb/devices") / facts.link.usb_path;
    for (auto key : {"idVendor", "idProduct", "busnum", "devnum", "bcdDevice", "serial"}) {
      std::ifstream file(root / key);
      std::string value;
      result["identity"][key] =
          std::getline(file, value) ? nlohmann::json(value) : nlohmann::json(nullptr);
    }
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
      std::ifstream cls(entry.path() / "bInterfaceClass");
      std::string value;
      if (std::getline(cls, value) && value == "0e") {
        std::error_code ec;
        auto driver = std::filesystem::canonical(entry.path() / "driver", ec);
        result["video_drivers"][entry.path().filename().string()] =
            ec ? "" : driver.filename().string();
      }
    }
  }
  v4l2_dv_timings input{};
  result["active_input"] = nullptr;
  result["input_timing"] = nullptr;
  if (::ioctl(fd.get(), VIDIOC_QUERY_DV_TIMINGS, &input) == 0) {
    const auto& bt = input.bt;
    if (input.type == V4L2_DV_BT_656_1120 && bt.width && bt.height && bt.pixelclock) {
      result["active_input"] = true;
      result["input_timing"] = {{"width", std::uint32_t(bt.width)},
                                {"height", std::uint32_t(bt.height)},
                                {"pixel_clock_hz", std::uint64_t(bt.pixelclock)},
                                {"interlaced", bt.interlaced != 0}};
    }
  } else {
    auto cause = errno;
    if (cause == ENOTTY || cause == EINVAL || cause == ENODATA) {
      backend::media::capture::CaptureInputTiming timing{};
      cause = backend::media::capture::read_video_usb_input_timing(fd.get(), {}, timing);
      if (!cause) {
        result["active_input"] = true;
        result["input_timing"] = {{"source", "descriptor-matched USB HDMI status"},
                                  {"width", timing.width},
                                  {"height", timing.height},
                                  {"rate", {timing.rate.numerator, timing.rate.denominator}}};
      }
    }
    if (cause == ENOLINK)
      result["active_input"] = false;
    if (cause)
      result["input_timing_error"] = std::generic_category().message(cause);
  }
  v4l2_format format{};
  format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (::ioctl(fd.get(), VIDIOC_G_FMT, &format))
    return missing("VIDIOC_G_FMT");
  const auto& pix = format.fmt.pix;
  result.update({{"format", pix.pixelformat},
                 {"width", pix.width},
                 {"height", pix.height},
                 {"stride", pix.bytesperline},
                 {"colorspace", pix.colorspace},
                 {"quantization", pix.quantization},
                 {"ycbcr_enc", pix.ycbcr_enc},
                 {"xfer_func", pix.xfer_func}});
  v4l2_streamparm rate{};
  rate.type = format.type;
  if (::ioctl(fd.get(), VIDIOC_G_PARM, &rate))
    return missing("VIDIOC_G_PARM");
  const auto& interval = rate.parm.capture.timeperframe;
  if (interval.numerator && interval.denominator) {
    const auto cadence =
        backend::media::capture::SourceRate::from(interval.denominator, interval.numerator);
    result["rate"] = {cadence.numerator, cadence.denominator};
  }
  return result;
}

void PerformanceAudit::observe_usb_mode(
    nlohmann::json& record,
    const backend::media::live::performance::UsbCaptureMeasurement::Mode& m) {
  record.update({{"transport", frameworks::reflection::enum_name(m.transport)},
                 {"format", m.fourcc},
                 {"width", m.width},
                 {"height", m.height},
                 {"stride", m.stride},
                 {"colorspace", m.colorspace},
                 {"quantization", m.quantization},
                 {"ycbcr_enc", m.encoding},
                 {"xfer_func", m.transfer},
                 {"rate", {m.rate.numerator, m.rate.denominator}},
                 {"usb_mbps", m.speed ? nlohmann::json(m.speed) : nlohmann::json(nullptr)},
                 {"request_bytes", m.request_bytes},
                 {"request_depth", m.depth},
                 {"persistent_dma", m.persistent},
                 {"cuda_registered", m.registered},
                 {"qualification_run", m.qualification_run}});
  if (m.transport == CaptureTransport::UsbVramDma) {
    record["active_input"] = m.active_hdmi ? nlohmann::json(true) : nlohmann::json(nullptr);
    if (!m.active_hdmi)
      record["input_timing"] = nullptr;
    else if (m.input_timing.width && m.input_timing.height) {
      const auto& input = m.input_timing;
      record["input_timing"] = {{"source", "descriptor-matched USB HDMI status"},
                                {"width", input.width},
                                {"height", input.height},
                                {"rate", {input.rate.numerator, input.rate.denominator}}};
    }
  }
}

nlohmann::json PerformanceAudit::camera_mode(const char* path) const {
  const auto requested = requested_transport();
  if (requested == CaptureTransport::V4l2) {
    auto camera = v4l2_camera_mode(path);
    if (std::getenv("MMLTK_COMPARE_USB") && camera.contains("unavailable"))
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                          "V4L2 camera mode observation unavailable"};
    return camera;
  }
  const auto count = usb_->published.load(std::memory_order_acquire);
  if (!count || count > usb_->modes.size() || !selected_camera_.contains("identity") ||
      !selected_camera_.contains("video_drivers"))
    throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                        "No native USB admission matched the selected camera"};
  const auto& m = usb_->modes[count - 1];
  if (m.transport != requested || selected_camera_.at("usb_path") != m.port.data())
    throw WorkloadIssue{WorkloadIssueKind::mode_changed,
                        "Direct USB admission differs from the selected camera"};
  const auto root = std::filesystem::path("/sys/bus/usb/devices") / m.port.data();
  for (const auto& [key, expected] : selected_camera_.at("identity").items()) {
    std::string now;
    std::ifstream file(root / key);
    if ((std::getline(file, now) ? nlohmann::json(now) : nlohmann::json(nullptr)) != expected)
      throw WorkloadIssue{WorkloadIssueKind::capture_loss,
                          "Selected physical USB device disappeared or changed"};
  }
  if (std::getenv("MMLTK_COMPARE_USB") && m.speed > 0) {
    double live_speed{};
    if (!(std::ifstream(root / "speed") >> live_speed) || !std::isfinite(live_speed) ||
        live_speed <= 0)
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                          "Current physical USB link speed unavailable"};
    if (live_speed != m.speed)
      throw WorkloadIssue{WorkloadIssueKind::mode_changed,
                          "Physical USB link speed differs from capture admission"};
  }
  auto record = selected_camera_;
  for (auto& [name, driver] : record.at("video_drivers").items()) {
    std::error_code ec;
    auto active = std::filesystem::canonical(root / name / "driver", ec);
    const auto* expected = requested == CaptureTransport::UsbVramDma && name.ends_with(".1")
                               ? "mmltk_usb_vram"
                               : "usbfs";
    if (ec || active.filename() != expected)
      throw WorkloadIssue{WorkloadIssueKind::mode_changed,
                          "Selected video interface owner changed"};
    driver = expected;
  }
  observe_usb_mode(record, m);
  return record;
}

bool PerformanceAudit::restored(const char* path) const {
  if (!direct_requested())
    return true;
  if (!path || !*path || !selected_camera_.contains("identity") ||
      !selected_camera_.contains("video_drivers"))
    return false;
  const auto now = v4l2_camera_mode(path);
  return now.contains("identity") && now.contains("format") && now.contains("video_drivers") &&
         now.at("identity") == selected_camera_.at("identity") &&
         now.at("video_drivers") == selected_camera_.at("video_drivers");
}

nlohmann::json PerformanceAudit::platform(int host_pid, int selected_device) const {
  namespace fs = std::filesystem;
  auto line = [](const fs::path& path) -> nlohmann::json {
    if (!path.is_absolute())
      return nullptr;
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
      const auto receipt = child::run_captured_child_process(
          "Performance conditions", program,
          [&](int output, int setup) {
            child::prepare_captured_output_child(output, setup);
            ::execvp(argv[0], argv);
            child::fail_child_setup(setup, child::ChildSetupStage::Exec);
          },
          {}, std::chrono::seconds(5), -1, false, 256 * 1024);
      if (receipt.status || receipt.setup_failure)
        return {{"unavailable", receipt.output}, {"exit", receipt.status}};
      return {{"rows", receipt.output}};
    } catch (const child::CapturedChildAborted& error) {
      return {{"unavailable", error.what()}};
    }
  };
  CUdevice device{};
  std::array<char, 32> pci{};
  frameworks::gpu::ensure_cuda_driver_ok(cuInit(0), "initialize performance device identity");
  frameworks::gpu::ensure_cuda_driver_ok(cuDeviceGet(&device, selected_device),
                                         "resolve performance device");
  frameworks::gpu::ensure_cuda_driver_ok(cuDeviceGetPCIBusId(pci.data(), pci.size(), device),
                                         "resolve performance device PCI identity");
  const auto gpu = [&](const std::string& fields) {
    auto result = command("nvidia-smi", {"nvidia-smi", "--id=" + std::string(pci.data()),
                                         "--query-gpu=" + fields, "--format=csv,noheader,nounits"});
    result["selected_pci"] = pci.data();
    result["columns"] = fields;
    return result;
  };
  const auto display = command("wayland-info", {"wayland-info"});
  nlohmann::json outputs = nlohmann::json::array();
  if (display.contains("rows")) {
    std::istringstream lines(display.at("rows").get<std::string>());
    std::string display_line, name, mode;
    bool output = false;
    while (std::getline(lines, display_line)) {
      if (display_line.starts_with("interface:")) {
        output = display_line.starts_with("interface: 'wl_output'");
        name.clear();
        mode.clear();
      }
      if (!output)
        continue;
      auto start = display_line.find_first_not_of(" \t");
      if (start == std::string::npos)
        continue;
      const auto field = display_line.substr(start);
      if (field.starts_with("name: "))
        name = field.substr(6);
      if (field.starts_with("width: "))
        mode = field;
      if (field.starts_with("flags:") && field.find("current") != std::string::npos &&
          !mode.empty())
        outputs.push_back({{"name", name}, {"current_mode", mode}});
    }
  }
  nlohmann::json policy = {{"wayland_current_outputs", outputs},
                           {"kernel", line("/proc/sys/kernel/osrelease")},
                           {"preempt_rt", line("/sys/kernel/realtime")},
                           {"isolated", line(cpus / "isolated")},
                           {"rt_runtime_us", line("/proc/sys/kernel/sched_rt_runtime_us")},
                           {"rt_period_us", line("/proc/sys/kernel/sched_rt_period_us")},
                           {"cpuset_effective", line(cgroup / "cpuset.cpus.effective")},
                           {"cpuset_partition", line(cgroup / "cpuset.cpus.partition")},
                           {"p_core_mask", line("/sys/bus/event_source/devices/cpu_core/cpus")},
                           {"gpu", gpu("uuid,driver_version,power.limit,power.default_limit,power."
                                       "max_limit,clocks.max.graphics,clocks.max.memory")}};
  if (const char* camera = std::getenv("MMLTK_LIVE_CAMERA_PATH"); camera && *camera)
    policy["camera"] = camera_mode(camera);
  const bool observe_controls = std::getenv("MMLTK_CAPTURE_RT_COMPARE") != nullptr;
  auto observe = [&](const fs::path& path) {
    std::error_code error;
    const auto canonical = fs::canonical(path, error);
    if (!error)
      policy["capture_controls"][canonical.string()] = line(canonical);
    return canonical;
  };
  nlohmann::json controller = nullptr;
  if (observe_controls) {
    policy["capture_controls"] = nlohmann::json::object();
    for (const auto& item : fs::directory_iterator(common::system::capture_irq_directory()))
      observe(item.path() / "smp_affinity_list");
    if (policy.contains("camera") && policy.at("camera").at("usb_path").is_string()) {
      const auto name = policy.at("camera").at("usb_path").get<std::string>();
      std::error_code error;
      const auto usb = fs::canonical(fs::path("/sys/bus/usb/devices") / name, error);
      if (!error && !name.empty()) {
        const auto power_control = observe(usb / "power/control");
        if (std::getenv("MMLTK_COMPARE_USB") && !power_control.empty())
          policy["usb_power_control"] = power_control.string();
        for (auto parent = usb; parent != parent.root_path(); parent = parent.parent_path()) {
          if (fs::canonical(parent / "driver", error).filename() != "xhci_hcd" || error)
            continue;
          std::vector<std::string> irqs;
          for (int irq : common::system::active_pci_irqs(parent))
            irqs.push_back(std::to_string(irq));
          controller = {{"pci", parent.filename().string()}, {"irqs", irqs}, {"usb", name}};
          break;
        }
      }
    }
    policy["capture_controller"] = controller;
  }
  for (const auto& entry : fs::directory_iterator(cpus)) {
    const auto id = entry.path().filename().string();
    if (!id.starts_with("cpu") || id.size() < 4 ||
        id.find_first_not_of("0123456789", 3) != std::string::npos)
      continue;
    if (observe_controls) {
      observe(entry.path() / "cpufreq/scaling_governor");
      observe(entry.path() / "cpufreq/energy_performance_preference");
      const auto idle = entry.path() / "cpuidle";
      if (fs::is_directory(idle))
        for (const auto& state : fs::directory_iterator(idle))
          observe(state.path() / "disable");
    }
    policy["cpus"][id] = {{"core", line(entry.path() / "topology/core_id")},
                          {"package", line(entry.path() / "topology/physical_package_id")},
                          {"siblings", line(entry.path() / "topology/thread_siblings_list")},
                          {"governor", line(entry.path() / "cpufreq/scaling_governor")}};
    if (observe_controls && fs::exists(entry.path() / "cpufreq/scaling_governor"))
      policy["cpus"][id]["governor_control"] =
          fs::canonical(entry.path() / "cpufreq/scaling_governor").string();
  }
  nlohmann::json scheduling{{"mode", "ordinary-event-driven"},
                            {"verified", false},
                            {"all_four_active", false},
                            {"active_workers", nlohmann::json::array()}};
  const char* directory = std::getenv(common::system::capture_evidence_variable);
  if (common::system::capture_partition_requested()) {
    const bool compare_usb = std::getenv("MMLTK_COMPARE_USB") != nullptr;
    if (!directory) {
      if (compare_usb)
        throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                            "Isolated run has no supervisor evidence directory"};
      throw std::runtime_error("isolated run has no supervisor evidence");
    }
    std::ifstream evidence(fs::path(directory) / "observed.json");
    if (compare_usb && !evidence)
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                          "Isolated supervisor worker observation unavailable"};
    evidence >> scheduling;
    const fs::path partition = scheduling.at("partition").get<std::string>();
    namespace sys = common::system;
    const auto& assigned = scheduling.at("worker_cpus");
    const sys::CaptureCorePlacement placement{
      .node = scheduling.at("node").get<int>(),
      .workers = assigned.get<decltype(sys::CaptureCorePlacement::workers)>(),
      .reserved = scheduling.at("reserved").get<std::vector<int>>()};
    bool valid = assigned.size() == placement.workers.size();
    try {
      sys::CpuPartition::inspect(partition, placement);
      sys::verify_online_capture_siblings(placement);
    } catch (const std::exception& error) {
      valid = false;
      scheduling["partition_error"] = error.what();
    }
    std::set<int> tids;
    std::set<sys::CaptureWorkerRole> roles;
    for (const auto& worker : scheduling.at("active_workers")) {
      const int tid = worker.at("tid"), ordinal = worker.at("role"), cpu = worker.at("cpu");
      if (ordinal < 0 || static_cast<std::size_t>(ordinal) >= sys::capture_worker_roles.size()) {
        valid = false;
        continue;
      }
      const auto role = sys::capture_worker_roles[ordinal];
      const auto path = fs::path("/proc") / std::to_string(host_pid) / "task" / std::to_string(tid);
      common::io::ScopedFd task(::open(path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
      if (worker.at("pid") != host_pid || task.get() < 0) {
        valid = false;
        continue;
      }
      const auto pinned = fs::path("/proc/self/fd") / std::to_string(task.get());
      sched_param params{};
      valid &= placement.workers[ordinal] == cpu && worker.at("numa_node") == placement.node &&
               sys::unified_cgroup(pinned) == partition && tids.insert(tid).second &&
               roles.insert(role).second &&
               worker.at("scheduler") == sys::capture_worker_scheduling.policy &&
               ::sched_getscheduler(tid) == sys::capture_worker_scheduling.policy &&
               worker.at("priority") == sys::capture_worker_scheduling.priority &&
               ::sched_getparam(tid, &params) == 0 &&
               params.sched_priority == sys::capture_worker_scheduling.priority;
      std::ifstream status(pinned / "status");
      bool mask = false;
      for (std::string field; std::getline(status, field);)
        if (field.starts_with("Cpus_allowed_list:"))
          mask = sys::parse_cpu_list(field.substr(field.find(':') + 1)) == std::vector<int>{cpu};
      valid &= mask && fs::exists(pinned / "status");
    }
    std::istringstream members(sys::read_kernel_value(partition / "cgroup.threads"));
    std::set<int> observed;
    int tid{};
    while (members >> tid)
      observed.insert(tid);
    scheduling["verified"] =
        valid && observed == tids && roles.contains(sys::CaptureWorkerRole::Readiness);
    scheduling["all_four_active"] =
        scheduling.at("verified") == true && roles.size() == sys::capture_worker_roles.size();
    scheduling["required_roles_active"] =
        scheduling.at("verified") == true &&
        roles.size() == (requested_transport() == CaptureTransport::UsbVramDma
                             ? 1U
                             : sys::capture_worker_roles.size());
    scheduling["controller_observed"] = controller;
    const auto& host = scheduling.at("host");
    if (compare_usb && (!controller.is_object() || controller.at("irqs").empty() ||
                        !host.contains("controller") || !host.contains("usb_device") ||
                        !host.contains("xhci_irqs") || host.at("xhci_irqs").empty()))
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                          "Controller or admitted IRQ route observation unavailable"};
    scheduling["irq_route_verified"] = controller.is_object() && host.contains("controller") &&
                                       controller.at("pci") == host.at("controller") &&
                                       controller.at("usb") == host.at("usb_device") &&
                                       !controller.at("irqs").empty() &&
                                       controller.at("irqs").size() == host.at("xhci_irqs").size();
    scheduling["xhci_interrupts"] = nlohmann::json::object();
    if (host.contains("xhci_irqs"))
      for (const auto& [key, affinity] : host.at("xhci_irqs").items()) {
        const auto irq = fs::path("/sys/kernel/irq") / key;
        auto& observation = scheduling["xhci_interrupts"][key];
        observation["actions"] = line(irq / "actions");
        observation["effective_cpus"] =
            line(sys::capture_irq_directory() / key / "effective_affinity_list");
        const auto& mask = observation.at("effective_cpus");
        if (compare_usb &&
            (!mask.is_string() || mask == "" || !affinity.is_string() || affinity == ""))
          throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                              "Effective capture IRQ CPU observation unavailable"};
        if (!controller.is_object() ||
            !std::ranges::contains(controller.at("irqs"), nlohmann::json(key)) ||
            !mask.is_string() ||
            !common::system::capture_irq_route_matches(
                placement.reserved, affinity.get<std::string>(), mask.get<std::string>()))
          scheduling["irq_route_verified"] = false;
        observation["count"] = nullptr;
        if (auto counts = line(irq / "per_cpu_count"); counts.is_string()) {
          auto text = counts.get<std::string>();
          std::ranges::replace(text, ',', ' ');
          std::istringstream values(text);
          std::uint64_t value{}, total{};
          std::size_t columns{};
          while (values >> value) {
            if (value > std::numeric_limits<std::uint64_t>::max() - total)
              break;
            total += value;
            ++columns;
          }
          if (columns && values.eof())
            observation["count"] = total;
        }
      }
  }
  nlohmann::json kernel_contexts = nlohmann::json::array(),
                 cpu_conditions = nlohmann::json::object();
  if (directory && scheduling.at("host").contains("xhci_irqs")) {
    for (const auto& item :
         fs::directory_iterator("/host/proc", fs::directory_options::skip_permission_denied)) {
      const auto pid = item.path().filename().string();
      if (!common::types::is_ascii_digits(pid))
        continue;
      const auto observed = line(item.path() / "comm");
      if (!observed.is_string())
        continue;
      const auto name = observed.get<std::string>();
      bool controller_thread = false;
      for (const auto& [irq, mask] : scheduling.at("host").at("xhci_irqs").items())
        controller_thread |= name.starts_with("irq/" + irq + "-");
      const bool uvc = name.starts_with("kworker") && name.find("uvcvideo") != name.npos;
      if (controller_thread || uvc)
        kernel_contexts.push_back(
            {{"host_tid", pid},
             {"name", name},
             {"stat", line(item.path() / "stat")},
             {"scope", controller_thread
                           ? "selected controller IRQ thread"
                           : "UVC workqueue worker; device attribution unavailable"}});
    }
    for (int cpu : scheduling.at("reserved")) {
      const auto dir = cpus / ("cpu" + std::to_string(cpu));
      cpu_conditions[std::to_string(cpu)] = {
        {"reported_khz", line(dir / "cpufreq/scaling_cur_freq")},
        {"core_throttles", line(dir / "thermal_throttle/core_throttle_count")}};
    }
  }
  nlohmann::json workers = nlohmann::json::array();
  const auto threads = fs::path("/proc") / std::to_string(host_pid) / "task";
  for (const auto& entry : fs::directory_iterator(threads)) {
    std::ifstream stat(entry.path() / "stat");
    std::string value;
    if (!std::getline(stat, value))
      continue;
    const auto end = value.rfind(')'), begin = value.find('(');
    if (end == std::string::npos || begin == std::string::npos || begin >= end)
      continue;
    std::istringstream columns(value.substr(end + 1));
    std::array<std::string, 39> fields{};
    for (auto& field : fields)
      columns >> field;
    if (!columns)
      continue;
    std::ifstream status(entry.path() / "status");
    std::string mask;
    while (std::getline(status, mask) && !mask.starts_with("Cpus_allowed_list:")) {
    }
    const auto name = value.substr(begin + 1, end - begin - 1);
    if (!directory && (name == "capture" || name == "live-ingress")) {
      const auto group = observed_cgroup(std::stoi(entry.path().filename().string()));
      scheduling["active_workers"].push_back(
          {{"name", name},
           {"tid", entry.path().filename().string()},
           {"start_ticks", fields[19]},
           {"allowed", mask},
           {"policy", fields[38]},
           {"priority", fields[37]},
           {"partition", line(group / "cpuset.cpus.partition")},
           {"effective", line(group / "cpuset.cpus.effective")}});
    }
    workers.push_back({{"tid", entry.path().filename().string()},
                       {"name", value.substr(begin + 1, end - begin - 1)},
                       {"cpus_allowed", mask},
                       {"start_ticks", fields[19]},
                       {"user_ticks", fields[11]},
                       {"system_ticks", fields[12]},
                       {"last_cpu", fields[36]},
                       {"rt_priority", fields[37]},
                       {"policy", fields[38]}});
  }
  if (!common::system::capture_partition_requested()) {
    auto& roles = scheduling["active_workers"];
    std::ranges::sort(roles.get_ref<nlohmann::json::array_t&>(),
                      [](const auto& a, const auto& b) { return a.at("name") < b.at("name"); });
    scheduling["verified"] =
        std::ranges::count_if(roles, [](const auto& worker) {
          return worker.at("name") == "capture" &&
                 worker.at("policy") ==
                     std::to_string(common::system::capture_worker_scheduling.policy) &&
                 worker.at("priority") ==
                     std::to_string(common::system::capture_worker_scheduling.priority) &&
                 !worker.at("allowed").template get<std::string>().empty() &&
                 worker.at("effective").is_string() && worker.at("partition").is_string() &&
                 worker.at("partition") != "isolated";
        }) == 1;
  }
  return {
    {"clock_policy", std::move(policy)},
    {"capture_scheduling", std::move(scheduling)},
    {"kernel_contexts", std::move(kernel_contexts)},
    {"cpu_conditions", std::move(cpu_conditions)},
    {"gpu_clock_reasons",
     gpu("uuid,clocks_event_reasons.active,clocks_event_reasons.sw_power_cap,clocks_event_reasons."
         "sw_thermal_slowdown,clocks_event_reasons.hw_thermal_slowdown")},
    {"gpu_configured_clocks",
     gpu("pci.bus_id,persistence_mode,clocks.applications.memory,clocks.applications.graphics")},
    {"threads", std::move(workers)},
    {"ticks_per_second", ::sysconf(_SC_CLK_TCK)},
    {"observed_ns", common::system::steady_clock_now_ns()},
    {"gpu_conditions",
     gpu("uuid,pstate,clocks.current.graphics,clocks.current.memory,temperature.gpu,power.draw,"
         "power.limit,pcie.link.gen.current,pcie.link.width.current")}};
}

nlohmann::json PerformanceAudit::common(const TimingCard& before, const TimingCard& after) {
  nlohmann::json result = {
    {"card_observed_before_ns", before.raw.at("observed_ns")},
    {"card_observed_after_ns", after.raw.at("observed_ns")},
    {"last_frame_window", after.raw.at("last_frame_window")},
    {"two_second_window_ns", 2'000'000'000ULL},
    {"counter_coverage",
     "difference of displayed Start counters at boundary reads; active detailed snapshot refreshes "
     "each two seconds"},
    {"age_coverage",
     "display and delivery interval are rounded means of the last reported two-second interval; "
     "rolling rates and Capture → GPU describe the last frame window"}};
  result["display_clock"] = after.display_clock;
  auto& values = result["values"] = after.values;
  for (const auto& [key, current] : after.counters.items()) {
    const auto& old = before.counters.at(key);
    values[key] =
        old.is_number() && current.is_number() && current.get<double>() >= old.get<double>()
            ? nlohmann::json(current.get<double>() - old.get<double>())
            : nlohmann::json(nullptr);
  }
  return result;
}

template <class T>
void PerformanceAudit::MeasurementFile<T>::create(const std::filesystem::path& path) {
  static_assert(std::is_trivially_destructible_v<T>);
  common::io::ScopedFd file{
    ::open((path.native() + T::suffix).c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600)};
  if (file.get() < 0 || ::ftruncate(file.get(), sizeof(T)))
    throw std::runtime_error("Cannot create Live measurement file");
  auto region = common::io::MappedByteRegion::map_shared(file.get(), sizeof(T));
  if (!region)
    throw std::runtime_error("Cannot map Live measurement file");
  std::construct_at(static_cast<T*>(region->address()));
  region_ = std::move(*region);
}

PerformanceAudit::PerformanceAudit(const std::filesystem::path& path) {
  shared_.create(path);
  if (direct_requested()) {
    const auto* camera = std::getenv("MMLTK_LIVE_CAMERA_PATH");
    if (camera && *camera)
      selected_camera_ = v4l2_camera_mode(camera);
  }
  analysis_.create(path);
  sources_.create(path);
  gpu_.create(path);
  capture_.create(path);
  if (const auto* camera = std::getenv("MMLTK_LIVE_CAMERA_PATH"); !camera || !*camera)
    screen_pack_.create(path);
  usb_.create(path);
}

void PerformanceAudit::arm_control_delay(std::uint64_t begin_ns, std::uint64_t end_ns) {
  if (!usb_)
    throw std::runtime_error("USB control-delay fixture storage unavailable");
  arm(WorkloadStage::WithheldControl, begin_ns, end_ns);
}

std::uint64_t PerformanceAudit::finish_control_delay() {
  shared_->selected.store(0, std::memory_order_release);
  return usb_->windows.at(windows_.size() - 1).frames.load(std::memory_order_acquire);
}

void PerformanceAudit::reconcile_control_reads(nlohmann::json& observation) const {
  // The owner has stopped. Acquisition and release are independently appended
  // and may be assigned to a different interval from the browser's draw.
  using AnalysisWindow = backend::media::live::performance::AnalysisMeasurement::Window;
  std::map<std::uint64_t, AnalysisWindow::Release> acquired, released;
  bool invalid = false;
  for (const auto& window : analysis_->windows) {
    const auto index = [&](const auto& inventory, auto& destination) {
      const auto count = inventory.count.load();
      if (count > inventory.entries.size()) {
        invalid = true;
        return;
      }
      for (const auto& event : std::span(inventory.entries).first(count))
        if (!destination.emplace(event.publication, event).second)
          invalid = true;
    };
    index(window.submissions, acquired);
    index(window.releases, released);
  }
  std::array<unsigned, 3> settled{};
  for (unsigned phase = 0; phase < settled.size(); ++phase) {
    const auto& submitted = observation.at("submitted_publications").at(std::to_string(phase));
    for (const auto& [key, revision] : submitted.items()) {
      const auto publication = std::stoull(key);
      auto first = acquired.find(publication), last = released.find(publication);
      if (first == acquired.end() && last == released.end())
        continue;  // retained across the interval boundary
      if (first == acquired.end() || last == released.end() || first->second.revision != revision ||
          first->second.settled > last->second.settled) {
        invalid = true;
        continue;
      }
      auto expected = first->second;
      expected.settled = last->second.settled;
      if (expected != last->second || !expected.transfer || !expected.device ||
          !expected.allocation)
        invalid = true;
      else
        ++settled[phase];
    }
  }
  observation["settled_per_control_phase"] = settled;
  observation["physical_progress_verified"] =
      !invalid && std::ranges::all_of(settled, [](auto count) { return count != 0; });
}

std::uint64_t PerformanceAudit::completed() const noexcept {
  return analysis_->completed.load(std::memory_order_acquire);
}

bool PerformanceAudit::attached() const {
  return shared_->attached.load(std::memory_order_acquire);
}

std::uint64_t PerformanceAudit::sampling_start(std::uint64_t earliest_ns, std::uint64_t period_ns) {
  const auto observed = analysis_->source_phase.read();
  // A pause during preflight biases a short observed average for the entire
  // setup lead. Anchor the negotiated cadence at the last observed ingress.
  const backend::media::live::performance::AnalysisMeasurement::SourcePhase::Reading phase{
    observed.stamp, period_ns, observed.intervals};
  const auto selected = phase.align(earliest_ns);
  sampling_phase_ = {{"earliest_ns", earliest_ns},
                     {"source_stamp_ns", observed.stamp},
                     {"observed_period_ns", observed.period},
                     {"observed_intervals", observed.intervals},
                     {"negotiated_period_ns", period_ns},
                     {"offset_ns", selected - earliest_ns}};
  return selected;
}

void PerformanceAudit::arm(WorkloadStage stage, std::uint64_t begin_ns, std::uint64_t end_ns) {
  const bool instrumented = requirements(stage).instrumented();
  if (windows_.size() >= shared_->windows.size())
    throw std::logic_error("Live measurement window limit exceeded");
  auto& window = shared_->windows[windows_.size()];
  windows_.push_back({stage, nlohmann::json::object()});
  if (stage == WorkloadStage::Analysis)
    windows_.back().evidence["sampling_phase"] = std::exchange(sampling_phase_, nullptr);
  window.begin_ns = begin_ns;
  if (begin_ns >= end_ns || common::system::steady_clock_now_ns() >= begin_ns)
    throw std::runtime_error("Native fixture missed sampling interval");
  window.end_ns = end_ns;
  window.instrumented = instrumented;
  shared_->published.store(static_cast<unsigned>(windows_.size()), std::memory_order_release);
  if (instrumented)
    shared_->selected.store(static_cast<unsigned>(windows_.size()), std::memory_order_release);
}

void PerformanceAudit::begin_observation() {
  cpu_before_ = cgroup_cpu_us();
  fixture_begin_ns_ = common::system::steady_clock_now_ns();
}

void PerformanceAudit::end(std::optional<std::uint64_t> produced,
                           std::optional<std::uint64_t> allocations,
                           std::optional<std::uint64_t> ticks,
                           std::optional<std::uint64_t> missed) {
  auto& window = shared_->windows.at(windows_.size() - 1);
  const auto end = common::system::steady_clock_now_ns();
  shared_->selected.store(0, std::memory_order_release);
  const auto cpu = cgroup_cpu_us();
  windows_.back().evidence.update(
      {{"begin_ns", window.begin_ns},
       {"end_ns", window.end_ns},
       {"fixture_read_begin_ns", fixture_begin_ns_},
       {"fixture_read_end_ns", end},
       {"wall_ns", end - fixture_begin_ns_},
       {"native_interval_ns", window.end_ns - window.begin_ns},
       {"producer_fps",
        produced ? nlohmann::json(double(*produced) * 1e9 / double(end - fixture_begin_ns_))
                 : nlohmann::json(nullptr)},
       {"fixture_cgroup_cpu_cores",
        cpu_before_ && cpu >= cpu_before_
            ? nlohmann::json(double(cpu - cpu_before_) * 1000 / double(end - fixture_begin_ns_))
            : nlohmann::json(nullptr)},
       {"fixture_cgroup_cpu_us", cpu_before_ && cpu >= cpu_before_
                                     ? nlohmann::json(cpu - cpu_before_)
                                     : nlohmann::json(nullptr)},
       {"source_ticks", ticks ? nlohmann::json(*ticks) : nlohmann::json(nullptr)},
       {"missed_source_ticks", missed ? nlohmann::json(*missed) : nlohmann::json(nullptr)},
       {"served_source_ticks", ticks && missed && *missed <= *ticks
                                   ? nlohmann::json(*ticks - *missed)
                                   : nlohmann::json(nullptr)},
       {"source_tick_scope",
        "closed scheduling intervals; the current in-progress interval is excluded"},
       {"producer_frames", produced ? nlohmann::json(*produced) : nlohmann::json(nullptr)},
       {"producer_allocations",
        allocations ? nlohmann::json(*allocations) : nlohmann::json(nullptr)}});
}

nlohmann::json PerformanceAudit::duration_summary_ns(std::span<std::uint64_t> samples,
                                                     std::uint64_t period_ns) {
  std::ranges::sort(samples);
  nlohmann::json summary{{"count", samples.size()}};
  if (!samples.empty())
    summary["maximum_observed_ns"] = samples.back();
  for (const auto& [p, value] : testsupport::sample_quantiles(samples))
    if (value)
      summary["p" + std::to_string(p) + "_ns"] = *value;
  if (period_ns && !samples.empty())
    summary["older_than_period"] = samples.end() - std::ranges::upper_bound(samples, period_ns);
  return summary;
}

void PerformanceAudit::finish_submission_intervals(nlohmann::json& observation) {
  const auto transfer = observation.find("submission_intervals_ms");
  if (transfer == observation.end())
    return;  // The inspector can return a failure without measurements.
  auto samples = transfer->get<std::vector<double>>();
  observation.erase(transfer);
  std::ranges::sort(samples);
  for (const auto& [p, value] : testsupport::sample_quantiles(samples))
    observation["p" + std::to_string(p) + "_interval_ms"] = value;
}

namespace {
namespace perf = backend::media::live::performance;

nlohmann::json distribution(const perf::LiveMeasurement::Samples& sample, std::uint64_t threshold) {
  const auto count = sample.count.load();
  if (count > sample.ns.size())
    return {{"count", count}, {"overflow", true}};
  std::vector<std::uint64_t> values(sample.ns.begin(), sample.ns.begin() + count);
  auto summary = PerformanceAudit::duration_summary_ns(values, threshold);
  summary["overflow"] = false;
  return summary;
}

auto provider_key(const perf::GpuMeasurement::Provider& provider) {
  return std::pair{provider.frame.key(), provider.settled};
}

bool matches_provider(const perf::AnalysisMeasurement::Window& analysis, std::size_t index,
                      const perf::GpuMeasurement::Provider& provider) {
  return index < analysis.provider_frames && index < analysis.providers.size() &&
         provider.frame.valid() && provider.frame.detector_end <= provider.settled &&
         provider_key(analysis.providers[index]) == provider_key(provider);
}

struct DispatchSamples {
  std::vector<std::uint64_t> total, issue, processing, queue, submission, detector, sample_wait,
      result_wait, arming, decision;
  std::vector<std::vector<std::uint64_t>> crops;
  backend::ml::runtime::AnalysisActivity resources{};
  std::uint64_t count{}, accounted{}, sample_requests{}, missing_clock{};
  std::uint64_t projected_endpoints{}, direct_endpoints{};

  explicit DispatchSamples(std::size_t n) : crops(n) {}

  void record(const perf::GpuMeasurement::Frame& frame, bool provider_matched) {
    ++count;
    if (provider_matched) {
      if (frame.captured)
        ++projected_endpoints;
      else
        ++direct_endpoints;
    }
    const auto& a = frame.admission;
    if (a.observed) {
      ++accounted;
      resources += a.activity;
      if (a.sample_requested) {
        ++sample_requests;
        sample_wait.push_back(a.sample_ns);
      }
      result_wait.push_back(a.result_ns);
      if (frame.issued)
        arming.push_back(a.arm_ns);
    }
    if (a.forward_ns)
      detector.push_back(a.forward_ns);
    if (frame.queue_ns)
      queue.push_back(frame.queue_ns);
    if (frame.submit_ns)
      submission.push_back(frame.submit_ns);
    if (frame.elapsed_ns && frame.elapsed_ns >= frame.ready_to_dispatch_ns) {
      total.push_back(frame.elapsed_ns);
      issue.push_back(frame.ready_to_dispatch_ns);
      processing.push_back(frame.elapsed_ns - frame.ready_to_dispatch_ns);
    } else
      ++missing_clock;
    for (unsigned i = 0; i < crops.size(); ++i)
      if (frame.crop_ns[i])
        crops[i].push_back(frame.crop_ns[i]);
  }

  nlohmann::json report(bool reference) {
    const auto duration = [](auto& values) {
      return PerformanceAudit::duration_summary_ns(values);
    };
    nlohmann::json activity;
    backend::ml::runtime::visit_analysis_activity(
        resources, [&](auto key, auto value) { activity[key] = value; });
    nlohmann::json result{
      {"count", count},
      {"missing_gpu_clock", missing_clock},
      {"missing_decisions", count - decision.size()},
      {"accounted_admissions", accounted},
      {"sample_requests", sample_requests},
      {"detector_endpoints",
       {{"projected", projected_endpoints},
        {"direct", direct_endpoints},
        {"unknown", count - projected_endpoints - direct_endpoints}}},
      {"resources", std::move(activity)},
      {"gpu_visible_to_all_detections", PerformanceAudit::duration_summary_ns(
                                            total, reference ? perf::single_crop_reference_ns : 0)},
      {"gpu_ready_to_dispatch", duration(issue)},
      {"dispatched_gpu_span", duration(processing)},
      {"physical_detector_span", duration(detector)},
      {"host_dispatch", duration(submission)},
      {"validated_arrival_to_issue", duration(queue)},
      {"sample_credit_wait", duration(sample_wait)},
      {"result_reservation", duration(result_wait)},
      {"arm_submission", duration(arming)},
      {"decision_evaluation", duration(decision)},
      {"gpu_visible_to_crop", nlohmann::json::array()}};
    if (reference) {
      auto& timing = result.at("gpu_visible_to_all_detections");
      timing["single_crop_soft_reference_ns"] = perf::single_crop_reference_ns;
      timing["soft_reference_exceedances"] = timing.value("older_than_period", 0ULL);
    }
    for (auto& crop : crops)
      result["gpu_visible_to_crop"].push_back(duration(crop));
    return result;
  }
};
}  // namespace

nlohmann::json PerformanceAudit::report_gpu(const perf::GpuMeasurement::Window& window,
                                            const perf::AnalysisMeasurement::Window& analysis) {
  using Qualification = backend::media::live::LiveQualification;
  const auto total = window.count;
  const auto decisions = window.decisions.count.load();
  const bool overflow = total > window.frames.size() ||
                        analysis.provider_frames > analysis.providers.size() ||
                        decisions > window.decisions.entries.size();
  nlohmann::json report{{"count", total},
                        {"overflow", overflow},
                        {"identity_match", false},
                        {"comparison_qualified", false}};
  if (!total || overflow)
    return report;
  const auto& treatment = analysis.treatment;
  const auto& first = window.frames.front();
  if (!first.crops || first.crops > first.inputs.size())
    return report;
  DispatchSamples host(first.crops), device(first.crops);
  std::uint64_t installs{}, eligible{}, triggered{}, changed{}, previous{}, failed{}, slower{},
      unsupported{}, mismatch{}, invalid_issue{};

  struct Execution {
    const perf::GpuMeasurement::Frame* first{};
    std::uint64_t ordinal{}, ticket{}, frames{};
  };

  std::map<decltype(first.inputs), Execution> executions;
  std::set<std::uint64_t> ordinals;
  std::vector<std::pair<std::uint64_t, int>> intervals;
  using Provider = perf::GpuMeasurement::Provider;
  std::map<decltype(provider_key(Provider{})), std::uint64_t> cpu;
  std::uint64_t duplicates{};
  for (const auto& decision : std::span(window.decisions.entries).first(decisions))
    duplicates += !cpu.emplace(provider_key(decision.provider), decision.elapsed_ns).second;
  for (std::size_t i = 0; i < total; ++i) {
    const auto& frame = window.frames[i];
    const auto& id = frame.provider.frame;
    const auto ordinal = id.arrival.ordinal;
    const bool issued = frame.issued != 0;
    auto& execution = executions[frame.inputs];
    if (!execution.first)
      execution.first = &frame;
    const auto& baseline = *execution.first;
    ++execution.frames;
    installs += frame.installed;
    eligible += frame.eligible;
    triggered += frame.originated_at_source && issued;
    failed += frame.qualification == Qualification::ParityFailure;
    slower += frame.qualification == Qualification::Slower;
    unsupported += frame.qualification == Qualification::Unsupported;
    const bool provider_matched = matches_provider(analysis, i, frame.provider);
    if (!provider_matched)
      ++mismatch;
    if ((issued && (!frame.eligible || !frame.captured || !frame.originated_at_source ||
                    frame.issued != ordinal || frame.settled != ordinal || !frame.ticket ||
                    frame.ticket <= execution.ticket)) ||
        (!issued && (frame.originated_at_source || frame.ticket)) ||
        (frame.captured && frame.settled != ordinal) ||
        frame.eligible != (frame.qualification == Qualification::Matched ||
                           frame.qualification == Qualification::Slower))
      ++invalid_issue;
    if (issued)
      execution.ticket = frame.ticket;
    changed += id.arrival.session != treatment.session || id.model != treatment.model || !ordinal ||
               ordinal <= execution.ordinal || !ordinals.insert(ordinal).second ||
               frame.input_bytes != first.input_bytes || frame.output_bytes != first.output_bytes ||
               frame.crops != treatment.count || frame.crops != first.crops ||
               frame.nearest != baseline.nearest || frame.combined != baseline.combined ||
               frame.captured != baseline.captured;
    execution.ordinal = ordinal;
    previous = std::max(previous, ordinal);
    const auto started = id.arrival.monotonic_ns + frame.queue_ns;
    if (started && frame.provider.settled > started) {
      intervals.emplace_back(started, 1);
      intervals.emplace_back(frame.provider.settled, -1);
    }
    auto& population = issued ? device : host;
    population.record(frame, provider_matched);
    if (auto found = cpu.find(provider_key(frame.provider)); found != cpu.end()) {
      population.decision.push_back(found->second);
      cpu.erase(found);
    }
  }
  // Each execution owns fixed, disjoint input addresses. Completion order may
  // differ between executions, while each execution still progresses forward.
  changed += executions.size() > 2;
  std::set<std::uintptr_t> input_addresses;
  nlohmann::json execution_report = nlohmann::json::array();
  for (const auto& [addresses, execution] : executions) {
    std::vector<std::uintptr_t> active(addresses.begin(), addresses.begin() + first.crops);
    for (const auto address : active)
      changed += !address || !input_addresses.insert(address).second;
    execution_report.push_back({{"input_addresses", active}, {"frames", execution.frames}});
  }
  std::ranges::sort(intervals);
  int in_flight{}, maximum_in_flight{};
  for (const auto& [time, delta] : intervals)
    maximum_in_flight = std::max(maximum_in_flight, in_flight += delta);
  changed += maximum_in_flight > 2;
  const bool matched = total == analysis.provider_frames && !mismatch &&
                       !analysis.incomplete_frames && !analysis.mismatched_frames && !changed &&
                       !invalid_issue && !duplicates && cpu.empty() && !window.layout_changes;
  const auto& times = window.resize_times;
  const auto& layout = window.layout;
  const auto text = [](const auto& chars) {
    return std::string(chars.begin(), std::ranges::find(chars, '\0'));
  };
  const bool reference =
      first.crops == 1 && text(window.device.name) == "NVIDIA GeForce RTX 3090 Ti";
  report.update(
      {{"source_session", first.provider.frame.arrival.session},
       {"first_ordinal", ordinals.empty() ? 0 : *ordinals.begin()},
       {"last_ordinal", previous},
       {"configuration", first.provider.frame.model},
       {"device_ordinal", window.device.ordinal},
       {"device_name", text(window.device.name)},
       {"device_uuid", common::types::hex_encode(window.device.uuid)},
       {"input_addresses",
        std::vector<std::uintptr_t>(first.inputs.begin(), first.inputs.begin() + first.crops)},
       {"input_bytes", first.input_bytes},
       {"output_capacity_bytes", first.output_bytes},
       {"executions", execution_report},
       {"maximum_dispatched_in_flight", maximum_in_flight},
       {"installations", installs},
       {"unstable_or_unmatched", changed},
       {"identity_match", matched},
       {"provider_mismatches", mismatch},
       {"invalid_issue_receipts", invalid_issue},
       {"duplicate_decisions", duplicates},
       {"unmatched_decisions", cpu.size()},
       {"nearest", first.nearest},
       {"combined", first.combined},
       {"complete_graph", first.captured},
       {"setup_resize_ns",
        {{"nearest_combined", times[0]},
         {"nearest_separate", times[1]},
         {"bilinear_combined", times[2]},
         {"bilinear_separate", times[3]}}},
       {"device_eligible", eligible},
       {"device_issued", device.count},
       {"generated_at_source", triggered},
       {"capability_detail", text(window.reason)},
       {"failed_parity", failed},
       {"unsupported", unsupported},
       {"slower", slower},
       {"mixed_dispatch", bool(host.count && device.count)},
       {"comparison_qualified", matched && !failed && eligible == total && device.count == total &&
                                    !device.missing_clock && !device.decision.empty() &&
                                    device.accounted > 0},
       {"gpu_clock", "CUDA %globaltimer (ns), producer-ready through final selected outputs"},
       {"detector_clock",
        "Captured forward duration uses the GPU clock. Its host endpoints and detector lag are "
        "estimates projected from a trailing GPU sample and host callback. Ordinary forward "
        "endpoints use the steady "
        "clock directly."},
       {"metadata_bytes",
        {{"per_source", perf::GpuMeasurement::source_metadata_bytes},
         {"per_ingress", perf::GpuMeasurement::ingress_metadata_bytes},
         {"device_control", window.control_bytes},
         {"pinned_control", window.control_bytes}}},
       {"placement",
        {{"pool_read", layout.pool},
         {"slot_bytes", layout.slot},
         {"source_bytes", layout.source_bytes},
         {"view_offset", layout.offset},
         {"span_bytes", layout.span},
         {"pitch", layout.pitch},
         {"grant_alignment", layout.grant_alignment},
         {"independently_charged", layout.independent_read},
         {"candidate_alignment", layout.alignment},
         {"aligned_input_bytes", layout.aligned_input_bytes},
         {"layout_changes", window.layout_changes},
         {"writable_bytes", 0},
         {"candidate_supported", false},
         {"reason",
          "Producer grants only a shared image read through final retirement. No writable disjoint "
          "range or stable rotating graph binding is granted."}}},
       {"resource_scope",
        "Successful owner allocations, count/control registrations and transfers, direct input "
        "writes and bindings, and inspectable graph memcpy nodes. Only accounted admissions are "
        "summed."},
       {"compact_registration_calls", nullptr},
       {"library_allocator_internals", nullptr},
       {"opaque_kernel_copy_bytes", nullptr},
       {"ordinary_uncaptured_library_copy_bytes", nullptr},
       {"host", host.report(reference)},
       {"device", device.report(reference)}});
  return report;
}

// Join only after application exit. A logical publication, a delivery estimate
// and a confirmed Wayland presentation remain three independent observations.
nlohmann::json PerformanceAudit::report_usb(const perf::UsbCaptureMeasurement::Window& usb,
                                            const perf::AnalysisMeasurement::Window& analysis,
                                            const Measurement::Window& window,
                                            const perf::SourceMeasurement::Window* outcomes) {
  using Json = nlohmann::json;
  using Arrival = backend::media::capture::SourceArrival;
  Json intervals;
  intervals = {{"frames", usb.frames.load()},
               {"drops", usb.drops.load()},
               {"corrupt", usb.corrupt.load()},
               {"writer_bytes", usb.bytes.load()}};
  if (usb.minimum_unreaped.load() != UINT32_MAX)
    intervals["submitted_unreaped_after_reap"] = {{"minimum", usb.minimum_unreaped.load()},
                                                  {"maximum", usb.maximum_unreaped.load()}};
  intervals["uvc_device_clock"] = {
    {"frames_with_pts", usb.pts_frames.load()},
    {"frames_with_scr", usb.scr_frames.load()},
    {"last_pts",
     usb.pts_frames.load() ? nlohmann::json(usb.last_pts.load()) : nlohmann::json(nullptr)},
    {"last_scr",
     usb.scr_frames.load() ? nlohmann::json(usb.last_scr.load()) : nlohmann::json(nullptr)},
    {"last_usb_sof",
     usb.scr_frames.load() ? nlohmann::json(usb.last_sof.load()) : nlohmann::json(nullptr)},
    {"host_correlation", nullptr}};
  auto& clocks = intervals["uvc_device_clock"];
  clocks["provenance"] = "UVC payload header PTS/SCR/SOF, unsigned raw device ticks";
  const auto observed = usb.clock_count.load();
  clocks["overflow"] = observed > usb.clocks.size();
  const auto route = window.route_known.load() ? window.route : Measurement::Route{};
  const bool vram = route.camera == CaptureTransport::UsbVramDma;
  const bool nv12 = route.pixel_format == V4L2_PIX_FMT_NV12;
  const auto rows = std::uint64_t{route.height} + (nv12 ? route.height / 2 : 0);
  const auto width = std::uint64_t{route.width} * (nv12 ? 1 : 3);
  const bool layout = usb_transport(route.camera) && !window.route_changed.load() && rows &&
                      width && width <= route.pitch &&
                      (nv12 ? !((route.width | route.height) & 1U) &&
                                  route.camera != CaptureTransport::UsbDmaChannels
                            : route.pixel_format == V4L2_PIX_FMT_BGR24) &&
                      rows <= UINT32_MAX / route.pitch;
  const auto expected = layout ? rows * route.pitch : 0;
  const auto useful = layout ? rows * width : 0;
  intervals["ingress_clock"] = vram ? "first participating kernel request completion"
                                    : "first participating userspace usbfs reap";
  intervals["first_wire_byte_ns"] = nullptr;
  intervals["card_buffering_ns"] = nullptr;
  intervals["wire_to_first_request_completion_ns"] = nullptr;
  intervals["negotiated_frame_bytes"] = expected;
  intervals["useful_pixel_bytes"] = useful;
  intervals["row_padding_bytes"] = expected - useful;

  struct Source {
    Arrival arrival;
    std::uint64_t gpu{}, successor{};
    bool seen{};
  };

  using Key = std::pair<std::uint64_t, std::uint64_t>;
  const auto key = [](Arrival a) {
    return Key{a.session, a.ordinal};
  };
  std::map<Key, Source> sources;
  std::uint64_t invalid{}, missing{}, duplicates{}, foreign{}, tails{}, payload_changes{};
  bool overflow = observed > usb.clocks.size();
  const auto each = [&](const auto& inventory, auto visit) {
    const auto count = inventory.count.load();
    overflow |= count > inventory.entries.size();
    for (const auto& row :
         std::span(inventory.entries).first(std::min<std::size_t>(count, inventory.entries.size())))
      visit(row);
  };
  // Both inventories are assigned by ingress. Validation, assembly and
  // readiness may straddle the end. Freshness-only trailing arrivals
  // belong to later ingress and never enlarge this transfer population.
  Arrival previous{};
  each(analysis.arrivals, [&](Arrival a) {
    if (!a.session || !a.ordinal || !a.ingress_ns || a.ingress_ns < window.begin_ns ||
        a.ingress_ns >= window.end_ns || a.monotonic_ns < a.ingress_ns ||
        (previous.session && (previous.session != a.session || previous.ordinal + 1 != a.ordinal ||
                              previous.monotonic_ns > a.monotonic_ns)))
      ++invalid;
    previous = a;
    if (!sources.emplace(key(a), Source{a}).second)
      ++duplicates;
  });
  each(analysis.ready, [&](const auto& ready) {
    const auto found = sources.find(key(ready.arrival));
    if (found == sources.end() || found->second.arrival != ready.arrival)
      ++foreign;
    else if (found->second.gpu)
      ++duplicates;
    else if (ready.origin || !ready.gpu)
      ++invalid;
    else
      found->second.gpu = ready.gpu;
  });
  // A direct VRAM publication already has a physical GPU completion. A
  // newer publication can replace it before Live checks out the slot. Prove
  // that handoff independently of the USB timestamps and never invent a
  // Live-ready sample for the displaced image.
  std::uint64_t displaced{};
  if (vram && outcomes)
    each(*outcomes, [&](const auto& outcome) {
      if (outcome.disposition != perf::SourceDisposition::CaptureReplaced)
        return;
      const auto prior = outcome.arrival;
      const auto found = sources.find(key(prior));
      if (found == sources.end() || found->second.arrival != prior || found->second.gpu ||
          found->second.successor || outcome.producer_ns ||
          outcome.replacement_ordinal <= prior.ordinal) {
        ++invalid;
        return;
      }
      const auto later = [&](Arrival a) {
        return a.session == prior.session && a.ordinal == outcome.replacement_ordinal &&
               a.monotonic_ns >= prior.monotonic_ns;
      };
      const auto next = sources.find({prior.session, outcome.replacement_ordinal});
      bool verified = next != sources.end() && later(next->second.arrival);
      if (next == sources.end())
        each(analysis.trailing,
             [&](Arrival a) { verified |= later(a) && a.monotonic_ns >= window.end_ns; });
      if (!verified) {
        ++invalid;
        return;
      }
      found->second.successor = outcome.replacement_ordinal;
      ++displaced;
    });
  std::vector<std::uint64_t> visibility, pacing, assembled, ingested;
  auto& clock_rows = clocks["observations"] = Json::array();
  for (const auto& row :
       std::span(usb.clocks).first(std::min<std::size_t>(observed, usb.clocks.size()))) {
    const auto nullable = [](bool valid, auto value) {
      return valid ? Json(value) : Json(nullptr);
    };
    const auto a = row.arrival;
    const auto found = sources.find(key(a));
    const bool matched = found != sources.end() && found->second.arrival == a;
    const auto gpu = matched ? found->second.gpu : 0;
    const auto successor = matched ? found->second.successor : 0;
    const bool ordered = row.first_chunk_ns && row.first_chunk_ns >= a.ingress_ns &&
                         row.last_request_ns >= row.first_chunk_ns &&
                         a.monotonic_ns >= row.last_request_ns && row.ready_ns >= a.monotonic_ns &&
                         (successor || gpu >= row.ready_ns) &&
                         (!vram || (row.first_chunk_ns == a.ingress_ns &&
                                    row.ready_ns == a.monotonic_ns && row.batches && row.rounds));
    if (row.dispatched_bytes != expected)
      ++payload_changes;
    if (!matched)
      ++foreign;
    else if (std::exchange(found->second.seen, true))
      ++duplicates;
    else if (!ordered || row.dropped || row.corrupt || row.discarded)
      ++invalid;
    else {
      visibility.push_back(row.ready_ns - row.first_chunk_ns);
      assembled.push_back(row.ready_ns - row.last_request_ns);
      if (gpu)
        ingested.push_back(gpu - row.ready_ns);
      tails += (gpu ? gpu : row.ready_ns) >= window.end_ns;
    }
    clock_rows.push_back(
        {{"first_participating_request_ns", nullable(row.first_chunk_ns, row.first_chunk_ns)},
         {"dispatched_bytes", row.dispatched_bytes},
         {"session", nullable(a.session, a.session)},
         {"ordinal", nullable(a.ordinal, a.ordinal)},
         {"ingress_ns", nullable(a.ingress_ns, a.ingress_ns)},
         {"validated_ns", nullable(a.monotonic_ns, a.monotonic_ns)},
         {"ready_ns", nullable(row.ready_ns, row.ready_ns)},
         {"last_request_ns", nullable(row.last_request_ns, row.last_request_ns)},
         {"live_gpu_ready_ns", nullable(gpu, gpu)},
         {"replaced_by_ordinal", nullable(successor, successor)},
         {"pts", nullable(row.pts_present, row.pts)},
         {"scr", nullable(row.scr_present, row.scr)},
         {"sof", nullable(row.scr_present, row.sof)},
         {"batches", row.batches},
         {"compaction_rounds", row.rounds},
         {"peak_queued_requests", row.peak_queued},
         {"damaged_predecessors", row.discarded},
         {"corrupt", row.corrupt},
         {"dropped", row.dropped}});
  }
  std::uint64_t prior{};
  for (const auto& [id, source] : sources) {
    if (!source.seen || (!source.gpu && !source.successor))
      ++missing;
    if (prior && prior < source.arrival.ingress_ns)
      pacing.push_back(source.arrival.ingress_ns - prior);
    prior = source.arrival.ingress_ns;
  }
  const auto goal = expected * 8 / 9;
  intervals["payload_changes"] = payload_changes;
  intervals["frame_payload_bytes"] = expected && !payload_changes ? Json(expected) : Json(nullptr);
  intervals["throughput_reference_ns"] = goal ? Json(goal) : Json(nullptr);
  intervals["first_participating_request_to_gpu_visible"] = duration_summary_ns(visibility, goal);
  intervals["last_participating_request_to_assembly"] = duration_summary_ns(assembled);
  intervals["assembly_to_live_gpu_ready"] = duration_summary_ns(ingested);
  intervals["first_participating_request_spacing"] = duration_summary_ns(pacing);
  intervals["arrival_sources"] = sources.size();
  intervals["matched_sources"] = visibility.size();
  intervals["replaced_before_live_checkout"] = displaced;
  intervals["drain_tails"] = tails;
  intervals["duplicate_requests"] = duplicates;
  intervals["foreign_requests"] = foreign;
  intervals["invalid_request_boundaries"] = invalid;
  intervals["missing_request_boundaries"] = missing;
  usb.work.for_each([&](auto kind, const Measurement::Rectangles& work) {
    intervals["work"][kind.name] = {{"bytes", work.bytes.load()},
                                    {"operations", work.count.load()}};
  });
  usb.timing.for_each([&](auto metric, const Measurement::Samples& sample) {
    const auto count = sample.count.load();
    overflow |= count > sample.ns.size();
    if (count > sample.ns.size())
      intervals[metric.name] = {{"count", count}, {"overflow", true}};
    else {
      std::vector<std::uint64_t> values(sample.ns.begin(), sample.ns.begin() + count);
      intervals[metric.name] = duration_summary_ns(values);
      intervals[metric.name]["overflow"] = false;
    }
    using enum backend::media::live::performance::UsbDuration;
    if (metric.value == write_before_final_request ||
        metric.value == physical_completion_before_final_request)
      intervals[metric.name]["positive"] = metric.value == write_before_final_request
                                               ? usb.early_submissions.load()
                                               : usb.early_completions.load();
  });
  intervals["overflow"] = overflow;
  intervals["request_timing_complete"] =
      layout && !missing && !invalid && !duplicates && !foreign && !overflow && !payload_changes &&
      !sources.empty() && sources.size() == observed && visibility.size() == sources.size() &&
      observed == usb.frames.load() && usb.bytes.load() == expected * sources.size() &&
      !usb.drops.load() && !usb.corrupt.load();
  return intervals;
}

nlohmann::json PerformanceAudit::report_source_frames(
    const perf::AnalysisMeasurement::Window& measured, const perf::LiveMeasurement::Window& window,
    const perf::GpuMeasurement::Window* gpu, const perf::SourceMeasurement::Window* sources,
    const nlohmann::json* usb) {
  const bool direct = window.route_known.load() && usb_transport(window.route.camera);
  using Disposition = perf::SourceDisposition;
  using Window = perf::AnalysisMeasurement::Window;
  using Arrival = backend::media::capture::SourceArrival;
  using Json = nlohmann::json;

  struct Record {
    Arrival arrival{};
    Window::Ready ready{};
    Window::Provider provider{};
    Window::Presentation visible{}, analyzed{};
    Window::Release physical{}, analysis_release{};
    std::uint64_t release{}, estimated{}, estimated_analysis{}, estimated_read_release{},
        confirmations{}, retries{};
    std::uint64_t estimated_product{}, estimated_composition{}, estimated_submission{};
    std::optional<Disposition> disposition{};
    std::uint64_t producer_ns{}, replacement_ordinal{};
    bool transfer{};
  };

  std::map<std::pair<std::uint64_t, std::uint64_t>, Record> frames;
  std::set<std::uint64_t> origins, confirmed_stamps, estimated_stamps;
  bool overflow{};
  std::uint64_t stale{}, duplicates{}, gaps{};
  auto duplicate_evidence = Json::array();
  const auto duplicate = [&](std::string_view boundary, Arrival arrival,
                             Json detail = Json::object()) {
    ++duplicates;
    detail["boundary"] = boundary;
    detail["session"] = arrival.session;
    detail["ordinal"] = arrival.ordinal;
    detail["ingress_ns"] = arrival.ingress_ns;
    duplicate_evidence.push_back(std::move(detail));
  };
  const auto each = [&](const auto& inventory, auto visit) {
    const auto count = inventory.count.load();
    if (count > inventory.entries.size())
      overflow = true;
    for (const auto& row :
         std::span(inventory.entries).first(std::min<std::size_t>(count, inventory.entries.size())))
      visit(row);
  };
  const auto key = [](Arrival arrival) {
    return std::pair{arrival.session, arrival.ordinal};
  };
  each(measured.arrivals, [&](Arrival a) {
    if (!a.session || !a.ordinal || !a.monotonic_ns || !frames.emplace(key(a), Record{a}).second)
      duplicate("arrival", a);
  });
  const auto join = [&](Arrival a, auto visit) {
    const auto found = frames.find(key(a));
    if (found == frames.end() || found->second.arrival != a)
      ++stale;
    else
      visit(found->second);
  };
  if (sources)
    each(*sources, [&](const auto& row) {
      join(row.arrival, [&](auto& record) {
        if (row.disposition == Disposition::CancelledRetry)
          ++record.retries;
        else if (record.disposition)
          duplicate("disposition", row.arrival,
                    {{"first", frameworks::reflection::enum_name(*record.disposition)},
                     {"next", frameworks::reflection::enum_name(row.disposition)}});
        else {
          record.disposition = row.disposition;
          record.producer_ns = row.producer_ns;
          record.replacement_ordinal = row.replacement_ordinal;
        }
      });
    });
  std::set<std::pair<std::uint64_t, std::uint64_t>> preparations;
  auto preparation_evidence = Json::array();
  each(measured.ready, [&](auto ready) {
    join(ready.arrival, [&](auto& record) {
      // Applying a crop may prepare the retained source again. Its Live frame
      // changes, while the original capture identity and age remain unchanged.
      if (!ready.frame.valid() || !ready.gpu || ready.gpu < ready.arrival.monotonic_ns ||
          ready.origin > ready.arrival.monotonic_ns ||
          (record.ready.gpu && ready.origin != record.ready.origin))
        ++stale;
      if (!preparations.emplace(ready.frame.session, ready.frame.sequence).second)
        duplicate("ready", ready.arrival,
                  {{"frame_session", ready.frame.session},
                   {"frame_sequence", ready.frame.sequence},
                   {"first_gpu_ns", record.ready.gpu},
                   {"next_gpu_ns", ready.gpu}});
      preparation_evidence.push_back({{"session", ready.arrival.session},
                                      {"ordinal", ready.arrival.ordinal},
                                      {"frame_session", ready.frame.session},
                                      {"frame_sequence", ready.frame.sequence},
                                      {"origin_ns", ready.origin},
                                      {"gpu_ready_ns", ready.gpu}});
      if (!record.ready.gpu || ready.gpu < record.ready.gpu)
        record.ready = ready;
    });
  });
  // An arrival can have several provider settlements. Attribute quality to
  // the exact one selected by the physical join, even for a host graph entry.
  std::map<decltype(provider_key(Window::Provider{})), std::optional<bool>> projected;
  if (gpu && gpu->count <= gpu->frames.size() &&
      measured.provider_frames <= measured.providers.size()) {
    for (std::size_t i = 0; i < gpu->count; ++i) {
      const auto& frame = gpu->frames[i];
      auto [entry, unique] = projected.emplace(provider_key(frame.provider), frame.captured);
      if (!unique || !matches_provider(measured, i, frame.provider))
        entry->second.reset();
    }
  }
  std::map<decltype(Window::Frame{}.key()), Window::Provider> providers;
  each(measured.settled, [&](auto analysis) {
    join(analysis.frame.arrival, [&](auto& record) {
      if (!analysis.frame.valid() || !analysis.settled)
        ++stale;
      if (!providers.emplace(analysis.frame.key(), analysis).second)
        duplicate("provider", analysis.frame.arrival,
                  {{"model", analysis.frame.model},
                   {"detector_end_ns", analysis.frame.detector_end},
                   {"settled_ns", analysis.settled}});
      if (!record.provider.settled || analysis.settled < record.provider.settled)
        record.provider = analysis;
    });
  });
  const auto revision = [](const auto& event) {
    return std::tuple{event.arrival.session, event.arrival.ordinal, event.revision, event.model,
                      event.publication};
  };
  using Key = decltype(revision(Window::Release{}));
  std::map<Key, Window::Release> submitted, released;
  std::set<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>> transfers;
  std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, Key> textures;
  std::set<std::pair<std::uint64_t, std::uint64_t>> publications;
  std::map<Key, Window::Presentation> observed;
  std::map<Key, std::uint64_t> confirmed_publications;
  std::map<std::string, std::uint64_t> routes, analyzed_routes, estimated_routes;
  const auto treatment = [](const Window::Release& receipt) {
    return receipt.peer                ? "peer_output"
           : receipt.sampled           ? (receipt.edited ? "exclusive_edit" : "direct_sample")
           : receipt.source_generation ? "final_output"
                                       : "rgba";
  };
  const auto valid_sampling = [](const Window::Release& event) {
    if (!event.sampled)
      return !event.peer;
    if (!event.source_epoch || !event.sampled_epoch || !event.sampled_generation ||
        !event.sampled_span || event.sampled_slot >= frameworks::gpu::kDmaSlots ||
        std::uint64_t{event.sampled_offset} + event.sampled_span > frameworks::gpu::kDmaSlotBytes)
      return false;
    if (event.peer)
      return !event.edited && event.sampled_epoch != event.source_epoch;
    return event.sampled_epoch == event.source_epoch &&
           (event.edited ? event.sampled_generation != event.source_generation
                         : event.sampled_generation == event.source_generation) &&
           event.sampled_slot == event.slot && event.sampled_offset == event.offset &&
           event.sampled_span == event.span;
  };
  std::uint64_t peer{}, device{}, lost{};
  each(measured.submissions, [&](auto event) {
    join(event.arrival, [&](auto& record) {
      record.transfer = true;
      if (!event.publication || !event.settled || event.composition > event.settled)
        ++stale;
      const bool inserted = submitted.emplace(revision(event), event).second,
                 publication = publications.emplace(event.device, event.publication).second;
      if (!inserted || !publication)
        duplicate("submission", event.arrival,
                  {{"revision", event.revision},
                   {"publication", event.publication},
                   {"device", event.device},
                   {"unique_revision", inserted},
                   {"unique_publication", publication}});
    });
  });
  each(measured.releases, [&](auto event) {
    join(event.arrival, [&](auto& record) {
      record.transfer = true;
      if (!event.transfer || !event.device || !event.allocation || !event.revision ||
          !event.composition || event.settled < event.composition ||
          (device && device != event.device))
        ++stale;
      if (!valid_sampling(event))
        ++stale;
      const auto expected = submitted.find(revision(event));
      if (expected == submitted.end())
        ++lost;
      else {
        auto same = expected->second;
        if (event.settled < same.settled)
          ++stale;
        same.settled = event.settled;
        if (same != event)
          ++stale;
      }
      device = event.device;
      const bool transfer =
                     transfers.emplace(event.device, event.allocation, event.transfer).second,
                 inserted = released.emplace(revision(event), event).second;
      if (!transfer || !inserted)
        duplicate("release", event.arrival,
                  {{"revision", event.revision},
                   {"publication", event.publication},
                   {"device", event.device},
                   {"allocation", event.allocation},
                   {"transfer", event.transfer},
                   {"unique_revision", inserted},
                   {"unique_transfer", transfer}});
    });
  });
  each(measured.physical, [&](auto event) {
    join(event.arrival, [&](auto& record) {
      if (!event.texture || !event.peer || !event.surface || !event.revision || !event.stamp ||
          !event.product || (peer && peer != event.peer))
        ++stale;
      peer = event.peer;
      const auto [texture, inserted] =
          textures.emplace(std::tuple{event.peer, event.surface, event.texture}, revision(event));
      if (!inserted && texture->second != revision(event))
        ++stale;
      auto [observation, first] = observed.try_emplace(revision(event), event);
      if (!first && observation->second.estimated && !event.estimated)
        observation->second = event;
      const auto found = released.find(revision(event));
      const auto receipt = found == released.end() ? Window::Release{} : found->second;
      if (!receipt.settled)
        ++lost;
      else if (receipt.composition < event.arrival.monotonic_ns ||
               receipt.composition > event.stamp)
        ++stale;
      if (event.detector) {
        const auto provider =
            providers.find(Window::Frame{event.arrival, event.model, event.detector}.key());
        if (provider == providers.end() || provider->second.settled < event.detector ||
            provider->second.settled > event.product)
          ++stale;
        else if (event.estimated) {
          if (!record.estimated_analysis || event.stamp < record.estimated_analysis) {
            record.estimated_analysis = event.stamp;
            record.estimated_read_release = receipt.settled;
            record.estimated_product = event.product;
            record.estimated_composition = receipt.composition;
            if (const auto issued = submitted.find(revision(event)); issued != submitted.end())
              record.estimated_submission = issued->second.settled;
          }
        } else if (!record.analyzed.stamp || event.stamp < record.analyzed.stamp) {
          record.analyzed = event;
          record.analysis_release = receipt;
          record.provider = provider->second;
        }
      }
      if (event.estimated) {
        if (event.stamp < event.product || event.product < event.arrival.monotonic_ns ||
            (receipt.settled && receipt.settled < event.product))
          ++stale;
        if (!record.estimated || event.stamp < record.estimated)
          record.estimated = event.stamp;
      } else {
        ++record.confirmations;
        if (receipt.settled && submitted.contains(revision(event)) &&
            confirmed_publications.emplace(revision(event), event.stamp).second) {
          ++routes[treatment(receipt)];
          if (event.detector)
            ++analyzed_routes[treatment(receipt)];
        }
        if (!record.visible.stamp || event.stamp < record.visible.stamp) {
          record.visible = event;
          record.physical = receipt;
          record.release = receipt.settled;
        }
      }
    });
  });
  std::uint64_t unpresented{};
  for (const auto& [publication_key, receipt] : submitted) {
    if (!released.contains(publication_key))
      ++lost;
    else if (!observed.contains(publication_key))
      // A completed GPU read may be superseded before a compositor draw.
      // Preserve that population without inventing feedback or lost custody.
      ++unpresented;
  }
  Json report;
  auto& rows = report["frames"] = Json::array();
  each(measured.operations, [&](const auto& op) {
    if (const auto it = frames.find({op.session, op.ordinal}); it != frames.end())
      it->second.transfer = true;
  });
  std::vector<std::uint64_t> ages, analyzed_ages;
  std::uint64_t missing_analysis{}, analyzed_misses{}, newer_misses{}, estimated_sources{},
      estimated_misses{}, read_misses{};
  using Stamp = std::pair<std::uint64_t, std::uint64_t>;
  std::map<std::uint64_t, std::vector<Stamp>> arrivals;
  for (const auto& [frame_key, frame] : frames)
    arrivals[frame.arrival.session].emplace_back(frame.arrival.monotonic_ns, frame.arrival.ordinal);
  each(measured.trailing, [&](Arrival arrival) {
    if (!arrival.session || !arrival.ordinal || arrival.monotonic_ns < window.end_ns) {
      ++stale;
      return;
    }
    arrivals[arrival.session].emplace_back(arrival.monotonic_ns, arrival.ordinal);
  });
  for (auto& [session, times] : arrivals) {
    std::ranges::sort(times);
    for (std::size_t i = 1; i < times.size(); ++i)
      if (times[i].second <= times[i - 1].second ||
          (times[i].first >= window.end_ns && times[i].second != times[i - 1].second + 1))
        ++stale;
  }
  std::uint64_t unknown_lag{};
  const auto newer_at = [&](const Arrival& a, std::uint64_t end) -> Json {
    if (!end || end < a.monotonic_ns)
      return nullptr;
    const auto& times = arrivals.at(a.session);
    if (end >= window.end_ns && end >= times.back().first) {
      ++unknown_lag;
      return nullptr;
    }
    const auto last = std::ranges::upper_bound(times, Stamp{end, UINT64_MAX});
    if (last == times.begin() || (last - 1)->second < a.ordinal) {
      ++unknown_lag;
      return nullptr;
    }
    return (last - 1)->second - a.ordinal;
  };
  std::set<std::uint64_t> completions;
  std::map<std::string, std::uint64_t> outcomes;
  std::uint64_t settled_in_window{}, unaccounted{}, superseded{}, retries{},
      analysis_elapsed_misses{};
  const auto beyond = [](const Json& lag) {
    return !lag.is_null() && lag > backend::media::live::kMaximumLiveFrameLag;
  };
  std::uint64_t preceding_settlement{}, waiting_while_busy{}, drained{}, unclaimed{};
  std::vector<std::uint64_t> elapsed;
  std::uint64_t repeats{}, misses{}, skipped{}, missing_ready{}, missing_ingress{},
      missing_release{}, missing_origin{}, missing_feedback{}, invalid{}, confirmed{};
  Arrival previous{};
  const auto time = [](std::uint64_t n) {
    return n ? Json(n) : Json(nullptr);
  };
  for (const auto& [identity, frame] : frames) {
    const auto& a = frame.arrival;
    const auto& p = frame.visible;
    if (a.session == previous.session && a.ordinal > previous.ordinal + 1)
      gaps += a.ordinal - previous.ordinal - 1;
    if (a.session != previous.session)
      preceding_settlement = 0;
    if (frame.provider.settled) {
      if (frame.ready.gpu && frame.ready.gpu <= preceding_settlement)
        ++waiting_while_busy;
      preceding_settlement = frame.provider.settled;
    }
    previous = a;
    missing_ingress += !a.ingress_ns;
    const auto origin = frame.ready.gpu ? frame.ready.origin : frame.producer_ns;
    missing_origin += !direct && !origin;
    if (origin)
      origins.insert(origin);
    missing_ready += !frame.ready.gpu;
    missing_feedback += !p.stamp;
    missing_release += !frame.release;
    skipped += !frame.provider.settled;
    retries += frame.retries;
    const auto disposition = frame.disposition;
    const bool before_transfer =
        disposition == Disposition::DrainReplaced || disposition == Disposition::CaptureReplaced;
    if (before_transfer) {
      // Require an actual later arrival, including a successor just beyond
      // this window. USB VRAM has a device completion in place of a producer PTS.
      const auto& session = arrivals.at(a.session);
      const auto successor = std::ranges::find(session, frame.replacement_ordinal, &Stamp::second);
      const bool desktop = window.route.desktop != backend::media::capture::DesktopTransport::Auto;
      const bool camera = disposition == Disposition::CaptureReplaced &&
                          (window.route.camera == CaptureTransport::V4l2 ||
                           window.route.camera == CaptureTransport::UsbVramDma);
      const bool clock_valid = direct ? !origin && camera : origin && origin <= a.monotonic_ns;
      if (!window.route_known.load() || (!desktop && !camera) || !clock_valid ||
          frame.replacement_ordinal <= a.ordinal || successor == session.end() ||
          successor->first < a.monotonic_ns || frame.ready.gpu || frame.transfer || frame.retries ||
          frame.estimated || p.stamp)
        ++invalid;
      if (disposition == Disposition::DrainReplaced)
        ++drained;
      else
        ++unclaimed;
    } else if (frame.producer_ns || frame.replacement_ordinal)
      ++invalid;
    const bool replaced = before_transfer || disposition == Disposition::IngressReplaced ||
                          disposition == Disposition::PendingReplaced ||
                          disposition == Disposition::StalePending ||
                          disposition == Disposition::Superseded;
    superseded += replaced;
    if (disposition)
      ++outcomes[std::string(frameworks::reflection::enum_name(*disposition))];
    if (disposition && frame.provider.settled)
      duplicate("provider_and_disposition", a,
                {{"disposition", frameworks::reflection::enum_name(*disposition)}});
    if (!frame.provider.settled && !replaced)
      ++unaccounted;
    settled_in_window += frame.provider.settled >= window.begin_ns &&
                         frame.provider.settled < window.end_ns && frame.provider.settled != 0;
    if (frame.confirmations)
      repeats += frame.confirmations - 1;
    if (p.stamp >= window.begin_ns && p.stamp < window.end_ns) {
      ++confirmed;
      confirmed_stamps.insert(p.stamp);
    }
    const auto& analyzed = frame.analyzed;
    missing_analysis += !analyzed.stamp;
    const bool ordered = a.ingress_ns <= a.monotonic_ns &&
                         (!frame.ready.gpu || frame.ready.gpu >= a.monotonic_ns) &&
                         (!frame.ready.origin || frame.ready.origin <= a.monotonic_ns) &&
                         (!frame.provider.settled ||
                          (frame.provider.frame.detector_end >= frame.ready.gpu &&
                           frame.provider.settled >= frame.provider.frame.detector_end)) &&
                         (!frame.estimated || frame.estimated >= frame.ready.gpu) &&
                         (!p.stamp || (p.stamp >= p.product && p.product >= frame.ready.gpu &&
                                       p.product >= a.monotonic_ns &&
                                       (!frame.release || frame.release >= p.product)));
    invalid += !ordered;
    Json latency = nullptr;
    if (ordered && a.ingress_ns && p.stamp) {
      const auto age = p.stamp - a.ingress_ns;
      ages.push_back(age);
      latency = age;
      misses += age > perf::capture_deadline_ns;
    }
    Json analyzed_latency = nullptr;
    if (ordered && a.ingress_ns && analyzed.stamp && analyzed.stamp >= analyzed.product) {
      const auto age = analyzed.stamp - a.ingress_ns;
      analyzed_ages.push_back(age);
      analyzed_latency = age;
      analyzed_misses += age > perf::capture_deadline_ns;
    }
    const auto& receipt = frame.physical;
    const auto route = !frame.release ? Json(nullptr) : Json(treatment(receipt));
    const auto submission = submitted.find(revision(p));
    const auto newer = [&](std::uint64_t end) {
      return newer_at(a, end);
    };
    const auto newer_analyzed = newer(analyzed.stamp);
    const auto settled_lag = newer(frame.provider.settled);
    newer_misses += beyond(settled_lag) || beyond(newer_analyzed);
    // Weston's virtual completion timer cannot qualify display latency. Measure
    // the actual GPU read of that exact publication and report both populations.
    Json read_lag = nullptr, estimated_lag = nullptr;
    if (frame.estimated_analysis && frame.estimated_analysis >= window.begin_ns &&
        frame.estimated_analysis < window.end_ns) {
      ++estimated_sources;
      estimated_stamps.insert(frame.estimated_analysis);
      read_lag = newer(frame.estimated_read_release);
      estimated_lag = newer(frame.estimated_analysis);
    }
    if (ordered && a.ingress_ns && frame.provider.settled) {
      elapsed.push_back(frame.provider.settled - a.ingress_ns);
      analysis_elapsed_misses += elapsed.back() > perf::capture_deadline_ns;
    }
    if (analyzed.stamp >= window.begin_ns && analyzed.stamp < window.end_ns)
      completions.insert(analyzed.stamp);
    const auto detector_lag = newer(frame.provider.frame.detector_end);
    const auto endpoint = projected.find(provider_key(frame.provider));
    const Json estimated = endpoint != projected.end() && endpoint->second.has_value()
                               ? Json(*endpoint->second)
                               : Json(nullptr);
    rows.push_back(
        {{"source_disposition",
          disposition ? Json(frameworks::reflection::enum_name(*disposition)) : Json(nullptr)},
         {"cancelled_retries", frame.retries},
         {"newer_at_settlement", settled_lag},
         {"detector_end_estimated", estimated},
         {"newer_at_detector_estimated", detector_lag.is_null() ? Json(nullptr) : estimated},
         {"newer_at_detector", detector_lag},
         {"estimated_product_ns", time(frame.estimated_product)},
         {"estimated_composition_ns", time(frame.estimated_composition)},
         {"estimated_submission_ns", time(frame.estimated_submission)},
         {"estimated_analysis_ns", time(frame.estimated_analysis)},
         {"estimated_read_release_ns", time(frame.estimated_read_release)},
         {"newer_at_estimated_display", estimated_lag},
         {"newer_at_estimated_read_release", read_lag},
         {"newer_at_commit", newer(p.product)},
         {"newer_at_display", newer(p.stamp)},
         {"newer_at_analysis_display", newer_analyzed},
         {"newer_at_release", newer(frame.release)},
         {"newer_at_analysis_release", newer(frame.analysis_release.settled)},
         {"session", a.session},
         {"source_ordinal", a.ordinal},
         {"source_origin_ns", time(origin)},
         {"replaced_by_ordinal", time(frame.replacement_ordinal)},
         {"first_ingress_ns", time(a.ingress_ns)},
         {"publication", receipt.publication},
         {"analyzed_publication", analyzed.publication},
         {"sampled_slot", receipt.sampled_slot},
         {"sampled_offset", receipt.sampled_offset},
         {"sampled_span", receipt.sampled_span},
         {"validated_ns", a.monotonic_ns},
         {"gpu_ready_ns", time(frame.ready.gpu)},
         {"detector_end_ns", time(frame.provider.frame.detector_end)},
         {"provider_settled_ns", time(frame.provider.settled)},
         {"logical_commit_ns", time(p.product)},
         {"composition_ns", time(receipt.composition)},
         {"physical_transfer", time(receipt.transfer)},
         {"device_incarnation", time(receipt.device)},
         {"peer", time(p.peer)},
         {"surface", time(p.surface)},
         {"model", time(p.model)},
         {"product_revision", time(p.revision)},
         {"submitted_ns",
          submission == submitted.end() ? Json(nullptr) : time(submission->second.settled)},
         {"presentation_route", route},
         {"sampled_generation", time(receipt.sampled_generation)},
         {"sampled_revision", receipt.sampled ? Json(receipt.sampled_revision) : Json(nullptr)},
         {"source_epoch", time(receipt.source_epoch)},
         {"source_generation", time(receipt.source_generation)},
         {"source_slot", receipt.source_generation ? Json(receipt.slot) : Json(nullptr)},
         {"source_offset", receipt.source_generation ? Json(receipt.offset) : Json(nullptr)},
         {"source_useful_bytes", time(receipt.useful)},
         {"source_reserved_bytes", time(receipt.padded)},
         {"initialized_bytes", time(receipt.initialized)},
         {"source_pool_resident_bytes", time(receipt.pool_resident)},
         {"logical_aliases_at_capture", time(receipt.source_aliases)},
         {"independent_charge", receipt.independent},
         {"available_callbacks_at_capture",
          receipt.source_generation ? Json(receipt.callbacks) : Json(nullptr)},
         {"source_span", time(receipt.span)},
         {"output_allocation", time(receipt.allocation)},
         {"output_resident_bytes", time(receipt.output_bytes)},
         {"external_release_ns", time(frame.release)},
         {"estimated_ns", time(frame.estimated)},
         {"confirmed_ns", time(p.stamp)},
         {"analyzed_revision", time(analyzed.revision)},
         {"analyzed_texture", time(analyzed.texture)},
         {"analyzed_model", time(analyzed.model)},
         {"analyzed_composition_ns", time(frame.analysis_release.composition)},
         {"analyzed_transfer", time(frame.analysis_release.transfer)},
         {"analyzed_release_ns", time(frame.analysis_release.settled)},
         {"analyzed_allocation", time(frame.analysis_release.allocation)},
         {"analyzed_sampled_generation", time(frame.analysis_release.sampled_generation)},
         {"analyzed_confirmation_ns", time(analyzed.stamp)},
         {"analyzed_latency_ns", analyzed_latency},
         {"texture", time(p.texture)},
         {"latency_ns", latency},
         {"physical_presentations", frame.confirmations}});
  }
  // A supersession inside one dequeue never received a delivery sequence.
  // Only the published, unclaimed frames explain gaps in the consumer's count.
  const auto capture_drops = window.counters[perf::CounterMetric::capture_drops_observed].load();
  const auto ingress_drops = window.counters[perf::CounterMetric::ingress_drops].load();
  const auto dropped = capture_drops + ingress_drops;
  const auto replaced = window.counters[perf::CounterMetric::ingress_replaced].load();
  overflow |= measured.provider_frames > measured.providers.size() ||
              measured.commit_count > measured.commits.size();
  const auto check = [&](auto, const auto& sample) {
    overflow |= sample.count.load() > sample.ns.size();
  };
  measured.durations.for_each(check);
  window.durations.for_each(check);
  overflow |= measured.operations.count.load() > measured.operations.entries.size();
  const bool clocks = direct ? usb && usb->value("request_timing_complete", false) &&
                                   usb->value("matched_sources", 0ULL) == frames.size() &&
                                   usb->value("replaced_before_live_checkout", 0ULL) == unclaimed &&
                                   origins.empty()
                             : !missing_origin;
  const bool complete = clocks && !frames.empty() && !lost && !overflow && !stale && !duplicates &&
                        !gaps && !invalid && !ingress_drops && capture_drops == unclaimed &&
                        !unaccounted && !missing_ingress && missing_ready == drained + unclaimed &&
                        !measured.incomplete_frames && !measured.mismatched_frames &&
                        !measured.display_changes && !measured.readback_failures &&
                        !window.counters[perf::CounterMetric::overlapping_loss_reports].load() &&
                        !window.counters[perf::CounterMetric::invalid_display_clocks].load();
  const auto interval = completions.size() > 1
                            ? double(*completions.rbegin() - *completions.begin()) /
                                  static_cast<double>(completions.size() - 1)
                            : 0.0;
  using Operation = frameworks::gpu::ImagePixelTransfer;
  using Sample = frameworks::gpu::ImageTransferSample;
  using Product = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
  std::map<Product, std::vector<Sample>> operations;
  each(measured.operations, [&](const auto& op) {
    operations[{op.session, op.ordinal, op.sample.revision}].push_back(op.sample);
  });
  auto& costs = report["operation_evidence"] = Json::array();
  std::map<std::string, unsigned> measured_routes;
  std::set<Product> joined_operations;
  std::uint64_t estimated_reads{};
  auto& late_reads = report["headless_missed_publications"] = Json::array();
  // GPU read settlement and pixel operations do not require a hardware display
  // clock. Keep its quality explicit; confirmed latency and rate remain above.
  for (const auto& [identity, observation] : observed) {
    const auto release = released.find(identity);
    if (release == released.end() || !submitted.contains(identity))
      continue;
    const auto& receipt = release->second;
    const auto& a = receipt.arrival;
    if (observation.estimated)
      ++estimated_routes[treatment(receipt)];
    const auto display_lag = newer_at(a, observation.stamp);
    const auto release_lag = newer_at(a, receipt.settled);
    // Throughput counts a source once. Its distinct publications can use
    // different detector passes and GPU reads, even on the same revision.
    if (observation.estimated && observation.detector && observation.stamp >= window.begin_ns &&
        observation.stamp < window.end_ns) {
      ++estimated_reads;
      const auto provider =
          providers.find(Window::Frame{a, observation.model, observation.detector}.key());
      const auto settled_lag =
          provider == providers.end() ? Json(nullptr) : newer_at(a, provider->second.settled);
      if (settled_lag.is_null() || beyond(settled_lag) || release_lag.is_null() ||
          beyond(release_lag)) {
        ++read_misses;
        late_reads.push_back({{"session", a.session},
                              {"ordinal", a.ordinal},
                              {"publication", receipt.publication},
                              {"revision", receipt.revision},
                              {"newer_at_settlement", settled_lag},
                              {"newer_at_release", release_lag}});
      }
      estimated_misses += display_lag.is_null() || beyond(display_lag);
    }
    if (!receipt.source_generation)
      continue;
    const auto route = treatment(receipt);
    const Product product{a.session, a.ordinal, receipt.revision};
    joined_operations.insert(product);
    const auto& samples = operations[product];
    bool measured_ok = valid_sampling(receipt) && receipt.source_epoch && receipt.span &&
                       (!receipt.edited || receipt.sampled_revision) && receipt.independent &&
                       receipt.useful && receipt.padded >= receipt.useful && receipt.initialized &&
                       receipt.pool_resident >= receipt.padded && receipt.source_aliases;
    const auto expected = receipt.edited ? 3U : receipt.sampled && !receipt.peer ? 0U : 1U;
    measured_ok &= samples.size() == expected;
    auto launches = Json::array();
    std::uint64_t previous_end{};
    for (std::size_t i = 0; i < samples.size(); ++i) {
      const auto& op = samples[i];
      const auto kind = op.operation;
      const auto required = !receipt.edited ? Operation::Output
                            : i == 0        ? Operation::Snapshot
                            : i == 1        ? Operation::InPlace
                                            : Operation::Restore;
      const auto name = kind == Operation::Output     ? "output"
                        : kind == Operation::Snapshot ? "snapshot"
                        : kind == Operation::InPlace  ? "in_place"
                                                      : "restore";
      const auto wall = op.completed > op.started ? op.completed - op.started : 0;
      measured_ok &= kind == required && op.started >= a.monotonic_ns &&
                     op.started >= previous_end && wall && op.gpu_ns && op.write_bytes &&
                     op.read_bytes;
      if (receipt.edited)
        measured_ok &= op.reserved_root && op.reserved_root == samples.front().reserved_root &&
                       op.reserved_root >= samples.front().write_bytes &&
                       std::uint64_t{op.reserved_root} + op.secondary_resident <= receipt.padded;
      if (kind == Operation::Restore)
        measured_ok &= op.started >= receipt.settled &&
                       op.write_bytes == samples.front().write_bytes &&
                       op.read_bytes == op.write_bytes;
      if (kind == Operation::Snapshot)
        measured_ok &= op.read_bytes == op.write_bytes && op.write_bytes <= receipt.useful;
      if (kind == Operation::InPlace)
        measured_ok &= op.read_bytes * 3 == op.write_bytes * 7 &&
                       op.write_bytes <= samples.front().write_bytes;
      if (kind == Operation::Output) {
        const auto channels = receipt.peer ? 3U : 4U;
        measured_ok &= (op.read_bytes * channels == op.write_bytes * 7 ||
                        op.read_bytes * channels == op.write_bytes * 3) &&
                       op.completed <= receipt.composition;
        measured_ok &= receipt.peer ? op.write_bytes <= receipt.sampled_span &&
                                          receipt.sampled_span - op.write_bytes < 4
                                    : op.write_bytes <= receipt.output_bytes;
      }
      previous_end = op.completed;
      launches.push_back({{"kind", name},
                          {"begin_ns", op.started},
                          {"end_ns", time(op.completed)},
                          {"wall_ns", time(wall)},
                          {"gpu_ns", time(op.gpu_ns)},
                          {"timing_events_created", op.events_created},
                          {"reserved_root_bytes", op.reserved_root},
                          {"secondary_resident_bytes", op.secondary_resident},
                          {"read_bytes", op.read_bytes},
                          {"write_bytes", op.write_bytes}});
    }
    if (measured_ok)
      ++measured_routes[route];
    costs.push_back(
        {{"session", a.session},
         {"ordinal", a.ordinal},
         {"revision", receipt.revision},
         {"publication", receipt.publication},
         {"allocation", receipt.allocation},
         {"transfer", receipt.transfer},
         {"route", route},
         {"independent", receipt.independent},
         {"charged_bytes", receipt.padded},
         {"slot", receipt.slot},
         {"generation", receipt.source_generation},
         {"source_epoch", receipt.source_epoch},
         {"sampled_epoch", receipt.sampled_epoch},
         {"sampled_slot", receipt.sampled_slot},
         {"sampled_offset", receipt.sampled_offset},
         {"sampled_span", receipt.sampled_span},
         {"sampled_generation", receipt.sampled_generation},
         {"sampled_revision", receipt.sampled_revision},
         {"initialized_bytes", receipt.initialized},
         {"logical_aliases", receipt.source_aliases},
         {"callbacks_free", receipt.callbacks},
         {"output_resident_bytes", receipt.output_bytes},
         {"useful_bytes", receipt.useful},
         {"pool_resident", receipt.pool_resident},
         {"display_clock", observation.estimated ? "estimated" : "confirmed"},
         {"confirmed_ns", observation.estimated ? Json(nullptr) : time(observation.stamp)},
         {"estimated_ns", observation.estimated ? time(observation.stamp) : Json(nullptr)},
         {"newer_at_display", display_lag},
         {"newer_at_release", release_lag},
         {"release_ns", receipt.settled},
         {"complete", measured_ok},
         {"operations", std::move(launches)}});
  }
  std::size_t unpaired_operations{};
  for (const auto& [product_key, samples] : operations)
    if (!joined_operations.contains(product_key))
      unpaired_operations += samples.size();
  report["unpaired_operations"] = unpaired_operations;
  Json availability;
  for (const auto* name : {"direct_sample", "final_output", "exclusive_edit", "peer_output"})
    availability[name] = measured_routes.contains(name) ? "measured"
                         : routes.contains(name)        ? "incomplete"
                                                        : "unavailable";
  const auto rate = [&](std::uint64_t count) -> Json {
    return window.end_ns > window.begin_ns
               ? Json(1e9 * static_cast<double>(count) /
                      static_cast<double>(window.end_ns - window.begin_ns))
               : Json(nullptr);
  };
  report.update(
      {{"capture_fps", rate(frames.size())},
       {"analysis_fps", rate(settled_in_window)},
       {"confirmed_fps", rate(confirmed_stamps.size())},
       {"settled_in_window", settled_in_window},
       {"ready_before_prior_settlement", waiting_while_busy},
       {"unaccounted_or_failed", unaccounted},
       {"source_dispositions", outcomes},
       {"cancelled_retries", retries},
       {"first_ingress_to_settlement", duration_summary_ns(elapsed, perf::capture_deadline_ns)},
       {"settlement_deadline_misses", analysis_elapsed_misses},
       {"physical_routes", routes},
       {"analyzed_routes", analyzed_routes},
       {"treatment_evidence", availability},
       {"submitted_reads", submitted.size()},
       {"released_reads", released.size()},
       {"unpresented_publications", unpresented},
       {"useful_completions", completions.size()},
       {"mean_useful_interval_ns", interval > 0 ? Json(interval) : Json(nullptr)},
       {"useful_fps", interval > 0 ? Json(1e9 / interval) : Json(nullptr)},
       {"target_interval_ns", 1e9 / perf::capture_target_fps},
       {"newer_unknown", unknown_lag},
       {"ten_newer_misses", newer_misses},
       {"clock", "CLOCK_MONOTONIC"},
       {"deadline_ns", perf::capture_deadline_ns},
       {"deadline_misses", misses},
       {"first_ingress_to_confirmed",
        PerformanceAudit::duration_summary_ns(ages, perf::capture_deadline_ns)},
       {"overflow", overflow},
       {"duplicates", duplicates},
       {"duplicate_evidence", std::move(duplicate_evidence)},
       {"preparation_evidence", std::move(preparation_evidence)},
       {"stale", stale},
       {"ordinal_gaps", gaps},
       {"invalid_clocks", invalid},
       {"unique_sources", frames.size()},
       {"distinct_confirmed_in_window", confirmed},
       {"missing_feedback", missing_feedback},
       {"missing_ingress", missing_ingress},
       {"missing_source_origin", missing_origin},
       {"missing_gpu_ready", missing_ready},
       {"replaced_before_transfer", drained + unclaimed},
       {"missing_external_release", missing_release},
       {"unpaired_confirmations", lost},
       {"skipped_analysis", skipped},
       {"repeats", repeats},
       {"producer_clock", direct ? "uncorrelated" : "source"},
       {"unique_origin_stamps", origins.size()},
       {"distinct_confirmation_stamps", confirmed_stamps.size()},
       {"missing_analyzed_confirmation", missing_analysis},
       {"first_ingress_to_analyzed_confirmation",
        PerformanceAudit::duration_summary_ns(analyzed_ages, perf::capture_deadline_ns)},
       {"analyzed_deadline_misses", analyzed_misses},
       {"input_drops", dropped},
       {"superseded", superseded},
       {"ingress_replaced_in_interval", replaced},
       {"coverage_complete", complete},
       {"estimated_routes", estimated_routes},
       {"estimated_analyzed_sources", estimated_sources},
       {"estimated_analyzed_stamps", estimated_stamps.size()},
       {"estimated_ten_newer_misses", estimated_misses},
       {"estimated_analyzed_reads", estimated_reads},
       {"headless_read_misses", read_misses},
       {"headless_read_budget_pass", complete && !unknown_lag && !newer_misses && !read_misses &&
                                         estimated_reads && !estimated_stamps.empty()},
       {"estimated_budget_pass", complete && !unknown_lag && !newer_misses && !estimated_misses &&
                                     !estimated_stamps.empty()},
       {"budget_pass", complete && !unknown_lag && !newer_misses && !analyzed_ages.empty() &&
                           !completions.empty()}});
  return report;
}

namespace {
void report_analyzed_presentations(nlohmann::json& evidence,
                                   const perf::AnalysisMeasurement::Window& window,
                                   perf::AnalysisCoverage coverage, std::uint64_t period) {
  using D = perf::AnalysisDuration;
  const bool distinct = coverage == perf::AnalysisCoverage::distinct_forward;
  const bool known = frameworks::reflection::enum_contains(coverage);
  const bool display_overflow = window.commit_count > window.commits.size();
  const bool join_overflow = display_overflow || window.provider_frames > window.providers.size();
  const auto scope = frameworks::reflection::enum_name(coverage);
  auto& matched = evidence["matched_provider_commits"];
  matched = {{"scope", known ? nlohmann::json(scope) : nlohmann::json(nullptr)},
             {"overflow", join_overflow},
             {"observed_commits", window.commit_count},
             {"unmatched", nullptr},
             {"ambiguous", nullptr},
             {"matched", nullptr}};
  if (distinct && display_overflow) {
    matched["observed_commits_at_least"] = window.commit_count;
    matched["observed_commits"] = nullptr;
  }
  window.durations.for_each([&](auto metric, const auto& sample) {
    const auto origin = perf::analysis_clocks[static_cast<std::size_t>(metric.value)].origin;
    if (origin == perf::AnalysisOrigin::Readback || origin == perf::AnalysisOrigin::Operation ||
        coverage == perf::AnalysisCoverage::first_source)
      evidence[metric.name] =
          distribution(sample, origin == perf::AnalysisOrigin::Source ? period : 0);
    else
      evidence[metric.name] = nullptr;
  });
  if (!known || (distinct && display_overflow))
    evidence["missing_source"] = evidence["invalid_source"] = nullptr;
  if (!known || display_overflow)
    return;
  std::map<decltype(window.providers.front().frame.key()), std::uint64_t> providers;
  if (!join_overflow)
    for (const auto& provider : std::span(window.providers).first(window.provider_frames)) {
      if (!provider.frame.valid() || provider.settled < provider.frame.detector_end)
        continue;
      const auto [it, inserted] = providers.emplace(provider.frame.key(), provider.settled);
      if (!inserted)
        it->second = 0;  // Two indistinguishable forwards.
    }
  perf::MetricValues<D, std::vector<std::uint64_t>> raw, joined;
  std::uint64_t unmatched{}, ambiguous{}, missing_source{}, invalid_source{};
  for (const auto& c : std::span(window.commits).first(window.commit_count)) {
    if (!c.valid()) {
      ++unmatched;
      continue;
    }
    if (distinct) {
      c.visit_ages([&](D metric, std::uint64_t age) { raw[metric].push_back(age); });
      missing_source += !c.produced;
      invalid_source += c.produced > c.product;
    }
    if (join_overflow)
      continue;
    const auto provider = providers.find(c.frame.key());
    if (provider == providers.end() || provider->second > c.product) {
      ++unmatched;
      continue;
    }
    if (!provider->second) {
      ++ambiguous;
      continue;
    }
    c.visit_ages([&](D metric, std::uint64_t age) { joined[metric].push_back(age); });
  }
  if (distinct) {
    evidence["missing_source"] = missing_source;
    evidence["invalid_source"] = invalid_source;
  }
  if (!join_overflow) {
    matched["unmatched"] = unmatched;
    matched["ambiguous"] = ambiguous;
    matched["matched"] = window.commit_count - unmatched - ambiguous;
  }
  for (const auto quality : perf::analyzed_endpoints) {
    for (const auto endpoint : {quality.arrival, quality.source}) {
      const auto threshold = endpoint.value == quality.source.value ? period : 0;
      if (distinct) {
        auto& all = evidence[endpoint.name] =
            PerformanceAudit::duration_summary_ns(raw[endpoint.value], threshold);
        all["overflow"] = false;
      }
      if (!join_overflow)
        matched[endpoint.name] =
            PerformanceAudit::duration_summary_ns(joined[endpoint.value], threshold);
    }
  }
}
}  // namespace

nlohmann::json PerformanceAudit::capture_targets(const nlohmann::json& windows,
                                                 const nlohmann::json& source_rate,
                                                 const nlohmann::json& outputs,
                                                 std::string_view socket) {
  using Json = nlohmann::json;
  constexpr auto target = perf::capture_target_fps;
  constexpr auto minimum = target * perf::capture_analysis_seconds;
  Json source = nullptr, display = nullptr, refresh = nullptr;
  if (source_rate.is_array() && source_rate.size() == 2 && source_rate[0].is_number_integer() &&
      source_rate[1].is_number_integer() && source_rate[0] > 0 && source_rate[1] > 0)
    source = source_rate[0].get<std::uint64_t>() >= target * source_rate[1].get<std::uint64_t>();
  // Multiple active outputs have no verified surface-to-output association.
  if (outputs.is_array() && outputs.size() == 1) {
    const auto mode = outputs.front().value("current_mode", std::string{});
    constexpr std::string_view key = "refresh: ";
    if (const auto position = mode.find(key); position != std::string::npos) {
      const auto* last = mode.data() + mode.size();
      double hz{};
      const auto [end, ec] = std::from_chars(mode.data() + position + key.size(), last, hz);
      if (ec == std::errc{} && std::isfinite(hz) && hz > 0 &&
          std::string_view(end, last).starts_with(" Hz")) {
        refresh = hz;
        display = hz >= target;
      }
    }
  }
  // Only our private Weston output has no hardware presentation clock. Never
  // promote its estimates to a physical qualification, even at the target rate.
  const bool headless = socket == "wayland-mmltk" && outputs.is_array() && outputs.size() == 1 &&
                        outputs.front().value("name", "") == "headless";
  Json treatments = Json::array(), reference_route = nullptr;
  bool all = true, virtual_target = headless;
  for (const auto& row : windows) {
    if (row.at("stage") != requirements(WorkloadStage::Analysis).name)
      continue;
    const Json::json_pointer path("/native/analysis/source_to_display");
    const bool observed = row.contains(path) && row.at(path).is_object();
    const auto& browser = row.at("browser");
    const auto route = row.value("capture_route", Json::object());
    if (reference_route.is_null())
      reference_route = route;
    const auto rate = route.value("rate", Json::array());
    const bool negotiated = route.value("width", 0) == 1920 && route.value("height", 0) == 1080 &&
                            route == reference_route && route.value("known", false) &&
                            !route.value("changed", true) && rate.is_array() && rate.size() == 2 &&
                            rate[1] > 0 &&
                            rate[0].get<std::uint64_t>() >= target * rate[1].get<std::uint64_t>();
    const bool interval = negotiated &&
                          row.at("native_interval_ns") ==
                              std::uint64_t{perf::capture_analysis_seconds} * 1'000'000'000 &&
                          browser.value("interval_overflow", true) == false;
    const auto& clock = browser.at("product").at("display_clock");
    const bool matched = interval && clock == "confirmed";
    const auto camera = route.value(
        "camera", std::string(frameworks::reflection::enum_name(CaptureTransport::Auto)));
    const bool direct =
        usb_transport(frameworks::reflection::enum_from_name<CaptureTransport>(camera));
    const bool captured =
        observed && row.at(path).value("settled_in_window", 0ULL) > 0 &&
        row.at(path).at("unique_sources") >= minimum &&
        (direct ? row.at(path).at("unique_origin_stamps") == 0
                : row.at(path).at("unique_origin_stamps") == row.at(path).at("unique_sources"));
    const bool sufficient = captured && row.at(path).value("useful_completions", 0ULL) > 0 &&
                            row.at(path).at("distinct_confirmed_in_window") > 0 &&
                            row.at(path).at("distinct_confirmation_stamps") > 0;
    const Json::json_pointer usb_path("/native/usb");
    const bool intact =
        direct ? observed && row.contains(usb_path) && row.at(usb_path).at("drops") == 0 &&
                     row.at(usb_path).at("corrupt") == 0 &&
                     row.at(usb_path).at("uvc_device_clock").at("overflow") == false &&
                     row.at(usb_path).value("request_timing_complete", false) &&
                     row.at(usb_path).at("matched_sources") == row.at(path).at("unique_sources") &&
                     row.at(usb_path).at("frames") == row.at(path).at("unique_sources")
               : !row.contains(usb_path);
    const auto& evidence = row.at("display_evidence");
    const bool measured = intact && interval && captured && source == true &&
                          evidence.is_object() && evidence.at("coverage_complete") == true;
    const bool eligible =
        measured && matched && sufficient && row.at(path).at("budget_pass") == true;
    const bool estimated = headless && measured && clock == "estimated" &&
                           evidence.at("clock") == clock && evidence.at("observed") == true &&
                           row.at(path).at("headless_read_budget_pass") == true &&
                           row.at(path).at("distinct_confirmed_in_window") == 0;
    virtual_target &= estimated;
    treatments.push_back({{"matched_interval", matched},
                          {"observed", observed},
                          {"sufficient_distinct_stamps", sufficient},
                          {"headless_observed", estimated},
                          {"met", eligible}});
    all &= eligible;
  }
  return {{"target_fps", target},
          {"required_distinct_per_interval", minimum},
          {"source_rate_supported", source},
          {"display_refresh_hz", refresh},
          {"display_rate_supported", display},
          {"windows", treatments},
          {"headless", headless},
          {"headless_observed", virtual_target && treatments.size() == perf::capture_window_count},
          {"met", all && treatments.size() == perf::capture_window_count}};
}

nlohmann::json PerformanceAudit::report(std::uint64_t period) const {
  auto result = nlohmann::json::array();
  for (std::size_t i = 0; i < windows_.size(); ++i) {
    const auto stage = requirements(windows_[i].stage);
    if (!stage.reported())
      continue;
    result.push_back(windows_[i].evidence);
    auto& row = result.back();
    row.update({{"stage", stage.name}, {"instrumented", stage.instrumented()}});
    auto& probe = row["native"];
    row["display_evidence"] = nullptr;
    if (!attached() || !stage.instrumented()) {
      probe = nullptr;
      continue;
    }
    const auto& w = shared_->windows[i];
    const bool known = w.route_known.load(std::memory_order_acquire);
    const auto route = known ? w.route : perf::LiveMeasurement::Route{};
    row["capture_route"] = {{"known", known},
                            {"changed", w.route_changed.load()},
                            {"camera", frameworks::reflection::enum_name(route.camera)},
                            {"desktop", frameworks::reflection::enum_name(route.desktop)},
                            {"qualification_run", route.qualification_run},
                            {"verified", route.verified},
                            {"active_hdmi", route.active_hdmi},
                            {"width", route.width},
                            {"height", route.height},
                            {"pixel_format", route.pixel_format},
                            {"pitch", route.pitch},
                            {"rate", {route.numerator, route.denominator}}};
    if (route.received) {
      auto& desktop = row["capture_route"]["layout"];
      desktop = {{"dma", route.dma},
                 {"spa_video_format", route.spa_format},
                 {"planes", route.plane_count},
                 {"modifier", route.dma ? nlohmann::json(route.modifier) : nlohmann::json(nullptr)},
                 {"offsets", route.offsets},
                 {"strides", route.strides},
                 {"visible", route.visible},
                 {"transform", route.transform},
                 {"color", route.color},
                 {"buffer_extent", {route.buffer_width, route.buffer_height}},
                 {"bgr", route.bgr},
                 {"bytes_per_pixel", route.bytes_per_pixel}};
    }
    const auto* usb = usb_transport(route.camera) && usb_ && analysis_ && analysis_->attached.load()
                          ? &(probe["usb"] = report_usb(usb_->windows.at(i), analysis_->windows[i],
                                                        w, &sources_->windows[i]))
                          : nullptr;
    if (windows_[i].stage == WorkloadStage::RetainedReader) {
      if (analysis_ && analysis_->attached.load())
        probe["source_to_display"] = report_source_frames(
            analysis_->windows[i], w, &gpu_->windows[i], &sources_->windows[i], usb);
      continue;
    }
    if (windows_[i].stage == WorkloadStage::Analysis) {
      auto& evidence = probe["analysis"];
      if (analysis_ && analysis_->attached.load(std::memory_order_acquire)) {
        const auto& a = analysis_->windows[i];
        const auto& t = a.treatment;
        const auto rect = [](const auto& r) {
          return nlohmann::json::array({r.x, r.y, r.width, r.height});
        };
        evidence = {{"provider_frames", a.provider_frames},
                    {"incomplete_frames", a.incomplete_frames},
                    {"mismatched_frames", a.mismatched_frames},
                    {"capture_session", t.capture.session},
                    {"capture_generation", t.capture.generation},
                    {"geometry_session", t.geometry.session},
                    {"geometry_generation", t.geometry.generation},
                    {"session", t.session},
                    {"model_generation", t.model},
                    {"installation_generation", t.installation},
                    {"display_session", a.display_session},
                    {"display_model", a.display_model},
                    {"display_changes", a.display_changes},
                    {"missing_source", a.missing_source},
                    {"invalid_source", a.invalid_source},
                    {"readback_failures", a.readback_failures},
                    {"source_extent", {t.extent.width, t.extent.height}},
                    {"sampled", rect(t.sampled)},
                    {"crops", nlohmann::json::array()}};
        for (const auto& c :
             std::span(t.crops).first(std::min<std::size_t>(t.count, t.crops.size()))) {
          auto digest = [](bool present, const auto& hash) {
            return present ? nlohmann::json(common::io::sha256_hex(hash)) : nlohmann::json(nullptr);
          };
          nlohmann::json crop{{"source", rect(c.source)},
                              {"provider_generation", c.provider_generation},
                              {"measure_detector", c.measure_detector},
                              {"artifact_sha256", digest(c.file_present, c.file)},
                              {"descriptor_sha256", digest(c.descriptor_present, c.descriptor)},
                              {"companion_sha256", digest(c.companion_present, c.companion)}};
          backend::ml::runtime::visit_analysis_ranking(
              c, [&](auto key, const auto& value) { crop[key] = value; });
          evidence["crops"].push_back(std::move(crop));
        }
        report_analyzed_presentations(evidence, a, analysis_->coverage, period);
        evidence["gpu"] = report_gpu(gpu_->windows[i], a);
        evidence["source_to_display"] =
            report_source_frames(a, w, &gpu_->windows[i], &sources_->windows[i], usb);
        a.readback.for_each(
            [&](auto name, const auto& attempted, const auto& sent, const auto& submit_ns) {
              evidence["readback_planes"][name] = {{"calls", attempted.count.load()},
                                                   {"attempted_bytes", attempted.bytes.load()},
                                                   {"submitted", sent.count.load()},
                                                   {"submitted_bytes", sent.bytes.load()},
                                                   {"cpu_submission_ns", submit_ns.load()}};
            });
      }
    }
    if (screen_pack_) {
      const auto& sample = screen_pack_->windows[i];
      auto& pack = probe["screen_pack"];
      if (sample.count.load()) {
        pack = distribution(sample, 0);
        pack["scope"] =
            "DMA-BUF uses GL_TIME_ELAPSED for the packing draw. SHM uses host monotonic time for "
            "packing rows.";
      }
    }
    w.durations.for_each([&](auto metric, const Measurement::Samples& sample) {
      probe[metric.name] = distribution(sample, measures_source_age(metric.value) ? period : 0);
    });
    w.counters.for_each(
        [&](auto metric, const auto& counter) { probe[metric.name] = counter.load(); });
    const auto& notifications = capture_->windows.at(i);
    const auto notification_count = notifications.count.load();
    auto& summary = probe["v4l2_dequeue_to_exact_ingress_acquisition"];
    if (!notification_count)
      summary = {{"count", 0}, {"unavailable", "no matching dequeue and acquisition samples"}};
    else if (notification_count > notifications.ns.size())
      summary = {{"overflow", true}, {"count", notification_count}};
    else {
      std::vector<std::uint64_t> values(notifications.ns.begin(),
                                        notifications.ns.begin() + notification_count);
      summary = duration_summary_ns(values, period);
      summary["deadline_misses"] = summary.at("older_than_period");
      summary["threshold_ns"] = period;
      summary["overflow"] = false;
      summary["scope"] =
          "Userspace dequeue to acquisition of the same frame; deadline is one negotiated delivery "
          "period";
    }
    auto& copies = probe["copies"];
    w.copies.for_each([&](auto metric, const Measurement::Rectangles& copied) {
      const auto bytes = copied.bytes.load(), count = copied.count.load();
      auto& observation = copies[metric.name];
      observation = {{"bytes", bytes}, {"rectangles", count}};
      using enum backend::media::live::performance::CopyMetric;
      if (screen_pack_ && (metric.value == screen_shm_h2d || metric.value == screen_dma_d2d ||
                           metric.value == desktop_conversion))
        observation["mean_active_bytes_per_copy"] =
            count ? nlohmann::json(double(bytes) / double(count)) : nlohmann::json(nullptr);
    });
    const nlohmann::json::json_pointer display_clock("/browser/product/display_clock");
    row["display_evidence"] = display_evidence(
        probe, row.contains(display_clock) ? row.at(display_clock) : nlohmann::json(nullptr),
        direct_requested() || std::getenv("MMLTK_COMPARE_USB") ||
            std::getenv("MMLTK_WAYLAND_SELECTION_CROPS"));
  }
  return result;
}
}  // namespace mmltk::acceptance::wayland
