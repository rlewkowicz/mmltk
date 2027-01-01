module;
#include "acceptance/tests/wayland/performance_workload.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/media/live/analysis_duration.h"
#include "backend/ml/runtime/analysis_ranking.h"
#include "backend/models/rfdetr/contract/postprocess_selection.h"
#include "common/system/capture_worker_role.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <nlohmann/json.hpp>
#include <linux/videodev2.h>
/// Determine whether paired capture runs support comparable timing and treatment claims.
export module mmltk.tools.capture_comparison;
import std;
import mmltk.tools.cpp_support;

namespace mmltk::tools::capture_rt {
namespace {
/// Obtain ranking work fields from the model runtime’s canonical declarations.
namespace runtime = backend::ml::runtime;
/// Use live performance limits when checking reported observation counts.
namespace perf = backend::media::live::performance;

/// Derive wire keys by reflected value type with an optional final field.
template <class Value, std::meta::info Last = ^^void>
consteval auto ranking_check_keys() {
  std::vector<const char*> keys;
  template for (constexpr auto field : runtime::kAnalysisRankingMembers) {
    if constexpr (std::is_same_v<typename[:std::meta::type_of(field):], Value> && field != Last)
      keys.push_back(std::define_static_string(runtime::analysis_ranking_key(field)));
  }
  if constexpr (Last != ^^void) {
    static_assert(std::is_same_v<typename[:std::meta::type_of(Last):], Value>);
    keys.push_back(std::define_static_string(runtime::analysis_ranking_key(Last)));
  }
  return std::define_static_array(keys);
}

/// Reject missing or unusable observations with status two.
void observed(bool ok, const std::string& why) {
  if (!ok)
    throw ToolError(why, 2);
}

/// Reject incompatible treatment evidence with status three.
void matching(bool ok, const std::string& why) {
  if (!ok)
    throw ToolError(why, 3);
}

/// Require a textual identity containing at least one character.
bool nonempty_string(const json& value) {
  return value.is_string() && !value.get_ref<const std::string&>().empty();
}

/// Accept positive whole counts without coercing floating-point values.
bool positive_integer(const json& value) {
  return value.is_number_integer() && value > 0;
}

/// Accept integral measurements including zero while rejecting negatives.
bool natural(const json& value) {
  return value.is_number_integer() && value >= 0;
}

/// Validate the exact number of unsigned 32-bit coordinate values.
bool coordinates(const json& values, unsigned count) {
  return values.is_array() && values.size() == count &&
         std::ranges::all_of(values, [](const json& v) { return natural(v) && v <= UINT32_MAX; });
}

/// Require a nonempty rectangle fully contained in the supplied extent.
bool region(const json& values, const json& extent) {
  return coordinates(values, 4) && positive_integer(values[2]) && positive_integer(values[3]) &&
         values[0].get<std::uint64_t>() + values[2].get<std::uint64_t>() <=
             extent[0].get<std::uint64_t>() &&
         values[1].get<std::uint64_t>() + values[3].get<std::uint64_t>() <=
             extent[1].get<std::uint64_t>();
}

/// Recognize a 64-character lowercase hexadecimal digest.
bool digest(const json& value) {
  return value.is_string() && value.get_ref<const std::string&>().size() == 64 &&
         std::ranges::all_of(value.get_ref<const std::string&>(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

/// Require complete bounded provider and commit counts without overflow.
bool exact_analysis_inventory(const json& analysis, const json& joined) {
  const auto bounded = [](const json& record, const char* key) {
    const auto count = record.find(key);
    return count != record.end() && positive_integer(*count) &&
           *count <= perf::analysis_inventory_capacity;
  };
  return joined.contains("overflow") && joined.at("overflow") == false &&
         !joined.contains("observed_commits_at_least") && bounded(analysis, "provider_frames") &&
         bounded(joined, "observed_commits");
}

/// Validate recorded transitions before restoring candidate values for comparison.
void normalize(const json& changes, const json& before, json& applied) {
  if (changes.is_null())
    return;
  observed(changes.is_object(), "capture control provenance unavailable");
  for (const auto& [name, transition] : changes.items()) {
    observed(before.contains(name) && applied.contains(name) && before.at(name).is_string() &&
                 applied.at(name).is_string(),
             "missing capture control observation: " + name);
    matching(before.at(name) == transition.at("before") &&
                 applied.at(name) == transition.at("applied") &&
                 transition.at("before") != transition.at("applied"),
             "capture control transition mismatch: " + name);
    applied.at(name) = before.at(name);
  }
}

/// Normalize the reported GPU PCI identifier to the comparison spelling.
std::string gpu_pci_key(const json& host) {
  observed(host.contains("gpu_pci") && host.at("gpu_pci").is_string(),
           "selected GPU PCI identity unavailable");
  auto pci = host.at("gpu_pci").get<std::string>();
  if (pci.size() == 12)
    pci = "0000" + pci;
  return pci;
}

/// Index observed GPU control settings by their hardware identities.
json gpu_policies(const json& measurement) {
  observed(measurement.contains("rows") && measurement.at("rows").is_string(),
           "configured GPU controls unavailable");
  std::map<std::string, json> result;
  for (const auto& row : lines(measurement.at("rows").get<std::string>())) {
    if (trim(row).empty())
      continue;
    auto fields = split(row, ',');
    observed(fields.size() == 4, "invalid configured GPU observation");
    for (auto& field : fields)
      field = trim(field);
    auto pci = fields[0];
    std::ranges::transform(pci, pci.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    observed(!pci.empty() && !result.contains(pci) && !fields[1].empty() && !fields[2].empty() &&
                 !fields[3].empty(),
             "incomplete configured GPU observation");
    result[pci] = {{"persistence", fields[1]}, {"application_clocks", fields[2] + "," + fields[3]}};
  }
  observed(!result.empty(), "configured GPU rows unavailable");
  return result;
}
}  // namespace

/// Return the reflected ranking method expected for this comparison side.
export std::string_view selection_role(bool candidate) {
  /// Use the detector’s registered postprocessing method to label selection treatments.
  using Method = backend::models::rfdetr::PostprocessSelectionMethod;
  return frameworks::reflection::enum_name(candidate ? Method::Bounded : Method::StableSort);
}

/// Retain supported analysis age measurements with their clock and coverage evidence.
export json analyzed_ages(const json& native) {
  json available = json::object();
  const auto found = native.find("analysis");
  const json* joined = nullptr;
  auto& coverage = available["coverage"];
  if (found != native.end() && found->is_object() && found->contains("matched_provider_commits")) {
    const auto& candidate = found->at("matched_provider_commits");
    if (candidate.is_object()) {
      coverage["scope"] =
          candidate.contains("scope")
              ? candidate.at("scope")
              : json(frameworks::reflection::enum_name(perf::AnalysisCoverage::first_source));
      for (auto key : {"overflow", "observed_commits", "observed_commits_at_least", "matched",
                       "unmatched", "ambiguous"})
        if (candidate.contains(key))
          coverage[key] = candidate.at(key);
      for (auto key : {"provider_frames", "incomplete_frames", "missing_source", "invalid_source"})
        if (found->contains(key))
          coverage[key] = found->at(key);
      const auto& scope = coverage.at("scope");
      if (scope == frameworks::reflection::enum_name(perf::AnalysisCoverage::first_source)) {
        if (candidate.contains("overflow") && candidate.at("overflow") == false)
          joined = &candidate;
      } else if (scope ==
                     frameworks::reflection::enum_name(perf::AnalysisCoverage::distinct_forward) &&
                 exact_analysis_inventory(*found, candidate))
        joined = &candidate;
    }
  }
  for (const auto quality : perf::analyzed_endpoints) {
    for (const auto metric : {quality.arrival, quality.source}) {
      const auto name = metric.name;
      auto& endpoint = available[name];
      if (!joined || !joined->contains(name))
        continue;
      const auto& sample = joined->at(name);
      if (!sample.is_object() || !sample.contains("count") ||
          !positive_integer(sample.at("count")) || !sample.contains("p50_ns") ||
          !natural(sample.at("p50_ns")))
        continue;
      endpoint = sample;
    }
  }
  return available;
}

// Process-local execution identities prove continuity within their role; the returned fields can be compared between roles.
/// Validate sampled ranking work against model settings and normalize crop evidence.
export json selection_treatment(const json& native, const json& fixture, const json& browser,
                                unsigned count, bool candidate) try {
  const auto& a = native.at("analysis");
  observed(a.is_object(), "attached analysis mapping unavailable");
  for (auto name : {"provider_frames", "session", "model_generation", "display_session",
                    "display_model", "capture_session", "capture_generation", "geometry_session",
                    "geometry_generation", "installation_generation"})
    observed(positive_integer(a.at(name)),
             std::string("unavailable native analysis identity: ") + name);
  for (auto name : {"mismatched_frames", "display_changes", "incomplete_frames",
                    "readback_failures", "missing_source", "invalid_source"})
    observed(natural(a.at(name)), std::string("unavailable native analysis count: ") + name);
  const auto& marked = browser.at("capture_session");
  observed(nonempty_string(marked) &&
               std::ranges::all_of(marked.get_ref<const std::string&>(),
                                   [](char c) { return c >= '0' && c <= '9'; }) &&
               browser.at("capture_session_changed").is_boolean(),
           "submitted canvas geometry session unavailable");
  matching(a.at("mismatched_frames") == 0 && a.at("display_changes") == 0 &&
               a.at("session") == a.at("display_session") &&
               a.at("model_generation") == a.at("display_model") &&
               browser.at("capture_session_changed") == false &&
               marked == std::to_string(a.at("geometry_session").get<std::uint64_t>()),
           "capture, model, drawn geometry or provider changed within the measured role");
  observed(a.at("incomplete_frames") == 0 && a.at("readback_failures") == 0,
           "settled detector, readback or ranking receipts incomplete");
  const auto& model = fixture.at("admitted_model");
  const auto& crops = a.at("crops");
  const auto& extent = a.at("source_extent");
  const auto& expected = fixture.at("ordered_crops");
  observed(coordinates(extent, 2) && positive_integer(extent[0]) && positive_integer(extent[1]) &&
               region(a.at("sampled"), extent) && coordinates(fixture.at("source_geometry"), 2) &&
               region(fixture.at("crop"), extent) && expected.is_array() && crops.is_array(),
           "analysis geometry evidence unavailable");
  matching(extent == fixture.at("source_geometry") && a.at("sampled") == fixture.at("crop") &&
               expected.size() == count && crops.size() == count,
           "applied source extent or crop count differs");
  for (auto name : {"preset", "provider", "input_scalar", "score_scalar", "precision"})
    observed(nonempty_string(model.at(name)),
             std::string("admitted model evidence unavailable: ") + name);
  for (auto name : {"resolution", "queries", "classes", "selected"})
    observed(positive_integer(model.at(name)) && model.at(name) <= UINT32_MAX,
             std::string("admitted model size unavailable: ") + name);
  observed(digest(fixture.at("model_sha256")) && digest(model.at("artifact_sha256")) &&
               model.at("masks").is_boolean() && model.at("keypoints").is_boolean(),
           "admitted model identity or heads unavailable");
  matching(fixture.at("model_sha256") == model.at("artifact_sha256"),
           "saved artifact differs from admitted checkpoint");
  json normalized = json::array();
  std::set<std::uint64_t> installations;
  for (unsigned i = 0; i < count; ++i) {
    auto crop = crops.at(i);
    observed(region(crop.at("source"), extent) && region(expected.at(i), extent),
             "ordered crop rectangle unavailable");
    for (auto name : {"artifact_sha256", "descriptor_sha256", "companion_sha256"}) {
      const bool optional = std::string_view(name) != "artifact_sha256";
      for (const auto* record : {&model, static_cast<const json*>(&crop)}) {
        const auto& value = record->at(name);
        observed(digest(value) || (optional && value.is_null()),
                 std::string("missing or malformed artifact provenance: ") + name);
      }
      matching(crop.at(name) == model.at(name),
               "submitted artifact provenance differs from saved model");
    }
    /// Check observed ranking fields against the runtime work description.
    using Work = runtime::AnalysisRankingWork;
    static constexpr auto names = ranking_check_keys<std::string_view, ^^Work::operation>();
    static constexpr auto flags = ranking_check_keys<bool>();
    static constexpr auto widths = ranking_check_keys<std::uint32_t, ^^Work::input_resolution>();
    static constexpr auto storage = ranking_check_keys<std::uint64_t>();
    static_assert(std::is_same_v<decltype(Work::scores), runtime::AnalysisShape> &&
                  names.size() + flags.size() + widths.size() + storage.size() + 1 ==
                      runtime::kAnalysisRankingMembers.size());
    template for (constexpr auto name : names) {
      observed(nonempty_string(crop.at(name)),
               std::string("executed crop fact unavailable: ") + name);
    }
    template for (constexpr auto name : flags) {
      observed(crop.at(name).is_boolean(), std::string("executed crop flag unavailable: ") + name);
    }
    observed(crop.at("measure_detector").is_boolean(),
             "executed crop flag unavailable: measure_detector");
    const auto& shape = crop.at(runtime::analysis_ranking_key(^^Work::scores));
    observed(coordinates(shape, 3) && std::ranges::all_of(shape, positive_integer),
             "physical ranking shape or provider unavailable");
    template for (constexpr auto name : widths) {
      observed(positive_integer(crop.at(name)), "physical ranking shape or provider unavailable");
    }
    observed(positive_integer(crop.at("provider_generation")),
             "physical ranking shape or provider unavailable");
    template for (constexpr auto name : storage) {
      observed(natural(crop.at(name)), "physical ranking storage unavailable");
    }
    const auto n = shape[1].get<std::uint64_t>() * shape[2].get<std::uint64_t>();
    matching(crop.at("source") == expected.at(i) && crop.at("measure_detector") == true &&
                 installations.insert(crop.at("provider_generation").get<std::uint64_t>()).second,
             "ordered geometry, physical provider or detector setting differs");
    matching(shape[0] == 1 && shape[1] == model.at("queries") && shape[2] == model.at("classes") &&
                 crop.at("selected") == model.at("selected") && crop.at("selected") <= n &&
                 crop.at("input_resolution") == model.at("resolution") &&
                 crop.at("admitted_masks") == model.at("masks") &&
                 crop.at("admitted_keypoints") == model.at("keypoints") &&
                 crop.at("proposals") == true && crop.at("masks") == model.at("masks") &&
                 crop.at("keypoints") == model.at("keypoints"),
             "executed shape, resolution or model heads differ from saved model");
    for (auto name : {"provider", "input_scalar", "score_scalar", "precision"})
      matching(crop.at(name) == model.at(name),
               std::string("admitted and executed model differ: ") + name);
    observed(
        crop.at("operation") == selection_role(candidate) &&
            (candidate ? crop.at("ordered") == crop.at("selected") && crop.at("ordered") < n &&
                             n <= UINT32_MAX && crop.at("key_bytes") == n * sizeof(std::int64_t) &&
                             (crop.at("captured_key_bytes") == 0
                                  ? crop.at("eager_key_bytes") == crop.at("key_bytes")
                                  : crop.at("captured_key_bytes") == crop.at("key_bytes"))
                       : crop.at("ordered") == n && crop.at("key_bytes") == 0 &&
                             crop.at("captured_key_bytes") == 0),
        "requested ranking method did not execute on every crop");
    for (auto name : {"operation", "provider_generation", "ordered", "key_bytes", "eager_key_bytes",
                      "captured_key_bytes"})
      crop.erase(name);
    normalized.push_back(std::move(crop));
  }
  const auto& joined = a.at("matched_provider_commits");
  observed(joined.at("scope") ==
                   frameworks::reflection::enum_name(perf::AnalysisCoverage::distinct_forward) &&
               exact_analysis_inventory(a, joined) && positive_integer(joined.at("matched")) &&
               natural(joined.at("unmatched")) && natural(joined.at("ambiguous")) &&
               joined.at("ambiguous") == 0,
           "unique matched analyzed commits unavailable");
  std::uint64_t committed{}, matched{}, with_source{};
  for (bool estimated : {false, true}) {
    const auto quality = perf::analyzed_endpoints[estimated];
    const auto arrival = quality.arrival.name, source = quality.source.name;
    for (const auto name : {arrival, source})
      observed(a.at(name).at("overflow") == false && natural(a.at(name).at("count")) &&
                   a.at(name).at("count") <= UINT32_MAX && natural(joined.at(name).at("count")),
               "analyzed-commit counts unavailable");
    const auto& first_source =
        native.at(estimated ? "estimated_analyzed_products" : "presented_analyzed_products");
    const auto& all_arrivals = a.at(arrival).at("count");
    observed(natural(first_source) && first_source <= UINT32_MAX &&
                 a.at(source).at("count") <= all_arrivals &&
                 joined.at(source).at("count") <= joined.at(arrival).at("count") &&
                 joined.at(source).at("count") <= a.at(source).at("count") &&
                 joined.at(arrival).at("count") <= all_arrivals,
             "analyzed-commit counts disagree");
    const auto absent =
        all_arrivals.get<std::uint64_t>() - a.at(source).at("count").get<std::uint64_t>();
    observed(joined.at(arrival).at("count").get<std::uint64_t>() -
                     joined.at(source).at("count").get<std::uint64_t>() <=
                 absent,
             "matched analyzed commits exceed missing or invalid source clocks");
    committed += all_arrivals.get<std::uint64_t>();
    with_source += a.at(source).at("count").get<std::uint64_t>();
    matched += joined.at(arrival).at("count").get<std::uint64_t>();
  }
  observed(committed == joined.at("observed_commits") && matched == joined.at("matched") &&
               matched <= a.at("provider_frames") &&
               committed - matched == joined.at("unmatched") &&
               a.at("missing_source") <= committed - with_source &&
               committed - with_source - a.at("missing_source").get<std::uint64_t>() ==
                   a.at("invalid_source"),
           "causal analyzed-commit coverage unavailable");
  return {{"sampled", a.at("sampled")}, {"source_extent", extent}, {"crops", normalized}};
} catch (const json::exception& error) {
  throw ToolError(std::string("missing or malformed selector evidence: ") + error.what(), 2);
}

/// Normalize proven changes in the candidate before comparing host and GPU controls.
export void compare_capture_policies(const json& host, const json& original, json& candidate,
                                     const json& baseline_gpu, const json& candidate_gpu) {
  observed(original.contains("capture_controls") && candidate.contains("capture_controls"),
           "camera control inventory unavailable");
  const auto& before = original.at("capture_controls");
  auto& after = candidate.at("capture_controls");
  for (auto group : {"host_controls", "device_controls"})
    if (host.contains(group))
      normalize(host.at(group), before, after);
  for (auto& [key, cpu] : candidate.at("cpus").items()) {
    if (!cpu.contains("governor_control"))
      continue;
    const auto control = cpu.at("governor_control").get<std::string>();
    if (host.contains("host_controls") && host.at("host_controls").contains(control)) {
      const auto& transition = host.at("host_controls").at(control);
      matching(original.at("cpus").at(key).at("governor") == transition.at("before") &&
                   cpu.at("governor") == transition.at("applied"),
               "governor provenance differs on " + key);
      cpu.at("governor") = transition.at("before");
    }
  }
  matching(before == after, "an independent CPU, IRQ or USB control differs");
  auto baseline = gpu_policies(baseline_gpu), applied = gpu_policies(candidate_gpu);
  const auto pci = gpu_pci_key(host);
  observed(baseline.contains(pci) && applied.contains(pci),
           "selected GPU configured controls unavailable");
  if (host.contains("gpu_controls"))
    normalize(host.at("gpu_controls"), baseline.at(pci), applied.at(pci));
  matching(baseline == applied, "independent configured GPU policy differs");
}

namespace {
/// Identify the requested camera path in paired measurements.
using backend::media::capture::CaptureTransport;
/// Identify the screen transport expected for desktop capture measurements.
using backend::media::capture::DesktopTransport;
/// Resolve required worker roles from the capture placement contract.
using common::system::capture_worker_roles;

/// Reject differences between configurations that must remain fixed.
void same_configuration(const json& expected, const json& actual, const std::string& reason) {
  if (expected == actual)
    return;
  // JSON object member order is independent of the physical configuration.
  const auto difference = nlohmann::json::diff(expected, actual);
  if (!difference.empty())
    throw ToolError(reason + " at " + difference.front().at("path").get<std::string>(), 3);
}

/// Require camera evidence consistent with the requested transport.
void require_camera(const json& camera, CaptureTransport route) {
  for (auto key : {"path", "usb_path", "transport"})
    observed(nonempty_string(camera.at(key)),
             std::string("camera observation unavailable: ") + key);
  const auto& identity = camera.at("identity");
  for (auto key : {"idVendor", "idProduct", "busnum", "devnum", "bcdDevice"})
    observed(nonempty_string(identity.at(key)), std::string("camera identity unavailable: ") + key);
  const auto& drivers = camera.at("video_drivers");
  observed(drivers.is_object() && !drivers.empty() && std::ranges::all_of(drivers, nonempty_string),
           "video interface binding unavailable");
  observed(camera.at("usb_mbps").is_number() && camera.at("usb_mbps") > 0,
           "negotiated USB link speed unavailable");
  for (auto key : {"format", "width", "height"})
    observed(positive_integer(camera.at(key)), std::string("camera layout unavailable: ") + key);
  const auto& format = camera.at("format");
  const auto& stride = camera.at("stride");
  const bool jpeg = format == V4L2_PIX_FMT_MJPEG;
  matching(format == V4L2_PIX_FMT_BGR24 ||
               (format == V4L2_PIX_FMT_NV12 && route != CaptureTransport::UsbDmaChannels) ||
               (jpeg && route == CaptureTransport::V4l2),
           "camera format differs from requested transport");
  observed(jpeg ? natural(stride) : positive_integer(stride), "camera layout unavailable: stride");
  for (auto key : {"colorspace", "quantization", "ycbcr_enc", "xfer_func"})
    observed(camera.at(key).is_number_integer(),
             std::string("camera color observation unavailable: ") + key);
  const auto& rate = camera.at("rate");
  observed(rate.is_array() && rate.size() == 2 && std::ranges::all_of(rate, positive_integer),
           "negotiated rational cadence unavailable");
  matching(camera.at("transport") == frameworks::reflection::enum_name(route),
           "observed transport differs from requested route");
  if (route == CaptureTransport::UsbVramDma) {
    observed(camera.contains("active_input") && camera.at("active_input") == true,
             "active external HDMI timing is unverified");
    observed(camera.at("persistent_dma") == true && camera.at("cuda_registered") == false,
             "scoped USB DMA registration is unavailable");
  }
  if (route != CaptureTransport::V4l2) {
    for (auto key : {"request_bytes", "request_depth"})
      observed(positive_integer(camera.at(key)),
               std::string("USB request geometry unavailable: ") + key);
    for (auto key : {"persistent_dma", "cuda_registered"})
      observed(camera.at(key).is_boolean(), std::string("USB request backing unavailable: ") + key);
  }
}

/// Verify active device controls against recorded host policy.
void require_live_policy(const json& policy, const json& host) {
  const auto& outputs = policy.at("wayland_current_outputs");
  observed(outputs.is_array() && !outputs.empty() &&
               std::ranges::all_of(
                   outputs,
                   [](const json& output) { return nonempty_string(output.at("current_mode")); }),
           "current Wayland output mode unavailable");
  const auto& rows = policy.at("gpu").at("rows");
  observed(rows.is_string() && !trim(rows.get_ref<const std::string&>()).empty(),
           "GPU power/driver conditions unavailable");
  // A setting already at its admitted value produces no transition journal entry.
  // Read the actual selected device from the same canonical inventory as changed controls.
  const auto& power = policy.at("usb_power_control");
  observed(nonempty_string(power), "selected USB power control identity unavailable");
  const fs::path path = power.get<std::string>();
  const auto& port = policy.at("camera").at("usb_path");
  observed(nonempty_string(port), "selected camera USB port unavailable");
  matching(path.is_absolute() && path.filename() == "control" &&
               path.parent_path().filename() == "power" &&
               path.parent_path().parent_path().filename().string() ==
                   port.get_ref<const std::string&>(),
           "observed USB power control belongs to a different camera");
  const auto check = [&](const char* setting, const json& live) {
    const auto& admitted = host.at(setting);
    observed(nonempty_string(admitted) && nonempty_string(live),
             std::string("required host policy observation unavailable: ") + setting);
    matching(admitted == live, std::string("live host policy differs from admission: ") + setting);
  };
  check("rt_runtime_us", policy.at("rt_runtime_us"));
  check("rt_period_us", policy.at("rt_period_us"));
  check("usb_power", policy.at("capture_controls").at(power.get_ref<const std::string&>()));
}

// The fixture has independently inspected the live tasks and their effective IRQ route.
// Index workers by physical role; registration order and process identities belong to one run.
/// Extract verified USB and CPU placement alongside device identities.
json usb_placement(const json& platform, CaptureTransport route, json& ids) {
  const auto& policy = platform.at("clock_policy");
  const auto& camera = policy.at("camera");
  const auto& scheduling = platform.at("capture_scheduling");
  const auto& host = scheduling.at("host");
  require_camera(camera, route);
  const auto& assigned = scheduling.at("worker_cpus");
  const auto& reserved = scheduling.at("reserved");
  const auto& node = scheduling.at("node");
  observed(scheduling.at("mode") == "isolated-active" && node.is_number_integer() &&
               assigned.is_array() && assigned.size() == capture_worker_roles.size() &&
               reserved.is_array() && !reserved.empty(),
           "isolated physical CPU reservation unavailable");
  for (const auto& cpu : reserved) {
    observed(cpu.is_number_integer() && cpu >= 0, "reserved CPU identity unavailable");
    const auto& topology = policy.at("cpus").at("cpu" + std::to_string(cpu.get<unsigned>()));
    for (auto key : {"core", "package", "siblings"})
      observed(nonempty_string(topology.at(key)),
               std::string("reserved CPU topology unavailable: ") + key);
  }
  const bool direct = route != CaptureTransport::V4l2;
  const auto expected_roles =
      direct && route != CaptureTransport::UsbVramDma ? capture_worker_roles.size() : 1U;
  const auto& active = scheduling.at("active_workers");
  observed(active.is_array() && active.size() == expected_roles,
           "required isolated capture workers unavailable");
  json workers = json::array();
  for (const auto& worker : active) {
    const auto role = worker.at("role").get<unsigned>();
    observed(role < expected_roles && (workers.size() <= role || workers.at(role).is_null()),
             "invalid or repeated capture worker role");
    for (auto key : {"pid", "tid", "cpu", "numa_node", "scheduler", "priority"})
      observed(worker.at(key).is_number_integer(),
               std::string("capture worker observation unavailable: ") + key);
    matching(assigned.at(role) == worker.at("cpu") && worker.at("numa_node") == node &&
                 std::ranges::contains(reserved, worker.at("cpu")),
             "capture worker placement differs from its reservation");
    workers[role] = {{"role", role},
                     {"cpu", worker.at("cpu")},
                     {"numa_node", node},
                     {"scheduler", worker.at("scheduler")},
                     {"priority", worker.at("priority")}};
    ids[role] = {worker.at("pid"), worker.at("tid")};
  }
  observed(scheduling.at("verified") == true &&
               (expected_roles == 1 || scheduling.at("all_four_active") == true),
           "verified isolated capture roles unavailable");
  const auto& controller = scheduling.at("controller_observed");
  const auto& irqs = controller.at("irqs");
  observed(nonempty_string(controller.at("pci")) && nonempty_string(controller.at("usb")) &&
               irqs.is_array() && !irqs.empty(),
           "observed capture controller unavailable");
  matching(controller.at("pci") == host.at("controller") &&
               controller.at("usb") == camera.at("usb_path") &&
               controller.at("usb") == host.at("usb_device"),
           "capture controller differs from the admitted camera");
  const auto& effective = scheduling.at("xhci_interrupts");
  const auto& admitted = host.at("xhci_irqs");
  observed(admitted.is_object() && !admitted.empty() && effective.is_object(),
           "observed IRQ routes unavailable");
  json routes = json::object();
  for (const auto& irq : irqs) {
    const auto key = irq.get<std::string>();
    const auto& cpus = effective.at(key).at("effective_cpus");
    observed(nonempty_string(cpus) && nonempty_string(admitted.at(key)),
             "effective xHCI IRQ CPU route unavailable");
    matching(cpus == admitted.at(key), "effective xHCI IRQ placement changed");
    routes[key] = cpus;
  }
  matching(routes.size() == admitted.size() && routes.size() == effective.size() &&
               scheduling.at("irq_route_verified").get<bool>(),
           "effective xHCI IRQ placement differs from admission");
  const auto& controls = policy.at("capture_controls");
  observed(controls.is_object() && !controls.empty(), "applied host controls unavailable");
  for (auto group : {"host_controls", "device_controls"}) {
    if (!host.contains(group) || host.at(group).is_null())
      continue;
    for (const auto& [path, transition] : host.at(group).items()) {
      observed(nonempty_string(controls.at(path)) && nonempty_string(transition.at("applied")),
               "applied host control unavailable: " + path);
      matching(transition.at("applied") == controls.at(path),
               "applied host control changed: " + path);
    }
  }
  auto gpu = gpu_policies(platform.at("gpu_configured_clocks"));
  const auto pci = gpu_pci_key(host);
  observed(gpu.contains(pci), "selected GPU configured controls unavailable");
  for (auto [setting, field] : {std::pair{"gpu_persistence", "persistence"},
                                std::pair{"gpu_application_clocks_mhz", "application_clocks"}}) {
    const auto& value = host.at(setting);
    // A null supervisor setting means this control was not applied. The independent
    // configured readback still records the device's value or unsupported status.
    if (!value.is_null()) {
      observed(nonempty_string(value),
               std::string("configured GPU policy unavailable: ") + setting);
      matching(gpu.at(pci).at(field) == value,
               std::string("configured GPU policy changed: ") + setting);
    }
  }
  // Previous control values, restoration journals and capability diagnostics
  // remain in the raw supervisor report. The clock policy records live controls.
  json applied = {{"rt_runtime_us", host.at("rt_runtime_us")},
                  {"rt_period_us", host.at("rt_period_us")},
                  {"usb_power", host.at("usb_power")},
                  {"gpu_pci", pci},
                  {"gpu_persistence", host.at("gpu_persistence")},
                  {"gpu_application_clocks_mhz", host.at("gpu_application_clocks_mhz")}};
  if (direct)
    for (auto key : {"usb_control_interface", "usb_stream_interface"}) {
      observed(host.at(key).is_number_integer(),
               std::string("admitted USB interface unavailable: ") + key);
      applied[key] = host.at(key);
    }
  return {{"node", node},
          {"reserved", reserved},
          {"worker_cpus", assigned},
          {"workers", std::move(workers)},
          {"controller", controller},
          {"effective_irq_cpus", std::move(routes)},
          {"applied_host", std::move(applied)},
          {"configured_gpu", std::move(gpu)}};
}
}  // namespace

namespace {
/// Require a usable screen mode observation at a capture boundary.
void require_screen_mode(const json& mode) {
  observed(mode.is_object(), "active private monitor configuration unavailable");
  for (auto key : {"geometry", "rate"}) {
    const auto& pair = mode.at(key);
    observed(pair.is_array() && pair.size() == 2 && std::ranges::all_of(pair, positive_integer),
             std::string("private monitor observation unavailable: ") + key);
  }
  observed(positive_integer(mode.at("spa_video_format")) && positive_integer(mode.at("planes")),
           "private monitor layout or plane grant unavailable");
  const auto& transport = mode.at("transport");
  observed(transport == "shm" || transport == "dma-buf", "private monitor transport unavailable");
  const auto& modifier = mode.at("modifier");
  const bool numeric =
      modifier.is_number_unsigned() || (modifier.is_number_integer() && modifier >= 0);
  observed(numeric || (transport == "shm" && modifier.is_null()),
           "private monitor modifier observation unavailable");
  matching(transport != "shm" || modifier.is_null(),
           "private monitor transport and modifier disagree");
}
}  // namespace

/// Validate retained reader evidence against the measured capture route.
export void require_retained_reader(const json& report, const json& route) try {
  const auto& control = report.at("retained_reader");
  observed(control.at("stage") == "retained-reader" && control.at("pixel_error") == "" &&
               control.at("complete") == true,
           "controlled retained capture lacks physical pixel or operation evidence");
  const auto& actual = control.at("capture_route");
  observed(actual.value("known", false) && !actual.value("changed", true),
           "controlled capture route unavailable");
  matching(actual == route,
           "controlled capture layout or admission differs from the sustained treatment");
  // Explicit USB capture is established in this run. A previous session's
  // receipt cannot stand in for signal or physical pixel evidence.
  if (actual.value("camera", "") == frameworks::reflection::enum_name(CaptureTransport::UsbVramDma))
    observed(actual.at("active_hdmi") == true && actual.at("verified") == false,
             "direct USB capture requires current HDMI and independent admission");
  const auto& source = control.at("native").at("source_to_display");
  observed(source.at("overflow") == false && source.at("stale") == 0 &&
               source.at("duplicates") == 0 && source.at("invalid_clocks") == 0,
           "ambiguous controlled capture observations");
  std::set<std::uint64_t> publications;
  std::set<std::string> measured;
  for (const auto& row : source.at("operation_evidence")) {
    if (!row.value("complete", false) || !row.value("pixels_verified", false))
      continue;
    const auto name = row.at("route").get<std::string>();
    const bool direct = name == "direct_sample", edit = name == "exclusive_edit";
    observed((direct || edit || name == "final_output") && row.at("independent") == true &&
                 positive_integer(row.at("session")) && positive_integer(row.at("ordinal")) &&
                 positive_integer(row.at("revision")) && positive_integer(row.at("publication")) &&
                 positive_integer(row.at("allocation")) && positive_integer(row.at("transfer")) &&
                 positive_integer(row.at("release_ns")) &&
                 positive_integer(row.at("charged_bytes")) &&
                 publications.insert(row.at("publication").get<std::uint64_t>()).second,
             "ambiguous controlled publication or source charge");
    const auto& ops = row.at("operations");
    observed(ops.is_array() && ops.size() == (direct ? 0U
                                              : edit ? 3U
                                                     : 1U),
             "missing physical operation");
    std::uint64_t previous{};
    for (std::size_t i = 0; i < ops.size(); ++i) {
      const auto& op = ops.at(i);
      const auto expected = edit ? i == 0 ? "snapshot" : i == 1 ? "in_place" : "restore" : "output";
      observed(op.at("kind") == expected && positive_integer(op.at("gpu_ns")) &&
                   positive_integer(op.at("wall_ns")) && positive_integer(op.at("read_bytes")) &&
                   positive_integer(op.at("write_bytes")) && positive_integer(op.at("begin_ns")) &&
                   positive_integer(op.at("end_ns")) && op.at("begin_ns") >= previous &&
                   op.at("end_ns") > op.at("begin_ns") &&
                   op.at("end_ns").get<std::uint64_t>() - op.at("begin_ns").get<std::uint64_t>() ==
                       op.at("wall_ns"),
               "missing or inconsistent controlled GPU operation timing");
      previous = op.at("end_ns").get<std::uint64_t>();
    }
    measured.insert(name);
  }
  observed(
      measured.size() == 3,
      "direct, shared and restored exclusive publications must each be independently observed");
} catch (const json::exception& error) {
  throw ToolError(std::string("retained capture evidence unavailable: ") + error.what(), 2);
}

/// Compare screen capture admission facts across baseline and candidate.
export void compare_screen_admission(const json& baseline, const json& candidate,
                                     const json* reference) try {
  for (const auto* fixture : {&baseline, &candidate, reference})
    if (fixture)
      require_screen_mode(fixture->at("screen_source"));
  const auto& admitted = baseline.at("screen_source");
  same_configuration(admitted, candidate.at("screen_source"),
                     "observed private monitor admissions differ between roles");
  if (reference)
    same_configuration(reference->at("screen_source"), admitted,
                       "observed private monitor admission changed between pairs");
} catch (const json::exception& error) {
  throw ToolError(std::string("required private monitor admission unavailable: ") + error.what(),
                  2);
}

/// Validate stage-specific screen boundaries and return the selected treatment when applicable.
export std::optional<std::string_view> compare_screen_window(
    acceptance::wayland::WorkloadStage stage, const json& fixture, const json& baseline,
    const json& candidate) try {
  const auto required = acceptance::wayland::requirements(stage);
  const auto& first = baseline.at("screen_source");
  const auto& second = candidate.at("screen_source");
  if (required.active_capture()) {
    for (const auto* window : {&first, &second})
      for (auto boundary : {"begin", "end"})
        require_screen_mode(window->at(boundary));
  }
  matching(first == second,
           "observed private monitor configurations differ at the window boundaries");
  if (!required.active_capture())
    return {};
  const auto& admitted = fixture.at("screen_source");
  matching(first.at("begin") == admitted && first.at("end") == admitted,
           "active private monitor differs from preview admission");
  if (!required.instrumented())
    return {};
  const bool dma = fixture.at("screen_source").at("transport") == "dma-buf";
  const auto family = [&](const json& native) {
    return dma && native.contains("copies") && native.at("copies").contains("desktop_conversion") &&
                   native.at("copies").at("desktop_conversion").at("rectangles") != 0
               ? "desktop_conversion"
           : dma ? "screen_dma_d2d"
                 : "screen_shm_h2d";
  };
  const auto selected = family(candidate.at("native"));
  if (selected == std::string_view("desktop_conversion")) {
    const auto& route = candidate.at("capture_route");
    const auto& layout = route.at("layout");
    observed(layout.is_object() && layout.value("dma", false) &&
                 positive_integer(layout.at("planes")) && layout.at("planes") <= 4 &&
                 layout.at("strides").size() == 4 && layout.at("offsets").size() == 4 &&
                 layout.at("visible").size() == 4 && layout.at("color").size() == 4 &&
                 positive_integer(layout.at("bytes_per_pixel")) &&
                 positive_integer(layout.at("visible")[2]) &&
                 positive_integer(layout.at("visible")[3]) &&
                 layout.at("transform").is_number_integer() && layout.at("transform") <= 7 &&
                 layout.at("bgr").is_boolean(),
             "incomplete received monitor layout");
    for (unsigned i = 0; i < layout.at("planes").get<unsigned>(); ++i)
      observed(positive_integer(layout.at("strides")[i]) &&
                   layout.at("offsets")[i].is_number_integer() && layout.at("offsets")[i] >= 0,
               "monitor plane offset or stride unavailable");
    matching(layout.at("spa_video_format") == admitted.at("spa_video_format") &&
                 layout.at("planes") == admitted.at("planes") &&
                 layout.at("modifier") == admitted.at("modifier") &&
                 layout.at("buffer_extent") == admitted.at("geometry") &&
                 route.at("rate") == admitted.at("rate"),
             "monitor descriptor differs from independent fixture observations");
    const auto& prior = baseline.at("capture_route");
    observed(
        prior.value("known", false) && !prior.value("changed", true) && prior.contains("layout"),
        "baseline received monitor layout unavailable");
    matching(prior.at("layout") == layout && prior.at("rate") == route.at("rate"),
             "received monitor layouts differ between treatments");
    observed(route.at("desktop") ==
                     frameworks::reflection::enum_name(DesktopTransport::DesktopVramDma) &&
                 route.value("known", false) && !route.value("changed", true) &&
                 (route.value("verified", false) != route.value("qualification_run", false)),
             "desktop conversion lacks a stable physical DMA route");
  }
  if (required.advancing_product()) {
    for (const auto& [row, candidate_role] :
         {std::pair{&baseline, false}, std::pair{&candidate, true}}) {
      const auto& native = row->at("native");
      if (!candidate_role && native.is_null())
        continue;  // The historical package may predate native sampling.
      if (candidate_role && stage == acceptance::wayland::WorkloadStage::Analysis &&
          !native.is_object())
        throw ToolError("no candidate observation in the active window", 1);
      observed(native.is_object(), "active screen transfer has no native copy observation");
      const auto& copies = native.at("copies");
      const auto& used = copies.at(family(native));
      if (copies.contains("desktop_conversion") &&
          copies.at("desktop_conversion").at("rectangles") != 0)
        matching(dma && copies.at("screen_dma_d2d").at("rectangles") == 0,
                 "a direct desktop conversion also copied source pixels");
      const auto& other = copies.at(dma ? "screen_shm_h2d" : "screen_dma_d2d");
      const auto& count = used.at("rectangles");
      const auto& bytes = used.at("bytes");
      observed(positive_integer(count) && positive_integer(bytes),
               "active screen transfer has no matched physical copies");
      observed(other.at("rectangles").is_number_integer() && other.at("bytes").is_number_integer(),
               "opposite screen transport copy observation unavailable");
      matching(other.at("rectangles") == 0 && other.at("bytes") == 0,
               "both screen transports copied pixels in the same active window");
      if (stage == acceptance::wayland::WorkloadStage::Analysis) {
        const auto& crop = fixture.at("crop");
        observed(crop.is_array() && crop.size() == 4 && positive_integer(crop.at(2)) &&
                     positive_integer(crop.at(3)),
                 "applied screen crop unavailable");
        const auto width = crop.at(2).get<std::uint64_t>(),
                   height = crop.at(3).get<std::uint64_t>();
        observed(width <= std::numeric_limits<std::uint64_t>::max() / 3 / height,
                 "applied screen crop byte size is unrepresentable");
        const auto frame_bytes = 3 * width * height;
        const auto rectangles = count.get<std::uint64_t>(), total = bytes.get<std::uint64_t>();
        observed(used.at("mean_active_bytes_per_copy").is_number(),
                 "active screen bytes per copy unavailable");
        matching(total / rectangles == frame_bytes && total % rectangles == 0 &&
                     used.at("mean_active_bytes_per_copy") == frame_bytes,
                 "active screen copy does not match the applied crop");
      }
    }
  }
  return selected;
} catch (const json::exception& error) {
  throw ToolError(
      std::string("required private monitor comparison observation unavailable: ") + error.what(),
      2);
}

/// Check USB restoration and treatment compatibility, returning whether both image pairs match.
export bool compare_usb_treatment(const std::array<json, 2>& reports,
                                  CaptureTransport candidate_route,
                                  const std::array<std::string, 2>& images,
                                  const std::array<std::string, 2>& validation_images,
                                  json& first) try {
  const auto& restored = reports[1].at("transport_observability").at("restoration_verified");
  observed(restored.is_boolean(), "USB restoration observation unavailable");
  if (!restored.get<bool>())
    throw ToolError("USB video driver restoration failed", 1);
  for (const auto& report : reports) {
    for (auto boundary : {"platform", "after_analysis"}) {
      const auto& sample = report.at(boundary);
      require_live_policy(sample.at("clock_policy"), sample.at("capture_scheduling").at("host"));
    }
  }
  json pair = json::object();
  std::array<json, 2> common;
  for (unsigned i = 0; i < reports.size(); ++i) {
    const auto role = i ? "candidate" : "baseline";
    const auto route = i ? candidate_route : CaptureTransport::V4l2;
    const auto& report = reports[i];
    const auto& start = report.at("platform");
    const auto& end = report.at("after_analysis");
    const auto& fixture = report.at("fixture");
    json start_ids = json::array(), end_ids = json::array();
    const auto placement = usb_placement(start, route, start_ids);
    const auto final_placement = usb_placement(end, route, end_ids);
    matching(report.at("capture_scheduling") == start.at("capture_scheduling") &&
                 fixture.at("clock_policy") == start.at("clock_policy"),
             std::string(role) + " report differs from its starting observation");
    matching(start_ids == end_ids, std::string(role) + " worker PID/TID changed during analysis");
    same_configuration(placement, final_placement,
                       std::string(role) + " placement or applied policy changed during analysis");
    same_configuration(start.at("clock_policy"), end.at("clock_policy"),
                       std::string(role) + " physical conditions changed during analysis");
    observed(!images[i].empty() && !validation_images[i].empty(),
             std::string(role) + " immutable image identity unavailable");
    auto& treatment = pair[role];
    treatment = {{"runtime_image", images[i]},
                 {"validation_image", validation_images[i]},
                 {"fixture", fixture},
                 {"placement", placement}};
    if (!first.is_null())
      same_configuration(
          first.at(role), treatment,
          std::string(role) + " observed physical configuration or image changed between pairs");
    // Compare the shared workload and readiness placement, retaining the route-specific
    // request storage, interface bindings and writer roles in the per-role reference.
    auto& workload = common[i];
    workload = {{"fixture", fixture}, {"placement", placement}};
    auto& camera = workload.at("fixture").at("clock_policy").at("camera");
    for (auto& driver : camera.at("video_drivers"))
      driver = nullptr;
    for (auto key : {"transport", "request_bytes", "request_depth", "persistent_dma",
                     "cuda_registered", "qualification_run"})
      camera.erase(key);
    workload.at("fixture").at("older_than_period").erase("origin");
    auto& scheduling = workload.at("placement");
    scheduling["workers"] = json::array({placement.at("workers").front()});
    for (auto key : {"usb_control_interface", "usb_stream_interface"})
      scheduling.at("applied_host").erase(key);
  }
  same_configuration(common[0], common[1],
                     "physical camera, workload, worker reservation, controller or applied policy "
                     "differs between routes");
  if (first.is_null())
    first = std::move(pair);
  return images[0] == images[1] && validation_images[0] == validation_images[1];
} catch (const json::exception& error) {
  throw ToolError(std::string("required USB comparison observation unavailable: ") + error.what(),
                  2);
}

/// Require complete per-source transfer timing and matching byte counts without drops.
export bool complete_usb_transfer(const json& usb, const json& source) try {
  const auto& duration = usb.at("first_participating_request_to_gpu_visible");
  const auto& sources = source.at("unique_sources");
  const auto& payload = usb.at("frame_payload_bytes");
  return usb.at("request_timing_complete") == true && usb.at("drops") == 0 &&
         usb.at("corrupt") == 0 && usb.at("overflow") == false && positive_integer(sources) &&
         sources <= perf::analysis_inventory_capacity && source.at("unique_origin_stamps") == 0 &&
         source.at("overflow") == false && usb.at("frames") == sources &&
         usb.at("matched_sources") == sources && usb.at("arrival_sources") == sources &&
         duration.at("count") == sources && usb.at("missing_request_boundaries") == 0 &&
         usb.at("duplicate_requests") == 0 && usb.at("foreign_requests") == 0 &&
         usb.at("invalid_request_boundaries") == 0 && positive_integer(payload) &&
         payload <= UINT32_MAX && payload == usb.at("negotiated_frame_bytes") &&
         usb.at("writer_bytes") == payload.get<std::uint64_t>() * sources.get<std::uint64_t>() &&
         usb.at("throughput_reference_ns") == payload.get<std::uint64_t>() * 8 / 9 &&
         usb.at("uvc_device_clock").at("overflow") == false &&
         usb.at("first_wire_byte_ns").is_null() &&
         usb.at("wire_to_first_request_completion_ns").is_null() &&
         usb.at("card_buffering_ns").is_null() && duration.at("p50_ns") <= duration.at("p95_ns") &&
         duration.at("p95_ns") <= duration.at("p99_ns") &&
         duration.at("p99_ns") <= duration.at("maximum_observed_ns");
} catch (const json::exception&) {
  return false;
}

/// Summarize submission and physical overlap or return null for incomplete samples.
export json usb_overlap(const json& usb) {
  json result;
  for (const auto& [name, metric] :
       {std::pair{"submission", "write_before_final_request"},
        std::pair{"physical", "physical_completion_before_final_request"}}) {
    if (!usb.contains(metric))
      return nullptr;
    const auto& sample = usb.at(metric);
    if (!sample.contains("positive") || !sample["positive"].is_number_unsigned() ||
        !sample.contains("count") || !sample["count"].is_number_unsigned() ||
        sample["count"] == 0 || sample.value("overflow", true) ||
        sample["positive"] > sample["count"])
      return nullptr;
    result[name] = {
      {"positive", sample["positive"]},
      {"matched", sample["count"]},
      {"outcome", sample["positive"] == 0 ? "measured_no_overlap" : "observed_overlap"}};
  }
  return result;
}

/// Return validated notification timings only for the requested frame period in nanoseconds.
export json capture_notification_distribution(const json& native, std::uint64_t period) {
  constexpr auto name = "v4l2_dequeue_to_exact_ingress_acquisition";
  if (!native.is_object() || !native.contains(name) || !native.at(name).is_object())
    return nullptr;
  const auto& sample = native.at(name);
  for (auto field :
       {"count", "p95_ns", "p99_ns", "maximum_observed_ns", "deadline_misses", "threshold_ns"})
    if (!sample.contains(field) || !sample.at(field).is_number_unsigned())
      return nullptr;
  if (!period || sample.at("threshold_ns") != period || sample.at("count") == 0 ||
      sample.value("overflow", false) || sample.at("p95_ns") > sample.at("p99_ns") ||
      sample.at("p99_ns") > sample.at("maximum_observed_ns") ||
      sample.at("deadline_misses") > sample.at("count"))
    return nullptr;
  return sample;
}
}  // namespace mmltk::tools::capture_rt
