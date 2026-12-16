#include <catch2/generators/catch_generators.hpp>
#include <cstdlib>
#include <cerrno>
#include <system_error>
#include <unistd.h>
#include <string>
#include <string_view>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include "session.h"
#include "src/test_support/environment_test_utils.hpp"
#include "performance_audit.h"
#include "src/backend/media/capture/capture_transport.h"
#include "src/backend/media/capture/source_rate.h"
#include "src/backend/media/live/live_dispatch.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include <cuda.h>
#include "src/controller/contracts/integration_control.h"
namespace mmltk::acceptance::wayland {
namespace {
using backend::media::capture::CaptureTransport;
using backend::media::capture::DesktopTransport;
bool transport_requested(const char* variable, auto route) {
 const auto* value = std::getenv(variable);
 return value && std::string_view(value) == frameworks::reflection::enum_name(route);
}
}  // namespace
void workspace_wayland_retained() {
 const bool prefer_copy = GENERATE(false, true);
 CAPTURE(prefer_copy);
 DYNAMIC_SECTION((prefer_copy ? "copy-preferred" : "direct")) {
  WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, "retained", true, false, true, {}, true, nullptr, {}, prefer_copy};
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
 const std::string profile =
  GENERATE("workflows", "status-clipboard", "workflows-oom", "keypoints", "scratch", "live-screen", "live-screen-masks", "live-screen-dma", "live-screen-permission", "live-screen-refused");
 DYNAMIC_SECTION(profile) {
  if (profile == "scratch" && !std::getenv("MMLTK_RFDETR_ENCODER_PRETRAINING_DIR")) SKIP("scratch rendered lifecycle requires explicit MMLTK_RFDETR_ENCODER_PRETRAINING_DIR");
  // Scratch inputs admit every supplied source through encoder_training_evidence
  // before WaylandSession launches its browser. Only absent opt-in skips.
  using backend::media::capture::SourceRate;
  const auto dma_rate = profile == "live-screen-dma" ? GENERATE(SourceRate{60000, 1001}, SourceRate{120, 1}) : SourceRate{};
  CAPTURE(dma_rate.numerator, dma_rate.denominator);
  const auto run = [&](SourceRate rate) {
   WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, profile, true, profile == "live-screen", true, {}, false, nullptr, rate, profile == "workflows"};
   session.RunScenario(profile == "keypoints" || profile == "scratch" || profile.starts_with("live-screen") ? profile : "workflows", true);
  };
  if (profile == "live-screen") {
   SECTION("shared-memory") { run({}); }
   SECTION("dma-buf") { run({60000, 1001}); }
  } else {
   run(dma_rate);
  }
 }
}
void workspace_wayland_dpi() {
 WaylandSession session{wayland_inputs(true), TerminationMode::SignalInterrupt, "dpi", true, true};
 session.RunScenario("copy", false, false, true);
 session.RunScenario("copy", false, true);
 session.RunScenario("rapid", true, true);
}
void workspace_wayland_terminal() {
 const auto terminal = GENERATE(TerminationMode::WindowClose, TerminationMode::AbruptPeerLoss);
 WaylandSession session{wayland_inputs(true), terminal, "terminal", true, false, true, {}, terminal != TerminationMode::WindowClose};
 session.RunScenario("terminal", true);
}
void workspace_wayland_probe_recovery() {
 const std::string boundary = GENERATE("allocation", "reset", "begin", "end");
 const auto inputs = wayland_inputs(false);
 WaylandSession session{inputs, TerminationMode::SignalInterrupt, "semantics", true, false, true, boundary, true, &inputs->probe()};
 session.RunScenario("semantics", true);
}
void workspace_wayland_gdr() {
 if (!controller::contracts::workspace_integration_requested()) SKIP("workspace Wayland integration requires the packaged hardware runner");
 if (!gdr_transport_available()) SKIP("GDR hardware unavailable; focused packaged GDR coverage remains unverified");
 WaylandSession session{wayland_inputs(true), TerminationMode::SignalInterrupt, "wide", true, false, false};
 session.RunScenario("wide", true);
}
void workspace_wayland_quiet() {
 const std::string profile = GENERATE("blocked", "quiet", "recover");
 DYNAMIC_SECTION(profile) {
  const char* const diagnostics = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_QUIET_DIAGNOSTICS");
  const bool logging = diagnostics && std::string_view{diagnostics} == "1";
  WaylandSession session{wayland_inputs(true), TerminationMode::SignalInterrupt, profile, logging, false, true, {}, false};
  session.RunScenario("quiet", true);
 }
}
TEST_CASE("workspace_wayland_retained", "[workspace_hardware][workspace_wayland_integration][retained]") { workspace_wayland_retained(); }
TEST_CASE("workspace_wayland_sparse", "[workspace_hardware][workspace_wayland_integration][sparse]") {
 WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, "sparse"};
 session.RunScenario("sparse", true);
}
TEST_CASE("workspace_wayland_workflows", "[workspace_hardware][workspace_wayland_integration][workflows]") { workspace_wayland_workflows(); }
TEST_CASE("workspace_wayland_screen_portal", "[.][interactive][screen_portal]") {
 REQUIRE(std::getenv("DBUS_SESSION_BUS_ADDRESS") != nullptr);
 WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, "live-screen-host", true, false, true, {}, false};
 session.RunScenario("live-screen-host", true);
}
TEST_CASE("Strict desktop renders the admitted typed source", "[workspace_hardware][workspace_wayland_integration][typed_desktop]") {
 if (std::getenv("MMLTK_DESKTOP_TRANSPORT") && !transport_requested("MMLTK_DESKTOP_TRANSPORT", DesktopTransport::DesktopVramDma)) SKIP("An explicit comparison transport is selected");
 const auto name = frameworks::reflection::enum_name(DesktopTransport::DesktopVramDma);
 testsupport::ScopedEnvironmentVariable route("MMLTK_DESKTOP_TRANSPORT", name), attempt("MMLTK_QUALIFY_CAPTURE", name);
 WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, "live-screen-dma", true, false, true, {}, true, nullptr, {60000, 1001}};
 session.RunScenario("live-screen-dma", true);
}
TEST_CASE("workspace_wayland_performance", "[workspace_hardware][workspace_wayland_integration][performance]") {
 using backend::media::capture::SourceRate;
 const auto run = [](SourceRate rate) {
  CAPTURE(rate.numerator, rate.denominator);
  nlohmann::json retained;
  if (transport_requested("MMLTK_CAPTURE_TRANSPORT", CaptureTransport::UsbVramDma) || transport_requested("MMLTK_DESKTOP_TRANSPORT", DesktopTransport::DesktopVramDma)) {
   WaylandSession companion{wayland_inputs(false), TerminationMode::SignalInterrupt, "retained-reader", true, false, true, {}, true, nullptr, rate};
   companion.RunPerformance(retained);
  }
  WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, "performance", false, false, true, {}, false, nullptr, rate};
  session.RunPerformance(retained);
 };
 const auto camera = [&] {
  const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
  if (!path || !*path) {
   if (PerformanceAudit::direct_requested()) FAIL("Explicit camera treatment has no authorized MMLTK_LIVE_CAMERA_PATH");
   if (const auto* absent = std::getenv("MMLTK_CAMERA_ABSENCE"); absent && *absent) {
    WARN("Physical USB timing unmeasured. " << absent << ". No camera admission. Requires NVMe and production capture-path evidence.");
    return;
   }
   FAIL("No selected camera or positive camera prerequisite evidence");
  }
  if (PerformanceAudit::direct_requested() ? !PerformanceAudit::v4l2_camera_mode(path).contains("identity") : ::access(path, R_OK | W_OK) != 0) {
   const std::string reason = PerformanceAudit::direct_requested() ? "selected V4L2 camera has no observable physical USB identity before direct admission" : std::generic_category().message(errno);
   PerformanceAudit::unavailable({{"unavailable", reason}, {"camera", path}});
   FAIL("Selected camera unavailable: " << path << " (" << reason << ")");
  }
  run({});
 };
 const auto desktop = [&](SourceRate rate) {
  testsupport::ScopedEnvironmentVariable no_camera("MMLTK_LIVE_CAMERA_PATH"), no_usb("MMLTK_CAPTURE_TRANSPORT"), no_comparison("MMLTK_COMPARE_USB");
  run(rate);
 };
 const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
 const auto* rate = std::getenv("MMLTK_WAYLAND_SCREEN_DMA_RATE");
 const auto selected = rate ? std::string_view(rate) : std::string_view{};
 REQUIRE((selected.empty() || selected == "60000/1001" || selected == "120/1" || selected == "240/1"));
 const auto requested = selected == "240/1" ? SourceRate{240, 1} : selected == "120/1" ? SourceRate{120, 1} : SourceRate{60000, 1001};
 if (std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT")) {
  // Paired wrapper calls each own exactly one result file and one source.
  if (PerformanceAudit::direct_requested() || (path && *path && selected.empty()))
   camera();
  else
   desktop(selected.empty() ? SourceRate{} : requested);
  return;
 }
 if (!selected.empty()) {
  SECTION("selected DMA-BUF rate") { desktop(requested); }
 } else {
  SECTION("shared-memory") {
   testsupport::ScopedEnvironmentVariable shm("MMLTK_DESKTOP_TRANSPORT", frameworks::reflection::enum_name(DesktopTransport::PipeWire));
   desktop({});
  }
  SECTION("dma-buf 60000/1001") { desktop({60000, 1001}); }
  SECTION("dma-buf 120/1") { desktop({120, 1}); }
  SECTION("dma-buf 240/1") {
   INFO("Optional faster comparison requires a granted 240/1 rate before admission");
   desktop({240, 1});
  }
  SECTION("1080p120 Seg Nano matched dispatch") {
   using Entry = backend::media::live::LiveDispatchComparison;
   const auto resolution = GENERATE(312U, 384U);
   CAPTURE(resolution);
   testsupport::ScopedEnvironmentVariable no_camera("MMLTK_LIVE_CAMERA_PATH"), no_usb("MMLTK_CAPTURE_TRANSPORT"), no_comparison("MMLTK_COMPARE_USB");
   nlohmann::json engine, host;
   for (auto count : {1U, 3U})
    for (auto entry : {Entry::Host, Entry::Device}) {
     CAPTURE(count, entry);
     testsupport::ScopedEnvironmentVariable treatment("MMLTK_LIVE_DISPATCH_COMPARISON", frameworks::reflection::enum_name(entry));
     WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, "performance", false, false, true, {}, false, nullptr, {120, 1}, false, {resolution, count, entry}};
     nlohmann::json retained;
     session.RunPerformance(retained, host);
     if (entry == Entry::Host)
      host = session.dispatch_receipt();
     else {
      const auto& result = session.dispatch_receipt();
      REQUIRE(result.at("failed_parity") == false);
      if (result.at("comparison_qualified") != true) WARN("Device comparison unqualified. " << result.at("result") << ". Retained the separate host and device populations.");
     }
     if (engine.is_null()) engine = session.engine_receipt();
     REQUIRE(engine == session.engine_receipt());
    }
  }
  SECTION("dma-buf 120/1 matched crops") {
   const auto* crops = GENERATE("1", "3");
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
   testsupport::ScopedEnvironmentVariable route("MMLTK_DESKTOP_TRANSPORT", frameworks::reflection::enum_name(transport));
   if (strict) {
    testsupport::ScopedEnvironmentVariable attempt("MMLTK_QUALIFY_CAPTURE", frameworks::reflection::enum_name(transport));
    desktop({120, 1});
   } else
    desktop({120, 1});
  }
 }
 SECTION("external HDMI") {
  const auto* crops = GENERATE("1", "3");
  CAPTURE(crops);
  testsupport::ScopedEnvironmentVariable count("MMLTK_WAYLAND_SELECTION_CROPS", crops);
  camera();
 }
}
TEST_CASE("workspace_wayland_dpi", "[workspace_hardware][workspace_wayland_integration][dpi]") { workspace_wayland_dpi(); }
TEST_CASE("workspace_wayland_terminal", "[workspace_hardware][workspace_wayland_integration][terminal]") { workspace_wayland_terminal(); }
TEST_CASE("workspace_wayland_probe_recovery", "[workspace_hardware][workspace_wayland_integration][probe_recovery]") { workspace_wayland_probe_recovery(); }
TEST_CASE("workspace_wayland_gdr", "[workspace_hardware][workspace_wayland_integration][gdr]") { workspace_wayland_gdr(); }
TEST_CASE("workspace_wayland_quiet", "[workspace_hardware][workspace_wayland_integration][quiet]") { workspace_wayland_quiet(); }
}  // namespace mmltk::acceptance::wayland
