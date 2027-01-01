#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include "pch_std.h"
#include "pch_linux.h"
#include <catch2/catch_test_macros.hpp>
#include "pch_json.h"
#include "session.h"
#include "capture/studio_parity.h"
#include "test_support/process/environment_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "performance/performance_audit.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/media/capture/source_rate.h"
#include "backend/media/live/live_dispatch.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <cuda.h>
#include "controller/contracts/integration_control.h"
#include "controller/contracts/integration_scenarios.h"

namespace mmltk::acceptance::wayland {
namespace {
using Screen = controller::contracts::IntegrationScreenScenario;
using backend::media::capture::CaptureTransport;
using backend::media::capture::DesktopTransport;

bool transport_requested(const char* variable, auto route) {
  const auto* value = std::getenv(variable);
  return value && std::string_view(value) == frameworks::reflection::enum_name(route);
}

bool quiet_diagnostics_requested() {
  const auto* value = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_QUIET_DIAGNOSTICS");
  return value && std::string_view{value} == "1";
}
}  // namespace

std::vector<WaylandProfile> workflow_profiles(const std::string_view group, bool encoder_evidence) {
  std::vector<WaylandProfile> profiles{
    {"workflows"}, {"status-clipboard"}, {"workflows-oom"}, {"keypoints"}};
  // A skipped generator marks the entire application job skipped. Keep explicit scratch selections observable.
  if (encoder_evidence || group != "application")
    profiles.push_back({"scratch"});
  for (const auto entry : controller::contracts::integration_screen_scenarios())
    if (entry.value != Screen::Host)
      profiles.push_back({std::string{entry.name}, entry.value});
  if (!group.empty()) {
    std::erase_if(profiles, [group](const auto& profile) {
      if (group.starts_with("only:"))
        return profile.name != group.substr(5);
      if (group != "screen" && group != "application")
        throw std::invalid_argument("invalid Wayland workflow group");
      return profile.screen.has_value() != (group == "screen");
    });
    if (profiles.empty())
      throw std::invalid_argument("no Wayland workflow matches " + std::string(group));
  }
  return profiles;
}

void workspace_wayland_retained() {
  const bool prefer_copy = GENERATE(false, true);
  CAPTURE(prefer_copy);
  DYNAMIC_SECTION((prefer_copy ? "copy-preferred" : "direct")) {
    WaylandSession session{wayland_inputs(false),
                           TerminationMode::SignalInterrupt,
                           {"retained"},
                           true,
                           false,
                           true,
                           {},
                           true,
                           nullptr,
                           {},
                           prefer_copy};
    session.RunScenario("square", false, false, true);
    session.RunScenario("", false);
    session.RunScenario("wide", false);
    session.RunScenario("tall", false);
    session.RunScenario("semantics", false);
    session.RunScenario("copy", false);
    session.RunScenario("copy", false, true);
    session.RunScenario("rapid", true);
  }
}

void workspace_wayland_workflows() {
  const auto* group = std::getenv("MMLTK_WAYLAND_WORKFLOW_GROUP");
  const bool encoder_evidence = std::getenv("MMLTK_RFDETR_ENCODER_PRETRAINING_DIR") != nullptr;
  const auto profile = GENERATE_COPY(
      Catch::Generators::from_range(workflow_profiles(group ? group : "", encoder_evidence)));
  DYNAMIC_SECTION(profile.name) {
    if (profile.name == "scratch" && !encoder_evidence)
      SKIP("scratch rendered lifecycle requires explicit MMLTK_RFDETR_ENCODER_PRETRAINING_DIR");
    // Scratch inputs admit every supplied source through encoder_training_evidence
    // before WaylandSession launches its browser. Only absent opt-in skips.
    using backend::media::capture::SourceRate;
    const auto dma_rate = profile.screen == Screen::Dma
                              ? GENERATE(SourceRate{60000, 1001}, SourceRate{120, 1})
                              : SourceRate{};
    CAPTURE(dma_rate.numerator, dma_rate.denominator);
    const auto run = [&](SourceRate rate) {
      WaylandSession session{wayland_inputs(false),
                             TerminationMode::SignalInterrupt,
                             profile,
                             true,
                             profile.screen == Screen::Full,
                             true,
                             {},
                             false,
                             nullptr,
                             rate,
                             profile.name == "workflows"};
      session.RunScenario(profile.workflow_script(), true);
    };
    if (profile.screen == Screen::Full) {
      SECTION("shared-memory") {
        run({});
      }
      SECTION("dma-buf") {
        run({60000, 1001});
      }
    } else {
      run(dma_rate);
    }
  }
}

void workspace_wayland_dpi() {
  WaylandSession session{
    wayland_inputs(true), TerminationMode::SignalInterrupt, {"dpi"}, true, true};
  session.RunScenario("copy", false, false, true);
  session.RunScenario("copy", false, true);
  session.RunScenario("rapid", true, true);
}

void workspace_wayland_terminal() {
  const auto terminal = GENERATE(TerminationMode::WindowClose, TerminationMode::AbruptPeerLoss);
  WaylandSession session{wayland_inputs(true),
                         terminal,
                         {"terminal"},
                         true,
                         false,
                         true,
                         {},
                         terminal != TerminationMode::WindowClose};
  session.RunScenario("terminal", true);
}

void workspace_wayland_probe_recovery() {
  const std::string boundary = GENERATE("allocation", "reset", "begin", "end");
  const auto inputs = wayland_inputs(false);
  WaylandSession session{inputs,          TerminationMode::SignalInterrupt,
                         {"semantics"},   true,
                         false,           true,
                         boundary,        true,
                         &inputs->probe()};
  session.RunScenario("semantics", true);
}

void workspace_wayland_gdr() {
  if (!controller::contracts::workspace_integration_requested())
    SKIP("workspace Wayland integration requires the packaged hardware runner");
  if (!gdr_transport_available())
    SKIP("GDR hardware unavailable; focused packaged GDR coverage remains unverified");
  WaylandSession session{
    wayland_inputs(true), TerminationMode::SignalInterrupt, {"wide"}, true, false, false};
  session.RunScenario("wide", true);
}

void workspace_wayland_quiet() {
  const std::string profile = GENERATE("blocked", "quiet", "recover");
  DYNAMIC_SECTION(profile) {
    WaylandSession session{wayland_inputs(true),
                           TerminationMode::SignalInterrupt,
                           {profile},
                           quiet_diagnostics_requested(),
                           false,
                           true,
                           {},
                           false};
    session.RunScenario("quiet", true);
  }
}

TEST_CASE("workspace_wayland_retained",
          "[workspace_hardware][workspace_wayland_integration][retained]") {
  workspace_wayland_retained();
}

TEST_CASE("workspace_wayland_sparse",
          "[workspace_hardware][workspace_wayland_integration][sparse]") {
  WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, {"sparse"}};
  session.RunScenario("sparse", true);
}

