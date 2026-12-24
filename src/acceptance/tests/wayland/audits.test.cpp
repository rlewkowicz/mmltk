#include "src/backend/models/rfdetr/contract/encoder_pretraining.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "audit_facts.h"
#include "screen_audit.h"
#include "performance_audit.h"
#include "src/backend/media/live/live_analysis_measurement.h"
#include "src/backend/media/live/live_capture_geometry.h"
#include "src/backend/media/live/live_dispatch.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/backend/ml/runtime/analysis_terminal.h"
#include "src/controller/contracts/visual_source.h"
#include "src/controller/contracts/gui_settings.h"
#include "src/backend/models/rfdetr/contract/model_config.h"
#include "src/acceptance/tests/workflow_wayland_inputs.h"
#include "src/backend/data/compiler/dataset_compile_progress.h"
#include <nlohmann/json.hpp>
#include <linux/videodev2.h>
#include <catch2/generators/catch_generators.hpp>
#include <stb_image_write.h>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include "src/test_support/filesystem_test_utils.hpp"
#include "src/test_support/environment_test_utils.hpp"
#include "src/test_support/subprocess_test_utils.hpp"
#include <cctype>
#include "src/controller/contracts/diagnostic_context.h"
#include "src/controller/contracts/compute.h"
#include "src/controller/contracts/workspace_input.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <limits>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "surface_audit.h"
#include "pixel_audit.h"
#include "studio_parity.h"
#include "src/common/io/file_digest.h"
#include "native_audit.h"
#include "browser_audit.h"
namespace mmltk::acceptance::wayland {
namespace {
struct SubmissionFixture final {
 const nlohmann::json mark = {0, 12, 0, 23, 0, 45, 0U, 99U, 1};
 const CanvasSubmission capture = CanvasSubmission::from_words(mark);
};
[[nodiscard]] std::fstream measurement_file(const std::filesystem::path& path) {
 std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
 stream.exceptions(std::ios::badbit | std::ios::failbit);
 return stream;
}
[[nodiscard]] std::fstream measurement_file(const std::filesystem::path& path, std::uint64_t expected) {
 auto stream = measurement_file(path);
 std::uint64_t version{};
 stream.read(reinterpret_cast<char*>(&version), sizeof(version));
 REQUIRE(version == expected);
 return stream;
}
void check_preferred_issue(const std::optional<WorkloadIssue>& preferred, const std::optional<WorkloadIssue>& other) {
 CHECK(WorkloadIssue::prefer(other, preferred)->report() == preferred->report());
 CHECK(WorkloadIssue::prefer(preferred, other)->report() == preferred->report());
}
}  // namespace
TEST_CASE("Studio parity preserves repeated operations and every device pixel", "[workspace][audit][studio]") {
 using Json = nlohmann::json;
 testsupport::ScopedTempDir temporary{"studio-pixel"};
 const auto original = temporary.path() / "original", current = temporary.path() / "current";
 const Json rect{0, 0, 2, 1};
 const Json root{{"kind", "container"}, {"parent", nullptr}, {"id", nullptr}, {"text", nullptr}, {"focused", nullptr}, {"scroll", nullptr}, {"bounds", rect}, {"css", rect}, {"visible", rect}};
 auto repeated = root;
 repeated.update({{"parent", 0U}, {"id", "repeated"}, {"text", "Weights"}, {"visible", {1, 0, 1, 1}}});
 auto clipped = repeated;
 clipped["visible"] = nullptr;
 auto nested = root;
 nested["parent"] = 1U;
 const Json layout{
  {"kind", "iced-operation-tree"}, {"captureStable", true}, {"truncated", false}, {"viewport", {2, 1}}, {"devicePixelRatio", 2}, {"revision", "2"}, {"nodes", {root, repeated, nested, clipped, root}},
  {"presentation", {{"cursor", "text"}}}, {"products", {{"image", 4}}}, {"studio", {{"effects", {"event Live 1", "event Live 2"}}}}
 };
 const auto tree = studio::operation_tree(layout);
 const auto& roots = tree.at("roots");
 REQUIRE(roots.size() == 2);
 const auto& children = roots.at(0).at("children");
 REQUIRE(children.size() == 2);
 CHECK(children.at(0).at("children").at(0).at("index") == 2);
 CHECK(children.at(0).at("id") == children.at(1).at("id"));
 CHECK(children.at(1).at("index") == 3);
 CHECK(children.at(1).at("visible").is_null());
 CHECK(roots.at(1).at("index") == 4);
 for (const auto& path : {"/truncated", "/captureStable", "/nodes/2/parent", "/nodes/2/bounds"}) {
  auto invalid = layout;
  auto& value = invalid.at(Json::json_pointer(path));
  value = value.is_boolean() ? Json(!value.get<bool>()) : Json(2U);
  CHECK_THROWS(static_cast<void>(studio::operation_tree(invalid)));
 }
 std::array<std::uint8_t, 4 * 2 * 4> pixels{};
 const auto write_frame = [&](const std::filesystem::path& dir) { REQUIRE(stbi_write_png((dir / "frame.png").c_str(), 4, 2, 4, pixels.data(), 16)); };
 for (const auto& path : {original, current}) {
  testsupport::write_text_file(path / "inputs.json", "[1,2]");
  testsupport::write_text_file(path / "frame.layout.json", layout.dump());
  write_frame(path);
 }
 REQUIRE(studio::compare(original, current).at("equal") == true);
 SECTION("A single alpha step identifies the exact affected operations, including both anonymous roots") {
  pixels[31] = 1;
  write_frame(current);
  const auto report = studio::compare(original, current);
  CHECK(report.at("equal") == false);
  const auto& difference = report.at("pixels");
  CHECK(difference.at("first") == Json{3, 1});
  CHECK(difference.at("differing_pixels") == 1);
  CHECK(difference.at("max_delta") == 1);
  CHECK(std::filesystem::is_regular_file(current / "diff.png"));
  const auto& affected = difference.at("reference_controls");
  REQUIRE(affected.size() == 4);
  CHECK(affected.at(1).at("index") == 1);
  CHECK(affected.at(1).at("visible") == repeated.at("visible"));
  CHECK(affected.at(3).at("index") == 4);
  CHECK(difference.at("candidate_controls") == affected);
  pixels[0] = pixels[1] = 5;
  pixels[22] = 255;
  write_frame(current);
  const auto altered = studio::compare(original, current).at("pixels");
  CHECK(altered.at("first") == Json{0, 0});
  CHECK(altered.at("differing_pixels") == 3);
  CHECK(altered.at("max_delta") == 255);
 }
 SECTION("Equally painted trees retain independent state and command order") {
  const auto changes = Json::object(
   {{"/nodes/1/text", "Model"}, {"/nodes/1/css/0", 1}, {"/nodes/1/visible", nullptr}, {"/nodes/1/focused", true}, {"/nodes/1/scroll", {0, 8}}, {"/presentation/cursor", "pointer"},
    {"/products/image", 5}, {"/studio/effects", {"event Live 2", "event Live 1"}}});
  for (const auto& [path, value] : changes.items()) {
   CAPTURE(path);
   auto changed = layout;
   changed.at(Json::json_pointer(path)) = value;
   testsupport::write_text_file(current / "frame.layout.json", changed.dump());
   const auto difference = studio::compare(original, current);
   CHECK(difference.at("equal") == false);
   CHECK(difference.at("pixels").at("equal") == true);
   CHECK_FALSE(difference.at("semantic_diff").empty());
  }
  testsupport::write_text_file(current / "frame.layout.json", layout.dump());
  testsupport::write_text_file(current / "inputs.json", "[2,1]");
  const auto difference = studio::compare(original, current);
  CHECK(difference.at("equal") == false);
  CHECK_FALSE(difference.at("input_diff").empty());
 }
 SECTION("Asynchronous notifications may pass successful replies but retain every delivery and command boundary") {
  auto record = [&](const auto& path, const Json& effects) {
   auto state = layout;
   state["studio"]["effects"] = effects;
   state["products"]["studio"] = state.at("studio");
   testsupport::write_text_file(path / "frame.layout.json", state.dump());
  };
  const Json effects{"queued FileDialogStop 2", "reply FileDialogStop 2 ok", "event FileDialog 0", "event Upscale 5", "reply PresentationSelect 3 ok"};
  record(original, effects);
  auto observed = effects;
  std::swap(observed[1], observed[2]);
  record(current, observed);
  const auto ok = studio::compare(original, current);
  CHECK(ok.at("equal") == true);
  CHECK(ok.at("delivery_diff").size() == 2);
  for (const auto& changed :
   {Json{"event FileDialog 0", "queued FileDialogStop 2", "reply FileDialogStop 2 ok", "event Upscale 5", "reply PresentationSelect 3 ok"},
    Json{"queued FileDialogStop 2", "reply FileDialogStop 2 ok", "event Upscale 5", "event FileDialog 0", "reply PresentationSelect 3 ok"},
    Json{"queued FileDialogStop 2", "reply PresentationSelect 3 ok", "event FileDialog 0", "event Upscale 5", "reply FileDialogStop 2 ok"},
    Json{"queued FileDialogStop 2", "reply FileDialogStop 2 ok", "event Upscale 5", "reply PresentationSelect 3 ok"},
    Json{"queued FileDialogStop 2", "reply FileDialogStop 2 error", "event FileDialog 0", "event Upscale 5", "reply PresentationSelect 3 ok"}}) {
   record(current, changed);
   CHECK_FALSE(studio::compare(original, current).at("equal").get<bool>());
  }
 }
 SECTION("Fractional CSS extents preserve the full physical backing size") {
  auto scaled = layout;
  scaled.update({{"viewport", {3, 1}}, {"devicePixelRatio", 1.5}, {"canvas", {0, 0, 4.0 / 1.5, 2.0 / 1.5}}});
  scaled["presentation"]["backing"] = {4, 2};
  for (const auto& path : {original, current}) testsupport::write_text_file(path / "frame.layout.json", scaled.dump());
  CHECK(studio::compare(original, current).at("equal") == true);
  scaled["presentation"]["backing"] = {5, 2};
  testsupport::write_text_file(current / "frame.layout.json", scaled.dump());
  CHECK_THROWS(static_cast<void>(studio::compare(original, current)));
  scaled["presentation"]["backing"] = {4, 2};
  scaled["canvas"][0] = 1;
  testsupport::write_text_file(current / "frame.layout.json", scaled.dump());
  CHECK_THROWS(static_cast<void>(studio::compare(original, current)));
 }
 SECTION("Cropped viewport evidence cannot compare") {
  REQUIRE(stbi_write_png((current / "frame.png").c_str(), 3, 2, 4, pixels.data(), 16));
  CHECK_THROWS(static_cast<void>(studio::compare(original, current)));
 }
 SECTION("Different native extents count every unmatched sample in either viewport") {
  auto taller = layout;
  taller["viewport"] = {1, 2};
  testsupport::write_text_file(current / "frame.layout.json", taller.dump());
  REQUIRE(stbi_write_png((current / "frame.png").c_str(), 2, 4, 4, pixels.data(), 8));
  const auto mismatch = studio::compare(original, current).at("pixels");
  CHECK(mismatch.at("equal") == false);
  CHECK(mismatch.at("first") == Json{2, 0});
  CHECK(mismatch.at("missing_pixels") == 4);
  CHECK(mismatch.at("extra_pixels") == 4);
  CHECK(mismatch.at("differing_pixels") == 8);
  CHECK(std::filesystem::is_regular_file(current / "diff.png"));
 }
}
TEST_CASE("Studio reveal exposes a clipped field through its own pane on both axes", "[workspace][audit][studio]") {
 using Json = nlohmann::json;
 const Json clip{0, 0, 300, 160};
 const Json owner{{"id", "owner"}, {"kind", "scrollable"}, {"parent", nullptr}, {"css", clip}, {"visible", clip}, {"scroll", {0, 0}}};
 const Json nested{{"id", "nested"}, {"kind", "scrollable"}, {"parent", 0}, {"visible", {100, 0, 100, 160}}};
 const Json field{{"id", "field"}, {"kind", "text_input"}, {"parent", 0}, {"css", {283, 140, 34, 34}}, {"visible", {283, 140, 17, 20}}};
 const Json initial{{"nodes", {owner, nested, field}}};
 unsigned events = 0;
 const auto inspect = [&](const std::vector<std::string>& command) {
  ++events;
  REQUIRE(events == 1);
  REQUIRE(command.size() == 9);
  CHECK(command[0] == "scroll");
  const auto value = [&](std::string_view key) {
   const auto position = std::ranges::find(command, key);
   REQUIRE(position != command.end());
   REQUIRE(std::next(position) != command.end());
   return std::stoi(*std::next(position));
  };
  const auto x = value("--x"), y = value("--y"), dx = value("--dx"), dy = value("--dy");
  CHECK((x > 0 && x < 300 && (x < 100 || x > 200)));
  CHECK((y > 0 && y < 160));
  REQUIRE((dx > 0 && dy > 0));
  // An unrelated insertion changes operation order after input. The
  // recipient still has the same identity and owns the same children.
  Json result{{"nodes", {Json{{"id", nullptr}}, owner, nested, field}}};
  auto& nodes = result.at("nodes");
  nodes[1]["scroll"] = {dx, dy};
  nodes[2].update({{"parent", 1}, {"visible", {0, 0, 200 - dx, 160 - dy}}});
  nodes[3].update({{"parent", 1}, {"css", {283 - dx, 140 - dy, 34, 34}}, {"visible", {283 - dx, 140 - dy, 34, 34}}});
  return result;
 };
 const auto layout = studio::reveal(inspect, initial, "field");
 CHECK(events == 1);
 CHECK(layout.at("nodes").at(3).at("visible") == layout.at("nodes").at(3).at("css"));
}
TEST_CASE("Studio references require a complete, current and checksummed case matrix", "[workspace][audit][studio]") {
 using Json = nlohmann::json;
 testsupport::ScopedTempDir directory{"studio-seal"};
 const auto digest = [&](const std::string& path) { return common::io::sha256_hex(common::io::sha256_file(directory.path() / path)); };
 Json manifest{{"format", "mmltk.studio-parity.v1"}, {"complete", true}, {"matrix", "smoke"}, {"full_matrix", false}, {"status", "passed"}, {"required", studio::case_matrix(true)}};
 const auto add = [&](const std::string& path, const std::string& contents) {
  testsupport::write_text_file(directory.path() / path, contents);
  manifest["files"][path] = digest(path);
 };
 add("source.patch", "capture");
 const Json request{{"directory", directory.path().string()}, {"reference", true}, {"cases", Json::array()}, {"smoke", true}, {"patch_sha256", digest("source.patch")}};
 manifest["request"] = request;
 add("request.json", request.dump());
 const auto& required = manifest.at("required");
 REQUIRE(required.size() == 7);
 CHECK(studio::case_matrix(false).size() > required.size());
 for (const auto& scene : required) {
  const auto id = scene.at("id").get<std::string>();
  manifest["cases"].push_back({{"id", id}, {"status", "passed"}});
  for (auto name : {"frame.png", "frame.layout.json", "frame.html", "tree.json", "inputs.json"}) add("cases/" + id + "/" + name, id);
 }
 const auto read = [&](const Json& record) {
  testsupport::write_text_file(directory.path() / "manifest.json", record.dump());
  testsupport::write_text_file(directory.path() / "manifest.sha256", digest("manifest.json") + "\n");
  return studio::read_reference(directory.path());
 };
 REQUIRE(read(manifest).at("required") == required);
 for (auto field : {"/complete", "/matrix", "/full_matrix", "/cases/0/status", "/cases/0/id", "/required/0/size"}) {
  CAPTURE(field);
  auto altered = manifest;
  altered.at(Json::json_pointer(field)) = field == std::string_view{"/cases/0/id"} ? required.at(1).at("id") : Json("skipped");
  CHECK_THROWS(read(altered));
 }
 auto missing = manifest;
 missing["cases"].erase(0);
 CHECK_THROWS(read(missing));
 testsupport::write_text_file(directory.path() / "manifest.json", manifest.dump());
 CHECK_THROWS(static_cast<void>(studio::read_reference(directory.path())));
 testsupport::write_text_file(directory.path() / "source.patch", "tamper");
 CHECK_THROWS(read(manifest));
}
TEST_CASE("Native and browser measurement ranks preserve their thresholds, units and missing fields", "[workspace][audit][performance]") {
 using Json = nlohmann::json;
 struct Example {
  unsigned count, p50, p95, p99;
 };
 for (const Example example : {Example{0, 0, 0, 0}, {1, 1, 0, 0}, {2, 1, 0, 0}, {3, 2, 0, 0}, {19, 10, 0, 0}, {20, 10, 19, 0}, {99, 50, 95, 0}, {100, 50, 95, 99}}) {
  CAPTURE(example.count);
  std::vector<std::uint64_t> ns;
  std::vector<double> ms;
  for (auto i = example.count; i > 0; --i) {
   ns.push_back(i * 1'000'000ULL + 250'000);
   ms.push_back(i + 0.25);
  }
  auto browser = Json{{"interval_count", example.count}, {"submission_intervals_ms", ms}};
  PerformanceAudit::finish_submission_intervals(browser);
  const auto native = PerformanceAudit::duration_summary_ns(ns);
  CHECK_FALSE(browser.contains("submission_intervals_ms"));
  CHECK(browser.at("interval_count") == example.count);
  CHECK(native.at("count") == example.count);
  for (const auto& [p, rank] : {std::pair{50U, example.p50}, {95U, example.p95}, {99U, example.p99}}) {
   const auto key = "p" + std::to_string(p);
   const auto& interval = browser.at(key + "_interval_ms");
   if (rank) {
    CHECK(native.at(key + "_ns") == rank * 1'000'000ULL + 250'000);
    CHECK(interval == rank + 0.25);
   } else {
    CHECK_FALSE(native.contains(key + "_ns"));
    CHECK(interval.is_null());
   }
  }
 }
 for (const auto& count : {Json(nullptr), Json(8193)}) {
  Json browser{{"interval_count", count}, {"submission_intervals_ms", Json::array()}};
  PerformanceAudit::finish_submission_intervals(browser);
  CHECK(browser == Json{{"interval_count", count}, {"p50_interval_ms", nullptr}, {"p95_interval_ms", nullptr}, {"p99_interval_ms", nullptr}});
 }
 Json failed{{"instrumentation_error", "missing hook"}, {"submit_count", 2}};
 const auto original = failed;
 PerformanceAudit::finish_submission_intervals(failed);
 CHECK(failed == original);
}
TEST_CASE("Packaged selector settings reload the saved model and exact crop placements", "[.qualification][workspace][audit][performance]") {
 namespace media = backend::media::live;
 namespace rf = backend::models::rfdetr;
 testsupport::ScopedTempDir directory{"selection-settings"};
 const testsupport::WorkflowWaylandInputs small(directory.path());
 const auto generated = directory.path() / "selection-model.pt";
 testsupport::WorkflowWaylandInputs::WriteSelectionCheckpoint(generated);
 const auto path = directory.path() / "gui.json";
 for (const auto& artifact : {generated, small.weights()}) {
  for (unsigned count : {1U, 3U}) {
   auto settings = controller::contracts::default_gui_settings_state();
   const auto model = testsupport::WorkflowWaylandInputs::ConfigureSelection(settings, artifact, count);
   testsupport::write_text_file(path, controller::contracts::snapshot_gui_settings(settings).dump());
   controller::contracts::GuiSettingsState reloaded;
   REQUIRE(controller::contracts::load_gui_settings_file(path.string(), reloaded));
   const auto& live = reloaded.workflows.live;
   CHECK(live.enable_model);
   CHECK(live.request.weights_path == artifact);
   CHECK(live.request.preset_name == rf::model_presets().front().preset_name);
   CHECK(std::cmp_equal(live.request.resolution, artifact == generated ? rf::model_presets().front().resolution : 64));
   CHECK(model.at("resolution") == live.request.resolution);
   CHECK(model.at("queries") == (artifact == generated ? 300 : 6));
   const auto expected =
    count == 1 ? std::vector{media::LiveCropPlacement{0, 0, media::kDefaultLiveCrop}} : std::vector<media::LiveCropPlacement>{{0, 0, {256, 256}}, {-256, 0, {256, 256}}, {256, 0, {256, 256}}};
   CHECK(live.capture_regions == expected);
  }
 }
}
TEST_CASE("Packaged measurement report reads the v3 capture interval and rejects overflow", "[workspace][audit][performance]") {
 using Json = nlohmann::json;
 testsupport::ScopedEnvironmentVariable screen("MMLTK_LIVE_CAMERA_PATH");
 testsupport::ScopedEnvironmentVariable ordinary("MMLTK_CAPTURE_TRANSPORT");
 testsupport::ScopedTempDir directory{"v3-live-measurement"};
 const auto path = directory.path() / "measurement";
 PerformanceAudit audit(path);
 constexpr auto end = std::numeric_limits<std::uint64_t>::max();
 audit.arm(WorkloadStage::Analysis, end - 3, end - 2);
 audit.browser({{"product", {{"display_clock", "confirmed"}}}});
 audit.arm(WorkloadStage::AnalysisControl, end - 2, end - 1);
 audit.arm_control_delay(end - 1, end);
 audit.finish_control_delay();
 const auto historical = audit.report(500);
 REQUIRE(historical.size() == 2);
 CHECK(historical.at(0).at("stage") == "analysis");
 CHECK(historical.at(1).at("stage") == "analysis-control");
 CHECK(historical.at(0).at("native").is_null());
 // Write the same offsets as an exited v6 package, independently of the current C++ declarations.
 std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
 const auto write = [](std::fstream& output, std::streamoff offset, const auto& value) {
  output.seekp(offset);
  output.write(reinterpret_cast<const char*>(&value), sizeof(value));
 };
 REQUIRE(std::filesystem::file_size(path) == 9180904);
 std::uint64_t signature{};
 file.read(reinterpret_cast<char*>(&signature), sizeof(signature));
 REQUIRE(signature == 0x4d4d4c544b4d5306ULL);
 write(file, 8, true);
 constexpr std::streamoff window_offset = 24, series = window_offset + 24, stride = 131080;
 write(file, series, std::uint32_t{4});
 write(file, series + 8, std::array<std::uint64_t, 4>{900, 500, 100, 500});
 write(file, series + stride, std::uint32_t{16385});
 write(file, series + 6 * stride, std::uint32_t{1});
 write(file, series + 6 * stride + 8, std::uint64_t{900});
 write(file, window_offset + 917584 + 17 * 8, std::uint64_t{12});
 write(file, window_offset + 917752 + 4 * 16, std::array<std::uint64_t, 2>{512, 2});
 file.close();
 REQUIRE(file.good());
 using Packing = backend::media::live::performance::ScreenPackMeasurement;
 const auto pack_path = path.string() + ".screen";
 REQUIRE(std::filesystem::file_size(pack_path) == sizeof(Packing));
 const bool measured = GENERATE(false, true);
 if (measured) {
  auto timing = measurement_file(pack_path, Packing::signature);
  decltype(Packing::windows)::value_type sample{};
  for (std::uint64_t i = 100; i > 0; --i) sample.add(i);
  timing.seekp(offsetof(Packing, windows));
  timing.write(reinterpret_cast<const char*>(&sample), sizeof(sample));
  timing.close();
 }
 using Gpu = backend::media::live::performance::GpuMeasurement;
 const auto companion = path.string() + ".gpu";
 REQUIRE(std::filesystem::file_size(companion) == sizeof(Gpu));
 { auto gpu = measurement_file(companion, Gpu::signature); }
 using Analysis = backend::media::live::performance::AnalysisMeasurement;
 const auto coverage = measured ? GENERATE(0U, 1U, 9U) : 0U;
 const auto analysis_path = path.string() + ".analysis";
 REQUIRE(std::filesystem::file_size(analysis_path) == sizeof(Analysis));
 static_assert(sizeof(Analysis::Crop) == 344 && alignof(Analysis::Crop) == 8);
 if (measured) {
  auto sidecar = measurement_file(analysis_path, 0x4d4d4c544b414e0aULL);
  const bool attached = true;
  sidecar.seekp(offsetof(Analysis, attached));
  sidecar.write(reinterpret_cast<const char*>(&attached), sizeof(attached));
  auto owned = std::make_unique<Analysis::Window>();
  auto& window = *owned;
  const Analysis::Treatment treatment{.session = 7, .model = 3, .count = 1};
  const backend::media::capture::SourceArrival arrival{7, 1, 100, 90};
  window.arrivals.add(arrival);
  window.ready.add({arrival, 80, 101, {7, 1}});
  window.settled.add({{arrival, 3, 111}, 115});
  window.physical.add({arrival, 120, 42, 111, 147, 74, false, 3, 7, 1, 51});
  window.physical.add({arrival, 120, 42, 111, 130, 72, true, 3, 7, 1, 51});
  window.physical.add({arrival, 120, 42, 111, 135, 73, false, 3, 7, 1, 51});
  Analysis::Window::Release sample{.arrival = arrival, .revision = 42, .settled = 140, .allocation = 14, .model = 3, .composition = 125, .device = 2, .transfer = 7, .publication = 51};
  window.releases.add(sample);
  sample.settled = 129;
  window.submissions.add(sample);
  window.observe(treatment, {7, 1, 100}, 111, 115, true);
  window.observe(treatment, {7, 1, 100}, 131, 135, true);  // Stationary source inferred again.
  window.observe(treatment, {7, 2, 150}, 154, 157, true);
  window.observe(treatment, {7, 3, 70}, 88, 95, true);
  window.observe(treatment, {7, 4, 200}, 207, 209, true);
  window.observe(treatment, {7, 4, 200}, 207, 210, true);  // Same detector end is ambiguous.
  using Commit = Analysis::Window::Commit;
  const std::array rows{
   Commit{{{7, 2, 150}, 3, 154}, 140, 160, 190, true}, Commit{{{7, 1, 100}, 3, 111}, 90, 120, 135, false}, Commit{{{7, 1, 100}, 3, 131}, 0, 140, 149, true},
   Commit{{{7, 3, 70}, 3, 80}, 65, 85, 99, false},  // Only a different later forward was measured.
   Commit{{{7, 3, 70}, 3, 88}, 65, 92, 98, false},  // Matching forward settled after publication.
   Commit{{{7, 4, 200}, 3, 207}, 199, 215, 216, false}
  };
  if (coverage == 1) {
   window.presented(rows[0].frame, 0, 165, 205, false);  // A later confirmation arrives before the physical first estimate.
   window.presented(rows[4].frame, 65, 101, 104, true);  // This joinable redraw cannot replace the first unjoinable display.
   for (auto row : rows) {
    if (row.frame == rows.back().frame) row.produced = 217;
    window.presented(row.frame, row.produced, row.product, row.stamp, row.estimated);
    window.presented(row.frame, row.produced, row.product, row.stamp, row.estimated);
   }
  } else {
   std::ranges::copy(rows, window.commits.begin());
   window.commit_count = rows.size();
   window.missing_source = 1;
  }
  sidecar.seekp(offsetof(Analysis, windows));
  sidecar.write(reinterpret_cast<const char*>(&window), sizeof(window));
  write(sidecar, 9, static_cast<std::uint8_t>(coverage));
  if (coverage == 0) {
   // Original producer bytes: the duration count and its payload in each of the four fixed slots.
   const auto historical_samples = [&](unsigned slot, const auto& samples) {
    const auto offset = 16 + slot * 131080;
    write(sidecar, offset, static_cast<std::uint32_t>(samples.size()));
    write(sidecar, offset + 8, samples);
   };
   historical_samples(0, std::array<std::uint64_t, 4>{35, 29, 28, 16});
   historical_samples(1, std::array<std::uint64_t, 2>{40, 49});
   historical_samples(2, std::array<std::uint64_t, 4>{45, 34, 33, 17});
   historical_samples(3, std::array<std::uint64_t, 1>{50});
  }
  for (std::uint32_t slot : {4U, 5U}) {
   const auto offset = 16 + slot * 131080;
   write(sidecar, offset, std::uint32_t{1});
   write(sidecar, offset + 8, std::uint64_t{20 + slot});
  }
  // Write an original analysis crop at the physical mapping, window, and treatment offsets.
  static_assert(offsetof(Analysis::Window, treatment) == 3932632 && offsetof(Analysis::Treatment, crops) == 88);
  constexpr std::streamoff crop = 16 + 3932632 + 88;
  write(sidecar, crop, std::array<std::uint32_t, 4>{5, 8, 320, 192});
  write(sidecar, crop + 16, "Bounded");
  write(sidecar, crop + 48, "weights");
  write(sidecar, crop + 80, "Half");
  std::array<char, 32> unterminated;
  unterminated.fill('S');
  write(sidecar, crop + 112, unterminated);
  write(sidecar, crop + 176, std::array<std::uint32_t, 6>{384, 1, 300, 91, 11, 13});
  write(sidecar, crop + 200, std::array<std::uint64_t, 4>{8589934592ULL, 17179869184ULL, 34359738368ULL, 7});
  write(sidecar, crop + 232, std::array<std::uint8_t, 9>{1, 0, 1, 0, 1, 1, 1, 0, 1});
  std::array<std::uint8_t, 32> digest;
  digest.fill(0xaa);
  write(sidecar, crop + 241, digest);
  digest.fill(0xcc);
  write(sidecar, crop + 305, digest);
 }
 const auto report = audit.report(500);
 const auto& native = report.at(0).at("native");
 CHECK(native.size() == 7 + 21 + 4);  // v4 copies and the three independently admitted measurement extensions.
 if (!measured)
  CHECK(native.at("analysis").is_null());
 else {
  const auto& a = native.at("analysis");
  const Json expected_crop{
   {"source", {5, 8, 320, 192}}, {"operation", "Bounded"}, {"provider", "weights"}, {"input_scalar", "Half"}, {"score_scalar", std::string(32, 'S')}, {"precision", nullptr}, {"input_resolution", 384},
   {"scores", {1, 300, 91}}, {"selected", 11}, {"ordered", 13}, {"key_bytes", 8589934592ULL}, {"eager_key_bytes", 17179869184ULL}, {"captured_key_bytes", 34359738368ULL}, {"provider_generation", 7},
   {"masks", true}, {"keypoints", false}, {"proposals", true}, {"admitted_masks", false}, {"admitted_keypoints", true}, {"measure_detector", true}, {"artifact_sha256", std::string(64, 'a')},
   {"descriptor_sha256", nullptr}, {"companion_sha256", std::string(64, 'c')}
  };
  CHECK(a.at("crops") == Json::array({expected_crop}));
  CHECK(a.at("readback_submission").at("p50_ns") == 24);
  CHECK(a.at("readback_physical_settlement").at("p50_ns") == 25);
  const auto& correlated = a.at("source_to_display");
  CHECK(correlated.at("unique_sources") == 1);
  CHECK(correlated.at("repeats") == 1);
  CHECK(correlated.at("overflow") == true);
  CHECK(correlated.at("budget_pass") == false);
  const auto& observation = correlated.at("frames").front();
  CHECK(observation.at("source_origin_ns") == 80);
  CHECK(observation.at("first_ingress_ns") == 90);
  CHECK(observation.at("validated_ns") == 100);
  CHECK(observation.at("external_release_ns") == 140);
  CHECK(observation.at("estimated_ns") == 130);
  CHECK(observation.at("confirmed_ns") == 135);
  CHECK(observation.at("latency_ns") == 45);
  CHECK(observation.at("analyzed_latency_ns") == 45);
  const auto& joined = a.at("matched_provider_commits");
  if (coverage == 9) {
   CHECK(joined.at("scope").is_null());
   CHECK(a.at("arrival_to_analyzed_commit").is_null());
   CHECK_FALSE(joined.contains("arrival_to_analyzed_commit"));
  } else {
   CHECK(joined.at("scope") == (coverage ? "distinct_forward" : "first_source"));
   CHECK(joined.at("matched") == 3);
   CHECK(a.at("arrival_to_analyzed_commit").at("count") == 4);
   CHECK(a.at("estimated_arrival_to_analyzed_commit").at("count") == 2);
   CHECK(a.at("source_timestamp_to_analyzed_commit").at("count") == (coverage ? 3 : 4));
   CHECK(a.at("invalid_source") == (coverage ? 1 : 0));
   CHECK(a.at("missing_source") == 1);
   CHECK(joined.at("observed_commits") == 6);
   CHECK(joined.at("unmatched") == 2);
   CHECK(joined.at("ambiguous") == 1);
   CHECK(joined.at("estimated_arrival_to_analyzed_commit").at("count") == 2);
   CHECK(joined.at("estimated_source_timestamp_to_analyzed_commit").at("count") == 1);
   CHECK(joined.at("arrival_to_analyzed_commit").at("p50_ns") == 35);
   CHECK(joined.at("estimated_source_timestamp_to_analyzed_commit").at("p50_ns") == 50);
   auto overflow = measurement_file(analysis_path);
   const std::uint64_t excess = Analysis::Window::capacity + 1;
   overflow.seekp(offsetof(Analysis, windows) + offsetof(Analysis::Window, provider_frames));
   overflow.write(reinterpret_cast<const char*>(&excess), sizeof(excess));
   overflow.close();
   const auto clipped = audit.report(500).at(0).at("native").at("analysis").at("matched_provider_commits");
   CHECK(clipped.at("overflow") == true);
   CHECK_FALSE(clipped.contains("arrival_to_analyzed_commit"));
   CHECK(audit.report(500).at(0).at("native").at("analysis").at("arrival_to_analyzed_commit").at("count") == 4);
   if (coverage == 1) {
    auto display_full = measurement_file(analysis_path);
    write(display_full, offsetof(Analysis, windows) + offsetof(Analysis::Window, provider_frames), std::uint64_t{6});
    write(display_full, offsetof(Analysis, windows) + offsetof(Analysis::Window, commit_count), excess);
    display_full.close();
    const auto incomplete = audit.report(500).at(0).at("native").at("analysis");
    CHECK(incomplete.at("arrival_to_analyzed_commit").is_null());
    CHECK(incomplete.at("matched_provider_commits").at("observed_commits").is_null());
    CHECK(incomplete.at("matched_provider_commits").at("observed_commits_at_least") == excess);
   }
  }
 }
 CHECK(native.at("v4l2_dequeue_to_exact_ingress_acquisition").at("count") == 0);
 if (measured) {
  const auto& pack = native.at("screen_pack");
  CHECK(pack.at("count") == 100);
  CHECK(pack.at("p95_ns") == 95);
  CHECK(pack.at("p99_ns") == 99);
 } else
  CHECK(native.at("screen_pack").is_null());
 CHECK(native.at("source_timestamp_to_gpu") == Json{{"count", 4}, {"overflow", false}, {"maximum_observed_ns", 900}, {"p50_ns", 500}, {"older_than_period", 1}});
 CHECK(native.at("arrival_to_visible_commit") == Json{{"count", 16385}, {"overflow", true}});
 CHECK(native.at("source_timestamp_to_visible_commit") == Json{{"count", 0}, {"overflow", false}});
 CHECK(native.at("physical_detector_span") == Json{{"count", 1}, {"overflow", false}, {"maximum_observed_ns", 900}, {"p50_ns", 900}});
 CHECK(native.at("ingress_replaced") == 12);
 CHECK(native.at("copies").size() == 13);
 CHECK(native.at("copies").at("receiver_semantic") == Json{{"bytes", 512}, {"rectangles", 2}});
 CHECK(report.at(1).at("native").is_null());
 CHECK(report.at(1).at("display_evidence").is_null());
 const auto completed = audit.report(500);
 audit.arm(WorkloadStage::Analysis, end - 1, end);
 const auto partial = audit.report(500);
 REQUIRE(partial.size() == completed.size() + 1);
 for (std::size_t i = 0; i < completed.size(); ++i) CHECK(partial.at(i) == completed.at(i));
 const auto& interrupted = partial.back();
 CHECK_FALSE(interrupted.contains("browser"));
 CHECK(interrupted.at("native").is_object());
 CHECK(interrupted.at("display_evidence").at("clock").is_null());
 CHECK(interrupted.at("display_evidence").at("observed") == false);
}
TEST_CASE("Physical evidence pairs preview and analyzed revisions with independent transfers", "[workspace][audit][performance]") {
 namespace perf = backend::media::live::performance;
 using Window = perf::AnalysisMeasurement::Window;
 auto measurement = std::make_unique<Window>();
 auto interval = std::make_unique<perf::LiveMeasurement::Window>();
 interval->observe_route({.width = 1280, .height = 720});
 interval->observe_route({.width = 1920, .height = 1080});
 CHECK(interval->route_changed.load());
 CHECK(interval->route.width == 1280);
 auto next = std::make_unique<perf::LiveMeasurement::Window>();
 next->observe_route({.width = 1920, .height = 1080});
 CHECK_FALSE(next->route_changed.load());
 CHECK(next->route.width == 1920);
 interval->begin_ns = 10;
 interval->end_ns = 1000;
 const backend::media::capture::SourceArrival arrival{7, 1, 100, 90};
 measurement->arrivals.add(arrival);
 measurement->ready.add({arrival, 80, 101, {7, 1}});
 measurement->settled.add({{arrival, 3, 111}, 115});
 measurement->physical.add({arrival, 105, 40, 0, 113, 72, false, 0, 7, 1, 50});
 measurement->physical.add({arrival, 120, 42, 111, 135, 73, false, 3, 7, 1, 51});
 Window::Release preview{.arrival = arrival, .revision = 40, .settled = 118, .allocation = 13, .composition = 110, .device = 2, .transfer = 6, .publication = 50};
 measurement->releases.add(preview);
 preview.settled = 112;
 measurement->submissions.add(preview);
 Window::Release analyzed{.arrival = arrival, .revision = 42, .settled = 140, .allocation = 14, .model = 3, .composition = 125, .device = 2, .transfer = 7, .publication = 51};
 auto submitted = analyzed;
 submitted.settled = 129;
 measurement->submissions.add(submitted);
 auto another = analyzed;
 another.publication = 52;
 another.transfer = 8;
 another.settled = 137;
 measurement->submissions.add(another);
 another.settled = 1100;
 measurement->releases.add(another);
 measurement->physical.add({arrival, 120, 42, 111, 146, 75, false, 3, 7, 1, 52});
 measurement->physical.add({arrival, 120, 42, 111, 147, 75, false, 3, 7, 1, 52});
 const auto fault = GENERATE("none", "missing", "stale", "duplicate", "wrong model", "lost clock", "wrong allocation", "wrong transfer", "wrong sample revision", "wrong incarnation");
 const auto mode = std::string_view(fault);
 CAPTURE(mode);
 if (mode == "stale") --analyzed.revision;
 if (mode == "wrong model") ++analyzed.model;
 if (mode == "wrong allocation") ++analyzed.allocation;
 if (mode == "wrong transfer") analyzed.transfer = 9;
 if (mode == "wrong sample revision") ++analyzed.sampled_revision;
 if (mode == "wrong incarnation") ++analyzed.device;
 if (mode == "lost clock") analyzed.composition = 0;
 if (mode != "missing") measurement->releases.add(analyzed);
 if (mode == "duplicate") measurement->releases.add(analyzed);
 const auto result = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
 const auto& frame = result.at("frames").front();
 CHECK(frame.at("external_release_ns") == 118);
 CHECK(frame.at("detector_end_estimated").is_null());
 CHECK(frame.at("newer_at_detector_estimated").is_null());
 CHECK(frame.at("composition_ns") == 110);
 CHECK(frame.at("analyzed_revision") == 42);
 CHECK(result.at("coverage_complete") == bool(mode == "none"));
 if (mode == "duplicate") {
  const auto& collision = result.at("duplicate_evidence").at(0);
  CHECK(collision.at("boundary") == "release");
  CHECK(collision.at("session") == arrival.session);
  CHECK(collision.at("ordinal") == arrival.ordinal);
  CHECK(collision.at("publication") == analyzed.publication);
  CHECK(collision.at("unique_transfer") == false);
 }
 if (mode == "none") {
  SECTION("estimated feedback counts only distinct analyzed sources within the window") {
   for (auto& event : std::span(measurement->physical.entries).first(measurement->physical.count.load())) event.estimated = true;
   const auto measured = [&] { return PerformanceAudit::report_source_frames(*measurement, *interval, nullptr); };
   SECTION("the actual read must finish within ten arrivals even after the window") {
    interval->end_ns = 136;
    for (std::uint64_t i = 0; i < 11; ++i) measurement->trailing.add({7, i + 2, 136 + i, 136 + i});
    measurement->trailing.add({7, 13, 1200, 1190});
    auto& release = measurement->releases.entries[2];
    release.settled = 145;
    CHECK(measured().at("headless_read_budget_pass") == true);
    release.settled = 146;
    const auto late = measured();
    CHECK(late.at("coverage_complete") == true);
    CHECK(late.at("estimated_budget_pass") == true);
    CHECK(late.at("headless_read_budget_pass") == false);
   }
   SECTION("a repeated source keeps every distinct analyzed publication within budget") {
    for (std::uint64_t i = 0; i < 11; ++i) measurement->trailing.add({7, i + 2, 1001 + i, 1001 + i});
    measurement->trailing.add({7, 13, 1200, 1190});
    SECTION("shared revision and provider") {}
    SECTION("another revision and provider") {
     measurement->settled.add({{arrival, 3, 112}, 118});
     measurement->submissions.entries[2].revision = measurement->releases.entries[1].revision = 43;
     for (auto& event : std::span(measurement->physical.entries).subspan(2, 2)) {
      event.revision = 43;
      event.detector = 112;
     }
    }
    const auto late = measured();
    CHECK(late.at("estimated_analyzed_sources") == 1);
    CHECK(late.at("estimated_analyzed_reads") == 2);
    CHECK(late.at("headless_read_misses") == 1);
    CHECK(late.at("headless_missed_publications").at(0).at("publication") == 52);
    CHECK(late.at("headless_read_budget_pass") == false);
    measurement->releases.entries[1].settled = 1010;
    CHECK(measured().at("headless_read_budget_pass") == true);
   }
   SECTION("a complete read still requires an in-window estimate and exact provider") {
    measurement->trailing.add({7, 2, 1200, 1190});
    const auto estimates = measured();
    CHECK(estimates.at("estimated_analyzed_sources") == 1);
    CHECK(estimates.at("estimated_analyzed_stamps") == 1);
    CHECK(estimates.at("estimated_budget_pass") == true);
    CHECK(estimates.at("headless_read_budget_pass") == true);
    CHECK(estimates.at("frames").front().at("estimated_read_release_ns") == analyzed.settled);
    CHECK(estimates.at("frames").front().at("estimated_analysis_ns") == 135);
    CHECK(estimates.at("distinct_confirmed_in_window") == 0);
    CHECK(estimates.at("physical_routes").empty());
    CHECK_FALSE(estimates.at("estimated_routes").empty());
    CHECK(estimates.at("budget_pass") == false);
    interval->end_ns = 135;
    CHECK(measured().at("estimated_budget_pass") == false);
    CHECK(measured().at("headless_read_budget_pass") == false);
    interval->end_ns = 1000;
    ++measurement->physical.entries[1].detector;
    CHECK(measured().at("estimated_budget_pass") == false);
    CHECK(measured().at("headless_read_budget_pass") == false);
   }
   return;
  }
  SECTION("only a measured newer input can replace an unstarted transfer") {
   using enum perf::SourceDisposition;
   auto outcomes = std::make_unique<perf::SourceMeasurement::Window>();
   const backend::media::capture::SourceArrival prior{7, 2, 200, 190};
   measurement->arrivals.add(prior);
   measurement->trailing.add({7, 3, 1200, 1190});
   interval->route.desktop = backend::media::capture::DesktopTransport::PipeWire;
   auto& skips = interval->counters[perf::CounterMetric::capture_drops_observed];
   const auto observed = [&] { return PerformanceAudit::report_source_frames(*measurement, *interval, nullptr, outcomes.get()); };
   CHECK(observed().at("coverage_complete") == false);
   outcomes->add({prior, DrainReplaced, 180, 3});
   CHECK(observed().at("coverage_complete") == true);
   auto& entry = outcomes->entries[0];
   entry.disposition = CaptureReplaced;
   CHECK(observed().at("coverage_complete") == false);
   skips = 1;
   const auto report = observed();
   CHECK(report.at("coverage_complete") == true);
   CHECK(report.at("unique_origin_stamps") == 2);
   CHECK(report.at("frames").back().at("gpu_ready_ns").is_null());
   CHECK(report.at("replaced_before_transfer") == 1);
   CHECK(report.at("input_drops") == 1);
   SECTION("lost ingress") { ++interval->counters[perf::CounterMetric::ingress_drops]; }
   SECTION("a second missing delivery") { skips = 2; }
   SECTION("absent successor") { entry.replacement_ordinal = 4; }
   SECTION("self replacement") { entry.replacement_ordinal = 2; }
   SECTION("missing producer timestamp") { entry.producer_ns = 0; }
   SECTION("out-of-order timestamp") { entry.producer_ns = 201; }
   SECTION("no route") { interval->route.desktop = backend::media::capture::DesktopTransport::Auto; }
   SECTION("V4L2 queued input has a publication") {
    interval->route.desktop = backend::media::capture::DesktopTransport::Auto;
    interval->route.camera = backend::media::capture::CaptureTransport::V4l2;
    CHECK(observed().at("coverage_complete") == true);
    entry.disposition = DrainReplaced;
    skips = 0;
   }
   SECTION("GPU work already started") { measurement->ready.add({prior, 180, 201, {7, 2}}); }
   SECTION("an unpresented GPU read still used the input") {
    Window::Release hidden{.arrival = prior, .revision = 43, .settled = 210, .allocation = 13, .composition = 205, .device = 2, .transfer = 9, .publication = 53};
    measurement->submissions.add(hidden);
    hidden.settled = 215;
    measurement->releases.add(hidden);
   }
   SECTION("pixel operation evidence precludes an unstarted transfer") { measurement->operations.add({7, 2, {}}); }
   CHECK(observed().at("coverage_complete") == false);
   return;
  }
  SECTION("retained-source preparation preserves its original arrival and freshness") {
   const auto preparation_fault = GENERATE("none", "reordered", "duplicate", "missing frame", "foreign source", "changed origin", "early readiness");
   const auto preparation_mode = std::string_view(preparation_fault);
   CAPTURE(preparation_mode);
   Window::Ready prepared{arrival, 80, 150, {7, 2}};
   if (preparation_mode == "duplicate") prepared.frame.sequence = 1;
   if (preparation_mode == "missing frame") prepared.frame = {};
   if (preparation_mode == "foreign source") ++prepared.arrival.ordinal;
   if (preparation_mode == "changed origin") ++prepared.origin;
   if (preparation_mode == "early readiness") prepared.gpu = 99;
   measurement->ready.add(prepared);
   if (preparation_mode == "reordered") std::swap(measurement->ready.entries[0], measurement->ready.entries[1]);
   const auto updated = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
   const bool valid = preparation_mode == "none" || preparation_mode == "reordered";
   CHECK(updated.at("coverage_complete") == valid);
   CHECK(updated.at("budget_pass") == (valid && result.at("budget_pass").get<bool>()));
   if (valid) {
    CHECK(updated.at("frames") == result.at("frames"));
    CHECK(updated.at("preparation_evidence").size() == 2);
    CHECK(updated.at("distinct_confirmed_in_window") == result.at("distinct_confirmed_in_window"));
    CHECK(updated.at("duplicates") == 0);
   }
   if (preparation_mode == "duplicate") {
    const auto& collision = updated.at("duplicate_evidence").at(0);
    CHECK(collision.at("boundary") == "ready");
    CHECK(collision.at("frame_session") == 7);
    CHECK(collision.at("frame_sequence") == 1);
   }
   return;
  }
  SECTION("a completed read need not reach a compositor draw") {
   auto unused = analyzed;
   unused.publication = 53;
   unused.transfer = 9;
   measurement->submissions.add(unused);
   unused.settled = 150;
   measurement->releases.add(unused);
   const auto superseded = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
   CHECK(superseded.at("coverage_complete") == true);
   CHECK(superseded.at("unpaired_confirmations") == 0);
   CHECK(superseded.at("unpresented_publications") == 1);
   CHECK(superseded.at("distinct_confirmed_in_window") == result.at("distinct_confirmed_in_window"));
   --measurement->releases.count;
   const auto missing = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
   CHECK(missing.at("coverage_complete") == false);
   CHECK(missing.at("unpaired_confirmations") > 0);
   return;
  }
  SECTION("every observed product retains its exact physical join") {}
  CHECK(frame.at("analyzed_transfer") == 7);
  CHECK(frame.at("analyzed_release_ns") == 140);
  CHECK(frame.at("analyzed_composition_ns") == 125);
  measurement->physical.entries[1].stamp = 1200;
  measurement->physical.entries[2].stamp = 1201;
  measurement->physical.entries[3].stamp = 1202;
  const auto censored = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
  CHECK(censored.at("frames").front().at("newer_at_analysis_display").is_null());
  CHECK_FALSE(censored.at("budget_pass").get<bool>());
  measurement->trailing.add({7, 2, 1100, 1090});
  measurement->trailing.add({7, 3, 1100, 1090});
  measurement->trailing.add({8, 1, 1110, 1100});
  measurement->trailing.add({7, 4, 1300, 1290});
  const auto drained = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
  CHECK(drained.at("frames").front().at("newer_at_analysis_display") == 2);
  CHECK(drained.at("newer_unknown") == 0);
  auto outcomes = std::make_unique<perf::SourceMeasurement::Window>();
  const backend::media::capture::SourceArrival next_frame{7, 2, 200, 175};
  measurement->arrivals.add(next_frame);
  measurement->ready.add({next_frame, 170, 210, {7, 2}});
  measurement->trailing.count = 0;
  measurement->trailing.add({7, 3, 1300, 1290});
  const auto joined = [&] { return PerformanceAudit::report_source_frames(*measurement, *interval, nullptr, outcomes.get()); };
  CHECK(joined().at("coverage_complete") == false);
  outcomes->add({next_frame, perf::SourceDisposition::CancelledRetry});
  CHECK(joined().at("coverage_complete") == false);
  outcomes->add({next_frame, perf::SourceDisposition::PendingReplaced});
  CHECK(joined().at("coverage_complete") == true);
  CHECK(joined().at("superseded") == 1);
  CHECK(joined().at("newer_unknown") == 0);
  outcomes->entries[1].disposition = perf::SourceDisposition::ResultPressure;
  CHECK(joined().at("coverage_complete") == false);
 } else
  CHECK(result.at("budget_pass") == false);
}
TEST_CASE("Live benchmark joins each provider and partitions every dispatch observation", "[workspace][audit][performance]") {
 namespace live = backend::media::live;
 namespace perf = live::performance;
 using Qualification = live::LiveQualification;
 auto gpu = std::make_unique<perf::GpuMeasurement::Window>();
 auto measured = std::make_unique<perf::AnalysisMeasurement::Window>();
 const perf::AnalysisMeasurement::Treatment treatment{.session = 7, .model = 5, .installation = 3, .count = 1};
 enum class Mode { Qualified, Mixed, Identity, Settled, InvalidIssue, DuplicateTicket, Unsupported, Failed, Overflow, Resources, Slower, Ordinary, Overlap, ThirdExecution };
 const auto mode = GENERATE(Mode::Qualified, Mode::Mixed, Mode::Identity, Mode::Settled, Mode::InvalidIssue, Mode::DuplicateTicket, Mode::Unsupported, Mode::Failed, Mode::Overflow, Mode::Resources,
  Mode::Slower, Mode::Ordinary, Mode::Overlap, Mode::ThirdExecution);
 for (std::uint64_t ordinal = 1; ordinal <= 3; ++ordinal) {
  const backend::media::capture::SourceArrival arrival{7, ordinal, 100 * ordinal, 100 * ordinal - 1};
  measured->observe(treatment, arrival, arrival.monotonic_ns + 20, arrival.monotonic_ns + 30, true);
  auto& frame = gpu->frames[gpu->count++];
  frame.provider = measured->providers[ordinal - 1];
  measured->arrivals.add(arrival);
  measured->ready.add({arrival, arrival.monotonic_ns - 2, arrival.monotonic_ns + 1, {arrival.session, ordinal}});
  measured->settled.add(frame.provider);
  frame.admission.observed = true;
  frame.admission.sample_requested = true;
  frame.admission.sample_ns = 10 * ordinal;
  frame.admission.result_ns = 20 * ordinal;
  frame.admission.arm_ns = 30 * ordinal;
  frame.admission.forward_ns = 40 * ordinal;
  frame.queue_ns = 50 * ordinal;
  frame.submit_ns = 60 * ordinal;
  frame.ready_to_dispatch_ns = 70 * ordinal;
  frame.elapsed_ns = frame.crop_ns[0] = 80 * ordinal;
  frame.crops = 1;
  frame.captured = mode != Mode::Ordinary;
  frame.settled = frame.captured ? ordinal : 0;
  const bool unsupported = mode == Mode::Unsupported || mode == Mode::Ordinary;
  frame.eligible = !unsupported && mode != Mode::Failed;
  frame.qualification = unsupported ? Qualification::Unsupported : mode == Mode::Failed ? Qualification::ParityFailure : mode == Mode::Slower ? Qualification::Slower : Qualification::Matched;
  frame.inputs[0] = 1024;
  if (mode == Mode::Overlap) frame.inputs[0] += 1024 * (ordinal % 2);
  if (mode == Mode::ThirdExecution) frame.inputs[0] *= ordinal;
  frame.input_bytes = 884736;
  if (frame.eligible && (mode != Mode::Mixed || ordinal == 1)) {
   frame.ticket = ordinal;
   frame.originated_at_source = true;
   frame.issued = ordinal;
  }
  gpu->decisions.add({frame.provider, 90 * ordinal});
 }
 if (mode == Mode::Overlap) {
  for (auto& frame : std::span(gpu->frames).first(gpu->count)) frame.queue_ns = 10;
  gpu->frames[0].provider.settled = 250;
  measured->providers[0] = gpu->frames[0].provider;
  measured->settled.entries[0] = gpu->frames[0].provider;
  gpu->decisions.entries[0].provider = gpu->frames[0].provider;
  std::swap(gpu->frames[0], gpu->frames[1]);
  std::swap(measured->providers[0], measured->providers[1]);
 }
 if (mode == Mode::Overflow) gpu->count = gpu->frames.size() + 1;
 if (mode == Mode::Identity) ++gpu->frames[1].provider.frame.arrival.ingress_ns;
 if (mode == Mode::Settled) ++gpu->frames[1].provider.settled;
 if (mode == Mode::InvalidIssue) ++gpu->frames[1].issued;
 if (mode == Mode::DuplicateTicket) gpu->frames[1].ticket = gpu->frames[0].ticket;
 if (mode == Mode::Resources) {
  auto& activity = gpu->frames[1].admission.activity;
  activity.count_registrations = 1;
  activity.input_allocations = 1;
  activity.graph_input_copy_bytes = 512;
  activity.selection_pools = 1;
 }
 const auto report = PerformanceAudit::report_gpu(*gpu, *measured);
 auto interval = std::make_unique<perf::LiveMeasurement::Window>();
 interval->begin_ns = 10;
 interval->end_ns = 1000;
 const auto source = PerformanceAudit::report_source_frames(*measured, *interval, gpu.get());
 CHECK(source.at("ready_before_prior_settlement") == (mode == Mode::Overlap ? 1 : 0));
 const auto& frame = source.at("frames").at(1);
 CHECK(frame.at("detector_end_ns") == 220);
 CHECK(frame.at("newer_at_detector") == 0);
 if (mode == Mode::Overflow || mode == Mode::Identity || mode == Mode::Settled) {
  CHECK(frame.at("detector_end_estimated").is_null());
  CHECK(frame.at("newer_at_detector_estimated").is_null());
 } else {
  CHECK(frame.at("detector_end_estimated") == bool(mode != Mode::Ordinary));
  CHECK(frame.at("newer_at_detector_estimated") == bool(mode != Mode::Ordinary));
 }
 if (mode == Mode::Qualified) {
  interval->end_ns = 310;
  const auto censored = PerformanceAudit::report_source_frames(*measured, *interval, gpu.get());
  const auto& last = censored.at("frames").back();
  CHECK(last.at("detector_end_estimated") == true);
  CHECK(last.at("newer_at_detector").is_null());
  CHECK(last.at("newer_at_detector_estimated").is_null());
  ++measured->providers[1].settled;
  const auto mismatched = PerformanceAudit::report_source_frames(*measured, *interval, gpu.get());
  CHECK(mismatched.at("frames").at(1).at("detector_end_estimated").is_null());
 }
 if (mode == Mode::Overflow) {
  CHECK(report.at("overflow") == true);
  CHECK(report.at("comparison_qualified") == false);
  return;
 }
 if (mode == Mode::Identity || mode == Mode::Settled || mode == Mode::InvalidIssue || mode == Mode::DuplicateTicket || mode == Mode::ThirdExecution) {
  CHECK(report.at("identity_match") == false);
  CHECK(report.at("comparison_qualified") == false);
  return;
 }
 REQUIRE(report.at("identity_match") == true);
 CHECK(report.at("executions").size() == (mode == Mode::Overlap ? 2U : 1U));
 if (mode == Mode::Overlap) CHECK(report.at("maximum_dispatched_in_flight") == 2);
 CHECK(report.at("metadata_bytes").at("per_source") == perf::GpuMeasurement::source_metadata_bytes);
 CHECK(report.at("metadata_bytes").at("per_ingress") == perf::GpuMeasurement::ingress_metadata_bytes);
 for (auto route : {"host", "device"}) {
  const auto& population = report.at(route);
  const auto& clocks = population.at("detector_endpoints");
  CHECK(clocks.at("unknown") == 0);
  CHECK(clocks.at(mode == Mode::Ordinary ? "direct" : "projected") == population.at("count"));
 }
 CHECK(report.at("placement").at("writable_bytes") == 0);
 if (mode == Mode::Mixed) {
  CHECK(report.at("mixed_dispatch") == true);
  CHECK(report.at("comparison_qualified") == false);
  for (auto key :
   {"host_dispatch", "gpu_visible_to_all_detections", "validated_arrival_to_issue", "decision_evaluation", "physical_detector_span", "result_reservation", "sample_credit_wait",
    "gpu_ready_to_dispatch", "dispatched_gpu_span"}) {
   CHECK(report.at("host").at(key).at("count") == 2);
   CHECK(report.at("device").at(key).at("count") == 1);
  }
  CHECK(report.at("host").at("gpu_visible_to_crop").front().at("maximum_observed_ns") == 240);
  CHECK(report.at("device").at("gpu_visible_to_crop").front().at("maximum_observed_ns") == 80);
 } else if (mode == Mode::Failed || mode == Mode::Unsupported || mode == Mode::Ordinary) {
  CHECK(report.at("comparison_qualified") == false);
  CHECK(report.at(mode == Mode::Failed ? "failed_parity" : "unsupported") == 3);
  CHECK(report.at("host").at("count") == 3);
  CHECK(report.at("device").at("count") == 0);
 } else if (mode == Mode::Resources) {
  const auto& activity = report.at("device").at("resources");
  CHECK(activity.at("input_allocations") == 1);
  CHECK(activity.at("input_binding_changes") == 0);
  CHECK(activity.at("count_registrations") == 1);
  CHECK(activity.at("graph_input_copy_bytes") == 512);
  CHECK(activity.at("selection_pools") == 1);
 } else {
  CHECK(report.at("comparison_qualified") == true);
  CHECK(report.at("device_issued") == 3);
  CHECK(report.at("slower") == static_cast<unsigned>(mode == Mode::Slower) * 3);
 }
}
TEST_CASE("Controlled products join exact operation windows and late physical restoration", "[workspace][audit][performance]") {
 namespace perf = backend::media::live::performance;
 using Window = perf::AnalysisMeasurement::Window;
 using enum frameworks::gpu::ImagePixelTransfer;
 auto w = std::make_unique<Window>();
 auto bounds = std::make_unique<perf::LiveMeasurement::Window>();
 bounds->begin_ns = 10;
 bounds->end_ns = 1000;
 const auto fault = std::string_view{GENERATE("none", "no edit", "no timing", "other source", "other publication", "no independent charge", "peer epoch", "peer span", "peer operation", "peer bytes")};
 const bool estimated = GENERATE(false, true);
 CAPTURE(fault, estimated);
 for (std::uint64_t i = 1; i <= 5; ++i) {
  if (fault == "no edit" && i == 3) break;
  const bool peer = i >= 4;
  const backend::media::capture::SourceArrival a{7, i, 100 * i, 100 * i - 1};
  w->arrivals.add(a);
  const auto stamp = 100 * i;
  const Window::Release capture{
   .arrival = a,
   .source_epoch = 1,
   .source_generation = i,
   .span = 48,
   .independent = i != 3 || fault != "no independent charge",
   .useful = 48,
   .padded = 11059200,
   .initialized = 48,
   .source_aliases = 2,
   .pool_resident = 110592000
  };
  frameworks::gpu::ImageReadReceipt receipt{
   .revision = i,
   .allocation = i,
   .output_bytes = 64,
   .sampled = i != 2,
   .edited = i != 1 && !peer,
   .composition_ns = stamp + 35,
   .device_incarnation = 1,
   .transfer = i,
   .sampled_epoch = peer && !(i == 4 && fault == "peer epoch") ? 2U : 1U,
   .sampled_generation = i == 3 ? 9U : i,
   .sampled_revision = i == 3 ? 1U : 0U,
   .publication = i,
   .sampled_slot = peer ? 2U : 0U,
   .sampled_offset = peer ? 32U : 0U,
   .sampled_span = i == 4 && fault == "peer span" ? 11059200U : 48U,
   .submission = true,
   .peer = peer
  };
  w->observe_read(capture, receipt, stamp + 40);
  receipt.submission = false;
  w->observe_read(capture, receipt, stamp + 65);
  CHECK(w->submissions.entries[i - 1].settled == stamp + 40);
  const auto& released = w->releases.entries[i - 1];
  CHECK(released.settled == stamp + 65);
  CHECK(released.edited == (i == 3));
  CHECK(released.composition == stamp + 35);
  CHECK(released.device == 1);
  w->physical.add({a, stamp + 30, i, 0, stamp + 55, i, estimated, 0, 8, 1, i == 3 && fault == "other publication" ? 9U : i});
  if (i == 2) w->operations.add({7, i, {i, stamp + 5, stamp + 25, 12, 112, 64, Output}});
  if (peer) w->operations.add({7, i, {i, stamp + 5, stamp + 25, 12, i == 4 ? (fault == "peer bytes" ? 49U : 48U) : 112U, 48, i == 4 && fault == "peer operation" ? InPlace : Output}});
  if (i == 3) {
   w->operations.add({7, i, {i, stamp + 5, stamp + 10, 3, 48, 48, Snapshot, 4096}});
   w->operations.add({7, i, {i, stamp + 11, stamp + 26, 9, 112, 48, InPlace, 4096}});
   w->operations.add({7, fault == "other source" ? 4U : i, {i, 1200, 1230, fault == "no timing" ? 0U : 13U, 48, 48, Restore, 4096}});
  }
 }
 const auto report = PerformanceAudit::report_source_frames(*w, *bounds, nullptr);
 const auto& evidence = report.at("treatment_evidence");
 CHECK(evidence.at("direct_sample") == "measured");
 CHECK(evidence.at("final_output") == "measured");
 CHECK((evidence.at("exclusive_edit") == "measured") == (fault == "none" || fault.starts_with("peer ")));
 CHECK((evidence.at("peer_output") == "measured") == (fault != "no edit"));
 for (const auto& operation : report.at("operation_evidence")) {
  CHECK(operation.at("display_clock") == (estimated ? "estimated" : "confirmed"));
  CHECK(operation.at("confirmed_ns").is_null() == estimated);
  CHECK(operation.at("estimated_ns").is_null() != estimated);
  if (operation.at("ordinal") == 4) CHECK(operation.at("complete") == !fault.starts_with("peer "));
 }
 if (estimated) {
  CHECK(report.at("distinct_confirmed_in_window") == 0);
  CHECK(report.at("confirmed_fps") == 0);
  CHECK(report.at("physical_routes").empty());
 }
 if (fault == "none") CHECK(report.at("operation_evidence").at(2).at("operations").back().at("end_ns") == 1230);
 if (fault == "peer epoch" || fault == "peer span") CHECK(report.at("stale").get<unsigned>() > 0);
 if (fault == "other publication") CHECK(report.at("unpaired_confirmations") > 0);
}
TEST_CASE("An armed USBFS observation follows ingress through the final reap after disarm", "[workspace][audit][performance]") {
 namespace perf = backend::media::live::performance;
 auto mapping = std::make_unique<perf::LiveMeasurement>();
 auto& window = mapping->windows.front();
 window.begin_ns = 100;
 window.end_ns = 200;
 window.instrumented = true;
 window.observe_route({.width = 4, .height = 2, .pixel_format = V4L2_PIX_FMT_BGR24, .pitch = 12, .numerator = 120, .denominator = 1, .camera = backend::media::capture::CaptureTransport::UsbDmaRows});
 mapping->published = 1;
 CHECK_FALSE(mapping->selected_window());
 mapping->selected = 1;
 REQUIRE(mapping->selected_window() == &window);
 CHECK_FALSE(mapping->at(90));
 CHECK(mapping->at(110) == &window);
 // A source validated inside but reaped before the window belongs to
 // the earlier population. A sampled request may drain after disarm.
 auto requests = std::make_unique<perf::UsbCaptureMeasurement::Window>();
 auto analysis = std::make_unique<perf::AnalysisMeasurement::Window>();
 backend::media::capture::UsbFrameObservation frame{
  .first_chunk_ns = 180, .first_write_ns = 190, .last_request_ns = 215, .ready_ns = 225, .dispatched_bytes = 24, .first_settled_ns = 195, .arrival = {42, 3, 220, 180}
 };
 REQUIRE(mapping->at(frame.arrival.ingress_ns) == &window);
 mapping->selected = 0;
 CHECK_FALSE(mapping->selected_window());
 CHECK_FALSE(mapping->at(frame.last_request_ns));
 REQUIRE(mapping->at(frame.arrival.ingress_ns) == &window);
 requests->record(frame, window.begin_ns);
 analysis->arrivals.add(frame.arrival);
 analysis->ready.add({frame.arrival, 0, 230, {42, 3}});
 const auto result = PerformanceAudit::report_usb(*requests, *analysis, window);
 CHECK(result.at("drain_tails") == 1);
 CHECK(result.at("request_timing_complete") == true);
 CHECK(result.at("last_participating_request_to_assembly").at("maximum_observed_ns") == 10);
}
TEST_CASE("Direct USB windows use the actual request clock and an independent exact source population", "[workspace][audit][performance]") {
 namespace perf = backend::media::live::performance;
 using Window = perf::AnalysisMeasurement::Window;
 using backend::media::capture::CaptureTransport;
 const auto transport = GENERATE(CaptureTransport::UsbVramDma, CaptureTransport::UsbDmaRows, CaptureTransport::UsbDmaChannels, CaptureTransport::UsbGdrRows);
 const bool vram = transport == CaptureTransport::UsbVramDma;
 auto window = std::make_unique<perf::LiveMeasurement::Window>();
 window->begin_ns = 50;
 window->end_ns = 1000;
 window->observe_route({.width = 1920, .height = 1080, .pixel_format = V4L2_PIX_FMT_BGR24, .pitch = 5764, .numerator = 120, .denominator = 1, .camera = transport});
 auto analysis = std::make_unique<Window>();
 auto usb = std::make_unique<perf::UsbCaptureMeasurement::Window>();
 const backend::media::capture::SourceArrival arrival{7, 1, 100, 90};
 analysis->arrivals.add(arrival);
 analysis->ready.add({arrival, 0, 108, {7, 1}});
 analysis->settled.add({{arrival, 3, 111}, 115});
 analysis->physical.add({arrival, 120, 42, 111, 135, 73, false, 3, 7, 1, 51});
 Window::Release read{.arrival = arrival, .revision = 42, .settled = 140, .allocation = 14, .model = 3, .composition = 125, .device = 2, .transfer = 7, .publication = 51};
 analysis->releases.add(read);
 read.settled = 129;
 analysis->submissions.add(read);
 const auto recording = backend::media::capture::UsbFrameObservation{
  .first_chunk_ns = 90,
  .first_write_ns = 95,
  .last_request_ns = 97,
  .ready_ns = vram ? 100U : 103U,
  .dispatched_bytes = 5764U * 1080,
  .first_settled_ns = 99,
  .arrival = arrival,
  .batches = vram ? 1U : 0U,
  .rounds = vram ? 1U : 0U
 };
 usb->record(recording, window->begin_ns);
 auto outcomes = std::make_unique<perf::SourceMeasurement::Window>();
 const auto requests = [&] { return PerformanceAudit::report_usb(*usb, *analysis, *window, outcomes.get()); };
 const auto joined = [&] {
  const auto evidence = requests();
  return PerformanceAudit::report_source_frames(*analysis, *window, nullptr, outcomes.get(), &evidence);
 };
 const auto valid = requests();
 REQUIRE(valid.at("request_timing_complete") == true);
 CHECK(valid.at("useful_pixel_bytes") == 6220800);
 CHECK(valid.at("row_padding_bytes") == 4320);
 CHECK(valid.at("first_wire_byte_ns").is_null());
 CHECK(valid.at("card_buffering_ns").is_null());
 CHECK(valid.at("ingress_clock") == (vram ? "first participating kernel request completion" : "first participating userspace usbfs reap"));
 CHECK(joined().at("frames").front().at("source_origin_ns").is_null());
 CHECK(joined().at("budget_pass") == true);
 CHECK(PerformanceAudit::report_source_frames(*analysis, *window, nullptr).at("coverage_complete") == false);
 auto& row = usb->clocks.front();
 SECTION("missing observation") {
  usb->clock_count = 0;
  usb->frames = 0;
 }
 SECTION("duplicate") { usb->record(recording, window->begin_ns); }
 SECTION("foreign session") { ++row.arrival.session; }
 SECTION("wrong ordinal") { ++row.arrival.ordinal; }
 SECTION("different ingress") { ++row.arrival.ingress_ns; }
 SECTION("different validation") { ++row.arrival.monotonic_ns; }
 SECTION("missing independent arrival") { analysis->arrivals.count = 0; }
 SECTION("missing readiness") { analysis->ready.count = 0; }
 SECTION("a complete VRAM image can be replaced in the filled slot before Live checkout") {
  auto next = recording;
  next.arrival = {7, 2, 200, 190};
  next.first_chunk_ns = 190;
  next.first_write_ns = 195;
  next.last_request_ns = 197;
  next.first_settled_ns = 199;
  next.ready_ns = 200;
  usb->record(next, window->begin_ns);
  analysis->arrivals.add(next.arrival);
  analysis->trailing.add({7, 3, 1010, 1001});
  ++window->counters[perf::CounterMetric::capture_drops_observed];
  CHECK_FALSE(requests().at("request_timing_complete").get<bool>());
  outcomes->add({next.arrival, perf::SourceDisposition::CaptureReplaced, 0, 3});
  if (vram) {
   const auto captured = requests();
   CHECK(captured.at("request_timing_complete") == true);
   CHECK(captured.at("matched_sources") == 2);
   CHECK(captured.at("replaced_before_live_checkout") == 1);
   const auto report = joined();
   CHECK(report.at("coverage_complete") == true);
   CHECK(report.at("input_drops") == 1);
   CHECK(report.at("frames").back().at("gpu_ready_ns").is_null());
   SECTION("the successor must be observed") { analysis->trailing.count = 0; }
   SECTION("the capture still needs a real completion") { usb->clocks[1].ready_ns = 0; }
   SECTION("a checked out image cannot be displaced") { analysis->ready.add({next.arrival, 0, 202, {7, 2}}); }
   SECTION("the prior identity must match") { ++outcomes->entries[0].arrival.ingress_ns; }
  }
 }
 SECTION("bad payload") { --row.dispatched_bytes; }
 SECTION("padding inconsistent") { --window->route.pitch; }
 SECTION("first request missing") { row.first_chunk_ns = 0; }
 SECTION("final request missing") { row.last_request_ns = 0; }
 SECTION("assembly missing") { row.ready_ns = 0; }
 SECTION("readiness before assembly") { analysis->ready.entries.front().gpu = 98; }
 SECTION("corruption") { row.corrupt = true; }
 SECTION("overflow") { usb->timing[perf::UsbDuration::reap].count = UINT32_MAX; }
 SECTION("V4L2 or desktop requires producer timestamps") {
  window->route.camera = GENERATE(CaptureTransport::V4l2, CaptureTransport::Auto);
  CHECK(PerformanceAudit::report_source_frames(*analysis, *window, nullptr).at("missing_source_origin") == 1);
 }
 SECTION("draining end of window remains joined") {
  window->end_ns = 99;
  analysis->trailing.add({7, 2, 200, 190});
  CHECK(requests().at("drain_tails") == 1);
  CHECK(requests().at("request_timing_complete") == true);
  CHECK(joined().at("coverage_complete") == true);
  return;
 }
 SECTION("elapsed display latency is reported independently of source lag") {
  window->end_ns = 2 * perf::capture_deadline_ns;
  analysis->physical.entries.front().stamp += perf::capture_deadline_ns;
  const auto result = joined();
  CHECK(result.at("coverage_complete") == true);
  CHECK(result.at("ten_newer_misses") == 0);
  CHECK(result.at("deadline_misses") == 1);
  CHECK(result.at("analyzed_deadline_misses") == 1);
  CHECK(result.at("budget_pass") == true);
  return;
 }
 CHECK(requests().at("request_timing_complete") == false);
 CHECK(joined().at("coverage_complete") == false);
}
TEST_CASE("Fixed capture intervals start between measured arrivals without changing their rate requirement", "[workspace][audit][performance]") {
 namespace perf = backend::media::live::performance;
 perf::AnalysisMeasurement::SourcePhase phase;
 constexpr std::uint64_t period = 8'333'333, duration = 5'000'000'000;
 for (std::uint64_t i = 0; i < 96; ++i) {
  // Startup stalls must age out before selecting a steady measurement window.
  const auto stamp = 1'000'000'000 + i * period + (i >= 2 ? 75'000'000 : 0);
  phase.observe({7, i + 1, stamp + 8'000'000, stamp});
 }
 const auto observed = phase.read();
 REQUIRE(observed.period == period);
 REQUIRE(observed.intervals == 64);
 const auto first = observed.stamp + 90 * period;
 const auto earliest = first + 30;
 const auto aligned = observed.align(earliest);
 REQUIRE(aligned >= earliest);
 REQUIRE(aligned - earliest < period);
 CHECK((aligned - observed.stamp) % period == period / 2);
 const auto population = [&](std::uint64_t start, std::uint64_t cadence, bool missing) {
  unsigned count{};
  for (std::uint64_t i = 0; i < 602; ++i) {
   const auto stamp = first + i * cadence + (i == 600 ? 500'000 : 0);
   if (stamp >= start && stamp < start + duration && !(missing && i == 300)) ++count;
  }
  return count;
 };
 constexpr auto required = perf::capture_target_fps * perf::capture_analysis_seconds;
 CHECK(population(earliest, period, false) == required - 1);
 CHECK(population(aligned, period, false) == required);
 CHECK(population(aligned, period, true) == required - 1);
 CHECK(population(aligned, period + 100'000, false) < required);
 CHECK(observed.align(observed.stamp - 1) == observed.stamp - 1);
 CHECK(observed.align(observed.stamp + 3'000'000'000) == observed.stamp + 3'000'000'000);
 phase.observe({8, 1, first + 8'000'000, first});
 CHECK(phase.read().intervals == 0);
 CHECK(phase.read().align(earliest) == earliest);
 phase.observe({8, 3, first + period + 8'000'000, first + period});
 CHECK(phase.read().intervals == 0);
}
TEST_CASE("Capture target requires matched rates and confirmed distinct frames in every analysis window", "[workspace][audit][performance]") {
 using Json = nlohmann::json;
 namespace perf = backend::media::live::performance;
 constexpr auto captured = perf::capture_target_fps * perf::capture_analysis_seconds;
 const Json outputs = Json::array({{{"current_mode", "width: 2560 px, height: 1440 px, refresh: 240.000 Hz"}}});
 const Json source{
  {"useful_completions", 250}, {"settled_in_window", 340}, {"unique_sources", captured}, {"unique_origin_stamps", captured}, {"distinct_confirmed_in_window", 290},
  {"distinct_confirmation_stamps", 290}, {"budget_pass", true}
 };
 const Json interval{
  {"capture_route", {{"known", true}, {"changed", false}, {"width", 1920}, {"height", 1080}, {"rate", {120, 1}}}}, {"stage", "analysis"},
  {"native_interval_ns", std::uint64_t{perf::capture_analysis_seconds} * 1'000'000'000}, {"browser", {{"interval_overflow", false}, {"product", {{"display_clock", "confirmed"}}}}},
  {"display_evidence", {{"coverage_complete", true}}}, {"native", {{"analysis", {{"source_to_display", source}}}}}
 };
 auto windows = Json::array({interval, interval, interval});
 const auto result = [&] { return PerformanceAudit::capture_targets(windows, {120, 1}, outputs); };
 CHECK(result().at("met") == true);
 CHECK(PerformanceAudit::capture_targets(windows, {60000, 1001}, outputs).at("source_rate_supported") == false);
 CHECK(PerformanceAudit::capture_targets(windows, {240, 1}, Json::array()).at("display_rate_supported").is_null());
 CHECK(PerformanceAudit::capture_targets(windows, {120, 1}, Json::array({{{"current_mode", "refresh: 60.000 Hz"}}})).at("met") == true);
 SECTION("estimated receipts remain exclusive to the private virtual output") {
  const auto weston = Json::array({{{"name", "headless"}, {"current_mode", "refresh: 60.000 Hz"}}});
  const auto observe = [&] { return PerformanceAudit::capture_targets(windows, {120, 1}, weston, "wayland-mmltk"); };
  for (auto& row : windows) {
   auto& frames = row["native"]["analysis"]["source_to_display"];
   frames["distinct_confirmed_in_window"] = frames["distinct_confirmation_stamps"] = frames["useful_completions"] = 0;
   frames["budget_pass"] = false;
   frames["estimated_budget_pass"] = false;
   frames["headless_read_budget_pass"] = true;
   row["browser"]["product"]["display_clock"] = "estimated";
   row["display_evidence"].update({{"clock", "estimated"}, {"observed", true}});
  }
  CHECK(observe().at("headless_observed") == true);
  CHECK(observe().at("met") == false);
  CHECK(PerformanceAudit::capture_targets(windows, {120, 1}, weston, "wayland-0").at("headless_observed") == false);
  CHECK(PerformanceAudit::capture_targets(windows, {120, 1}, outputs, "wayland-mmltk").at("headless_observed") == false);
  SECTION("missing observations") { windows[1]["display_evidence"]["observed"] = false; }
  SECTION("mixed feedback") { windows[0]["browser"]["product"]["display_clock"] = "confirmed"; }
  SECTION("failed read deadline") { windows[2]["native"]["analysis"]["source_to_display"]["headless_read_budget_pass"] = false; }
  SECTION("source cadence") { windows[0]["native"]["analysis"]["source_to_display"]["unique_sources"] = captured - 1; }
  CHECK(observe().at("headless_observed") == false);
  return;
 }
 SECTION("Direct USB counts only joined source arrivals") {
  for (auto& row : windows) {
   row["capture_route"]["camera"] = "UsbVramDma";
   row["native"]["analysis"]["source_to_display"]["unique_origin_stamps"] = 0;
   row["native"]["usb"] = {{"drops", 0}, {"corrupt", 0}, {"uvc_device_clock", {{"overflow", false}}}, {"request_timing_complete", true}, {"matched_sources", captured}, {"frames", captured}};
  }
  CHECK(result().at("met") == true);
  windows[1]["native"]["usb"]["matched_sources"] = captured - 1;
 }
 SECTION("different negotiated window") { windows[1]["capture_route"]["rate"] = {240, 1}; }
 SECTION("capture below cadence") { windows[1]["native"]["analysis"]["source_to_display"]["unique_sources"] = captured - 1; }
 SECTION("unconfirmed analysis") { windows[1]["native"]["analysis"]["source_to_display"]["useful_completions"] = 0; }
 SECTION("missing source stamp") { windows[1]["native"]["analysis"]["source_to_display"]["unique_origin_stamps"] = captured - 1; }
 SECTION("no presentation stamp") { windows[2]["native"]["analysis"]["source_to_display"]["distinct_confirmation_stamps"] = 0; }
 SECTION("lost observations") { windows[1]["native"]["analysis"] = nullptr; }
 SECTION("incomplete window") { windows.erase(windows.begin()); }
 SECTION("estimated feedback") { windows[0]["browser"]["product"]["display_clock"] = "estimated"; }
 SECTION("missing or late frame") { windows[0]["native"]["analysis"]["source_to_display"]["budget_pass"] = false; }
 SECTION("browser overflow") { windows[2]["browser"]["interval_overflow"] = true; }
 CHECK(result().at("met") == false);
}
TEST_CASE("Packaged crop admission resolves exact field values against the observed source and drawn selection", "[workspace][audit][performance]") {
 const auto screen = PerformanceAudit::source_extent("Screen · 1025 × 769", true);
 REQUIRE(screen == nlohmann::json::array({1025, 769}));
 CHECK(PerformanceAudit::source_extent("Capture resolution · 1920 × 1080", false) == nlohmann::json::array({1920, 1080}));
 CHECK(PerformanceAudit::source_extent("Screen · 1025 × 769", false).is_null());
 CHECK(PerformanceAudit::source_extent("Capture resolution · native default", false).is_null());
 nlohmann::json editor{
  {"source_extent", screen}, {"fields", {{"width", "640"}, {"height", "640"}, {"x", "0"}, {"y", "0"}}}, {"regions", {"live.crop.select.0"}}, {"image_bounds", {10, 20, 512.5, 384.5}},
  {"selection_bounds", {106, 52, 320, 320}}
 };
 REQUIRE(PerformanceAudit::observed_crop(editor) == nlohmann::json::array({192, 64, 640, 640}));
 SECTION("signed offsets") {
  editor["fields"]["x"] = "-13";
  editor["fields"]["y"] = "11";
  editor["selection_bounds"] = {99.5, 57.5, 320, 320};
  CHECK(PerformanceAudit::observed_crop(editor) == nlohmann::json::array({179, 75, 640, 640}));
  return;
 }
 SECTION("indexed crop with an exact ordered inventory") {
  editor["selected_region"] = 2;
  editor["regions"] = {"live.crop.select.0", "live.crop.select.1", "live.crop.select.2"};
  REQUIRE(PerformanceAudit::observed_crop(editor) == nlohmann::json::array({192, 64, 640, 640}));
  editor["regions"][1] = "live.crop.select.2";
  CHECK(PerformanceAudit::observed_crop(editor).is_null());
  return;
 }
 SECTION("unobserved extent") { editor["source_extent"] = nullptr; }
 SECTION("wrong extent") { editor["source_extent"] = {1920, 1080}; }
 SECTION("another configured region") { editor["regions"].push_back("live.crop.select.1"); }
 SECTION("unread clipboard") { editor["fields"].erase("x"); }
 SECTION("out of bounds") { editor["fields"]["y"] = "-65"; }
 SECTION("mismatched drawn selection") { editor["selection_bounds"][0] = 108; }
 SECTION("missing drawn image") { editor["image_bounds"] = nullptr; }
 CHECK(PerformanceAudit::observed_crop(editor).is_null());
}
TEST_CASE("Quiet packaged analysis pairs advancing canvas submissions with independent analyzed controls", "[workspace][audit][performance]") {
 const nlohmann::json mark = {0x80000000U, 1U, 1U, 23U, 0x80000000U, UINT32_MAX, 0U, 99U, 1U};
 const nlohmann::json initial{
  {"model", "Model ready"}, {"running", true}, {"editing", false}, {"processing", true}, {"hold_drawn_enabled", true}, {"submissions", {{"first", mark}, {"last", mark}, {"capture_changed", false}}},
  {"source_extent", {1024, 768}}, {"initial_decision_fps", 24.0}, {"producer_ready_fps", 23.5}
 };
 auto next = initial;
 auto& latest = next["submissions"]["last"];
 latest.at(4) = 0x80000001U;
 latest.at(5) = 0U;
 CHECK(CanvasSubmission::from_words(latest).revision == 0x8000000100000000ULL);
 REQUIRE(PerformanceAudit::advancing_analysis(initial, next));
 SECTION("model ready while editing") {
  next["editing"] = true;
  next["processing"] = false;
 }
 SECTION("preview without analyzed pixels") { next["hold_drawn_enabled"] = false; }
 SECTION("missing producer telemetry") { next["producer_ready_fps"] = nullptr; }
 SECTION("missing detector telemetry") { next["initial_decision_fps"] = 0; }
 SECTION("capture replacement") { latest.at(3) = 24U; }
 SECTION("new peer reusing a session") { latest.at(1) = 2U; }
 SECTION("replacement between observed marks") { next["submissions"]["capture_changed"] = true; }
 SECTION("withdrawn capture") { next["running"] = false; }
 SECTION("another extent") { next["source_extent"] = {1920, 1080}; }
 SECTION("retained product") { latest = mark; }
 SECTION("missing submission") { latest = nullptr; }
 SECTION("invalid submission word") { latest.at(4) = -1; }
 SECTION("physical revision zero") { latest.at(4) = latest.at(5) = 0; }
 CHECK_FALSE(PerformanceAudit::advancing_analysis(initial, next));
}
TEST_CASE("Hold requires a selected analyzed result and the same submission around its layout", "[workspace][audit][performance]") {
 const auto [mark, capture] = SubmissionFixture{};
 nlohmann::json state{
  {"running", true}, {"processing", true}, {"held", true}, {"resume_enabled", true}, {"waiting_for_held_draw", false},
  {"submissions", {{"first", mark}, {"last", mark}, {"capture_changed", false}, {"revision_changed", false}, {"before_layout", 1}, {"after_layout", 1}}}
 };
 REQUIRE(PerformanceAudit::held_selection(state, capture));
 SECTION("held native selection still waiting for draw") { state["waiting_for_held_draw"] = true; }
 SECTION("following") { state["held"] = false; }
 SECTION("sample controls not available") { state["resume_enabled"] = false; }
 SECTION("frame changed") { state["submissions"]["last"][5] = 46; }
 SECTION("new capture") { state["submissions"]["capture_changed"] = true; }
 SECTION("missing redraw") { state["submissions"]["after_layout"] = 0; }
 CHECK_FALSE(PerformanceAudit::held_selection(state, capture));
}
TEST_CASE("Packaged workspace drawing follows the submitted pass attachment and held canvas mark", "[workspace][audit][performance]") {
 using Json = nlohmann::json;
 const Json mark = {0x80000001U, 1U, 0x80000002U, 2U, 0x80000003U, 3U, 0U, 15U, 1U};
 std::optional<CanvasSubmission> held = CanvasSubmission::from_words(mark);
 const Json target{{"texture", 7}, {"view", 9}, {"attachment", "color"}};
 const Json pass{{"label", "iced_wgpu render pass"}, {"canvas_target", target}, {"image_draws", 1}};
 Json frame{{"encoder", 1}, {"pass_records", Json::array({pass})}, {"submission", 4}, {"canvas_texture_at_submit", 7}, {"canvas_mark", mark}, {"start", 100.0}, {"encode_ms", 0.5}};
 frame["product"] = {
  {"kind", std::to_string(controller::presentation_source_session(controller::PresentationSourceKind::Live))}, {"run", std::to_string(held->session)}, {"source", std::to_string(held->revision)},
  {"publication", "15"}, {"sequence", "12"}, {"arena", std::string(32, '1')}, {"backing", std::string(32, '2')}, {"slot", 0U}
 };
 auto& drawn = frame.at("pass_records").front();
 Json expected = true;
 unsigned expected_draws = 1;
 const auto per_draw = [](Json& sample) {
  auto live = sample.at("product");
  live["control"] = "live.workspace";
  live["fd_verified"] = true;
  auto other = live;
  other["control"] = "explore.gallery.workspace";
  other["kind"] = std::to_string(controller::presentation_source_session(controller::PresentationSourceKind::Explore));
  other["publication"] = "300";
  other["run"] = other["sequence"] = "0";
  sample.erase("product");
  auto& passes = sample.at("pass_records");
  passes.at(0)["products"] = Json::array({live});
  auto next = passes.at(0);
  next["products"] = Json::array({other});
  passes.push_back(std::move(next));
 };
 Json extra_frames = Json::array();
 double scale = 1.0;
 SECTION("withheld draws require each peer interval, exact FD storage and an advancing capture") {
  const auto replacement = held->peer + 1U;
  Json proof{
   {"device_pixel_ratio", 1.0}, {"closed_at", 2.5}, {"restored_at", 4.5}, {"peer_history", {std::to_string(held->peer), "0", std::to_string(replacement)}}, {"withheld", 2U}, {"blocked_writes", 1U},
   {"bytes", 128U}, {"overflow", false}, {"frames", Json::array()}
  };
  for (unsigned index = 0U; index < 6U; ++index) {
   auto sample = frame;
   sample["submission"] = index + 1U;
   sample["submitted_at"] = index + 1.0;
   auto& words = sample["canvas_mark"];
   if (index == 2U || index == 3U)
    words[0] = words[1] = 0U;
   else if (index >= 4U)
    words[1] = 2U;
   words[5] = 3U + index;
   words[7] = index + 1U;
   sample["product"] = {
    {"kind", std::to_string(mmltk::controller::presentation_source_session(mmltk::controller::PresentationSourceKind::Live))}, {"run", std::to_string(held->session)},
    {"sequence", std::to_string(index + 10U)}, {"publication", std::to_string(index + 1U)}, {"source", std::to_string(held->revision + index)}, {"arena", "00000000000000000000000000000002"},
    {"backing", std::string(32, '2')}, {"slot", index % 2U}, {"fd_verified", true}
   };
   proof["frames"].push_back(std::move(sample));
  }
  const auto check_missing_withheld_draw = [&] {
   PerformanceAudit::finish_control_canvas(proof, *held);
   CHECK(proof.at("withheld_advances") == 0U);
   CHECK(proof.at("marks") == 5U);
  };
  const auto browser_reply = proof;
  PerformanceAudit::finish_control_canvas(proof, *held);
  CHECK(proof.at("control_progress_verified") == true);
  REQUIRE(proof.at("changed") == false);
  CHECK(proof.at("physical_slots") == 2U);
  CHECK(proof.at("reused_slot") == true);
  for (const char* stage : {"withheld_advances", "disconnected_advances", "reconnected_advances"}) CHECK(proof.at(stage) == 1U);
  SECTION("later unrelated canvas draws retain each exact marked Live product") {
   for (auto& sample : proof.at("frames")) per_draw(sample);
   PerformanceAudit::finish_control_canvas(proof, *held);
   CHECK(proof.at("changed") == false);
   CHECK(proof.at("marks") == 6U);
   for (const char* stage : {"withheld_advances", "disconnected_advances", "reconnected_advances"}) CHECK(proof.at(stage) == 1U);
   auto& sample = proof.at("frames").at(1);
   sample.at("pass_records").at(0)["canvas_target"] = nullptr;
   check_missing_withheld_draw();
   return;
  }
  SECTION("malformed private control intervals retain raw frame and peer evidence") {
   proof = browser_reply;
   SECTION("non-object browser return") { proof = Json::array({"control"}); }
   SECTION("inspector exception precedes missing interval fields") { proof = {{"instrumentation_error", "Observer setup failed"}, {"setup_stage", "hook"}}; }
   SECTION("missing counter") { proof.erase(GENERATE("withheld", "blocked_writes", "bytes")); }
   SECTION("counter requires an exact nonnegative JavaScript integer") {
    const auto field = GENERATE("withheld", "blocked_writes", "bytes");
    proof[field] = GENERATE(Json(true), Json(-1), Json(0.5), Json("1"), Json(1ULL << 53));
   }
   SECTION("overflow requires a boolean") { proof["overflow"] = 0; }
   SECTION("missing overflow") { proof.erase("overflow"); }
   SECTION("malformed clock boundary") { proof["restored_at"] = "unknown"; }
   SECTION("coercible clock boundary") { proof["closed_at"] = false; }
   SECTION("reversed clock boundaries") { proof["restored_at"] = 2.0; }
   SECTION("invalid scale") { proof["device_pixel_ratio"] = true; }
   SECTION("malformed peer identity") { proof["peer_history"][2] = 9U; }
   SECTION("duplicate serial for two different marked draws") { proof["frames"][4]["submission"] = 4U; }
   SECTION("reversed serials") { proof["frames"][4]["submission"] = 2U; }
   SECTION("unsubmitted mark") { proof["frames"][0]["submission"] = nullptr; }
   SECTION("regressing marked submit time") { proof["frames"][1]["submitted_at"] = 0.5; }
   SECTION("nonfinite marked submit time") { proof["frames"][1]["submitted_at"] = std::numeric_limits<double>::infinity(); }
   SECTION("malformed time on a marked offscreen draw") {
    proof["frames"][2]["pass_records"][0]["canvas_target"] = nullptr;
    proof["frames"][2]["submitted_at"] = true;
   }
   const auto original = proof;
   try {
    PerformanceAudit::finish_control_canvas(proof, *held);
    FAIL("Expected a typed interval inspection failure");
   } catch (const WorkloadIssue& issue) {
    REQUIRE(issue.kind == WorkloadIssueKind::inspection_failure);
    if (original.contains("instrumentation_error")) CHECK(issue.reason.find("Observer setup failed") != std::string::npos);
    CHECK(*issue.inspector == original);
    CHECK(proof == original);
   }
   return;
  }
  SECTION("a healthy interval with insufficient control or canvas progress remains reportable") {
   proof = browser_reply;
   SECTION("no observed progress") {
    proof["withheld"] = proof["blocked_writes"] = proof["bytes"] = 0U;
    proof["frames"] = Json::array();
   }
   SECTION("no blocked write") { proof["blocked_writes"] = 0U; }
   SECTION("no withheld message") { proof["withheld"] = proof["bytes"] = 0U; }
   SECTION("retention overflow") {
    proof["withheld"] = 513U;
    proof["overflow"] = true;
   }
   PerformanceAudit::finish_control_canvas(proof, *held);
   CHECK(proof.at("control_progress_verified") == false);
   CHECK(proof.at("changed") == false);
   CHECK(proof.contains("withheld_advances"));
   CHECK_FALSE(proof.contains("validated_usb_frames"));
   return;
  }
  SECTION("offscreen advancement cannot satisfy the pre-close window") {
   proof["frames"][1]["pass_records"][0]["canvas_target"] = nullptr;
   check_missing_withheld_draw();
   return;
  }
  SECTION("mismatched FD offer") { proof["frames"][2]["product"]["fd_verified"] = false; }
  SECTION("mismatched producer run") { proof["frames"][2]["product"]["run"] = "300"; }
  SECTION("capture sequence regresses") { proof["frames"][5]["product"]["sequence"] = "1"; }
  SECTION("old peer after recovery") { proof["frames"][5]["canvas_mark"][1] = 1U; }
  SECTION("unexpected replacement") { proof["peer_history"][2] = "77"; }
  SECTION("different physical publication") { proof["frames"][3]["canvas_mark"][7] = 123U; }
  SECTION("surface lifetime replaced") { proof["frames"][3]["canvas_mark"][8] = 2U; }
  SECTION("physical arena churn exceeds native capacity") {
   for (unsigned index = 0U; index < 6U; ++index) proof["frames"][index]["product"]["arena"] = std::string(31U, '1') + std::to_string(index);
  }
  PerformanceAudit::finish_control_canvas(proof, *held);
  CHECK(proof.at("changed") == true);
  return;
 }
 SECTION("held encoder timeout retains its inspector reply and healthy missing draws remain nullable") {
  Json no_draw{{"frames", Json::array()}, {"device_pixel_ratio", 1.0}};
  CHECK_FALSE(PerformanceAudit::inspector_failure(no_draw));
  PerformanceAudit::finish_workspace_encoder(no_draw, 1.0, held);
  CHECK(no_draw.at("all_canvas_draws_inline").is_null());
  Json timed_out = no_draw;
  timed_out["instrumentation_error"] = "Canvas redraw timed out";
  const auto issue = PerformanceAudit::inspector_failure(timed_out);
  REQUIRE(issue);
  CHECK(issue->kind == WorkloadIssueKind::inspection_failure);
  CHECK(issue->reason == "Canvas redraw timed out");
  CHECK(issue->report().at("inspector") == timed_out);
 }
 SECTION("malformed required or present observations retain the full unmodified reply") {
  Json raw{{"device_pixel_ratio", 1.0}, {"frames", Json::array({frame, frame})}};
  auto& bad = raw["frames"][1];
  SECTION("null reply") { raw = nullptr; }
  SECTION("null frames") { raw["frames"] = nullptr; }
  SECTION("null pass list") { bad["pass_records"] = nullptr; }
  SECTION("malformed attachment identity") { bad["pass_records"][0]["canvas_target"]["view"] = "9"; }
  SECTION("malformed submitted mark") { bad["canvas_mark"][4] = -1; }
  SECTION("short submitted mark") { bad["canvas_mark"] = {4, 5}; }
  SECTION("malformed submitted product") { bad["product"] = Json::array(); }
  SECTION("invalid capture storage") { bad["product"]["backing"] = std::string(32, 'q'); }
  SECTION("malformed capture run") { bad["product"]["run"] = "123x"; }
  SECTION("partial capture provenance") { bad["product"]["run"] = "0"; }
  SECTION("malformed sample slot") { bad["product"]["slot"] = "0"; }
  SECTION("unknown source kind") { bad["product"]["kind"] = "700"; }
  SECTION("draw product exceeds the physical count") {
   per_draw(bad);
   bad["pass_records"][0]["image_draws"] = 0;
  }
  SECTION("malformed offscreen product") {
   per_draw(bad);
   bad["pass_records"][0]["canvas_target"] = nullptr;
   bad["pass_records"][0]["products"][0]["slot"] = false;
  }
  SECTION("selected draw is missing") {
   per_draw(bad);
   bad["selected_draw"] = {0, 2};
  }
  SECTION("selected draw is offscreen") {
   per_draw(bad);
   bad["pass_records"][1]["canvas_target"] = nullptr;
   bad["selected_draw"] = {1, 0};
  }
  SECTION("invalid selected pass") {
   per_draw(bad);
   bad["selected_draw"] = {"0", 0};
  }
  SECTION("incomplete products in a multi-pass reply") {
   per_draw(bad);
   bad["pass_records"][1].erase("products");
  }
  SECTION("one of two draws in a single submitted pass has a product") {
   per_draw(bad);
   bad["pass_records"].erase(1);
   bad["pass_records"][0]["image_draws"] = 2U;
  }
  SECTION("an earlier empty inventory cannot shift later products to another pass") {
   per_draw(bad);
   bad["pass_records"][0]["products"] = Json::array();
  }
  SECTION("a later empty inventory cannot complete the submitted buffer") {
   per_draw(bad);
   bad["pass_records"][1]["products"] = Json::array();
  }
  SECTION("current target requires its attachment kind") {
   per_draw(bad);
   bad["pass_records"][1]["canvas_target"].erase("attachment");
  }
  SECTION("current target requires color or resolve") {
   per_draw(bad);
   bad["pass_records"][0]["canvas_target"]["attachment"] = "depth";
  }
  const auto original = raw;
  try {
   PerformanceAudit::finish_workspace_encoder(raw, 1.0, held);
   FAIL("Expected malformed inspector reply");
  } catch (const WorkloadIssue& issue) {
   CHECK(issue.kind == WorkloadIssueKind::inspection_failure);
   CHECK(issue.report().at("inspector") == original);
   CHECK(raw == original);
  }
  return;
 }
 SECTION("matching inline held submission") {}
 SECTION("historical singular evidence can omit the attachment kind") { drawn["canvas_target"].erase("attachment"); }
 SECTION("a physical inspector can observe draws without receiving any products for the buffer") {
  per_draw(frame);
  for (auto& pass_record : frame["pass_records"]) pass_record["products"] = Json::array();
  SECTION("no eligible post-submit callbacks") {}
  SECTION("encoder was never submitted") { frame["submission"] = frame["canvas_mark"] = nullptr; }
  expected_draws = 2;
  expected = nullptr;
 }
 SECTION("held product followed by another canvas draw") {
  per_draw(frame);
  expected_draws = 2;
  SECTION("own submitted attachment") {}
  SECTION("the held draw was offscreen") {
   frame["pass_records"][0]["canvas_target"] = nullptr;
   expected = nullptr;
  }
  SECTION("both draws shared a pass") {
   auto& passes = frame["pass_records"];
   passes[0]["products"].push_back(passes[1]["products"][0]);
   passes[0]["image_draws"] = 2;
   passes.erase(1);
  }
  SECTION("an empty dedicated canvas pass remains part of the whole buffer") {
   frame["pass_records"].push_back({{"label", "mmltk presentation pass"}, {"canvas_target", target}, {"image_draws", 0}, {"products", Json::array()}});
   expected = false;
  }
 }
 SECTION("singular historical product with two canvas draws is ambiguous") {
  drawn["image_draws"] = 2;
  expected_draws = 2;
  expected = nullptr;
 }
 SECTION("a single historical canvas draw remains attributable beside an offscreen pass") {
  frame["pass_records"].push_back({{"label", "mmltk presentation pass"}, {"canvas_target", nullptr}, {"image_draws", 1}});
  expected_draws = 2;
 }
 SECTION("the bounded collector's selected draw can differ from the Live mark") {
  per_draw(frame);
  frame["selected_draw"] = {1, 0};
  Json observation{{"device_pixel_ratio", scale}, {"frames", Json::array({frame})}};
  PerformanceAudit::finish_workspace_encoder(observation, scale, {});
  const auto& sample = observation.at("frames").front();
  CHECK(sample.at("canvas_product") == frame.at("pass_records")[1].at("products")[0]);
  CHECK(sample.at("canvas_image_draws") == 2U);
  CHECK(sample.at("passes") == 2U);
  return;
 }
 SECTION("older observer has no submitted product") {
  frame.erase("product");
  expected = nullptr;
 }
 SECTION("valid unrelated non-live canvas draw") {
  frame["product"]["kind"] = std::to_string(controller::presentation_source_session(controller::PresentationSourceKind::Explore));
  frame["product"]["run"] = frame["product"]["sequence"] = "0";
  expected = nullptr;
 }
 SECTION("Live crop preview has physical custody without capture timing provenance") {
  frame["product"]["run"] = frame["product"]["sequence"] = "0";
  frame["product"]["control"] = "live.crop.preview";
  frame["product"]["fd_verified"] = true;
  Json observation{{"device_pixel_ratio", scale}, {"frames", Json::array({frame})}};
  PerformanceAudit::finish_workspace_encoder(observation, scale, {});
  CHECK(observation.at("all_canvas_draws_inline") == true);
  // The same valid preview cannot satisfy an analyzed held-capture proof.
  expected = nullptr;
 }
 SECTION("drawn Live product mismatches its held mark") {
  frame["product"]["source"] = "3";
  expected = nullptr;
 }
 SECTION("a matching draw remains observable across another submitted revision") {
  auto other = frame;
  other["canvas_mark"][5] = 8U;
  extra_frames.push_back(other);
 }
 SECTION("a submitted buffer without encoding evidence remains an inspector failure") {
  frame["encode_ms"] = nullptr;
  Json incomplete{{"device_pixel_ratio", 1.0}, {"frames", Json::array({frame})}};
  try {
   PerformanceAudit::finish_workspace_encoder(incomplete, 1.0, held);
   FAIL("expected typed inspector failure");
  } catch (const WorkloadIssue& issue) {
   CHECK(issue.kind == WorkloadIssueKind::inspection_failure);
   CHECK(issue.inspector->at("frames")[0].at("pass_records") == frame.at("pass_records"));
  }
  return;
 }
 SECTION("resolve into the selected canvas") { drawn["canvas_target"]["attachment"] = "resolve"; }
 SECTION("older dedicated workspace pass") {
  drawn["label"] = "mmltk presentation pass";
  expected = false;
 }
 SECTION("separate canvas pass remains even with inline drawing") {
  frame["pass_records"].push_back({{"label", "mmltk presentation pass"}, {"canvas_target", target}, {"image_draws", 0}});
  expected = false;
 }
 SECTION("screenshot draws under the same label; another pass touches the canvas") {
  drawn["canvas_target"] = nullptr;
  frame["pass_records"].push_back({{"label", "iced_wgpu render pass"}, {"canvas_target", target}, {"image_draws", 0}});
  expected = nullptr;
 }
 SECTION("a separately submitted screenshot leaves the observed inline canvas route intact") {
  auto screenshot = frame;
  screenshot["encoder"] = 2;
  screenshot["submission"] = 5;
  screenshot["canvas_mark"] = nullptr;
  screenshot["pass_records"][0] = {{"label", "mmltk presentation pass"}, {"canvas_target", nullptr}, {"image_draws", 1}};
  extra_frames.push_back(screenshot);
 }
 SECTION("encoded canvas draw never submitted") {
  frame["submission"] = nullptr;
  expected = nullptr;
 }
 SECTION("target replaced before submission") {
  frame["canvas_texture_at_submit"] = 8;
  expected = nullptr;
 }
 SECTION("missing mark on the held submission") {
  frame["canvas_mark"] = nullptr;
  expected = nullptr;
 }
 SECTION("another peer, session or held revision with identical low words") {
  const auto high_word = GENERATE(0, 2, 4);
  frame["canvas_mark"][high_word] = 1U;
  expected = nullptr;
 }
 SECTION("fractional crop preview has no fixed held revision") {
  held.reset();
  scale = 1.5;
  auto advancing = frame;
  advancing["encoder"] = 2;
  advancing["submission"] = 5;
  advancing["canvas_mark"][4] = 0x80000004U;
  extra_frames.push_back(advancing);
 }
 Json observation{{"frames", Json::array({frame})}, {"device_pixel_ratio", scale}, {"gpu_frame_time_ms", nullptr}};
 for (const auto& extra : extra_frames) observation["frames"].push_back(extra);
 PerformanceAudit::finish_workspace_encoder(observation, scale, held);
 CHECK(observation.at("all_canvas_draws_inline") == expected);
 const auto& raw = observation.at("frames").front();
 CHECK(raw.at("pass_records") == frame.at("pass_records"));
 CHECK(raw.at("passes") == frame.at("pass_records").size());
 CHECK(raw.at("image_draws") == expected_draws);
 CHECK(raw.at("encode_ms") == 0.5);
 CHECK(raw.at("submission") == frame.at("submission"));
 CHECK(raw.at("canvas_mark") == frame.at("canvas_mark"));
 CHECK(observation.at("gpu_frame_time_ms").is_null());
}
TEST_CASE("Camera observations retain the negotiated USB backing and link speed", "[workspace][audit][performance]") {
 using backend::media::capture::CaptureTransport;
 const auto route = GENERATE(CaptureTransport::UsbDmaRows, CaptureTransport::UsbDmaChannels, CaptureTransport::UsbGdrRows, CaptureTransport::UsbVramDma);
 const bool registered = GENERATE(false, true);
 const double mbps = GENERATE(0.0, 10000.0);
 const backend::media::live::performance::UsbCaptureMeasurement::Mode mode{
  .transport = route,
  .width = 1920,
  .height = 1080,
  .stride = 5760,
  .fourcc = 1,
  .rate = {5000000, 20833},
  .speed = mbps,
  .request_bytes = 32768,
  .depth = 32,
  .persistent = true,
  .registered = registered,
  .active_hdmi = true,
  .input_timing = {.width = 1920, .height = 1080, .rate = {120000, 1001}}
 };
 nlohmann::json camera = {{"identity", "selected camera"}, {"active_input", nullptr}, {"input_timing_error", "V4L2 timing query unsupported"}};
 PerformanceAudit::observe_usb_mode(camera, mode);
 CHECK(camera.at("identity") == "selected camera");
 CHECK(camera.at("transport") == frameworks::reflection::enum_name(route));
 CHECK(camera.at("rate") == nlohmann::json::array({5000000, 20833}));
 CHECK(camera.at("request_bytes") == 32768);
 CHECK(camera.at("request_depth") == 32);
 CHECK(camera.at("persistent_dma") == true);
 CHECK(camera.at("cuda_registered") == registered);
 CHECK(camera.at("usb_mbps") == (mbps ? nlohmann::json(mbps) : nlohmann::json(nullptr)));
 if (route == CaptureTransport::UsbVramDma) {
  CHECK(camera.at("active_input") == true);
  CHECK(camera.at("input_timing").at("width") == 1920);
  CHECK(camera.at("input_timing").at("height") == 1080);
  CHECK(camera.at("input_timing").at("rate") == nlohmann::json::array({120000, 1001}));
  CHECK(camera.at("input_timing_error") == "V4L2 timing query unsupported");
  auto unknown = mode;
  unknown.active_hdmi = false;
  unknown.input_timing = {};
  PerformanceAudit::observe_usb_mode(camera, unknown);
  CHECK(camera.at("active_input").is_null());
  CHECK(camera.at("input_timing").is_null());
 }
}
TEST_CASE("USB measurement retains frame-specific raw clocks without assuming host correlation", "[workspace][audit][performance]") {
 namespace perf = backend::media::live::performance;
 auto window = std::make_unique<perf::UsbCaptureMeasurement::Window>();
 window->record({.first_chunk_ns = 10,
                 .last_request_ns = 15,
                 .ready_ns = 25,
                 .discarded = 2,
                 .device_pts = 0,
                 .device_scr = UINT32_MAX,
                 .device_sof = 33,
                 .arrival = {4, 8, 25, 10},
                 .queue_gap_ns = 9,
                 .reap_ns = 11,
                 .visibility_ns = 7,
                 .assembly_ns = 8,
                 .assembly_gpu_ns = 5,
                 .assembly_timed = true,
                 .batches = 3,
                 .rounds = 2,
                 .peak_queued = 4},
  1);
 window->record({.ready_ns = 33, .arrival = {4, 9, 33, 0}}, 1);
 CHECK(window->clock_count.load() == 2);
 const auto& first = window->clocks.front();
 CHECK(first.arrival.ordinal == 8);
 CHECK(first.pts_present);
 CHECK(first.pts == 0);
 CHECK(first.scr_present);
 CHECK(first.scr == UINT32_MAX);
 CHECK(first.sof == 33);
 CHECK(first.batches == 3);
 CHECK(first.rounds == 2);
 CHECK(first.peak_queued == 4);
 CHECK(window->timing[perf::UsbDuration::queue_empty_after_reap].ns.front() == 9);
 CHECK(window->timing[perf::UsbDuration::assembly_gpu].count.load() == 1);
 CHECK(window->timing[perf::UsbDuration::assembly_gpu].ns.front() == 5);
 CHECK(window->timing[perf::UsbDuration::assembly_wall].ns.front() == 8);
 CHECK(window->corrupt.load() == 2);
 CHECK_FALSE(window->clocks[1].pts_present);
 CHECK_FALSE(window->clocks[1].scr_present);
 CHECK(window->frames.load() == 2);
 CHECK(window->timing[perf::UsbDuration::final_request_to_ready].count.load() == 0);
}
TEST_CASE("Wayland camera selection follows the native transport declaration", "[workspace][audit][performance]") {
 using backend::media::capture::CaptureTransport;
 for (const auto entry : frameworks::reflection::enum_entries<CaptureTransport>()) {
  testsupport::ScopedEnvironmentVariable selected("MMLTK_CAPTURE_TRANSPORT", entry.name);
  CHECK(PerformanceAudit::direct_requested() == (entry.value != CaptureTransport::V4l2 && entry.value != CaptureTransport::Auto));
 }
 {
  testsupport::ScopedEnvironmentVariable ordinary("MMLTK_CAPTURE_TRANSPORT");
  CHECK_FALSE(PerformanceAudit::direct_requested());
 }
 testsupport::ScopedEnvironmentVariable unknown("MMLTK_CAPTURE_TRANSPORT", "UsbUnknown");
 CHECK_THROWS(PerformanceAudit::direct_requested());
}
TEST_CASE("Screen performance windows retain negotiated transport, pixel format, geometry and rational rate", "[workspace][audit][performance]") {
 using namespace backend::media::capture::test_support;
 using Json = nlohmann::json;
 const bool dma = GENERATE(false, true);
 const auto rate = GENERATE(backend::media::capture::SourceRate{60000, 1001}, backend::media::capture::SourceRate{120, 1});
 MonitorPattern request{.render_node = dma ? "/dev/dri/renderD128" : "", .rate = rate};
 constexpr std::uint64_t modifier = 0x300000000001abcULL;
 ScreenFixtureFormat format{request.layout().spa_format, request.width, request.height, dma ? std::optional{modifier} : std::nullopt, rate};
 ScreenFixtureObservations facts{.producer_streaming = true};
 facts.negotiation.finalize(format);
 CHECK(PerformanceAudit::screen_observation(facts).at("last_granted").is_null());
 CHECK(PerformanceAudit::screen_mode(facts).is_null());
 facts.negotiation.grant(dma ? 2 : 1);
 const auto admitted = facts.negotiation;
 const auto issue = [&] { return PerformanceAudit::screen_issue(request, facts, &admitted); };
 REQUIRE_FALSE(PerformanceAudit::screen_issue(request, facts, nullptr));
 REQUIRE_FALSE(issue());
 const auto mode = PerformanceAudit::screen_mode(facts);
 CHECK(mode.at("rate") == Json::array({rate.numerator, rate.denominator}));
 CHECK(mode.at("geometry") == Json::array({request.width, request.height}));
 CHECK(mode.at("spa_video_format") == format.spa_format);
 CHECK(mode.at("modifier") == (dma ? Json(modifier) : Json(nullptr)));
 CHECK(mode.at("transport") == (dma ? "dma-buf" : "shm"));
 CHECK(mode.at("planes") == (dma ? 2 : 1));
 SECTION("Only an implicit faster comparison may report an otherwise matching lower grant as unavailable") {
  request.rate = {240, 1};
  CHECK(PerformanceAudit::unsupported_faster_mode(request, facts, false, false) == dma);
  CHECK_FALSE(PerformanceAudit::unsupported_faster_mode(request, facts, true, false));
  CHECK_FALSE(PerformanceAudit::unsupported_faster_mode(request, facts, false, true));
  facts.producer_error = "source failed";
  CHECK_FALSE(PerformanceAudit::unsupported_faster_mode(request, facts, false, false));
  facts.producer_error.clear();
  request.rate = {120, 1};
  CHECK_FALSE(PerformanceAudit::unsupported_faster_mode(request, facts, false, false));
 }
 SECTION("equivalent requested rational is admitted") {
  request.rate = {rate.numerator * 2, rate.denominator * 2};
  CHECK_FALSE(PerformanceAudit::screen_issue(request, facts, nullptr));
 }
 SECTION("first format differs in channel order or fourth-channel meaning") {
  if (GENERATE(false, true))
   request.rgb = true;
  else
   request.fourth = FourthChannel::Alpha;
  const auto different = PerformanceAudit::screen_issue(request, facts, nullptr);
  REQUIRE(different);
  CHECK(different->kind == WorkloadIssueKind::mode_changed);
 }
 SECTION("fallback before DMA admission") {
  request.render_node = "/dev/dri/renderD128";
  format.modifier.reset();
  facts.negotiation.finalize(format);
  facts.negotiation.grant(1);
  const auto refusal = PerformanceAudit::screen_issue(request, facts, nullptr);
  REQUIRE(refusal);
  CHECK(refusal->kind == WorkloadIssueKind::admission_unavailable);
 }
 SECTION("an idle or withdrawn mode leaves terminal facts available") {
  if (GENERATE(false, true))
   facts.producer_streaming = false;
  else
   facts.negotiation.withdraw();
  REQUIRE(PerformanceAudit::screen_mode(facts).is_null());
  const auto raw = PerformanceAudit::screen_observation(facts);
  CHECK(raw.at("negotiated") == mode);
  CHECK(raw.at("format_current") == facts.negotiation.format_current);
  REQUIRE_FALSE(PerformanceAudit::screen_issue(request, facts, nullptr, false));
  const auto missing = PerformanceAudit::screen_issue(request, facts, nullptr);
  REQUIRE(missing);
  CHECK(missing->kind == WorkloadIssueKind::endpoint_missing);
  REQUIRE(issue());
  CHECK(issue()->kind == WorkloadIssueKind::endpoint_missing);
 }
 SECTION("a final callback needs a physical plane grant") {
  facts.negotiation.withdraw();
  facts.negotiation.finalize(format);
  const auto missing = PerformanceAudit::screen_issue(request, facts, nullptr);
  REQUIRE(missing);
  CHECK(missing->kind == WorkloadIssueKind::endpoint_missing);
  CHECK(PerformanceAudit::screen_mode(facts).is_null());
  const auto raw = PerformanceAudit::screen_observation(facts);
  CHECK(raw.at("negotiated").at("planes") == 0);
  CHECK(raw.at("last_granted") == mode);
  facts.negotiation.grant(admitted.last_granted->planes);
  REQUIRE(issue());
  CHECK(issue()->kind == WorkloadIssueKind::mode_changed);
 }
 SECTION("sticky producer failure survives missing or apparently healthy mode facts") {
  if (GENERATE(false, true)) facts.negotiation.withdraw();
  facts.producer_error = "PipeWire monitor failed to publish buffer";
  const auto active = issue();
  const auto idle = PerformanceAudit::screen_issue(request, facts, nullptr, false);
  REQUIRE(active);
  REQUIRE(idle);
  const auto raw = PerformanceAudit::screen_observation(facts);
  facts.producer_error.clear();
  CHECK(active->kind == WorkloadIssueKind::capture_loss);
  CHECK(idle->kind == WorkloadIssueKind::capture_loss);
  CHECK(active->reason == "PipeWire monitor failed to publish buffer");
  CHECK(idle->reason == active->reason);
  CHECK(raw.at("producer_error") == active->reason);
  CHECK(raw.at("streaming") == facts.producer_streaming);
  CHECK(raw.at("negotiated") == mode);
 }
 SECTION("an allocation failure retains the ungranted final SPA fields after withdrawal") {
  ++format.width;
  facts.negotiation.finalize(format);
  facts.producer_error = "negotiated plane count does not match allocation";
  facts.negotiation.withdraw();
  const auto failure = PerformanceAudit::screen_issue(request, facts, GENERATE(false, true) ? &admitted : nullptr);
  REQUIRE(failure);
  CHECK(failure->kind == WorkloadIssueKind::capture_loss);
  CHECK(failure->reason == facts.producer_error);
  const auto raw = PerformanceAudit::screen_observation(facts);
  CHECK(PerformanceAudit::screen_mode(facts).is_null());
  CHECK(raw.at("producer_error") == failure->reason);
  CHECK(raw.at("format_current") == false);
  CHECK(raw.at("negotiated").at("geometry") == Json::array({format.width, format.height}));
  CHECK(raw.at("negotiated").at("planes") == 0);
  CHECK(raw.at("last_granted") == mode);
 }
 SECTION("every physical field participates in the boundary comparison") {
  auto& changed = *facts.negotiation.last_format;
  switch (GENERATE(0, 1, 2, 3, 4, 5, 6)) {
   case 0: ++changed.format.width; break;
   case 1: ++changed.format.height; break;
   case 2: ++changed.format.spa_format; break;
   case 3: ++changed.format.rate.numerator; break;
   case 4: ++changed.planes; break;
   case 5: changed.format.modifier = dma ? std::nullopt : std::optional{modifier}; break;
   case 6: changed.format.modifier = modifier + 1; break;
  }
  REQUIRE(issue());
  CHECK(issue()->kind == WorkloadIssueKind::mode_changed);
 }
}
TEST_CASE("Measured workload observations distinguish missing progress from capture loss and inspection failure", "[workspace][audit][performance]") {
 const auto active_stage = GENERATE(WorkloadStage::Analysis, WorkloadStage::Preview);
 const auto [mark, capture] = SubmissionFixture{};
 nlohmann::json browser{
  {"workspace_marks", 2}, {"first_workspace_mark", mark}, {"last_workspace_mark", mark}, {"capture_session_changed", false}, {"marks_before_window_start", 1}, {"marks_after_window_end", 1},
  {"active_workspace_advances", 0}
 };
 for (const auto stage : {WorkloadStage::Static, WorkloadStage::AnalysisControl, WorkloadStage::Held, WorkloadStage::Stopped, WorkloadStage::StoppedWithMeter})
  CHECK_FALSE(PerformanceAudit::window_issue(stage, browser, capture));
 const auto issue = [&](WorkloadIssueKind category) {
  const auto result = PerformanceAudit::window_issue(active_stage, browser, capture);
  REQUIRE(result);
  CHECK(result->kind == category);
 };
 SECTION("persisted stage selection and issue classifications are stable") {
  struct StageCase {
   WorkloadStage stage;
   const char* name;
   bool active, advancing, instrumented, reported;
  };
  for (const auto& entry :
   {StageCase{WorkloadStage::Static, "static", false, false, true, true}, StageCase{WorkloadStage::Preview, "preview", true, true, true, true},
    StageCase{WorkloadStage::RetainedReader, "retained-reader", true, true, true, true}, StageCase{WorkloadStage::AnalysisControl, "analysis-control", true, false, false, true},
    StageCase{WorkloadStage::Analysis, "analysis", true, true, true, true}, StageCase{WorkloadStage::WithheldControl, "withheld-control", false, false, true, false},
    StageCase{WorkloadStage::Held, "held", true, false, true, true}, StageCase{WorkloadStage::Stopped, "stopped", false, false, true, true},
    StageCase{WorkloadStage::StoppedWithMeter, "stopped-with-meter", false, false, true, true}}) {
   CAPTURE(entry.name);
   const auto required = requirements(entry.stage);
   CHECK(parse_workload_stage(entry.name) == entry.stage);
   CHECK(std::string_view(required.name) == entry.name);
   CHECK(required.active_capture() == entry.active);
   CHECK(required.advancing_product() == entry.advancing);
   CHECK(required.instrumented() == entry.instrumented);
   CHECK(required.reported() == entry.reported);
  }
  CHECK_FALSE(parse_workload_stage("analysis_control"));
  struct OutcomeCase {
   const char* issue;
   const char* outcome;
   unsigned priority;
   int status;
  };
  for (const auto& entry :
   {OutcomeCase{"endpoint_missing", "unavailable", 0, 2}, OutcomeCase{"admission_unavailable", "unavailable", 1, 2}, OutcomeCase{"geometry_unverified", "ineligible", 1, 3},
    OutcomeCase{"mode_changed", "ineligible", 1, 3}, OutcomeCase{"inspection_failure", "failed", 2, 1}, OutcomeCase{"model_failure", "failed", 3, 1}, OutcomeCase{"capture_loss", "failed", 3, 1},
    OutcomeCase{"restoration_failure", "failed", 4, 1}}) {
   CAPTURE(entry.issue);
   const auto kind = frameworks::reflection::try_enum_from_name<WorkloadIssueKind>(entry.issue);
   REQUIRE(kind);
   CHECK(WorkloadIssue{*kind, "cause"}.report().at("workload_issue") == entry.issue);
   const auto category = classification(*kind);
   CHECK(category.priority == entry.priority);
   CHECK(frameworks::reflection::enum_name(category.outcome) == entry.outcome);
   CHECK(static_cast<int>(category.outcome) == entry.status);
  }
 }
 SECTION("retained product while analyzing") { issue(WorkloadIssueKind::endpoint_missing); }
 SECTION("missing submission boundary") {
  browser["marks_after_window_end"] = 0;
  issue(WorkloadIssueKind::endpoint_missing);
 }
 SECTION("no marks") {
  browser["marks_before_window_start"] = 0;
  browser["first_workspace_mark"] = browser["last_workspace_mark"] = nullptr;
  issue(WorkloadIssueKind::endpoint_missing);
 }
 SECTION("capture replacement") {
  browser["last_workspace_mark"][3] = 24;
  issue(WorkloadIssueKind::capture_loss);
 }
 SECTION("replaced capture remains observable in an incomplete browser interval") {
  browser["instrumentation_error"] = "hook failed after replacement";
  browser["last_workspace_mark"][3] = 99;
  browser.erase("marks_after_window_end");
  issue(WorkloadIssueKind::capture_loss);
 }
 SECTION("replacement and return to the first capture precede an inspector error") {
  browser["capture_session_changed"] = true;
  browser["instrumentation_error"] = "last layout timed out";
  REQUIRE(browser.at("first_workspace_mark") == browser.at("last_workspace_mark"));
  issue(WorkloadIssueKind::capture_loss);
  CHECK(PerformanceAudit::inspector_failure(browser)->report().at("inspector") == browser);
 }
 SECTION("malformed timing data stays attached to its workload and yields to observed Live failure") {
  using Json = nlohmann::json;
  const auto bad = GENERATE("bogus FPS", "4 bananas");
  Json tree{
   {"truncated", false}, {"nodes", Json::array(
                                    {{{"id", "live.card.ttd"}, {"kind", "container"}, {"parent", nullptr}}, {{"id", "label"}, {"kind", "text"}, {"text", "Producer ready"}, {"parent", 0}},
                                     {{"id", "value"}, {"kind", "text"}, {"text", bad}, {"parent", 0}}, {{"id", "status"}, {"kind", "text"}, {"text", "Model ready"}, {"parent", nullptr}}})}
  };
  Json state;
  const auto malformed = PerformanceAudit::observe_layout(tree, true, true, true, state);
  REQUIRE(malformed);
  CHECK(malformed->kind == WorkloadIssueKind::inspection_failure);
  CHECK(malformed->report().at("inspector") == tree);
  CHECK(malformed->reason.find("Producer ready") != std::string::npos);
  const auto missing = PerformanceAudit::observe_layout(nullptr, true, false, true, state);
  check_preferred_issue(malformed, missing);
  try {
   PerformanceAudit::timing_card(tree);
   FAIL("bad timing card was accepted at a scheduled boundary");
  } catch (const WorkloadIssue& scheduled) { CHECK(scheduled.report() == malformed->report()); }
  tree.at("nodes").back()["text"] = "Model failed";
  CHECK(PerformanceAudit::observe_layout(tree, true, true, true, state)->kind == WorkloadIssueKind::model_failure);
  tree.at("nodes").back()["text"] = "Stopping Live…";
  CHECK(PerformanceAudit::observe_layout(tree, true, true, true, state)->kind == WorkloadIssueKind::capture_loss);
  const auto malformed_page = PerformanceAudit::window_issue(active_stage, Json::object(), capture);
  CHECK(WorkloadIssue::prefer(missing, malformed_page)->report() == malformed_page->report());
 }
 SECTION("instrumentation error") {
  browser["instrumentation_error"] = "missing hook";
  issue(WorkloadIssueKind::inspection_failure);
 }
 SECTION("a disputed active source preserves the independently observed failure") {
  using namespace backend::media::capture::test_support;
  MonitorPattern request{.render_node = "/dev/dri/renderD128"};
  ScreenFixtureObservations producer{.producer_streaming = true};
  producer.negotiation.finalize({request.layout().spa_format, request.width, request.height, std::nullopt, request.rate});
  producer.negotiation.grant(1);
  const auto refusal = PerformanceAudit::screen_issue(request, producer, nullptr);
  REQUIRE(refusal);
  REQUIRE(refusal->kind == WorkloadIssueKind::admission_unavailable);
  producer.producer_streaming = false;
  const auto missing = PerformanceAudit::screen_issue(request, producer, nullptr);
  REQUIRE(missing);
  const auto limits = WorkloadIssue::prefer(missing, refusal);
  const bool active = requirements(active_stage).active_capture();
  REQUIRE(active);
  REQUIRE_FALSE(requirements(WorkloadStage::Static).active_capture());
  REQUIRE_FALSE(requirements(WorkloadStage::Stopped).active_capture());
  nlohmann::json live{{"truncated", false}, {"model", "Model ready"}, {"stopped", true}};
  CHECK_FALSE(PerformanceAudit::live_issue(live, false));
  const auto terminal = PerformanceAudit::live_issue(live, active);
  const auto stopped = WorkloadIssue::prefer(limits, terminal);
  REQUIRE(stopped);
  CHECK(stopped->kind == WorkloadIssueKind::capture_loss);
  CHECK(stopped->reason == "Live capture stopped during the active workload");
  live["model"] = "Model failed";
  const auto model = WorkloadIssue::prefer(limits, PerformanceAudit::live_issue(live, active));
  REQUIRE(model);
  CHECK(model->kind == WorkloadIssueKind::model_failure);
  CHECK(model->reason == "Live model preparation failed");
  browser["instrumentation_error"] = "workspace hook failed";
  const auto inspection = WorkloadIssue::prefer(PerformanceAudit::window_issue(active_stage, browser, capture), limits);
  REQUIRE(inspection);
  CHECK(inspection->kind == WorkloadIssueKind::inspection_failure);
  CHECK(inspection->reason == "workspace hook failed");
  const auto failed_exit = WorkloadIssue::prefer(limits, PerformanceAudit::process_issue(17 << 8, false));
  REQUIRE(failed_exit);
  CHECK(failed_exit->kind == WorkloadIssueKind::capture_loss);
  CHECK(failed_exit->reason == "Packaged browser host terminated with exit status 17");
  const auto signaled = PerformanceAudit::process_issue(9, true);
  REQUIRE(signaled);
  CHECK(signaled->reason == "Packaged browser host terminated with signal 9");
  CHECK(PerformanceAudit::process_issue(0, false));
  CHECK_FALSE(PerformanceAudit::process_issue(0, true));
  const auto restored = WorkloadIssue::prefer(signaled, WorkloadIssue{WorkloadIssueKind::restoration_failure, "video driver unavailable"});
  REQUIRE(restored);
  CHECK(restored->kind == WorkloadIssueKind::restoration_failure);
 }
 SECTION("concrete inspector failures survive both layout reductions and competing observations") {
  const nlohmann::json failure{{"instrumentation_error", "inspector could not start"}, {"command_status", 127}, {"setup_stage", "exec"}, {"setup_errno", 2}, {"output", "inspector binary missing"}};
  nlohmann::json state;
  for (const bool include_rates : {false, true}) {
   const auto layout = PerformanceAudit::observe_layout(failure, false, include_rates, true, state);
   REQUIRE(layout);
   CHECK(state.is_null());
   CHECK(layout->report().at("inspector") == failure);
   CHECK(layout->reason.find("inspector could not start") != std::string::npos);
   CHECK(layout->reason.find("inspector binary missing") != std::string::npos);
   const auto generic = PerformanceAudit::observe_layout(nullptr, true, include_rates, true, state);
   REQUIRE(generic);
   check_preferred_issue(layout, generic);
   const auto malformed = PerformanceAudit::observe_layout({{"nodes", {nlohmann::json::object()}}}, true, include_rates, true, state);
   REQUIRE(malformed);
   CHECK(WorkloadIssue::prefer(malformed, layout)->report() == layout->report());
   const auto scheduled = PerformanceAudit::window_issue(active_stage, {{"instrumentation_error", "window hook failed"}}, capture);
   REQUIRE(scheduled);
   CHECK(WorkloadIssue::prefer(scheduled, layout)->reason == "window hook failed");
   CHECK(WorkloadIssue::prefer(layout, scheduled)->report() == layout->report());
   CHECK(WorkloadIssue::prefer(layout, PerformanceAudit::process_issue(17 << 8, false))->kind == WorkloadIssueKind::capture_loss);
   auto partial = failure;
   partial["truncated"] = true;
   partial["nodes"] = nlohmann::json::array({{{"id", "model.status"}, {"kind", "text"}, {"text", "Model failed"}}});
   const auto model = PerformanceAudit::observe_layout(partial, true, include_rates, true, state);
   REQUIRE(model);
   CHECK(model->kind == WorkloadIssueKind::model_failure);
   CHECK(state.at("model") == "Model failed");
   const auto process = PerformanceAudit::process_issue(17 << 8, false);
   CHECK(WorkloadIssue::prefer(model, process)->kind == WorkloadIssueKind::model_failure);
   CHECK(WorkloadIssue::prefer(process, model)->kind == WorkloadIssueKind::capture_loss);
  }
 }
 SECTION("missing inspector endpoints retain operational failure precedence") {
  nlohmann::json observation{{"instrumentation_unavailable", "Packaged inspector has no workspace observation endpoint"}};
  const auto missing = PerformanceAudit::inspector_failure(observation);
  REQUIRE(missing);
  CHECK(missing->kind == WorkloadIssueKind::endpoint_missing);
  CHECK(missing->report().at("inspector") == observation);
  CHECK(PerformanceAudit::window_issue(active_stage, observation, capture)->kind == WorkloadIssueKind::endpoint_missing);
  CHECK(WorkloadIssue::prefer(missing, PerformanceAudit::process_issue(17 << 8, false))->kind == WorkloadIssueKind::capture_loss);
  observation["instrumentation_error"] = "workspace hook failed";
  const auto failed = PerformanceAudit::inspector_failure(observation);
  REQUIRE(failed);
  CHECK(failed->kind == WorkloadIssueKind::inspection_failure);
  CHECK(failed->reason == "workspace hook failed");
  CHECK(WorkloadIssue::prefer(failed, missing)->report() == failed->report());
  CHECK(WorkloadIssue::prefer(missing, failed)->report() == failed->report());
  observation.erase("instrumentation_error");
  observation["instrumentation_unavailable"] = nullptr;
  CHECK(PerformanceAudit::inspector_failure(observation)->kind == WorkloadIssueKind::inspection_failure);
 }
 SECTION("observed progress") {
  browser["active_workspace_advances"] = 1;
  browser["last_workspace_mark"][5] = 46;
  CHECK_FALSE(PerformanceAudit::window_issue(active_stage, browser, capture));
 }
}
TEST_CASE("First visible source timing and analyzed feedback require the interval clock quality", "[workspace][audit][performance]") {
 const bool estimated = GENERATE(false, true);
 const nlohmann::json clock = estimated ? "estimated" : "confirmed";
 nlohmann::json native{
  {"source_timestamp_to_visible_commit", {{"count", estimated ? 0 : 11}, {"overflow", false}}}, {"estimated_source_timestamp_to_visible_commit", {{"count", estimated ? 13 : 0}, {"overflow", false}}},
  {"presented_analyzed_products", estimated ? 0 : 4}, {"estimated_analyzed_products", estimated ? 6 : 0}, {"overlapping_loss_reports", 0}, {"invalid_display_clocks", 0}
 };
 const auto matching = PerformanceAudit::display_evidence(native, clock);
 REQUIRE(matching.at("observed") == true);
 CHECK(matching.at("analyzed_product_receipts") == (estimated ? 6 : 4));
 CHECK(PerformanceAudit::display_evidence(nullptr, clock).is_null());
 CHECK(PerformanceAudit::display_evidence(native, "unavailable").at("observed") == false);
 CHECK(matching.at("coverage_complete") == true);
 SECTION("each attached side retains its own display coverage") {
  const unsigned affected = GENERATE(0U, 1U);
  const auto issue = GENERATE("overlapping_loss_reports", "invalid_display_clocks");
  std::array pair{native, native};
  for (const auto& side : pair) REQUIRE(PerformanceAudit::display_evidence(side, clock).at("coverage_complete") == true);
  pair[affected][issue] = 1;
  const auto incomplete = PerformanceAudit::display_evidence(pair[affected], clock);
  CHECK(incomplete.at("observed") == true);
  CHECK(incomplete.at("coverage_complete") == false);
  CHECK(incomplete.at(issue) == 1);
  CHECK(PerformanceAudit::display_evidence(pair[affected], "unavailable").at("coverage_complete") == false);
  CHECK(PerformanceAudit::display_evidence(pair[1 - affected], clock).at("coverage_complete") == true);
  return;
 }
 SECTION("legacy baseline leaves its native coverage unavailable") {
  CHECK(PerformanceAudit::display_evidence(nullptr, clock).is_null());
  CHECK(PerformanceAudit::display_evidence(native, clock).at("coverage_complete") == true);
  return;
 }
 SECTION("opposite-quality analyzed receipt") { std::swap(native["presented_analyzed_products"], native["estimated_analyzed_products"]); }
 SECTION("opposite-quality visible source sample") { std::swap(native["source_timestamp_to_visible_commit"], native["estimated_source_timestamp_to_visible_commit"]); }
 SECTION("visible source overflow") { native[estimated ? "estimated_source_timestamp_to_visible_commit" : "source_timestamp_to_visible_commit"]["overflow"] = true; }
 CHECK(PerformanceAudit::display_evidence(native, clock).at("observed") == false);
}
TEST_CASE("Validate to Explore requires real gallery pixel evidence", "[workspace][audit][pixel]") {
 const auto defect = GENERATE("none", "control", "source", "presentation", "sampled", "visible", "placeholder", "background", "missing_tile", "unbounded");
 BrowserAudit audit;
 nlohmann::json record{
  {"event", "integration.workflow.pixels"}, {"detail", "validate-to-explore"}, {"control", "explore.gallery.workspace"}, {"a", 7U}, {"b", 9U}, {"c", 64U}, {"d", 48U}, {"ready_tile", true},
  {"matched", true}, {"compiled_index", 0U}, {"sample_width", 8U}, {"sample_height", 8U}
 };
 if (std::string_view{defect} == "control") record["control"] = "validate.detail.image";
 if (std::string_view{defect} == "source") record["a"] = 0U;
 if (std::string_view{defect} == "presentation") record["b"] = 0U;
 if (std::string_view{defect} == "sampled") record["c"] = 0U;
 if (std::string_view{defect} == "visible") record["d"] = 11U;
 if (std::string_view{defect} == "placeholder") record["ready_tile"] = false;
 if (std::string_view{defect} == "background") {
  record["d"] = 0U;
  record["matched"] = false;
 }
 if (std::string_view{defect} == "missing_tile") record.erase("compiled_index");
 if (std::string_view{defect} == "unbounded") {
  record["sample_width"] = 100U;
  record["c"] = 800U;
  record["d"] = 800U;
 }
 audit.consume(record);
 CHECK(audit.validate_to_explore_pixels == (std::string_view{defect} == "none"));
}
TEST_CASE("display confidence audit requires exact edits and reversible paired pixels", "[workspace][audit][validation]") {
 BrowserAudit audit;
 for (unsigned stage = 0U; stage < 9U; ++stage) {
  const double value = stage < 6U ? 0.437 : stage == 7U ? 1.0 : 0.0;
  const unsigned revision = stage < 6U ? 2U : stage - 3U;
  audit.consume({{"event", "integration.validation_confidence_edit"}, {"a", stage}, {"b", value}, {"c", revision}, {"d", 1U}});
  if (stage >= 6U)
   audit.consume(
    {{"event", "integration.validation_confidence_pixels"}, {"control", "validate.samples.atlas"}, {"stage", stage}, {"threshold", value}, {"detections", 300U}, {"minimum", 0.01}, {"maximum", 0.25},
     {"clean", 8U}, {"generation", 1U}, {"revision", revision}, {"different", stage == 7U ? 50U : 0U}, {"matched", true}});
 }
 REQUIRE(audit.validation_confidence_complete());
 SECTION("rounded value") { audit.validation_confidence_edits[0]["b"] = 0.44; }
 SECTION("arrow increment") { audit.validation_confidence_edits[3]["b"] = 1.0; }
 SECTION("extra persistence") { audit.validation_confidence_edits[4]["c"] = 3U; }
 SECTION("inference restarted") { audit.validation_confidence_pixels[1]["generation"] = 2U; }
 SECTION("clean regenerated") { audit.validation_confidence_pixels[1]["clean"] = 9U; }
 SECTION("no removed pixels") { audit.validation_confidence_pixels[1]["different"] = 0U; }
 SECTION("lower threshold did not restore") { audit.validation_confidence_pixels[2]["different"] = 20U; }
 SECTION("missing proof") { audit.validation_confidence_pixels.pop_back(); }
 CHECK_FALSE(audit.validation_confidence_complete());
}
TEST_CASE("validation controls require rendered names right-preview placement and narrow stacking", "[workspace][audit][validation]") {
 BrowserAudit audit;
 for (const std::string stage : {"atlas", "wide", "narrow"}) {
  const bool wide = stage == "wide";
  audit.validation_layout[{stage, "validate.samples.atlas"}] = {500, 100, wide ? 570.0 : 300.0, 400};
  audit.validation_layout[{stage, "validate.gt.group"}] = {500, 510, 250, 47};
  const double x = wide ? 768.0 : 500.0, y = wide ? 510.0 : 572.0;
  audit.validation_layout[{stage, "validate.pred.group"}] = {x, y, 250, 47};
  audit.validation_layout[{stage, "Ground truth"}] = {500, 510, 140, 21};
  audit.validation_layout[{stage, "Detections"}] = {x, y, 100, 21};
  audit.consume({{"event", "integration.validation_text"}, {"control", "Display confidence (preview only)"}, {"detail", stage}, {"a", 100}, {"b", 20}, {"c", 150}, {"d", 32}});
 }
 REQUIRE(audit.validation_layout_complete());
 SECTION("old ground truth spelling") {
  audit.validation_layout.erase({"atlas", "Ground truth"});
  audit.validation_layout[{"atlas", "Groundtruth"}] = {500, 510, 140, 21};
 }
 SECTION("missing detections label") { audit.validation_layout.erase({"narrow", "Detections"}); }
 SECTION("separate confidence and preview labels") {
  audit.validation_layout.erase({"atlas", "Display confidence (preview only)"});
  audit.validation_layout[{"atlas", "Display confidence"}] = {100, 20, 150, 16};
  audit.validation_layout[{"atlas", "Preview only"}] = {100, 36, 150, 16};
 }
 SECTION("missing preview qualification") {
  audit.validation_layout.erase({"wide", "Display confidence (preview only)"});
  audit.validation_layout[{"wide", "Display confidence"}] = {100, 20, 150, 16};
 }
 SECTION("left preview") { audit.validation_layout[{"atlas", "validate.gt.group"}][0] = 100; }
 SECTION("clipped text") { audit.validation_layout[{"wide", "Ground truth"}][2] = 255; }
 SECTION("missing spacing") { audit.validation_layout[{"atlas", "validate.pred.group"}][1] = 557; }
 SECTION("unstacked narrow") { audit.validation_layout[{"narrow", "validate.pred.group"}] = {770, 510, 250, 47}; }
 SECTION("wide layout still stacks") {
  audit.validation_layout[{"wide", "validate.pred.group"}] = {500, 572, 250, 47};
  audit.validation_layout[{"wide", "Detections"}] = {500, 572, 100, 21};
 }
 CHECK_FALSE(audit.validation_layout_complete());
}
TEST_CASE("Scratch controls show the checked marker, active source and Resume state at every checkpoint", "[workspace][audit][scratch]") {
 namespace rf = mmltk::backend::models::rfdetr;
 BrowserAudit audit;
 const auto& encoder = *rf::find_encoder_pretraining_asset(rf::BackboneKind::PeCoreTiny);
 audit.consume({{"event", "integration.scratch.prepared"}, {"detail", encoder.sha256}, {"a", "2"}, {"b", "1"}, {"c", "0"}});
 audit.consume({{"event", "integration.scratch.fresh-session"}, {"a", "3"}});
 audit.consume({{"event", "integration.scratch.resumed-session"}, {"a", "4"}, {"b", "5"}});
 for (unsigned stage = 0; stage < 4; ++stage) {
  auto capture = [&](unsigned index, const char* control, nlohmann::json counts) {
   counts.update({{"event", "integration.scratch.pixels"}, {"control", control}, {"stage", stage}, {"index", index}, {"sampled", 200}, {"matched", true}});
   audit.consume(counts);
  };
  capture(0, "train.model.from_scratch", {{"ordinary_ink", 19}, {"mark", stage == 1 ? 100 : 0}, {"outline", stage == 1 ? 0 : 32}});
  capture(1, "train.model.custom_weights", {{"ordinary", 153}, {"ordinary_ink", 20}});
  if (stage < 2)
   capture(2, "train.model.resume", {{"disabled", 140}, {"disabled_ink", 32}, {"ordinary_ink", 0}});
  else
   capture(2, "train.model.resume", {{"selected", 160}, {"selected_ink", 19}});
 }
 REQUIRE(audit.scratch_complete());
 SECTION("missing tick") { audit.scratch_pixels.at({1, 0})["mark"] = 0; }
 SECTION("stale check after restoration") { audit.scratch_pixels.at({3, 0})["mark"] = 25; }
 SECTION("unpainted source") { audit.scratch_pixels.at({2, 1})["ordinary_ink"] = 0; }
 SECTION("enabled Resume text on a disabled button") { audit.scratch_pixels.at({0, 2})["ordinary_ink"] = 13; }
 SECTION("missing active Resume fill") { audit.scratch_pixels.at({3, 2})["selected"] = 0; }
 CHECK_FALSE(audit.scratch_complete());
}
TEST_CASE("Benchmark override uses its declared accent on both label and outline", "[workspace][audit][benchmark]") {
 const int mismatch = GENERATE(-3, -2, -1, 0, 4, 8, 12);
 std::array colors{0.1, 0.7, 0.5, 1.0, 0.9, 0.9, 0.9, 1.0, 0.1, 0.7, 0.5, 1.0, 0.2, 0.2, 0.2, 1.0};
 if (mismatch == 4 || mismatch == 12)
  std::copy_n(colors.begin(), 4, colors.begin() + mismatch);
 else if (mismatch >= 0)
  colors[static_cast<std::size_t>(mismatch)] = 0.8;
 BrowserAudit audit;
 audit.consume(
  {{"event", "integration.rendered_style"}, {"control", "train.dataset.benchmark_override"}, {"detail", "benchmark-accent"}, {"a", 0.1}, {"b", 0.7}, {"c", 0.5}, {"d", 1.0}, {"checkbox", colors},
   {"render_key", "2"}, {"marker_ink", mismatch == -3 ? 0 : 32}, {"label_ink", mismatch == -2 ? 0 : 300}});
 CHECK(audit.benchmark_accent == (mismatch == -1));
}
TEST_CASE("benchmark radio audit requires every real choice, current visibility and settled restoration", "[workspace][audit][benchmark]") {
 const bool baseline_enabled = GENERATE(false, true);
 const unsigned baseline_dataset = GENERATE(0U, 1U);
 const unsigned baseline_validation = GENERATE(0U, 1U, 2U);
 constexpr const char* benchmark_override = "train.dataset.benchmark_override";
 BrowserAudit audit;
 const auto record = [&](const char* event, const std::string& control, const char* detail, std::array<double, 4> values) {
  audit.consume({{"event", event}, {"control", control}, {"detail", detail}, {"a", static_cast<std::uint64_t>(values[0])}, {"b", values[1]}, {"c", values[2]}, {"d", values[3]}});
 };
 record("integration.benchmark_baseline", benchmark_override, "native-settled", {baseline_enabled ? 1.0 : 0.0, double(baseline_dataset), double(baseline_validation), 10.0});
 constexpr std::array controls{
  "train.dataset.benchmark.custom", "train.dataset.benchmark.coconut", "train.dataset.validation.coconut", "train.dataset.validation.stock", "train.dataset.validation.coconut_stock"
 };
 struct Step {
  const char* control;
  unsigned dataset;
  unsigned validation;
  bool enabled;
 };
 const std::array sequence{
  Step{benchmark_override, baseline_dataset, baseline_validation, true}, Step{controls[1], 1U, baseline_validation, true}, Step{controls[3], 1U, 1U, true}, Step{controls[4], 1U, 2U, true},
  Step{controls[2], 1U, 0U, true}, Step{controls[0], 0U, 0U, true}, Step{controls[1], 1U, 0U, true}, Step{"train.dataset.browse", 1U, 0U, true},
  Step{controls[2U + baseline_validation], 1U, baseline_validation, true}, Step{controls[baseline_dataset], baseline_dataset, baseline_validation, true},
  Step{benchmark_override, baseline_dataset, baseline_validation, baseline_enabled}, Step{benchmark_override, baseline_dataset, baseline_validation, false}
 };
 for (std::size_t index = 0; index != sequence.size(); ++index) {
  const auto& step = sequence[index];
  const bool keyboard = index == 2U || index == 3U;
  record("integration.benchmark_click", step.control, keyboard ? "keyboard" : "real-click", {double(index), 1.0, 0.0, 0.0});
  if (keyboard) record("integration.workflow_keyboard", step.control, index == 2U ? "Space" : "Enter", {});
  record("integration.benchmark_choice", step.control, "native-settled", {double(index), double(step.dataset), double(step.validation), 11.0 + double(index)});
  for (std::size_t choice = 0; choice != controls.size(); ++choice) {
   const double present = step.enabled && (choice < 2U || step.dataset == 1U) ? 1.0 : 0.0;
   record("integration.benchmark_visibility", controls[choice], "current-tree", {double(index), present, present, 11.0 + double(index)});
  }
 }
 record("integration.benchmark_inactive", "train.dataset.browse", "unchanged", {7.0, 1.0, 18.0, 0.0});
 REQUIRE(audit.benchmark_choices_complete());
 if (baseline_enabled) {
  auto unchanged = audit;
  unchanged.benchmark_choices.at(0U).second[3] = 10.0;
  for (const char* control : controls) unchanged.benchmark_visibility.at({0U, control})[3] = 10.0;
  CHECK(unchanged.benchmark_choices_complete());
 }
 SECTION("missing inactive evidence") { audit.benchmark_inactive = false; }
 SECTION("missing option") { audit.benchmark_choices.erase(3U); }
 SECTION("missing focused activation") { audit.workflow_keyboard.erase(controls[3]); }
 SECTION("missing click") { audit.benchmark_clicks.erase(4U); }
 SECTION("missing hidden evidence") { audit.benchmark_visibility.erase({11U, controls[0]}); }
 SECTION("cumulative rendered control cannot prove hidden") { audit.benchmark_visibility.at({11U, controls[0]})[2] = 1.0; }
 SECTION("unsettled choice") { audit.benchmark_choices.at(2U).second[3] = 10.0; }
 SECTION("wrong retained validation") { audit.benchmark_choices.at(10U).second[2] = 4.0; }
 SECTION("missing original state") { audit.benchmark_baseline.reset(); }
 SECTION("local compile handoff missing") { audit.benchmark_choices.erase(11U); }
 CHECK_FALSE(audit.benchmark_choices_complete());
}
TEST_CASE("browser adapter evidence requires the compositor display device", "[workspace][audit][device]") {
 BrowserAudit audit;
 audit.consume({{"event", "firefox.adapter.selected"}, {"display_pci_bus_id", "0000:09:00.0"}, {"adapter_pci_bus_id", "0000:09:00.0"}});
 CHECK_FALSE(audit.failed_before_termination());
 const auto selected = GENERATE("", "0000:02:00.0");
 audit.consume({{"event", "firefox.adapter.selected"}, {"display_pci_bus_id", "0000:09:00.0"}, {"adapter_pci_bus_id", selected}});
 CHECK(audit.failed_before_termination());
}
TEST_CASE("pixel evidence joins exact physical samples and includes alpha", "[workspace][audit][pixel]") {
 const nlohmann::json native{
  {"event", "presentation.pixel"}, {"surface_high", 1U}, {"surface_low", 2U}, {"presentation_revision", 7U}, {"source_session", 1U}, {"source_instance", 3U}, {"source_revision", 9U},
  {"clean_revision", 8U}, {"source_observation_revision", 11U}, {"source_width", 384U}, {"source_height", 384U}, {"content_width", 384U}, {"content_height", 384U}, {"capacity_width", 894U},
  {"capacity_height", 1080U}, {"allocation_generation", 2U}, {"transfer_sequence", 4U}, {"timeline_ready", 7U}, {"workspace_source_high", 3U}, {"workspace_source_low", 4U},
  {"workspace_allocation", 8U}, {"sample_rgba", 0xff705030U}
 };
 const std::string surface = SurfaceAudit::native_identity(native);
 const auto pixel = [&](const char* event, const char* boundary) {
  nlohmann::json record{
   {"event", event}, {"boundary", boundary}, {"surface", surface}, {"source", "00000000000000030000000000000004"}, {"presentation_revision", 7U}, {"content_session", 1U}, {"content_sequence", 9U},
   {"frame_revision", 9U}, {"content_width", 384U}, {"content_height", 384U}, {"width", 894U}, {"height", 1080U}, {"transfer_sequence", 4U}, {"timeline_ready", 7U}, {"timeline_release", 8U},
   {"layer", 0U}, {"slot", 1U}, {"sample_rgba", 0xff705030U}
  };
  if (std::string_view{event}.starts_with("iced.surface.")) {
   record.erase("transfer_sequence");
   record.erase("timeline_ready");
   record.erase("timeline_release");
  }
  return record;
 };
 auto imported = pixel("firefox.workspace.pixel", "import");
 auto mailbox = pixel("firefox.workspace.pixel", "mailbox");
 auto owned = pixel("iced.surface.pixel", "");
 const auto fill = [&](PixelBoundaryAudit& audit, nlohmann::json changed, bool missing = false, bool all_black = false, std::string_view missing_owner = {}, std::uint64_t publication = 7U,
                    bool direct = false) {
  constexpr std::array<unsigned, 5> coordinates{0U, 191U, 383U, 191U, 383U};
  for (std::size_t index = 0U; index < 25U; ++index) {
   for (auto record : {changed, mailbox, imported, native}) {
    if (direct && record.value("event", "") == "firefox.workspace.pixel") continue;
    record["direct_sampling"] = direct;
    if (!missing_owner.empty() && (record.value("boundary", "") == missing_owner || record.value("event", "") == missing_owner)) continue;
    if (missing && index == 24U && record.value("event", "") == "iced.surface.pixel") continue;
    record["presentation_revision"] = publication;
    record["sample_index"] = index;
    if (!record.contains("sample_x")) record["sample_x"] = coordinates[index % 5U];
    record["sample_y"] = coordinates[index / 5U];
    if (all_black) record["sample_rgba"] = 0xff000000U;
    audit.consume(record);
   }
  }
  auto edge = native;
  edge["event"] = "presentation.frame.edge";
  edge["presentation_revision"] = publication;
  edge["direct_sampling"] = direct;
  if (missing_owner != "presentation.frame.edge") audit.consume(edge);
  auto forwarded = imported;
  forwarded["event"] = "firefox.workspace.frame_forwarded";
  forwarded["presentation_revision"] = publication;
  forwarded["direct_sampling"] = direct;
  if (changed.value("typed_source", false)) {
   forwarded.update(
    {{"typed_source", true}, {"source_generation", 15U}, {"source_epoch", 33U}, {"sample_pitch", 1216U}, {"sample_plane", changed.at("sample_plane")}, {"sample_swap", changed.at("sample_swap")},
     {"sample_bias", 9U}, {"sample_range", 1400832U}});
  }
  if (missing_owner != "firefox.workspace.frame_forwarded") audit.consume(forwarded);
 };
 for (const bool direct : {false, true})
  for (const bool initially_complete : {false, true}) {
   PixelBoundaryAudit stream;
   stream.stream_history = true;
   constexpr std::uint64_t first = (1ULL << 60) + 7;
   fill(stream, owned, false, false, initially_complete ? "" : "iced.surface.pixel", first, direct);
   for (std::uint64_t publication = first + 1; publication <= first + kAcceptanceRecordLimit + 64; ++publication) {
    auto edge = native;
    edge["event"] = "presentation.frame.edge";
    edge["presentation_revision"] = publication;
    edge["direct_sampling"] = direct;
    stream.consume(edge);
   }
   REQUIRE(stream.history);
   CHECK(stream.samples.size() <= kAcceptanceRecordLimit);
   CHECK_FALSE(stream.samples.contains({surface, first}));
   CHECK(stream.raw_complete() == initially_complete);
   // Restore the exact partial or completed attempt after independent logs
   // have advanced. Count it once and still reject conflicting late pixels.
   fill(stream, owned, false, false, {}, first, direct);
   INFO(stream.failure);
   REQUIRE(stream.failure.empty());
   CHECK(stream.raw_complete());
   CHECK(stream.direct_joined == (direct ? 1U : 0U));
   for (const auto joined : stream.joined) CHECK(joined == (direct ? 0U : 1U));
   CHECK(stream.copy_probe_omission_proven() == direct);
   auto conflicting = native;
   conflicting.update({{"presentation_revision", first}, {"direct_sampling", direct}, {"sample_index", 0U}, {"sample_x", 0U}, {"sample_y", 0U}, {"sample_rgba", 0x00705030U}});
   stream.consume(conflicting);
   CHECK_FALSE(stream.failure.empty());
   CHECK_FALSE(stream.raw_complete());
  }
 for (unsigned plane : {0U, 466944U})
  for (unsigned swap : {0U, 1U}) {
   auto typed = owned;
   typed.update({{"typed_source", true}, {"probe_stamp", 0x4d4d4c54U}, {"probe_width", 384U}, {"probe_height", 384U}, {"probe_request_word", 7U}, {"sample_plane", plane}, {"sample_swap", swap}});
   PixelBoundaryAudit exact;
   fill(exact, typed, false, false, {}, 7, true);
   INFO(exact.failure);
   CHECK(exact.failure.empty());
   CHECK(exact.direct_joined == 1);
   CHECK(exact.typed_joined == 1);
   typed["probe_request_word"] = 6U;
   PixelBoundaryAudit stale;
   fill(stale, typed, false, false, {}, 7, true);
   CHECK_FALSE(stale.failure.empty());
  }
 PixelBoundaryAudit valid;
 fill(valid, owned);
 CHECK(valid.failure.empty());
 CHECK(std::ranges::all_of(valid.joined, [](auto count) { return count != 0U; }));
 CHECK(valid.retained_logical_content);
 for (const bool direct : {false, true}) {
  PixelBoundaryAudit unforwarded;
  fill(unforwarded, owned, false, false, "firefox.workspace.frame_forwarded", 7U, direct);
  CHECK(unforwarded.failure.empty());
  CHECK_FALSE(unforwarded.raw_complete());
  CHECK_FALSE(unforwarded.copy_probe_omission_proven());
 }
 for (const std::string_view fault : {"none", "alpha", "missing", "copy", "source", "mode"}) {
  INFO("direct pixel fault: " << fault);
  auto changed = owned;
  if (fault == "alpha") changed["sample_rgba"] = 0x00705030U;
  PixelBoundaryAudit direct;
  fill(direct, changed, fault == "missing", false, {}, 7U, true);
  if (fault == "copy") direct.consume(imported);
  if (fault == "source" || fault == "mode") {
   auto forwarded = imported;
   forwarded["event"] = "firefox.workspace.frame_forwarded";
   forwarded["direct_sampling"] = fault != "mode";
   if (fault == "source") forwarded["source"] = "00000000000000030000000000000005";
   direct.consume(forwarded);
  }
  CHECK(direct.raw_complete() == (fault == "none"));
  CHECK(direct.copy_probe_omission_proven() == (fault == "none"));
  CHECK(std::ranges::all_of(direct.joined, [](const auto count) { return count == 0U; }));
  if (fault == "none") {
   CHECK(direct.direct_joined == 1U);
   const auto& receipt = direct.samples.at({surface, 7U});
   CHECK(receipt.receivers[0].identity.empty());
   CHECK(receipt.receivers[1].identity.empty());
  }
 }
 for (const auto field : {"sample_rgba", "content_session", "frame_revision", "width", "height", "layer", "slot", "sample_x"}) {
  auto changed = owned;
  changed[field] = field == std::string_view{"sample_rgba"} ? 0x00705030U : 8U;
  PixelBoundaryAudit audit;
  fill(audit, changed);
  CHECK_FALSE(audit.failure.empty());
 }
 for (const bool direct : {false, true}) {
  for (const auto source : {"", "00000000000000030000000000000005"}) {
   auto changed = owned;
   changed["source"] = source;
   PixelBoundaryAudit audit;
   fill(audit, changed, false, false, {}, 7U, direct);
   CHECK_FALSE(audit.failure.empty());
   CHECK_FALSE(audit.raw_complete());
  }
  for (const auto arena : {"", "00000000000000010000000000000003"}) {
   auto changed = owned;
   changed["surface"] = arena;
   PixelBoundaryAudit audit;
   fill(audit, changed, false, false, {}, 7U, direct);
   CHECK_FALSE(audit.raw_complete());
   CHECK_FALSE(audit.retained_logical_content);
  }
 }
 PixelBoundaryAudit partial;
 fill(partial, owned, true);
 CHECK(partial.joined.back() == 0U);
 CHECK_FALSE(partial.retained_logical_content);
 for (const auto field : {"source_instance", "clean_revision", "source_observation_revision", "content_x", "allocation_generation", "capacity_width", "timeline_ready"}) {
  PixelBoundaryAudit audit;
  fill(audit, owned);
  auto edge = native;
  edge["event"] = "presentation.frame.edge";
  edge[field] = 99U;
  audit.consume(edge);
  CHECK_FALSE(audit.raw_complete());
 }
 auto canvas = pixel("iced.surface.canvas_pixel", "");
 canvas["control"] = "explore.detail.workspace";
 canvas["sample_index"] = 0U;
 canvas["sample_x"] = 0U;
 canvas["sample_y"] = 0U;
 canvas["sample_rgba"] = 0xff000000U;
 canvas["source_weight"] = 1.0;
 PixelBoundaryAudit black_viewer;
 fill(black_viewer, owned);
 black_viewer.consume(canvas);
 CHECK(black_viewer.viewer_canvas_joins == 1U);
 CHECK_FALSE(black_viewer.failure.empty());
 const auto audit_weight = [&](const nlohmann::json& weight) {
  PixelBoundaryAudit result;
  fill(result, owned);
  auto changed = canvas;
  changed["source_weight"] = weight;
  result.consume(changed);
  return result;
 };
 for (const auto& weight : {nlohmann::json{}, nlohmann::json(-0.1), nlohmann::json(1.1), nlohmann::json("1")}) {
  const auto invalid_weight = audit_weight(weight);
  CHECK_FALSE(invalid_weight.failure.empty());
 }
 for (const double weight : {0.0, 0.25, 1.0}) {
  const auto footprint = audit_weight(weight);
  CHECK(footprint.failure.empty() == (weight == 0.0));
  CHECK_FALSE(footprint.viewer_nonblack_complete());
 }
 canvas["sample_rgba"] = 0xff060503U;
 PixelBoundaryAudit dimmed_viewer;
 fill(dimmed_viewer, owned);
 dimmed_viewer.consume(canvas);
 CHECK(dimmed_viewer.failure.empty());
 PixelBoundaryAudit all_black;
 canvas["sample_rgba"] = 0xff000000U;
 fill(all_black, owned, false, true);
 all_black.consume(canvas);
 all_black.consume({{"event", "integration.viewer_complete"}, {"detail", "square"}, {"a", 7U}, {"b", 9U}});
 CHECK(all_black.failure.empty());
 CHECK(all_black.raw_complete());
 CHECK_FALSE(all_black.viewer_nonblack_complete());
 canvas["sample_rgba"] = 0xff705030U;
 const nlohmann::json selected{{"event", "integration.viewer_complete"}, {"detail", "square"}, {"a", 7U}, {"b", 9U}};
 PixelBoundaryAudit colored_viewer;
 fill(colored_viewer, owned);
 colored_viewer.consume(canvas);
 colored_viewer.consume(selected);
 CHECK(colored_viewer.viewer_nonblack_complete());
 canvas["control"] = "workflow.visual.workspace";
 canvas["sample_rgba"] = 0xff000000U;
 colored_viewer.consume(canvas);
 CHECK(colored_viewer.failure.empty());
 canvas["control"] = "explore.detail.workspace";
 canvas["sample_rgba"] = 0xff705030U;
 for (const bool missing_sample : {false, true}) {
  PixelBoundaryAudit dropped_edge;
  fill(dropped_edge, owned, missing_sample, false, "presentation.frame.edge");
  dropped_edge.consume(canvas);
  dropped_edge.consume(selected);
  CHECK_FALSE(dropped_edge.viewer_nonblack_complete());
  CHECK_FALSE(dropped_edge.raw_complete());
  CHECK(dropped_edge.samples.at({surface, 7U}).native.at({"00000000000000030000000000000004", 4U}).publication_fact.empty());
  auto contradictory_edge = native;
  contradictory_edge["event"] = "presentation.frame.edge";
  contradictory_edge["source_instance"] = 4U;
  dropped_edge.consume(contradictory_edge);
  CHECK_FALSE(dropped_edge.failure.empty());
  CHECK_FALSE(dropped_edge.viewer_nonblack_complete());
 }
 for (const auto* boundary : {"Allocation", "Reset", "Begin", "End"}) {
  const bool allocation = std::string_view{boundary} == "Allocation";
  std::string target{boundary};
  target.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(target.front())));
  auto audit = colored_viewer;
  auto failed = pixel("firefox.workspace.probe_failed", boundary);
  failed["presentation_revision"] = 6U;
  failed["transfer_sequence"] = 3U;
  if (allocation) failed["source"] = "00000000000000030000000000000005";
  audit.consume(failed);
  CHECK_FALSE(audit.probe_failure_complete(target));
  auto ordinary = failed;
  ordinary["event"] = "firefox.workspace.frame_forwarded";
  ordinary["pixel_probe"] = false;
  audit.consume(ordinary);
  CHECK(audit.probe_failure_complete(target));
  CHECK(audit.probe_failure_evidence(target).complete());
  auto reused_counter = audit;
  reused_counter.samples.try_emplace(PixelBoundaryAudit::Key{surface, 10U});
  CHECK(reused_counter.probe_failure_evidence(target).complete());
  auto unrelated = audit.samples.at({surface, 7U});
  unrelated.forwarded["workspace_source"] = "00000000000000030000000000000006";
  for (auto& receiver : unrelated.receivers) receiver.identity["transfer_sequence"] = scalar(failed, "transfer_sequence");
  reused_counter.samples.emplace(PixelBoundaryAudit::Key{surface, 8U}, std::move(unrelated));
  CHECK(reused_counter.probe_failure_evidence(target).complete());
  auto before_viewer = audit;
  before_viewer.successful_viewer.reset();
  CHECK(before_viewer.probe_failure_evidence(target).complete());
  CHECK_FALSE(before_viewer.probe_failure_complete(target));
  if (!allocation) {
   auto unrelated_content = audit;
   auto& publication = unrelated_content.samples.at({surface, 7U});
   const auto other_sequence = scalar(publication.receivers[0].identity, "content_sequence") + 1U;
   for (auto& [_, receipt_boundary] : publication.native) {
    receipt_boundary.identity["content_sequence"] = other_sequence;
    receipt_boundary.publication_fact["content_sequence"] = other_sequence;
   }
   for (auto& receipt_boundary : publication.receivers) receipt_boundary.identity["content_sequence"] = other_sequence;
   publication.forwarded["content_sequence"] = other_sequence;
   CHECK_FALSE(unrelated_content.probe_failure_complete(target));
   CHECK_FALSE(unrelated_content.probe_failure_evidence(target).complete());
   CHECK(audit.probe_failure_complete(target));
  }
  auto wrong_slot = audit;
  wrong_slot.probe_failures.front()["slot"] = 0U;
  if (!allocation) CHECK_FALSE(wrong_slot.probe_failure_complete(target));
  auto stale_receipt = audit;
  auto successful = failed;
  successful["event"] = "firefox.workspace.pixel";
  successful["boundary"] = "mailbox";
  successful["sample_index"] = 0U;
  successful["sample_x"] = 0U;
  successful["sample_y"] = 0U;
  stale_receipt.consume(successful);
  CHECK_FALSE(stale_receipt.probe_failure_complete(target));
  CHECK_FALSE(stale_receipt.probe_failure_evidence(target).forwarded);
  if (!allocation) {
   auto no_recovery = audit;
   no_recovery.samples.at({surface, 7U}).counted.fill(false);
   CHECK_FALSE(no_recovery.probe_failure_complete(target));
   CHECK(no_recovery.probe_failure_evidence(target).forwarded);
   CHECK_FALSE(no_recovery.probe_failure_evidence(target).recovered);
  }
 }
 for (const auto missing_owner : {"import", "mailbox", "iced.surface.pixel"}) {
  PixelBoundaryAudit audit;
  fill(audit, owned, false, false, {}, 8U);
  fill(audit, owned, false, false, missing_owner);
  audit.consume(canvas);
  audit.consume(selected);
  CHECK(audit.raw_complete());
  CHECK_FALSE(audit.viewer_nonblack_complete());
 }
 PixelBoundaryAudit wrong_transfer;
 fill(wrong_transfer, owned);
 auto reoffer = imported;
 reoffer["transfer_sequence"] = 5U;
 reoffer["timeline_ready"] = 9U;
 reoffer["timeline_release"] = 10U;
 reoffer["sample_index"] = 0U;
 reoffer["sample_x"] = 0U;
 reoffer["sample_y"] = 0U;
 wrong_transfer.consume(reoffer);
 wrong_transfer.consume(canvas);
 wrong_transfer.consume(selected);
 CHECK_FALSE(wrong_transfer.viewer_nonblack_complete());
}
TEST_CASE("composition evidence requires every card and kind in each column publication", "[workspace][audit][pixel]") {
 const auto fill = [](PixelBoundaryAudit& audit, std::string_view defect) {
  for (const auto columns : {4U, 10U}) {
   std::vector<unsigned> indices(columns + 2U, 1U);
   indices.front() = 3U;
   indices.back() = 8U;
   for (const auto card : {3U, 8U}) {
    for (unsigned kind = 0U; kind < 4U; ++kind) {
     if (defect == "missing" && columns == 10U && card == 8U && kind == 3U) continue;
     const auto origin = card == 3U ? 0.0 : 100.0;
     nlohmann::json record{
      {"event", "integration.atlas_composition"}, {"surface", "surface"}, {"columns", columns}, {"presentation_revision", columns}, {"card", card}, {"kind", kind}, {"content_width", columns * 100U},
      {"content_height", 300U}, {"image_x", 0.0}, {"image_y", 0.0}, {"image_width", columns * 100.0}, {"image_height", 200.0}, {"rows", 2U}, {"card_extent", 100U}, {"visible_indices", indices},
      {"preview_x", 5.0}, {"preview_y", 5.0}, {"preview_size", 90.0}, {"sample_x", origin + 10.5}, {"sample_y", origin + 10.5}, {"canvas_x", origin + 14.45}, {"canvas_y", origin + 14.45},
      {"expected", {120, 80, 40, 255}}, {"observed", {120, 80, 40, 255}}
     };
     if (defect == "gutter") record["canvas_x"] = origin + 10.5;
     if (defect == "wrong-slot") record["card"] = card == 3U ? 8U : 3U;
     if (defect == "mask-as-box" && kind == 2U) record["observed"] = {74, 80, 86, 255};
     if (defect == "mixed" && kind == 3U) record["presentation_revision"] = 99U;
     audit.consume(record);
    }
   }
   audit.consume(
    {{"event", "integration.atlas_composition_complete"}, {"surface", "surface"}, {"columns", columns}, {"presentation_revision", columns}, {"cards", {3U, 8U}}, {"emitted", 8U},
     {"content_width", columns * 100U}, {"content_height", 300U}});
  }
 };
 PixelBoundaryAudit valid;
 fill(valid, "");
 CHECK(valid.composition_complete());
 for (const auto defect : {"missing", "mask-as-box", "mixed", "gutter", "wrong-slot"}) {
  PixelBoundaryAudit audit;
  fill(audit, defect);
  CHECK_FALSE(audit.composition_complete());
 }
}
TEST_CASE("viewer continuity requires mapped routes foreground persistence and the same restored product", "[workspace][audit][pixel]") {
 constexpr std::uint64_t source = (1ULL << 53U) + 5U, presentation = source + 4U;
 const auto fill = [=](PixelBoundaryAudit& audit, std::string_view defect, bool persistence) {
  const auto event = [&](const char* name, const char* control = "", const char* detail = "", std::uint64_t a = 0U, std::uint64_t b = 0U, std::uint64_t c = 0U, std::uint64_t d = 0U) {
   audit.consume({{"event", name}, {"control", control}, {"detail", detail}, {"a", a}, {"b", b}, {"c", c}, {"d", d}});
  };
  for (unsigned kernel = 0U; kernel < 3U; ++kernel) event("integration.upscale_cached", "", "", 0U, 0U, kernel);
  event("integration.viewer_settings_preserved");
  event("integration.viewer_departure_started", "", "", 20U, persistence ? 1U : 0U, 30U);
  audit.consume({{"event", "upscale.stop.requested"}, {"observation_revision", 20U}});
  if (defect == "duplicate-stop") audit.consume({{"event", "upscale.stop.requested"}, {"observation_revision", 20U}});
  for (const bool train : {true, false}) {
   const auto* route = train ? "navigation.train" : "navigation.explore";
   if (defect != "direct") event("integration.navigation_message", route, train ? "Explore" : "Train");
   if (defect != "missing-outcome") event("integration.navigation_outcome", route, train ? "Train" : "Explore");
   if (persistence && defect != "missing-persistence") event("integration.route_state", route, "settings.reply", 1U);
   event("integration.viewer_route_confirmed", route, defect == "foreground" ? "Annotation" : train ? "None" : "Upscale", train ? 31U : 32U, persistence ? 1U : 0U, 1U);
   if (train) event("integration.viewer_abandoned", "", "", 21U);
  }
  if (defect != "missing-basic") event("integration.viewer_basic_reentry", "", "automatic-completed-draw", source, presentation - 1U, 3U, 40U);
  event("integration.viewer_reconnected", "", "matching-completed-draw", defect == "different-product" ? source - 1U : source, presentation, 3U, 40U);
  if (defect != "missing-gallery") event("integration.explore_reopened", "", "usable-after-reopen", 60U, 61U, 10U, 128U);
 };
 for (const bool persistence : {false, true}) {
  PixelBoundaryAudit valid;
  fill(valid, "", persistence);
  CHECK(valid.continuity_complete());
  REQUIRE(valid.successful_viewer);
  CHECK(valid.successful_viewer->first == presentation);
  CHECK(valid.successful_viewer->second == source);
 }
 for (const auto defect : {"direct", "missing-outcome", "foreground", "missing-persistence", "duplicate-stop", "missing-basic", "different-product", "missing-gallery"}) {
  PixelBoundaryAudit audit;
  fill(audit, defect, true);
  CHECK_FALSE(audit.continuity_complete());
 }
}
void add_rendered_probe_audit_fixture(NativeAudit& audit, const NativeAudit::PaddingOrientation orientation, const std::uint64_t generation, const std::uint64_t slot,
 const std::uint64_t compiled_index, const std::uint64_t frame_revision) {
 const auto key = std::pair{generation, slot};
 audit.padded_card_slots.emplace(key, compiled_index);
 audit.padding_orientations.emplace(key, orientation);
 audit.rendered_probe_slots.emplace(key, compiled_index);
 audit.transition_probe_slots.emplace(key, compiled_index);
 audit.rendered_probe_frames.emplace(key, std::vector{frame_revision});
 audit.selected_overlay_slots.emplace(key, NativeAudit::OverlayDescriptorIdentity{1U, compiled_index});
 audit.hidden_overlay_slots.emplace(std::pair{generation - 1U, slot + 1U}, NativeAudit::OverlayDescriptorIdentity{1U, compiled_index + 100U});
 audit.transformed_overlay_slots.emplace(key);
 audit.semantic_overlay_slots.emplace(key);
 audit.placeholder_slots[generation].emplace(slot, compiled_index);
 audit.patched_slots[generation].emplace(slot, compiled_index);
}
[[nodiscard]] NativeAudit rendered_probe_audit_fixture(const bool vertical = true, const bool horizontal = true) {
 NativeAudit audit;
 if (vertical) add_rendered_probe_audit_fixture(audit, NativeAudit::PaddingOrientation::Vertical, 7U, 2U, 11U, 50U);
 if (horizontal) add_rendered_probe_audit_fixture(audit, NativeAudit::PaddingOrientation::Horizontal, 8U, 3U, 12U, 51U);
 return audit;
}
void rendered_probe_audit_rejects_mismatched_identity() {
 NativeAudit self_contained;
 self_contained.consume(
  {{"kind", "gui_runtime"}, {"owner", "explore"}, {"event", "explore.card.rendered_probe"}, {"sequence", 7U}, {"value", 2U}, {"detail", 11U}, {"capacity_width", 31U}, {"capacity_height", 3916U},
   {"staging_bytes", (89ULL << 32U) | (1ULL << 16U) | 1ULL}, {"source_width", 89U}, {"source_height", 89U}, {"content_x", 0U}, {"content_y", 22U}, {"content_width", 89U}, {"content_height", 45U}});
 CHECK_FALSE(self_contained.causal_inconsistent);
 CHECK(self_contained.rendered_probe_slots.at({7U, 2U}) == 11U);
 CHECK(self_contained.padding_orientations.at({7U, 2U}) == NativeAudit::PaddingOrientation::Vertical);
 const auto publish_frame = [](NativeAudit& audit, const std::uint64_t generation, const std::uint64_t revision) {
  audit.consume({{"kind", "gui_runtime"}, {"owner", "explore"}, {"event", "explore.frame.published"}, {"sequence", generation}, {"value", revision}});
 };
 NativeAudit incomplete_pair;
 incomplete_pair.placeholder_slots[7U].emplace(2U, 11U);
 incomplete_pair.rendered_probe_slots.emplace(std::pair{7U, 2U}, 11U);
 publish_frame(incomplete_pair, 7U, 50U);
 CHECK_FALSE(incomplete_pair.causal_inconsistent);
 CHECK_FALSE(incomplete_pair.rendered_probe_frames.contains({7U, 2U}));
 incomplete_pair.transition_probe_slots.emplace(std::pair{7U, 2U}, 11U);
 incomplete_pair.reconcile_rendered_probes(7U);
 CHECK_FALSE(incomplete_pair.causal_inconsistent);
 CHECK(incomplete_pair.rendered_probe_frames.at({7U, 2U}) == std::vector{std::uint64_t{50U}});
 NativeAudit missing_patch;
 missing_patch.placeholder_slots[7U].emplace(2U, 11U);
 missing_patch.rendered_probe_slots.emplace(std::pair{7U, 2U}, 11U);
 missing_patch.transition_probe_slots.emplace(std::pair{7U, 2U}, 11U);
 publish_frame(missing_patch, 7U, 50U);
 CHECK_FALSE(missing_patch.causal_inconsistent);
 CHECK(missing_patch.rendered_probe_frames.at({7U, 2U}) == std::vector{std::uint64_t{50U}});
 NativeAudit coalesced_publications;
 const auto coalesced_key = std::pair{7U, 2U};
 coalesced_publications.placeholder_slots[7U].emplace(2U, 11U);
 coalesced_publications.rendered_probe_slots.emplace(coalesced_key, 11U);
 coalesced_publications.transition_probe_slots.emplace(coalesced_key, 11U);
 coalesced_publications.rendered_probe_ordinals.emplace(coalesced_key, 2U);
 coalesced_publications.transition_probe_ordinals.emplace(coalesced_key, 3U);
 coalesced_publications.published_frames[7U] = {{1U, 49U}, {4U, 50U}, {5U, 51U}};
 coalesced_publications.reconcile_rendered_probes(7U);
 CHECK(coalesced_publications.rendered_probe_frames.at(coalesced_key) == std::vector{std::uint64_t{50U}, std::uint64_t{51U}});
 NativeAudit conflicting_pair;
 conflicting_pair.placeholder_slots[7U].emplace(2U, 11U);
 conflicting_pair.patched_slots[7U].emplace(2U, 12U);
 conflicting_pair.rendered_probe_slots.emplace(std::pair{7U, 2U}, 11U);
 conflicting_pair.transition_probe_slots.emplace(std::pair{7U, 2U}, 11U);
 publish_frame(conflicting_pair, 7U, 50U);
 CHECK(conflicting_pair.causal_inconsistent);
 CHECK(conflicting_pair.causal_failure == "rendered probe patch identity");
 CHECK(rendered_probe_audit_fixture().aligned_overlay_pixels());
 const auto vertical_only = rendered_probe_audit_fixture(true, false);
 CHECK(vertical_only.aligned_padding_orientation(NativeAudit::PaddingOrientation::Vertical));
 CHECK_FALSE(vertical_only.aligned_padding_orientation(NativeAudit::PaddingOrientation::Horizontal));
 CHECK_FALSE(vertical_only.aligned_overlay_pixels());
 const auto horizontal_only = rendered_probe_audit_fixture(false, true);
 CHECK(horizontal_only.aligned_padding_orientation(NativeAudit::PaddingOrientation::Horizontal));
 CHECK_FALSE(horizontal_only.aligned_padding_orientation(NativeAudit::PaddingOrientation::Vertical));
 CHECK_FALSE(horizontal_only.aligned_overlay_pixels());
 auto stale_generation = rendered_probe_audit_fixture();
 stale_generation.transition_probe_slots.erase({7U, 2U});
 stale_generation.transition_probe_slots.emplace(std::pair{8U, 2U}, 11U);
 CHECK_FALSE(stale_generation.aligned_overlay_pixels());
 auto mismatched_slot = rendered_probe_audit_fixture();
 mismatched_slot.placeholder_slots.at(7U).clear();
 mismatched_slot.placeholder_slots.at(7U).emplace(3U, 11U);
 CHECK_FALSE(mismatched_slot.aligned_overlay_pixels());
 auto mismatched_compiled_index = rendered_probe_audit_fixture();
 mismatched_compiled_index.rendered_probe_slots.at({7U, 2U}) = 12U;
 CHECK_FALSE(mismatched_compiled_index.aligned_overlay_pixels());
 auto mismatched_orientation = rendered_probe_audit_fixture();
 mismatched_orientation.padding_orientations.at({7U, 2U}) = NativeAudit::PaddingOrientation::Horizontal;
 CHECK_FALSE(mismatched_orientation.aligned_overlay_pixels());
 auto mismatched_frame = rendered_probe_audit_fixture();
 mismatched_frame.rendered_probe_frames.at({7U, 2U}) = {0U};
 CHECK_FALSE(mismatched_frame.aligned_overlay_pixels());
 BrowserAudit browser;
 browser.surface_geometries.push_back({.presentation_revision = 70U, .source_revision = 50U, .width = 640.0, .height = 320.0});
 browser.surface_geometries.push_back({.presentation_revision = 71U, .source_revision = 51U, .width = 640.0, .height = 320.0});
 browser.surface_scales.emplace(std::pair{70U, 50U}, 1.0);
 browser.surface_scales.emplace(std::pair{71U, 51U}, 1.0);
 browser.surface_draws.emplace(70U);
 browser.surface_draws.emplace(71U);
 browser.explore_slots[9U].emplace(2U, 11U);
 browser.explore_slot_frames.emplace(9U, 50U);
 browser.explore_slots[10U].emplace(3U, 12U);
 browser.explore_slot_frames.emplace(10U, 51U);
 CHECK(browser.observed_frame_revision_for_slots({{2U, 11U}}, 50U));
 CHECK(browser.observed_frame_revision_for_slots({{3U, 12U}}, 51U));
 CHECK_FALSE(browser.observed_frame_revision_for_slots({{2U, 11U}}, 51U));
 CHECK_FALSE(browser.observed_frame_revision_for_slots({{3U, 11U}}, 50U));
 CHECK_FALSE(browser.observed_frame_revision_for_slots({{2U, 12U}}, 50U));
 browser.surface_draws.erase(70U);
 CHECK(browser.observed_frame_revision_for_slots({{2U, 11U}}, 50U));
 CHECK_FALSE(browser.rendered_frame_for_slots({{2U, 11U}}, 0U, 0U));
 CHECK(browser.rendered_frame_for_slots({{3U, 12U}}, 0U, 0U));
}
TEST_CASE("native probe joins retain strict ordinal ranges at maximum generation", "[workspace][audit]") {
 const auto generation = std::numeric_limits<std::uint64_t>::max();
 const auto key = std::pair{generation, std::uint64_t{2U}};
 NativeAudit audit;
 audit.placeholder_slots[generation].emplace(2U, 11U);
 audit.rendered_probe_slots[key] = 11U;
 audit.transition_probe_slots[key] = 11U;
 audit.rendered_probe_ordinals[key] = 3U;
 audit.transition_probe_ordinals[key] = 5U;
 audit.rendered_probe_slots[{generation - 1U, 2U}] = 99U;
 audit.reconcile_rendered_probes(generation);
 CHECK(audit.rendered_probe_frames.empty());
 audit.published_frames[generation] = {{3U, 30U}, {4U, 40U}, {5U, 50U}};
 audit.reconcile_rendered_probes(generation);
 CHECK(audit.rendered_probe_frames.empty());
 audit.published_frames[generation].insert(audit.published_frames[generation].begin(), {{1U, 10U}, {2U, 20U}});
 audit.reconcile_rendered_probes(generation);
 CHECK(audit.rendered_probe_frames.at(key) == std::vector<std::uint64_t>{20U});
 audit.published_frames[generation].insert(audit.published_frames[generation].end(), {{6U, 60U}, {7U, 70U}});
 audit.reconcile_rendered_probes(generation);
 CHECK(audit.rendered_probe_frames.at(key) == std::vector<std::uint64_t>{60U, 70U});
 CHECK(audit.rendered_probe_frames.size() == 1U);
 audit.patched_slots[generation][2U] = 12U;
 audit.reconcile_rendered_probes(generation);
 CHECK(audit.causal_failure == "rendered probe patch identity");
 CHECK(audit.rendered_probe_frames.at(key) == std::vector<std::uint64_t>{60U, 70U});
}
TEST_CASE("rendered slot queries share fixed and wildcard geometry admission", "[workspace][audit]") {
 BrowserAudit audit;
 const std::uint64_t source = GENERATE(50ULL, (1ULL << 53U) + 5U);
 const auto presentation = source + 4U, first_snapshot = source + 8U;
 const auto slot_record = [](std::uint64_t snapshot, std::uint64_t frame) {
  return nlohmann::json{{"event", "integration.explore_slot"}, {"a", std::to_string(snapshot)}, {"b", std::to_string(frame)}, {"c", 2U}, {"d", 11U}};
 };
 const std::map<std::uint64_t, std::uint64_t> slots{{2U, 11U}};
 for (std::uint64_t snapshot = first_snapshot; snapshot < first_snapshot + 3U; ++snapshot) audit.consume(slot_record(snapshot, source));
 REQUIRE(audit.bounds_valid);
 const auto key = std::pair{presentation, source};
 const auto dispatch = [&](std::uint64_t frame, std::uint64_t draw) {
  audit.consume(
   {{"event", "integration.surface_click_dispatched"}, {"control", kExploreGalleryControl}, {"detail", "real-canvas-pointer"}, {"a", std::to_string(frame)}, {"b", std::to_string(draw)}, {"c", "20.5"},
    {"d", "30.25"}});
 };
 audit.consume({{"event", "integration.surface_geometry"}, {"detail", "shader-viewport"}, {"a", presentation}, {"b", source}, {"c", 640.0}, {"d", 320.0}});
 audit.consume({{"event", "integration.surface_scale"}, {"a", presentation}, {"b", source}, {"c", "1.25"}, {"d", "1.25"}});
 audit.consume({{"event", "integration.explore_augmentation"}, {"detail", "enabled-rendered-seed-zero"}, {"a", first_snapshot - 1U}, {"b", first_snapshot}, {"c", source - 1U}, {"d", source}});
 REQUIRE(audit.augmentation_enabled);
 const auto augmented_frame = audit.augmentation_frames.at(0U);
 audit.consume({{"event", "integration.viewer_complete"}, {"a", presentation}, {"b", source}, {"c", 1U}});
 audit.consume({{"event", "integration.viewer_label_frame"}, {"detail", "exact-scene-product"}, {"a", presentation}, {"b", source}, {"c", 3U}, {"d", 0U}});
 REQUIRE(audit.viewer_complete);
 REQUIRE(audit.viewer_label_products.contains({3U, presentation}));
 audit.consume({{"event", "integration.surface_draw"}, {"detail", "draw"}, {"a", presentation - 1U}, {"b", source}});
 CHECK_FALSE(audit.surface_draws.contains(audit.viewer_presentation));
 CHECK_FALSE(audit.rendered_frame_for_slots(slots, augmented_frame, 0U));
 audit.consume({{"event", "integration.surface_draw"}, {"detail", "draw"}, {"a", presentation}, {"b", source}});
 CHECK(audit.surface_draws.contains(audit.viewer_presentation));
 CHECK(audit.rendered_frame_for_slots(slots, augmented_frame, 0U));
 audit.consume({{"event", "integration.explore_pointer_inverse"}, {"detail", "rendered-grid-slot"}, {"a", 2U}, {"b", 2U}, {"c", 11U}, {"d", first_snapshot}});
 audit.consume({{"event", "integration.explore_pointer_scheduled"}, {"a", std::to_string(source)}});
 dispatch(source - 1U, presentation);
 dispatch(source, presentation - 1U);
 CHECK_FALSE(audit.pointer_dispatched);
 dispatch(source, presentation);
 REQUIRE(audit.pointer_dispatched);
 audit.consume({{"event", "integration.explore_pointer_selected"}, {"detail", "selected-from-dispatched-pointer"}, {"a", first_snapshot}, {"b", 2U}, {"c", 11U}, {"d", 11U}});
 REQUIRE(audit.pointer_selected);
 CHECK(audit.pointer_frame_revision == source);
 audit.surface_redraw_counts[presentation] = 2U;
 for (const double scale : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(), 1.0}) {
  audit.surface_scales[key] = scale;
  for (const auto requested : std::array<std::uint64_t, 2>{0U, source}) {
   CHECK(audit.rendered_frame_for_slots(slots, requested, 2U) == (scale > 0.0));
   CHECK_FALSE(audit.rendered_frame_for_slots(slots, requested, 3U));
  }
 }
 audit.explore_slots[first_snapshot + 3U] = slots;
 audit.explore_slot_frames[first_snapshot + 3U] = 0U;
 audit.surface_geometries.push_back({.presentation_revision = presentation + 1U, .source_revision = 0U, .width = 640.0, .height = 320.0});
 audit.surface_scales[{presentation + 1U, 0U}] = 1.0;
 audit.surface_draws.insert(presentation + 1U);
 audit.surface_draws.erase(presentation);
 CHECK(audit.rendered_frame_for_slots(slots, 0U, 0U));
 CHECK_FALSE(audit.rendered_frame_for_slots(slots, source, 0U));
 audit.surface_draws.erase(presentation + 1U);
 audit.surface_draws.insert(presentation);
 CHECK_FALSE(audit.rendered_frame_for_slots(slots, source + 1U, 0U));
 CHECK_FALSE(audit.rendered_frame_for_slots({{2U, 12U}}, source, 0U));
 audit.surface_geometries.front().width = std::numeric_limits<double>::quiet_NaN();
 CHECK_FALSE(audit.rendered_frame_for_slots(slots, source, 0U));
 audit.surface_geometries.front().width = 640.0;
 audit.explore_gallery = {.x = 0.0, .y = 0.0, .width = 640.0, .height = 320.0};
 CHECK_FALSE(audit.rendered_frame_for_slots(slots, source, 0U));
 audit.square_atlas_frames.insert(key);
 audit.atlas_scaled_frames.insert(key);
 for (const double width : {639.0, 639.5, 640.0, 641.0}) {
  audit.surface_geometries.front().width = width;
  for (const auto requested : std::array<std::uint64_t, 2>{0U, source}) CHECK(audit.rendered_frame_for_slots(slots, requested, 0U) == (width > 639.0 && width < 641.0));
 }
 audit.consume(slot_record(first_snapshot, source - 1U));
 CHECK_FALSE(audit.bounds_valid);
}
TEST_CASE("browser compile metrics accept zero drops and require consistent progress", "[workspace][audit]") {
 const auto dropped = GENERATE(0U, 3U);
 const auto completed = GENERATE(0U, 4U);
 const nlohmann::json metrics{
  {"event", "integration.compile_metrics"}, {"control", "train.compile_dataset.progress"}, {"detail", "elapsed-eta-throughput-dropped"}, {"a", 2U}, {"b", completed == 0U ? 0U : 8U},
  {"c", completed == 0U ? 0U : 2U}, {"d", dropped}
 };
 BrowserAudit audit;
 audit.consume(metrics);
 CHECK_FALSE(audit.compile_metrics);
 audit.consume(
  {{"event", "integration.compile_progress"}, {"control", "train.compile_dataset.progress"}, {"detail", completed == 0U ? "planning" : "compiling"}, {"a", 1U}, {"b", completed}, {"c", 20U},
   {"d", dropped}});
 REQUIRE(audit.progress);
 audit.consume(metrics);
 CHECK(audit.compile_metrics);
 for (const auto* field : {"b", "c", "d"}) {
  auto inconsistent = metrics;
  inconsistent[field] = metrics.at(field).get<unsigned>() + 1U;
  audit.consume(inconsistent);
  CHECK_FALSE(audit.compile_metrics);
 }
}
TEST_CASE("browser audit exposes distinct integration phases for progress deadlines", "[workspace][audit]") {
 BrowserAudit audit;
 audit.consume({{"event", "integration.phase_progress"}, {"control", "startup"}, {"detail", "AwaitBootstrap"}});
 CHECK(audit.phase_progress_revision == 1U);
 CHECK(audit.phase_progress_class == "startup");
 CHECK(audit.phase_progress_name == "AwaitBootstrap");
 audit.consume({{"event", "integration.phase_progress"}, {"control", "startup"}, {"detail", "AwaitBootstrap"}});
 CHECK(audit.phase_progress_revision == 1U);
 audit.consume({{"event", "integration.phase_progress"}, {"control", "work"}, {"detail", "AwaitCompileCompletion"}});
 CHECK(audit.phase_progress_revision == 2U);
 CHECK(audit.phase_progress_class == "work");
 CHECK(audit.phase_progress_name == "AwaitCompileCompletion");
 audit.consume({{"event", "integration.explore_reopen_wait"}, {"a", 41U}});
 CHECK(audit.work_progress_revision == 1U);
 audit.consume({{"event", "integration.explore_reopen_wait"}, {"a", 41U}});
 CHECK(audit.work_progress_revision == 1U);
 audit.consume({{"event", "integration.explore_reopen_wait"}, {"a", 42U}});
 CHECK(audit.work_progress_revision == 2U);
 audit.consume({{"event", "integration.explore_reopen_draw"}, {"d", 9U}});
 CHECK(audit.work_progress_revision == 3U);
 audit.consume({{"event", "integration.explore_reopen_draw"}, {"d", 9U}});
 CHECK(audit.work_progress_revision == 3U);
 audit.consume({{"event", "integration.phase_progress"}, {"control", "unbounded"}, {"detail", "Unknown"}});
 CHECK_FALSE(audit.bounds_valid);
}
TEST_CASE("training progress joins native pass and measured bar across themes and widths", "[workspace][audit]") {
 BrowserAudit audit;
 std::array<nlohmann::json, 8> captures;
 for (unsigned index = 0; index < captures.size(); ++index) {
  const bool val = index % 2 != 0;
  const unsigned width = index >= 6 ? 200 : 400, completed = val ? 6 : 4, total = val ? 8 : 16;
  nlohmann::json facts{
   {"case", index}, {"saved", index == 2 || index == 3}, {"phase", val ? "Validate" : "Train"}, {"purpose", val ? "ScheduledValidation" : "None"}, {"weights", val ? "Ema" : "Ordinary"},
   {"scope", "Model"}, {"model", 0}, {"generation", 1}, {"sequence", val ? 9 : 3}, {"dark", index >= 4}, {"width", width}, {"height", 30}
  };
  auto& capture = captures[index];
  capture = {
   {"event", "integration.workflow.progress"}, {"control", "train.progress.bar"}, {"detail", facts.dump()}, {"a", completed}, {"b", static_cast<int>(total)}, {"c", width},
   {"d", width * completed / total}
  };
  if (val) {
   for (const auto* field : {"a", "b", "c", "d"}) capture[field] = capture[field].dump();
  }
  audit.consume(capture);
 }
 REQUIRE(audit.training_progress_complete());
 SECTION("malformed raw capture") {
  auto& capture = captures.front();
  auto facts = nlohmann::json::parse(capture.at("detail").get_ref<const std::string&>());
  SECTION("missing dark") { facts.erase("dark"); }
  SECTION("missing saved") { facts.erase("saved"); }
  SECTION("numeric flag") { facts["saved"] = 0; }
  SECTION("fractional case") { facts["case"] = 0.5; }
  SECTION("case larger than a 32-bit index") { facts["case"] = std::uint64_t{1} << 32; }
  SECTION("negative case") { facts["case"] = -1; }
  SECTION("wrong label type") { facts["phase"] = false; }
  SECTION("wrong geometry type") { facts["height"] = "30"; }
  SECTION("zero geometry") { facts["width"] = 0; }
  SECTION("wrong identity type") { facts["sequence"] = "3"; }
  SECTION("fractional identity") { facts["model"] = 0.5; }
  SECTION("negative identity") { facts["generation"] = -1; }
  SECTION("non-object detail") { facts = nlohmann::json::array(); }
  SECTION("wrong control type") { capture["control"] = true; }
  SECTION("fractional measurement") { capture["a"] = 4.5; }
  SECTION("malformed decimal measurement") { capture["c"] = "400px"; }
  capture["detail"] = facts.dump();
  BrowserAudit rejected;
  for (const auto& record : captures) REQUIRE_NOTHROW(rejected.consume(record));
  CHECK(rejected.invalid_progress_bar);
  CHECK(rejected.training_progress_bars.front().is_null());
  CHECK_FALSE(rejected.training_progress_complete());
 }
 SECTION("stale capture") {
  SECTION("another pass") { audit.training_progress_bars[3]["sequence"] = 10; }
  SECTION("stale rectangle") { audit.training_progress_bars[7]["width"] = 400; }
  SECTION("old pixels") { audit.training_progress_bars[5]["filled"] = 100; }
  SECTION("missing purpose") { audit.training_progress_bars[1]["purpose"] = "None"; }
  SECTION("wrong weights") { audit.training_progress_bars[5]["weights"] = "Ordinary"; }
  CHECK_FALSE(audit.training_progress_complete());
 }
}
TEST_CASE("workflow deadlines advance only for new native progress in the waiting step", "[workspace][audit]") {
 BrowserAudit audit;
 audit.consume({{"event", "integration.phase_progress"}, {"control", "work"}, {"detail", "Workflows(Trained)"}});
 nlohmann::json progress{{"event", "integration.workflow.operation_progress"}, {"control", "train.primary"}, {"detail", "Training"}, {"a", 1U}, {"b", 2U}};
 audit.consume(progress);
 CHECK(audit.work_progress_revision == 0U);
 progress["detail"] = "Trained";
 audit.consume(progress);
 CHECK(audit.work_progress_revision == 1U);
 audit.consume(progress);
 CHECK(audit.work_progress_revision == 1U);
 progress["b"] = 1U;
 audit.consume(progress);
 CHECK(audit.work_progress_revision == 1U);
 progress["b"] = 3U;
 audit.consume(progress);
 CHECK(audit.work_progress_revision == 2U);
 progress["control"] = "unrelated";
 progress["b"] = 4U;
 audit.consume(progress);
 CHECK(audit.work_progress_revision == 2U);
}
// Configured inventory: primary + DPI + two destructive terminals + four
// startup-latched faults + two quiet paths + model workflows = 11 H2D lifetimes. Optional GDR
// adds one focused lifetime. The former matrix used 23 per transport (46
// with GDR), recompiling/relaunching ordinary coverage for each case.
TEST_CASE("rendered_probe_audit_rejects_mismatched_identity", "[workspace_wayland_integration][rendered_probe_audit]") { rendered_probe_audit_rejects_mismatched_identity(); }
[[nodiscard]] nlohmann::json native_surface_record(const char* event, const std::uint64_t low = 12U) {
 const std::string_view name{event};
 const bool copying = name.starts_with("presentation.source_borrow.") || name == "presentation.source.read_submitted";
 const bool source_control = name.starts_with("presentation.source.") && !copying;
 return {
  {"kind", "gui_runtime"}, {"event", event}, {"sequence", 7U}, {"surface_high", 11U}, {"surface_low", source_control ? low + 1000U : low}, {"selection_generation", 19U}, {"frame_revision", 23U},
  {"capacity_width", 64U}, {"capacity_height", 32U}, {"condition", 2U}, {"outcome", name == "presentation.source.read_submitted" ? 0U : 1U}, {"value", copying ? 0U : 1U}, {"source_revision", 23U},
  {"source_session", 1U}, {"source_width", 64U}, {"source_height", 32U}, {"workspace_source_high", 11U}, {"workspace_source_low", low + 1000U}, {"workspace_allocation", low + 2000U},
  {"workspace_bytes", 8192U}, {"workspace_pitch", 256U}, {"workspace_width", 64U}, {"workspace_height", 32U}, {"direct_sampling", false}, {"allocation_generation", 7U},
  {"presentation_revision", copying ? 0U : 1U}, {"transfer_sequence", copying ? 0U : 1U}, {"metadata_bytes", 128U}, {"metadata_fingerprint", "819de48387b34f29"}, {"timeline_ready", copying ? 0U : 1U},
  {"trace_id", 31U}, {"span_id", 31U},
  {"span_outcome", static_cast<std::uint64_t>(
                    std::string_view{event}.ends_with(".completed") ? mmltk::controller::contracts::DiagnosticSpanOutcome::Success : mmltk::controller::contracts::DiagnosticSpanOutcome::Unspecified)}
 };
}
[[nodiscard]] nlohmann::json browser_surface_record(const char* event, const std::uint64_t low = 12U, const bool direct = false) {
 const std::string_view name{event};
 static std::uint64_t next_draw = 0U;
 static std::unordered_map<std::uint64_t, std::uint64_t> current_draw;
 if (name == "iced.surface.sample_draw_selected") current_draw[low] = ++next_draw;
 return {
  {"event", event}, {"draw_identity", current_draw[low]}, {"surface", SurfaceAudit::native_identity(native_surface_record("", name.starts_with("firefox.workspace.source.") ? low + 1000U : low))},
  {"source", SurfaceAudit::native_identity(native_surface_record("", low + 1000U))}, {"arena", SurfaceAudit::native_identity(native_surface_record("", low))}, {"workspace_allocation", low + 2000U},
  {"command_buffer", "0x3"}, {"copy_width", direct ? 0U : 64U}, {"copy_height", direct ? 0U : 32U}, {"copy_layer", 0U}, {"direct_sampling", direct}, {"layer", 0U}, {"slot", 0U},
  {"content_session", 1U}, {"content_sequence", 23U}, {"content_width", 64U}, {"content_height", 32U}, {"transfer_sequence", 1U}, {"metadata_bytes", 128U},
  {"metadata_fingerprint", "819de48387b34f29"}, {"timeline_ready", 1U}, {"timeline_release", 2U}, {"requested_surface", SurfaceAudit::native_identity(native_surface_record("", low))}, {"width", 64U},
  {"height", 32U}, {"frame_revision", 23U}, {"presentation_revision", 1U}, {"outcome", "claimed"}
 };
}
[[nodiscard]] nlohmann::json release_only_record(const char* event) {
 auto record = browser_surface_record(event);
 record.erase("layer");
 record.erase("slot");
 return record;
}
void complete_surface_draw(SurfaceAudit& audit) {
 for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded", "iced.surface.draw_submitted", "iced.frame.draw_settled"}) audit.browser(browser_surface_record(event));
}
void retire_surface_source(SurfaceAudit& audit) {
 for (const auto* event : {"presentation.source.withdrawal", "presentation.source.retirement"}) audit.native(native_surface_record(event));
 for (const auto* event : {"firefox.workspace.source.withdrawal", "firefox.workspace.source.retired"}) audit.browser(browser_surface_record(event));
}
void settle_surface_scenario(SurfaceAudit& audit) {
 REQUIRE(audit.evidence_settled());
 audit.SettleScenario();
 CHECK(audit.surfaces.empty());
}
auto direct_native_records(SurfaceAudit& audit, bool direct) {
 return [&audit, direct](const char* event) {
  auto record = native_surface_record(event);
  record["direct_sampling"] = direct;
  audit.native(record);
 };
}
constexpr std::array native_surface_events{
 "presentation.arena.advertised", "presentation.admission.enqueued", "presentation.admission.written", "presentation.import.outcome", "presentation.source.admission.enqueued",
 "presentation.source.admission.written", "presentation.source.ready", "presentation.source_borrow.started", "presentation.source_borrow.completed", "presentation.source.read_submitted",
 "presentation.ready_sync.started", "presentation.ready_sync.completed", "presentation.frame.edge", "presentation.release_wait.started", "presentation.release_wait.completed",
 "presentation.active.withdrawal", "presentation.retirement"
};
constexpr std::array browser_surface_events{
 "firefox.workspace.admitted", "iced.surface.texture_create", "firefox.workspace.claim_outcome", "firefox.workspace.registry_inserted", "firefox.workspace.import_ready_emitted",
 "firefox.workspace.ready", "firefox.workspace.source.admitted", "firefox.workspace.source.claim_outcome", "firefox.workspace.source.ready", "firefox.workspace.frame_forwarded",
 "firefox.workspace.frame_dispatched", "firefox.workspace.copy_completed", "iced.surface.sample_acquired", "iced.surface.sample_draw_selected", "iced.surface.draw_encoded",
 "iced.surface.draw_submitted", "iced.frame.draw_settled", "firefox.workspace.withdrawal", "iced.frame.sample_released", "iced.surface.texture_destroyed", "firefox.workspace.retired"
};
constexpr std::size_t browser_live_stages = 17U;
TEST_CASE("Persistent screen audits retain exact sampled draws and physical capacity retries", "[workspace][audit]") {
 SurfaceAudit audit;
 audit.stream_history = true;
 // Keep the same callbacks for two publications in an ordinary resident audit.
 SurfaceAudit resident;
 bool observe_resident = true;
 ScreenAudit screen;
 BrowserAudit frontend;
 frontend.retain_surface_reports = false;
 constexpr auto control = "workflow.visual.workspace";
 constexpr auto content_session = controller::presentation_source_session(controller::PresentationSourceKind::Live);
 constexpr std::uint64_t count = kAcceptanceRecordLimit + 64;
 constexpr unsigned accepted = 3;
 const auto sampled = [&](std::uint64_t frame) { return frame == 2 || frame == count; };
 const auto id = SurfaceAudit::native_identity(native_surface_record(""));
 std::size_t peak_resident = 0;
 const auto measure_history = [&] {
  const auto& state = audit.surfaces.at(id);
  peak_resident = std::max(peak_resident, state.source_steps.size() + state.reads.size() + state.failed_source_operations.size() + state.publication_steps.size() + state.failed_publications.size() +
                                           state.ended_spans.size() + state.publications.size() + state.transfers.size() + state.receipts.size() + state.custody.size() + state.samples.size() +
                                           state.draw_indices.size() + audit.draws.size());
 };
 const auto consume_native = [&](const nlohmann::json& record) {
  frontend.consume_native_gpu(record);
  screen.native(record);
  audit.native(record);
  measure_history();
  if (observe_resident) resident.native(record);
 };
 const auto consume_browser = [&](const nlohmann::json& record) {
  frontend.consume(record);
  audit.browser(record);
  measure_history();
  if (observe_resident) {
   // Keep the original stream position for acquisition and draw evidence.
   resident.browser_ordinal = audit.browser_ordinal - 1;
   resident.browser(record);
  }
  screen.browser(record, audit);
 };
 for (std::size_t i = 0; i < 7; ++i) consume_native(native_surface_record(native_surface_events[i]));
 for (std::size_t i = 0; i < 9; ++i) consume_browser(browser_surface_record(browser_surface_events[i]));
 const auto native_record = [&](std::uint64_t frame, unsigned attempt, std::size_t stage, bool failed = false) {
  auto record = native_surface_record(native_surface_events[stage]);
  const auto transfer = frame * 4 + attempt;
  record["source_session"] = content_session;
  record["metadata_bytes"] = 128U + attempt + frame;
  record["source_revision"] = record["frame_revision"] = frame;
  record["trace_id"] = transfer;
  record["span_id"] = transfer * 16 + stage;
  if (stage >= 10) {
   record["value"] = record["presentation_revision"] = frame;
   record["transfer_sequence"] = transfer;
   record["timeline_ready"] = 2 * transfer - 1;
  }
  if (failed) record["span_outcome"] = std::to_underlying(controller::contracts::DiagnosticSpanOutcome::Exception);
  return record;
 };
 const auto browser_record = [&](std::uint64_t frame, const char* event) {
  auto record = std::string_view(event).contains("release_only") ? release_only_record(event) : browser_surface_record(event);
  record["control"] = control;
  record["content_session"] = content_session;
  record["metadata_bytes"] = 128U + accepted + frame;
  record["content_sequence"] = record["frame_revision"] = record["presentation_revision"] = frame;
  const auto transfer = frame * 4 + accepted;
  record["transfer_sequence"] = transfer;
  record["timeline_ready"] = 2 * transfer - 1;
  record["timeline_release"] = 2 * transfer;
  return record;
 };
 mmltk::testsupport::ScopedTempDir logs{"mmltk-long-screen-audit"};
 const auto path = logs.path() / "application.log";
 std::ofstream application{path};
 application << nlohmann::json{{"event", "live.screen.format"}, {"session", 41U}, {"format_epoch", 1U}, {"dma", false}, {"fourcc", 23U}} << '\n';
 const auto producer = [&](std::uint64_t frame) {
  // Closed failed borrows and ready synchronizations coexist with a
  // replaceable first offer, then the physical transfer actually acquired.
  for (unsigned attempt = 0; attempt <= accepted; ++attempt) {
   const std::size_t end = attempt == 0 ? 8 : attempt == 1 ? 11 : attempt == 2 ? 12 : frame == 1 ? 13 : 14;
   for (std::size_t stage = 7; stage <= end; ++stage) consume_native(native_record(frame, attempt, stage, attempt < 2 && stage == end));
  }
  consume_native({{"owner", "live"}, {"event", "frame.completed"}, {"sequence", frame}, {"detail", 41U}, {"value", frame}});
  application << nlohmann::json{{"event","live.screen.delivered"},{"session",41U},{"sequence",frame},{"physical_generation",1U},{"format_epoch",1U}} << '\n'
              << nlohmann::json{{"event","live.screen.input"},{"session",41U},{"frame",frame},{"preview",false},{"sequence",frame},{"physical_generation",1U},{"format_epoch",1U},{"fourcc",23U},{"transport","shm"}} << '\n'
              << nlohmann::json{{"event","live.screen.transfer"},{"session",41U},{"frame",frame},{"stage","settle"},{"code",0}} << '\n'
              << nlohmann::json{{"event","live.screen.published"},{"session",41U},{"frame",frame},{"revision",frame},{"generation",0U},{"committed_ns",frame+100}} << '\n';
 };
 const auto receiver = [&](std::uint64_t frame) {
  if (frame % 257 == 0) {
   consume_browser(browser_record(frame, "firefox.workspace.release_only_submitted"));
   consume_browser(browser_record(frame, "firefox.workspace.release_only_completed"));
   return;
  }
  // Frame 101 is dispatched and released before Iced acquires its metadata.
  for (std::size_t stage = 9; stage <= (frame == 101 ? 11U : 12U); ++stage) consume_browser(browser_record(frame, browser_surface_events[stage]));
  if (frame == 100) {
   for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded", "iced.frame.draw_abandoned"}) consume_browser(browser_record(frame, event));
  }
  if (sampled(frame) || frame % 256 == 0) {
   for (std::size_t stage = 13; stage < browser_live_stages; ++stage) consume_browser(browser_record(frame, browser_surface_events[stage]));
   if (sampled(frame))
    consume_browser(
     {{"event", "integration.screen.draw"}, {"stage", "Applied"}, {"control", control}, {"input", frame}, {"product", frame}, {"session", 41U}, {"presentation", frame},
      {"graphics", browser_record(frame, "")}});
  }
  consume_browser(browser_record(frame, "iced.frame.sample_released"));
  for (const auto& [event, detail] :
   {std::pair{"integration.surface_draw", "draw"}, std::pair{"integration.surface_draw", "redraw"}, std::pair{"integration.surface_draw_ordinal", ""}, std::pair{"integration.surface_scale", ""},
    std::pair{"integration.surface_geometry", "shader-viewport"}, std::pair{"integration.surface_container", "rendered-contain-container"},
    std::pair{"integration.surface_content", "exported-native-frame"}}) {
   consume_browser({{"event", event}, {"detail", detail}, {"a", frame}, {"b", frame}, {"c", 1U}, {"d", 1U}});
  }
 };
 auto& state = audit.surfaces.at(id);
 const bool browser_first = GENERATE(false, true);
 for (const bool first : {true, false}) {
  for (std::uint64_t frame = 1; frame <= count; ++frame) {
   observe_resident = frame == 100 || frame == 101;
   if (first == browser_first)
    receiver(frame);
   else
    producer(frame);
   if (!audit.failure.empty()) FAIL(audit.failure);
  }
  if (first) {
   CHECK((browser_first ? state.archived_missing_transfers : state.archived_missing_receipts) > 0);
   CHECK_FALSE(resident.evidence_settled());
  }
  CHECK_FALSE(audit.evidence_settled());
 }
 CHECK(peak_resident < 1024U);
 observe_resident = false;
 REQUIRE(resident.evidence_settled());
 audit.compact(id, state);
 CHECK(state.publications.size() < 8);
 CHECK(state.transfers.size() < 8);
 CHECK(state.receipts.size() < 8);
 CHECK(state.source_steps.empty());
 CHECK(state.failed_source_operations.empty());
 CHECK(state.failed_publications.empty());
 CHECK(state.ended_spans.empty());
 const auto failed_borrow = native_record(100, 0, 8, true);
 const auto archived_span = state.history->read({5, scalar(failed_borrow, "span_id"), 0});
 REQUIRE(archived_span);
 CHECK(*archived_span == failed_borrow.at("span_outcome"));
 CHECK(state.archived_attempts >= count * 3 - 8);
 REQUIRE(frontend.atlas_draws.valid);
 CHECK(frontend.atlas_draws.acquisitions.empty());
 CHECK(frontend.surface_draws.empty());
 CHECK(frontend.surface_redraws.empty());
 CHECK(frontend.surface_redraw_counts.empty());
 CHECK(frontend.surface_scales.empty());
 CHECK(frontend.surface_geometries.empty());
 CHECK(frontend.surface_containers.empty());
 CHECK(frontend.surface_contents.empty());
 CHECK(frontend.bounds_valid);
 REQUIRE_FALSE(frontend.failed_before_termination());
 consume_native(native_record(1, accepted, 14));
 REQUIRE(audit.evidence_settled());
 REQUIRE(audit.draws.size() == 2);
 REQUIRE(audit.settled_draw(audit.draws.front()) != nullptr);
 application.close();
 ScreenApplicationLog log;
 log.observe(path);
 screen.read_application(log);
 REQUIRE(screen.join_failure(audit, false).empty());
 consume_browser({{"event", "firefox.workspace.channel_terminal"}, {"terminal", "protocol_failure"}});
 REQUIRE(frontend.failed_before_termination());
 // Restore only the addressed publication and compare it with the original
 // observations. The failed synchronization and the unused offer have separate transfers.
 auto restored = audit;
 auto& replay = restored.surfaces.at(id);
 const auto& original = resident.surfaces.at(id);
 for (const auto frame : {101U, 100U}) {
  REQUIRE_FALSE(replay.custody.contains(frame));
  for (unsigned attempt : {accepted, 1U, 2U}) {
   const auto key = std::pair<std::uint64_t, std::uint64_t>{frame, frame * 4 + attempt};
   restored.restore_publication(replay, frame, key.second);
   CHECK(replay.transfers.at(key) == original.transfers.at(key));
   CHECK(replay.publication_steps.at(key) == original.publication_steps.at(key));
   CHECK(replay.failed_publications.contains(key) == original.failed_publications.contains(key));
  }
  const auto& custody = replay.custody.at(frame);
  CHECK(custody == original.custody.at(frame));
  CHECK(custody.acquired == (frame == 100));
  CHECK(custody.released);
  CHECK(custody.abandoned == (frame == 100 ? 1U : 0U));
 }
 CHECK(restored.evidence_settled());
 // A late retry on the failed borrow may publish another unused offer. Its
 // subsequent release acquires a new obligation for that distinct attempt.
 auto retried = audit;
 auto memory_retry = resident;
 for (std::size_t stage = 7; stage <= 14; ++stage) {
  const auto record = native_record(100, 0, stage);
  retried.native(record);
  memory_retry.native(record);
  REQUIRE(memory_retry.failure.empty());
  CHECK(retried.failure == memory_retry.failure);
  CHECK(retried.evidence_settled() == memory_retry.evidence_settled());
  if (stage == 12) CHECK(retried.evidence_settled());
 }
 CHECK_FALSE(retried.evidence_settled());
 // Both audits must report the same failure on each independent late callback.
 const auto rejects = [&](auto observe, const nlohmann::json& record) {
  auto late = audit;
  auto memory = resident;
  (late.*observe)(record);
  (memory.*observe)(record);
  REQUIRE_FALSE(memory.failure.empty());
  CHECK(late.failure == memory.failure);
 };
 rejects(&SurfaceAudit::native, native_record(100, accepted, 14));        // duplicate closed release
 rejects(&SurfaceAudit::native, native_record(100, accepted, 14, true));  // failed physical release
 rejects(&SurfaceAudit::native, native_record(100, 0, 8));                // successful end after failed borrow
 rejects(&SurfaceAudit::native, native_record(100, 1, 11));               // successful end after failed ready
 rejects(&SurfaceAudit::native, native_record(100, 2, 12));               // duplicate initial offer
 auto changed = native_record(100, 2, 13);
 changed["workspace_allocation"] = 99U;
 rejects(&SurfaceAudit::native, changed);
 auto wrong = browser_record(100, "firefox.workspace.copy_completed");
 wrong["transfer_sequence"] = 100U * 4 + 2;
 rejects(&SurfaceAudit::browser, wrong);
 rejects(&SurfaceAudit::browser, browser_record(101, "iced.frame.sample_released"));
 rejects(&SurfaceAudit::browser, browser_record(100, "iced.surface.sample_draw_selected"));
}
auto record_source_transfer(SurfaceAudit& audit, const bool acquired = true, const bool direct = false) {
 const auto native = direct_native_records(audit, direct);
 for (std::size_t stage = 0U; stage < (acquired ? 15U : 13U); ++stage) native(native_surface_events[stage]);
 for (std::size_t stage = 0U; stage < 9U; ++stage) audit.browser(browser_surface_record(browser_surface_events[stage], 12U, direct));
 return native;
}
void record_unsettled_source_read(SurfaceAudit& audit, const bool direct, const bool dispatched) {
 record_source_transfer(audit, false, direct);
 for (std::size_t stage = 9U; stage < browser_live_stages; ++stage) {
  const std::string_view event{browser_surface_events[stage]};
  if (event == "firefox.workspace.copy_completed" || (!dispatched && event == "firefox.workspace.frame_dispatched")) continue;
  audit.browser(browser_surface_record(browser_surface_events[stage], 12U, direct));
 }
}
void record_receiver_withdrawal(SurfaceAudit& audit) {
 for (std::size_t index = 0U; index < 6U; ++index) audit.browser(browser_surface_record(browser_surface_events[index]));
 audit.browser(browser_surface_record("iced.surface.pending_discarded"));
 audit.browser(browser_surface_record("firefox.workspace.withdrawal"));
 audit.browser(browser_surface_record("iced.surface.import_dropped"));
 audit.browser(browser_surface_record("iced.surface.texture_destroyed"));
 audit.browser(browser_surface_record("firefox.workspace.retired"));
}
TEST_CASE("unsampled arena retirement joins native and Firefox physical ownership", "[workspace][audit]") {
 const std::string fault =
  GENERATE("complete", "native-admission", "browser-admission", "dimensions", "native-withdrawal", "browser-withdrawal", "native-retirement", "browser-retirement", "failed-retirement");
 CAPTURE(fault);
 SurfaceAudit audit;
 for (std::size_t stage = 0U; stage < 4U; ++stage)
  if (fault != "native-admission" || stage != 2U) audit.native(native_surface_record(native_surface_events[stage]));
 for (std::size_t stage = 0U; stage < 6U; ++stage) {
  if (stage == 1U || (fault == "browser-admission" && stage == 4U)) continue;
  auto record = browser_surface_record(browser_surface_events[stage]);
  if (fault == "dimensions") record["width"] = 65U;
  audit.browser(record);
 }
 if (fault != "native-withdrawal") audit.native(native_surface_record("presentation.candidate.withdrawal"));
 if (fault != "browser-withdrawal") audit.browser(browser_surface_record("firefox.workspace.drop_received"));
 if (fault != "native-retirement") {
  auto retirement = native_surface_record("presentation.retirement");
  if (fault == "failed-retirement") retirement["outcome"] = 0U;
  audit.native(retirement);
 }
 if (fault != "browser-retirement") audit.browser(browser_surface_record("firefox.workspace.retired"));
 if (fault == "complete") {
  CHECK(audit.joined_failure().empty());
  CHECK(audit.evidence_settled());
  audit.SettleScenario();
  CHECK(audit.surfaces.empty());
  SurfaceAudit unclaimed;
  for (std::size_t stage = 0U; stage < 3U; ++stage) unclaimed.native(native_surface_record(native_surface_events[stage]));
  unclaimed.browser(browser_surface_record("firefox.workspace.admitted"));
  CHECK_FALSE(unclaimed.joined_failure().empty());
  unclaimed.native({{"event", "shutdown.requested"}});
  CHECK_FALSE(unclaimed.joined_failure().empty());
  unclaimed.native(native_surface_record("presentation.retirement"));
  CHECK_FALSE(unclaimed.joined_failure().empty());
  unclaimed.browser({{"event", "firefox.workspace.channel_terminal"}, {"terminal", "orderly_bridge_close"}});
  CHECK_FALSE(unclaimed.joined_failure().empty());
  unclaimed.native({{"event", "shutdown.firefox_terminal"}});
  REQUIRE(unclaimed.joined_failure().empty());
  const auto id = SurfaceAudit::native_identity(native_surface_record(""));
  auto missing_retirement = unclaimed;
  missing_retirement.surfaces.at(id).native_retired = false;
  CHECK_FALSE(missing_retirement.joined_failure().empty());
  auto mismatched = unclaimed;
  mismatched.surfaces.at(id).browser_width += 1U;
  CHECK_FALSE(mismatched.joined_failure().empty());
  auto claimed = unclaimed;
  claimed.browser(browser_surface_record("firefox.workspace.claim_outcome"));
  CHECK_FALSE(claimed.joined_failure().empty());
  auto textured = unclaimed;
  textured.browser(browser_surface_record("iced.surface.texture_create"));
  CHECK_FALSE(textured.joined_failure().empty());
 } else {
  CHECK_FALSE(audit.joined_failure().empty());
 }
}
TEST_CASE("Image metadata stays paired with its acquired pixels through retained draws", "[workspace][audit]") {
 SurfaceAudit audit;
 record_source_transfer(audit);
 for (std::size_t stage = 9U; stage < browser_live_stages; ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 REQUIRE(audit.evidence_settled());
 audit.SettleScenario();
 for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded", "iced.surface.draw_submitted", "iced.frame.draw_settled"}) audit.browser(browser_surface_record(event));
 // CLEANUP-IGNORE: Evidence settlement and lookup expose different custody, metadata and release-only audit outcomes; the audit and key factories are already shared.
 REQUIRE(audit.evidence_settled());
 const auto& surface = audit.surfaces.at(SurfaceAudit::native_identity(native_surface_record("")));
 REQUIRE(surface.custody.at(1U).metadata.has_value());
 CHECK(surface.custody.at(1U).metadata == surface.transfers.at({1U, 1U}).metadata);
 CHECK(surface.custody.at(1U).settled == 2U);
}
TEST_CASE("exact draw submission survives non-FIFO encoder settlement", "[workspace][audit]") {
 SurfaceAudit audit;
 for (const auto* event : native_surface_events) audit.native(native_surface_record(event));
 for (std::size_t stage = 0U; stage < browser_live_stages - 1U; ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 const auto submitted_identity = audit.draws.front().identity;
 audit.SettleScenario();
 REQUIRE(audit.draws.size() == 1U);
 // The older encoder entered the queue. A later encoder of the same
 // publication is abandoned before the older work-done callback arrives.
 for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded", "iced.frame.draw_abandoned"}) audit.browser(browser_surface_record(event));
 auto settled = browser_surface_record("iced.frame.draw_settled");
 settled["draw_identity"] = submitted_identity;
 audit.browser(settled);
 for (std::size_t stage = browser_live_stages; stage < browser_surface_events.size(); ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 REQUIRE(audit.joined_failure().empty());
 REQUIRE(audit.draws.size() == 2U);
 CHECK(audit.draws[0].submitted > audit.draws[0].encoded);
 CHECK(audit.draws[0].settled > audit.draws[0].submitted);
 CHECK_FALSE(audit.draws[0].abandoned);
 CHECK(audit.draws[1].submitted == 0U);
 CHECK(audit.draws[1].abandoned);
}
TEST_CASE("draw submission requires exact encoded identity and live custody", "[workspace][audit]") {
 const std::string fault = GENERATE("complete", "width", "height", "requested", "publication", "before-encoding", "after-settlement", "duplicate", "draw-identity");
 CAPTURE(fault);
 SurfaceAudit audit;
 record_source_transfer(audit);
 for (std::size_t stage = 9U; stage < browser_live_stages - 2U; ++stage)
  if (fault != "before-encoding" || std::string_view{browser_surface_events[stage]} != "iced.surface.draw_encoded") audit.browser(browser_surface_record(browser_surface_events[stage]));
 if (fault == "after-settlement") audit.browser(browser_surface_record("iced.frame.draw_abandoned"));
 auto submitted = browser_surface_record("iced.surface.draw_submitted");
 if (fault == "width" || fault == "height") submitted.erase(fault);
 if (fault == "requested") submitted["requested_surface"] = "";
 if (fault == "publication") submitted["presentation_revision"] = 2U;
 if (fault == "draw-identity") submitted.erase("draw_identity");
 audit.browser(submitted);
 if (fault == "duplicate") audit.browser(submitted);
 CHECK(audit.failure.empty() == (fault == "complete"));
}
TEST_CASE("screen samples join the physical submission, Live input and all provider calls", "[workspace][audit]") {
 const std::string fault = GENERATE("complete", "long-session", "foreign-surface", "foreign-product", "foreign-source", "slot", "unsettled-redraw", "undrawn-preview-call", "undrawn-refusal",
  "failed-transfer", "foreign-buffer", "foreign-format", "missing-commit", "foreign-commit", "duplicate-commit", "conflicting-commit");
 CAPTURE(fault);
 SurfaceAudit surfaces;
 ScreenAudit screen;
 const auto session = controller::presentation_source_session(controller::PresentationSourceKind::Live);
 constexpr std::uint64_t revision = (1ULL << 53U) + 1U;
 const auto other_revision = fault == "foreign-surface" ? revision : revision - 1U;
 constexpr auto control = "workflow.visual.workspace";
 const auto browser_record = [&](const char* event, std::uint64_t arena) {
  auto record = browser_surface_record(event, arena);
  record["control"] = arena == 12U ? control : "other.widget";
  record["frame_revision"] = record["content_sequence"] = arena == 12U ? revision : other_revision;
  record["content_session"] = session;
  return record;
 };
 // Admit both GPU images in the independent browser stream first. Use a
 // repeated draw of the same image so an older settlement cannot satisfy it.
 for (const auto arena : {12U, 13U})
  for (std::size_t stage = 0; stage < browser_live_stages; ++stage) surfaces.browser(browser_record(browser_surface_events[stage], arena));
 for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded", "iced.surface.draw_submitted"}) surfaces.browser(browser_record(event, 12U));
 auto graphics = browser_record("", fault == "foreign-surface" ? 13U : 12U);
 if (fault == "foreign-source") graphics["source"] = browser_record("", 13U).at("source");
 if (fault == "slot") graphics["slot"] = 1U;
 screen.browser({{"event", "integration.screen.draw"}, {"stage", "Applied"}, {"control", control}, {"input", revision}, {"product", fault == "foreign-product" ? revision - 1U : revision},
                 {"session", 41U}, {"presentation", 1U}, {"graphics", graphics}},
  surfaces);
 if (fault != "unsettled-redraw") surfaces.browser(browser_record("iced.frame.draw_settled", 12U));
 for (const auto arena : {12U, 13U}) {
  for (std::size_t i = 0; i < 15U; ++i) {
   auto native = native_surface_record(native_surface_events[i], arena);
   native["source_session"] = session;
   native["source_revision"] = native["frame_revision"] = arena == 12U ? revision : other_revision;
   surfaces.native(native);
  }
 }
 INFO(surfaces.failure);
 REQUIRE(surfaces.failure.empty());
 if (fault == "long-session") {
  for (unsigned frame = 1; frame <= kAcceptanceRecordLimit + 17; ++frame) screen.native({{"owner", "live"}, {"event", "frame.completed"}, {"sequence", frame}, {"detail", 41U}, {"value", frame}});
 }
 screen.native({{"owner", "live"}, {"event", "frame.completed"}, {"sequence", revision}, {"detail", 41U}, {"value", 7U}});
 if (fault == "foreign-commit") screen.native({{"owner", "live"}, {"event", "frame.completed"}, {"sequence", revision - 1}, {"detail", 41U}, {"value", 11U}});
 mmltk::testsupport::ScopedTempDir logs{"mmltk-screen-audit"};
 const auto path = logs.path() / "application.log";
 const unsigned delivered_sequence = fault == "long-session" ? kAcceptanceRecordLimit + 31 : 3U;
 const auto input = [&](unsigned frame, bool preview) {
  return nlohmann::json{
   {"event", "live.screen.input"}, {"session", 41U}, {"frame", frame}, {"preview", preview}, {"sequence", delivered_sequence}, {"format_epoch", 1U}, {"physical_generation", 1U}, {"fourcc", 23U},
   {"transport", "shm"}
  };
 };
 const auto provider = [](unsigned frame, unsigned terminal) {
  return nlohmann::json{{"event", "live.screen.model_input"}, {"session", 41U}, {"frame", frame}, {"generation", 12U}, {"terminal", terminal}};
 };
 // The old rotation includes an unadmitted attempt. The newer input owns
 // this frame, and an independent older undrawn preview remains auditable.
 std::ofstream{logs.path() / "application.12.log"} << input(7, true) << '\n' << input(9, true) << '\n';
 if (fault == "long-session") {
  std::ofstream extra{logs.path() / "application.10.log"};
  for (unsigned seq = 10; seq < kAcceptanceRecordLimit + 30; ++seq)
   extra << nlohmann::json{{"event", "live.screen.delivered"}, {"session", 41U}, {"sequence", seq}, {"format_epoch", 1U}, {"physical_generation", 1U}} << '\n';
 }
 std::ofstream{logs.path() / "application.7.log"} << input(7, false) << '\n';
 std::ofstream{logs.path() / "application.previous.log"} << provider(9, 0) << '\n';
 {
  std::ofstream output{path};
  output << nlohmann::json{{"event", "live.screen.format"}, {"session", 41U}, {"format_epoch", fault == "foreign-format" ? 8U : 1U}, {"dma", false}, {"fourcc", 23U}} << '\n';
  output << nlohmann::json{{"event", "live.screen.delivered"}, {"session", 41U}, {"sequence", fault == "foreign-buffer" ? 8U : delivered_sequence}, {"physical_generation", 1U}, {"format_epoch", 1U}}
         << '\n';
  output << nlohmann::json{{"event", "live.screen.transfer"}, {"session", 41U}, {"frame", 7U}, {"stage", "settle"}, {"code", fault == "failed-transfer" ? 1 : 0}} << '\n';
  auto commit = nlohmann::json{{"event", "live.screen.published"}, {"session", 41U}, {"frame", 7U}, {"revision", revision}, {"generation", 12U}, {"committed_ns", 100U}};
  if (fault == "foreign-commit") {
   output << input(11U, false) << '\n' << provider(11U, 0) << '\n';
   output << nlohmann::json{{"event", "live.screen.transfer"}, {"session", 41U}, {"frame", 11U}, {"stage", "settle"}, {"code", 0}} << '\n';
   commit["frame"] = 11U;
  }
  if (fault != "missing-commit") output << commit << '\n';
  if (fault == "duplicate-commit" || fault == "conflicting-commit") {
   if (fault == "conflicting-commit") commit["committed_ns"] = 101U;
   output << commit << '\n';
  }
  output << provider(7, 0) << '\n';
  if (fault == "undrawn-preview-call" || fault == "undrawn-refusal") output << provider(9, fault == "undrawn-refusal" ? 1 : 0) << '\n';
 }
 ScreenApplicationLog retained;
 retained.observe(path);
 if (fault == "long-session") {
  // The logger only retains one numbered sibling here. The sampled input
  // and original format survive rotation while later measurements arrive.
  for (unsigned rotation = 0; rotation < 8; ++rotation) {
   std::filesystem::rename(path, logs.path() / "application.1.log");
   std::ofstream{path} << provider(7, 0) << '\n';
   retained.observe(path);
  }
 }
 screen.read_application(retained);
 const auto failure = screen.join_failure(surfaces, true);
 INFO(failure);
 CHECK(failure.empty() == (fault == "complete" || fault == "long-session"));
}
TEST_CASE("Screen measurement joins each producer tick to its original PTS, accepted input and usable GPU frame", "[workspace][audit]") {
 using Json = nlohmann::json;
 const std::string fault = GENERATE("none", "missing-ready", "missing-delivery", "no-deliveries", "wrong-producer", "fallback-clock", "callback-order", "late", "missed-tick", "wrong-input",
  "carried-in", "crossing-start", "no-predecessor", "model-tail", "cancelled-tail", "refused-tail", "failed-tail", "unobserved-tail", "earlier-input-tail", "model-foreign", "model-unknown",
  "model-unknown-unobserved", "model-preview", "model-unpublished", "model-empty-crop", "model-before-publication", "model-overlap", "model-mismatched-terminal", "model-terminal", "input-terminal",
  "cold-clock", "cold-valid", "cold-unknown", "guard-resample", "interior-resample", "model-delayed-terminal", "direct", "direct-copy", "direct-callback", "direct-missing-gpu");
 const bool test_encoding = fault == "model-terminal" || fault == "input-terminal";
 const std::string encoding = test_encoding ? GENERATE("missing", "null", "false", "-1", "6", "256", "0.5", R"("0oops")", R"("18446744073709551616")", R"("0")", "0") : "";
 CAPTURE(fault, encoding);
 ScreenAudit screen;
 ScreenAudit::ProductionWindow window{.mode = {.format = {.width = 2560, .height = 1440, .modifier = 45, .rate = {100, 1}}, .planes = 1}};
 mmltk::testsupport::ScopedTempDir directory{"screen-freshness"};
 const auto path = directory.path() / "application.log";
 std::ofstream log(path);
 constexpr std::uint64_t period = 10'000'000, first = 1'000'000'000;
 auto emit = [&](const Json& r) { log << r << '\n'; };
 const auto publish = [&](std::uint64_t seq, std::uint64_t produced, std::uint64_t usable, bool altered, bool preview = true, unsigned session = 8, bool resample = false) {
  const auto local = seq + 947, frame = seq + 5268 + (resample ? 10000 : 0);
  const auto crop_width = altered && fault == "model-empty-crop" ? 0 : 640;
  if (!resample)
   emit(
    {{"event", "live.screen.delivered"}, {"session", session}, {"sequence", local}, {"has_header", true}, {"has_pts", true}, {"capture_time_from_pts", !(altered && fault == "fallback-clock")},
     {"producer_sequence", seq}, {"producer_pts", produced + (altered && fault == "wrong-producer")}, {"ingress_ns", produced + 1}});
  emit(
   {{"event", "live.screen.input"}, {"session", session}, {"frame", frame}, {"sequence", local}, {"preview", preview},
    {"sampled", preview ? Json::array({0, 0, 2560, 1440}) : Json::array({960, 400, crop_width, 640})}, {"transport", "dma-buf"}, {"modifier", 45}});
  emit({{"event", "live.screen.accepted"}, {"session", session}, {"frame", frame}, {"sequence", local}, {"accepted_ns", produced + 2}});
  if (!usable) return;
  Json ready{
   {"event", "live.screen.gpu_ready"}, {"session", session}, {"frame", frame + (altered && fault == "wrong-input")}, {"accepted_ns", produced + 2}, {"import_begin", produced + 3},
   {"imported", produced + 4}, {"drawn", produced + 5}, {"mapped", produced + 6}, {"copied", produced + 7}, {"unmapped", produced + 8},
   {"callback_ns", produced + (altered && fault == "callback-order" ? 4 : 9)}, {"settling_ns", produced + 9}, {"settled_ns", produced + 10}, {"ready_ns", usable}, {"cuda_ms", {0.01, 0.02, 0.01}},
   {"slot", 0}, {"slot_count", 3}
  };
  if (fault.starts_with("direct")) {
   ready.update({{"direct_pool", true}, {"copied", altered && fault == "direct-copy" ? produced + 7 : 0}, {"unmapped", 0}, {"cuda_ms", {-1.0, 0.04, -1.0}}});
   if (altered && fault == "direct-callback") ready["callback_ns"] = produced + 4;
   if (altered && fault == "direct-missing-gpu") ready["cuda_ms"][1] = -1.0;
  }
  emit(ready);
 };
 emit({{"event", "live.screen.portal_authorized"}, {"session", 8}});
 const bool dropped_leading = fault == "carried-in" || fault == "crossing-start" || fault == "no-predecessor";
 if (fault == "carried-in") publish(51, first - 2 * period, first - period / 2, false);
 if (fault == "crossing-start") publish(52, first - period, first + period + 5, false);
 for (std::size_t i = 0; i < window.frames.size(); ++i) {
  const bool altered = i == 17;
  const auto produced = first + i * period;
  window.frames[i] = {53 + i, produced, 91 + i + (altered && fault == "missed-tick")};
  const auto usable = (i < 2 && dropped_leading) || (altered && fault == "missing-ready") ? 0 : produced + 10 + (altered && fault == "late" ? period : 0);
  if (fault != "no-deliveries" && (!altered || fault != "missing-delivery")) publish(53 + i, produced, usable, altered);
  if ((fault == "guard-resample" && i + 1 == window.frames.size()) || (fault == "interior-resample" && i == 17)) publish(53 + i, produced, produced + 20, false, fault != "guard-resample", 8, true);
 }
 screen.record_window(window);
 const bool boundary_model = fault.ends_with("-tail");
 const bool unobserved = fault == "unobserved-tail" || fault == "model-unknown-unobserved";
 const bool cold = fault.starts_with("cold-");
 const bool with_call = boundary_model || cold || fault.starts_with("model-") || test_encoding;
 std::uint64_t call_source{}, call_pts{}, started{}, ended{};
 if (with_call) {
  using backend::ml::runtime::AnalysisTerminal;
  // The first processing crop is published between the preview and crop
  // measurements. A valid provider call may still hold this exact input.
  const auto between = window.frames.back();
  const auto carried = between.sequence + 1;
  const auto carried_pts = between.produced_ns + period;
  publish(carried, carried_pts, fault == "model-unpublished" ? 0 : carried_pts + 10, true, false);
  if (fault == "model-foreign") publish(carried, carried_pts, carried_pts + 10, false, false, 9);
  for (std::size_t i = 0; i < window.frames.size(); ++i) {
   auto& frame = window.frames[i];
   frame = {carried + i + 1, carried_pts + (i + 1) * period, between.tick + i + 2};
   publish(frame.sequence, frame.produced_ns, frame.produced_ns + 10, false, false);
  }
  screen.record_window(window);
  const auto& last_input = window.frames[window.frames.size() - 2];
  call_source = last_input.sequence;
  call_pts = last_input.produced_ns;
  if (cold || fault == "earlier-input-tail" || fault == "model-foreign" || fault == "model-unpublished" || fault == "model-empty-crop") {
   call_source = carried;
   call_pts = carried_pts;
  }
  if (fault == "model-preview") call_source = between.sequence;
  if (fault == "model-unknown" || fault == "model-unknown-unobserved" || fault == "cold-unknown") call_source = window.frames.back().sequence + 19;
  started = cold ? carried_pts + period / 2 : last_input.produced_ns + period / 2;
  if (fault == "model-before-publication") started = last_input.produced_ns + 9;
  ended = fault == "cold-clock" ? started - 1 : started + 2 * period;
  if (fault == "earlier-input-tail" || fault == "cold-valid") {
   log.close();
   std::filesystem::rename(path, directory.path() / "application.1.log");
   log.open(path);
  }
  if (cold) {
   emit({{"event", "live.analysis.preparing"}, {"generation", 3}, {"active", true}, {"steady_ns", started - 2}});
   emit({{"event", "live.analysis.preparing"}, {"generation", 3}, {"active", false}, {"steady_ns", started - 1}});
  }
  Json model{{"event", "live.analysis.started"}, {"generation", 4}, {"installation", 3}, {"frame", call_source + 5268}, {"session", fault == "model-foreign" ? 9 : 8}, {"started_ns", started}};
  emit(model);
  if (fault == "model-overlap") {
   auto other = model;
   other["started_ns"] = started + 1;
   emit(other);
  }
  if (fault == "model-delayed-terminal") {
   auto other = model;
   other["started_ns"] = ended + 1;
   emit(other);
  }
  if (!unobserved) {
   const auto outcome = fault == "cancelled-tail" ? AnalysisTerminal::Cancelled
                        : fault == "refused-tail" ? AnalysisTerminal::Refused
                         : fault == "failed-tail" ? AnalysisTerminal::ExecutionFailure
                                                  : AnalysisTerminal::Completed;
   model.update(
    {{"event", "live.analysis.terminal"}, {"terminal", std::to_underlying(outcome)}, {"physical_status", outcome == AnalysisTerminal::ExecutionFailure ? 700 : 0}, {"cold", cold},
     {"published", outcome == AnalysisTerminal::Completed}, {"ended_ns", ended}});
   if (fault == "model-mismatched-terminal") model["installation"] = 7;
   if (fault == "input-terminal") {
    emit(model);
    model["event"] = "live.screen.model_input";
   }
   if (test_encoding) {
    if (encoding == "missing")
     model.erase("terminal");
    else
     model["terminal"] = Json::parse(encoding);
   }
   emit(model);
   if (fault == "model-delayed-terminal") {
    model["started_ns"] = ended + 1;
    model["ended_ns"] = ended + 2;
    emit(model);
   }
  }
 }
 log.close();
 ScreenApplicationLog retained;
 retained.observe(path);
 screen.read_application(retained);
 const auto data = screen.latency_evidence(with_call ? 1 : 0);
 const auto failure = screen.join_failure(SurfaceAudit{}, true);
 INFO(failure);
 const bool valid_call = boundary_model || fault == "cold-valid" || fault == "model-delayed-terminal" || (test_encoding && (encoding == "0" || encoding == R"("0")"));
 CHECK((data.at("invalid") == 0 && data.at("stale_at_tick") == 0 && data.at("no_usable_at_tick") == 0 && data.at("late") == 0 && data.at("missed_source_ticks") == 0 && failure.empty()) ==
       (fault == "none" || fault == "direct" || fault == "guard-resample" || valid_call));
 if (fault == "direct") {
  const auto& durations = data.at("durations_ns");
  CHECK(durations.at("direct_sample_and_order_gpu_ns").at("count") == 301);
  CHECK(durations.at("map_to_callback_ns").at("count") == 301);
  for (const char* absent : {"cuda_map_gpu_ns", "cuda_copy_gpu_ns", "cuda_unmap_gpu_ns", "cuda_copy_submit_cpu_ns", "cuda_unmap_submit_cpu_ns", "unmap_to_callback_ns"})
   CHECK_FALSE(durations.contains(absent));
 }
 CHECK(data.at("source_periods") == 301);
 const auto& rows = data.at("violations");
 CHECK(rows.size() <= 301);
 if (fault == "no-deliveries") {
  CHECK(rows.size() == 301);
  CHECK(data.at("no_usable_at_tick") == 301);
  CHECK(data.at("dropped") == 301);
  CHECK(data.at("maximum_publication").is_null());
  CHECK(data.at("maximum_age_at_tick").is_null());
  CHECK(rows.back().at("producer_sequence") == window.frames[300].sequence);
  CHECK(rows.back().at("next_produced_ns") == window.frames.back().produced_ns);
  CHECK(rows.back().at("delivered").is_null());
  CHECK(rows.back().at("usable_at_tick").is_null());
  return;
 }
 const auto maximum = data.at("durations_ns").at("latest_gpu_age_at_tick_ns").at("max");
 if (fault == "missing-ready" || fault == "missing-delivery" || fault == "late") {
  REQUIRE(rows.size() == 1);
  const auto& row = rows.front();
  CHECK(row.at("producer_sequence") == 70);
  CHECK(row.at("tick") == 108);
  CHECK(row.at("producer_pts") == first + 17 * period);
  CHECK(row.at("next_produced_ns") == first + 18 * period);
  CHECK(row.at("usable_at_tick").at("delivered").at("producer_sequence") == 69);
  CHECK(row.at("stale_at_tick") == true);
  CHECK(row.at("missing") == (fault != "late"));
  CHECK(data.at("maximum_age_at_tick") == row);
  CHECK(maximum == 2 * period);
  if (fault == "late") {
   CHECK(data.at("maximum_publication") == row);
   CHECK(row.at("ready").at("session") == 8);
   CHECK(row.at("ready").at("frame") == 70 + 5268);
   CHECK(row.at("submission").at("sequence") == 70 + 947);
   CHECK(row.at("submission").at("accepted_ns") == first + 17 * period + 2);
   CHECK(row.at("ready").at("callback_ns") == first + 17 * period + 9);
   CHECK(row.at("ready").at("settled_ns") == first + 17 * period + 10);
   CHECK(row.at("ready").at("ready_ns") == first + 18 * period + 10);
   CHECK(row.at("ready").at("cuda_ms") == Json::array({0.01, 0.02, 0.01}));
  } else {
   CHECK(data.at("admitted") == (fault == "missing-ready" ? 301 : 300));
   CHECK(data.at("successful") == 300);
   CHECK(row.at("ready").is_null());
   CHECK(row.at("delivered").is_null() == (fault == "missing-delivery"));
   CHECK(row.at("submission").is_null() == (fault == "missing-delivery"));
  }
 }
 if (fault == "missed-tick") {
  REQUIRE(rows.size() == 2);
  CHECK(rows.front().at("producer_sequence") == 69);
  CHECK(rows.front().at("tick") == 107);
  CHECK(rows.front().at("next_tick") == 109);
  CHECK(rows.front().at("producer_pts") == first + 16 * period);
  CHECK(rows.front().at("ready").at("ready_ns") == first + 16 * period + 10);
  CHECK(rows.back().at("producer_sequence") == 70);
 }
 if (dropped_leading) {
  const unsigned unavailable = fault == "no-predecessor" ? 2 : fault == "crossing-start" ? 1 : 0;
  CHECK(data.at("no_usable_at_tick") == unavailable);
  CHECK(data.at("stale_at_tick") == 2 - unavailable);
  CHECK(maximum == (fault == "carried-in" ? 4 : fault == "crossing-start" ? 3 : 1) * period);
  REQUIRE(rows.size() == 2);
  for (std::size_t i = 0; i < rows.size(); ++i) {
   const auto& row = rows[i];
   CHECK(row.at("producer_sequence") == 53 + i);
   CHECK(row.at("tick") == 91 + i);
   CHECK(row.at("producer_pts") == first + i * period);
   CHECK(row.at("next_produced_ns") == first + (i + 1) * period);
   const auto& predecessor = row.at("usable_at_tick");
   REQUIRE(predecessor.is_null() == (i < unavailable));
   if (predecessor.is_null()) continue;
   const bool crossed = fault == "crossing-start";
   CHECK(predecessor.at("delivered").at("producer_sequence") == (crossed ? 52 : 51));
   CHECK(predecessor.at("delivered").at("producer_pts") == (crossed ? first - period : first - 2 * period));
   CHECK(predecessor.at("ready").at("ready_ns") == (crossed ? first + period + 5 : first - period / 2));
  }
 }
 if (boundary_model) {
  CHECK(data.at("model_started") == 1);
  const bool completed = fault == "model-tail" || fault == "earlier-input-tail";
  CHECK(data.at("model_completed") == unsigned(completed));
  CHECK(data.at("model_cancelled") == unsigned(fault == "cancelled-tail"));
  CHECK(data.at("model_refused") == unsigned(fault == "refused-tail"));
  CHECK(data.at("model_failed") == unsigned(fault == "failed-tail"));
  CHECK(data.at("model_unobserved") == unsigned(fault == "unobserved-tail"));
  const auto& call = data.at("model_calls").at(0);
  CHECK(call.at("input").at("session") == 8);
  CHECK(call.at("input").at("frame") == call_source + 5268);
  CHECK(call.at("input").at("local_sequence") == call_source + 947);
  CHECK(call.at("input").at("producer_sequence") == call_source);
  CHECK(call.at("input").at("producer_pts") == call_pts);
  CHECK(call.at("input").at("ready_ns") == call_pts + 10);
  CHECK(call.at("started_ns") == started);
  if (fault == "unobserved-tail")
   CHECK(call.at("terminal").is_null());
  else
   CHECK(call.at("terminal").at("ended_ns") == ended);
  if (completed) {
   const auto& warmed = data.at("durations_ns").at("warmed_model_ns");
   CHECK(warmed.at("count") == 1);
   CHECK(warmed.at("max") == 2 * period);
   CHECK(warmed.at("p50") == 2 * period);
   CHECK(warmed.at("p95").is_null());
   CHECK(warmed.at("p99").is_null());
  }
 }
 if (fault == "cold-clock") CHECK(failure == "provider call lacks its identity or an ordered terminal time");
 if (cold) CHECK(data.at("model_started") == 0);
 if (fault == "model-overlap") CHECK(failure == "provider started overlapping calls");
 const bool unmatched = fault == "model-foreign" || fault == "model-unknown" || fault == "model-unknown-unobserved" || fault == "model-preview" || fault == "model-unpublished" ||
                        fault == "model-empty-crop" || fault == "model-before-publication";
 if (unmatched || fault == "cold-unknown") CHECK(failure == "provider start lacks its accepted and published processing input");
 if (unmatched) {
  CHECK(data.at("invalid") == 1);
  CHECK(data.at("model_started") == 1);
  CHECK(data.at("model_completed") == unsigned(!unobserved));
  CHECK(data.at("model_unobserved") == unsigned(unobserved));
  CHECK_FALSE(data.at("durations_ns").contains("warmed_model_ns"));
  const auto& call = data.at("model_calls").at(0);
  CHECK(call.at("session") == (fault == "model-foreign" ? 9 : 8));
  CHECK(call.at("installation") == 3);
  CHECK(call.at("generation") == 4);
  CHECK(call.at("frame") == call_source + 5268);
  CHECK(call.at("started_ns") == started);
  CHECK(call.at("input").is_null());
  if (unobserved)
   CHECK(call.at("terminal").is_null());
  else {
   CHECK(call.at("terminal").at("terminal") == std::to_underlying(backend::ml::runtime::AnalysisTerminal::Completed));
   CHECK(call.at("terminal").at("ended_ns") == ended);
  }
 }
}
TEST_CASE("Image metadata acceptance validates payload and physical transfer identity", "[workspace][audit]") {
 const std::string fault = GENERATE("bytes", "fingerprint", "empty", "malformed", "source", "transfer");
 CAPTURE(fault);
 SurfaceAudit audit;
 record_source_transfer(audit);
 for (std::size_t stage = 9U; stage < browser_live_stages; ++stage) {
  auto record = browser_surface_record(browser_surface_events[stage]);
  if (std::string_view{browser_surface_events[stage]} == "iced.surface.sample_acquired") {
   if (fault == "bytes") record["metadata_bytes"] = 129U;
   if (fault == "fingerprint") record["metadata_fingerprint"] = "819de48387b34f28";
   if (fault == "empty") record["metadata_bytes"] = 0U;
   if (fault == "malformed") record["metadata_fingerprint"] = "not-hex";
   if (fault == "source") record["source"] = SurfaceAudit::native_identity(native_surface_record("", 13U));
   if (fault == "transfer") record["transfer_sequence"] = 2U;
  }
  audit.browser(record);
 }
 CHECK_FALSE(audit.evidence_settled());
 audit.SettleScenario();
 audit.browser(browser_surface_record("iced.frame.sample_released"));
 const auto id = SurfaceAudit::native_identity(native_surface_record(""));
 auto& state = audit.surfaces.at(id);
 audit.compact(id, state);
 CHECK(state.receipts.contains(1U));
 CHECK_FALSE(audit.evidence_settled());
}
TEST_CASE("scenario settlement retains physical reuse and waits for independent native delivery", "[workspace][audit]") {
 SurfaceAudit audit;
 for (std::size_t stage = 0U; stage < 12U; ++stage) audit.native(native_surface_record(native_surface_events[stage]));
 for (std::size_t stage = 0U; stage < browser_live_stages; ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 REQUIRE(audit.failure.empty());
 CHECK_FALSE(audit.evidence_settled());
 for (std::size_t stage = 12U; stage < 15U; ++stage) audit.native(native_surface_record(native_surface_events[stage]));
 REQUIRE(audit.evidence_settled());
 const auto id = SurfaceAudit::native_identity(native_surface_record(""));
 const auto publications = audit.surfaces.at(id).publications;
 audit.SettleScenario();
 REQUIRE(audit.surfaces.contains(id));
 CHECK(audit.surfaces.at(id).publications == publications);
 CHECK(audit.draws.empty());
 complete_surface_draw(audit);
 CHECK(audit.evidence_settled());
 CHECK(audit.draws.size() == 1U);
 for (std::size_t stage = 15U; stage < native_surface_events.size(); ++stage) audit.native(native_surface_record(native_surface_events[stage]));
 CHECK_FALSE(audit.evidence_settled());
 for (std::size_t stage = browser_live_stages; stage < browser_surface_events.size(); ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 settle_surface_scenario(audit);
 CHECK(audit.failure.empty());
}
TEST_CASE("terminal reads require exact positive completion or installed custody evidence", "[workspace][audit]") {
 const bool retained = GENERATE(false, true);
 const bool direct = GENERATE(false, true);
 const std::string fault = GENERATE("none", "missing", "duplicate", "before_terminal", "allocation", "outcome", "dispatch");
 const std::string contradiction = retained ? GENERATE("none", "release_before", "release_after", "retirement_before", "retirement_after") : "none";
 CAPTURE(retained, direct, fault, contradiction);
 SurfaceAudit audit;
 const auto native = direct_native_records(audit, direct);
 record_unsettled_source_read(audit, direct, fault != "dispatch");
 if (fault != "before_terminal") {
  native("shutdown.requested");
  native("shutdown.firefox_terminal");
 }
 const auto contradict = [&](const std::string_view order) {
  if (contradiction == std::string{"release_"} + std::string{order}) {
   native("presentation.release_wait.started");
   native("presentation.release_wait.completed");
  } else if (contradiction == std::string{"retirement_"} + std::string{order}) {
   native("presentation.source.withdrawal");
   native("presentation.source.retirement");
  }
 };
 contradict("before");
 if (fault != "missing") {
  auto record = native_surface_record(retained ? "presentation.terminal_read.retained" : "presentation.terminal_read.completed");
  record["direct_sampling"] = direct;
  if (fault == "allocation") record["workspace_allocation"] = 999999U;
  if (fault == "outcome") record["outcome"] = 0U;
  audit.native(record);
  if (fault == "duplicate") audit.native(record);
 }
 contradict("after");
 if (!retained) native("presentation.retirement");
 const auto before = audit.joined_failure();
 INFO(before);
 CHECK(before.empty() == (fault == "none" && contradiction == "none"));
 // CLEANUP-OFF: Direct lookup and compaction invoke the existing audit API; the following transfer-terminal assertion is distinct from receipt custody.
 const auto id = SurfaceAudit::native_identity(native_surface_record(""));
 auto& state = audit.surfaces.at(id);
 audit.compact(id, state);
 // CLEANUP-ON
 CHECK(audit.joined_failure() == before);
 if (retained && before.empty()) CHECK(state.transfers.at({1U, 1U}).terminal == SurfaceAudit::TerminalRead::Retained);
}
TEST_CASE("terminal source retirement proves native completion whose receiver notification was lost", "[workspace][audit]") {
 const bool direct = GENERATE(false, true);
 const std::string fault = GENERATE("none", "release", "retirement", "shutdown", "browser_exit", "allocation", "mode", "dispatch", "transfer");
 CAPTURE(direct, fault);
 SurfaceAudit audit;
 const auto native = [&](const char* event) {
  auto record = native_surface_record(event);
  record["direct_sampling"] = direct;
  if (std::string_view{event} == "presentation.source.retirement") {
   if (fault == "allocation") record["workspace_allocation"] = 999999U;
   if (fault == "mode") record["direct_sampling"] = !direct;
  }
  if (fault == "transfer" && std::string_view{event} == "presentation.release_wait.completed") record["transfer_sequence"] = 999999U;
  audit.native(record);
 };
 record_unsettled_source_read(audit, direct, fault != "dispatch");
 native("presentation.release_wait.started");
 if (fault != "release") native("presentation.release_wait.completed");
 if (fault != "shutdown") native("shutdown.requested");
 if (fault != "browser_exit") native("shutdown.firefox_terminal");
 native("presentation.source.withdrawal");
 if (fault != "retirement") native("presentation.source.retirement");
 native("presentation.retirement");
 INFO(audit.joined_failure());
 CHECK(audit.joined_failure().empty() == (fault == "none"));
}
TEST_CASE("source release settlement outlives the sample arena but not its physical source", "[workspace][audit]") {
 // CLEANUP-OFF: Independent two-boolean case dimensions exercise different lifetime protocols; the common syntax is Catch generator setup only.
 const bool release_started = GENERATE(false, true);
 const bool source_retired = GENERATE(false, true);
 SurfaceAudit audit;
 // CLEANUP-ON
 for (std::size_t stage = 0U; stage < 13U; ++stage) audit.native(native_surface_record(native_surface_events[stage]));
 for (const char* event : browser_surface_events) audit.browser(browser_surface_record(event));
 if (release_started) audit.native(native_surface_record("presentation.release_wait.started"));
 audit.native(native_surface_record("presentation.active.withdrawal"));
 audit.native(native_surface_record("presentation.retirement"));
 REQUIRE(audit.failure.empty());
 CHECK_FALSE(audit.evidence_settled());
 if (source_retired) {
  audit.native(native_surface_record("presentation.source.withdrawal"));
  audit.native(native_surface_record("presentation.source.retirement"));
 }
 if (!release_started) audit.native(native_surface_record("presentation.release_wait.started"));
 audit.native(native_surface_record("presentation.release_wait.completed"));
 CHECK(audit.failure.empty() == !source_retired);
 CHECK(audit.evidence_settled() == !source_retired);
}
TEST_CASE("receiver process exit terminates page readers without fabricating draw completion", "[workspace][audit]") {
 const std::string boundary = GENERATE("shutdown", "bridge", "exit", "premature-texture-destruction");
 SurfaceAudit audit;
 for (const char* event : native_surface_events) audit.native(native_surface_record(event));
 for (std::size_t stage = 0U; stage < browser_live_stages - 1U; ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 REQUIRE(audit.failure.empty());
 REQUIRE_FALSE(audit.evidence_settled());
 audit.native({{"event", "shutdown.requested"}});
 if (boundary == "bridge") audit.browser({{"event", "firefox.workspace.channel_terminal"}, {"terminal", "orderly_bridge_close"}});
 if (boundary == "premature-texture-destruction") audit.browser(browser_surface_record("iced.surface.texture_destroyed"));
 if (boundary == "exit" || boundary == "premature-texture-destruction") audit.native({{"event", "shutdown.firefox_terminal"}});
 CHECK(audit.joined_failure().empty() == (boundary == "exit"));
 const auto& custody = audit.surfaces.begin()->second.custody.begin()->second;
 CHECK(custody.settled == 0U);
 CHECK(custody.abandoned == 0U);
}
TEST_CASE("physical lifecycle custody rejects capacity overflow instead of dropping provenance", "[workspace][audit]") {
 SurfaceAudit audit;
 for (std::size_t identity = 1U; identity <= kAcceptanceGenerationLimit; ++identity) audit.native(native_surface_record("presentation.arena.advertised", identity));
 REQUIRE(audit.failure.empty());
 audit.native(native_surface_record("presentation.arena.advertised", kAcceptanceGenerationLimit + 1U));
 CHECK_FALSE(audit.failure.empty());
 CHECK(audit.surfaces.size() == kAcceptanceGenerationLimit);
}
TEST_CASE("surface join rejects missing native provenance", "[workspace][audit]") {
 for (const char* field : {"sequence", "selection_generation", "frame_revision", "capacity_width", "capacity_height", "condition", "outcome"}) {
  SurfaceAudit audit;
  auto record = native_surface_record("presentation.arena.advertised");
  record.erase(field);
  audit.native(record);
  CHECK_FALSE(audit.joined_failure().empty());
 }
 SurfaceAudit audit;
 audit.browser(nlohmann::json{{"event", "iced.surface.texture_create"}, {"surface", "not-a-capability"}});
 CHECK_FALSE(audit.joined_failure().empty());
}
TEST_CASE("surface join records failed span endings without accepting a completed physical transition", "[workspace][audit]") {
 using mmltk::controller::contracts::DiagnosticSpanOutcome;
 for (const auto outcome : {DiagnosticSpanOutcome::Unspecified, DiagnosticSpanOutcome::ScopeExit, DiagnosticSpanOutcome::Cancelled, DiagnosticSpanOutcome::Exception}) {
  SurfaceAudit audit;
  for (std::size_t index = 0U; index < 8U; ++index) audit.native(native_surface_record(native_surface_events[index]));
  auto ended = native_surface_record("presentation.source_borrow.completed");
  ended["span_outcome"] = static_cast<std::uint64_t>(outcome);
  audit.native(ended);
  const auto& surface = audit.surfaces.at(SurfaceAudit::native_identity(ended));
  CHECK(surface.source_steps.at(31U) == 1U);
  CHECK(surface.ended_spans.at(31U) == static_cast<std::uint64_t>(outcome));
  audit.native(native_surface_record("presentation.source.read_submitted"));
  CHECK_FALSE(audit.joined_failure().empty());
 }
}
TEST_CASE("GPU timeline offers retain completion evidence across independent host observation", "[workspace][audit]") {
 const bool release_before_observation = GENERATE(false, true);
 const bool observed = GENERATE(false, true);
 SurfaceAudit audit;
 for (std::size_t index = 0U; index < 11U; ++index) audit.native(native_surface_record(native_surface_events[index]));
 audit.native(native_surface_record("presentation.frame.edge"));
 if (release_before_observation) audit.native(native_surface_record("presentation.release_wait.started"));
 if (observed) audit.native(native_surface_record("presentation.ready_sync.completed"));
 if (!release_before_observation) audit.native(native_surface_record("presentation.release_wait.started"));
 for (std::size_t index = 14U; index < native_surface_events.size(); ++index) audit.native(native_surface_record(native_surface_events[index]));
 for (const char* event : browser_surface_events) audit.browser(browser_surface_record(event));
 CHECK(audit.joined_failure().empty() == observed);
}
TEST_CASE("surface join rejects omitted admission and reordered observed copy stages", "[workspace][audit]") {
 for (std::size_t omitted = 0U; omitted < native_surface_events.size(); ++omitted) {
  if (std::string_view{native_surface_events[omitted]} == "presentation.active.withdrawal") continue;  // Receiver-initiated withdrawal is independently authoritative.
  SurfaceAudit audit;
  for (std::size_t index = 0U; index < native_surface_events.size(); ++index)
   if (index != omitted) audit.native(native_surface_record(native_surface_events[index]));
  // CLEANUP-IGNORE: Each deliberately incomplete native trace is joined with the full browser sequence and must independently fail the audit.
  for (const char* event : browser_surface_events) audit.browser(browser_surface_record(event));
  CHECK_FALSE(audit.joined_failure().empty());
 }
 for (std::size_t omitted = 0U; omitted < browser_surface_events.size(); ++omitted) {
  SurfaceAudit audit;
  for (const char* event : native_surface_events) audit.native(native_surface_record(event));
  for (std::size_t index = 0U; index < browser_surface_events.size(); ++index)
   if (index != omitted) audit.browser(browser_surface_record(browser_surface_events[index]));
  if (std::string_view{browser_surface_events[omitted]} == "iced.surface.draw_submitted") {
   // Physical closure remains independent of proof that this exact
   // selected/requested draw entered a submitted encoder.
   CHECK(audit.joined_failure().empty());
   REQUIRE(audit.draws.size() == 1U);
   CHECK(audit.draws.front().submitted == 0U);
  } else {
   CHECK_FALSE(audit.joined_failure().empty());
  }
 }
 SurfaceAudit reordered;
 reordered.native(native_surface_record("presentation.admission.written"));
 reordered.native(native_surface_record("presentation.arena.advertised"));
 CHECK_FALSE(reordered.joined_failure().empty());
 SurfaceAudit reordered_copy;
 for (std::size_t index = 0U; index < 4U; ++index) reordered_copy.native(native_surface_record(native_surface_events[index]));
 reordered_copy.native(native_surface_record("presentation.source.read_submitted"));
 reordered_copy.native(native_surface_record("presentation.source_borrow.started"));
 CHECK_FALSE(reordered_copy.joined_failure().empty());
 SurfaceAudit dropped_ready_start;
 for (std::size_t index = 0U; index < native_surface_events.size(); ++index)
  if (index != 10U) dropped_ready_start.native(native_surface_record(native_surface_events[index]));
 // CLEANUP-IGNORE: Each deliberately incomplete native trace is joined with the full browser sequence and must independently fail the audit.
 for (const char* event : browser_surface_events) dropped_ready_start.browser(browser_surface_record(event));
 CHECK_FALSE(dropped_ready_start.joined_failure().empty());
 SurfaceAudit reordered_ready;
 for (std::size_t index = 0U; index < 10U; ++index) reordered_ready.native(native_surface_record(native_surface_events[index]));
 reordered_ready.native(native_surface_record("presentation.ready_sync.completed"));
 reordered_ready.native(native_surface_record("presentation.ready_sync.started"));
 CHECK_FALSE(reordered_ready.joined_failure().empty());
}
TEST_CASE("surface join accepts receiver-confirmed withdrawal and explicit rejected-import retirement", "[workspace][audit]") {
 SurfaceAudit audit;
 for (std::size_t index = 0U; index < 4U; ++index) audit.native(native_surface_record(native_surface_events[index]));
 audit.native(native_surface_record("presentation.retirement"));
 record_receiver_withdrawal(audit);
 CHECK(audit.joined_failure().empty());
 SurfaceAudit dropped_candidate_retirement;
 for (std::size_t index = 0U; index < 4U; ++index) dropped_candidate_retirement.native(native_surface_record(native_surface_events[index]));
 dropped_candidate_retirement.native(native_surface_record("presentation.candidate.withdrawal"));
 auto replacement = native_surface_record("presentation.replacement", 13U);
 replacement["sequence"] = 8U;
 replacement["allocation_generation"] = 8U;
 dropped_candidate_retirement.native(replacement);
 record_receiver_withdrawal(dropped_candidate_retirement);
 CHECK_FALSE(dropped_candidate_retirement.joined_failure().empty());
 for (const bool released : {false, true}) {
  CAPTURE(released);
  SurfaceAudit used_pending;
  for (const char* event : native_surface_events) used_pending.native(native_surface_record(event));
  for (const char* event : browser_surface_events) {
   used_pending.browser(browser_surface_record(event));
   if (std::string_view{event} == "iced.surface.sample_acquired") break;
  }
  used_pending.browser(browser_surface_record("firefox.workspace.withdrawal"));
  used_pending.browser(browser_surface_record("iced.surface.pending_discarded"));
  if (released) used_pending.browser(browser_surface_record("iced.frame.sample_released"));
  used_pending.browser(browser_surface_record("iced.surface.texture_destroyed"));
  used_pending.browser(browser_surface_record("firefox.workspace.retired"));
  CHECK(used_pending.joined_failure().empty() == released);
 }
 for (const bool observed_native_outcome : {false, true}) {
  SurfaceAudit rejected;
  for (std::size_t index = 0U; index < 3U; ++index) rejected.native(native_surface_record(native_surface_events[index]));
  if (observed_native_outcome) {
   auto outcome = native_surface_record("presentation.import.outcome");
   outcome["value"] = 0U;
   outcome["outcome"] = 4U;
   rejected.native(outcome);
  }
  rejected.native(native_surface_record("presentation.retirement"));
  rejected.browser(browser_surface_record("firefox.workspace.admitted"));
  rejected.browser(browser_surface_record("iced.surface.texture_create"));
  rejected.browser(browser_surface_record("firefox.workspace.claim_outcome"));
  rejected.browser(browser_surface_record("firefox.workspace.import_failed"));
  rejected.browser(browser_surface_record("iced.surface.pending_discarded"));
  rejected.browser(browser_surface_record("iced.surface.texture_destroyed"));
  CHECK(rejected.joined_failure().empty() == observed_native_outcome);
 }
}
TEST_CASE("incremental Explore audit requires independent lifecycle and exact inventory evidence", "[workspace][audit]") {
 NativeAudit annotation;
 annotation.consume({{"kind", "gui_runtime"}, {"owner", "annotation"}, {"event", "document.opened"}});
 CHECK_FALSE(annotation.annotation_copied);
 CHECK(annotation.annotation_opened);
 annotation.consume({{"kind", "gui_runtime"}, {"owner", "annotation"}, {"event", "copy.completed"}});
 CHECK(annotation.annotation_copied);
 NativeAudit closure;
 closure.consume({{"kind", "gui_runtime"}, {"event", "browser.server.peer_opened"}});
 closure.consume({{"kind", "gui_runtime"}, {"event", "shutdown.complete"}});
 CHECK(closure.peer_open_count == 1U);
 CHECK(closure.peer_close_count == 0U);
 closure.consume({{"kind", "gui_runtime"}, {"event", "browser.server.peer_closed"}});
 CHECK(closure.peer_close_count == closure.peer_open_count);
 NativeAudit audit;
 audit.consume_explore_evidence("acceptance.placeholder.slot", 0U, 10U, 4096U);
 audit.consume_explore_evidence("acceptance.placeholder.slot", 1U, 11U, 4096U);
 audit.consume_explore_evidence("acceptance.placeholder.complete", 2U, 19U, 4096U);
 audit.consume_explore_evidence("acceptance.slot.patched", 0U, 10U, 4096U);
 audit.consume_explore_evidence("tile.batch.published", 1U, 0U, 4096U);
 CHECK(audit.explore_placeholder);
 CHECK(audit.partial_generation == 2U);
 CHECK(audit.acceptance_first_patch_exact);
 NativeAudit joined_after_publication;
 joined_after_publication.consume_explore_evidence("acceptance.placeholder.complete", 2U, 19U, 4096U);
 joined_after_publication.consume_explore_evidence("acceptance.slot.patched", 0U, 10U, 4096U);
 joined_after_publication.consume_explore_evidence("tile.batch.published", 1U, 0U, 4096U);
 CHECK_FALSE(joined_after_publication.acceptance_first_patch_exact);
 joined_after_publication.join_gallery_publication(2U, {{0U, 10U}, {1U, 11U}});
 CHECK_FALSE(joined_after_publication.acceptance_first_patch_exact);
 joined_after_publication.consume_explore_evidence("acceptance.placeholder.slot", 0U, 10U, 4096U);
 joined_after_publication.consume_explore_evidence("acceptance.placeholder.slot", 1U, 11U, 4096U);
 joined_after_publication.join_gallery_publication(2U, {{0U, 10U}, {1U, 11U}});
 CHECK(joined_after_publication.partial_generation == 2U);
 CHECK(joined_after_publication.acceptance_first_patch_exact);
 const std::map<std::uint64_t, std::uint64_t> rendered_slots{{0U, 10U}, {1U, 11U}};
 for (const auto missing : {"none", "summary", "slot", "patch", "count", "frame", "identity", "conflict"}) {
  INFO("missing native inventory evidence: " << missing);
  NativeAudit material;
  const std::string_view omitted{missing};
  material.consume_explore_evidence("placeholder.published", 2U);
  material.consume_explore_evidence("acceptance.placeholder.slot", 0U, 10U);
  if (omitted != "slot") material.consume_explore_evidence("acceptance.placeholder.slot", 1U, omitted == "conflict" ? 12U : 11U);
  if (omitted != "summary") material.consume_explore_evidence("acceptance.placeholder.complete", 2U);
  material.consume_explore_evidence("acceptance.slot.patched", 0U, 10U);
  if (omitted != "patch") material.consume_explore_evidence("acceptance.slot.patched", 1U, omitted == "identity" ? 12U : 11U);
  material.consume_explore_evidence("tile.batch.published", omitted == "count" ? 1U : 2U);
  if (omitted != "frame") material.consume_explore_evidence("explore.frame.published", 7U);
  material.join_gallery_publication(3U, rendered_slots);
  material.join_gallery_publication(2U, rendered_slots);
  CHECK_FALSE(material.final_generations_for(rendered_slots, 3U, 7U).has_value());
  CHECK_FALSE(material.final_generations_for(rendered_slots, 2U, 8U).has_value());
  material.join_gallery_publication(2U, rendered_slots);
  const auto final = material.final_generations_for(rendered_slots, 2U, 7U);
  CHECK(final.has_value() == (omitted != "summary" && omitted != "slot" && omitted != "frame" && omitted != "conflict"));
  const bool complete_material =
   final && material.patched_slots.at(2U) == rendered_slots && material.published_tiles.at(2U) == rendered_slots.size() && !material.explore_stale_patch && !material.causal_inconsistent;
  CHECK(complete_material == (omitted == "none"));
  if (final) {
   CHECK(final->material == 2U);
   CHECK(final->cursor == 2U);
   CHECK(material.placeholder_slots.at(2U) == rendered_slots);
   CHECK(material.placeholder_cardinalities.at(2U) == rendered_slots.size());
  }
  if (omitted == "conflict") CHECK(material.causal_inconsistent);
 }
 NativeAudit initial;
 initial.consume_explore_evidence("placeholder.published", 0U);
 initial.consume_explore_evidence("acceptance.placeholder.slot", 0U, 10U);
 initial.consume_explore_evidence("acceptance.slot.patched", 0U, 10U);
 initial.consume_explore_evidence("explore.frame.published", 7U);
 initial.consume_explore_evidence("tile.batch.published", 1U);
 initial.join_gallery_publication(2U, rendered_slots);
 CHECK_FALSE(initial.acceptance_first_patch_exact);
 CHECK_FALSE(initial.placeholder_cardinalities.contains(2U));
 initial.consume_explore_evidence("acceptance.placeholder.slot", 1U, 11U);
 initial.join_gallery_publication(2U, rendered_slots);
 CHECK_FALSE(initial.acceptance_first_patch_exact);
 initial.join_gallery_publication(2U, rendered_slots);
 CHECK_FALSE(initial.acceptance_first_patch_exact);
 initial.consume_explore_evidence("acceptance.placeholder.complete", 2U);
 CHECK(initial.acceptance_first_patch_exact);
 CHECK(initial.partial_generation == 2U);
 CHECK(initial.partial_first_tile_count == 1U);
 CHECK_FALSE(initial.causal_inconsistent);
 CHECK_FALSE(initial.final_generations_for(rendered_slots, 2U, 8U).has_value());
 initial.consume(
  {{"kind", "gui_runtime"}, {"owner", "presentation"}, {"event", "presentation.frame.edge"}, {"source_session", 1U}, {"source_instance", 1U}, {"source_observation_revision", 10U},
   {"source_revision", 8U}, {"frame_revision", 8U}});
 initial.join_gallery_publication(2U, rendered_slots);
 CHECK_FALSE(initial.final_generations_for(rendered_slots, 2U, 8U).has_value());
 initial.join_gallery_publication(2U, rendered_slots);
 CHECK_FALSE(initial.final_generations_for(rendered_slots, 2U, 8U).has_value());
 initial.consume_explore_evidence("explore.frame.published", 8U);
 initial.join_gallery_publication(2U, rendered_slots);
 CHECK(initial.final_generations_for(rendered_slots, 2U, 8U).has_value());
 initial.augmentation_seeds.emplace(2U, 0U);
 CHECK(initial.augmentation_generation_for(0U, 8U) == 2U);
 CHECK_FALSE(initial.augmentation_generation_for(1U, 8U).has_value());
 for (const std::string_view missing : {"none", "bitmap", "wrong-ready", "extra-ready", "patch", "identity", "frame", "observation", "physical", "late-patch"}) {
  INFO("missing partial publication evidence: " << missing);
  NativeAudit partial;
  partial.consume_explore_evidence("placeholder.published", 0U);
  for (std::uint64_t slot = 0U; slot < 3U; ++slot) partial.consume_explore_evidence("acceptance.placeholder.slot", slot, slot + 10U);
  partial.consume_explore_evidence("acceptance.placeholder.complete", 3U);
  if (missing != "patch" && missing != "late-patch") partial.consume_explore_evidence("acceptance.slot.patched", 1U, missing == "identity" ? 12U : 11U);
  partial.consume_explore_evidence("explore.frame.published", 8U);
  if (missing != "physical")
   partial.consume(
    {{"kind", "gui_runtime"}, {"owner", "presentation"}, {"event", "presentation.frame.edge"}, {"source_session", 1U}, {"source_instance", 1U}, {"source_observation_revision", 11U},
     {"source_revision", 8U}, {"frame_revision", 8U}});
  if (missing == "late-patch") partial.consume_explore_evidence("acceptance.slot.patched", 1U, 11U);
  BrowserAudit browser;
  nlohmann::json snapshot{
   {"gallery_generation", 2U}, {"visible_indices", {10U, 11U, 12U}}, {"source_revision", missing == "frame" ? 9U : 8U}, {"source_observation_revision", missing == "observation" ? 12U : 11U}
  };
  if (missing != "bitmap") snapshot["ready_slots"] = std::vector<bool>{missing == "wrong-ready", missing != "wrong-ready", missing == "extra-ready"};
  browser.consume_gallery_generation(snapshot);
  REQUIRE(browser.bounds_valid);
  const auto& evidence = browser.gallery_generations.at(2U);
  partial.join_gallery_publication(2U, evidence.slots);
  // Even a complete receiver bitmap and Presentation receipt cannot
  // substitute for the native batch publication.
  CHECK_FALSE(partial.acceptance_first_patch_exact);
  CHECK_FALSE(partial.first_publication_ordinals.contains(2U));
  if (missing == "none") {
   partial.consume_explore_evidence("tile.batch.published", 1U);
   CHECK(partial.acceptance_first_patch_exact);
   CHECK(partial.partial_generation == 2U);
   CHECK(partial.partial_first_tile_count == 1U);
   CHECK(partial.first_patched_slots.at(2U) == std::map<std::uint64_t, std::uint64_t>{{1U, 11U}});
   partial.consume_explore_evidence("acceptance.slot.patched", 2U, 12U);
   partial.consume_explore_evidence("tile.batch.published", 2U);
   CHECK(partial.explore_ready_batch);
   CHECK_FALSE(partial.explore_tile_regressed);
  } else {
   CHECK_FALSE(partial.first_publication_ordinals.contains(2U));
  }
  snapshot["ready_slots"] = std::vector<bool>{true};
  BrowserAudit malformed;
  malformed.consume_gallery_generation(snapshot);
  CHECK_FALSE(malformed.bounds_valid);
  CHECK(malformed.gallery_generations.empty());
 }
}
TEST_CASE("surface join rejects duplicate claims and texture construction", "[workspace][audit]") {
 for (const char* repeated : {"firefox.workspace.claim_outcome", "iced.surface.texture_create"}) {
  SurfaceAudit audit;
  for (const char* event : browser_surface_events) {
   audit.browser(browser_surface_record(event));
   if (std::string_view{event} == repeated) audit.browser(browser_surface_record(event));
  }
  CHECK_FALSE(audit.failure.empty());
 }
}
TEST_CASE("surface join rejects otherwise complete traces for different physical identities", "[workspace][audit]") {
 SurfaceAudit audit;
 for (const char* event : native_surface_events) audit.native(native_surface_record(event, 12U));
 for (const char* event : browser_surface_events) audit.browser(browser_surface_record(event, 13U));
 CHECK_FALSE(audit.joined_failure().empty());
 CHECK_FALSE(audit.pending_supersession_completed());
}
enum class MissingHandoffEvidence {
 PendingDiscard,
 Reconstruction,
 CaptureBeforeDraw,
 DuplicateReconstruction,
 DifferentCompleted,
 Fallback,
 FallbackPublication,
 FallbackRequest,
 ReplacementPublication,
 AcquisitionAfterReconstruction,
 OlderCompleted,
 AbandonedFallback,
 AbandonedReplacement,
 FallbackSubmission,
 ReplacementSubmission,
 DuplicateFallbackSubmission,
 DuplicateReplacementSubmission
};
enum class HandoffSubmission { Submit, Omit, Duplicate, Abandon, Pending };
[[nodiscard]] SurfaceAudit pending_handoff(
 const std::optional<MissingHandoffEvidence> missing = std::nullopt, const bool pending_texture = true, const bool incumbent_after_admission = false, const bool retain_latest = false) {
 SurfaceAudit audit;
 const auto native = [&](const char* event, const std::uint64_t surface, const std::uint64_t publication = 1U) {
  auto record = native_surface_record(event, surface);
  record["sequence"] = surface;
  record["allocation_generation"] = surface;
  if (publication != 1U) {
   record["trace_id"] = 31U + publication;
   record["span_id"] = 31U + publication;
   if (scalar(record, "presentation_revision") != 0U) {
    record["value"] = publication;
    record["presentation_revision"] = publication;
    record["transfer_sequence"] = publication;
    record["timeline_ready"] = publication * 2U - 1U;
   }
  }
  audit.native(record);
 };
 const auto browser = [&](const char* event, const std::uint64_t surface, const std::uint64_t requested = 0U, const std::uint64_t publication = 1U,
                       const HandoffSubmission submission = HandoffSubmission::Submit) {
  auto record = browser_surface_record(event, surface);
  if (requested != 0U) record["requested_surface"] = SurfaceAudit::native_identity(native_surface_record("", requested));
  record["presentation_revision"] = publication;
  record["transfer_sequence"] = publication;
  record["timeline_ready"] = publication * 2U - 1U;
  record["timeline_release"] = publication * 2U;
  record["copy_layer"] = record["slot"] = (publication - 1U) % 2U;
  audit.browser(record);
  if (std::string_view{event} == "iced.surface.sample_draw_selected") {
   record["event"] = "iced.surface.draw_encoded";
   audit.browser(record);
   if (submission == HandoffSubmission::Submit || submission == HandoffSubmission::Duplicate || submission == HandoffSubmission::Pending) {
    record["event"] = "iced.surface.draw_submitted";
    audit.browser(record);
    if (submission == HandoffSubmission::Duplicate) audit.browser(record);
   }
   if (submission != HandoffSubmission::Pending) {
    record["event"] = submission == HandoffSubmission::Abandon ? "iced.frame.draw_abandoned" : "iced.frame.draw_settled";
    audit.browser(record);
   }
  }
 };
 constexpr std::uint64_t d = 11U, a = 12U, b = 13U, c = 14U;
 const bool newer_incumbent = incumbent_after_admission || missing == MissingHandoffEvidence::FallbackPublication || missing == MissingHandoffEvidence::AcquisitionAfterReconstruction ||
                              missing == MissingHandoffEvidence::OlderCompleted;
 const std::uint64_t retained_publication = newer_incumbent ? 2U : 1U;
 if (missing == MissingHandoffEvidence::DifferentCompleted)
  for (const char* event : native_surface_events) native(event, d);
 for (std::size_t stage = 0U; stage < 15U; ++stage) native(native_surface_events[stage], a);
 for (const auto surface : {b, c})
  for (std::size_t stage = 0U; stage < 4U; ++stage) native(native_surface_events[stage], surface);
 native("presentation.candidate.withdrawal", b);
 native("presentation.retirement", b);
 for (std::size_t stage = 4U; stage < 15U; ++stage) native(native_surface_events[stage], c);
 if (newer_incumbent)
  for (std::size_t stage = 7U; stage < 15U; ++stage) native(native_surface_events[stage], a, 2U);
 if (missing == MissingHandoffEvidence::ReplacementPublication)
  for (std::size_t stage = 7U; stage < 15U; ++stage) native(native_surface_events[stage], c, 2U);
 for (const auto surface : {a, c}) {
  if (retain_latest && surface == c) continue;
  native("presentation.active.withdrawal", surface);
  native("presentation.retirement", surface);
 }
 if (missing == MissingHandoffEvidence::DifferentCompleted)
  for (std::size_t stage = 0U; stage < 14U; ++stage) browser(browser_surface_events[stage], d);
 for (std::size_t stage = 0U; stage < 14U; ++stage) browser(browser_surface_events[stage], a);
 for (std::size_t stage = 0U; stage < 6U; ++stage)
  if (pending_texture || stage != 1U) browser(browser_surface_events[stage], b);
 if (newer_incumbent)
  for (std::size_t stage = 9U; stage < 13U; ++stage)
   if (stage != 12U || missing != MissingHandoffEvidence::AcquisitionAfterReconstruction) browser(browser_surface_events[stage], a, 0U, 2U);
 if (missing != MissingHandoffEvidence::Reconstruction)
  browser("iced.surface.renderer_reconstructed", missing == MissingHandoffEvidence::DifferentCompleted ? d : a, b, missing == MissingHandoffEvidence::OlderCompleted ? 1U : retained_publication);
 if (missing == MissingHandoffEvidence::DuplicateReconstruction) browser("iced.surface.renderer_reconstructed", a, b);
 if (missing == MissingHandoffEvidence::AcquisitionAfterReconstruction) browser("iced.surface.sample_acquired", a, 0U, 2U);
 if (missing != MissingHandoffEvidence::Fallback)
  browser("iced.surface.sample_draw_selected", a, pending_texture || missing == MissingHandoffEvidence::FallbackRequest ? b : a,
   missing == MissingHandoffEvidence::FallbackPublication ? 1U : retained_publication,
   missing == MissingHandoffEvidence::AbandonedFallback              ? HandoffSubmission::Abandon
   : missing == MissingHandoffEvidence::FallbackSubmission           ? HandoffSubmission::Omit
    : missing == MissingHandoffEvidence::DuplicateFallbackSubmission ? HandoffSubmission::Duplicate
                                                                     : HandoffSubmission::Submit);
 if (missing == MissingHandoffEvidence::AbandonedFallback && pending_texture) browser("iced.surface.sample_draw_selected", a, a, retained_publication);
 if (pending_texture || missing != MissingHandoffEvidence::PendingDiscard) browser("firefox.workspace.drop_received", b);
 for (std::size_t stage = 0U; stage < 2U; ++stage) browser(browser_surface_events[stage], c);
 if (pending_texture) {
  if (missing != MissingHandoffEvidence::PendingDiscard) browser("iced.surface.pending_discarded", b);
  browser("iced.surface.import_dropped", b);
  browser("iced.surface.texture_destroyed", b);
 }
 browser("firefox.workspace.retired", b);
 browser("iced.surface.sample_draw_selected", a, c, retained_publication);
 for (std::size_t stage = 2U; stage < 6U; ++stage) browser(browser_surface_events[stage], c);
 for (std::size_t stage = 6U; stage < 12U; ++stage) browser(browser_surface_events[stage], c);
 if (missing == MissingHandoffEvidence::CaptureBeforeDraw) {
  browser("iced.surface.sample_draw_selected", c);
  browser("iced.surface.sample_acquired", c);
 } else {
  browser("iced.surface.sample_acquired", c);
  browser("iced.surface.sample_draw_selected", a, c, retained_publication);
  if (missing == MissingHandoffEvidence::ReplacementPublication)
   for (std::size_t stage = 9U; stage < 13U; ++stage) browser(browser_surface_events[stage], c, 0U, 2U);
  browser("iced.surface.sample_draw_selected", c, 0U, 1U,
   missing == MissingHandoffEvidence::AbandonedReplacement              ? HandoffSubmission::Abandon
   : missing == MissingHandoffEvidence::ReplacementSubmission           ? HandoffSubmission::Omit
    : missing == MissingHandoffEvidence::DuplicateReplacementSubmission ? HandoffSubmission::Duplicate
                                                                        : HandoffSubmission::Submit);
  if (missing == MissingHandoffEvidence::AbandonedReplacement) browser("iced.surface.sample_draw_selected", c, a);
 }
 if (newer_incumbent) browser("iced.frame.sample_released", a, 0U, 2U);
 if (missing == MissingHandoffEvidence::ReplacementPublication) browser("iced.frame.sample_released", c, 0U, 2U);
 for (const auto surface : {a, c}) {
  if (retain_latest && surface == c) {
   browser("iced.surface.sample_draw_selected", c, c, 1U, HandoffSubmission::Pending);
   continue;
  }
  for (std::size_t stage = browser_live_stages; stage < browser_surface_events.size(); ++stage) browser(browser_surface_events[stage], surface);
 }
 if (missing == MissingHandoffEvidence::DifferentCompleted)
  for (std::size_t stage = browser_live_stages; stage < browser_surface_events.size(); ++stage) browser(browser_surface_events[stage], d);
 return audit;
}
TEST_CASE("rapid surface join requires a complete pending-candidate handoff", "[workspace][audit]") {
 const bool pending_texture = GENERATE(false, true);
 CAPTURE(pending_texture);
 const auto complete = pending_handoff(std::nullopt, pending_texture);
 REQUIRE(complete.joined_failure().empty());
 CHECK(complete.pending_supersession_completed());
 const auto progressed = pending_handoff(std::nullopt, pending_texture, true);
 INFO("post-admission incumbent completion: " << progressed.joined_failure());
 REQUIRE(progressed.joined_failure().empty());
 CHECK(progressed.pending_supersession_completed());
 const auto drawing = pending_handoff(std::nullopt, pending_texture, true, true);
 REQUIRE(drawing.evidence_settled());
 CHECK(drawing.pending_supersession_completed());
 for (const auto missing :
  {MissingHandoffEvidence::PendingDiscard, MissingHandoffEvidence::Reconstruction, MissingHandoffEvidence::CaptureBeforeDraw, MissingHandoffEvidence::DuplicateReconstruction,
   MissingHandoffEvidence::DifferentCompleted, MissingHandoffEvidence::Fallback, MissingHandoffEvidence::FallbackPublication, MissingHandoffEvidence::FallbackRequest,
   MissingHandoffEvidence::ReplacementPublication, MissingHandoffEvidence::AcquisitionAfterReconstruction, MissingHandoffEvidence::OlderCompleted, MissingHandoffEvidence::AbandonedFallback,
   MissingHandoffEvidence::AbandonedReplacement, MissingHandoffEvidence::FallbackSubmission, MissingHandoffEvidence::ReplacementSubmission, MissingHandoffEvidence::DuplicateFallbackSubmission,
   MissingHandoffEvidence::DuplicateReplacementSubmission}) {
  if (pending_texture && missing == MissingHandoffEvidence::FallbackRequest) continue;
  const auto audit = pending_handoff(missing, pending_texture);
  INFO("surface join: " << audit.joined_failure());
  if (missing != MissingHandoffEvidence::CaptureBeforeDraw && missing != MissingHandoffEvidence::DuplicateReconstruction && missing != MissingHandoffEvidence::AcquisitionAfterReconstruction &&
      missing != MissingHandoffEvidence::DuplicateFallbackSubmission && missing != MissingHandoffEvidence::DuplicateReplacementSubmission &&
      (pending_texture || missing != MissingHandoffEvidence::PendingDiscard))
   CHECK(audit.joined_failure().empty());
  else
   CHECK_FALSE(audit.joined_failure().empty());
  CHECK_FALSE(audit.pending_supersession_completed());
 }
}
[[nodiscard]] nlohmann::json atlas_draw_record(const std::uint64_t revision, const std::uint64_t first_row, const std::uint64_t rows, const double top) {
 nlohmann::json record{
  {"event", "iced.surface.draw_encoded"},
  {"control", kExploreGalleryControl},
  {"source_revision", revision},
  {"frame_revision", revision},
  {"presentation_revision", revision + 100U},
  {"content_session", 1U},
  {"source_kind", 1U},
  {"source_instance", 1U},
  {"dataset_identity", 11U},
  {"gallery_generation", revision},
  {"surface", "000000000000000b000000000000000c"},
  {"width", 512U},
  {"height", 1024U},
  {"layer", 0U},
  {"slot", 0U},
  {"content_width", 400U},
  {"content_height", 800U},
  {"row_capacity", 8U},
  {"row_origin", first_row % 8U},
  {"card_extent", 100U},
  {"augmentation_enabled", false},
  {"augmentation_seed", 0U},
  {"ready_slots", std::vector<bool>{true, true}},
  {"columns", 4U},
  {"rows", rows},
  {"first_row", first_row},
  {"matching_count", 300U},
  {"visible_indices", std::vector<std::uint64_t>{first_row * 4U, first_row * 4U + 1U}},
  {"preview_x", 18.0},
  {"preview_y", 6.0},
  {"preview_size", 114.0},
  {"bounds", std::array{30.0, top, 600.0, static_cast<double>(rows) * 150.0}},
  {"clip", std::array{30.0, 0.0, 600.0, 500.0}},
 };
 record["image"] = record["bounds"];
 return record;
}
TEST_CASE("Explore clipboard evidence requires an exact seed and authoritative restoration", "[workspace][audit]") {
 for (const std::string_view defect : {"none", "alternate", "target-mismatch", "baseline-collision", "typed-only", "rounded", "control", "persistence", "baseline", "revision"}) {
  INFO(defect);
  BrowserAudit audit;
  const auto entry = [](const char* event, const char* value, const std::uint64_t before, const std::uint64_t after) {
   return nlohmann::json{{"event", event}, {"control", "seed-field"}, {"detail", value}, {"a", before}, {"b", after}, {"c", 1U}, {"d", 1U}};
  };
  const auto* target = defect == "alternate" ? "9007199254740995" : "9007199254740993";
  const auto* baseline = defect == "alternate" || defect == "baseline-collision" ? "9007199254740993" : "73";
  audit.consume(entry("integration.explore_integer", target, 1U, 2U));
  audit.consume(entry("integration.explore_integer_paste_baseline", baseline, 3U, 0U));
  auto pasted = entry("integration.explore_integer_paste", target, 3U, 4U);
  if (defect == "target-mismatch") pasted["detail"] = "9007199254740995";
  if (defect == "rounded") pasted["detail"] = "9007199254740992";
  if (defect == "control") pasted["control"] = "another-field";
  if (defect == "persistence") pasted["d"] = 0U;
  if (defect != "typed-only") audit.consume(pasted);
  auto restored = entry("integration.explore_integer_paste_restored", baseline, 4U, 5U);
  if (defect == "baseline") restored["detail"] = "74";
  if (defect == "revision") restored["b"] = 4U;
  audit.consume(restored);
  CHECK(audit.explore_integer_precision);
  CHECK(audit.explore_paste_restored == (defect == "none" || defect == "alternate"));
 }
}
TEST_CASE("initial atlas completion requires nonblack canvas pixels for the exact publication", "[workspace][audit]") {
 constexpr std::uint64_t source = (1ULL << 53U) + 5U, presentation = source + 4U;
 const nlohmann::json completed{
  {"event", "integration.initial_atlas_complete"}, {"detail", "no-input-canvas-pixels"}, {"a", 17U}, {"b", 3U}, {"c", std::to_string(source)}, {"d", std::to_string(presentation)}
 };
 for (const auto* defect : {"missing", "black", "empty", "source", "publication", "none"}) {
  INFO(defect);
  BrowserAudit audit;
  nlohmann::json pixels{{"event", "integration.atlas_canvas_pixels"}, {"a", std::to_string(source)}, {"b", std::to_string(presentation)}, {"c", 4U}, {"d", 4U}};
  const std::string_view kind{defect};
  if (kind == "black") pixels["d"] = 0U;
  if (kind == "empty") {
   pixels["c"] = 0U;
   pixels["d"] = 0U;
  }
  if (kind == "source") pixels["a"] = std::to_string(source - 1U);
  if (kind == "publication") pixels["b"] = std::to_string(presentation - 1U);
  if (kind != "missing") audit.consume(pixels);
  audit.consume(completed);
  CHECK(audit.initial_atlas_complete == (kind == "none"));
 }
}
TEST_CASE("annotation canvas palette evidence preserves class hue contrast and solid control colors", "[workspace][audit]") {
 struct Sample final {
  std::array<double, 3U> expected;
  std::array<double, 3U> observed;
  double scale;
  bool valid;
  const char* event = "integration.annotation_pixel";
 };
 constexpr std::array samples{
  Sample{{255, 255, 0}, {255, 255, 0}, 1.0, true},
  Sample{{255, 255, 0}, {228, 229, 8}, 1148.0 / 2048.0, true},
  Sample{{255, 255, 0}, {247, 248, 26}, 1148.0 / 2048.0, true},
  Sample{{255, 255, 0}, {156, 171, 53}, 910.0 / 2048.0, true},
  Sample{{255, 80.52631258964539, 0}, {131, 80, 67}, 910.0 / 2048.0, true},
  Sample{{255, 80.52631258964539, 0}, {90, 80, 89}, 910.0 / 2048.0, false},
  Sample{{255, 80.52631258964539, 0}, {131, 67, 80}, 910.0 / 2048.0, false},
  Sample{{183.60000729560852, 82.62000024318695, 98.56424868106842}, {110, 81, 106}, 910.0 / 2048.0, true},
  Sample{{183.60000729560852, 82.62000024318695, 98.56424868106842}, {48, 80, 112}, 910.0 / 2048.0, false},
  Sample{{48, 80, 112}, {48, 80, 112}, 910.0 / 2048.0, true},
  Sample{{255, 255, 0}, {48, 80, 112}, 910.0 / 2048.0, false},
  Sample{{0, 255, 0}, {44, 218, 10}, 1148.0 / 2048.0, true},
  Sample{{0, 255, 0}, {55, 218, 10}, 1148.0 / 2048.0, false},
  Sample{{255, 255, 0}, {228, 229, 8}, 1.0, false},
  Sample{{255, 255, 0}, {255, 0, 0}, .5, false},
  Sample{{255, 255, 0}, {200, 200, 200}, .5, false},
  Sample{{255, 255, 0}, {200, 200, 80}, .5, false},
  Sample{{255, 255, 0}, {90, 90, 0}, .5, false},
  Sample{{255, 255, 255}, {228, 229, 228}, .5, false},
  Sample{{255, 255, 0}, {500, 500, 0}, .5, false},
  Sample{{255, 255, 0}, {255, 255, 0}, 0.0, false},
  Sample{{255, 255, 0}, {228, 229, 8}, .5, false, "integration.annotation_swatch"},
  Sample{{32, 32, 32}, {32, 32, 32}, .5, true, "integration.annotation_capability"},
 };
 constexpr std::uint64_t source = (1ULL << 53U) + 5U, presentation = source + 4U;
 const int stale = GENERATE(0, 1, 2);
 for (const auto& sample : samples) {
  BrowserAudit audit;
  audit.consume(
   {{"event", sample.event}, {"a", std::to_string(source)}, {"b", std::to_string(presentation)}, {"expected", sample.expected}, {"observed", sample.observed}, {"source_to_screen", sample.scale},
    {"matched", true}, {"sampled", 200U}, {"matching", 157U}});
  CHECK(audit.annotation_pixels_valid == sample.valid);
  if (std::string_view{sample.event} == "integration.annotation_pixel") {
   audit.consume({{"event", "integration.annotation_product"}, {"a", std::to_string(source - (stale == 1))}, {"b", std::to_string(presentation - (stale == 2))}});
   CHECK(audit.annotation_pixels_valid == (sample.valid && stale == 0));
  }
 }
}
TEST_CASE("Paired empty atlases replace displayed content through an actual acquired draw", "[workspace][audit]") {
 const std::string fault = GENERATE("none", "source", "acquisition", "unsubmitted", "visible_cells", "negative_count");
 CAPTURE(fault);
 BrowserAudit audit;
 const auto prior = atlas_draw_record(23U, 0U, 4U, 0.0);
 for (const auto* event : {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
  auto record = prior;
  record["event"] = event;
  audit.consume(record);
 }
 REQUIRE(audit.atlas_draws.valid);
 REQUIRE(audit.owned_atlas_current);
 REQUIRE_FALSE(audit.atlas_draws.empty_seen);
 auto empty = atlas_draw_record(24U, 0U, 4U, 0.0);
 empty["matching_count"] = 0U;
 empty["visible_indices"] = nlohmann::json::array();
 empty["ready_slots"] = nlohmann::json::array();
 if (fault == "visible_cells") {
  empty["visible_indices"] = std::vector<std::uint64_t>{0U};
  empty["ready_slots"] = std::vector<bool>{true};
 }
 if (fault == "negative_count") empty["matching_count"] = -1;
 for (const auto* event : {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
  const std::string_view name{event};
  if ((fault == "source" && name == "iced.gallery.source") || (fault == "acquisition" && name == "iced.surface.sample_acquired")) continue;
  auto record = empty;
  record["event"] = fault == "unsubmitted" && name == "iced.surface.draw_encoded" ? "iced.surface.sample_draw_selected" : event;
  audit.consume(record);
  CHECK(audit.owned_atlas_current);
  if (name != "iced.surface.draw_encoded") CHECK_FALSE(audit.atlas_draws.empty_seen);
 }
 CHECK(audit.atlas_draws.empty_seen == (fault == "none"));
 if (fault == "none") {
  REQUIRE(audit.atlas_draws.valid);
  REQUIRE(audit.atlas_draws.last_draw.has_value());
  CHECK(scalar(*audit.atlas_draws.last_draw, "source_revision") == 24U);
  CHECK(scalar(*audit.atlas_draws.last_draw, "matching_count") == 0U);
 }
}
TEST_CASE("atlas visibility requires an encoded intersecting draw with exact source rows", "[workspace][audit]") {
 const auto draw = atlas_draw_record(23U, 2U, 5U, -37.25);
 auto source = draw;
 source["event"] = "iced.gallery.source";
 auto capture = draw;
 capture["event"] = "iced.surface.sample_acquired";
 const nlohmann::json missing{{"event", "iced.surface.sample_draw_missing"}, {"control", kExploreGalleryControl}};
 BrowserAudit observed;
 observed.consume(missing);
 CHECK_FALSE(observed.owned_atlas_seen);
 CHECK_FALSE(observed.owned_atlas_interrupted);
 observed.consume(source);
 observed.consume(capture);
 observed.consume(draw);
 const auto& complete = observed.atlas_draws;
 CHECK(complete.valid);
 CHECK(complete.seen);
 CHECK(complete.drawn_rows.contains(2U));
 for (const auto* control : {"", kExploreGalleryControl, "explore.detail.workspace"}) {
  auto browser = observed;
  REQUIRE(browser.owned_atlas_seen);
  browser.consume({{"event", "iced.surface.sample_draw_missing"}, {"control", control}});
  CHECK(browser.owned_atlas_interrupted == (std::string_view{control} != "explore.detail.workspace"));
  browser.consume(missing);
  CHECK(browser.owned_atlas_interrupted);
  browser.consume(draw);
  CHECK(browser.owned_atlas_interrupted);
 }
 for (const auto* control : {"explore.detail.workspace", "workflow.visual.workspace", "unknown.workspace"}) {
  auto browser = observed;
  auto replacement = draw;
  replacement["control"] = control;
  browser.consume(replacement);
  const bool unknown = std::string_view{control} == "unknown.workspace";
  CHECK(browser.owned_atlas_current == unknown);
  browser.consume(missing);
  CHECK(browser.owned_atlas_interrupted == unknown);
  browser.consume(draw);
  CHECK(browser.owned_atlas_current);
  CHECK(browser.owned_atlas_seen);
  browser.consume(missing);
  CHECK(browser.owned_atlas_interrupted);
  browser.consume(replacement);
  CHECK(browser.owned_atlas_interrupted);
 }
 for (const auto* event : {"iced.gallery.source", "iced.surface.renderer_reconstructed", "iced.surface.sample_acquired", "iced.surface.sample_draw_selected"}) {
  auto browser = observed;
  auto pending = atlas_draw_record(24U, 3U, 5U, -37.25);
  pending["event"] = event;
  pending["control"] = "explore.detail.workspace";
  pending["surface"] = "000000000000000b000000000000000d";
  browser.consume(pending);
  CHECK(browser.owned_atlas_current);
  browser.consume(missing);
  CHECK(browser.owned_atlas_interrupted);
 }
 for (const auto* defect : {"offscreen", "grid", "row", "indices", "source", "source-instance", "session", "pending", "capture", "selection"}) {
  INFO(defect);
  AtlasDrawAudit audit;
  audit.consume(source);
  if (std::string_view{defect} != "capture") audit.consume(capture);
  auto invalid = draw;
  const std::string_view kind{defect};
  if (kind == "offscreen") invalid["image"][1] = 700.0;
  if (kind == "grid") invalid["rows"] = 4U;
  if (kind == "row") invalid["first_row"] = 10U;
  if (kind == "indices") invalid["visible_indices"][0] = 99U;
  if (kind == "source") invalid["source_revision"] = 24U;
  if (kind == "source-instance") invalid["source_instance"] = 2U;
  if (kind == "session") invalid["content_session"] = 3U;
  if (kind == "pending") invalid["presentation_revision"] = 2U;
  if (kind == "selection") invalid["event"] = "iced.surface.sample_draw_selected";
  audit.consume(invalid);
  CHECK_FALSE(audit.seen);
  if (kind != "selection") CHECK_FALSE(audit.valid);
 }
}
TEST_CASE("atlas stages require fresh complete draw identity and reject ambiguous sources", "[workspace][audit]") {
 AtlasDrawAudit complete;
 constexpr std::array names{"fractional", "row1", "row2", "row10", "row9", "end", "restored"};
 constexpr std::array<std::uint64_t, 7U> first_rows{0U, 1U, 2U, 10U, 9U, 71U, 0U};
 for (std::size_t index = 0U; index != names.size(); ++index) {
  const auto rows = index % 2U == 0U ? 5U : 4U;
  const double top = index == 5U ? -100.0 : (index == 0U || index == 2U ? -37.25 : 0.0);
  const auto draw = atlas_draw_record(23U + index, first_rows[index], rows, top);
  auto source = draw;
  source["event"] = "iced.gallery.source";
  auto capture = draw;
  capture["event"] = "iced.surface.sample_acquired";
  complete.consume(source);
  complete.consume(capture);
  complete.consume(draw);
  auto stage = draw;
  stage["event"] = "iced.surface.scroll_stage";
  stage["control"] = names[index];
  for (const auto* defect : {"source", "surface", "width", "height", "presentation", "row", "clip", "missing", "clipped"}) {
   CAPTURE(index, defect);
   auto invalid_audit = complete;
   auto invalid_stage = stage;
   const std::string_view kind{defect};
   if (kind == "source") invalid_stage["source_instance"] = 2U;
   if (kind == "surface") invalid_stage["surface"] = "000000000000000b000000000000000d";
   if (kind == "width") invalid_stage["width"] = 1024U;
   if (kind == "height") invalid_stage["height"] = scalar(stage, "height") + 1U;
   if (kind == "presentation") invalid_stage["presentation_revision"] = 1U;
   if (kind == "row") invalid_stage["first_row"] = 99U;
   if (kind == "clip") invalid_stage["clip"][1] = 20.0;
   if (kind == "missing") invalid_audit.last_draw.reset();
   if (kind == "clipped") {
    auto clipped = draw;
    clipped["event"] = "iced.surface.sample_draw_clipped";
    invalid_audit.consume(clipped);
   }
   invalid_audit.consume(invalid_stage);
   CHECK_FALSE(invalid_audit.valid);
  }
  complete.consume(stage);
  CHECK(complete.valid);
  CHECK(complete.stages.contains(names[index]));
  auto duplicate = complete;
  source["ready_slots"] = std::vector<bool>{true, true};
  source["gallery_generation"] = scalar(source, "gallery_generation") + 1U;
  source["source_observation_revision"] = scalar(source, "source_observation_revision") + 1U;
  duplicate.consume(source);
  CHECK(duplicate.valid);
  auto observed_draw = draw;
  observed_draw["gallery_generation"] = source["gallery_generation"];
  observed_draw["source_observation_revision"] = source["source_observation_revision"];
  duplicate.consume(observed_draw);
  CHECK(duplicate.valid);
  for (const auto* field : {"dataset_identity", "first_row", "content_width"}) {
   auto conflicting = complete;
   auto conflicting_source = source;
   conflicting_source[field] = scalar(source, field) + 1U;
   conflicting.consume(conflicting_source);
   CHECK_FALSE(conflicting.valid);
  }
  auto ambiguous = complete;
  source["source_instance"] = 2U;
  ambiguous.consume(source);
  CHECK_FALSE(ambiguous.valid);
 }
 CHECK(complete.grid_round_trip);
 CHECK(complete.stages.size() == names.size());
}
TEST_CASE("atlas grid transitions belong only to consecutive stages on one allocation", "[workspace][audit]") {
 constexpr std::array names{"fractional", "row1", "row2", "row10", "row9", "end", "restored"};
 const auto publish = [](AtlasDrawAudit& audit, nlohmann::json draw) {
  for (const auto* event : {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
   draw["event"] = event;
   audit.consume(draw);
  }
 };
 AtlasDrawAudit between_stages;
 for (std::size_t index = 0U; index != names.size(); ++index) {
  const std::array<std::uint64_t, 7U> first_rows{0U, 1U, 2U, 10U, 9U, 71U, 0U};
  const double top = index == 5U ? -100.0 : (index == 0U ? -37.25 : 0.0);
  auto draw = atlas_draw_record(70U + index, first_rows[index], 4U, top);
  publish(between_stages, draw);
  draw["event"] = "iced.surface.scroll_stage";
  draw["control"] = names[index];
  between_stages.consume(draw);
  if (index == 0U) publish(between_stages, atlas_draw_record(80U, 0U, 5U, -37.25));
 }
 CHECK(between_stages.valid);
 CHECK(between_stages.grid_round_trip);
 for (const auto* scenario : {"constant", "only-grow", "only-shrink", "surface-high", "surface-low", "width", "height"}) {
  INFO(scenario);
  const std::string_view kind{scenario};
  const bool replacement = kind == "surface-high" || kind == "surface-low" || kind == "width" || kind == "height";
  AtlasDrawAudit audit;
  // These valid draws contain a complete round trip but belong to no stage.
  for (std::uint64_t index = 0U; index != 3U; ++index) publish(audit, atlas_draw_record(10U + index, 0U, index == 1U ? 5U : 4U, 0.0));
  CHECK(audit.valid);
  CHECK_FALSE(audit.grid_round_trip);
  for (std::size_t index = 0U; index != names.size(); ++index) {
   std::uint64_t rows = 4U;
   if (kind == "only-grow") rows = index < 2U ? 4U : 5U;
   if (kind == "only-shrink") rows = index < 2U ? 5U : 4U;
   if (replacement) rows = index % 2U == 0U ? 5U : 4U;
   const std::array<std::uint64_t, 7U> first_rows{0U, 1U, 2U, 10U, 9U, 75U - rows, 0U};
   const double top = index == 5U ? 500.0 - static_cast<double>(rows) * 150.0 : (index == 0U || index == 2U ? -37.25 : 0.0);
   auto draw = atlas_draw_record(30U + index, first_rows[index], rows, top);
   if (index != 0U) {
    if (kind == "surface-high") draw["surface"] = "000000000000000d000000000000000c";
    if (kind == "surface-low") draw["surface"] = "000000000000000b000000000000000d";
    if (kind == "width") draw["width"] = 1024U;
    if (kind == "height") draw["height"] = scalar(draw, "height") + 1U;
   }
   publish(audit, draw);
   CHECK(audit.valid);
   draw["event"] = "iced.surface.scroll_stage";
   draw["control"] = names[index];
   audit.consume(draw);
   if (replacement && index == 1U) {
    CHECK_FALSE(audit.valid);
    CHECK(audit.stages.size() == 1U);
    break;
   }
   CHECK(audit.valid);
  }
  CHECK_FALSE(audit.grid_round_trip);
  if (!replacement) {
   CHECK(audit.stages.size() == names.size());
   CHECK(audit.staged_transitions == (kind == "only-grow" ? 1U : (kind == "only-shrink" ? 2U : 0U)));
  }
 }
}
TEST_CASE("Source retirement remains independent of a retained sample arena", "[workspace][audit]") {
 SurfaceAudit audit;
 for (std::size_t stage = 0U; stage < 15U; ++stage) audit.native(native_surface_record(native_surface_events[stage]));
 for (std::size_t stage = 0U; stage < browser_live_stages; ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 retire_surface_source(audit);
 REQUIRE(audit.failure.empty());
 CHECK(audit.surfaces.size() == 1U);
 CHECK(audit.sources.size() == 1U);
 CHECK(audit.evidence_settled());
 complete_surface_draw(audit);
 CHECK(audit.failure.empty());
 CHECK(audit.evidence_settled());
 audit.browser(browser_surface_record("firefox.workspace.source.retired"));
 CHECK_FALSE(audit.failure.empty());
}
TEST_CASE("Source withdrawal permits claimed initialization to finish before retirement", "[workspace][audit]") {
 const auto native_early = GENERATE(false, true);
 const auto browser_early = GENERATE(false, true);
 const auto install_native_timeline = GENERATE(false, true);
 SurfaceAudit audit;
 for (const bool browser : {false, true}) {
  const std::array events =
   browser
    ? std::
       array{"firefox.workspace.source.admitted", "firefox.workspace.source.claim_outcome", "firefox.workspace.source.ready", "firefox.workspace.source.withdrawal", "firefox.workspace.source.retired"}
    : std::array{"presentation.source.admission.enqueued", "presentation.source.admission.written", "presentation.source.ready", "presentation.source.withdrawal", "presentation.source.retirement"};
  const auto observe = [&](SurfaceAudit& target, const std::size_t stage) {
   if (browser)
    target.browser(browser_surface_record(events[stage]));
   else
    target.native(native_surface_record(events[stage]));
  };
  observe(audit, 0U);
  auto missing_claim = audit;
  observe(missing_claim, 2U);
  CHECK_FALSE(missing_claim.failure.empty());
  observe(audit, 1U);
  auto premature_retirement = audit;
  observe(premature_retirement, 4U);
  CHECK_FALSE(premature_retirement.failure.empty());
  const bool early = browser ? browser_early : native_early;
  if (!browser && !install_native_timeline) {
   observe(audit, 3U);
  } else {
   observe(audit, early ? 3U : 2U);
   observe(audit, early ? 2U : 3U);
  }
  auto duplicate = audit;
  observe(duplicate, 3U);
  CHECK_FALSE(duplicate.failure.empty());
  observe(audit, 4U);
  auto after_retirement = audit;
  observe(after_retirement, 2U);
  CHECK_FALSE(after_retirement.failure.empty());
  REQUIRE(audit.failure.empty());
 }
 CHECK(audit.evidence_settled());
}
TEST_CASE("Source cancellation settles the exact unclaimed admission without a ready product", "[workspace][audit]") {
 const auto omitted = GENERATE("", "failure", "withdrawal", "retirement");
 SurfaceAudit audit;
 for (const auto* event : {"presentation.source.admission.enqueued", "presentation.source.admission.written", "presentation.source.withdrawal", "presentation.source.retirement"})
  audit.native(native_surface_record(event));
 audit.browser(browser_surface_record("firefox.workspace.source.admitted"));
 if (std::string_view{omitted} != "withdrawal") audit.browser(browser_surface_record("firefox.workspace.source.withdrawal"));
 auto cancelled = browser_surface_record("firefox.workspace.source.import_failed");
 cancelled["code"] = 1U;
 if (std::string_view{omitted} != "failure") audit.browser(cancelled);
 if (std::string_view{omitted} != "retirement") audit.browser(browser_surface_record("firefox.workspace.source.retired"));
 CHECK(audit.evidence_settled() == std::string_view{omitted}.empty());
 if (std::string_view{omitted}.empty()) {
  audit.browser(cancelled);
  CHECK_FALSE(audit.failure.empty());
 }
}
TEST_CASE("Compatibility submissions preserve each physical layer and reuse its recorded extent", "[workspace][audit][copy]") {
 SurfaceAudit audit;
 audit.require_command_trace = true;
 for (std::size_t stage = 0; stage < 9; ++stage) audit.browser(browser_surface_record(browser_surface_events[stage]));
 const auto arena = SurfaceAudit::native_identity(native_surface_record(""));
 const auto first = SurfaceAudit::native_identity(native_surface_record("", 1012U));
 const auto next = SurfaceAudit::native_identity(native_surface_record("", 1013U));
 auto source = first;
 const auto admit_next_source = [&] {
  source = next;
  for (std::size_t stage = 6; stage < 9; ++stage) {
   auto admission = browser_surface_record(browser_surface_events[stage], 13U);
   admission["arena"] = arena;
   audit.browser(admission);
  }
 };
 const auto allocate = [&](unsigned active = 2) {
  audit.browser(
   {{"event", "firefox.workspace.command_allocation"}, {"surface", arena}, {"source", source}, {"fixed_commands", 2U}, {"active_commands", active}, {"probe_commands", 2U}, {"release_commands", 1U}});
 };
 const auto record = [&](std::string_view command, unsigned slot, unsigned width, unsigned release = 0, bool probe = false) {
  audit.browser(
   {{"event", "firefox.workspace.copy_recorded"}, {"surface", arena}, {"source", source}, {"command_buffer", command}, {"layer", slot}, {"copy_width", width}, {"copy_height", width / 2U},
    {"prior_release", release}, {"probe", probe}});
 };
 unsigned publication = 0;
 auto forward = [&](unsigned slot, unsigned active, unsigned copied, unsigned padding, std::string_view command, bool fallback = false, bool probe = false) {
  ++publication;
  auto frame = browser_surface_record("firefox.workspace.frame_forwarded");
  frame.update(
   {{"source", source}, {"presentation_revision", publication}, {"slot", slot}, {"copy_layer", slot}, {"content_width", active}, {"content_height", active / 2U}, {"padding_generation", padding},
    {"command_buffer", command}, {"copy_width", copied}, {"copy_height", copied / 2U}, {"pixel_probe", probe}, {"transfer_sequence", publication}, {"timeline_ready", publication * 2U - 1U},
    {"timeline_release", publication * 2U}, {"full_fallback", fallback}});
  audit.browser(frame);
  frame["event"] = "firefox.workspace.frame_dispatched";
  audit.browser(frame);
  return frame;
 };
 const auto complete_probe = [&](nlohmann::json frame, bool corrupt, unsigned replace_at = 3U, const nlohmann::json& replacement = nullptr) {
  frame["event"] = "firefox.workspace.padding_pixel";
  frame["completion"] = "Ok(true)";
  frame["marker_valid"] = true;
  const std::array points{std::pair{8U, 3U}, std::pair{7U, 4U}, std::pair{63U, 31U}};
  const std::array words{0U, UINT32_MAX, 11U};
  for (unsigned i = 0; i < points.size(); ++i) {
   frame.update({{"sample_index", i}, {"x", points[i].first}, {"y", points[i].second}, {"source_rgba", words[i]}, {"sample_rgba", words[i] + (corrupt && i == 2)}});
   if (i == replace_at) frame["source_rgba"] = frame["sample_rgba"] = replacement;
   audit.browser(frame);
  }
  frame["event"] = "firefox.workspace.copy_completed";
  audit.browser(frame);
 };
 const auto product = [&](unsigned slot) -> nlohmann::json {
  return {{"fd_verified", true}, {"arena", arena}, {"backing", source}, {"kind", 1U}, {"source", 23U}, {"publication", publication}, {"slot", slot}};
 };
 nlohmann::json canvas = nlohmann::json::array();
 const auto capture = [&](unsigned slot) { canvas.push_back({{"canvas_product", product(slot)}, {"canvas_image_draws", 1U}, {"submission", publication}}); };
 const auto missing_warm_copy = [&] {
  auto report = audit.observe_canvas_copies(canvas, false, 0);
  CHECK(report.at("outcome") == "missing_warmed_copy");
  return report;
 };
 SECTION("missing allocation evidence keeps the resource outcome unknown") {
  audit.require_command_trace = false;
  forward(0, 8, 64, 16, "full0");
  capture(0);
  CHECK(audit.submitted_image_work(product(0)).at("active_commands_allocated").is_null());
  const auto coverage = missing_warm_copy();
  CHECK(coverage.at("without_requested_commands") == 0U);
  CHECK(audit.failure.empty());
  return;
 }
 SECTION("malformed allocation count cannot represent a successful zero allocation") {
  nlohmann::json allocation{
   {"event", "firefox.workspace.command_allocation"}, {"surface", arena}, {"source", source}, {"fixed_commands", 2U}, {"active_commands", 0U}, {"probe_commands", 2U}, {"release_commands", 1U}
  };
  SECTION("absent") { allocation.erase("active_commands"); }
  SECTION("null") { allocation["active_commands"] = nullptr; }
  SECTION("numeric string") { allocation["active_commands"] = "0"; }
  SECTION("fractional") { allocation["active_commands"] = 0.5; }
  SECTION("negative") { allocation["active_commands"] = -1; }
  audit.browser(allocation);
  CHECK_FALSE(audit.failure.empty());
  const auto coverage = missing_warm_copy();
  CHECK(coverage.at("ready_copy_sources_without_requested_commands") == 0U);
  return;
 }
 SECTION("missing ordinary command allocation is separately reported") {
  allocate(0);
  record("full0", 0, 64);
  forward(0, 8, 64, 16, "full0");
  capture(0);
  const auto coverage = audit.observe_canvas_copies(canvas, false, 0);
  CHECK(coverage.at("outcome") == "command_resources_unavailable");
  CHECK(coverage.at("without_requested_commands") == 1U);
  // A different ready source in the same arena has no recorded allocation.
  admit_next_source();
  canvas.clear();
  audit.require_command_trace = false;
  forward(0, 8, 64, 16, "other_full");
  capture(0);
  const auto mixed = missing_warm_copy();
  CHECK(mixed.at("drawn_copy_sources") == 2U);
  CHECK(mixed.at("ready_copy_sources_missing_allocation") == 1U);
  CHECK(mixed.at("ready_copy_sources_without_requested_commands") == 1U);
  CHECK(audit.failure.empty());
  return;
 }
 allocate();
 record("full0", 0U, 64U);
 record("full1", 1U, 64U);
 forward(0, 64, 64, 8, "full0");
 SECTION("an all-full submitted stream with unknown write bounds lacks warmed coverage") {
  for (unsigned i = 0; i < 3; ++i) {
   forward(0, 8, 64, 0, "full0");
   capture(0);
  }
  static_cast<void>(missing_warm_copy());
  CHECK(audit.failure.empty());
  return;
 }
 forward(0, 8, 64, 16, "full0");
 forward(1, 8, 64, 16, "full1");  // Each independently sampled layer needs its own seed.
 SECTION("probe coverage requires a repeated smaller submission on the recorded probe handle") {
  record("probe0", 0, 8, 0, true);
  for (unsigned i = 0; i < 2; ++i) {
   complete_probe(forward(0, 8, 8, 16, "probe0", false, true), false);
   capture(0);
  }
  const auto coverage = audit.observe_canvas_copies(canvas, true, 0);
  REQUIRE(coverage.at("outcome") == "verified");
  CHECK(coverage.at("warmed").at("physical").at("pixel_probe") == true);
  CHECK(coverage.at("warmed").at("first_physical").at("command_recordings") == 1U);
  CHECK(coverage.at("warmed").at("physical").at("command_recordings") == 1U);
  CHECK(audit.failure.empty());
  return;
 }
 record("active0", 0, 8);
 forward(0, 8, 8, 16, "active0");
 capture(0);
 SECTION("a single sub-capacity submission lacks warmed coverage") {
  static_cast<void>(missing_warm_copy());
  return;
 }
 SECTION("rerecording an unchanged extent on every submission is not a warm recording") {
  record("active0", 0, 8, 8);
  forward(0, 8, 8, 16, "active0");
  capture(0);
  const auto coverage = missing_warm_copy();
  CHECK(coverage.at("partial") == 2U);
  CHECK(audit.failure.empty());
  return;
 }
 forward(0, 8, 8, 16, "active0");
 capture(0);
 SECTION("both physical copies require separate positive canvas submissions in this inventory") {
  SECTION("both products drawn in one command buffer") { canvas.back()["submission"] = canvas.front().at("submission"); }
  SECTION("second submit serial absent") { canvas.back().erase("submission"); }
  SECTION("first submit serial zero") { canvas.front()["submission"] = 0; }
  SECTION("second submit serial negative") { canvas.back()["submission"] = -1; }
  SECTION("second submit serial malformed") { canvas.back()["submission"] = "5"; }
  SECTION("collection ended before the second draw") {
   CHECK(audit.observe_canvas_copies(nlohmann::json::array({canvas.front()}), false, 0).at("outcome") == "missing_warmed_copy");
   canvas.erase(0);
  }
  static_cast<void>(missing_warm_copy());
  REQUIRE(audit.failure.empty());
  return;
 }
 const auto coverage = audit.observe_canvas_copies(canvas, false, 0);
 CHECK(coverage.at("outcome") == "verified");
 CHECK(coverage.at("warmed").at("physical").at("previous_copy") == 4U);
 CHECK(coverage.at("warmed").at("physical").at("seed") == 2U);
 CHECK(coverage.at("warmed").at("first_canvas").at("submission") != coverage.at("warmed").at("canvas").at("submission"));
 REQUIRE(audit.failure.empty());
 const auto warm = audit.submitted_image_work(product(0));
 REQUIRE_FALSE(warm.is_null());
 CHECK(warm.at("copied_texels") == 32U);
 CHECK(warm.at("command_submissions") == 2U);
 CHECK(warm.at("command_recordings") == 1U);
 CHECK(warm.at("command_buffers") == 7U);
 CHECK(audit.submitted_image_work(product(1)).is_null());
 SECTION("new source sharing this arena must seed the layer even with the same stamp") {
  admit_next_source();
  allocate();
  record("active0", 0, 8);
  forward(0, 8, 8, 16, "active0");
  CHECK_FALSE(audit.failure.empty());
 }
 SECTION("growth changes the proof and rerecord waits for the command's previous release") {
  forward(0, 16, 64, 24, "full0");
  record("active0", 0, 16, 10);
  forward(0, 16, 16, 24, "active0");
  CHECK(audit.failure.empty());
  CHECK(audit.submitted_image_work(product(0)).at("command_recordings") == 2U);
 }
 SECTION("command pressure preserves the larger recorded copy") {
  forward(0, 8, 64, 16, "full0", true);
  CHECK(audit.failure.empty());
  CHECK(audit.submitted_image_work(product(0)).at("full_fallback") == true);
 }
 SECTION("another layer's release cannot authorize resetting the active command") {
  record("active0", 0, 16, 6);
  CHECK_FALSE(audit.failure.empty());
 }
 SECTION("a command cannot claim fewer texels than it physically copies") {
  forward(0, 8, 8, 16, "full0");
  CHECK_FALSE(audit.failure.empty());
 }
 SECTION("probe requires matching completed active edges and capacity corner") {
  const bool corrupt = GENERATE(false, true);
  record("probe0", 0, 8, 0, true);
  auto frame = forward(0, 8, 8, 16, "probe0", false, true);
  complete_probe(frame, corrupt);
  CHECK(audit.failure.empty() == !corrupt);
 }
 SECTION("equal malformed words cannot satisfy the paired RGBA observation") {
  const unsigned position = GENERATE(0U, 1U, 2U);
  const auto malformed = GENERATE(nlohmann::json(nullptr), nlohmann::json(false), nlohmann::json("0"), nlohmann::json(-1), nlohmann::json(1.0), nlohmann::json(std::uint64_t{UINT32_MAX} + 1U));
  record("probe0", 0, 8, 0, true);
  complete_probe(forward(0, 8, 8, 16, "probe0", false, true), false, position, malformed);
  CHECK_FALSE(audit.failure.empty());
 }
}
TEST_CASE("Source publication audit requires exact physical receiver receipts", "[workspace][audit]") {
 for (const std::string_view fault : {"none", "missing", "duplicate", "reordered", "arena", "content", "presentation", "transfer", "source", "allocation", "source-generation", "source-width"}) {
  INFO("physical receipt fault: " << fault);
  SurfaceAudit audit;
  for (const auto* event : native_surface_events) {
   auto record = native_surface_record(event);
   if (std::string_view{event} == "presentation.source.read_submitted") {
    if (fault == "allocation") record["workspace_allocation"] = 999U;
    if (fault == "source") record["workspace_source_low"] = 999U;
   }
   if (std::string_view{event} == "presentation.source.ready") {
    if (fault == "source-generation") record["sequence"] = 8U;
    if (fault == "source-width") record["capacity_width"] = 65U;
   }
   audit.native(record);
  }
  for (const auto* event : browser_surface_events) {
   const std::string_view name{event};
   if (name == "firefox.workspace.copy_completed" && fault == "missing") continue;
   auto record = browser_surface_record(event);
   if (name == "firefox.workspace.frame_forwarded" && fault == "transfer") {
    record["transfer_sequence"] = 2U;
    record["timeline_ready"] = 3U;
    record["timeline_release"] = 4U;
   }
   if (name == "firefox.workspace.copy_completed") {
    if (fault == "arena") record["surface"] = SurfaceAudit::native_identity(native_surface_record("", 13U));
    if (fault == "content") record["content_sequence"] = 24U;
    if (fault == "presentation") record["presentation_revision"] = 2U;
   }
   if (name == "firefox.workspace.frame_dispatched" && fault == "reordered") audit.browser(browser_surface_record("firefox.workspace.copy_completed"));
   audit.browser(record);
   if (name == "firefox.workspace.copy_completed" && fault == "duplicate") audit.browser(record);
  }
  CHECK(audit.evidence_settled() == (fault == "none"));
  CHECK(audit.joined_failure().empty() == (fault == "none"));
 }
}
TEST_CASE("Source publication joins survive independent drains and retirement before copy evidence", "[workspace][audit]") {
 SurfaceAudit audit;
 for (const auto* event : browser_surface_events)
  if (std::string_view{event} != "firefox.workspace.copy_completed") audit.browser(browser_surface_record(event));
 for (const auto* event : native_surface_events) audit.native(native_surface_record(event));
 retire_surface_source(audit);
 REQUIRE(audit.failure.empty());
 CHECK_FALSE(audit.evidence_settled());
 audit.SettleScenario();
 CHECK(audit.surfaces.size() == 1U);
 CHECK(audit.sources.size() == 1U);
 audit.browser(browser_surface_record("firefox.workspace.copy_completed"));
 settle_surface_scenario(audit);
 CHECK(audit.sources.empty());
}
TEST_CASE("Direct fallback custody requires positive source read settlement without copy evidence", "[workspace][audit]") {
 for (const std::string_view fault : {"none", "missing", "mode", "copy", "early-destruction", "pending-release"}) {
  INFO("direct receipt fault: " << fault);
  SurfaceAudit audit;
  const auto native = [&](const char* event) {
   auto record = native_surface_record(event);
   record["direct_sampling"] = true;
   audit.native(record);
  };
  const auto browser = [&](const char* event) {
   auto record = browser_surface_record(event);
   record["direct_sampling"] = true;
   record["copy_width"] = record["copy_height"] = 0U;
   audit.browser(record);
  };
  for (std::size_t stage = 0U; stage < 13U; ++stage) native(native_surface_events[stage]);
  for (std::size_t stage = 0U; stage < browser_live_stages; ++stage) {
   if (std::string_view{browser_surface_events[stage]} == "firefox.workspace.copy_completed") continue;
   browser(browser_surface_events[stage]);
   if (std::string_view{browser_surface_events[stage]} == "iced.surface.texture_create") browser("iced.surface.source_texture_create");
  }
  REQUIRE(audit.failure.empty());
  CHECK(audit.evidence_settled());
  CHECK_FALSE(audit.joined_failure().empty());
  if (fault == "none") {
   const auto receipt = browser_surface_record("firefox.workspace.frame_dispatched");
   const nlohmann::json product{
    {"fd_verified", true}, {"arena", receipt.at("arena")}, {"backing", receipt.at("source")}, {"kind", receipt.at("content_session")}, {"source", receipt.at("content_sequence")},
    {"publication", receipt.at("presentation_revision")}, {"slot", receipt.at("slot")}
   };
   const auto canvas = nlohmann::json::array({{{"canvas_image_draws", 1U}, {"canvas_product", product}, {"submission", 1U}}});
   CHECK(audit.observe_canvas_copies(nlohmann::json::array(), false, 0).at("outcome") == "missing_submitted_route");
   const auto coverage = audit.observe_canvas_copies(canvas, false, 0);
   CHECK(coverage.at("outcome") == "copy_route_unavailable");
   CHECK(coverage.at("copies") == 0U);
   auto mixed = audit;
   for (std::size_t stage = 0; stage < 8; ++stage) mixed.browser(browser_surface_record(browser_surface_events[stage], 13U));
   auto allocation = browser_surface_record("firefox.workspace.command_allocation", 13U);
   allocation.update({{"fixed_commands", 2U}, {"active_commands", 0U}, {"probe_commands", 0U}, {"release_commands", 1U}});
   mixed.browser(allocation);
   CHECK(mixed.observe_canvas_copies(nlohmann::json::array(), false, 0).at("outcome") == "copy_route_unavailable");
   mixed.browser(browser_surface_record("firefox.workspace.source.ready", 13U));
   const auto routes = mixed.observe_canvas_copies(nlohmann::json::array(), false, 0);
   CHECK(routes.at("ready_direct_sources") == 1U);
   CHECK(routes.at("ready_copy_sources") == 1U);
   CHECK(routes.at("copies") == 0U);
   CHECK(routes.at("ready_copy_sources_without_requested_commands") == 1U);
   CHECK(routes.at("outcome") == "missing_warmed_copy");
   CHECK(mixed.failure.empty());
  }
  browser("iced.surface.sample_draw_selected");
  browser("iced.surface.draw_encoded");
  browser("iced.surface.draw_submitted");
  CHECK(audit.evidence_settled());
  CHECK_FALSE(audit.joined_failure().empty());
  if (fault != "pending-release") browser("iced.frame.draw_settled");
  if (fault == "early-destruction") browser("iced.surface.source_texture_destroyed");
  if (fault == "copy") browser("firefox.workspace.copy_completed");
  browser("iced.frame.sample_released");
  CHECK_FALSE(audit.evidence_settled());
  native("presentation.release_wait.started");
  CHECK_FALSE(audit.evidence_settled());
  native("presentation.release_wait.completed");
  CHECK_FALSE(audit.evidence_settled());
  if (fault == "mode")
   audit.browser(browser_surface_record("firefox.workspace.read_settled"));
  else if (fault != "missing")
   browser("firefox.workspace.read_settled");
  browser("firefox.workspace.withdrawal");
  browser("iced.surface.source_texture_destroyed");
  browser("iced.surface.texture_destroyed");
  browser("firefox.workspace.retired");
  native("presentation.active.withdrawal");
  native("presentation.retirement");
  INFO(audit.joined_failure());
  CHECK(audit.joined_failure().empty() == (fault == "none"));
 }
}
TEST_CASE("Release-only custody settles exact GPU work without creating a page sample", "[workspace][audit]") {
 const bool direct = GENERATE(false, true);
 const bool receiver_first = GENERATE(false, true);
 SurfaceAudit audit;
 const auto native = record_source_transfer(audit, false, direct);
 audit.browser(release_only_record("firefox.workspace.release_only_submitted"));
 REQUIRE(audit.failure.empty());
 CHECK_FALSE(audit.evidence_settled());
 native("presentation.release_wait.started");
 CHECK_FALSE(audit.evidence_settled());
 if (receiver_first) {
  audit.browser(release_only_record("firefox.workspace.release_only_completed"));
  CHECK_FALSE(audit.evidence_settled());
 }
 native("presentation.release_wait.completed");
 if (!receiver_first) {
  CHECK_FALSE(audit.evidence_settled());
  audit.browser(release_only_record("firefox.workspace.release_only_completed"));
 }
 // CLEANUP-IGNORE: Evidence settlement and lookup expose different custody, metadata and release-only audit outcomes; the audit and key factories are already shared.
 REQUIRE(audit.evidence_settled());
 const auto& state = audit.surfaces.at(SurfaceAudit::native_identity(native_surface_record("")));
 CHECK(state.receipts.at(1U).release_only);
 CHECK(state.receipts.at(1U).direct_sampling == direct);
 CHECK(state.transfers.at({1U, 1U}).released);
 CHECK(state.samples.empty());
 CHECK(state.custody.empty());
 CHECK(audit.draws.empty());
}
TEST_CASE("Two completed outputs join independent presentation and release-only custody", "[workspace][audit]") {
 SurfaceAudit audit;
 record_source_transfer(audit);
 for (std::size_t stage = 4U; stage < 15U; ++stage) {
  auto record = native_surface_record(native_surface_events[stage]);
  if (stage < 7U) record["surface_low"] = 1013U;
  record["workspace_source_low"] = 1013U;
  record["workspace_allocation"] = 2013U;
  record["trace_id"] = 32U;
  record["span_id"] = 32U;
  record["frame_revision"] = 24U;
  record["source_revision"] = 24U;
  if (stage >= 10U) {
   record["value"] = 2U;
   record["presentation_revision"] = 2U;
  }
  audit.native(record);
 }
 for (std::size_t stage = 6U; stage < browser_live_stages; ++stage) {
  auto record = browser_surface_record(browser_surface_events[stage]);
  const auto source = SurfaceAudit::native_identity(native_surface_record("", 1013U));
  if (stage < 9U) record["surface"] = source;
  record["source"] = source;
  record["workspace_allocation"] = 2013U;
  record["content_sequence"] = 24U;
  record["frame_revision"] = 24U;
  record["presentation_revision"] = 2U;
  audit.browser(record);
 }
 audit.browser(release_only_record("firefox.workspace.release_only_submitted"));
 audit.browser(release_only_record("firefox.workspace.release_only_completed"));
 REQUIRE(audit.failure.empty());
 // CLEANUP-IGNORE: Evidence settlement and lookup expose different custody, metadata and release-only audit outcomes; the audit and key factories are already shared.
 REQUIRE(audit.evidence_settled());
 const auto& state = audit.surfaces.at(SurfaceAudit::native_identity(native_surface_record("")));
 CHECK(state.receipts.size() == 2U);
 CHECK(state.receipts.at(1U).release_only);
 CHECK_FALSE(state.receipts.at(2U).release_only);
 CHECK(state.transfers.at({1U, 1U}).released);
 CHECK(state.transfers.at({2U, 1U}).released);
 REQUIRE(state.samples.size() == 1U);
 CHECK(state.samples.at(2U) == 24U);
 REQUIRE(audit.draws.size() == 1U);
 CHECK(state.custody.at(2U).selected == 1U);
}
TEST_CASE("Release-only receipts require unique physical identity and completion", "[workspace][audit]") {
 const std::string fault =
  GENERATE("missing_submission", "missing_completion", "duplicate_submission", "duplicate_completion", "source", "publication", "transfer", "session", "frame", "ready", "release", "slot", "layer");
 CAPTURE(fault);
 SurfaceAudit audit;
 record_source_transfer(audit);
 auto submitted = release_only_record("firefox.workspace.release_only_submitted");
 auto completed = release_only_record("firefox.workspace.release_only_completed");
 if (fault == "source") completed["source"] = SurfaceAudit::native_identity(native_surface_record("", 13U));
 if (fault == "publication") completed["presentation_revision"] = 2U;
 if (fault == "transfer") completed["transfer_sequence"] = 2U;
 if (fault == "session") completed["content_session"] = 2U;
 if (fault == "frame") completed["content_sequence"] = 24U;
 if (fault == "ready") completed["timeline_ready"] = 3U;
 if (fault == "release") completed["timeline_release"] = 4U;
 if (fault == "slot" || fault == "layer") submitted[fault] = 0U;
 if (fault != "missing_submission") audit.browser(submitted);
 if (fault == "duplicate_submission") audit.browser(submitted);
 if (fault != "missing_completion") audit.browser(completed);
 if (fault == "duplicate_completion") audit.browser(completed);
 CHECK_FALSE(audit.evidence_settled());
}
TEST_CASE("Release-only terminal custody requires positive native completion or retained ownership", "[workspace][audit]") {
 const bool retained = GENERATE(false, true);
 SurfaceAudit audit;
 record_source_transfer(audit, false);
 audit.browser(release_only_record("firefox.workspace.release_only_submitted"));
 audit.native({{"event", "shutdown.requested"}});
 audit.native({{"event", "shutdown.firefox_terminal"}});
 REQUIRE(audit.failure.empty());
 CHECK_FALSE(audit.evidence_settled());
 audit.native(native_surface_record(retained ? "presentation.terminal_read.retained" : "presentation.terminal_read.completed"));
 if (!retained) audit.native(native_surface_record("presentation.retirement"));
 REQUIRE(audit.evidence_settled());
 CHECK(audit.joined_failure().empty());
 const auto& state = audit.surfaces.at(SurfaceAudit::native_identity(native_surface_record("")));
 CHECK(state.receipts.at(1U).stage == 2U);
 CHECK(state.transfers.at({1U, 1U}).terminal == (retained ? SurfaceAudit::TerminalRead::Retained : SurfaceAudit::TerminalRead::Completed));
}
TEST_CASE("Capacity retry preserves logical publication with a new physical source transfer", "[workspace][audit]") {
 SurfaceAudit audit;
 record_source_transfer(audit, false);
 // An unacquired offer is replaceable without a GPU release or sample copy.
 REQUIRE(audit.evidence_settled());
 for (std::size_t stage = 7U; stage < 15U; ++stage) {
  auto record = native_surface_record(native_surface_events[stage]);
  record["trace_id"] = 32U;
  record["span_id"] = 32U;
  if (stage >= 10U) {
   record["transfer_sequence"] = 2U;
   record["timeline_ready"] = 3U;
  }
  // The newer observation still selects the actual retained revision 23.
  record["source_observation_revision"] = 30U;
  audit.native(record);
 }
 for (std::size_t stage = 9U; stage < browser_live_stages; ++stage) {
  auto record = browser_surface_record(browser_surface_events[stage]);
  record["transfer_sequence"] = 2U;
  record["timeline_ready"] = 3U;
  record["timeline_release"] = 4U;
  audit.browser(record);
 }
 REQUIRE(audit.failure.empty());
 CHECK(audit.evidence_settled());
 audit.browser(browser_surface_record("firefox.workspace.copy_completed"));
 CHECK_FALSE(audit.failure.empty());
}
TEST_CASE("Unacquired offers reject invented physical settlement receipts", "[workspace][audit]") {
 for (const auto* event : {"firefox.workspace.frame_released", "firefox.workspace.copy_completed", "firefox.workspace.read_settled"}) {
  SurfaceAudit audit;
  record_source_transfer(audit, false);
  REQUIRE(audit.evidence_settled());
  audit.browser(browser_surface_record(event));
  CHECK_FALSE(audit.failure.empty());
 }
}
TEST_CASE("Detached unacquired offers retire without inventing physical read custody", "[workspace][audit]") {
 SurfaceAudit audit;
 record_source_transfer(audit, false);
 audit.browser(browser_surface_record("firefox.workspace.source.withdrawal"));
 REQUIRE(audit.failure.empty());
 CHECK(audit.evidence_settled());
 const auto& state = audit.surfaces.at(SurfaceAudit::native_identity(native_surface_record("")));
 CHECK(state.receipts.empty());
 CHECK_FALSE(state.transfers.begin()->second.releasing);
 CHECK(state.samples.empty());
}
TEST_CASE("Source admission audit requires canonical allocation provenance", "[workspace][audit]") {
 for (const auto* field :
  {"sequence", "capacity_width", "capacity_height", "workspace_source_high", "workspace_source_low", "workspace_allocation", "workspace_bytes", "workspace_pitch", "workspace_width",
   "workspace_height"}) {
  SurfaceAudit audit;
  auto record = native_surface_record("presentation.source.admission.enqueued");
  record.erase(field);
  audit.native(record);
  CHECK_FALSE(audit.failure.empty());
 }
 for (const auto* field : {"arena", "width", "height", "workspace_allocation"}) {
  SurfaceAudit audit;
  auto record = browser_surface_record("firefox.workspace.source.admitted");
  record.erase(field);
  audit.browser(record);
  CHECK_FALSE(audit.failure.empty());
 }
}
TEST_CASE("held placeholder motion evidence uses only the target hover interval", "[workspace][audit]") {
 for (const std::string_view timing : {"earlier", "during", "later"}) {
  BrowserAudit audit;
  const nlohmann::json motion{
   {"event", "integration.explore_mouse"}, {"detail", "shared-input-admitted"}, {"a", 150.0}, {"b", 50.0}, {"c", static_cast<std::uint64_t>(mmltk::controller::WorkspaceMouseKind::Motion)}
  };
  audit.consume(motion);
  auto draw = atlas_draw_record(77U, 10U, 4U, 0.0);
  draw["ready_slots"] = std::vector<bool>{true, false};
  for (const auto* event : {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
   draw["event"] = event;
   audit.consume(draw);
  }
  auto pixel = draw;
  pixel["event"] = "integration.atlas_ready_cell";
  pixel["compiled_index"] = 40U;
  pixel["sampled_pixels"] = 16U;
  pixel["cell_sample_x"] = 50000U;
  pixel["cell_sample_y"] = 50000U;
  pixel["cell_sample_rgba"] = 0xff705030U;
  pixel["matched"] = true;
  audit.consume(pixel);
  draw["event"] = "iced.surface.scroll_stage";
  draw["control"] = "held-visible";
  audit.consume(draw);
  REQUIRE(audit.atlas_draws.valid);
  REQUIRE(audit.held_visible_ordinal != 0U);
  if (timing == "during") audit.consume(motion);
  audit.consume({{"event", "integration.pending_hover"}, {"a", 41U}, {"b", 77U}});
  if (timing == "later") audit.consume(motion);
  CHECK(audit.held_placeholder_motion(41U, 77U) == (timing == "during"));
  CHECK_FALSE(audit.held_placeholder_motion(40U, 77U));
  CHECK_FALSE(audit.held_placeholder_motion(41U, 78U));
 }
}
TEST_CASE("fixed gallery return rejects any intermediate readiness or ready-pixel loss", "[workspace][audit]") {
 for (const std::string_view defect : {"none", "placeholder", "missing-cell", "black-cell", "wrong-cell", "origin", "capacity", "clip"}) {
  INFO(defect);
  AtlasDrawAudit audit;
  constexpr std::array names{"return-cached", "return-aligned", "return-extra", "return-restored"};
  for (std::size_t step = 0U; step < names.size(); ++step) {
   const auto rows = step == 2U ? 6U : 5U;
   auto draw = atlas_draw_record(300U + step, 0U, rows, step == 2U ? -75.0 : 0.0);
   draw["clip"][3] = 712.5;
   std::vector<std::uint64_t> indices(rows * 4U);
   std::iota(indices.begin(), indices.end(), 0U);
   draw["visible_indices"] = indices;
   draw["ready_slots"] = std::vector<bool>(indices.size(), true);
   if (step == 2U && defect == "placeholder") draw["ready_slots"][0] = false;
   auto source = draw;
   source["event"] = "iced.gallery.source";
   audit.consume(source);
   auto acquired = draw;
   acquired["event"] = "iced.surface.sample_acquired";
   audit.consume(acquired);
   if (step == 2U && defect == "origin") draw["row_origin"] = 8U;
   if (step == 2U && defect == "capacity") draw["content_height"] = 600U;
   if (step == 2U && defect == "clip") draw["clip"][3] = 750.0;
   audit.consume(draw);
   for (const auto index : indices) {
    if (step == 2U && defect == "missing-cell" && index == 0U) continue;
    auto pixel = draw;
    pixel["event"] = "integration.atlas_ready_cell";
    pixel["compiled_index"] = index;
    pixel["sampled_pixels"] = 16U;
    pixel["cell_sample_x"] = 50000U;
    pixel["cell_sample_y"] = 50000U;
    pixel["cell_sample_rgba"] = step == 2U && defect == "wrong-cell" && index == 0U ? 0xff806040U : 0xff705030U;
    pixel["overlay_boxes"] = true;
    pixel["overlay_masks"] = true;
    pixel["overlay_labels"] = true;
    pixel["matched"] = !(step == 2U && defect == "black-cell" && index == 0U);
    audit.consume(pixel);
   }
   draw["event"] = "iced.surface.scroll_stage";
   draw["control"] = names[step];
   audit.consume(draw);
  }
  CHECK((audit.valid && audit.return_round_trip) == (defect == "none"));
 }
}
TEST_CASE("physical ledger distinguishes abandonment and rejects obsolete image copies", "[workspace][audit]") {
 for (const std::string_view defect : {"none", "settlement", "early-release", "native-copy", "capture"}) {
  SurfaceAudit audit;
  for (const auto* event : native_surface_events) audit.native(native_surface_record(event));
  for (const auto* event : browser_surface_events) {
   if (std::string_view{event} == "iced.surface.draw_submitted") continue;
   if (std::string_view{event} == "iced.frame.draw_settled") {
    if (defect == "early-release") audit.browser(browser_surface_record("iced.frame.sample_released"));
    if (defect == "settlement") continue;
    event = "iced.frame.draw_abandoned";
   }
   audit.browser(browser_surface_record(event));
  }
  if (defect == "native-copy") audit.native(native_surface_record("presentation.copy.started"));
  if (defect == "capture") audit.browser(browser_surface_record("iced.surface.capture_encoded"));
  CHECK(audit.joined_failure().empty() == (defect == "none"));
 }
}
TEST_CASE("read admission checks actual eligible demand and independently clipped neighbor windows", "[workspace][audit]") {
 for (const std::string_view defect : {"none", "immediate", "preferred", "outside"}) {
  NativeAudit audit;
  nlohmann::json admission{
   {"kind", "gui_runtime"}, {"event", "gallery.read.scheduled"}, {"sequence", 7U}, {"detail", 20U}, {"admission_position", 20U}, {"admission_columns", 4U}, {"admission_first_row", 6U},
   {"admission_row_count", 5U}, {"admission_forward", true}, {"admission_tier", 2U}, {"admission_immediate_eligible", 0U}, {"admission_forward_eligible", 0U}, {"admission_backward_eligible", 7U}
  };
  if (defect == "immediate") admission["admission_immediate_eligible"] = 1U;
  if (defect == "preferred") admission["admission_forward_eligible"] = 1U;
  if (defect == "outside") admission["admission_position"] = 0U;
  audit.consume(admission);
  CHECK(audit.admission_seen);
  CHECK(audit.admission_priority_valid == (defect == "none"));
 }
}
TEST_CASE("cached viewport evidence joins initial readiness before new read admission", "[workspace][audit]") {
 for (const bool forward : {false, true}) {
  for (const bool restored_first : {false, true}) {
   NativeAudit audit;
   audit.consume({{"kind", "gui_runtime"}, {"owner", "explore"}, {"event", "acceptance.placeholder.slot"}, {"sequence", 7U}, {"value", 0U}, {"detail", 20U}, {"capacity_width", 1U}});
   audit.consume({{"kind", "gui_runtime"}, {"owner", "explore"}, {"event", "acceptance.placeholder.slot"}, {"sequence", 7U}, {"value", 1U}, {"detail", 21U}, {"capacity_width", 0U}});
   const nlohmann::json restored{
    {"kind", "gui_runtime"}, {"owner", "explore"}, {"event", "acceptance.placeholder.complete"}, {"sequence", 7U}, {"value", 2U}, {"capacity_width", 1U}, {"admission_columns", 2U},
    {"admission_first_row", 10U}, {"admission_row_count", 1U}, {"admission_forward", forward}
   };
   const nlohmann::json admission{
    {"kind", "gui_runtime"}, {"owner", "explore"}, {"event", "gallery.read.scheduled"}, {"sequence", 7U}, {"detail", 21U}, {"admission_position", 21U}, {"admission_columns", 2U},
    {"admission_first_row", 10U}, {"admission_row_count", 1U}, {"admission_forward", forward}, {"admission_tier", 0U}
   };
   audit.consume(restored_first ? restored : admission);
   audit.consume(restored_first ? admission : restored);
   CHECK(audit.cached_first_valid == restored_first);
   CHECK(audit.initial_cache.at(7U).slots == std::set<std::uint64_t>{0U});
   CHECK(audit.initial_cache.at(7U).forward == forward);
   CHECK(audit.admission_priority_valid);
  }
 }
}
}  // namespace mmltk::acceptance::wayland
namespace mmltk::acceptance::wayland {
namespace {
void native_dataset_frame(BrowserAudit& audit, std::uint64_t generation, std::string_view defect = "none") {
 using mmltk::backend::data::DatasetCompileUnit;
 audit.consume({{"event", "integration.compile_progress"}, {"control", "train.compile_dataset.progress"}, {"detail", "pixels"}, {"a", generation}, {"b", 1234}, {"c", 5678}, {"d", 0}});
 const auto row = [&](const char* id, const std::string& caption, nlohmann::json facts, bool work = false) {
  facts["generation"] = defect == "wrong-generation" ? generation + 1U : generation;
  if (!work && defect == "missing-unit") facts.erase("unit");
  if (!work && defect == "invalid-unit") facts["unit"] = 255U;
  if (!(work && defect == "missing-work") && !(defect == "opening" && std::string_view(id) == "train.dataset.progress.pixels"))
   audit.consume({{"event", "integration.dataset_draw"}, {"control", id}, {"detail", caption}, {"a", 1}, {"b", 2}, {"c", 100}, {"d", 32}});
  if (defect != "missing-facts") audit.consume({{"event", work ? "integration.dataset_native_work" : "integration.dataset_native_track"}, {"control", id}, {"detail", facts.dump()}});
 };
 row("train.dataset.progress.work",
  defect == "wrong-work"       ? "Pixels · 2,345 / 9,876"
  : defect == "wrong-grouping" ? "Pixels · 1234 / 5678"
                               : "Pixels · 1,234 / 5,678",
  {{"phase", 6U}, {"completed", 1234U}, {"total", 5678U}}, true);
 row("train.dataset.progress.acquisition", defect == "opening" ? "Acquisition" : "Acquisition\nNo acquisition needed · 0 KiB",
  {{"activity", 1U}, {"unit", static_cast<std::uint8_t>(DatasetCompileUnit::Bytes)}, {"completed", 0U}, {"total", 0U}, {"known", true}, {"active", false}, {"complete", true}, {"invalidated", 0U}});
 row("train.dataset.progress.labels", "Labels/masks\nWaiting · 2,345 / 9,876 rows",
  {{"activity", 0U}, {"unit", static_cast<std::uint8_t>(DatasetCompileUnit::Rows)}, {"completed", 2345U}, {"total", 9876U}, {"known", true}, {"active", false}, {"complete", false},
   {"invalidated", 0U}});
 row("train.dataset.progress.pixels",
  defect == "empty-status"   ? ""
  : defect == "wrong-status" ? "Pixels\nWaiting · 2,345 / 9,876 images"
   : defect == "wrong-unit"  ? "Pixels\nCompiling image pixels · 2,345 / 9,876 rows"
                             : "Pixels\nCompiling image pixels · 2,345 / 9,876 images",
  {{"activity", 5U}, {"unit", static_cast<std::uint8_t>(DatasetCompileUnit::Images)}, {"completed", 2345U}, {"total", 9876U}, {"known", true}, {"active", true}, {"complete", false},
   {"invalidated", 0U}});
 audit.consume({{"event", "integration.dataset_frame"}, {"a", defect == "fixture" ? 200U : defect == "completed" ? 102U : 100U}});
}
}  // namespace
namespace {
void native_compile_resizes(BrowserAudit& audit, std::uint64_t generation, std::string_view defect = "none") {
 for (unsigned step = 0; step < 4; ++step) {
  const unsigned width = step == 0 ? 480 : 960, height = step == 0 ? 900 : 720;
  nlohmann::json facts{
   {"step", step}, {"generation", generation}, {"before_revision", 2U}, {"revision", 3U}, {"root_revision", 3U}, {"css", {width, height}}, {"backing", {width, height}},
   {"configured", {width, height}}, {"root", {0, 0, width, height}}, {"ui_root", {0, 0, width, height}}, {"root_scale", 1}, {"device_scale", 1}, {"inputs", 0}, {"viewport", {width, height}},
   {"prior_viewport", {1280, 1024}}, {"request_sequence", 4U}, {"root_before_draw", 5U}, {"ui_root_sequence", 6U},
   {"transition", {{"event", "iced.window.presented"}, {"sequence", 7U}, {"pending_resize", false}, {"width", width}, {"height", height}}}
  };
  if (defect == "quiet-progress") facts["revision"] = facts["root_revision"] = 2U;
  if (defect == "stale-ui-root") facts["ui_root"][2] = width - 100;
  if (defect == "stale-root") facts["root"][2] = width - 100;
  if (defect == "stale-configure") facts["configured"][1] = height - 1;
  if (defect == "input-wakeup") facts["inputs"] = 1;
  if (defect == "stale-progress") facts["revision"] = 1;
  if (defect == "stale-root-revision") facts["root_revision"] = 2;
  if (defect == "stale-draw") facts["root_before_draw"] = 3;
  if (defect == "stale-ui-draw") facts["ui_root_sequence"] = 4;
  if (defect == "stale-presentation") facts["transition"]["sequence"] = 6;
  if (defect == "pending-resize") facts["transition"]["pending_resize"] = true;
  if (defect == "no-present") facts["transition"]["event"] = "iced.window.requested";
  if (defect == "unchanged-viewport") facts["prior_viewport"] = facts["viewport"];
  audit.consume({{"event", "integration.compile_resize"}, {"control", "train.compile_dataset.progress"}, {"detail", facts.dump()}});
 }
}
}  // namespace
TEST_CASE("Annotation uses the full desktop width and overflows only below the minimum", "[workspace][audit]") {
 for (const auto& [viewport, page] : std::array<std::pair<double, double>, 7>{{{1019, 1020}, {1020, 1020}, {1500, 1500}, {1920, 1920}, {2560, 2560}, {1920, 1500}, {1019, 1019}}}) {
  BrowserAudit audit;
  audit.consume({{"event", "integration.annotation_layout"}, {"detail", viewport < 1020 ? "narrow" : "wide"}, {"a", page * 0.62}, {"b", page * 0.19}, {"c", page}, {"d", viewport}});
  CHECK(audit.annotation_layout_valid == (page == std::max(1020.0, viewport)));
 }
 for (const auto& [center, right, valid] : std::array<std::tuple<int, int, bool>, 5>{{{637, 258, true}, {380, 258, false}, {637, 485, false}, {637, 0, false}, {430, 460, false}}}) {
  BrowserAudit audit;
  audit.consume({{"event", "integration.annotation_layout"}, {"detail", "wide"}, {"a", center}, {"b", right}, {"c", 1122}, {"d", 1122}});
  CHECK(audit.annotation_layout_valid == valid);
 }
}
TEST_CASE("active compile resize evidence requires current native state and a new presented root", "[workspace][audit]") {
 for (const std::string defect :
  {"none", "quiet-progress", "stale-root", "stale-ui-root", "stale-configure", "input-wakeup", "stale-progress", "stale-root-revision", "stale-draw", "stale-ui-draw", "stale-presentation",
   "pending-resize", "no-present", "unchanged-viewport"}) {
  BrowserAudit audit;
  native_dataset_frame(audit, 1U);
  native_compile_resizes(audit, 1U, defect);
  CHECK(audit.compile_resize_complete(1U) == (defect == "none" || defect == "quiet-progress"));
 }
}
TEST_CASE("native drawn work requires correlated exact captions and track meaning", "[workspace][audit]") {
 for (const std::string defect :
  {"none", "opening", "missing-work", "wrong-work", "wrong-grouping", "empty-status", "wrong-status", "wrong-unit", "missing-unit", "invalid-unit", "wrong-generation", "missing-facts", "fixture",
   "completed"}) {
  BrowserAudit audit;
  native_dataset_frame(audit, 1U, defect);
  CHECK(audit.compile_tracks.size() == (defect == "none" ? 3U : 0U));
  CHECK(audit.dataset_native_generations.contains(1U) == (defect == "none"));
 }
}
TEST_CASE("native captions wait for complete exposure without forgiving corrupt facts", "[workspace][audit]") {
 for (const std::string defect : {"opening", "wrong-generation"}) {
  BrowserAudit audit;
  native_dataset_frame(audit, 1U, defect);
  CHECK_FALSE(audit.dataset_native_generations.contains(1U));
  CHECK(audit.dataset_native_valid == (defect == "opening"));
  native_dataset_frame(audit, 1U);
  CHECK(audit.dataset_native_generations.contains(1U));
  CHECK(audit.dataset_native_valid == (defect == "opening"));
 }
}
TEST_CASE("successful compile cannot replace real active cancellation and restart", "[workspace][audit]") {
 BrowserAudit audit;
 const auto bounds = [&](const char* control, const char* detail, double y, double height) {
  audit.consume({{"event", "integration.control_bounds"}, {"control", control}, {"detail", detail}, {"a", 10}, {"b", y}, {"c", 200}, {"d", height}});
 };
 bounds("train.compile_dataset.progress", "compile-placement", 30.0, 180.0);
 bounds("train.compile_dataset", "compile-placement", 214.0, 28.0);
 audit.consume({{"event", "integration.dataset_complete"}, {"a", 1U}});
 CHECK_FALSE(audit.dataset_complete);
 native_dataset_frame(audit, 1U);
 native_compile_resizes(audit, 1U);
 audit.consume({{"event", "integration.compile_cancelled"}, {"detail", "native-inactive"}, {"a", 1U}, {"b", 0U}});
 audit.consume({{"event", "integration.dataset_complete"}, {"a", 2U}});
 CHECK_FALSE(audit.dataset_complete);
 native_dataset_frame(audit, 2U);
 native_compile_resizes(audit, 2U);
 audit.consume({{"event", "integration.dataset_complete"}, {"a", 2U}});
 CHECK(audit.dataset_complete);
 // The terminal status reuses the progress widget, but belongs to a later layout.
 bounds("train.compile_dataset.progress", "", 30.0, 220.0);
 CHECK(audit.compile_progress.height == 180.0);
 CHECK(audit.compile_action.y - audit.compile_progress.y - audit.compile_progress.height == 4.0);
 CHECK_FALSE(audit.dataset_presentation_complete());
}
TEST_CASE("drawn Coconut geometry rejects clipping, alignment and text regressions", "[workspace][audit]") {
 for (const bool narrow : {false, true})
  for (const std::string defect :
   {"none", "wrapped", "fractional-wrap", "missing-viewport", "missing-paint", "clip-leak", "non-peer", "wrong-indent", "flattened", "description-gap", "description-alignment", "description-size",
    "recovery-size", "recovery-double-size", "recovery-fractional", "missing-reference", "recovery-reference", "recovery-line-height"}) {
   BrowserAudit audit;
   const auto rectangle = [&](const char* event, const std::string& id, std::array<double, 4> bounds) {
    audit.consume({{"event", event}, {"control", id}, {"a", bounds[0]}, {"b", bounds[1]}, {"c", bounds[2]}, {"d", bounds[3]}});
   };
   if (defect != "missing-viewport") rectangle("integration.dataset_viewport", "dataset.presentation", {0, 0, 400, 400});
   rectangle("integration.dataset_draw", "train.dataset.benchmark_choices", {10, 10, 380, 350});
   rectangle("integration.dataset_draw", "train.dataset.coconut_options", {10, 80, 380, 250});
   const auto paint = [&](const std::string& id, std::array<double, 4> bounds, std::array<double, 4> label, std::array<double, 4> clip, double size, double line) {
    rectangle("integration.dataset_draw", id, bounds);
    if (defect == "missing-paint") return;
    rectangle("integration.dataset_paint", id, bounds);
    rectangle("integration.dataset_label", id, label);
    if (defect == "clip-leak") clip[1] -= 1.0;
    rectangle("integration.dataset_clip", id, clip);
    rectangle("integration.dataset_font", id, {size, line, 0, 0});
   };
   paint("train.dataset.benchmark.custom", {10, 10, 150, 20}, {34, 10.9, 126, 18.2}, {10, 10, 380, 350}, 14, 18.2);
   const double peer_x = defect == "non-peer" ? 12.0 : 10.0;
   paint("train.dataset.benchmark.coconut", {peer_x, 40, 150, 20}, {peer_x + 24, 40.9, 126, 18.2}, {10, 10, 380, 350}, 14, 18.2);
   const double child_x = defect == "flattened" ? 10.0 : narrow ? 26.0 : 34.0;
   // The real Setup sidebar leaves at most 205 pixels for this caption.
   // Correct small text therefore wraps even in the ordinary-width window.
   const double recovery_height = defect == "recovery-double-size" ? 62.4 : defect == "recovery-size" ? 36.4 : defect == "recovery-fractional" ? 39.0 : 31.2;
   const auto recovery_x = defect == "wrong-indent" ? child_x + 4 : child_x;
   paint("train.dataset.coconut.recover_dropped_masks", {recovery_x, 90, 229, recovery_height}, {recovery_x + 24, 90, 205, recovery_height}, {10, 80, 380, 250}, 12, 15.6);
   if (defect != "missing-paint" && defect != "missing-reference")
    rectangle("integration.dataset_label_reference", "train.dataset.coconut.recover_dropped_masks",
     {defect == "recovery-reference" ? 204.0 : 205.0, defect == "recovery-fractional" ? 39.0 : 31.2, 12, defect == "recovery-line-height" ? 16.0 : 15.6});
   double y = 160;
   for (const auto* id : {"train.dataset.validation.coconut", "train.dataset.validation.stock", "train.dataset.validation.coconut_stock"}) {
    paint(id, {child_x, y, 200, 20}, {child_x + 24, y + 0.9, 176, 18.2}, {10, 80, 380, 250}, 14, 18.2);
    const double x = child_x + (defect == "description-alignment" ? 26 : 24);
    const double height = defect == "wrapped" ? 31.2 : defect == "fractional-wrap" ? 23.4 : 15.6;
    const double top = y + (defect == "description-gap" && y == 160 ? 24 : narrow ? 22 : 25);
    paint(std::string(id) + ".description", {x, top, 205, height}, {x, top, 205, height}, {10, 80, 380, 250}, defect == "description-size" ? 14 : 12, 15.6);
    y += 60;
   }
   audit.consume({{"event", "integration.dataset_frame"}, {"a", narrow ? 121U : 5U}});
   CHECK(audit.dataset_geometry_valid == (defect == "none" || defect == "wrapped"));
   CHECK(audit.failed_before_termination() == (!audit.dataset_geometry_valid || !audit.dataset_dividers_valid));
   if (defect == "none" || defect == "wrapped") {
    CHECK(audit.dataset_coconut_layouts.contains({narrow, "recovery"}));
    CHECK(audit.dataset_coconut_layouts.size() == 5U);
   }
   CHECK_FALSE(audit.dataset_transitions_complete());
  }
}
TEST_CASE("Dataset transitions reject moved and resized absolute viewports", "[workspace][audit]") {
 for (std::size_t dimension = 0; dimension < 5U; ++dimension) {
  BrowserAudit audit;
  std::array<double, 5> viewport{0, 0, 400, 400, 0};
  const auto frame = [&](std::uint64_t key) {
   audit.consume({{"event", "integration.dataset_viewport"}, {"a", viewport[0]}, {"b", viewport[1]}, {"c", viewport[2]}, {"d", viewport[3]}});
   audit.consume({{"event", "integration.dataset_frame"}, {"a", key}, {"b", viewport[4]}});
  };
  frame(20U);
  CHECK(audit.dataset_geometry_valid);
  viewport[dimension] += 1.0;
  frame(1U);
  CHECK_FALSE(audit.dataset_geometry_valid);
 }
}
TEST_CASE("Dataset reversal joins actual closing and reopening draws before settlement", "[workspace][audit]") {
 for (const std::string defect : {"none", "missing-baseline", "missing-closing", "missing-reopening", "settled-close", "wrong-full", "duplicate"}) {
  BrowserAudit audit;
  if (defect != "missing-baseline") audit.dataset_transition_frames[25U].push_back({0, 217, 0, 0, 0, 0, 0, 0, 0});
  if (defect != "missing-closing") audit.dataset_transition_frames[6U].push_back({0, 180, 0, 0, 0, 0, 0, 0, 0});
  if (defect != "missing-reopening") audit.dataset_transition_frames[6U].push_back({0, 190, 0, 0, 0, 0, 0, 0, 0});
  const nlohmann::json record{
   {"event", "integration.dataset_reversal"}, {"control", "train.dataset.coconut_options"}, {"detail", "actual-draw"}, {"a", defect == "wrong-full" ? 218 : 217},
   {"b", defect == "settled-close" ? 0 : 180}, {"c", 190}, {"d", 1U}
  };
  audit.consume(record);
  if (defect == "duplicate") audit.consume(record);
  CHECK(audit.dataset_reversal == (defect == "none"));
 }
}
TEST_CASE("Dataset component audit rejects source and lifecycle presentation substitutions", "[workspace][audit]") {
 for (const std::string defect : {"none", "raw-bytes", "duplicate-cache", "false-total", "wrong-work", "terminal-bars"}) {
  BrowserAudit audit;
  const auto row = [&](const char* id, const std::string& detail) {
   audit.consume({{"event", "integration.dataset_draw"}, {"control", id}, {"detail", detail}, {"a", 10}, {"b", 10}, {"c", 200}, {"d", 50}});
  };
  row("train.dataset.progress.area", "");
  row("train.dataset.progress.work", defect == "wrong-work" ? "Pixels · 2,345 / 9,876" : "Pixels · 1,234 / 5,678");
  row("train.dataset.progress.acquisition", defect == "false-total" ? "Acquisition\nAcquiring sources · 2.3 KiB / 9.6 KiB" : "Acquisition\nAcquiring sources · 2.3 KiB / ?");
  row("train.dataset.progress.labels", "Labels/masks\nWaiting · 2,345 / 9,876");
  row("train.dataset.progress.pixels", "Pixels\nCompiling image pixels · 2,345 / 9,876 images");
  row("train.dataset.progress.source.objects365v2", defect == "raw-bytes"         ? "Objects365 v2 · Cached\n91268055040 · 345491 images"
                                                    : defect == "duplicate-cache" ? "Objects365 v2 · Cached\n85.0 GiB · 345,491 images\nCache hit"
                                                                                  : "Objects365 v2 · Cached\n85.0 GiB · 345,491 images");
  audit.consume({{"event", "integration.dataset_frame"}, {"a", defect == "terminal-bars" ? 205U : 200U}});
  audit.consume({{"event", "integration.dataset_fixture"}, {"a", defect == "terminal-bars" ? 5U : 0U}, {"b", defect == "terminal-bars" ? 205U : 200U}, {"c", 4U}, {"d", 1U}});
  CHECK(audit.dataset_presentation_valid == (defect == "none"));
  CHECK(audit.compile_tracks.empty());
 }
}
TEST_CASE("Dataset terminal presentation requires complete captions and collapsed failure rows", "[workspace][audit]") {
 for (const bool complete : {false, true}) {
  BrowserAudit audit;
  const auto draw = [&](std::string_view caption, double height) {
   audit.consume({{"event", "integration.dataset_draw"}, {"control", "train.dataset.progress.area"}, {"detail", caption}, {"a", 10}, {"b", 10}, {"c", 200}, {"d", height}});
   audit.consume({{"event", "integration.dataset_frame"}, {"a", 207U}});
  };
  draw("Completed", 15.6);
  CHECK(audit.dataset_presentation_valid);
  CHECK_FALSE(audit.dataset_fixture_caption_frame);
  if (complete) draw("Completed\nLocal fixture output", 37.2);
  audit.consume({{"event", "integration.dataset_fixture"}, {"a", 7U}, {"b", 207U}, {"c", 4U}, {"d", 1U}});
  CHECK(audit.dataset_presentation_valid == complete);
 }
 for (const std::string defect : {"none", "retained-text", "retained-space"}) {
  BrowserAudit audit;
  audit.consume(
   {{"event", "integration.dataset_draw"}, {"control", "train.dataset.progress.area"}, {"detail", defect == "retained-text" ? "Failed" : ""}, {"a", 10}, {"b", 10}, {"c", 200},
    {"d", defect == "retained-space" ? 15.6 : 0.0}});
  audit.consume({{"event", "integration.dataset_frame"}, {"a", 206U}});
  audit.consume({{"event", "integration.dataset_fixture"}, {"a", 6U}, {"b", 206U}, {"c", 4U}, {"d", 1U}});
  CHECK(audit.dataset_presentation_valid == (defect == "none"));
 }
}
TEST_CASE("Dataset divider pixel audit requires both geometry and matching color evidence", "[workspace][audit]") {
 for (const std::string defect : {"none", "missing-stroke", "short-span", "extra-gap", "wrong-color", "off-center"}) {
  BrowserAudit audit;
  audit.consume(
   {{"event", "integration.dataset_divider_pixels"}, {"control", "train.dataset.benchmark_divider"}, {"a", 200U}, {"b", 200}, {"c", defect == "short-span" ? 150 : 200},
    {"d", defect == "missing-stroke" ? 0 : 1}, {"scale", 1}, {"center", 7.5}, {"centroid", defect == "off-center" ? 6.5 : 7.5}, {"gap", defect == "extra-gap" ? 1 : 0},
    {"matched", defect != "wrong-color"}});
  CHECK(audit.dataset_divider_pixels.size() == (defect == "none" ? 1U : 0U));
 }
}
TEST_CASE("Dataset sampled progress is joined to each phase and track", "[workspace][audit]") {
 for (unsigned stage = 0; stage < 9U; ++stage) {
  const auto sample = [&](bool stale) {
   BrowserAudit audit;
   auto bars = nlohmann::json::array();
   if (stage < 4U || stale) {
    for (unsigned i = 0; i < 3U; ++i) {
     const bool blank = stage < 2U && i == 0U;
     const unsigned filled = stale && i == 2U ? 99U : stage >= 2 ? 196U : blank ? 0U : 44U;
     bars.push_back({{"blank", blank}, {"radius", 2}, {"width", 200}, {"checked", blank || stage >= 2 ? 196U : 194U}, {"filled", filled}});
    }
   }
   audit.consume(
    {{"event", "integration.dataset_pixels"}, {"detail", stage == 6U ? "empty-component" : "component-canvas"}, {"a", 200U + stage}, {"b", 200U}, {"c", stage == 6U ? 0U : 500U},
     {"d", stage == 6U ? 0U : 25U}, {"bars", bars}});
   return audit.dataset_fixture_pixels.contains(200U + stage);
  };
  CHECK(sample(false));
  CHECK_FALSE(sample(true));
 }
}
TEST_CASE("Dataset presentation requires complete scoped custody evidence", "[workspace][audit]") {
 for (const std::string defect :
  {"none", "missing", "duplicate", "stale-scope", "wrong-key", "retired-read", "extra-snapshot", "missing-count", "missing-stimulus", "conflicting-outcome", "missing-rendered", "retired-rendered",
   "duplicate-rendered", "missing-deferred", "failed-restoration", "unchanged-owner", "missing-drain", "post-retirement-work", "replacement-scratch", "replacement-report"}) {
  BrowserAudit audit;
  // Supply the independent existing fixture predicate; custody cannot borrow
  // success from those geometry/pixel cases or from native lifecycle facts.
  audit.dataset_narrow_status_readable = true;
  for (const auto base : {200U, 209U, 218U, 227U}) {
   for (unsigned stage = 0; stage < 9U; ++stage) {
    const auto key = base + stage;
    audit.dataset_fixture_cases.insert(key);
    audit.dataset_fixture_pixels.insert(key);
    audit.dataset_fixture_heights[key] = stage < 5U ? 100.0 : stage == 6U ? 0.0 : 20.0;
    for (const auto* id : {"train.dataset.benchmark_divider", "train.dataset.dimensions_divider"}) audit.dataset_divider_pixels.emplace(key, id);
   }
   audit.dataset_fixture_frames[base + 5U] = {100.0, 60.0, 20.0};
  }
  CHECK_FALSE(audit.dataset_presentation_complete());
  for (unsigned step = 1U; step <= 6U; ++step) {
   const bool stimulus = step == 1U || step == 2U || step == 4U || step == 5U;
   const bool observed = step == 1U || step == 3U || step == 6U;
   nlohmann::json record{
    {"event", "integration.dataset_custody"}, {"control", "dataset.presentation"}, {"detail", "admitted"}, {"case", step}, {"scope", 100U + step}, {"key", 200U}, {"snapshots", 0U}, {"reads", 0U},
    {"reports", 0U}, {"stimulus", false}, {"owner", step == 6U ? 2U : 1U}
   };
   audit.consume(record);
   if (stimulus) {
    record["detail"] = "stimulus";
    record["stimulus"] = true;
    if (step == 4U) {
     record["original_width"] = 640U;
     record["current_width"] = 641U;
    }
    if (!(defect == "missing-stimulus" && step == 1U)) audit.consume(record);
   }
   auto deferred = record;
   deferred["detail"] = "deferred";
   deferred["current_owner"] = step == 5U ? 2U : 1U;
   deferred["owner_current"] = step != 5U;
   deferred["request_current"] = step == 4U;
   deferred["current_scope"] = step == 2U ? 103U : step == 4U ? 104U : 0U;
   deferred["current_key"] = step == 5U ? 0U : 200U;
   deferred["geometry_current"] = step != 4U;
   if (step == 4U && defect != "missing-deferred") audit.consume(deferred);
   if (observed || (step == 2U && defect == "retired-rendered")) {
    for (unsigned index = 0U; index < 3U; ++index) {
     if (defect == "missing-rendered" && step == 3U && index == 0U) continue;
     audit.consume(
      {{"event", index == 0U ? "integration.dataset_pixels" : "integration.dataset_divider_pixels"},
       {"control", index == 0U                                     ? "dataset.presentation"
                   : index == 1U || defect == "duplicate-rendered" ? "train.dataset.benchmark_divider"
                                                                   : "train.dataset.dimensions_divider"},
       {"a", 200U}, {"custody_scope", 100U + step}, {"custody_case", step}});
    }
   }
   record["detail"] = observed ? "observed" : "invalidated";
   record["snapshots"] = observed ? 1U : 0U;
   record["reads"] = observed ? 3U : 0U;
   record["reports"] = observed ? 3U : 0U;
   if (step == 2U) {
    if (defect == "stale-scope") record["scope"] = 101U;
    if (defect == "wrong-key") record["key"] = 201U;
    if (defect == "retired-read") record["reads"] = 1U;
    if (defect == "missing-count") record.erase("reports");
    if (defect == "conflicting-outcome") record["detail"] = "observed";
   }
   if (step == 3U && defect == "extra-snapshot") record["snapshots"] = 2U;
   if (!(step == 2U && defect == "missing")) audit.consume(record);
   if (step == 2U && defect == "duplicate") audit.consume(record);
   if (!observed) {
    auto extra = record;
    extra["snapshots"] = 0U;
    extra["reads"] = 0U;
    extra["reports"] = 0U;
    extra["current_owner"] = step == 5U ? 2U : 1U;
    extra["scratch_empty"] = true;
    extra["owner_reports"] = 0U;
    if (step == 5U) {
     extra["detail"] = "replaced";
     if (defect == "unchanged-owner") extra["current_owner"] = 1U;
     audit.consume(extra);
    }
    if (step != 4U) audit.consume(deferred);
    if (step == 4U) {
     extra["detail"] = "restored";
     extra["current_width"] = defect == "failed-restoration" ? 641U : 640U;
     audit.consume(extra);
    }
    extra["detail"] = "drained";
    extra["restored"] = true;
    extra["scratch_unchanged"] = true;
    extra["reports_unchanged"] = true;
    if (step == 2U && defect == "post-retirement-work") extra["reads"] = 1U;
    if (step == 5U && defect == "replacement-scratch") extra["scratch_empty"] = false;
    if (step == 5U && defect == "replacement-report") extra["owner_reports"] = 1U;
    if (!(step == 2U && defect == "missing-drain")) audit.consume(extra);
   }
  }
  CHECK(audit.dataset_presentation_complete() == (defect == "none"));
 }
}
TEST_CASE("workflow action pixels require a complete measured label and balanced frame insets", "[workspace][audit]") {
 for (const auto height : {46.0, 68.0}) {
  const nlohmann::json record{
   {"event", "integration.primary_action.pixels"},
   {"control", "annotation.save"},
   {"label", "Save Annotations"},
   {"active", false},
   {"width", 200.0},
   {"height", height},
   {"segments", 0},
   {"band_leaks", 0},
   {"screen_bounds", {11.0, 101.0, 200.0, height}},
   {"label_bounds", {16.0, 101.0, 190.0, height}},
   {"frame_bounds", {10.0, 100.0, 202.0, height + 2.0}},
   {"clip_bounds", {0.0, 52.0, 640.0, 428.0}},
  };
  BrowserAudit audit;
  audit.consume(record);
  CHECK_FALSE(audit.failed);
  CHECK(audit.primary_idle_labels.contains("Save Annotations"));
  auto padded = record;
  padded["frame_bounds"] = {7.0, 98.0, 208.0, height + 6.0};
  BrowserAudit alternative;
  alternative.consume(padded);
  CHECK_FALSE(alternative.failed);
  for (const auto& [field, index, value] : std::initializer_list<std::tuple<const char*, std::size_t, double>>{
        {"screen_bounds", 0, 12.0}, {"screen_bounds", 1, 100.0}, {"screen_bounds", 2, 199.0}, {"screen_bounds", 3, height + 1.0}, {"frame_bounds", 2, 201.0}, {"frame_bounds", 3, height + 3.0},
        {"clip_bounds", 0, 11.0}, {"clip_bounds", 1, 101.0}, {"label_bounds", 0, 10.0}, {"label_bounds", 3, 0.0}
       }) {
   auto shifted = record;
   shifted[field][index] = value;
   BrowserAudit mismatch;
   mismatch.consume(shifted);
   CHECK(mismatch.failed);
  }
  auto undersized = record;
  undersized["height"] = 45.0;
  undersized["screen_bounds"][3] = 45.0;
  undersized["frame_bounds"][3] = 47.0;
  BrowserAudit too_short;
  too_short.consume(undersized);
  CHECK(too_short.failed);
 }
}
TEST_CASE("training inputs remain compact separated and contained at desktop widths", "[workspace][audit]") {
 using Bounds = BrowserAudit::Bounds;
 const auto check = [](const Bounds grid, std::array<Bounds, 7> fields) {
  CHECK(grid.contains_compact_inputs(fields));
  auto changed = fields;
  for (auto& field : changed) field.width *= 0.4;
  CHECK_FALSE(grid.contains_compact_inputs(changed));
  changed = fields;
  changed[1].x = changed[0].x + changed[0].width - 3.0;
  CHECK_FALSE(grid.contains_compact_inputs(changed));
  changed = fields;
  changed.back().x = grid.x + grid.width;
  CHECK_FALSE(grid.contains_compact_inputs(changed));
  changed = fields;
  changed.back().y = fields.front().y;
  CHECK_FALSE(grid.contains_compact_inputs(changed));
  changed = fields;
  changed[1].y += 16.0;
  CHECK_FALSE(grid.contains_compact_inputs(changed));
  changed = fields;
  changed.front().width = 200.0;
  CHECK_FALSE(grid.contains_compact_inputs(changed));
 };
 // Each grid keeps wrapped and single-line labels above a common input baseline.
 check({20, 40, 612, 190}, {{{20, 66, 112, 28}, {226, 66, 112, 28}, {432, 66, 112, 28}, {20, 131, 112, 28}, {226, 131, 112, 28}, {432, 131, 112, 28}, {20, 197, 112, 28}}});
 check({20, 40, 818, 125}, {{{20, 66, 112, 28}, {226, 66, 112, 28}, {432, 66, 112, 28}, {638, 66, 112, 28}, {20, 131, 112, 28}, {226, 131, 112, 28}, {432, 131, 112, 28}}});
}
TEST_CASE("status paragraphs preserve a readable text size and one normal-height line", "[workspace][audit]") {
 for (const auto& [size, normal] : {std::pair{12.0, 12.0}, {13.5, 14.0}, {18.0, 20.0}, {10.0, 10.0}}) {
  BrowserAudit audit;
  const double line = normal + 5.0;
  audit.consume({{"event", "integration.dataset_status_reference"}, {"a", normal}, {"b", 12.0}, {"c", line}, {"d", 0.5}});
  audit.consume({{"event", "integration.dataset_status_font"}, {"a", size}, {"b", normal}, {"c", line}, {"d", line}});
  CHECK(audit.dataset_status_valid);
 }
 for (const auto values : {std::array{8.0, 15.6, 15.6}, std::array{12.5, 15.6, 15.6}, std::array{11.5, 15.6, 15.6}, std::array{12.0, 10.4, 10.4}, std::array{12.0, 15.6, 31.2}}) {
  BrowserAudit audit;
  audit.consume({{"event", "integration.dataset_status_reference"}, {"a", 12.0}, {"b", 12.0}, {"c", 15.6}, {"d", 0.5}});
  audit.consume({{"event", "integration.dataset_status_font"}, {"a", values[0]}, {"b", 12.0}, {"c", values[1]}, {"d", values[2]}});
  CHECK_FALSE(audit.dataset_status_valid);
 }
}
TEST_CASE("Dataset readable text requires the exact narrow compiling frame", "[workspace][audit]") {
 for (const std::string defect :
  {"none", "wide-frame", "native-frame", "short-caption", "wrong-caption", "wide-row", "missing-fit", "missing-reference", "too-small", "wrong-step", "short-line", "wrapped", "stale-frame"}) {
  BrowserAudit audit;
  if (defect != "missing-fit" && defect != "missing-reference")
   audit.consume({{"event", "integration.dataset_status_reference"}, {"control", "train.dataset.progress.pixels"}, {"a", 12.0}, {"b", 12.0}, {"c", 15.6}, {"d", 0.5}});
  if (defect != "missing-fit")
   audit.consume(
    {{"event", "integration.dataset_status_font"}, {"control", "train.dataset.progress.pixels"},
     {"a", defect == "too-small"    ? 9.5
           : defect == "wrong-step" ? 9.25
                                    : 12.0},
     {"b", 12.0}, {"c", defect == "short-line" ? 12.35 : 15.6}, {"d", defect == "wrapped" ? 31.2 : 15.6}});
  if (defect == "stale-frame") audit.consume({{"event", "integration.dataset_frame"}, {"a", 209U}});
  audit.consume({{"event", "integration.dataset_draw"}, {"control", "integration.dataset.fixture"}, {"a", 0.0}, {"b", 0.0}, {"c", 224.0}, {"d", 600.0}});
  audit.consume({{"event", "integration.dataset_draw"}, {"control", "train.dataset.benchmark_divider"}, {"a", 12.0}, {"b", 12.0}, {"c", 200.0}, {"d", 9.0}});
  audit.consume(
   {{"event", "integration.dataset_draw"}, {"control", "train.dataset.progress.pixels"},
    {"detail", defect == "short-caption"   ? "Pixels\nComplete"
               : defect == "wrong-caption" ? "Pixels\nWaiting · 2,345 / 9,876"
                                           : "Pixels\nCompiling image pixels · 2,345 / 9,876 images"},
    {"a", 12}, {"b", 30}, {"c", defect == "wide-row" ? 336.0 : 200.0}, {"d", 43.2}});
  audit.consume({{"event", "integration.dataset_frame"}, {"a", defect == "wide-frame" ? 209U : defect == "native-frame" ? 100U : 200U}});
  CHECK(audit.dataset_narrow_status_readable == (defect == "none"));
  CHECK_FALSE(audit.dataset_pixels_status_font);
 }
}
}  // namespace mmltk::acceptance::wayland
TEST_CASE("validation saved output audit requires six exact published sample identities", "[workspace][audit][output]") {
 mmltk::acceptance::wayland::BrowserAudit audit;
 for (unsigned index : {2U, 9U, 1U, 15U, 8U, 3U})
  audit.validation_saved_samples.push_back({{"a", 4U}, {"b", index}, {"c", 6U}, {"control", "output/validate/run-0001/samples"}, {"detail", "sample-" + std::to_string(index) + ".png"}});
 audit.consume({{"event", "integration.validation_progressive"}, {"detail", "opened"}, {"control", "4:2"}, {"a", 4U}, {"b", 1U}, {"c", 1U}, {"d", 7U}});
 audit.consume({{"event", "integration.validation_progressive"}, {"detail", "closed"}, {"a", 4U}, {"b", 6U}, {"c", 0U}, {"d", 8U}});
 for (unsigned index = 0U; index < 6U; ++index) audit.consume({{"event", "integration.validation_restored_tile"}, {"a", 4U}, {"b", index}, {"c", 20U}, {"d", 20U}});
 REQUIRE(audit.validation_samples_complete());
 SECTION("duplicate saved identity") { audit.validation_saved_samples.back()["b"] = 2U; }
 SECTION("detail opened with no later sample") { audit.validation_progressive.front()["b"] = 6U; }
 SECTION("selected sample from another generation") { audit.validation_progressive.front()["control"] = "3:2"; }
 SECTION("selected sample absent from closed atlas") { audit.validation_progressive.front()["control"] = "4:99"; }
 SECTION("detail opened after completion") { audit.validation_progressive.front()["c"] = 0U; }
 SECTION("close retained the old frame") { audit.validation_progressive.back()["d"] = 7U; }
 SECTION("close restored another generation") { audit.validation_progressive.back()["a"] = 3U; }
 SECTION("missing tile pixels") { audit.validation_restored_tiles.pop_back(); }
 SECTION("black tile pixels") { audit.validation_restored_tiles.back()["d"] = 0U; }
 SECTION("duplicate tile pixels") { audit.validation_restored_tiles.back()["b"] = 0U; }
 CHECK_FALSE(audit.validation_samples_complete());
}
namespace mmltk::acceptance::wayland {
TEST_CASE("prediction output evidence decodes real files and rejects suffix-only claims", "[workspace][audit][prediction]") {
 mmltk::testsupport::ScopedTempDir temporary("prediction-output-audit");
 const auto root = temporary.path();
 std::filesystem::create_directory(root / "samples");
 const std::array<std::uint8_t, 12> pixels{255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
 REQUIRE(stbi_write_png((root / "sample.png").c_str(), 2, 2, 3, pixels.data(), 6) != 0);
 REQUIRE(stbi_write_png((root / "samples" / "sample-3.png").c_str(), 2, 2, 3, pixels.data(), 6) != 0);
 const auto generated = mmltk::testsupport::run_subprocess_capture_output(
  {"ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=red:size=16x16:rate=4:duration=2", "-c:v", "libx264", "-bf", "0", "-f", "matroska", "-live", "1", (root / "prediction.mkv").string()});
 REQUIRE(generated.exit_code == 0);
 std::filesystem::copy_file(root / "prediction.mkv", root / "prediction.partial.mkv");
 BrowserAudit audit;
 audit.consume({{"event", "integration.prediction.output"}, {"detail", "compiled"}, {"control", (root / "samples" / "sample-3.png").string()}, {"a", 1U}, {"b", 1U}, {"c", 0.0}, {"d", 1.0}});
 audit.consume({{"event", "integration.prediction.output"}, {"detail", "image"}, {"control", (root / "sample.png").string()}, {"a", 1U}, {"b", 1U}, {"c", 0.0}, {"d", 1.0}});
 audit.consume({{"event", "integration.prediction.output"}, {"detail", "video"}, {"control", (root / "prediction.mkv").string()}, {"b", 8U}, {"c", 0.0}, {"d", 1.0}});
 audit.consume({{"event", "integration.prediction.output"}, {"detail", "stop"}, {"control", (root / "prediction.partial.mkv").string()}, {"c", 0.0}, {"d", 1.0}});
 CHECK(std::ranges::all_of(audit.prediction_outputs, [](bool value) { return value; }));
 for (int index = 0; index < 3; ++index) audit.consume({{"event", "integration.prediction.saving"}, {"a", index}, {"b", 1U}});
 CHECK(std::ranges::all_of(audit.prediction_saving_controls, [](bool value) { return value; }));
 std::filesystem::create_directories(root / "empty" / ".mmltk-run-claim");
 for (const auto* stage : {"compiled", "image"}) audit.consume({{"event", "integration.prediction.no_output"}, {"detail", stage}, {"control", (root / "empty").string()}, {"a", 1U}});
 CHECK(std::ranges::all_of(audit.prediction_no_outputs, [](bool value) { return value; }));
 std::ofstream(root / "empty" / "unexpected.json") << "{}";
 audit.consume({{"event", "integration.prediction.no_output"}, {"detail", "image"}, {"control", (root / "empty").string()}, {"a", 1U}});
 CHECK_FALSE(audit.prediction_no_outputs[1]);
 std::ofstream(root / "prediction.mkv", std::ios::trunc) << "not video";
 audit.consume({{"event", "integration.prediction.output"}, {"detail", "video"}, {"control", (root / "prediction.mkv").string()}, {"b", 8U}, {"c", 0.0}, {"d", 1.0}});
 CHECK_FALSE(audit.prediction_outputs[2]);
 std::filesystem::remove(root / "sample.png");
 audit.consume({{"event", "integration.prediction.output"}, {"detail", "image"}, {"control", (root / "sample.png").string()}, {"a", 1U}, {"b", 1U}, {"c", 0.0}, {"d", 1.0}});
 CHECK_FALSE(audit.prediction_outputs[1]);
}
}  // namespace mmltk::acceptance::wayland
TEST_CASE("workflow GPU evidence requires ordered cards and selected native runs", "[workspace][audit][gpu]") {
 mmltk::acceptance::wayland::BrowserAudit audit;
 for (const std::string name : {"train", "validate", "predict", "export"}) {
  audit.workflow_gpu_selected[name] = {1, 3, 2, 1};
  audit.workflow_gpu_operations[name].insert(1U);
  audit.consume({{"event", "integration.workflow.operation_admitted"}, {"control", name}, {"a", 1U}});
  audit.consume_native_gpu(
   {{"event", "workflow.gpu_execution"}, {"participant", name},
    {"owner", name == "train"      ? "training"
              : name == "validate" ? "validation"
               : name == "predict" ? "prediction"
                                   : "export"},
    {"sequence", 1U}, {"value", 0U}, {"detail", 1U}, {"device", 1}});
  for (const std::string stage : {"light", "dark", "wide", "narrow"}) {
   const double width = stage == "narrow" ? 158.0 : 230.0;
   audit.workflow_gpu_layout[{stage, name + ".card.output"}] = {100, 100, width, 70};
   audit.workflow_gpu_layout[{stage, name + ".card.gpu"}] = {100, 177, width, 123};
   if (name != "export") {
    std::size_t index = 0;
    const std::size_t columns = stage == "narrow" ? 1U : 2U;
    for (const auto& [precision, caption] : std::array{std::pair{"fp32", "FP32"}, std::pair{"fp16", "AMP FP16"}, std::pair{"bf16", "AMP BF16"}}) {
     const auto x = 112.0 + 105.0 * static_cast<double>(index % columns), y = 190.0 + 30.0 * static_cast<double>(index / columns);
     audit.workflow_gpu_layout[{stage, name + ".precision." + precision}] = {x, y, columns == 1U ? 134.0 : 101.0, 24};
     audit.workflow_gpu_layout[{stage, name + ".label." + caption}] = {x + 20.0, y + 2.0, 79, 20};
     ++index;
     audit.consume({{"event", "integration.workflow_precision_focus"}, {"control", name + ".precision." + precision}, {"a", 1U}});
     audit.consume({{"event", "integration.workflow_keyboard"}, {"control", name + ".precision." + precision}, {"detail", "Enter"}});
     audit.consume({{"event", "integration.workflow_precision_selected"}, {"control", name}, {"detail", precision}, {"a", 3U}, {"b", 1U}});
    }
   }
  }
 }
 REQUIRE(audit.workflow_gpus_complete());
 SECTION("admitted cancellation without progress needs no invented execution") {
  audit.consume({{"event", "integration.workflow.operation_admitted"}, {"control", "export"}, {"a", 2U}});
  CHECK(audit.workflow_gpus_complete());
  return;
 }
 SECTION("admitted execution before progress is accepted") {
  audit.consume({{"event", "integration.workflow.operation_admitted"}, {"control", "export"}, {"a", 2U}});
  audit.consume_native_gpu({{"event", "workflow.gpu_execution"}, {"participant", "export"}, {"owner", "export"}, {"sequence", 2U}, {"value", 0U}, {"detail", 1U}, {"device", 1}});
  CHECK(audit.workflow_gpus_complete());
  return;
 }
 SECTION("extra native generation has no admission") {
  audit.consume_native_gpu({{"event", "workflow.gpu_execution"}, {"participant", "export"}, {"owner", "export"}, {"sequence", 2U}, {"value", 0U}, {"detail", 1U}, {"device", 1}});
 }
 SECTION("missing workflow") { audit.workflow_gpu_runs.erase({"export", 1U}); }
 SECTION("wrong native selection") { audit.workflow_gpu_runs[{"predict", 1U}][0] = 0; }
 SECTION("unobserved operation cannot satisfy evidence") { audit.workflow_gpu_operations["export"] = {2U}; }
 SECTION("frontend selector echo is not native evidence") {
  audit.workflow_gpu_runs.erase({"export", 1U});
  audit.consume({{"event", "integration.workflow_gpu_run"}, {"control", "export"}, {"a", 1}, {"b", 1}, {"c", 1}, {"d", 1}});
 }
 SECTION("duplicate native rank") {
  audit.consume_native_gpu({{"event", "workflow.gpu_execution"}, {"participant", "train"}, {"owner", "training"}, {"sequence", 1U}, {"value", 0U}, {"detail", 1U}, {"device", 1}});
 }
 SECTION("missing native rank") { audit.workflow_gpu_runs[{"train", 1U}] = {1, -1}; }
 SECTION("card above output") { audit.workflow_gpu_layout[{"light", "validate.card.gpu"}][1] = 0; }
 SECTION("narrow missing") { audit.workflow_gpu_layout.erase({"narrow", "train.card.gpu"}); }
 SECTION("precision radio missing") { audit.workflow_gpu_layout.erase({"light", "validate.precision.bf16"}); }
 SECTION("precision label missing") { audit.workflow_gpu_layout.erase({"wide", "validate.label.AMP FP16"}); }
 SECTION("precision label overflows radio") { audit.workflow_gpu_layout[{"light", "train.label.FP32"}][2] = 112; }
 SECTION("precision radio overlaps previous row") { audit.workflow_gpu_layout[{"light", "train.precision.bf16"}][1] = 213; }
 SECTION("precision focus absent") { audit.workflow_keyboard.erase("train.precision.fp16"); }
 SECTION("precision selection unsettled") { audit.workflow_precision_selected["predict"].erase("fp16"); }
 SECTION("multi GPU falls back to zero") {
  audit.workflow_gpu_selected["export"][0] = 0;
  audit.workflow_gpu_runs[{"export", 1U}][0] = 0;
 }
 CHECK_FALSE(audit.workflow_gpus_complete());
}
TEST_CASE("training source pixels require stable identity and original observations after coalescing and reconnect", "[workspace][audit][training]") {
 mmltk::acceptance::wayland::BrowserAudit audit;
 struct Stage {
  unsigned source, points, original;
  unsigned generation = 0, cursor = 0;
 };
 constexpr std::array<Stage, 10> stages{
  {{1, 103, 10}, {2, 103, 11}, {2, 103, 11}, {0, 103, 12}, {1, 6, 4, 51, 100}, {2, 6, 5, 51, 100}, {2, 12, 11, 51, 200}, {2, 12, 11, 52, 200}, {0, 12, 12, 52, 200}, {0, 103, 12}}
 };
 CHECK_FALSE(audit.training_sources_complete());
 for (const bool run : {false, true}) {
  for (std::size_t index = 0; index < stages.size(); ++index) {
   const auto& stage = stages[index];
   audit.consume(
    {{"event", run ? "integration.training_source_run" : "integration.training_sources"}, {"control", "train.metrics.plot"}, {"detail", "retained-pixels"}, {"a", index},
     {"b", run ? unsigned(stage.generation != 0) : stage.source}, {"c", run ? stage.generation : stage.points}, {"d", run ? stage.cursor : stage.original}});
  }
  CHECK(audit.training_sources_complete() == run);
 }
 REQUIRE(audit.training_sources_complete());
 SECTION("saved source switch cannot change opened generation") { audit.training_source_runs[5][2] = 0; }
 SECTION("later page preserves nondefault source") { audit.training_sources[6][1] = 1; }
 SECTION("saved reconnect preserves nondefault source") { audit.training_sources[7][1] = 1; }
 SECTION("saved reconnect rebinds native generation") { audit.training_source_runs[7][2] = 51; }
 SECTION("saved paging retains its cursor") { audit.training_source_runs[6][3] = 100; }
 SECTION("live return retains its independent source") { audit.training_sources[9][1] = 1; }
 SECTION("duplicate cannot satisfy bounded evidence") { audit.training_sources.push_back(audit.training_sources.back()); }
 SECTION("coalesced current is not an original observation") { audit.training_sources[1][3] = 103; }
 SECTION("reconnect retains nondefault selection") { audit.training_sources[2][1] = 1; }
 SECTION("synchronized records have their own identity") { audit.training_sources[3][1] = 2; }
 CHECK_FALSE(audit.training_sources_complete());
}
namespace mmltk::acceptance::wayland {
TEST_CASE("Keypoint evidence requires current paired catalog retained derived and clean pixels", "[workspace][audit][keypoints]") {
 BrowserAudit audit;
 struct PixelCase {
  const char* stage;
  const char* control;
  std::uint32_t sampled, matched, joints, source_samples;
  bool empty, clean, catalog;
 };
 // Independent expected records exercise the audit's stage policy.
 constexpr std::array cases{
  PixelCase{"keypoint-explore", "explore.detail.workspace", 17, 17, 17, 0, false, false, false},
  PixelCase{"keypoint-validate", "validate.samples.atlas", 17, 17, 17, 0, false, false, false},
  PixelCase{"keypoint-predict", "workflow.visual.workspace", 17, 17, 17, 0, false, false, false},
  PixelCase{"keypoint-predict-upscale", "workflow.visual.workspace", 17, 17, 17, 0, false, false, false},
  PixelCase{"live-capture-only", "workflow.visual.workspace", 100, 80, 0, 0, true, false, false},
  PixelCase{"live-production-analysis", "workflow.visual.workspace", 17, 17, 17, 0, false, false, false},
  PixelCase{"live-zero-detections", "workflow.visual.workspace", 100, 80, 0, 0, true, false, false},
  PixelCase{"live-filtered-detections", "workflow.visual.workspace", 100, 80, 0, 0, true, false, false},
  PixelCase{"live-new-model-restart", "workflow.visual.workspace", 17, 17, 17, 0, false, false, false},
  PixelCase{"live-failure-raw", "workflow.visual.workspace", 100, 80, 0, 0, true, false, false},
  PixelCase{"live-upscale", "workflow.visual.workspace", 17, 17, 17, 0, false, false, false},
  PixelCase{"live-import-clean", "workflow.visual.workspace", 17, 17, 0, 17, false, true, false},
  PixelCase{"catalog-pe-image", "workflow.visual.workspace", 17, 17, 0, 17, false, false, true},
 };
 constexpr std::uint64_t filtered = (1ULL << 53U) + 3U;
 const auto presentation = std::to_string(filtered + 7U);
 for (const auto& record : cases) {
  const auto name = std::string_view{record.stage};
  const auto revision = std::to_string(filtered + (name == "live-failure-raw" ? 1U : name == "live-zero-detections" ? 2U : 0U));
  audit.consume(
   {{"event", "integration.workflow.pixels"}, {"detail", record.stage}, {"control", record.control}, {"a", revision}, {"b", presentation}, {"c", record.sampled}, {"d", record.matched},
    {"native_joints", record.joints}, {"analyzed", std::string_view(record.stage) == "live-filtered-detections" || std::string_view(record.stage) == "live-zero-detections"},
    {"analyzed_empty", std::string_view(record.stage) == "live-filtered-detections" || std::string_view(record.stage) == "live-zero-detections"}, {"matched", true}, {"oks_pixels", 24U},
    {"current_receipt", true}, {"drawn_source", revision}, {"drawn_presentation", presentation}, {"clean_import", record.clean}, {"catalog_image", record.catalog},
    {"source_samples", record.source_samples}, {"variation", 30U}});
 }
 for (bool empty : {false, true})
  audit.consume(
   {{"event", "integration.workflow.completed"}, {"detail", empty ? "live-empty-document" : "live-filtered-document"}, {"a", std::to_string(filtered + (empty ? 2U : 0U))}, {"b", "0"},
    {"c", std::to_string(filtered + 10U + empty)}});
 REQUIRE(audit.keypoint_pixels_complete());
 SECTION("reused imported document epoch") { audit.live_imports["live-empty-document"]["c"] = audit.live_imports.at("live-filtered-document").at("c"); }
 SECTION("adjacent analyzed document") { audit.live_imports["live-empty-document"]["a"] = std::to_string(filtered + 1U); }
 SECTION("adjacent submitted draw") { audit.keypoint_pixels["live-filtered-detections"]["drawn_source"] = std::to_string(filtered + 1U); }
 SECTION("filtered detection leaked into the editor") { audit.live_imports["live-filtered-document"]["b"] = "1"; }
 SECTION("missing import count") { audit.live_imports["live-empty-document"].erase("b"); }
 SECTION("wrong image") { audit.keypoint_pixels["keypoint-predict"]["a"] = 0; }
 SECTION("wrong control") { audit.keypoint_pixels["keypoint-validate"]["control"] = "predict"; }
 SECTION("missing joint") { audit.keypoint_pixels["live-production-analysis"]["d"] = 16; }
 SECTION("only background") { audit.keypoint_pixels["live-zero-detections"]["d"] = 0; }
 SECTION("lost analyzed empty distinction") { audit.keypoint_pixels["live-zero-detections"]["analyzed_empty"] = false; }
 SECTION("no OKS pixels") { audit.keypoint_pixels["keypoint-validate"]["oks_pixels"] = 0; }
 SECTION("missing path") { audit.keypoint_pixels.erase("live-new-model-restart"); }
 SECTION("missing failure pixels") { audit.keypoint_pixels.erase("live-failure-raw"); }
 SECTION("failure read another product") {
  audit.keypoint_pixels["live-failure-raw"]["a"] = 3;
  audit.keypoint_pixels["live-failure-raw"]["drawn_source"] = 3;
 }
 SECTION("stale receipt") { audit.keypoint_pixels["live-failure-raw"]["current_receipt"] = false; }
 SECTION("stale presentation") { audit.keypoint_pixels["live-upscale"]["drawn_presentation"] = 7; }
 SECTION("missing Live derived pixels") { audit.keypoint_pixels.erase("live-upscale"); }
 SECTION("burned imported object") { audit.keypoint_pixels["live-import-clean"]["d"] = 16; }
 SECTION("blank catalog image") { audit.keypoint_pixels["catalog-pe-image"]["variation"] = 0; }
 CHECK_FALSE(audit.keypoint_pixels_complete());
}
TEST_CASE("Catalog workflow evidence joins canonical prepared models to actual native operations", "[workspace][audit][keypoints][model]") {
 namespace rfdetr = mmltk::backend::models::rfdetr;
 BrowserAudit audit;
 std::string pe, pose;
 std::uint64_t pose_model = 0;
 for (std::size_t row = 0; row < rfdetr::kPresetCatalog.size(); ++row) {
  const auto& preset = rfdetr::kPresetCatalog[row];
  const bool keypoints = preset.task == rfdetr::ModelTask::Keypoints;
  if (keypoints)
   pose = preset.preset_name;
  else if (preset.backbone.kind == rfdetr::BackboneKind::PeCoreTiny && pe.empty())
   pe = preset.preset_name;
  const auto model = row + 11U, generation = keypoints ? 2U : row + 3U;
  if (keypoints) pose_model = model;
  for (const auto stage : {"prepared", "completed"})
   audit.consume(
    {{"event", "integration.keypoint.catalog"}, {"control", preset.preset_name}, {"detail", stage}, {"a", model}, {"b", std::string_view(stage) == "prepared" ? 0U : generation},
     {"c", preset.resolution}, {"d", row}});
  audit.consume_native_gpu(
   {{"event", "workflow.gpu_execution"}, {"owner", keypoints ? "training" : "prediction"}, {"participant", keypoints ? "train" : "predict"}, {"sequence", generation}, {"value", 0U}, {"detail", 1U},
    {"device", 0}});
 }
 audit.consume(
  {{"event", "integration.keypoint.training-artifact"}, {"control", "/session/training/catalog-keypoint/model.pt"}, {"detail", "actual-run"}, {"a", pose_model}, {"b", 2U}, {"c", 4U}, {"d", .5}});
 audit.consume({{"event", "integration.keypoint.training-output"}, {"control", "/session/training/catalog-keypoint"}, {"detail", "actual-run"}, {"a", pose_model}, {"b", 2U}, {"c", 4U}, {"d", .5}});
 REQUIRE(audit.keypoint_catalog_complete());
 SECTION("selection only") { audit.keypoint_catalog.erase({pe, "completed"}); }
 SECTION("custom compact model") { audit.keypoint_catalog.at({pose, "prepared"})["control"] = "rf-detr-nano"; }
 SECTION("wrong resolution") { audit.keypoint_catalog.at({pose, "completed"})["c"] = 64; }
 SECTION("old operation") { audit.keypoint_catalog.at({pe, "completed"})["b"] = 1; }
 SECTION("wrong prepared model") { audit.keypoint_catalog.at({pose, "completed"})["a"] = 11; }
 SECTION("no native execution") { audit.workflow_gpu_runs.erase({"train", 2}); }
 SECTION("wrong artifact run") { audit.keypoint_training_artifact["b"] = 1; }
 SECTION("wrong output run") { audit.keypoint_training_output["detail"] = "another-run"; }
 SECTION("missing output identity") { audit.keypoint_training_output.erase("a"); }
 CHECK_FALSE(audit.keypoint_catalog_complete());
}
TEST_CASE("Catalog keypoint training requires matching native admission and successful settlement", "[workspace][audit][keypoints][model]") {
 NativeAudit audit;
 const auto& preset = *std::ranges::find_if(mmltk::backend::models::rfdetr::kPresetCatalog, [](const auto& value) { return value.task == mmltk::backend::models::rfdetr::ModelTask::Keypoints; });
 const auto message = "requested_preset=" + std::string(preset.preset_name) + " requested_resolution=" + std::to_string(preset.resolution) + " prepared_preset=" + std::string(preset.preset_name) +
                      " prepared_resolution=" + std::to_string(preset.resolution) + " validation=input test=";
 audit.consume({{"kind", "gui_runtime"}, {"owner", "training"}, {"event", "training.inputs"}, {"sequence", 2U}, {"detail", preset.resolution}, {"message", message}});
 REQUIRE_FALSE(audit.CatalogTrainingCompleted(2, preset.preset_name, preset.resolution));
 audit.consume(
  {{"kind", "gui_runtime"}, {"owner", "training"}, {"event", "training.operation.settled"}, {"sequence", 2U},
   {"detail", static_cast<unsigned>(mmltk::controller::contracts::ComputeOperationOutcome::Succeeded)}});
 REQUIRE(audit.CatalogTrainingCompleted(2, preset.preset_name, preset.resolution));
 SECTION("wrong generation") { CHECK_FALSE(audit.CatalogTrainingCompleted(1, preset.preset_name, preset.resolution)); }
 SECTION("wrong architecture") { CHECK_FALSE(audit.CatalogTrainingCompleted(2, "rf-detr-nano", preset.resolution)); }
 SECTION("wrong resolution") { CHECK_FALSE(audit.CatalogTrainingCompleted(2, preset.preset_name, 64)); }
 SECTION("cancelled") {
  audit.catalog_training_terminals.at(2)["detail"] = static_cast<unsigned>(mmltk::controller::contracts::ComputeOperationOutcome::Cancelled);
  CHECK_FALSE(audit.CatalogTrainingCompleted(2, preset.preset_name, preset.resolution));
 }
}
TEST_CASE("Expected Live provider failure is armed for one exact component artifact and cause", "[workspace][audit][live]") {
 const std::string artifact = "/retained/fixture/export/model.onnx";
 nlohmann::json failure{{"kind", "gui_runtime"}, {"owner", "live"}, {"event", "worker.failure"}, {"message", "selected model artifact is unavailable: " + artifact + " (No such file or directory)"}};
 NativeAudit audit;
 REQUIRE(audit.ArmLiveArtifactFailure(artifact));
 REQUIRE_FALSE(audit.ArmLiveArtifactFailure(artifact));
 SECTION("one exact occurrence") {
  audit.consume(failure);
  CHECK_FALSE(audit.failed_before_termination());
  CHECK(audit.expected_live_failures == 1);
  CHECK_FALSE(audit.expected_live_artifact_failure);
  audit.consume(failure);
  CHECK(audit.failed_before_termination());
  return;
 }
 SECTION("unrelated component") { failure["owner"] = "predict"; }
 SECTION("unrelated artifact") { failure["message"] = "Live RF-DETR analysis provider for /user/model.onnx: open failed: No such file or directory"; }
 SECTION("GPU failure") { failure["message"] = "Live RF-DETR analysis provider for " + artifact + ": CUDA completion failed"; }
 SECTION("capture continues before and after model refusal") {
  audit.consume({{"kind", "gui_runtime"}, {"owner", "live"}, {"event", "frame.completed"}});
  audit.consume(failure);
  audit.consume({{"kind", "gui_runtime"}, {"owner", "live"}, {"event", "frame.completed"}});
  CHECK_FALSE(audit.failed_before_termination());
  CHECK(audit.live_completed_frames == 2);
  return;
 }
 audit.consume(failure);
 CHECK(audit.failed_before_termination());
}
}  // namespace mmltk::acceptance::wayland
TEST_CASE("Acceptance artifact mutation restores only its session export on failure and scope exit", "[workspace][fixture][live]") {
 const mmltk::testsupport::ScopedTempDir root{"live-artifact-custody"};
 const auto exported = root.path() / "export" / "model.onnx";
 const auto alternate = root.path() / "alternate.onnx";
 std::filesystem::create_directories(exported.parent_path());
 mmltk::testsupport::write_text_file(exported, "original model");
 mmltk::testsupport::write_text_file(exported.string() + ".classes.json", "original meaning");
 mmltk::testsupport::write_text_file(alternate, "alternate model");
 mmltk::testsupport::write_text_file(alternate.string() + ".classes.json", "alternate meaning");
 {
  mmltk::testsupport::WorkflowArtifactMutation mutation(root.path(), alternate);
  REQUIRE_THROWS(mutation.Apply(2));
  mutation.Apply(0);
  CHECK_FALSE(std::filesystem::exists(exported));
  SECTION("restores removed export on cancellation") {}
  SECTION("restores replacement export on completion") {
   mutation.Apply(1);
   mutation.Apply(2);
  }
  SECTION("restores original after replacement copy failure") {
   mutation.Apply(1);
   std::filesystem::remove(alternate);
   CHECK_THROWS(mutation.Apply(2));
  }
 }
 const auto read = [](const auto& path) {
  std::ifstream file(path);
  return std::string(std::istreambuf_iterator<char>(file), {});
 };
 CHECK(read(exported) == "original model");
 CHECK(read(exported.string() + ".classes.json") == "original meaning");
 CHECK_FALSE(std::filesystem::exists(exported.string() + ".acceptance-retained"));
 CHECK_FALSE(std::filesystem::exists(exported.string() + ".acceptance-retained.classes.json"));
}
