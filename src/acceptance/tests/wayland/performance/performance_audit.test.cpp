#include "pch_std.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "pch_linux.h"
#include "pch_json.h"
#include "performance_audit.h"
#include "performance_workload.h"
#include "acceptance/tests/workflow_wayland_inputs.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/media/capture/capture_types.h"
#include "backend/media/capture/source_rate.h"
#include "backend/media/capture/tests/support/screen_capture_fixture.h"
#include "backend/media/live/analysis_duration.h"
#include "backend/media/live/live_analysis_measurement.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_dispatch.h"
#include "backend/media/live/timing/live_measurement.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "controller/contracts/settings/gui_settings.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/visual_source.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "test_support/process/environment_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"

namespace {
namespace rf = mmltk::backend::models::rfdetr;
using Json = nlohmann::json;
namespace perf = mmltk::backend::media::live::performance;
using Window = perf::AnalysisMeasurement::Window;
}  // namespace

namespace mmltk::acceptance::wayland {
namespace {
constexpr char perf_tags[] = "[workspace][audit][performance]";

struct SubmissionFixture final {
  const Json mark = {0, 12, 0, 23, 0, 45, 0U, 99U, 1};
  const CanvasSubmission capture = CanvasSubmission::from_words(mark);
};

[[nodiscard]] std::fstream measurement_file(const std::filesystem::path& path) {
  std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
  stream.exceptions(std::ios::badbit | std::ios::failbit);
  return stream;
}

[[nodiscard]] std::fstream measurement_file(const std::filesystem::path& path,
                                            std::uint64_t expected) {
  auto stream = measurement_file(path);
  std::uint64_t version{};
  stream.read(reinterpret_cast<char*>(&version), sizeof(version));
  REQUIRE(version == expected);
  return stream;
}

void check_preferred_issue(const std::optional<WorkloadIssue>& preferred,
                           const std::optional<WorkloadIssue>& other) {
  CHECK(WorkloadIssue::prefer(other, preferred)->report() == preferred->report());
  CHECK(WorkloadIssue::prefer(preferred, other)->report() == preferred->report());
}
}  // namespace

TEST_CASE(
    "Native and browser measurement ranks preserve their thresholds, units and missing fields",
    perf_tags) {
  struct Example {
    unsigned count, p50, p95, p99;
  };

  for (const Example example : {Example{0, 0, 0, 0},
                                {1, 1, 0, 0},
                                {2, 1, 0, 0},
                                {3, 2, 0, 0},
                                {19, 10, 0, 0},
                                {20, 10, 19, 0},
                                {99, 50, 95, 0},
                                {100, 50, 95, 99}}) {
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
    for (const auto& [p, rank] :
         {std::pair{50U, example.p50}, {95U, example.p95}, {99U, example.p99}}) {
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
    CHECK(browser == Json{{"interval_count", count},
                          {"p50_interval_ms", nullptr},
                          {"p95_interval_ms", nullptr},
                          {"p99_interval_ms", nullptr}});
  }
  Json failed{{"instrumentation_error", "missing hook"}, {"submit_count", 2}};
  const auto original = failed;
  PerformanceAudit::finish_submission_intervals(failed);
  CHECK(failed == original);
}

TEST_CASE("Packaged selector settings reload the saved model and exact crop placements",
          "[.qualification][workspace][audit][performance]") {
  namespace media = backend::media::live;
  testsupport::ScopedTempDir directory{"selection-settings"};
  const testsupport::WorkflowWaylandInputs small(directory.path());
  const auto generated = directory / "selection-model.pt";
  testsupport::WorkflowWaylandInputs::WriteSelectionCheckpoint(generated);
  const auto path = directory / "gui.json";
  for (const auto& artifact : {generated, small.weights()}) {
    for (unsigned count : {1U, 3U}) {
      auto settings = controller::contracts::default_gui_settings_state();
      const auto model =
          testsupport::WorkflowWaylandInputs::ConfigureSelection(settings, artifact, count);
      testsupport::write_text_file(path,
                                   controller::contracts::snapshot_gui_settings(settings).dump());
      controller::contracts::GuiSettingsState reloaded;
      REQUIRE(controller::contracts::load_gui_settings_file(path.string(), reloaded));
      const auto& live = reloaded.workflows.live;
      CHECK(live.enable_model);
      CHECK(live.request.weights_path == artifact);
      CHECK(live.request.preset_name == rf::model_presets().front().preset_name);
      CHECK(std::cmp_equal(live.request.resolution,
                           artifact == generated ? rf::model_presets().front().resolution : 64));
      CHECK(model.at("resolution") == live.request.resolution);
      CHECK(model.at("queries") == (artifact == generated ? 300 : 6));
      const auto expected =
          count == 1 ? std::vector{media::LiveCropPlacement{0, 0, media::kDefaultLiveCrop}}
                     : std::vector<media::LiveCropPlacement>{
                         {0, 0, {256, 256}}, {-256, 0, {256, 256}}, {256, 0, {256, 256}}};
      CHECK(live.capture_regions == expected);
    }
  }
}

TEST_CASE("Packaged measurement report reads the v3 capture interval and rejects overflow",
          perf_tags) {
  testsupport::ScopedEnvironmentVariable screen("MMLTK_LIVE_CAMERA_PATH");
  testsupport::ScopedEnvironmentVariable ordinary("MMLTK_CAPTURE_TRANSPORT");
  testsupport::ScopedTempDir directory{"v3-live-measurement"};
  const auto path = directory / "measurement";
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
  using Packing = perf::ScreenPackMeasurement;
  const auto pack_path = path.string() + ".screen";
  REQUIRE(std::filesystem::file_size(pack_path) == sizeof(Packing));
  const bool measured = GENERATE(false, true);
  if (measured) {
    auto timing = measurement_file(pack_path, Packing::signature);
    decltype(Packing::windows)::value_type sample{};
    for (std::uint64_t i = 100; i > 0; --i)
      sample.add(i);
    timing.seekp(offsetof(Packing, windows));
    timing.write(reinterpret_cast<const char*>(&sample), sizeof(sample));
    timing.close();
  }
  using Gpu = perf::GpuMeasurement;
  const auto companion = path.string() + ".gpu";
  REQUIRE(std::filesystem::file_size(companion) == sizeof(Gpu));
  {
    auto gpu = measurement_file(companion, Gpu::signature);
  }
  using Analysis = perf::AnalysisMeasurement;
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
    Analysis::Window::Release sample{.arrival = arrival,
                                     .revision = 42,
                                     .settled = 140,
                                     .allocation = 14,
                                     .model = 3,
                                     .composition = 125,
                                     .device = 2,
                                     .transfer = 7,
                                     .publication = 51};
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
      Commit{{{7, 2, 150}, 3, 154}, 140, 160, 190, true},
      Commit{{{7, 1, 100}, 3, 111}, 90, 120, 135, false},
      Commit{{{7, 1, 100}, 3, 131}, 0, 140, 149, true},
      Commit{
        {{7, 3, 70}, 3, 80}, 65, 85, 99, false},  // Only a different later forward was measured.
      Commit{
        {{7, 3, 70}, 3, 88}, 65, 92, 98, false},  // Matching forward settled after publication.
      Commit{{{7, 4, 200}, 3, 207}, 199, 215, 216, false}};
    if (coverage == 1) {
      window.presented(rows[0].frame, 0, 165, 205,
                       false);  // A later confirmation arrives before the physical first estimate.
      window.presented(rows[4].frame, 65, 101, 104,
                       true);  // This joinable redraw cannot replace the first unjoinable display.
      for (auto row : rows) {
        if (row.frame == rows.back().frame)
          row.produced = 217;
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
    static_assert(offsetof(Analysis::Window, treatment) == 3932632 &&
                  offsetof(Analysis::Treatment, crops) == 88);
    constexpr std::streamoff crop = 16 + 3932632 + 88;
    write(sidecar, crop, std::array<std::uint32_t, 4>{5, 8, 320, 192});
    write(sidecar, crop + 16, "Bounded");
    write(sidecar, crop + 48, "weights");
    write(sidecar, crop + 80, "Half");
    std::array<char, 32> unterminated;
    unterminated.fill('S');
    write(sidecar, crop + 112, unterminated);
    write(sidecar, crop + 176, std::array<std::uint32_t, 6>{384, 1, 300, 91, 11, 13});
    write(sidecar, crop + 200,
          std::array<std::uint64_t, 4>{8589934592ULL, 17179869184ULL, 34359738368ULL, 7});
    write(sidecar, crop + 232, std::array<std::uint8_t, 9>{1, 0, 1, 0, 1, 1, 1, 0, 1});
    std::array<std::uint8_t, 32> digest;
    digest.fill(0xaa);
    write(sidecar, crop + 241, digest);
    digest.fill(0xcc);
    write(sidecar, crop + 305, digest);
  }
  const auto report = audit.report(500);
  const auto& native = report.at(0).at("native");
  CHECK(native.size() ==
        7 + 21 + 4);  // v4 copies and the three independently admitted measurement extensions.
  if (!measured)
    CHECK(native.at("analysis").is_null());
  else {
    const auto& a = native.at("analysis");
    const Json expected_crop{{"source", {5, 8, 320, 192}},
                             {"operation", "Bounded"},
                             {"provider", "weights"},
                             {"input_scalar", "Half"},
                             {"score_scalar", std::string(32, 'S')},
                             {"precision", nullptr},
                             {"input_resolution", 384},
                             {"scores", {1, 300, 91}},
                             {"selected", 11},
                             {"ordered", 13},
                             {"key_bytes", 8589934592ULL},
                             {"eager_key_bytes", 17179869184ULL},
                             {"captured_key_bytes", 34359738368ULL},
                             {"provider_generation", 7},
                             {"masks", true},
                             {"keypoints", false},
                             {"proposals", true},
                             {"admitted_masks", false},
                             {"admitted_keypoints", true},
                             {"measure_detector", true},
                             {"artifact_sha256", std::string(64, 'a')},
                             {"descriptor_sha256", nullptr},
                             {"companion_sha256", std::string(64, 'c')}};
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
      const auto clipped =
          audit.report(500).at(0).at("native").at("analysis").at("matched_provider_commits");
      CHECK(clipped.at("overflow") == true);
      CHECK_FALSE(clipped.contains("arrival_to_analyzed_commit"));
      CHECK(audit.report(500)
                .at(0)
                .at("native")
                .at("analysis")
                .at("arrival_to_analyzed_commit")
                .at("count") == 4);
      if (coverage == 1) {
        auto display_full = measurement_file(analysis_path);
        write(display_full,
              offsetof(Analysis, windows) + offsetof(Analysis::Window, provider_frames),
              std::uint64_t{6});
        write(display_full, offsetof(Analysis, windows) + offsetof(Analysis::Window, commit_count),
              excess);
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
  CHECK(native.at("source_timestamp_to_gpu") == Json{{"count", 4},
                                                     {"overflow", false},
                                                     {"maximum_observed_ns", 900},
                                                     {"p50_ns", 500},
                                                     {"older_than_period", 1}});
  CHECK(native.at("arrival_to_visible_commit") == Json{{"count", 16385}, {"overflow", true}});
  CHECK(native.at("source_timestamp_to_visible_commit") == Json{{"count", 0}, {"overflow", false}});
  CHECK(native.at("physical_detector_span") ==
        Json{{"count", 1}, {"overflow", false}, {"maximum_observed_ns", 900}, {"p50_ns", 900}});
  CHECK(native.at("ingress_replaced") == 12);
  CHECK(native.at("copies").size() == 13);
  CHECK(native.at("copies").at("receiver_semantic") == Json{{"bytes", 512}, {"rectangles", 2}});
  CHECK(report.at(1).at("native").is_null());
  CHECK(report.at(1).at("display_evidence").is_null());
  const auto completed = audit.report(500);
  audit.arm(WorkloadStage::Analysis, end - 1, end);
  const auto partial = audit.report(500);
  REQUIRE(partial.size() == completed.size() + 1);
  for (std::size_t i = 0; i < completed.size(); ++i)
    CHECK(partial.at(i) == completed.at(i));
  const auto& interrupted = partial.back();
  CHECK_FALSE(interrupted.contains("browser"));
  CHECK(interrupted.at("native").is_object());
  CHECK(interrupted.at("display_evidence").at("clock").is_null());
  CHECK(interrupted.at("display_evidence").at("observed") == false);
}

TEST_CASE("Physical evidence pairs preview and analyzed revisions with independent transfers",
          perf_tags) {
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
  Window::Release preview{.arrival = arrival,
                          .revision = 40,
                          .settled = 118,
                          .allocation = 13,
                          .composition = 110,
                          .device = 2,
                          .transfer = 6,
                          .publication = 50};
  measurement->releases.add(preview);
  preview.settled = 112;
  measurement->submissions.add(preview);
  Window::Release analyzed{.arrival = arrival,
                           .revision = 42,
                           .settled = 140,
                           .allocation = 14,
                           .model = 3,
                           .composition = 125,
                           .device = 2,
                           .transfer = 7,
                           .publication = 51};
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
  const auto fault =
      GENERATE("none", "missing", "stale", "duplicate", "wrong model", "lost clock",
               "wrong allocation", "wrong transfer", "wrong sample revision", "wrong incarnation");
  const auto mode = std::string_view(fault);
  CAPTURE(mode);
  if (mode == "stale")
    --analyzed.revision;
  if (mode == "wrong model")
    ++analyzed.model;
  if (mode == "wrong allocation")
    ++analyzed.allocation;
  if (mode == "wrong transfer")
    analyzed.transfer = 9;
  if (mode == "wrong sample revision")
    ++analyzed.sampled_revision;
  if (mode == "wrong incarnation")
    ++analyzed.device;
  if (mode == "lost clock")
    analyzed.composition = 0;
  if (mode != "missing")
    measurement->releases.add(analyzed);
  if (mode == "duplicate")
    measurement->releases.add(analyzed);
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
      for (auto& event :
           std::span(measurement->physical.entries).first(measurement->physical.count.load()))
        event.estimated = true;
      const auto measured = [&] {
        return PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
      };
      SECTION("the actual read must finish within ten arrivals even after the window") {
        interval->end_ns = 136;
        for (std::uint64_t i = 0; i < 11; ++i)
          measurement->trailing.add({7, i + 2, 136 + i, 136 + i});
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
        for (std::uint64_t i = 0; i < 11; ++i)
          measurement->trailing.add({7, i + 2, 1001 + i, 1001 + i});
        measurement->trailing.add({7, 13, 1200, 1190});
        SECTION("shared revision and provider") {
        }
        SECTION("another revision and provider") {
          measurement->settled.add({{arrival, 3, 112}, 118});
          measurement->submissions.entries[2].revision = measurement->releases.entries[1].revision =
              43;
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
      const auto observed = [&] {
        return PerformanceAudit::report_source_frames(*measurement, *interval, nullptr,
                                                      outcomes.get());
      };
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
      SECTION("lost ingress") {
        ++interval->counters[perf::CounterMetric::ingress_drops];
      }
      SECTION("a second missing delivery") {
        skips = 2;
      }
      SECTION("absent successor") {
        entry.replacement_ordinal = 4;
      }
      SECTION("self replacement") {
        entry.replacement_ordinal = 2;
      }
      SECTION("missing producer timestamp") {
        entry.producer_ns = 0;
      }
      SECTION("out-of-order timestamp") {
        entry.producer_ns = 201;
      }
      SECTION("no route") {
        interval->route.desktop = backend::media::capture::DesktopTransport::Auto;
      }
      SECTION("V4L2 queued input has a publication") {
        interval->route.desktop = backend::media::capture::DesktopTransport::Auto;
        interval->route.camera = backend::media::capture::CaptureTransport::V4l2;
        CHECK(observed().at("coverage_complete") == true);
        entry.disposition = DrainReplaced;
        skips = 0;
      }
      SECTION("GPU work already started") {
        measurement->ready.add({prior, 180, 201, {7, 2}});
      }
      SECTION("an unpresented GPU read still used the input") {
        Window::Release hidden{.arrival = prior,
                               .revision = 43,
                               .settled = 210,
                               .allocation = 13,
                               .composition = 205,
                               .device = 2,
                               .transfer = 9,
                               .publication = 53};
        measurement->submissions.add(hidden);
        hidden.settled = 215;
        measurement->releases.add(hidden);
      }
      SECTION("pixel operation evidence precludes an unstarted transfer") {
        measurement->operations.add({7, 2, {}});
      }
      CHECK(observed().at("coverage_complete") == false);
      return;
    }
    SECTION("retained-source preparation preserves its original arrival and freshness") {
      const auto preparation_fault =
          GENERATE("none", "reordered", "duplicate", "missing frame", "foreign source",
                   "changed origin", "early readiness");
      const auto preparation_mode = std::string_view(preparation_fault);
      CAPTURE(preparation_mode);
      Window::Ready prepared{arrival, 80, 150, {7, 2}};
      if (preparation_mode == "duplicate")
        prepared.frame.sequence = 1;
      if (preparation_mode == "missing frame")
        prepared.frame = {};
      if (preparation_mode == "foreign source")
        ++prepared.arrival.ordinal;
      if (preparation_mode == "changed origin")
        ++prepared.origin;
      if (preparation_mode == "early readiness")
        prepared.gpu = 99;
      measurement->ready.add(prepared);
      if (preparation_mode == "reordered")
        std::swap(measurement->ready.entries[0], measurement->ready.entries[1]);
      const auto updated = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
      const bool valid = preparation_mode == "none" || preparation_mode == "reordered";
      CHECK(updated.at("coverage_complete") == valid);
      CHECK(updated.at("budget_pass") == (valid && result.at("budget_pass").get<bool>()));
      if (valid) {
        CHECK(updated.at("frames") == result.at("frames"));
        CHECK(updated.at("preparation_evidence").size() == 2);
        CHECK(updated.at("distinct_confirmed_in_window") ==
              result.at("distinct_confirmed_in_window"));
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
      const auto superseded =
          PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
      CHECK(superseded.at("coverage_complete") == true);
      CHECK(superseded.at("unpaired_confirmations") == 0);
      CHECK(superseded.at("unpresented_publications") == 1);
      CHECK(superseded.at("distinct_confirmed_in_window") ==
            result.at("distinct_confirmed_in_window"));
      --measurement->releases.count;
      const auto missing = PerformanceAudit::report_source_frames(*measurement, *interval, nullptr);
      CHECK(missing.at("coverage_complete") == false);
      CHECK(missing.at("unpaired_confirmations") > 0);
      return;
    }
    SECTION("every observed product retains its exact physical join") {
    }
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
    const auto joined = [&] {
      return PerformanceAudit::report_source_frames(*measurement, *interval, nullptr,
                                                    outcomes.get());
    };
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

TEST_CASE("Live benchmark joins each provider and partitions every dispatch observation",
          perf_tags) {
  namespace live = backend::media::live;
  using Qualification = live::LiveQualification;
  auto gpu = std::make_unique<perf::GpuMeasurement::Window>();
  auto measured = std::make_unique<perf::AnalysisMeasurement::Window>();
  const perf::AnalysisMeasurement::Treatment treatment{
    .session = 7, .model = 5, .installation = 3, .count = 1};
  enum class Mode {
    Qualified,
    Mixed,
    Identity,
    Settled,
    InvalidIssue,
    DuplicateTicket,
    Unsupported,
    Failed,
    Overflow,
    Resources,
    Slower,
    Ordinary,
    Overlap,
    ThirdExecution
  };
  const auto mode =
      GENERATE(Mode::Qualified, Mode::Mixed, Mode::Identity, Mode::Settled, Mode::InvalidIssue,
               Mode::DuplicateTicket, Mode::Unsupported, Mode::Failed, Mode::Overflow,
               Mode::Resources, Mode::Slower, Mode::Ordinary, Mode::Overlap, Mode::ThirdExecution);
  for (std::uint64_t ordinal = 1; ordinal <= 3; ++ordinal) {
    const backend::media::capture::SourceArrival arrival{7, ordinal, 100 * ordinal,
                                                         100 * ordinal - 1};
    measured->observe(treatment, arrival, arrival.monotonic_ns + 20, arrival.monotonic_ns + 30,
                      true);
    auto& frame = gpu->frames[gpu->count++];
    frame.provider = measured->providers[ordinal - 1];
    measured->arrivals.add(arrival);
    measured->ready.add(
        {arrival, arrival.monotonic_ns - 2, arrival.monotonic_ns + 1, {arrival.session, ordinal}});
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
    frame.qualification = unsupported            ? Qualification::Unsupported
                          : mode == Mode::Failed ? Qualification::ParityFailure
                          : mode == Mode::Slower ? Qualification::Slower
                                                 : Qualification::Matched;
    frame.inputs[0] = 1024;
    if (mode == Mode::Overlap)
      frame.inputs[0] += 1024 * (ordinal % 2);
    if (mode == Mode::ThirdExecution)
      frame.inputs[0] *= ordinal;
    frame.input_bytes = 884736;
    if (frame.eligible && (mode != Mode::Mixed || ordinal == 1)) {
      frame.ticket = ordinal;
      frame.originated_at_source = true;
      frame.issued = ordinal;
    }
    gpu->decisions.add({frame.provider, 90 * ordinal});
  }
  if (mode == Mode::Overlap) {
    for (auto& frame : std::span(gpu->frames).first(gpu->count))
      frame.queue_ns = 10;
    gpu->frames[0].provider.settled = 250;
    measured->providers[0] = gpu->frames[0].provider;
    measured->settled.entries[0] = gpu->frames[0].provider;
    gpu->decisions.entries[0].provider = gpu->frames[0].provider;
    std::swap(gpu->frames[0], gpu->frames[1]);
    std::swap(measured->providers[0], measured->providers[1]);
  }
  if (mode == Mode::Overflow)
    gpu->count = gpu->frames.size() + 1;
  if (mode == Mode::Identity)
    ++gpu->frames[1].provider.frame.arrival.ingress_ns;
  if (mode == Mode::Settled)
    ++gpu->frames[1].provider.settled;
  if (mode == Mode::InvalidIssue)
    ++gpu->frames[1].issued;
  if (mode == Mode::DuplicateTicket)
    gpu->frames[1].ticket = gpu->frames[0].ticket;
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
  if (mode == Mode::Identity || mode == Mode::Settled || mode == Mode::InvalidIssue ||
      mode == Mode::DuplicateTicket || mode == Mode::ThirdExecution) {
    CHECK(report.at("identity_match") == false);
    CHECK(report.at("comparison_qualified") == false);
    return;
  }
  REQUIRE(report.at("identity_match") == true);
  CHECK(report.at("executions").size() == (mode == Mode::Overlap ? 2U : 1U));
  if (mode == Mode::Overlap)
    CHECK(report.at("maximum_dispatched_in_flight") == 2);
  CHECK(report.at("metadata_bytes").at("per_source") ==
        perf::GpuMeasurement::source_metadata_bytes);
  CHECK(report.at("metadata_bytes").at("per_ingress") ==
        perf::GpuMeasurement::ingress_metadata_bytes);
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
    for (auto key : {"host_dispatch", "gpu_visible_to_all_detections", "validated_arrival_to_issue",
                     "decision_evaluation", "physical_detector_span", "result_reservation",
                     "sample_credit_wait", "gpu_ready_to_dispatch", "dispatched_gpu_span"}) {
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

TEST_CASE("Controlled products join exact operation windows and late physical restoration",
          perf_tags) {
  using enum frameworks::gpu::ImagePixelTransfer;
  auto w = std::make_unique<Window>();
  auto bounds = std::make_unique<perf::LiveMeasurement::Window>();
  bounds->begin_ns = 10;
  bounds->end_ns = 1000;
  const auto fault = std::string_view{
    GENERATE("none", "no edit", "no timing", "other source", "other publication",
             "no independent charge", "peer epoch", "peer span", "peer operation", "peer bytes")};
  const bool estimated = GENERATE(false, true);
  CAPTURE(fault, estimated);
  for (std::uint64_t i = 1; i <= 5; ++i) {
    if (fault == "no edit" && i == 3)
      break;
    const bool peer = i >= 4;
    const backend::media::capture::SourceArrival a{7, i, 100 * i, 100 * i - 1};
    w->arrivals.add(a);
    const auto stamp = 100 * i;
    const Window::Release capture{.arrival = a,
                                  .source_epoch = 1,
                                  .source_generation = i,
                                  .span = 48,
                                  .independent = i != 3 || fault != "no independent charge",
                                  .useful = 48,
                                  .padded = 11059200,
                                  .initialized = 48,
                                  .source_aliases = 2,
                                  .pool_resident = 110592000};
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
      .peer = peer};
    w->observe_read(capture, receipt, stamp + 40);
    receipt.submission = false;
    w->observe_read(capture, receipt, stamp + 65);
    CHECK(w->submissions.entries[i - 1].settled == stamp + 40);
    const auto& released = w->releases.entries[i - 1];
    CHECK(released.settled == stamp + 65);
    CHECK(released.edited == (i == 3));
    CHECK(released.composition == stamp + 35);
    CHECK(released.device == 1);
    w->physical.add({a, stamp + 30, i, 0, stamp + 55, i, estimated, 0, 8, 1,
                     i == 3 && fault == "other publication" ? 9U : i});
    if (i == 2)
      w->operations.add({7, i, {i, stamp + 5, stamp + 25, 12, 112, 64, Output}});
    if (peer)
      w->operations.add(
          {7,
           i,
           {i, stamp + 5, stamp + 25, 12, i == 4 ? (fault == "peer bytes" ? 49U : 48U) : 112U, 48,
            i == 4 && fault == "peer operation" ? InPlace : Output}});
    if (i == 3) {
      w->operations.add({7, i, {i, stamp + 5, stamp + 10, 3, 48, 48, Snapshot, 4096}});
      w->operations.add({7, i, {i, stamp + 11, stamp + 26, 9, 112, 48, InPlace, 4096}});
      w->operations.add({7,
                         fault == "other source" ? 4U : i,
                         {i, 1200, 1230, fault == "no timing" ? 0U : 13U, 48, 48, Restore, 4096}});
    }
  }
  const auto report = PerformanceAudit::report_source_frames(*w, *bounds, nullptr);
  const auto& evidence = report.at("treatment_evidence");
  CHECK(evidence.at("direct_sample") == "measured");
  CHECK(evidence.at("final_output") == "measured");
  CHECK((evidence.at("exclusive_edit") == "measured") ==
        (fault == "none" || fault.starts_with("peer ")));
  CHECK((evidence.at("peer_output") == "measured") == (fault != "no edit"));
  for (const auto& operation : report.at("operation_evidence")) {
    CHECK(operation.at("display_clock") == (estimated ? "estimated" : "confirmed"));
    CHECK(operation.at("confirmed_ns").is_null() == estimated);
    CHECK(operation.at("estimated_ns").is_null() != estimated);
    if (operation.at("ordinal") == 4)
      CHECK(operation.at("complete") == !fault.starts_with("peer "));
  }
  if (estimated) {
    CHECK(report.at("distinct_confirmed_in_window") == 0);
    CHECK(report.at("confirmed_fps") == 0);
    CHECK(report.at("physical_routes").empty());
  }
  if (fault == "none")
    CHECK(report.at("operation_evidence").at(2).at("operations").back().at("end_ns") == 1230);
  if (fault == "peer epoch" || fault == "peer span")
    CHECK(report.at("stale").get<unsigned>() > 0);
  if (fault == "other publication")
    CHECK(report.at("unpaired_confirmations") > 0);
}

TEST_CASE("An armed USBFS observation follows ingress through the final reap after disarm",
          perf_tags) {
  auto mapping = std::make_unique<perf::LiveMeasurement>();
  auto& window = mapping->windows.front();
  window.begin_ns = 100;
  window.end_ns = 200;
  window.instrumented = true;
  window.observe_route({.width = 4,
                        .height = 2,
                        .pixel_format = V4L2_PIX_FMT_BGR24,
                        .pitch = 12,
                        .numerator = 120,
                        .denominator = 1,
                        .camera = backend::media::capture::CaptureTransport::UsbDmaRows});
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
  backend::media::capture::UsbFrameObservation frame{.first_chunk_ns = 180,
                                                     .first_write_ns = 190,
                                                     .last_request_ns = 215,
                                                     .ready_ns = 225,
                                                     .dispatched_bytes = 24,
                                                     .first_settled_ns = 195,
                                                     .arrival = {42, 3, 220, 180}};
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

TEST_CASE(
    "Direct USB windows use the actual request clock and an independent exact source population",
    perf_tags) {
  using backend::media::capture::CaptureTransport;
  const auto transport = GENERATE(CaptureTransport::UsbVramDma, CaptureTransport::UsbDmaRows,
                                  CaptureTransport::UsbDmaChannels, CaptureTransport::UsbGdrRows);
  const bool vram = transport == CaptureTransport::UsbVramDma;
  auto window = std::make_unique<perf::LiveMeasurement::Window>();
  window->begin_ns = 50;
  window->end_ns = 1000;
  window->observe_route({.width = 1920,
                         .height = 1080,
                         .pixel_format = V4L2_PIX_FMT_BGR24,
                         .pitch = 5764,
                         .numerator = 120,
                         .denominator = 1,
                         .camera = transport});
  auto analysis = std::make_unique<Window>();
  auto usb = std::make_unique<perf::UsbCaptureMeasurement::Window>();
  const backend::media::capture::SourceArrival arrival{7, 1, 100, 90};
  analysis->arrivals.add(arrival);
  analysis->ready.add({arrival, 0, 108, {7, 1}});
  analysis->settled.add({{arrival, 3, 111}, 115});
  analysis->physical.add({arrival, 120, 42, 111, 135, 73, false, 3, 7, 1, 51});
  Window::Release read{.arrival = arrival,
                       .revision = 42,
                       .settled = 140,
                       .allocation = 14,
                       .model = 3,
                       .composition = 125,
                       .device = 2,
                       .transfer = 7,
                       .publication = 51};
  analysis->releases.add(read);
  read.settled = 129;
  analysis->submissions.add(read);
  const auto recording =
      backend::media::capture::UsbFrameObservation{.first_chunk_ns = 90,
                                                   .first_write_ns = 95,
                                                   .last_request_ns = 97,
                                                   .ready_ns = vram ? 100U : 103U,
                                                   .dispatched_bytes = 5764U * 1080,
                                                   .first_settled_ns = 99,
                                                   .arrival = arrival,
                                                   .batches = vram ? 1U : 0U,
                                                   .rounds = vram ? 1U : 0U};
  usb->record(recording, window->begin_ns);
  auto outcomes = std::make_unique<perf::SourceMeasurement::Window>();
  const auto requests = [&] {
    return PerformanceAudit::report_usb(*usb, *analysis, *window, outcomes.get());
  };
  const auto joined = [&] {
    const auto evidence = requests();
    return PerformanceAudit::report_source_frames(*analysis, *window, nullptr, outcomes.get(),
                                                  &evidence);
  };
  const auto valid = requests();
  REQUIRE(valid.at("request_timing_complete") == true);
  CHECK(valid.at("useful_pixel_bytes") == 6220800);
  CHECK(valid.at("row_padding_bytes") == 4320);
  CHECK(valid.at("first_wire_byte_ns").is_null());
  CHECK(valid.at("card_buffering_ns").is_null());
  CHECK(valid.at("ingress_clock") == (vram ? "first participating kernel request completion"
                                           : "first participating userspace usbfs reap"));
  CHECK(joined().at("frames").front().at("source_origin_ns").is_null());
  CHECK(joined().at("budget_pass") == true);
  CHECK(
      PerformanceAudit::report_source_frames(*analysis, *window, nullptr).at("coverage_complete") ==
      false);
  auto& row = usb->clocks.front();
  SECTION("missing observation") {
    usb->clock_count = 0;
    usb->frames = 0;
  }
  SECTION("duplicate") {
    usb->record(recording, window->begin_ns);
  }
  SECTION("foreign session") {
    ++row.arrival.session;
  }
  SECTION("wrong ordinal") {
    ++row.arrival.ordinal;
  }
  SECTION("different ingress") {
    ++row.arrival.ingress_ns;
  }
  SECTION("different validation") {
    ++row.arrival.monotonic_ns;
  }
  SECTION("missing independent arrival") {
    analysis->arrivals.count = 0;
  }
  SECTION("missing readiness") {
    analysis->ready.count = 0;
  }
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
      SECTION("the successor must be observed") {
        analysis->trailing.count = 0;
      }
      SECTION("the capture still needs a real completion") {
        usb->clocks[1].ready_ns = 0;
      }
      SECTION("a checked out image cannot be displaced") {
        analysis->ready.add({next.arrival, 0, 202, {7, 2}});
      }
      SECTION("the prior identity must match") {
        ++outcomes->entries[0].arrival.ingress_ns;
      }
    }
  }
  SECTION("bad payload") {
    --row.dispatched_bytes;
  }
  SECTION("padding inconsistent") {
    --window->route.pitch;
  }
  SECTION("first request missing") {
    row.first_chunk_ns = 0;
  }
  SECTION("final request missing") {
    row.last_request_ns = 0;
  }
  SECTION("assembly missing") {
    row.ready_ns = 0;
  }
  SECTION("readiness before assembly") {
    analysis->ready.entries.front().gpu = 98;
  }
  SECTION("corruption") {
    row.corrupt = true;
  }
  SECTION("overflow") {
    usb->timing[perf::UsbDuration::reap].count = UINT32_MAX;
  }
  SECTION("V4L2 or desktop requires producer timestamps") {
    window->route.camera = GENERATE(CaptureTransport::V4l2, CaptureTransport::Auto);
    CHECK(PerformanceAudit::report_source_frames(*analysis, *window, nullptr)
              .at("missing_source_origin") == 1);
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

TEST_CASE(
    "Fixed capture intervals start between measured arrivals without changing their rate "
    "requirement",
    perf_tags) {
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
      if (stamp >= start && stamp < start + duration && !(missing && i == 300))
        ++count;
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

TEST_CASE(
    "Capture target requires matched rates and confirmed distinct frames in every analysis window",
    perf_tags) {
  constexpr auto captured = perf::capture_target_fps * perf::capture_analysis_seconds;
  const Json outputs =
      Json::array({{{"current_mode", "width: 2560 px, height: 1440 px, refresh: 240.000 Hz"}}});
  const Json source{{"useful_completions", 250},
                    {"settled_in_window", 340},
                    {"unique_sources", captured},
                    {"unique_origin_stamps", captured},
                    {"distinct_confirmed_in_window", 290},
                    {"distinct_confirmation_stamps", 290},
                    {"budget_pass", true}};
  const Json interval{
    {"capture_route",
     {{"known", true}, {"changed", false}, {"width", 1920}, {"height", 1080}, {"rate", {120, 1}}}},
    {"stage", "analysis"},
    {"native_interval_ns", std::uint64_t{perf::capture_analysis_seconds} * 1'000'000'000},
    {"browser", {{"interval_overflow", false}, {"product", {{"display_clock", "confirmed"}}}}},
    {"display_evidence", {{"coverage_complete", true}}},
    {"native", {{"analysis", {{"source_to_display", source}}}}}};
  auto windows = Json::array({interval, interval, interval});
  const auto result = [&] {
    return PerformanceAudit::capture_targets(windows, {120, 1}, outputs);
  };
  CHECK(result().at("met") == true);
  CHECK(PerformanceAudit::capture_targets(windows, {60000, 1001}, outputs)
            .at("source_rate_supported") == false);
  CHECK(PerformanceAudit::capture_targets(windows, {240, 1}, Json::array())
            .at("display_rate_supported")
            .is_null());
  CHECK(PerformanceAudit::capture_targets(windows, {120, 1},
                                          Json::array({{{"current_mode", "refresh: 60.000 Hz"}}}))
            .at("met") == true);
  SECTION("estimated receipts remain exclusive to the private virtual output") {
    const auto weston =
        Json::array({{{"name", "headless"}, {"current_mode", "refresh: 60.000 Hz"}}});
    const auto observe = [&] {
      return PerformanceAudit::capture_targets(windows, {120, 1}, weston, "wayland-mmltk");
    };
    for (auto& row : windows) {
      auto& frames = row["native"]["analysis"]["source_to_display"];
      frames["distinct_confirmed_in_window"] = frames["distinct_confirmation_stamps"] =
          frames["useful_completions"] = 0;
      frames["budget_pass"] = false;
      frames["estimated_budget_pass"] = false;
      frames["headless_read_budget_pass"] = true;
      row["browser"]["product"]["display_clock"] = "estimated";
      row["display_evidence"].update({{"clock", "estimated"}, {"observed", true}});
    }
    CHECK(observe().at("headless_observed") == true);
    CHECK(observe().at("met") == false);
    CHECK(PerformanceAudit::capture_targets(windows, {120, 1}, weston, "wayland-0")
              .at("headless_observed") == false);
    CHECK(PerformanceAudit::capture_targets(windows, {120, 1}, outputs, "wayland-mmltk")
              .at("headless_observed") == false);
    SECTION("missing observations") {
      windows[1]["display_evidence"]["observed"] = false;
    }
    SECTION("mixed feedback") {
      windows[0]["browser"]["product"]["display_clock"] = "confirmed";
    }
    SECTION("failed read deadline") {
      windows[2]["native"]["analysis"]["source_to_display"]["headless_read_budget_pass"] = false;
    }
    SECTION("source cadence") {
      windows[0]["native"]["analysis"]["source_to_display"]["unique_sources"] = captured - 1;
    }
    CHECK(observe().at("headless_observed") == false);
    return;
  }
  SECTION("Direct USB counts only joined source arrivals") {
    for (auto& row : windows) {
      row["capture_route"]["camera"] = "UsbVramDma";
      row["native"]["analysis"]["source_to_display"]["unique_origin_stamps"] = 0;
      row["native"]["usb"] = {{"drops", 0},
                              {"corrupt", 0},
                              {"uvc_device_clock", {{"overflow", false}}},
                              {"request_timing_complete", true},
                              {"matched_sources", captured},
                              {"frames", captured}};
    }
    CHECK(result().at("met") == true);
    windows[1]["native"]["usb"]["matched_sources"] = captured - 1;
  }
  SECTION("different negotiated window") {
    windows[1]["capture_route"]["rate"] = {240, 1};
  }
  SECTION("capture below cadence") {
    windows[1]["native"]["analysis"]["source_to_display"]["unique_sources"] = captured - 1;
  }
  SECTION("unconfirmed analysis") {
    windows[1]["native"]["analysis"]["source_to_display"]["useful_completions"] = 0;
  }
  SECTION("missing source stamp") {
    windows[1]["native"]["analysis"]["source_to_display"]["unique_origin_stamps"] = captured - 1;
  }
  SECTION("no presentation stamp") {
    windows[2]["native"]["analysis"]["source_to_display"]["distinct_confirmation_stamps"] = 0;
  }
  SECTION("lost observations") {
    windows[1]["native"]["analysis"] = nullptr;
  }
  SECTION("incomplete window") {
    windows.erase(windows.begin());
  }
  SECTION("estimated feedback") {
    windows[0]["browser"]["product"]["display_clock"] = "estimated";
  }
  SECTION("missing or late frame") {
    windows[0]["native"]["analysis"]["source_to_display"]["budget_pass"] = false;
  }
  SECTION("browser overflow") {
    windows[2]["browser"]["interval_overflow"] = true;
  }
  CHECK(result().at("met") == false);
}

TEST_CASE(
    "Packaged crop admission resolves exact field values against the observed source and drawn "
    "selection",
    perf_tags) {
  const auto screen = PerformanceAudit::source_extent("Screen · 1025 × 769", true);
  REQUIRE(screen == Json::array({1025, 769}));
  CHECK(PerformanceAudit::source_extent("Capture resolution · 1920 × 1080", false) ==
        Json::array({1920, 1080}));
  CHECK(PerformanceAudit::source_extent("Screen · 1025 × 769", false).is_null());
  CHECK(PerformanceAudit::source_extent("Capture resolution · native default", false).is_null());
  Json editor{{"source_extent", screen},
              {"fields", {{"width", "640"}, {"height", "640"}, {"x", "0"}, {"y", "0"}}},
              {"regions", {"live.crop.select.0"}},
              {"image_bounds", {10, 20, 512.5, 384.5}},
              {"selection_bounds", {106, 52, 320, 320}}};
  REQUIRE(PerformanceAudit::observed_crop(editor) == Json::array({192, 64, 640, 640}));
  SECTION("signed offsets") {
    editor["fields"]["x"] = "-13";
    editor["fields"]["y"] = "11";
    editor["selection_bounds"] = {99.5, 57.5, 320, 320};
    CHECK(PerformanceAudit::observed_crop(editor) == Json::array({179, 75, 640, 640}));
    return;
  }
  SECTION("indexed crop with an exact ordered inventory") {
    editor["selected_region"] = 2;
    editor["regions"] = {"live.crop.select.0", "live.crop.select.1", "live.crop.select.2"};
    REQUIRE(PerformanceAudit::observed_crop(editor) == Json::array({192, 64, 640, 640}));
    editor["regions"][1] = "live.crop.select.2";
    CHECK(PerformanceAudit::observed_crop(editor).is_null());
    return;
  }
  SECTION("unobserved extent") {
    editor["source_extent"] = nullptr;
  }
  SECTION("wrong extent") {
    editor["source_extent"] = {1920, 1080};
  }
  SECTION("another configured region") {
    editor["regions"].push_back("live.crop.select.1");
  }
  SECTION("unread clipboard") {
    editor["fields"].erase("x");
  }
  SECTION("out of bounds") {
    editor["fields"]["y"] = "-65";
  }
  SECTION("mismatched drawn selection") {
    editor["selection_bounds"][0] = 108;
  }
  SECTION("missing drawn image") {
    editor["image_bounds"] = nullptr;
  }
  CHECK(PerformanceAudit::observed_crop(editor).is_null());
}

TEST_CASE(
    "Quiet packaged analysis pairs advancing canvas submissions with independent analyzed controls",
    perf_tags) {
  const Json mark = {0x80000000U, 1U, 1U, 23U, 0x80000000U, UINT32_MAX, 0U, 99U, 1U};
  const Json initial{{"model", "Model ready"},
                     {"running", true},
                     {"editing", false},
                     {"processing", true},
                     {"hold_drawn_enabled", true},
                     {"submissions", {{"first", mark}, {"last", mark}, {"capture_changed", false}}},
                     {"source_extent", {1024, 768}},
                     {"initial_decision_fps", 24.0},
                     {"producer_ready_fps", 23.5}};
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
  SECTION("preview without analyzed pixels") {
    next["hold_drawn_enabled"] = false;
  }
  SECTION("missing producer telemetry") {
    next["producer_ready_fps"] = nullptr;
  }
  SECTION("missing detector telemetry") {
    next["initial_decision_fps"] = 0;
  }
  SECTION("capture replacement") {
    latest.at(3) = 24U;
  }
  SECTION("new peer reusing a session") {
    latest.at(1) = 2U;
  }
  SECTION("replacement between observed marks") {
    next["submissions"]["capture_changed"] = true;
  }
  SECTION("withdrawn capture") {
    next["running"] = false;
  }
  SECTION("another extent") {
    next["source_extent"] = {1920, 1080};
  }
  SECTION("retained product") {
    latest = mark;
  }
  SECTION("missing submission") {
    latest = nullptr;
  }
  SECTION("invalid submission word") {
    latest.at(4) = -1;
  }
  SECTION("physical revision zero") {
    latest.at(4) = latest.at(5) = 0;
  }
  CHECK_FALSE(PerformanceAudit::advancing_analysis(initial, next));
}

TEST_CASE("Hold requires a selected analyzed result and the same submission around its layout",
          perf_tags) {
  const auto [mark, capture] = SubmissionFixture{};
  Json state{{"running", true},
             {"processing", true},
             {"held", true},
             {"resume_enabled", true},
             {"waiting_for_held_draw", false},
             {"submissions",
              {{"first", mark},
               {"last", mark},
               {"capture_changed", false},
               {"revision_changed", false},
               {"before_layout", 1},
               {"after_layout", 1}}}};
  REQUIRE(PerformanceAudit::held_selection(state, capture));
  SECTION("held native selection still waiting for draw") {
    state["waiting_for_held_draw"] = true;
  }
  SECTION("following") {
    state["held"] = false;
  }
  SECTION("sample controls not available") {
    state["resume_enabled"] = false;
  }
  SECTION("frame changed") {
    state["submissions"]["last"][5] = 46;
  }
  SECTION("new capture") {
    state["submissions"]["capture_changed"] = true;
  }
  SECTION("missing redraw") {
    state["submissions"]["after_layout"] = 0;
  }
  CHECK_FALSE(PerformanceAudit::held_selection(state, capture));
}

TEST_CASE("Packaged workspace drawing follows the submitted pass attachment and held canvas mark",
          perf_tags) {
  const Json mark = {0x80000001U, 1U, 0x80000002U, 2U, 0x80000003U, 3U, 0U, 15U, 1U};
  std::optional<CanvasSubmission> held = CanvasSubmission::from_words(mark);
  const Json target{{"texture", 7}, {"view", 9}, {"attachment", "color"}};
  const Json pass{
    {"label", "iced_wgpu render pass"}, {"canvas_target", target}, {"image_draws", 1}};
  Json frame{{"encoder", 1},        {"pass_records", Json::array({pass})},
             {"submission", 4},     {"canvas_texture_at_submit", 7},
             {"canvas_mark", mark}, {"start", 100.0},
             {"encode_ms", 0.5}};
  frame["product"] = {{"kind", std::to_string(controller::presentation_source_session(
                                   controller::PresentationSourceKind::Live))},
                      {"run", std::to_string(held->session)},
                      {"source", std::to_string(held->revision)},
                      {"publication", "15"},
                      {"sequence", "12"},
                      {"arena", std::string(32, '1')},
                      {"backing", std::string(32, '2')},
                      {"slot", 0U}};
  auto& drawn = frame.at("pass_records").front();
  Json expected = true;
  unsigned expected_draws = 1;
  const auto per_draw = [](Json& sample) {
    auto live = sample.at("product");
    live["control"] = "live.workspace";
    live["fd_verified"] = true;
    auto other = live;
    other["control"] = "explore.gallery.workspace";
    other["kind"] = std::to_string(
        controller::presentation_source_session(controller::PresentationSourceKind::Explore));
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
    Json proof{{"device_pixel_ratio", 1.0},
               {"closed_at", 2.5},
               {"restored_at", 4.5},
               {"peer_history", {std::to_string(held->peer), "0", std::to_string(replacement)}},
               {"withheld", 2U},
               {"blocked_writes", 1U},
               {"bytes", 128U},
               {"overflow", false},
               {"frames", Json::array()}};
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
      sample["product"] = {{"kind", std::to_string(mmltk::controller::presentation_source_session(
                                        mmltk::controller::PresentationSourceKind::Live))},
                           {"run", std::to_string(held->session)},
                           {"sequence", std::to_string(index + 10U)},
                           {"publication", std::to_string(index + 1U)},
                           {"source", std::to_string(held->revision + index)},
                           {"arena", "00000000000000000000000000000002"},
                           {"backing", std::string(32, '2')},
                           {"slot", index % 2U},
                           {"fd_verified", true}};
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
    for (const char* stage : {"withheld_advances", "disconnected_advances", "reconnected_advances"})
      CHECK(proof.at(stage) == 1U);
    SECTION("later unrelated canvas draws retain each exact marked Live product") {
      for (auto& sample : proof.at("frames"))
        per_draw(sample);
      PerformanceAudit::finish_control_canvas(proof, *held);
      CHECK(proof.at("changed") == false);
      CHECK(proof.at("marks") == 6U);
      for (const char* stage :
           {"withheld_advances", "disconnected_advances", "reconnected_advances"})
        CHECK(proof.at(stage) == 1U);
      auto& sample = proof.at("frames").at(1);
      sample.at("pass_records").at(0)["canvas_target"] = nullptr;
      check_missing_withheld_draw();
      return;
    }
    SECTION("malformed private control intervals retain raw frame and peer evidence") {
      proof = browser_reply;
      SECTION("non-object browser return") {
        proof = Json::array({"control"});
      }
      SECTION("inspector exception precedes missing interval fields") {
        proof = {{"instrumentation_error", "Observer setup failed"}, {"setup_stage", "hook"}};
      }
      SECTION("missing counter") {
        proof.erase(GENERATE("withheld", "blocked_writes", "bytes"));
      }
      SECTION("counter requires an exact nonnegative JavaScript integer") {
        const auto field = GENERATE("withheld", "blocked_writes", "bytes");
        proof[field] = GENERATE(Json(true), Json(-1), Json(0.5), Json("1"), Json(1ULL << 53));
      }
      SECTION("overflow requires a boolean") {
        proof["overflow"] = 0;
      }
      SECTION("missing overflow") {
        proof.erase("overflow");
      }
      SECTION("malformed clock boundary") {
        proof["restored_at"] = "unknown";
      }
      SECTION("coercible clock boundary") {
        proof["closed_at"] = false;
      }
      SECTION("reversed clock boundaries") {
        proof["restored_at"] = 2.0;
      }
      SECTION("invalid scale") {
        proof["device_pixel_ratio"] = true;
      }
      SECTION("malformed peer identity") {
        proof["peer_history"][2] = 9U;
      }
      SECTION("duplicate serial for two different marked draws") {
        proof["frames"][4]["submission"] = 4U;
      }
      SECTION("reversed serials") {
        proof["frames"][4]["submission"] = 2U;
      }
      SECTION("unsubmitted mark") {
        proof["frames"][0]["submission"] = nullptr;
      }
      SECTION("regressing marked submit time") {
        proof["frames"][1]["submitted_at"] = 0.5;
      }
      SECTION("nonfinite marked submit time") {
        proof["frames"][1]["submitted_at"] = std::numeric_limits<double>::infinity();
      }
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
        if (original.contains("instrumentation_error"))
          CHECK(issue.reason.find("Observer setup failed") != std::string::npos);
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
      SECTION("no blocked write") {
        proof["blocked_writes"] = 0U;
      }
      SECTION("no withheld message") {
        proof["withheld"] = proof["bytes"] = 0U;
      }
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
    SECTION("mismatched FD offer") {
      proof["frames"][2]["product"]["fd_verified"] = false;
    }
    SECTION("mismatched producer run") {
      proof["frames"][2]["product"]["run"] = "300";
    }
    SECTION("capture sequence regresses") {
      proof["frames"][5]["product"]["sequence"] = "1";
    }
    SECTION("old peer after recovery") {
      proof["frames"][5]["canvas_mark"][1] = 1U;
    }
    SECTION("unexpected replacement") {
      proof["peer_history"][2] = "77";
    }
    SECTION("different physical publication") {
      proof["frames"][3]["canvas_mark"][7] = 123U;
    }
    SECTION("surface lifetime replaced") {
      proof["frames"][3]["canvas_mark"][8] = 2U;
    }
    SECTION("physical arena churn exceeds native capacity") {
      for (unsigned index = 0U; index < 6U; ++index)
        proof["frames"][index]["product"]["arena"] = std::string(31U, '1') + std::to_string(index);
    }
    PerformanceAudit::finish_control_canvas(proof, *held);
    CHECK(proof.at("changed") == true);
    return;
  }
  SECTION(
      "held encoder timeout retains its inspector reply and healthy missing draws remain "
      "nullable") {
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
    SECTION("null reply") {
      raw = nullptr;
    }
    SECTION("null frames") {
      raw["frames"] = nullptr;
    }
    SECTION("null pass list") {
      bad["pass_records"] = nullptr;
    }
    SECTION("malformed attachment identity") {
      bad["pass_records"][0]["canvas_target"]["view"] = "9";
    }
    SECTION("malformed submitted mark") {
      bad["canvas_mark"][4] = -1;
    }
    SECTION("short submitted mark") {
      bad["canvas_mark"] = {4, 5};
    }
    SECTION("malformed submitted product") {
      bad["product"] = Json::array();
    }
    SECTION("invalid capture storage") {
      bad["product"]["backing"] = std::string(32, 'q');
    }
    SECTION("malformed capture run") {
      bad["product"]["run"] = "123x";
    }
    SECTION("partial capture provenance") {
      bad["product"]["run"] = "0";
    }
    SECTION("malformed sample slot") {
      bad["product"]["slot"] = "0";
    }
    SECTION("unknown source kind") {
      bad["product"]["kind"] = "700";
    }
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
  SECTION("matching inline held submission") {
  }
  SECTION("historical singular evidence can omit the attachment kind") {
    drawn["canvas_target"].erase("attachment");
  }
  SECTION("a physical inspector can observe draws without receiving any products for the buffer") {
    per_draw(frame);
    for (auto& pass_record : frame["pass_records"])
      pass_record["products"] = Json::array();
    SECTION("no eligible post-submit callbacks") {
    }
    SECTION("encoder was never submitted") {
      frame["submission"] = frame["canvas_mark"] = nullptr;
    }
    expected_draws = 2;
    expected = nullptr;
  }
  SECTION("held product followed by another canvas draw") {
    per_draw(frame);
    expected_draws = 2;
    SECTION("own submitted attachment") {
    }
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
      frame["pass_records"].push_back({{"label", "mmltk presentation pass"},
                                       {"canvas_target", target},
                                       {"image_draws", 0},
                                       {"products", Json::array()}});
      expected = false;
    }
  }
  SECTION("singular historical product with two canvas draws is ambiguous") {
    drawn["image_draws"] = 2;
    expected_draws = 2;
    expected = nullptr;
  }
  SECTION("a single historical canvas draw remains attributable beside an offscreen pass") {
    frame["pass_records"].push_back(
        {{"label", "mmltk presentation pass"}, {"canvas_target", nullptr}, {"image_draws", 1}});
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
    frame["product"]["kind"] = std::to_string(
        controller::presentation_source_session(controller::PresentationSourceKind::Explore));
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
  SECTION("resolve into the selected canvas") {
    drawn["canvas_target"]["attachment"] = "resolve";
  }
  SECTION("older dedicated workspace pass") {
    drawn["label"] = "mmltk presentation pass";
    expected = false;
  }
  SECTION("separate canvas pass remains even with inline drawing") {
    frame["pass_records"].push_back(
        {{"label", "mmltk presentation pass"}, {"canvas_target", target}, {"image_draws", 0}});
    expected = false;
  }
  SECTION("screenshot draws under the same label; another pass touches the canvas") {
    drawn["canvas_target"] = nullptr;
    frame["pass_records"].push_back(
        {{"label", "iced_wgpu render pass"}, {"canvas_target", target}, {"image_draws", 0}});
    expected = nullptr;
  }
  SECTION("a separately submitted screenshot leaves the observed inline canvas route intact") {
    auto screenshot = frame;
    screenshot["encoder"] = 2;
    screenshot["submission"] = 5;
    screenshot["canvas_mark"] = nullptr;
    screenshot["pass_records"][0] = {
      {"label", "mmltk presentation pass"}, {"canvas_target", nullptr}, {"image_draws", 1}};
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
  Json observation{{"frames", Json::array({frame})},
                   {"device_pixel_ratio", scale},
                   {"gpu_frame_time_ms", nullptr}};
  for (const auto& extra : extra_frames)
    observation["frames"].push_back(extra);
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

TEST_CASE("Camera observations retain the negotiated USB backing and link speed", perf_tags) {
  using backend::media::capture::CaptureTransport;
  const auto route = GENERATE(CaptureTransport::UsbDmaRows, CaptureTransport::UsbDmaChannels,
                              CaptureTransport::UsbGdrRows, CaptureTransport::UsbVramDma);
  const bool registered = GENERATE(false, true);
  const double mbps = GENERATE(0.0, 10000.0);
  const perf::UsbCaptureMeasurement::Mode mode{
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
    .input_timing = {.width = 1920, .height = 1080, .rate = {120000, 1001}}};
  Json camera = {{"identity", "selected camera"},
                 {"active_input", nullptr},
                 {"input_timing_error", "V4L2 timing query unsupported"}};
  PerformanceAudit::observe_usb_mode(camera, mode);
  CHECK(camera.at("identity") == "selected camera");
  CHECK(camera.at("transport") == frameworks::reflection::enum_name(route));
  CHECK(camera.at("rate") == Json::array({5000000, 20833}));
  CHECK(camera.at("request_bytes") == 32768);
  CHECK(camera.at("request_depth") == 32);
  CHECK(camera.at("persistent_dma") == true);
  CHECK(camera.at("cuda_registered") == registered);
  CHECK(camera.at("usb_mbps") == (mbps ? Json(mbps) : Json(nullptr)));
  if (route == CaptureTransport::UsbVramDma) {
    CHECK(camera.at("active_input") == true);
    CHECK(camera.at("input_timing").at("width") == 1920);
    CHECK(camera.at("input_timing").at("height") == 1080);
    CHECK(camera.at("input_timing").at("rate") == Json::array({120000, 1001}));
    CHECK(camera.at("input_timing_error") == "V4L2 timing query unsupported");
    auto unknown = mode;
    unknown.active_hdmi = false;
    unknown.input_timing = {};
    PerformanceAudit::observe_usb_mode(camera, unknown);
    CHECK(camera.at("active_input").is_null());
    CHECK(camera.at("input_timing").is_null());
  }
}

TEST_CASE("USB measurement retains frame-specific raw clocks without assuming host correlation",
          perf_tags) {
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

TEST_CASE("Wayland camera selection follows the native transport declaration", perf_tags) {
  using backend::media::capture::CaptureTransport;
  for (const auto entry : frameworks::reflection::enum_entries<CaptureTransport>()) {
    testsupport::ScopedEnvironmentVariable selected("MMLTK_CAPTURE_TRANSPORT", entry.name);
    CHECK(PerformanceAudit::direct_requested() ==
          (entry.value != CaptureTransport::V4l2 && entry.value != CaptureTransport::Auto));
  }
  {
    testsupport::ScopedEnvironmentVariable ordinary("MMLTK_CAPTURE_TRANSPORT");
    CHECK_FALSE(PerformanceAudit::direct_requested());
  }
  testsupport::ScopedEnvironmentVariable unknown("MMLTK_CAPTURE_TRANSPORT", "UsbUnknown");
  CHECK_THROWS(PerformanceAudit::direct_requested());
}

TEST_CASE(
    "Screen performance windows retain negotiated transport, pixel format, geometry and rational "
    "rate",
    perf_tags) {
  using namespace backend::media::capture::test_support;
  const bool dma = GENERATE(false, true);
  const auto rate = GENERATE(backend::media::capture::SourceRate{60000, 1001},
                             backend::media::capture::SourceRate{120, 1});
  MonitorPattern request{.render_node = dma ? "/dev/dri/renderD128" : "", .rate = rate};
  constexpr std::uint64_t modifier = 0x300000000001abcULL;
  ScreenFixtureFormat format{request.layout().spa_format, request.width, request.height,
                             dma ? std::optional{modifier} : std::nullopt, rate};
  ScreenFixtureObservations facts{.producer_streaming = true};
  facts.negotiation.finalize(format);
  CHECK(PerformanceAudit::screen_observation(facts).at("last_granted").is_null());
  CHECK(PerformanceAudit::screen_mode(facts).is_null());
  facts.negotiation.grant(dma ? 2 : 1);
  const auto admitted = facts.negotiation;
  const auto issue = [&] {
    return PerformanceAudit::screen_issue(request, facts, &admitted);
  };
  REQUIRE_FALSE(PerformanceAudit::screen_issue(request, facts, nullptr));
  REQUIRE_FALSE(issue());
  const auto mode = PerformanceAudit::screen_mode(facts);
  CHECK(mode.at("rate") == Json::array({rate.numerator, rate.denominator}));
  CHECK(mode.at("geometry") == Json::array({request.width, request.height}));
  CHECK(mode.at("spa_video_format") == format.spa_format);
  CHECK(mode.at("modifier") == (dma ? Json(modifier) : Json(nullptr)));
  CHECK(mode.at("transport") == (dma ? "dma-buf" : "shm"));
  CHECK(mode.at("planes") == (dma ? 2 : 1));
  SECTION(
      "Only an implicit faster comparison may report an otherwise matching lower grant as "
      "unavailable") {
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
    if (GENERATE(false, true))
      facts.negotiation.withdraw();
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
    const auto failure =
        PerformanceAudit::screen_issue(request, facts, GENERATE(false, true) ? &admitted : nullptr);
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
      case 0:
        ++changed.format.width;
        break;
      case 1:
        ++changed.format.height;
        break;
      case 2:
        ++changed.format.spa_format;
        break;
      case 3:
        ++changed.format.rate.numerator;
        break;
      case 4:
        ++changed.planes;
        break;
      case 5:
        changed.format.modifier = dma ? std::nullopt : std::optional{modifier};
        break;
      case 6:
        changed.format.modifier = modifier + 1;
        break;
    }
    REQUIRE(issue());
    CHECK(issue()->kind == WorkloadIssueKind::mode_changed);
  }
}

TEST_CASE(
    "Measured workload observations distinguish missing progress from capture loss and inspection "
    "failure",
    perf_tags) {
  const auto active_stage = GENERATE(WorkloadStage::Analysis, WorkloadStage::Preview);
  const auto [mark, capture] = SubmissionFixture{};
  Json browser{{"workspace_marks", 2},           {"first_workspace_mark", mark},
               {"last_workspace_mark", mark},    {"capture_session_changed", false},
               {"marks_before_window_start", 1}, {"marks_after_window_end", 1},
               {"active_workspace_advances", 0}};
  for (const auto stage :
       {WorkloadStage::Static, WorkloadStage::AnalysisControl, WorkloadStage::Held,
        WorkloadStage::Stopped, WorkloadStage::StoppedWithMeter})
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
         {StageCase{WorkloadStage::Static, "static", false, false, true, true},
          StageCase{WorkloadStage::Preview, "preview", true, true, true, true},
          StageCase{WorkloadStage::RetainedReader, "retained-reader", true, true, true, true},
          StageCase{WorkloadStage::AnalysisControl, "analysis-control", true, false, false, true},
          StageCase{WorkloadStage::Analysis, "analysis", true, true, true, true},
          StageCase{WorkloadStage::WithheldControl, "withheld-control", false, false, true, false},
          StageCase{WorkloadStage::Held, "held", true, false, true, true},
          StageCase{WorkloadStage::Stopped, "stopped", false, false, true, true},
          StageCase{WorkloadStage::StoppedWithMeter, "stopped-with-meter", false, false, true,
                    true}}) {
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
         {OutcomeCase{"endpoint_missing", "unavailable", 0, 2},
          OutcomeCase{"admission_unavailable", "unavailable", 1, 2},
          OutcomeCase{"geometry_unverified", "ineligible", 1, 3},
          OutcomeCase{"mode_changed", "ineligible", 1, 3},
          OutcomeCase{"inspection_failure", "failed", 2, 1},
          OutcomeCase{"model_failure", "failed", 3, 1}, OutcomeCase{"capture_loss", "failed", 3, 1},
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
  SECTION("retained product while analyzing") {
    issue(WorkloadIssueKind::endpoint_missing);
  }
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
  SECTION(
      "malformed timing data stays attached to its workload and yields to observed Live failure") {
    const auto bad = GENERATE("bogus FPS", "4 bananas");
    Json tree{
      {"truncated", false},
      {"nodes",
       Json::array(
           {{{"id", "live.card.ttd"}, {"kind", "container"}, {"parent", nullptr}},
            {{"id", "label"}, {"kind", "text"}, {"text", "Producer ready"}, {"parent", 0}},
            {{"id", "value"}, {"kind", "text"}, {"text", bad}, {"parent", 0}},
            {{"id", "status"}, {"kind", "text"}, {"text", "Model ready"}, {"parent", nullptr}}})}};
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
    } catch (const WorkloadIssue& scheduled) {
      CHECK(scheduled.report() == malformed->report());
    }
    tree.at("nodes").back()["text"] = "Model failed";
    CHECK(PerformanceAudit::observe_layout(tree, true, true, true, state)->kind ==
          WorkloadIssueKind::model_failure);
    tree.at("nodes").back()["text"] = "Stopping Live…";
    CHECK(PerformanceAudit::observe_layout(tree, true, true, true, state)->kind ==
          WorkloadIssueKind::capture_loss);
    const auto malformed_page =
        PerformanceAudit::window_issue(active_stage, Json::object(), capture);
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
    producer.negotiation.finalize(
        {request.layout().spa_format, request.width, request.height, std::nullopt, request.rate});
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
    Json live{{"truncated", false}, {"model", "Model ready"}, {"stopped", true}};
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
    const auto inspection = WorkloadIssue::prefer(
        PerformanceAudit::window_issue(active_stage, browser, capture), limits);
    REQUIRE(inspection);
    CHECK(inspection->kind == WorkloadIssueKind::inspection_failure);
    CHECK(inspection->reason == "workspace hook failed");
    const auto failed_exit =
        WorkloadIssue::prefer(limits, PerformanceAudit::process_issue(17 << 8, false));
    REQUIRE(failed_exit);
    CHECK(failed_exit->kind == WorkloadIssueKind::capture_loss);
    CHECK(failed_exit->reason == "Packaged browser host terminated with exit status 17");
    const auto signaled = PerformanceAudit::process_issue(9, true);
    REQUIRE(signaled);
    CHECK(signaled->reason == "Packaged browser host terminated with signal 9");
    CHECK(PerformanceAudit::process_issue(0, false));
    CHECK_FALSE(PerformanceAudit::process_issue(0, true));
    const auto restored = WorkloadIssue::prefer(
        signaled,
        WorkloadIssue{WorkloadIssueKind::restoration_failure, "video driver unavailable"});
    REQUIRE(restored);
    CHECK(restored->kind == WorkloadIssueKind::restoration_failure);
  }
  SECTION("concrete inspector failures survive both layout reductions and competing observations") {
    const Json failure{{"instrumentation_error", "inspector could not start"},
                       {"command_status", 127},
                       {"setup_stage", "exec"},
                       {"setup_errno", 2},
                       {"output", "inspector binary missing"}};
    Json state;
    for (const bool include_rates : {false, true}) {
      const auto layout =
          PerformanceAudit::observe_layout(failure, false, include_rates, true, state);
      REQUIRE(layout);
      CHECK(state.is_null());
      CHECK(layout->report().at("inspector") == failure);
      CHECK(layout->reason.find("inspector could not start") != std::string::npos);
      CHECK(layout->reason.find("inspector binary missing") != std::string::npos);
      const auto generic =
          PerformanceAudit::observe_layout(nullptr, true, include_rates, true, state);
      REQUIRE(generic);
      check_preferred_issue(layout, generic);
      const auto malformed = PerformanceAudit::observe_layout({{"nodes", {Json::object()}}}, true,
                                                              include_rates, true, state);
      REQUIRE(malformed);
      CHECK(WorkloadIssue::prefer(malformed, layout)->report() == layout->report());
      const auto scheduled = PerformanceAudit::window_issue(
          active_stage, {{"instrumentation_error", "window hook failed"}}, capture);
      REQUIRE(scheduled);
      CHECK(WorkloadIssue::prefer(scheduled, layout)->reason == "window hook failed");
      CHECK(WorkloadIssue::prefer(layout, scheduled)->report() == layout->report());
      CHECK(WorkloadIssue::prefer(layout, PerformanceAudit::process_issue(17 << 8, false))->kind ==
            WorkloadIssueKind::capture_loss);
      auto partial = failure;
      partial["truncated"] = true;
      partial["nodes"] =
          Json::array({{{"id", "model.status"}, {"kind", "text"}, {"text", "Model failed"}}});
      const auto model =
          PerformanceAudit::observe_layout(partial, true, include_rates, true, state);
      REQUIRE(model);
      CHECK(model->kind == WorkloadIssueKind::model_failure);
      CHECK(state.at("model") == "Model failed");
      const auto process = PerformanceAudit::process_issue(17 << 8, false);
      CHECK(WorkloadIssue::prefer(model, process)->kind == WorkloadIssueKind::model_failure);
      CHECK(WorkloadIssue::prefer(process, model)->kind == WorkloadIssueKind::capture_loss);
    }
  }
  SECTION("missing inspector endpoints retain operational failure precedence") {
    Json observation{
      {"instrumentation_unavailable", "Packaged inspector has no workspace observation endpoint"}};
    const auto missing = PerformanceAudit::inspector_failure(observation);
    REQUIRE(missing);
    CHECK(missing->kind == WorkloadIssueKind::endpoint_missing);
    CHECK(missing->report().at("inspector") == observation);
    CHECK(PerformanceAudit::window_issue(active_stage, observation, capture)->kind ==
          WorkloadIssueKind::endpoint_missing);
    CHECK(WorkloadIssue::prefer(missing, PerformanceAudit::process_issue(17 << 8, false))->kind ==
          WorkloadIssueKind::capture_loss);
    observation["instrumentation_error"] = "workspace hook failed";
    const auto failed = PerformanceAudit::inspector_failure(observation);
    REQUIRE(failed);
    CHECK(failed->kind == WorkloadIssueKind::inspection_failure);
    CHECK(failed->reason == "workspace hook failed");
    CHECK(WorkloadIssue::prefer(failed, missing)->report() == failed->report());
    CHECK(WorkloadIssue::prefer(missing, failed)->report() == failed->report());
    observation.erase("instrumentation_error");
    observation["instrumentation_unavailable"] = nullptr;
    CHECK(PerformanceAudit::inspector_failure(observation)->kind ==
          WorkloadIssueKind::inspection_failure);
  }
  SECTION("observed progress") {
    browser["active_workspace_advances"] = 1;
    browser["last_workspace_mark"][5] = 46;
    CHECK_FALSE(PerformanceAudit::window_issue(active_stage, browser, capture));
  }
}

TEST_CASE("First visible source timing and analyzed feedback require the interval clock quality",
          perf_tags) {
  const bool estimated = GENERATE(false, true);
  const Json clock = estimated ? "estimated" : "confirmed";
  Json native{
    {"source_timestamp_to_visible_commit", {{"count", estimated ? 0 : 11}, {"overflow", false}}},
    {"estimated_source_timestamp_to_visible_commit",
     {{"count", estimated ? 13 : 0}, {"overflow", false}}},
    {"presented_analyzed_products", estimated ? 0 : 4},
    {"estimated_analyzed_products", estimated ? 6 : 0},
    {"overlapping_loss_reports", 0},
    {"invalid_display_clocks", 0}};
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
    for (const auto& side : pair)
      REQUIRE(PerformanceAudit::display_evidence(side, clock).at("coverage_complete") == true);
    pair[affected][issue] = 1;
    const auto incomplete = PerformanceAudit::display_evidence(pair[affected], clock);
    CHECK(incomplete.at("observed") == true);
    CHECK(incomplete.at("coverage_complete") == false);
    CHECK(incomplete.at(issue) == 1);
    CHECK(
        PerformanceAudit::display_evidence(pair[affected], "unavailable").at("coverage_complete") ==
        false);
    CHECK(PerformanceAudit::display_evidence(pair[1 - affected], clock).at("coverage_complete") ==
          true);
    return;
  }
  SECTION("legacy baseline leaves its native coverage unavailable") {
    CHECK(PerformanceAudit::display_evidence(nullptr, clock).is_null());
    CHECK(PerformanceAudit::display_evidence(native, clock).at("coverage_complete") == true);
    return;
  }
  SECTION("opposite-quality analyzed receipt") {
    std::swap(native["presented_analyzed_products"], native["estimated_analyzed_products"]);
  }
  SECTION("opposite-quality visible source sample") {
    std::swap(native["source_timestamp_to_visible_commit"],
              native["estimated_source_timestamp_to_visible_commit"]);
  }
  SECTION("visible source overflow") {
    native[estimated ? "estimated_source_timestamp_to_visible_commit"
                     : "source_timestamp_to_visible_commit"]["overflow"] = true;
  }
  CHECK(PerformanceAudit::display_evidence(native, clock).at("observed") == false);
}
}  // namespace mmltk::acceptance::wayland