TEST_CASE("workspace_wayland_workflows",
          "[workspace_hardware][workspace_wayland_integration][workflows]") {
  workspace_wayland_workflows();
}

TEST_CASE("workspace_wayland_studio_parity", "[.][studio_parity]") {
  REQUIRE(controller::contracts::workspace_integration_requested());
  studio::run();
}

TEST_CASE("workspace_wayland_screen_portal", "[.][interactive][screen_portal]") {
  REQUIRE(std::getenv("DBUS_SESSION_BUS_ADDRESS") != nullptr);
  const WaylandProfile profile{
    std::string{controller::contracts::integration_screen_name(Screen::Host)}};
  WaylandSession session{
    wayland_inputs(false), TerminationMode::SignalInterrupt, profile, true, false, true, {}, false};
  session.RunScenario(profile.name, true);
}

TEST_CASE("Strict desktop renders the admitted typed source",
          "[workspace_hardware][workspace_wayland_integration][typed_desktop]") {
  if (std::getenv("MMLTK_DESKTOP_TRANSPORT") &&
      !transport_requested("MMLTK_DESKTOP_TRANSPORT", DesktopTransport::DesktopVramDma))
    SKIP("An explicit comparison transport is selected");
  const auto name = frameworks::reflection::enum_name(DesktopTransport::DesktopVramDma);
  testsupport::ScopedEnvironmentVariable route("MMLTK_DESKTOP_TRANSPORT", name),
      attempt("MMLTK_QUALIFY_CAPTURE", name);
  const WaylandProfile profile{
    std::string{controller::contracts::integration_screen_name(Screen::Dma)}};
  WaylandSession session{wayland_inputs(false),
                         TerminationMode::SignalInterrupt,
                         profile,
                         true,
                         false,
                         true,
                         {},
                         true,
                         nullptr,
                         {60000, 1001}};
  session.RunScenario(profile.name, true);
}

