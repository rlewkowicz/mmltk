#include <catch2/generators/catch_generators.hpp>
#include <cstdlib>
#include <cerrno>
#include <system_error>
#include <unistd.h>
#include <string>
#include <string_view>
#include <catch2/catch_test_macros.hpp>
#include "session.h"
#include "performance_audit.h"
#include "src/controller/contracts/integration_control.h"
namespace mmltk::acceptance::wayland {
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
 const std::string profile = GENERATE("workflows", "status-clipboard", "workflows-oom", "keypoints", "scratch", "live-screen", "live-screen-masks", "live-screen-dma", "live-screen-permission");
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
TEST_CASE("workspace_wayland_performance", "[workspace_hardware][workspace_wayland_integration][performance]") {
 const char* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
 const bool camera = path && *path;
 if (camera && (PerformanceAudit::direct_requested() ? !PerformanceAudit::v4l2_camera_mode(path).contains("identity") : ::access(path, R_OK | W_OK) != 0)) {
  const std::string reason = PerformanceAudit::direct_requested() ? "selected V4L2 camera has no observable physical USB identity before direct admission" : std::generic_category().message(errno);
  PerformanceAudit::unavailable({{"unavailable", reason}, {"camera", path}});
  SKIP("Camera unavailable: " << path << " (" << reason << ")");
 }
 using backend::media::capture::SourceRate;
 const auto run = [&](SourceRate rate) {
  CAPTURE(rate.numerator, rate.denominator);
  WaylandSession session{wayland_inputs(false), TerminationMode::SignalInterrupt, "performance", false, false, true, {}, false, nullptr, rate};
  session.RunPerformance();
 };
 if (const char* rate = std::getenv("MMLTK_WAYLAND_SCREEN_DMA_RATE")) {
  REQUIRE_FALSE(camera);
  const std::string_view value(rate);
  REQUIRE((value == "60000/1001" || value == "120/1"));
  run(value == "120/1" ? SourceRate{120, 1} : SourceRate{60000, 1001});
 } else if (camera || std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT")) {
  run({});
 } else {
  SECTION("shared-memory") { run({}); }
  SECTION("dma-buf 60000/1001") { run({60000, 1001}); }
  SECTION("dma-buf 120/1") { run({120, 1}); }
 }
}
TEST_CASE("workspace_wayland_dpi", "[workspace_hardware][workspace_wayland_integration][dpi]") { workspace_wayland_dpi(); }
TEST_CASE("workspace_wayland_terminal", "[workspace_hardware][workspace_wayland_integration][terminal]") { workspace_wayland_terminal(); }
TEST_CASE("workspace_wayland_probe_recovery", "[workspace_hardware][workspace_wayland_integration][probe_recovery]") { workspace_wayland_probe_recovery(); }
TEST_CASE("workspace_wayland_gdr", "[workspace_hardware][workspace_wayland_integration][gdr]") { workspace_wayland_gdr(); }
TEST_CASE("workspace_wayland_quiet", "[workspace_hardware][workspace_wayland_integration][quiet]") { workspace_wayland_quiet(); }
}  // namespace mmltk::acceptance::wayland