TEST_CASE("workspace_wayland_performance",
          "[workspace_hardware][workspace_wayland_integration][performance][.benchmark]") {
  using backend::media::capture::SourceRate;
  const auto readers = [](SourceRate rate) {
    CAPTURE(rate.numerator, rate.denominator);
    nlohmann::json retained;
    if (transport_requested("MMLTK_CAPTURE_TRANSPORT", CaptureTransport::UsbVramDma) ||
        transport_requested("MMLTK_DESKTOP_TRANSPORT", DesktopTransport::DesktopVramDma)) {
      retained = {{"readers", nlohmann::json::array()},
                  {"verified_treatments", nlohmann::json::object()}};
      auto& verified = retained.at("verified_treatments");
      const auto selected = testsupport::configured_cuda_test_device();
      // USB custody is qualified for the selected destination. A companion
      // cannot silently change that physical route; desktop capture can select
      // either device through its separately admitted graphics connection.
      const auto count = testsupport::checked_cuda_device_count();
      const auto companions =
          transport_requested("MMLTK_CAPTURE_TRANSPORT", CaptureTransport::UsbVramDma) ? 1 : count;
      for (int offset = 0; offset < companions; ++offset) {
        // Peer finalization is a distinct measured operation. Preserve its proof,
        // then exercise the original three treatments on the display GPU too.
        testsupport::ScopedEnvironmentVariable device("MMLTK_CUDA_TEST_DEVICE",
                                                      std::to_string((selected + offset) % count));
        WaylandSession companion{wayland_inputs(false),
                                 TerminationMode::SignalInterrupt,
                                 {"retained-reader"},
                                 true,
                                 false,
                                 true,
                                 {},
                                 true,
                                 nullptr,
                                 rate};
        nlohmann::json reader;
        companion.RunPerformance(reader);
        CHECK(reader.at("complete") == true);
        for (const auto& [name, passed] : reader.at("verified_treatments").items())
          verified[name] = passed;
        retained.at("readers").push_back(std::move(reader));
        if (verified.value("direct_sample", false) && verified.value("final_output", false) &&
            verified.value("exclusive_edit", false))
          break;
      }
      retained["complete"] = verified.value("direct_sample", false) &&
                             verified.value("final_output", false) &&
                             verified.value("exclusive_edit", false);
      CHECK(retained.at("complete") == true);
    }
    return retained;
  };
  const auto run = [&](SourceRate rate, LiveBenchmark benchmark = {}) {
    CAPTURE(rate.numerator, rate.denominator);
    auto retained = readers(rate);
    WaylandSession session{wayland_inputs(false),
                           TerminationMode::SignalInterrupt,
                           {"performance"},
                           quiet_diagnostics_requested(),
                           false,
                           true,
                           {},
                           false,
                           nullptr,
                           rate,
                           false,
                           benchmark};
    session.RunPerformance(retained);
  };
  const auto camera = [&](LiveBenchmark benchmark = {}, bool readers_only = false) {
    const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
    if (!path || !*path) {
      if (PerformanceAudit::direct_requested())
        FAIL("Explicit camera treatment has no authorized MMLTK_LIVE_CAMERA_PATH");
      if (const auto* absent = std::getenv("MMLTK_CAMERA_ABSENCE"); absent && *absent) {
        WARN("Physical USB timing unmeasured. "
             << absent
             << ". No camera admission. Requires NVMe and production capture-path evidence.");
        return;
      }
      FAIL("No selected camera or positive camera prerequisite evidence");
    }
    if (PerformanceAudit::direct_requested()
            ? !PerformanceAudit::v4l2_camera_mode(path).contains("identity")
            : ::access(path, R_OK | W_OK) != 0) {
      const std::string reason = PerformanceAudit::direct_requested()
                                     ? "selected V4L2 camera has no observable physical USB "
                                       "identity before direct admission"
                                     : std::generic_category().message(errno);
      PerformanceAudit::unavailable({{"unavailable", reason}, {"camera", path}});
      FAIL("Selected camera unavailable: " << path << " (" << reason << ")");
    }
    if (readers_only)
      static_cast<void>(readers({}));
    else
      run({}, benchmark);
  };
  const auto desktop = [&](SourceRate rate) {
    testsupport::ScopedEnvironmentVariable no_camera("MMLTK_LIVE_CAMERA_PATH"),
        no_usb("MMLTK_CAPTURE_TRANSPORT"), no_comparison("MMLTK_COMPARE_USB");
    run(rate);
  };
  const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
  const auto* rate = std::getenv("MMLTK_WAYLAND_SCREEN_DMA_RATE");
  const auto selected = rate ? std::string_view(rate) : std::string_view{};
  REQUIRE(
      (selected.empty() || selected == "60000/1001" || selected == "120/1" || selected == "240/1"));
  const auto requested = selected == "240/1"   ? SourceRate{240, 1}
                         : selected == "120/1" ? SourceRate{120, 1}
                                               : SourceRate{60000, 1001};
  if (std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT")) {
    // Paired wrapper calls each own exactly one result file and one source.
    if (PerformanceAudit::direct_requested() || (path && *path && selected.empty()))
      camera();
    else
      desktop(selected.empty() ? SourceRate{} : requested);
    return;
  }
  // Focused retries keep both sides of each dispatch comparison together.
  const auto* selected_crops = std::getenv("MMLTK_WAYLAND_SELECTION_CROPS");
  REQUIRE((!selected_crops || std::string_view(selected_crops) == "1" ||
           std::string_view(selected_crops) == "3"));
  const auto crops_for_run = [selected_crops] {
    return selected_crops ? selected_crops : GENERATE("1", "3");
  };
  const auto resolution_for_run = [] {
    const auto* value = std::getenv("MMLTK_WAYLAND_SELECTION_RESOLUTION");
    if (!value)
      return GENERATE(312U, 384U);
    REQUIRE((std::string_view(value) == "312" || std::string_view(value) == "384"));
    return std::string_view(value) == "312" ? 312U : 384U;
  };
  if (!selected.empty()) {
    SECTION("selected DMA-BUF rate") {
      desktop(requested);
    }
  } else {
    SECTION("shared-memory") {
      testsupport::ScopedEnvironmentVariable shm(
          "MMLTK_DESKTOP_TRANSPORT", frameworks::reflection::enum_name(DesktopTransport::PipeWire));
      desktop({});
    }
    SECTION("dma-buf 60000/1001") {
      desktop({60000, 1001});
    }
    SECTION("dma-buf 120/1") {
      desktop({120, 1});
    }
    SECTION("dma-buf 240/1") {
      INFO("Optional faster comparison requires a granted 240/1 rate before admission");
      desktop({240, 1});
    }
    SECTION("1080p120 Seg Nano matched dispatch") {
      using Entry = backend::media::live::LiveDispatchComparison;
      const auto resolution = resolution_for_run();
      CAPTURE(resolution);
      testsupport::ScopedEnvironmentVariable no_camera("MMLTK_LIVE_CAMERA_PATH"),
          no_usb("MMLTK_CAPTURE_TRANSPORT"), no_comparison("MMLTK_COMPARE_USB");
      nlohmann::json engine, host;
      for (auto count : {1U, 3U}) {
        if (selected_crops && std::to_string(count) != selected_crops)
          continue;
        for (auto entry : {Entry::Host, Entry::Device}) {
          CAPTURE(count, entry);
          testsupport::ScopedEnvironmentVariable treatment(
              "MMLTK_LIVE_DISPATCH_COMPARISON", frameworks::reflection::enum_name(entry));
          WaylandSession session{wayland_inputs(false),
                                 TerminationMode::SignalInterrupt,
                                 {"performance"},
                                 quiet_diagnostics_requested(),
                                 false,
                                 true,
                                 {},
                                 false,
                                 nullptr,
                                 {120, 1},
                                 false,
                                 {resolution, count, entry}};
          nlohmann::json retained;
          session.RunPerformance(retained, host);
          if (entry == Entry::Host)
            host = session.dispatch_receipt();
          else {
            const auto& result = session.dispatch_receipt();
            REQUIRE(result.at("failed_parity") == false);
            if (result.at("comparison_qualified") != true)
              WARN("Device comparison unqualified. "
                   << result.at("result")
                   << ". Retained the separate host and device populations.");
          }
          if (engine.is_null())
            engine = session.engine_receipt();
          REQUIRE(engine == session.engine_receipt());
        }
      }
    }
    SECTION("dma-buf 120/1 matched crops") {
      const auto* crops = crops_for_run();
      const bool strict = GENERATE(false, true);
      CAPTURE(crops, strict);
      if (strict) {
        REQUIRE(cuInit(0) == CUDA_SUCCESS);
        const auto memory = frameworks::gpu::inspect_dma_exporter(0);
        INFO(memory.reason);
        REQUIRE(memory.state == frameworks::gpu::DmaState::CheckPending);
      }
      testsupport::ScopedEnvironmentVariable count("MMLTK_WAYLAND_SELECTION_CROPS", crops);
      const auto transport = strict ? DesktopTransport::DesktopVramDma : DesktopTransport::PipeWire;
      testsupport::ScopedEnvironmentVariable route("MMLTK_DESKTOP_TRANSPORT",
                                                   frameworks::reflection::enum_name(transport));
      if (strict) {
        testsupport::ScopedEnvironmentVariable attempt(
            "MMLTK_QUALIFY_CAPTURE", frameworks::reflection::enum_name(transport));
        desktop({120, 1});
      } else
        desktop({120, 1});
    }
  }
  SECTION("external HDMI") {
    const auto* crops = crops_for_run();
    CAPTURE(crops);
    testsupport::ScopedEnvironmentVariable count("MMLTK_WAYLAND_SELECTION_CROPS", crops);
    camera();
  }
  if (transport_requested("MMLTK_CAPTURE_TRANSPORT", CaptureTransport::UsbVramDma)) {
    SECTION("external HDMI retained readers") {
      camera({}, true);
    }
  }
  SECTION("external HDMI Seg Nano three crops") {
    using Entry = backend::media::live::LiveDispatchComparison;
    const auto resolution = resolution_for_run();
    CAPTURE(resolution);
    testsupport::ScopedEnvironmentVariable treatment(
        "MMLTK_LIVE_DISPATCH_COMPARISON", frameworks::reflection::enum_name(Entry::Host));
    camera({resolution, 3, Entry::Host});
  }
}

TEST_CASE("workspace_wayland_dpi", "[workspace_hardware][workspace_wayland_integration][dpi]") {
  workspace_wayland_dpi();
}

TEST_CASE("workspace_wayland_terminal",
          "[workspace_hardware][workspace_wayland_integration][terminal]") {
  workspace_wayland_terminal();
}

TEST_CASE("workspace_wayland_probe_recovery",
          "[workspace_hardware][workspace_wayland_integration][probe_recovery]") {
  workspace_wayland_probe_recovery();
}

TEST_CASE("workspace_wayland_gdr", "[workspace_hardware][workspace_wayland_integration][gdr]") {
  workspace_wayland_gdr();
}

TEST_CASE("workspace_wayland_quiet", "[workspace_hardware][workspace_wayland_integration][quiet]") {
  workspace_wayland_quiet();
}
}  // namespace mmltk::acceptance::wayland
