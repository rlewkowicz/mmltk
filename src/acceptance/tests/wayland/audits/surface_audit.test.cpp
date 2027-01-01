#include "pch_std.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "pch_json.h"
#include "audit_facts.h"
#include "browser_audit.h"
#include "native_audit.h"
#include "capture/screen_audit.h"
#include "surface_audit.h"
#include "backend/ml/runtime/analysis_terminal.h"
#include "controller/contracts/diagnostic_context.h"
#include "controller/contracts/visual_source.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "test_support/filesystem_test_utils.hpp"

namespace {
using Json = nlohmann::json;
}  // namespace

namespace mmltk::acceptance::wayland {
constexpr std::uint64_t arena_high = 11U, arena_low = 12U;

[[nodiscard]] Json native_surface_record(const char* event, const std::uint64_t low = arena_low) {
  const std::string_view name{event};
  const bool copying = name.starts_with("presentation.source_borrow.") ||
                       name == "presentation.source.read_submitted";
  const bool source_control = name.starts_with("presentation.source.") && !copying;
  return {
    {"kind", "gui_runtime"},
    {"event", event},
    {"sequence", 7U},
    {"surface_high", arena_high},
    {"surface_low", source_control ? low + 1000U : low},
    {"selection_generation", 19U},
    {"frame_revision", 23U},
    {"capacity_width", 64U},
    {"capacity_height", 32U},
    {"condition", 2U},
    {"outcome", name == "presentation.source.read_submitted" ? 0U : 1U},
    {"value", copying ? 0U : 1U},
    {"source_revision", 23U},
    {"source_session", 1U},
    {"source_width", 64U},
    {"source_height", 32U},
    {"workspace_source_high", arena_high},
    {"workspace_source_low", low + 1000U},
    {"workspace_allocation", low + 2000U},
    {"workspace_bytes", 8192U},
    {"workspace_pitch", 256U},
    {"workspace_width", 64U},
    {"workspace_height", 32U},
    {"direct_sampling", false},
    {"allocation_generation", 7U},
    {"presentation_revision", copying ? 0U : 1U},
    {"transfer_sequence", copying ? 0U : 1U},
    {"metadata_bytes", 128U},
    {"metadata_fingerprint", "819de48387b34f29"},
    {"timeline_ready", copying ? 0U : 1U},
    {"trace_id", 31U},
    {"span_id", 31U},
    {"span_outcome", static_cast<std::uint64_t>(
                         std::string_view{event}.ends_with(".completed")
                             ? mmltk::controller::contracts::DiagnosticSpanOutcome::Success
                             : mmltk::controller::contracts::DiagnosticSpanOutcome::Unspecified)}};
}

[[nodiscard]] Json browser_surface_record(const char* event, const std::uint64_t low = arena_low,
                                          const bool direct = false) {
  const std::string_view name{event};
  static std::uint64_t next_draw = 0U;
  static std::unordered_map<std::uint64_t, std::uint64_t> current_draw;
  if (name == "iced.surface.sample_draw_selected")
    current_draw[low] = ++next_draw;
  const auto arena = SurfaceAudit::identity(arena_high, low);
  const auto source = SurfaceAudit::identity(arena_high, low + 1000U);
  return {{"event", event},
          {"draw_identity", current_draw[low]},
          {"surface", name.starts_with("firefox.workspace.source.") ? source : arena},
          {"source", source},
          {"arena", arena},
          {"workspace_allocation", low + 2000U},
          {"command_buffer", "0x3"},
          {"copy_width", direct ? 0U : 64U},
          {"copy_height", direct ? 0U : 32U},
          {"copy_layer", 0U},
          {"direct_sampling", direct},
          {"layer", 0U},
          {"slot", 0U},
          {"content_session", 1U},
          {"content_sequence", 23U},
          {"content_width", 64U},
          {"content_height", 32U},
          {"transfer_sequence", 1U},
          {"metadata_bytes", 128U},
          {"metadata_fingerprint", "819de48387b34f29"},
          {"timeline_ready", 1U},
          {"timeline_release", 2U},
          {"requested_surface", arena},
          {"width", 64U},
          {"height", 32U},
          {"frame_revision", 23U},
          {"presentation_revision", 1U},
          {"outcome", "claimed"}};
}

[[nodiscard]] Json release_only_record(const char* event) {
  auto record = browser_surface_record(event);
  record.erase("layer");
  record.erase("slot");
  return record;
}

void complete_surface_draw(SurfaceAudit& audit) {
  for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded",
                            "iced.surface.draw_submitted", "iced.frame.draw_settled"})
    audit.browser(browser_surface_record(event));
}

void retire_surface_source(SurfaceAudit& audit) {
  for (const auto* event : {"presentation.source.withdrawal", "presentation.source.retirement"})
    audit.native(native_surface_record(event));
  for (const auto* event :
       {"firefox.workspace.source.withdrawal", "firefox.workspace.source.retired"})
    audit.browser(browser_surface_record(event));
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

constexpr std::array native_surface_events{"presentation.arena.advertised",
                                           "presentation.admission.enqueued",
                                           "presentation.admission.written",
                                           "presentation.import.outcome",
                                           "presentation.source.admission.enqueued",
                                           "presentation.source.admission.written",
                                           "presentation.source.ready",
                                           "presentation.source_borrow.started",
                                           "presentation.source_borrow.completed",
                                           "presentation.source.read_submitted",
                                           "presentation.ready_sync.started",
                                           "presentation.ready_sync.completed",
                                           "presentation.frame.edge",
                                           "presentation.release_wait.started",
                                           "presentation.release_wait.completed",
                                           "presentation.active.withdrawal",
                                           "presentation.retirement"};
constexpr std::array browser_surface_events{"firefox.workspace.admitted",
                                            "iced.surface.texture_create",
                                            "firefox.workspace.claim_outcome",
                                            "firefox.workspace.registry_inserted",
                                            "firefox.workspace.import_ready_emitted",
                                            "firefox.workspace.ready",
                                            "firefox.workspace.source.admitted",
                                            "firefox.workspace.source.claim_outcome",
                                            "firefox.workspace.source.ready",
                                            "firefox.workspace.frame_forwarded",
                                            "firefox.workspace.frame_dispatched",
                                            "firefox.workspace.copy_completed",
                                            "iced.surface.sample_acquired",
                                            "iced.surface.sample_draw_selected",
                                            "iced.surface.draw_encoded",
                                            "iced.surface.draw_submitted",
                                            "iced.frame.draw_settled",
                                            "firefox.workspace.withdrawal",
                                            "iced.frame.sample_released",
                                            "iced.surface.texture_destroyed",
                                            "firefox.workspace.retired"};
constexpr std::size_t browser_live_stages = 17U;

namespace {
void replay_native(SurfaceAudit& audit, std::size_t first = 0U,
                   std::size_t end = native_surface_events.size()) {
  for (; first < end; ++first)
    audit.native(native_surface_record(native_surface_events[first]));
}

void replay_browser(SurfaceAudit& audit, std::size_t first = 0U,
                    std::size_t end = browser_surface_events.size(), std::uint64_t low = arena_low,
                    bool direct = false) {
  for (; first < end; ++first)
    audit.browser(browser_surface_record(browser_surface_events[first], low, direct));
}
}  // namespace

TEST_CASE("Persistent screen audits retain exact sampled draws and physical capacity retries",
          kAuditTags) {
  SurfaceAudit audit;
  audit.stream_history = true;
  // Keep the same callbacks for two publications in an ordinary resident audit.
  SurfaceAudit resident;
  bool observe_resident = true;
  ScreenAudit screen;
  BrowserAudit frontend;
  frontend.retain_surface_reports = false;
  constexpr auto control = "workflow.visual.workspace";
  constexpr auto content_session =
      controller::presentation_source_session(controller::PresentationSourceKind::Live);
  constexpr std::uint64_t count = kAcceptanceRecordLimit + 64;
  constexpr unsigned accepted = 3;
  const auto sampled = [&](std::uint64_t frame) {
    return frame == 2 || frame == count;
  };
  const auto id = SurfaceAudit::identity(arena_high, arena_low);
  std::size_t peak_resident = 0;
  const auto measure_history = [&] {
    const auto& state = audit.surfaces.at(id);
    peak_resident = std::max(
        peak_resident, state.source_steps.size() + state.reads.size() +
                           state.failed_source_operations.size() + state.publication_steps.size() +
                           state.failed_publications.size() + state.ended_spans.size() +
                           state.publications.size() + state.transfers.size() +
                           state.receipts.size() + state.custody.size() + state.samples.size() +
                           state.draw_indices.size() + audit.draws.size());
  };
  const auto consume_native = [&](const Json& record) {
    frontend.consume_native_gpu(record);
    screen.native(record);
    audit.native(record);
    measure_history();
    if (observe_resident)
      resident.native(record);
  };
  const auto consume_browser = [&](const Json& record) {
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
  for (std::size_t i = 0; i < 7; ++i)
    consume_native(native_surface_record(native_surface_events[i]));
  for (std::size_t i = 0; i < 9; ++i)
    consume_browser(browser_surface_record(browser_surface_events[i]));
  const auto native_record = [&](std::uint64_t frame, unsigned attempt, std::size_t stage,
                                 bool failed = false) {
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
    if (failed)
      record["span_outcome"] =
          std::to_underlying(controller::contracts::DiagnosticSpanOutcome::Exception);
    return record;
  };
  const auto browser_record = [&](std::uint64_t frame, const char* event) {
    auto record = std::string_view(event).contains("release_only") ? release_only_record(event)
                                                                   : browser_surface_record(event);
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
  const auto path = logs / "application.log";
  std::ofstream application{path};
  application << Json{{"event", "live.screen.format"},
                      {"session", 41U},
                      {"format_epoch", 1U},
                      {"dma", false},
                      {"fourcc", 23U}}
              << '\n';
  const auto producer = [&](std::uint64_t frame) {
    // Closed failed borrows and ready synchronizations coexist with a
    // replaceable first offer, then the physical transfer actually acquired.
    for (unsigned attempt = 0; attempt <= accepted; ++attempt) {
      const std::size_t end = attempt == 0   ? 8
                              : attempt == 1 ? 11
                              : attempt == 2 ? 12
                              : frame == 1   ? 13
                                             : 14;
      for (std::size_t stage = 7; stage <= end; ++stage)
        consume_native(native_record(frame, attempt, stage, attempt < 2 && stage == end));
    }
    consume_native({{"owner", "live"},
                    {"event", "frame.completed"},
                    {"sequence", frame},
                    {"detail", 41U},
                    {"value", frame}});
    application << Json{{"event", "live.screen.delivered"},
                        {"session", 41U},
                        {"sequence", frame},
                        {"physical_generation", 1U},
                        {"format_epoch", 1U}}
                << '\n'
                << Json{{"event", "live.screen.input"},
                        {"session", 41U},
                        {"frame", frame},
                        {"preview", false},
                        {"sequence", frame},
                        {"physical_generation", 1U},
                        {"format_epoch", 1U},
                        {"fourcc", 23U},
                        {"transport", "shm"}}
                << '\n'
                << Json{{"event", "live.screen.transfer"},
                        {"session", 41U},
                        {"frame", frame},
                        {"stage", "settle"},
                        {"code", 0}}
                << '\n'
                << Json{{"event", "live.screen.published"},
                        {"session", 41U},
                        {"frame", frame},
                        {"revision", frame},
                        {"generation", 0U},
                        {"committed_ns", frame + 100}}
                << '\n';
  };
  const auto receiver = [&](std::uint64_t frame) {
    if (frame % 257 == 0) {
      consume_browser(browser_record(frame, "firefox.workspace.release_only_submitted"));
      consume_browser(browser_record(frame, "firefox.workspace.release_only_completed"));
      return;
    }
    // Frame 101 is dispatched and released before Iced acquires its metadata.
    for (std::size_t stage = 9; stage <= (frame == 101 ? 11U : 12U); ++stage)
      consume_browser(browser_record(frame, browser_surface_events[stage]));
    if (frame == 100) {
      for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded",
                                "iced.frame.draw_abandoned"})
        consume_browser(browser_record(frame, event));
    }
    if (sampled(frame) || frame % 256 == 0) {
      for (std::size_t stage = 13; stage < browser_live_stages; ++stage)
        consume_browser(browser_record(frame, browser_surface_events[stage]));
      if (sampled(frame))
        consume_browser({{"event", "integration.screen.draw"},
                         {"stage", "Applied"},
                         {"control", control},
                         {"input", frame},
                         {"product", frame},
                         {"session", 41U},
                         {"presentation", frame},
                         {"graphics", browser_record(frame, "")}});
    }
    consume_browser(browser_record(frame, "iced.frame.sample_released"));
    for (const auto& [event, detail] :
         {std::pair{"integration.surface_draw", "draw"},
          std::pair{"integration.surface_draw", "redraw"},
          std::pair{"integration.surface_draw_ordinal", ""},
          std::pair{"integration.surface_scale", ""},
          std::pair{"integration.surface_geometry", "shader-viewport"},
          std::pair{"integration.surface_container", "rendered-contain-container"},
          std::pair{"integration.surface_content", "exported-native-frame"}}) {
      consume_browser(
          {{"event", event}, {"detail", detail}, {"a", frame}, {"b", frame}, {"c", 1U}, {"d", 1U}});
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
      if (!audit.failure.empty())
        FAIL(audit.failure);
    }
    if (first) {
      CHECK((browser_first ? state.archived_missing_transfers : state.archived_missing_receipts) >
            0);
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
  consume_browser(
      {{"event", "firefox.workspace.channel_terminal"}, {"terminal", "protocol_failure"}});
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
    if (stage == 12)
      CHECK(retried.evidence_settled());
  }
  CHECK_FALSE(retried.evidence_settled());
  // Both audits must report the same failure on each independent late callback.
  const auto rejects = [&](auto observe, const Json& record) {
    auto late = audit;
    auto memory = resident;
    (late.*observe)(record);
    (memory.*observe)(record);
    REQUIRE_FALSE(memory.failure.empty());
    CHECK(late.failure == memory.failure);
  };
  rejects(&SurfaceAudit::native, native_record(100, accepted, 14));  // duplicate closed release
  rejects(&SurfaceAudit::native,
          native_record(100, accepted, 14, true));            // failed physical release
  rejects(&SurfaceAudit::native, native_record(100, 0, 8));   // successful end after failed borrow
  rejects(&SurfaceAudit::native, native_record(100, 1, 11));  // successful end after failed ready
  rejects(&SurfaceAudit::native, native_record(100, 2, 12));  // duplicate initial offer
  auto changed = native_record(100, 2, 13);
  changed["workspace_allocation"] = 99U;
  rejects(&SurfaceAudit::native, changed);
  auto wrong = browser_record(100, "firefox.workspace.copy_completed");
  wrong["transfer_sequence"] = 100U * 4 + 2;
  rejects(&SurfaceAudit::browser, wrong);
  rejects(&SurfaceAudit::browser, browser_record(101, "iced.frame.sample_released"));
  rejects(&SurfaceAudit::browser, browser_record(100, "iced.surface.sample_draw_selected"));
}

auto record_source_transfer(SurfaceAudit& audit, const bool acquired = true,
                            const bool direct = false) {
  const auto native = direct_native_records(audit, direct);
  for (std::size_t stage = 0U; stage < (acquired ? 15U : 13U); ++stage)
    native(native_surface_events[stage]);
  replay_browser(audit, 0U, 9U, 12U, direct);
  return native;
}

void record_unsettled_source_read(SurfaceAudit& audit, const bool direct, const bool dispatched) {
  record_source_transfer(audit, false, direct);
  for (std::size_t stage = 9U; stage < browser_live_stages; ++stage) {
    const std::string_view event{browser_surface_events[stage]};
    if (event == "firefox.workspace.copy_completed" ||
        (!dispatched && event == "firefox.workspace.frame_dispatched"))
      continue;
    audit.browser(browser_surface_record(browser_surface_events[stage], 12U, direct));
  }
}

void record_receiver_withdrawal(SurfaceAudit& audit) {
  replay_browser(audit, 0U, 6U);
  audit.browser(browser_surface_record("iced.surface.pending_discarded"));
  audit.browser(browser_surface_record("firefox.workspace.withdrawal"));
  audit.browser(browser_surface_record("iced.surface.import_dropped"));
  replay_browser(audit, 19U);
}

TEST_CASE("unsampled arena retirement joins native and Firefox physical ownership", kAuditTags) {
  const std::string fault = GENERATE(
      "complete", "native-admission", "browser-admission", "dimensions", "native-withdrawal",
      "browser-withdrawal", "native-retirement", "browser-retirement", "failed-retirement");
  CAPTURE(fault);
  SurfaceAudit audit;
  for (std::size_t stage = 0U; stage < 4U; ++stage)
    if (fault != "native-admission" || stage != 2U)
      audit.native(native_surface_record(native_surface_events[stage]));
  for (std::size_t stage = 0U; stage < 6U; ++stage) {
    if (stage == 1U || (fault == "browser-admission" && stage == 4U))
      continue;
    auto record = browser_surface_record(browser_surface_events[stage]);
    if (fault == "dimensions")
      record["width"] = 65U;
    audit.browser(record);
  }
  if (fault != "native-withdrawal")
    audit.native(native_surface_record("presentation.candidate.withdrawal"));
  if (fault != "browser-withdrawal")
    audit.browser(browser_surface_record("firefox.workspace.drop_received"));
  if (fault != "native-retirement") {
    auto retirement = native_surface_record("presentation.retirement");
    if (fault == "failed-retirement")
      retirement["outcome"] = 0U;
    audit.native(retirement);
  }
  if (fault != "browser-retirement")
    audit.browser(browser_surface_record("firefox.workspace.retired"));
  if (fault == "complete") {
    CHECK(audit.joined_failure().empty());
    CHECK(audit.evidence_settled());
    audit.SettleScenario();
    CHECK(audit.surfaces.empty());
    SurfaceAudit unclaimed;
    replay_native(unclaimed, 0U, 3U);
    unclaimed.browser(browser_surface_record("firefox.workspace.admitted"));
    CHECK_FALSE(unclaimed.joined_failure().empty());
    unclaimed.native({{"event", "shutdown.requested"}});
    CHECK_FALSE(unclaimed.joined_failure().empty());
    unclaimed.native(native_surface_record("presentation.retirement"));
    CHECK_FALSE(unclaimed.joined_failure().empty());
    unclaimed.browser(
        {{"event", "firefox.workspace.channel_terminal"}, {"terminal", "orderly_bridge_close"}});
    CHECK_FALSE(unclaimed.joined_failure().empty());
    unclaimed.native({{"event", "shutdown.firefox_terminal"}});
    REQUIRE(unclaimed.joined_failure().empty());
    const auto id = SurfaceAudit::identity(arena_high, arena_low);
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

TEST_CASE("Image metadata stays paired with its acquired pixels through retained draws",
          kAuditTags) {
  SurfaceAudit audit;
  record_source_transfer(audit);
  replay_browser(audit, 9U, browser_live_stages);
  REQUIRE(audit.evidence_settled());
  audit.SettleScenario();
  complete_surface_draw(audit);
  // CLEANUP-IGNORE: Evidence settlement and lookup expose different custody, metadata and release-only audit outcomes; the audit and key factories are already shared.
  REQUIRE(audit.evidence_settled());
  const auto& surface = audit.surfaces.at(SurfaceAudit::identity(arena_high, arena_low));
  REQUIRE(surface.custody.at(1U).metadata.has_value());
  CHECK(surface.custody.at(1U).metadata == surface.transfers.at({1U, 1U}).metadata);
  CHECK(surface.custody.at(1U).settled == 2U);
}

TEST_CASE("exact draw submission survives non-FIFO encoder settlement", kAuditTags) {
  SurfaceAudit audit;
  replay_native(audit);
  replay_browser(audit, 0U, browser_live_stages - 1U);
  const auto submitted_identity = audit.draws.front().identity;
  audit.SettleScenario();
  REQUIRE(audit.draws.size() == 1U);
  // The older encoder entered the queue. A later encoder of the same
  // publication is abandoned before the older work-done callback arrives.
  for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded",
                            "iced.frame.draw_abandoned"})
    audit.browser(browser_surface_record(event));
  auto settled = browser_surface_record("iced.frame.draw_settled");
  settled["draw_identity"] = submitted_identity;
  audit.browser(settled);
  replay_browser(audit, browser_live_stages);
  REQUIRE(audit.joined_failure().empty());
  REQUIRE(audit.draws.size() == 2U);
  CHECK(audit.draws[0].submitted > audit.draws[0].encoded);
  CHECK(audit.draws[0].settled > audit.draws[0].submitted);
  CHECK_FALSE(audit.draws[0].abandoned);
  CHECK(audit.draws[1].submitted == 0U);
  CHECK(audit.draws[1].abandoned);
}

TEST_CASE("draw submission requires exact encoded identity and live custody", kAuditTags) {
  const std::string fault =
      GENERATE("complete", "width", "height", "requested", "publication", "before-encoding",
               "after-settlement", "duplicate", "draw-identity");
  CAPTURE(fault);
  SurfaceAudit audit;
  record_source_transfer(audit);
  for (std::size_t stage = 9U; stage < browser_live_stages - 2U; ++stage)
    if (fault != "before-encoding" ||
        std::string_view{browser_surface_events[stage]} != "iced.surface.draw_encoded")
      audit.browser(browser_surface_record(browser_surface_events[stage]));
  if (fault == "after-settlement")
    audit.browser(browser_surface_record("iced.frame.draw_abandoned"));
  auto submitted = browser_surface_record("iced.surface.draw_submitted");
  if (fault == "width" || fault == "height")
    submitted.erase(fault);
  if (fault == "requested")
    submitted["requested_surface"] = "";
  if (fault == "publication")
    submitted["presentation_revision"] = 2U;
  if (fault == "draw-identity")
    submitted.erase("draw_identity");
  audit.browser(submitted);
  if (fault == "duplicate")
    audit.browser(submitted);
  CHECK(audit.failure.empty() == (fault == "complete"));
}

TEST_CASE("screen samples join the physical submission, Live input and all provider calls",
          kAuditTags) {
  const std::string fault =
      GENERATE("complete", "long-session", "foreign-surface", "foreign-product", "foreign-source",
               "slot", "unsettled-redraw", "undrawn-preview-call", "undrawn-refusal",
               "failed-transfer", "foreign-buffer", "foreign-format", "missing-commit",
               "foreign-commit", "duplicate-commit", "conflicting-commit");
  CAPTURE(fault);
  SurfaceAudit surfaces;
  ScreenAudit screen;
  const auto session =
      controller::presentation_source_session(controller::PresentationSourceKind::Live);
  constexpr std::uint64_t revision = (1ULL << 53U) + 1U;
  const auto other_revision = fault == "foreign-surface" ? revision : revision - 1U;
  constexpr auto control = "workflow.visual.workspace";
  const auto browser_record = [&](const char* event, std::uint64_t arena) {
    auto record = browser_surface_record(event, arena);
    record["control"] = arena == 12U ? control : "other.widget";
    record["frame_revision"] = record["content_sequence"] =
        arena == 12U ? revision : other_revision;
    record["content_session"] = session;
    return record;
  };
  // Admit both GPU images in the independent browser stream first. Use a
  // repeated draw of the same image so an older settlement cannot satisfy it.
  for (const auto arena : {12U, 13U})
    for (std::size_t stage = 0; stage < browser_live_stages; ++stage)
      surfaces.browser(browser_record(browser_surface_events[stage], arena));
  for (const auto* event : {"iced.surface.sample_draw_selected", "iced.surface.draw_encoded",
                            "iced.surface.draw_submitted"})
    surfaces.browser(browser_record(event, 12U));
  auto graphics = browser_record("", fault == "foreign-surface" ? 13U : 12U);
  if (fault == "foreign-source")
    graphics["source"] = browser_record("", 13U).at("source");
  if (fault == "slot")
    graphics["slot"] = 1U;
  screen.browser({{"event", "integration.screen.draw"},
                  {"stage", "Applied"},
                  {"control", control},
                  {"input", revision},
                  {"product", fault == "foreign-product" ? revision - 1U : revision},
                  {"session", 41U},
                  {"presentation", 1U},
                  {"graphics", graphics}},
                 surfaces);
  if (fault != "unsettled-redraw")
    surfaces.browser(browser_record("iced.frame.draw_settled", 12U));
  for (const auto arena : {12U, 13U}) {
    for (std::size_t i = 0; i < 15U; ++i) {
      auto native = native_surface_record(native_surface_events[i], arena);
      native["source_session"] = session;
      native["source_revision"] = native["frame_revision"] =
          arena == 12U ? revision : other_revision;
      surfaces.native(native);
    }
  }
  INFO(surfaces.failure);
  REQUIRE(surfaces.failure.empty());
  if (fault == "long-session") {
    for (unsigned frame = 1; frame <= kAcceptanceRecordLimit + 17; ++frame)
      screen.native({{"owner", "live"},
                     {"event", "frame.completed"},
                     {"sequence", frame},
                     {"detail", 41U},
                     {"value", frame}});
  }
  screen.native({{"owner", "live"},
                 {"event", "frame.completed"},
                 {"sequence", revision},
                 {"detail", 41U},
                 {"value", 7U}});
  if (fault == "foreign-commit")
    screen.native({{"owner", "live"},
                   {"event", "frame.completed"},
                   {"sequence", revision - 1},
                   {"detail", 41U},
                   {"value", 11U}});
  mmltk::testsupport::ScopedTempDir logs{"mmltk-screen-audit"};
  const auto path = logs / "application.log";
  const unsigned delivered_sequence = fault == "long-session" ? kAcceptanceRecordLimit + 31 : 3U;
  const auto input = [&](unsigned frame, bool preview) {
    return Json{{"event", "live.screen.input"},
                {"session", 41U},
                {"frame", frame},
                {"preview", preview},
                {"sequence", delivered_sequence},
                {"format_epoch", 1U},
                {"physical_generation", 1U},
                {"fourcc", 23U},
                {"transport", "shm"}};
  };
  const auto provider = [](unsigned frame, unsigned terminal) {
    return Json{{"event", "live.screen.model_input"},
                {"session", 41U},
                {"frame", frame},
                {"generation", 12U},
                {"terminal", terminal}};
  };
  // The old rotation includes an unadmitted attempt. The newer input owns
  // this frame, and an independent older undrawn preview remains auditable.
  std::ofstream{logs / "application.12.log"} << input(7, true) << '\n' << input(9, true) << '\n';
  if (fault == "long-session") {
    std::ofstream extra{logs / "application.10.log"};
    for (unsigned seq = 10; seq < kAcceptanceRecordLimit + 30; ++seq)
      extra << Json{{"event", "live.screen.delivered"},
                    {"session", 41U},
                    {"sequence", seq},
                    {"format_epoch", 1U},
                    {"physical_generation", 1U}}
            << '\n';
  }
  std::ofstream{logs / "application.7.log"} << input(7, false) << '\n';
  std::ofstream{logs / "application.previous.log"} << provider(9, 0) << '\n';
  {
    std::ofstream output{path};
    output << Json{{"event", "live.screen.format"},
                   {"session", 41U},
                   {"format_epoch", fault == "foreign-format" ? 8U : 1U},
                   {"dma", false},
                   {"fourcc", 23U}}
           << '\n';
    output << Json{{"event", "live.screen.delivered"},
                   {"session", 41U},
                   {"sequence", fault == "foreign-buffer" ? 8U : delivered_sequence},
                   {"physical_generation", 1U},
                   {"format_epoch", 1U}}
           << '\n';
    output << Json{{"event", "live.screen.transfer"},
                   {"session", 41U},
                   {"frame", 7U},
                   {"stage", "settle"},
                   {"code", fault == "failed-transfer" ? 1 : 0}}
           << '\n';
    auto commit = Json{{"event", "live.screen.published"},
                       {"session", 41U},
                       {"frame", 7U},
                       {"revision", revision},
                       {"generation", 12U},
                       {"committed_ns", 100U}};
    if (fault == "foreign-commit") {
      output << input(11U, false) << '\n' << provider(11U, 0) << '\n';
      output << Json{{"event", "live.screen.transfer"},
                     {"session", 41U},
                     {"frame", 11U},
                     {"stage", "settle"},
                     {"code", 0}}
             << '\n';
      commit["frame"] = 11U;
    }
    if (fault != "missing-commit")
      output << commit << '\n';
    if (fault == "duplicate-commit" || fault == "conflicting-commit") {
      if (fault == "conflicting-commit")
        commit["committed_ns"] = 101U;
      output << commit << '\n';
    }
    output << provider(7, 0) << '\n';
    if (fault == "undrawn-preview-call" || fault == "undrawn-refusal")
      output << provider(9, fault == "undrawn-refusal" ? 1 : 0) << '\n';
  }
  ScreenApplicationLog retained;
  retained.observe(path);
  if (fault == "long-session") {
    // The logger only retains one numbered sibling here. The sampled input
    // and original format survive rotation while later measurements arrive.
    for (unsigned rotation = 0; rotation < 8; ++rotation) {
      std::filesystem::rename(path, logs / "application.1.log");
      std::ofstream{path} << provider(7, 0) << '\n';
      retained.observe(path);
    }
  }
  screen.read_application(retained);
  const auto failure = screen.join_failure(surfaces, true);
  INFO(failure);
  CHECK(failure.empty() == (fault == "complete" || fault == "long-session"));
}

TEST_CASE(
    "Screen measurement joins each producer tick to its original PTS, accepted input and usable "
    "GPU frame",
    kAuditTags) {
  const std::string fault = GENERATE(
      "none", "missing-ready", "missing-delivery", "no-deliveries", "wrong-producer",
      "fallback-clock", "callback-order", "late", "missed-tick", "wrong-input", "carried-in",
      "crossing-start", "no-predecessor", "model-tail", "cancelled-tail", "refused-tail",
      "failed-tail", "unobserved-tail", "earlier-input-tail", "model-foreign", "model-unknown",
      "model-unknown-unobserved", "model-preview", "model-unpublished", "model-empty-crop",
      "model-before-publication", "model-overlap", "model-mismatched-terminal", "model-terminal",
      "input-terminal", "cold-clock", "cold-valid", "cold-unknown", "guard-resample",
      "interior-resample", "model-delayed-terminal", "direct", "direct-copy", "direct-callback",
      "direct-missing-gpu");
  const bool test_encoding = fault == "model-terminal" || fault == "input-terminal";
  const std::string encoding =
      test_encoding ? GENERATE("missing", "null", "false", "-1", "6", "256", "0.5", R"("0oops")",
                               R"("18446744073709551616")", R"("0")", "0")
                    : "";
  CAPTURE(fault, encoding);
  ScreenAudit screen;
  ScreenAudit::ProductionWindow window{
    .mode = {.format = {.width = 2560, .height = 1440, .modifier = 45, .rate = {100, 1}},
             .planes = 1}};
  mmltk::testsupport::ScopedTempDir directory{"screen-freshness"};
  const auto path = directory / "application.log";
  std::ofstream log(path);
  constexpr std::uint64_t period = 10'000'000, first = 1'000'000'000;
  auto emit = [&](const Json& r) {
    log << r << '\n';
  };
  const auto publish = [&](std::uint64_t seq, std::uint64_t produced, std::uint64_t usable,
                           bool altered, bool preview = true, unsigned session = 8,
                           bool resample = false) {
    const auto local = seq + 947, frame = seq + 5268 + (resample ? 10000 : 0);
    const auto crop_width = altered && fault == "model-empty-crop" ? 0 : 640;
    if (!resample)
      emit({{"event", "live.screen.delivered"},
            {"session", session},
            {"sequence", local},
            {"has_header", true},
            {"has_pts", true},
            {"capture_time_from_pts", !(altered && fault == "fallback-clock")},
            {"producer_sequence", seq},
            {"producer_pts", produced + (altered && fault == "wrong-producer")},
            {"ingress_ns", produced + 1}});
    emit({{"event", "live.screen.input"},
          {"session", session},
          {"frame", frame},
          {"sequence", local},
          {"preview", preview},
          {"sampled",
           preview ? Json::array({0, 0, 2560, 1440}) : Json::array({960, 400, crop_width, 640})},
          {"transport", "dma-buf"},
          {"modifier", 45}});
    emit({{"event", "live.screen.accepted"},
          {"session", session},
          {"frame", frame},
          {"sequence", local},
          {"accepted_ns", produced + 2}});
    if (!usable)
      return;
    Json ready{{"event", "live.screen.gpu_ready"},
               {"session", session},
               {"frame", frame + (altered && fault == "wrong-input")},
               {"accepted_ns", produced + 2},
               {"import_begin", produced + 3},
               {"imported", produced + 4},
               {"drawn", produced + 5},
               {"mapped", produced + 6},
               {"copied", produced + 7},
               {"unmapped", produced + 8},
               {"callback_ns", produced + (altered && fault == "callback-order" ? 4 : 9)},
               {"settling_ns", produced + 9},
               {"settled_ns", produced + 10},
               {"ready_ns", usable},
               {"cuda_ms", {0.01, 0.02, 0.01}},
               {"slot", 0},
               {"slot_count", 3}};
    if (fault.starts_with("direct")) {
      ready.update({{"direct_pool", true},
                    {"copied", altered && fault == "direct-copy" ? produced + 7 : 0},
                    {"unmapped", 0},
                    {"cuda_ms", {-1.0, 0.04, -1.0}}});
      if (altered && fault == "direct-callback")
        ready["callback_ns"] = produced + 4;
      if (altered && fault == "direct-missing-gpu")
        ready["cuda_ms"][1] = -1.0;
    }
    emit(ready);
  };
  emit({{"event", "live.screen.portal_authorized"}, {"session", 8}});
  const bool dropped_leading =
      fault == "carried-in" || fault == "crossing-start" || fault == "no-predecessor";
  if (fault == "carried-in")
    publish(51, first - 2 * period, first - period / 2, false);
  if (fault == "crossing-start")
    publish(52, first - period, first + period + 5, false);
  for (std::size_t i = 0; i < window.frames.size(); ++i) {
    const bool altered = i == 17;
    const auto produced = first + i * period;
    window.frames[i] = {53 + i, produced, 91 + i + (altered && fault == "missed-tick")};
    const auto usable = (i < 2 && dropped_leading) || (altered && fault == "missing-ready")
                            ? 0
                            : produced + 10 + (altered && fault == "late" ? period : 0);
    if (fault != "no-deliveries" && (!altered || fault != "missing-delivery"))
      publish(53 + i, produced, usable, altered);
    if ((fault == "guard-resample" && i + 1 == window.frames.size()) ||
        (fault == "interior-resample" && i == 17))
      publish(53 + i, produced, produced + 20, false, fault != "guard-resample", 8, true);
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
    if (fault == "model-foreign")
      publish(carried, carried_pts, carried_pts + 10, false, false, 9);
    for (std::size_t i = 0; i < window.frames.size(); ++i) {
      auto& frame = window.frames[i];
      frame = {carried + i + 1, carried_pts + (i + 1) * period, between.tick + i + 2};
      publish(frame.sequence, frame.produced_ns, frame.produced_ns + 10, false, false);
    }
    screen.record_window(window);
    const auto& last_input = window.frames[window.frames.size() - 2];
    call_source = last_input.sequence;
    call_pts = last_input.produced_ns;
    if (cold || fault == "earlier-input-tail" || fault == "model-foreign" ||
        fault == "model-unpublished" || fault == "model-empty-crop") {
      call_source = carried;
      call_pts = carried_pts;
    }
    if (fault == "model-preview")
      call_source = between.sequence;
    if (fault == "model-unknown" || fault == "model-unknown-unobserved" || fault == "cold-unknown")
      call_source = window.frames.back().sequence + 19;
    started = cold ? carried_pts + period / 2 : last_input.produced_ns + period / 2;
    if (fault == "model-before-publication")
      started = last_input.produced_ns + 9;
    ended = fault == "cold-clock" ? started - 1 : started + 2 * period;
    if (fault == "earlier-input-tail" || fault == "cold-valid") {
      log.close();
      std::filesystem::rename(path, directory / "application.1.log");
      log.open(path);
    }
    if (cold) {
      emit({{"event", "live.analysis.preparing"},
            {"generation", 3},
            {"active", true},
            {"steady_ns", started - 2}});
      emit({{"event", "live.analysis.preparing"},
            {"generation", 3},
            {"active", false},
            {"steady_ns", started - 1}});
    }
    Json model{{"event", "live.analysis.started"},
               {"generation", 4},
               {"installation", 3},
               {"frame", call_source + 5268},
               {"session", fault == "model-foreign" ? 9 : 8},
               {"started_ns", started}};
    emit(model);
    if (fault == "model-overlap") {
      auto other = model;
      other["started_ns"] = started + 1;
      emit(other);
    }
    // Decision publication can lag both the next handoff and the next forward.
    const std::array followups{ended + 1, ended + 3};
    if (fault == "model-delayed-terminal") {
      auto other = model;
      for (const auto start : followups) {
        other["started_ns"] = start;
        emit(other);
      }
    }
    if (!unobserved) {
      const auto outcome = fault == "cancelled-tail" ? AnalysisTerminal::Cancelled
                           : fault == "refused-tail" ? AnalysisTerminal::Refused
                           : fault == "failed-tail"  ? AnalysisTerminal::ExecutionFailure
                                                     : AnalysisTerminal::Completed;
      model.update({{"event", "live.analysis.terminal"},
                    {"terminal", std::to_underlying(outcome)},
                    {"physical_status", outcome == AnalysisTerminal::ExecutionFailure ? 700 : 0},
                    {"cold", cold},
                    {"published", outcome == AnalysisTerminal::Completed},
                    {"ended_ns", ended}});
      if (fault == "model-mismatched-terminal")
        model["installation"] = 7;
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
        for (const auto start : followups) {
          model["started_ns"] = start;
          model["ended_ns"] = start + 1;
          emit(model);
        }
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
  const bool valid_call = boundary_model || fault == "cold-valid" ||
                          fault == "model-delayed-terminal" ||
                          (test_encoding && (encoding == "0" || encoding == R"("0")"));
  CHECK((data.at("invalid") == 0 && data.at("stale_at_tick") == 0 &&
         data.at("no_usable_at_tick") == 0 && data.at("late") == 0 &&
         data.at("missed_source_ticks") == 0 && failure.empty()) ==
        (fault == "none" || fault == "direct" || fault == "guard-resample" || valid_call));
  if (fault == "direct") {
    const auto& durations = data.at("durations_ns");
    CHECK(durations.at("direct_sample_and_order_gpu_ns").at("count") == 301);
    CHECK(durations.at("map_to_callback_ns").at("count") == 301);
    for (const char* absent :
         {"cuda_map_gpu_ns", "cuda_copy_gpu_ns", "cuda_unmap_gpu_ns", "cuda_copy_submit_cpu_ns",
          "cuda_unmap_submit_cpu_ns", "unmap_to_callback_ns"})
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
      if (predecessor.is_null())
        continue;
      const bool crossed = fault == "crossing-start";
      CHECK(predecessor.at("delivered").at("producer_sequence") == (crossed ? 52 : 51));
      CHECK(predecessor.at("delivered").at("producer_pts") ==
            (crossed ? first - period : first - 2 * period));
      CHECK(predecessor.at("ready").at("ready_ns") ==
            (crossed ? first + period + 5 : first - period / 2));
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
  if (fault == "cold-clock")
    CHECK(failure == "provider call lacks its identity or an ordered terminal time");
  if (cold)
    CHECK(data.at("model_started") == 0);
  if (fault == "model-overlap")
    CHECK(failure == "provider started overlapping calls");
  const bool unmatched = fault == "model-foreign" || fault == "model-unknown" ||
                         fault == "model-unknown-unobserved" || fault == "model-preview" ||
                         fault == "model-unpublished" || fault == "model-empty-crop" ||
                         fault == "model-before-publication";
  if (unmatched || fault == "cold-unknown")
    CHECK(failure == "provider start lacks its accepted and published processing input");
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
      CHECK(call.at("terminal").at("terminal") ==
            std::to_underlying(backend::ml::runtime::AnalysisTerminal::Completed));
      CHECK(call.at("terminal").at("ended_ns") == ended);
    }
  }
}

TEST_CASE("Image metadata acceptance validates payload and physical transfer identity",
          kAuditTags) {
  const std::string fault =
      GENERATE("bytes", "fingerprint", "empty", "malformed", "source", "transfer");
  CAPTURE(fault);
  SurfaceAudit audit;
  record_source_transfer(audit);
  for (std::size_t stage = 9U; stage < browser_live_stages; ++stage) {
    auto record = browser_surface_record(browser_surface_events[stage]);
    if (std::string_view{browser_surface_events[stage]} == "iced.surface.sample_acquired") {
      if (fault == "bytes")
        record["metadata_bytes"] = 129U;
      if (fault == "fingerprint")
        record["metadata_fingerprint"] = "819de48387b34f28";
      if (fault == "empty")
        record["metadata_bytes"] = 0U;
      if (fault == "malformed")
        record["metadata_fingerprint"] = "not-hex";
      if (fault == "source")
        record["source"] = SurfaceAudit::identity(arena_high, 13U);
      if (fault == "transfer")
        record["transfer_sequence"] = 2U;
    }
    audit.browser(record);
  }
  CHECK_FALSE(audit.evidence_settled());
  audit.SettleScenario();
  audit.browser(browser_surface_record("iced.frame.sample_released"));
  const auto id = SurfaceAudit::identity(arena_high, arena_low);
  auto& state = audit.surfaces.at(id);
  audit.compact(id, state);
  CHECK(state.receipts.contains(1U));
  CHECK_FALSE(audit.evidence_settled());
}

TEST_CASE("scenario settlement retains physical reuse and waits for independent native delivery",
          kAuditTags) {
  SurfaceAudit audit;
  replay_native(audit, 0U, 12U);
  replay_browser(audit, 0U, browser_live_stages);
  REQUIRE(audit.failure.empty());
  CHECK_FALSE(audit.evidence_settled());
  replay_native(audit, 12U, 15U);
  REQUIRE(audit.evidence_settled());
  const auto id = SurfaceAudit::identity(arena_high, arena_low);
  const auto publications = audit.surfaces.at(id).publications;
  audit.SettleScenario();
  REQUIRE(audit.surfaces.contains(id));
  CHECK(audit.surfaces.at(id).publications == publications);
  CHECK(audit.draws.empty());
  complete_surface_draw(audit);
  CHECK(audit.evidence_settled());
  CHECK(audit.draws.size() == 1U);
  replay_native(audit, 15U);
  CHECK_FALSE(audit.evidence_settled());
  replay_browser(audit, browser_live_stages);
  settle_surface_scenario(audit);
  CHECK(audit.failure.empty());
}

TEST_CASE("terminal reads require exact positive completion or installed custody evidence",
          kAuditTags) {
  const bool retained = GENERATE(false, true);
  const bool direct = GENERATE(false, true);
  const std::string fault = GENERATE("none", "missing", "duplicate", "before_terminal",
                                     "allocation", "outcome", "dispatch");
  const std::string contradiction = retained ? GENERATE("none", "release_before", "release_after",
                                                        "retirement_before", "retirement_after")
                                             : "none";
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
    auto record = native_surface_record(retained ? "presentation.terminal_read.retained"
                                                 : "presentation.terminal_read.completed");
    record["direct_sampling"] = direct;
    if (fault == "allocation")
      record["workspace_allocation"] = 999999U;
    if (fault == "outcome")
      record["outcome"] = 0U;
    audit.native(record);
    if (fault == "duplicate")
      audit.native(record);
  }
  contradict("after");
  if (!retained)
    native("presentation.retirement");
  const auto before = audit.joined_failure();
  INFO(before);
  CHECK(before.empty() == (fault == "none" && contradiction == "none"));
  // CLEANUP-OFF: Direct lookup and compaction invoke the existing audit API; the following transfer-terminal assertion is distinct from receipt custody.
  const auto id = SurfaceAudit::identity(arena_high, arena_low);
  auto& state = audit.surfaces.at(id);
  audit.compact(id, state);
  // CLEANUP-ON
  CHECK(audit.joined_failure() == before);
  if (retained && before.empty())
    CHECK(state.transfers.at({1U, 1U}).terminal == SurfaceAudit::TerminalRead::Retained);
}

TEST_CASE(
    "terminal source retirement proves native completion whose receiver notification was lost",
    kAuditTags) {
  const bool direct = GENERATE(false, true);
  const std::string fault = GENERATE("none", "release", "retirement", "shutdown", "browser_exit",
                                     "allocation", "mode", "dispatch", "transfer");
  CAPTURE(direct, fault);
  SurfaceAudit audit;
  const auto native = [&](const char* event) {
    auto record = native_surface_record(event);
    record["direct_sampling"] = direct;
    if (std::string_view{event} == "presentation.source.retirement") {
      if (fault == "allocation")
        record["workspace_allocation"] = 999999U;
      if (fault == "mode")
        record["direct_sampling"] = !direct;
    }
    if (fault == "transfer" && std::string_view{event} == "presentation.release_wait.completed")
      record["transfer_sequence"] = 999999U;
    audit.native(record);
  };
  record_unsettled_source_read(audit, direct, fault != "dispatch");
  native("presentation.release_wait.started");
  if (fault != "release")
    native("presentation.release_wait.completed");
  if (fault != "shutdown")
    native("shutdown.requested");
  if (fault != "browser_exit")
    native("shutdown.firefox_terminal");
  native("presentation.source.withdrawal");
  if (fault != "retirement")
    native("presentation.source.retirement");
  native("presentation.retirement");
  INFO(audit.joined_failure());
  CHECK(audit.joined_failure().empty() == (fault == "none"));
}

TEST_CASE("source release settlement outlives the sample arena but not its physical source",
          kAuditTags) {
  // CLEANUP-OFF: Independent two-boolean case dimensions exercise different lifetime protocols; the common syntax is Catch generator setup only.
  const bool release_started = GENERATE(false, true);
  const bool source_retired = GENERATE(false, true);
  SurfaceAudit audit;
  // CLEANUP-ON
  replay_native(audit, 0U, 13U);
  replay_browser(audit);
  if (release_started)
    audit.native(native_surface_record("presentation.release_wait.started"));
  audit.native(native_surface_record("presentation.active.withdrawal"));
  audit.native(native_surface_record("presentation.retirement"));
  REQUIRE(audit.failure.empty());
  CHECK_FALSE(audit.evidence_settled());
  if (source_retired) {
    audit.native(native_surface_record("presentation.source.withdrawal"));
    audit.native(native_surface_record("presentation.source.retirement"));
  }
  if (!release_started)
    audit.native(native_surface_record("presentation.release_wait.started"));
  audit.native(native_surface_record("presentation.release_wait.completed"));
  CHECK(audit.failure.empty() == !source_retired);
  CHECK(audit.evidence_settled() == !source_retired);
}

TEST_CASE("receiver process exit terminates page readers without fabricating draw completion",
          kAuditTags) {
  const std::string boundary =
      GENERATE("shutdown", "bridge", "exit", "premature-texture-destruction");
  SurfaceAudit audit;
  replay_native(audit);
  replay_browser(audit, 0U, browser_live_stages - 1U);
  REQUIRE(audit.failure.empty());
  REQUIRE_FALSE(audit.evidence_settled());
  audit.native({{"event", "shutdown.requested"}});
  if (boundary == "bridge")
    audit.browser(
        {{"event", "firefox.workspace.channel_terminal"}, {"terminal", "orderly_bridge_close"}});
  if (boundary == "premature-texture-destruction")
    audit.browser(browser_surface_record("iced.surface.texture_destroyed"));
  if (boundary == "exit" || boundary == "premature-texture-destruction")
    audit.native({{"event", "shutdown.firefox_terminal"}});
  CHECK(audit.joined_failure().empty() == (boundary == "exit"));
  const auto& custody = audit.surfaces.begin()->second.custody.begin()->second;
  CHECK(custody.settled == 0U);
  CHECK(custody.abandoned == 0U);
}

TEST_CASE("physical lifecycle custody rejects capacity overflow instead of dropping provenance",
          kAuditTags) {
  SurfaceAudit audit;
  for (std::size_t identity = 1U; identity <= kAcceptanceGenerationLimit; ++identity)
    audit.native(native_surface_record("presentation.arena.advertised", identity));
  REQUIRE(audit.failure.empty());
  audit.native(
      native_surface_record("presentation.arena.advertised", kAcceptanceGenerationLimit + 1U));
  CHECK_FALSE(audit.failure.empty());
  CHECK(audit.surfaces.size() == kAcceptanceGenerationLimit);
}

TEST_CASE("surface join rejects missing native provenance", kAuditTags) {
  for (const char* field : {"sequence", "selection_generation", "frame_revision", "capacity_width",
                            "capacity_height", "condition", "outcome"}) {
    SurfaceAudit audit;
    auto record = native_surface_record("presentation.arena.advertised");
    record.erase(field);
    audit.native(record);
    CHECK_FALSE(audit.joined_failure().empty());
  }
  SurfaceAudit audit;
  audit.browser(Json{{"event", "iced.surface.texture_create"}, {"surface", "not-a-capability"}});
  CHECK_FALSE(audit.joined_failure().empty());
}

TEST_CASE(
    "surface join records failed span endings without accepting a completed physical transition",
    kAuditTags) {
  using mmltk::controller::contracts::DiagnosticSpanOutcome;
  for (const auto outcome : {DiagnosticSpanOutcome::Unspecified, DiagnosticSpanOutcome::ScopeExit,
                             DiagnosticSpanOutcome::Cancelled, DiagnosticSpanOutcome::Exception}) {
    SurfaceAudit audit;
    replay_native(audit, 0U, 8U);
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

TEST_CASE("GPU timeline offers retain completion evidence across independent host observation",
          kAuditTags) {
  const bool release_before_observation = GENERATE(false, true);
  const bool observed = GENERATE(false, true);
  SurfaceAudit audit;
  replay_native(audit, 0U, 11U);
  audit.native(native_surface_record("presentation.frame.edge"));
  if (release_before_observation)
    audit.native(native_surface_record("presentation.release_wait.started"));
  if (observed)
    audit.native(native_surface_record("presentation.ready_sync.completed"));
  if (!release_before_observation)
    audit.native(native_surface_record("presentation.release_wait.started"));
  replay_native(audit, 14U);
  replay_browser(audit);
  CHECK(audit.joined_failure().empty() == observed);
}

TEST_CASE("surface join rejects omitted admission and reordered observed copy stages", kAuditTags) {
  const auto reject_omission = [](std::size_t omitted) {
    CAPTURE(omitted, native_surface_events[omitted]);
    SurfaceAudit audit;
    replay_native(audit, 0U, omitted);
    replay_native(audit, omitted + 1U);
    replay_browser(audit);
    CHECK_FALSE(audit.joined_failure().empty());
  };
  for (std::size_t omitted = 0U; omitted < native_surface_events.size(); ++omitted) {
    if (std::string_view{native_surface_events[omitted]} == "presentation.active.withdrawal")
      continue;  // Receiver-initiated withdrawal is independently authoritative.
    reject_omission(omitted);
  }
  for (std::size_t omitted = 0U; omitted < browser_surface_events.size(); ++omitted) {
    SurfaceAudit audit;
    replay_native(audit);
    CAPTURE(omitted, browser_surface_events[omitted]);
    replay_browser(audit, 0U, omitted);
    replay_browser(audit, omitted + 1U);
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
  replay_native(reordered_copy, 0U, 4U);
  reordered_copy.native(native_surface_record("presentation.source.read_submitted"));
  reordered_copy.native(native_surface_record("presentation.source_borrow.started"));
  CHECK_FALSE(reordered_copy.joined_failure().empty());
  constexpr std::size_t dropped_ready_start = 10U;
  static_assert(std::string_view{native_surface_events[dropped_ready_start]} ==
                "presentation.ready_sync.started");
  reject_omission(dropped_ready_start);
  SurfaceAudit reordered_ready;
  replay_native(reordered_ready, 0U, 10U);
  reordered_ready.native(native_surface_record("presentation.ready_sync.completed"));
  reordered_ready.native(native_surface_record("presentation.ready_sync.started"));
  CHECK_FALSE(reordered_ready.joined_failure().empty());
}

TEST_CASE(
    "surface join accepts receiver-confirmed withdrawal and explicit rejected-import retirement",
    kAuditTags) {
  SurfaceAudit audit;
  replay_native(audit, 0U, 4U);
  audit.native(native_surface_record("presentation.retirement"));
  record_receiver_withdrawal(audit);
  CHECK(audit.joined_failure().empty());
  SurfaceAudit dropped_candidate_retirement;
  replay_native(dropped_candidate_retirement, 0U, 4U);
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
    replay_native(used_pending);
    replay_browser(used_pending, 0U, 13U);  // Through sample acquisition.
    used_pending.browser(browser_surface_record("firefox.workspace.withdrawal"));
    used_pending.browser(browser_surface_record("iced.surface.pending_discarded"));
    replay_browser(used_pending,
                   released ? 18U : 19U);  // Optional release, then destruction and retirement.
    CHECK(used_pending.joined_failure().empty() == released);
  }
  for (const bool observed_native_outcome : {false, true}) {
    SurfaceAudit rejected;
    replay_native(rejected, 0U, 3U);
    if (observed_native_outcome) {
      auto outcome = native_surface_record("presentation.import.outcome");
      outcome["value"] = 0U;
      outcome["outcome"] = 4U;
      rejected.native(outcome);
    }
    rejected.native(native_surface_record("presentation.retirement"));
    replay_browser(rejected, 0U, 3U);  // Through the import claim.
    rejected.browser(browser_surface_record("firefox.workspace.import_failed"));
    rejected.browser(browser_surface_record("iced.surface.pending_discarded"));
    rejected.browser(browser_surface_record("iced.surface.texture_destroyed"));
    CHECK(rejected.joined_failure().empty() == observed_native_outcome);
  }
}

TEST_CASE("incremental Explore audit requires independent lifecycle and exact inventory evidence",
          kAuditTags) {
  NativeAudit annotation;
  annotation.consume(
      {{"kind", "gui_runtime"}, {"owner", "annotation"}, {"event", "document.opened"}});
  CHECK_FALSE(annotation.annotation_copied);
  CHECK(annotation.annotation_opened);
  annotation.consume(
      {{"kind", "gui_runtime"}, {"owner", "annotation"}, {"event", "copy.completed"}});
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
  joined_after_publication.consume_explore_evidence("acceptance.placeholder.complete", 2U, 19U,
                                                    4096U);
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
  for (const auto missing :
       {"none", "summary", "slot", "patch", "count", "frame", "identity", "conflict"}) {
    INFO("missing native inventory evidence: " << missing);
    NativeAudit material;
    const std::string_view omitted{missing};
    material.consume_explore_evidence("placeholder.published", 2U);
    material.consume_explore_evidence("acceptance.placeholder.slot", 0U, 10U);
    if (omitted != "slot")
      material.consume_explore_evidence("acceptance.placeholder.slot", 1U,
                                        omitted == "conflict" ? 12U : 11U);
    if (omitted != "summary")
      material.consume_explore_evidence("acceptance.placeholder.complete", 2U);
    material.consume_explore_evidence("acceptance.slot.patched", 0U, 10U);
    if (omitted != "patch")
      material.consume_explore_evidence("acceptance.slot.patched", 1U,
                                        omitted == "identity" ? 12U : 11U);
    material.consume_explore_evidence("tile.batch.published", omitted == "count" ? 1U : 2U);
    if (omitted != "frame")
      material.consume_explore_evidence("explore.frame.published", 7U);
    material.join_gallery_publication(3U, rendered_slots);
    material.join_gallery_publication(2U, rendered_slots);
    CHECK_FALSE(material.final_generations_for(rendered_slots, 3U, 7U).has_value());
    CHECK_FALSE(material.final_generations_for(rendered_slots, 2U, 8U).has_value());
    material.join_gallery_publication(2U, rendered_slots);
    const auto final = material.final_generations_for(rendered_slots, 2U, 7U);
    CHECK(final.has_value() == (omitted != "summary" && omitted != "slot" && omitted != "frame" &&
                                omitted != "conflict"));
    const bool complete_material = final && material.patched_slots.at(2U) == rendered_slots &&
                                   material.published_tiles.at(2U) == rendered_slots.size() &&
                                   !material.explore_stale_patch && !material.causal_inconsistent;
    CHECK(complete_material == (omitted == "none"));
    if (final) {
      CHECK(final->material == 2U);
      CHECK(final->cursor == 2U);
      CHECK(material.placeholder_slots.at(2U) == rendered_slots);
      CHECK(material.placeholder_cardinalities.at(2U) == rendered_slots.size());
    }
    if (omitted == "conflict")
      CHECK(material.causal_inconsistent);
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
  initial.consume({{"kind", "gui_runtime"},
                   {"owner", "presentation"},
                   {"event", "presentation.frame.edge"},
                   {"source_session", 1U},
                   {"source_instance", 1U},
                   {"source_observation_revision", 10U},
                   {"source_revision", 8U},
                   {"frame_revision", 8U}});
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
  for (const std::string_view missing :
       {"none", "bitmap", "wrong-ready", "extra-ready", "patch", "identity", "frame", "observation",
        "physical", "late-patch"}) {
    INFO("missing partial publication evidence: " << missing);
    NativeAudit partial;
    partial.consume_explore_evidence("placeholder.published", 0U);
    for (std::uint64_t slot = 0U; slot < 3U; ++slot)
      partial.consume_explore_evidence("acceptance.placeholder.slot", slot, slot + 10U);
    partial.consume_explore_evidence("acceptance.placeholder.complete", 3U);
    if (missing != "patch" && missing != "late-patch")
      partial.consume_explore_evidence("acceptance.slot.patched", 1U,
                                       missing == "identity" ? 12U : 11U);
    partial.consume_explore_evidence("explore.frame.published", 8U);
    if (missing != "physical")
      partial.consume({{"kind", "gui_runtime"},
                       {"owner", "presentation"},
                       {"event", "presentation.frame.edge"},
                       {"source_session", 1U},
                       {"source_instance", 1U},
                       {"source_observation_revision", 11U},
                       {"source_revision", 8U},
                       {"frame_revision", 8U}});
    if (missing == "late-patch")
      partial.consume_explore_evidence("acceptance.slot.patched", 1U, 11U);
    BrowserAudit browser;
    Json snapshot{{"gallery_generation", 2U},
                  {"visible_indices", {10U, 11U, 12U}},
                  {"source_revision", missing == "frame" ? 9U : 8U},
                  {"source_observation_revision", missing == "observation" ? 12U : 11U}};
    if (missing != "bitmap")
      snapshot["ready_slots"] = std::vector<bool>{
        missing == "wrong-ready", missing != "wrong-ready", missing == "extra-ready"};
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
      CHECK(partial.first_patched_slots.at(2U) ==
            std::map<std::uint64_t, std::uint64_t>{{1U, 11U}});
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

TEST_CASE("surface join rejects duplicate claims and texture construction", kAuditTags) {
  for (const char* repeated : {"firefox.workspace.claim_outcome", "iced.surface.texture_create"}) {
    SurfaceAudit audit;
    for (const char* event : browser_surface_events) {
      audit.browser(browser_surface_record(event));
      if (std::string_view{event} == repeated)
        audit.browser(browser_surface_record(event));
    }
    CHECK_FALSE(audit.failure.empty());
  }
}

TEST_CASE("surface join rejects otherwise complete traces for different physical identities",
          kAuditTags) {
  SurfaceAudit audit;
  replay_native(audit);
  replay_browser(audit, 0U, browser_surface_events.size(), 13U);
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
enum class HandoffSubmission {
  Submit,
  Omit,
  Duplicate,
  Abandon,
  Pending
};

[[nodiscard]] SurfaceAudit pending_handoff(
    const std::optional<MissingHandoffEvidence> missing = std::nullopt,
    const bool pending_texture = true, const bool incumbent_after_admission = false,
    const bool retain_latest = false) {
  SurfaceAudit audit;
  const auto native = [&](const char* event, const std::uint64_t surface,
                          const std::uint64_t publication = 1U) {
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
  const auto browser = [&](const char* event, const std::uint64_t surface,
                           const std::uint64_t requested = 0U, const std::uint64_t publication = 1U,
                           const HandoffSubmission submission = HandoffSubmission::Submit) {
    auto record = browser_surface_record(event, surface);
    if (requested != 0U)
      record["requested_surface"] = SurfaceAudit::identity(arena_high, requested);
    record["presentation_revision"] = publication;
    record["transfer_sequence"] = publication;
    record["timeline_ready"] = publication * 2U - 1U;
    record["timeline_release"] = publication * 2U;
    record["copy_layer"] = record["slot"] = (publication - 1U) % 2U;
    audit.browser(record);
    if (std::string_view{event} == "iced.surface.sample_draw_selected") {
      record["event"] = "iced.surface.draw_encoded";
      audit.browser(record);
      if (submission == HandoffSubmission::Submit || submission == HandoffSubmission::Duplicate ||
          submission == HandoffSubmission::Pending) {
        record["event"] = "iced.surface.draw_submitted";
        audit.browser(record);
        if (submission == HandoffSubmission::Duplicate)
          audit.browser(record);
      }
      if (submission != HandoffSubmission::Pending) {
        record["event"] = submission == HandoffSubmission::Abandon ? "iced.frame.draw_abandoned"
                                                                   : "iced.frame.draw_settled";
        audit.browser(record);
      }
    }
  };
  constexpr std::uint64_t d = 11U, a = 12U, b = 13U, c = 14U;
  const bool newer_incumbent = incumbent_after_admission ||
                               missing == MissingHandoffEvidence::FallbackPublication ||
                               missing == MissingHandoffEvidence::AcquisitionAfterReconstruction ||
                               missing == MissingHandoffEvidence::OlderCompleted;
  const std::uint64_t retained_publication = newer_incumbent ? 2U : 1U;
  if (missing == MissingHandoffEvidence::DifferentCompleted)
    for (const char* event : native_surface_events)
      native(event, d);
  for (std::size_t stage = 0U; stage < 15U; ++stage)
    native(native_surface_events[stage], a);
  for (const auto surface : {b, c})
    for (std::size_t stage = 0U; stage < 4U; ++stage)
      native(native_surface_events[stage], surface);
  native("presentation.candidate.withdrawal", b);
  native("presentation.retirement", b);
  for (std::size_t stage = 4U; stage < 15U; ++stage)
    native(native_surface_events[stage], c);
  if (newer_incumbent)
    for (std::size_t stage = 7U; stage < 15U; ++stage)
      native(native_surface_events[stage], a, 2U);
  if (missing == MissingHandoffEvidence::ReplacementPublication)
    for (std::size_t stage = 7U; stage < 15U; ++stage)
      native(native_surface_events[stage], c, 2U);
  for (const auto surface : {a, c}) {
    if (retain_latest && surface == c)
      continue;
    native("presentation.active.withdrawal", surface);
    native("presentation.retirement", surface);
  }
  if (missing == MissingHandoffEvidence::DifferentCompleted)
    for (std::size_t stage = 0U; stage < 14U; ++stage)
      browser(browser_surface_events[stage], d);
  for (std::size_t stage = 0U; stage < 14U; ++stage)
    browser(browser_surface_events[stage], a);
  for (std::size_t stage = 0U; stage < 6U; ++stage)
    if (pending_texture || stage != 1U)
      browser(browser_surface_events[stage], b);
  if (newer_incumbent)
    for (std::size_t stage = 9U; stage < 13U; ++stage)
      if (stage != 12U || missing != MissingHandoffEvidence::AcquisitionAfterReconstruction)
        browser(browser_surface_events[stage], a, 0U, 2U);
  if (missing != MissingHandoffEvidence::Reconstruction)
    browser("iced.surface.renderer_reconstructed",
            missing == MissingHandoffEvidence::DifferentCompleted ? d : a, b,
            missing == MissingHandoffEvidence::OlderCompleted ? 1U : retained_publication);
  if (missing == MissingHandoffEvidence::DuplicateReconstruction)
    browser("iced.surface.renderer_reconstructed", a, b);
  if (missing == MissingHandoffEvidence::AcquisitionAfterReconstruction)
    browser("iced.surface.sample_acquired", a, 0U, 2U);
  if (missing != MissingHandoffEvidence::Fallback)
    browser("iced.surface.sample_draw_selected", a,
            pending_texture || missing == MissingHandoffEvidence::FallbackRequest ? b : a,
            missing == MissingHandoffEvidence::FallbackPublication ? 1U : retained_publication,
            missing == MissingHandoffEvidence::AbandonedFallback    ? HandoffSubmission::Abandon
            : missing == MissingHandoffEvidence::FallbackSubmission ? HandoffSubmission::Omit
            : missing == MissingHandoffEvidence::DuplicateFallbackSubmission
                ? HandoffSubmission::Duplicate
                : HandoffSubmission::Submit);
  if (missing == MissingHandoffEvidence::AbandonedFallback && pending_texture)
    browser("iced.surface.sample_draw_selected", a, a, retained_publication);
  if (pending_texture || missing != MissingHandoffEvidence::PendingDiscard)
    browser("firefox.workspace.drop_received", b);
  for (std::size_t stage = 0U; stage < 2U; ++stage)
    browser(browser_surface_events[stage], c);
  if (pending_texture) {
    if (missing != MissingHandoffEvidence::PendingDiscard)
      browser("iced.surface.pending_discarded", b);
    browser("iced.surface.import_dropped", b);
    browser("iced.surface.texture_destroyed", b);
  }
  browser("firefox.workspace.retired", b);
  browser("iced.surface.sample_draw_selected", a, c, retained_publication);
  for (std::size_t stage = 2U; stage < 6U; ++stage)
    browser(browser_surface_events[stage], c);
  for (std::size_t stage = 6U; stage < 12U; ++stage)
    browser(browser_surface_events[stage], c);
  if (missing == MissingHandoffEvidence::CaptureBeforeDraw) {
    browser("iced.surface.sample_draw_selected", c);
    browser("iced.surface.sample_acquired", c);
  } else {
    browser("iced.surface.sample_acquired", c);
    browser("iced.surface.sample_draw_selected", a, c, retained_publication);
    if (missing == MissingHandoffEvidence::ReplacementPublication)
      for (std::size_t stage = 9U; stage < 13U; ++stage)
        browser(browser_surface_events[stage], c, 0U, 2U);
    browser("iced.surface.sample_draw_selected", c, 0U, 1U,
            missing == MissingHandoffEvidence::AbandonedReplacement    ? HandoffSubmission::Abandon
            : missing == MissingHandoffEvidence::ReplacementSubmission ? HandoffSubmission::Omit
            : missing == MissingHandoffEvidence::DuplicateReplacementSubmission
                ? HandoffSubmission::Duplicate
                : HandoffSubmission::Submit);
    if (missing == MissingHandoffEvidence::AbandonedReplacement)
      browser("iced.surface.sample_draw_selected", c, a);
  }
  if (newer_incumbent)
    browser("iced.frame.sample_released", a, 0U, 2U);
  if (missing == MissingHandoffEvidence::ReplacementPublication)
    browser("iced.frame.sample_released", c, 0U, 2U);
  for (const auto surface : {a, c}) {
    if (retain_latest && surface == c) {
      browser("iced.surface.sample_draw_selected", c, c, 1U, HandoffSubmission::Pending);
      continue;
    }
    for (std::size_t stage = browser_live_stages; stage < browser_surface_events.size(); ++stage)
      browser(browser_surface_events[stage], surface);
  }
  if (missing == MissingHandoffEvidence::DifferentCompleted)
    for (std::size_t stage = browser_live_stages; stage < browser_surface_events.size(); ++stage)
      browser(browser_surface_events[stage], d);
  return audit;
}

TEST_CASE("rapid surface join requires a complete pending-candidate handoff", kAuditTags) {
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
       {MissingHandoffEvidence::PendingDiscard, MissingHandoffEvidence::Reconstruction,
        MissingHandoffEvidence::CaptureBeforeDraw, MissingHandoffEvidence::DuplicateReconstruction,
        MissingHandoffEvidence::DifferentCompleted, MissingHandoffEvidence::Fallback,
        MissingHandoffEvidence::FallbackPublication, MissingHandoffEvidence::FallbackRequest,
        MissingHandoffEvidence::ReplacementPublication,
        MissingHandoffEvidence::AcquisitionAfterReconstruction,
        MissingHandoffEvidence::OlderCompleted, MissingHandoffEvidence::AbandonedFallback,
        MissingHandoffEvidence::AbandonedReplacement, MissingHandoffEvidence::FallbackSubmission,
        MissingHandoffEvidence::ReplacementSubmission,
        MissingHandoffEvidence::DuplicateFallbackSubmission,
        MissingHandoffEvidence::DuplicateReplacementSubmission}) {
    if (pending_texture && missing == MissingHandoffEvidence::FallbackRequest)
      continue;
    const auto audit = pending_handoff(missing, pending_texture);
    INFO("surface join: " << audit.joined_failure());
    if (missing != MissingHandoffEvidence::CaptureBeforeDraw &&
        missing != MissingHandoffEvidence::DuplicateReconstruction &&
        missing != MissingHandoffEvidence::AcquisitionAfterReconstruction &&
        missing != MissingHandoffEvidence::DuplicateFallbackSubmission &&
        missing != MissingHandoffEvidence::DuplicateReplacementSubmission &&
        (pending_texture || missing != MissingHandoffEvidence::PendingDiscard))
      CHECK(audit.joined_failure().empty());
    else
      CHECK_FALSE(audit.joined_failure().empty());
    CHECK_FALSE(audit.pending_supersession_completed());
  }
}

[[nodiscard]] Json atlas_draw_record(const std::uint64_t revision, const std::uint64_t first_row,
                                     const std::uint64_t rows, const double top) {
  Json record{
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

TEST_CASE("Explore clipboard evidence requires an exact seed and authoritative restoration",
          kAuditTags) {
  for (const std::string_view defect :
       {"none", "alternate", "target-mismatch", "baseline-collision", "typed-only", "rounded",
        "control", "persistence", "baseline", "revision"}) {
    INFO(defect);
    BrowserAudit audit;
    const auto entry = [](const char* event, const char* value, const std::uint64_t before,
                          const std::uint64_t after) {
      return Json{{"event", event},  {"control", "seed-field"},
                  {"detail", value}, {"a", before},
                  {"b", after},      {"c", 1U},
                  {"d", 1U}};
    };
    const auto* target = defect == "alternate" ? "9007199254740995" : "9007199254740993";
    const auto* baseline =
        defect == "alternate" || defect == "baseline-collision" ? "9007199254740993" : "73";
    audit.consume(entry("integration.explore_integer", target, 1U, 2U));
    audit.consume(entry("integration.explore_integer_paste_baseline", baseline, 3U, 0U));
    auto pasted = entry("integration.explore_integer_paste", target, 3U, 4U);
    if (defect == "target-mismatch")
      pasted["detail"] = "9007199254740995";
    if (defect == "rounded")
      pasted["detail"] = "9007199254740992";
    if (defect == "control")
      pasted["control"] = "another-field";
    if (defect == "persistence")
      pasted["d"] = 0U;
    if (defect != "typed-only")
      audit.consume(pasted);
    auto restored = entry("integration.explore_integer_paste_restored", baseline, 4U, 5U);
    if (defect == "baseline")
      restored["detail"] = "74";
    if (defect == "revision")
      restored["b"] = 4U;
    audit.consume(restored);
    CHECK(audit.explore_integer_precision);
    CHECK(audit.explore_paste_restored == (defect == "none" || defect == "alternate"));
  }
}

TEST_CASE("initial atlas completion requires nonblack canvas pixels for the exact publication",
          kAuditTags) {
  constexpr std::uint64_t source = (1ULL << 53U) + 5U, presentation = source + 4U;
  const Json completed{{"event", "integration.initial_atlas_complete"},
                       {"detail", "no-input-canvas-pixels"},
                       {"a", 17U},
                       {"b", 3U},
                       {"c", std::to_string(source)},
                       {"d", std::to_string(presentation)}};
  for (const auto* defect : {"missing", "black", "empty", "source", "publication", "none"}) {
    INFO(defect);
    BrowserAudit audit;
    Json pixels{{"event", "integration.atlas_canvas_pixels"},
                {"a", std::to_string(source)},
                {"b", std::to_string(presentation)},
                {"c", 4U},
                {"d", 4U}};
    const std::string_view kind{defect};
    if (kind == "black")
      pixels["d"] = 0U;
    if (kind == "empty") {
      pixels["c"] = 0U;
      pixels["d"] = 0U;
    }
    if (kind == "source")
      pixels["a"] = std::to_string(source - 1U);
    if (kind == "publication")
      pixels["b"] = std::to_string(presentation - 1U);
    if (kind != "missing")
      audit.consume(pixels);
    audit.consume(completed);
    CHECK(audit.initial_atlas_complete == (kind == "none"));
  }
}

TEST_CASE(
    "annotation canvas palette evidence preserves class hue contrast and solid control colors",
    kAuditTags) {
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
    Sample{{183.60000729560852, 82.62000024318695, 98.56424868106842},
           {110, 81, 106},
           910.0 / 2048.0,
           true},
    Sample{{183.60000729560852, 82.62000024318695, 98.56424868106842},
           {48, 80, 112},
           910.0 / 2048.0,
           false},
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
    audit.consume({{"event", sample.event},
                   {"a", std::to_string(source)},
                   {"b", std::to_string(presentation)},
                   {"expected", sample.expected},
                   {"observed", sample.observed},
                   {"source_to_screen", sample.scale},
                   {"matched", true},
                   {"sampled", 200U},
                   {"matching", 157U}});
    CHECK(audit.annotation_pixels_valid == sample.valid);
    if (std::string_view{sample.event} == "integration.annotation_pixel") {
      audit.consume({{"event", "integration.annotation_product"},
                     {"a", std::to_string(source - (stale == 1))},
                     {"b", std::to_string(presentation - (stale == 2))}});
      CHECK(audit.annotation_pixels_valid == (sample.valid && stale == 0));
    }
  }
}

TEST_CASE("Paired empty atlases replace displayed content through an actual acquired draw",
          kAuditTags) {
  const std::string fault =
      GENERATE("none", "source", "acquisition", "unsubmitted", "visible_cells", "negative_count");
  CAPTURE(fault);
  BrowserAudit audit;
  const auto prior = atlas_draw_record(23U, 0U, 4U, 0.0);
  for (const auto* event :
       {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
    auto record = prior;
    record["event"] = event;
    audit.consume(record);
  }
  REQUIRE(audit.atlas_draws.valid);
  REQUIRE(audit.owned_atlas_current);
  REQUIRE_FALSE(audit.atlas_draws.empty_seen);
  auto empty = atlas_draw_record(24U, 0U, 4U, 0.0);
  empty["matching_count"] = 0U;
  empty["visible_indices"] = Json::array();
  empty["ready_slots"] = Json::array();
  if (fault == "visible_cells") {
    empty["visible_indices"] = std::vector<std::uint64_t>{0U};
    empty["ready_slots"] = std::vector<bool>{true};
  }
  if (fault == "negative_count")
    empty["matching_count"] = -1;
  for (const auto* event :
       {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
    const std::string_view name{event};
    if ((fault == "source" && name == "iced.gallery.source") ||
        (fault == "acquisition" && name == "iced.surface.sample_acquired"))
      continue;
    auto record = empty;
    record["event"] = fault == "unsubmitted" && name == "iced.surface.draw_encoded"
                          ? "iced.surface.sample_draw_selected"
                          : event;
    audit.consume(record);
    CHECK(audit.owned_atlas_current);
    if (name != "iced.surface.draw_encoded")
      CHECK_FALSE(audit.atlas_draws.empty_seen);
  }
  CHECK(audit.atlas_draws.empty_seen == (fault == "none"));
  if (fault == "none") {
    REQUIRE(audit.atlas_draws.valid);
    REQUIRE(audit.atlas_draws.last_draw.has_value());
    CHECK(scalar(*audit.atlas_draws.last_draw, "source_revision") == 24U);
    CHECK(scalar(*audit.atlas_draws.last_draw, "matching_count") == 0U);
  }
}

TEST_CASE("atlas visibility requires an encoded intersecting draw with exact source rows",
          kAuditTags) {
  const auto draw = atlas_draw_record(23U, 2U, 5U, -37.25);
  auto source = draw;
  source["event"] = "iced.gallery.source";
  auto capture = draw;
  capture["event"] = "iced.surface.sample_acquired";
  const Json missing{{"event", "iced.surface.sample_draw_missing"},
                     {"control", kExploreGalleryControl}};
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
    CHECK(browser.owned_atlas_interrupted ==
          (std::string_view{control} != "explore.detail.workspace"));
    browser.consume(missing);
    CHECK(browser.owned_atlas_interrupted);
    browser.consume(draw);
    CHECK(browser.owned_atlas_interrupted);
  }
  for (const auto* control :
       {"explore.detail.workspace", "workflow.visual.workspace", "unknown.workspace"}) {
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
  for (const auto* event : {"iced.gallery.source", "iced.surface.renderer_reconstructed",
                            "iced.surface.sample_acquired", "iced.surface.sample_draw_selected"}) {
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
  for (const auto* defect : {"offscreen", "grid", "row", "indices", "source", "source-instance",
                             "session", "pending", "capture", "selection"}) {
    INFO(defect);
    AtlasDrawAudit audit;
    audit.consume(source);
    if (std::string_view{defect} != "capture")
      audit.consume(capture);
    auto invalid = draw;
    const std::string_view kind{defect};
    if (kind == "offscreen")
      invalid["image"][1] = 700.0;
    if (kind == "grid")
      invalid["rows"] = 4U;
    if (kind == "row")
      invalid["first_row"] = 10U;
    if (kind == "indices")
      invalid["visible_indices"][0] = 99U;
    if (kind == "source")
      invalid["source_revision"] = 24U;
    if (kind == "source-instance")
      invalid["source_instance"] = 2U;
    if (kind == "session")
      invalid["content_session"] = 3U;
    if (kind == "pending")
      invalid["presentation_revision"] = 2U;
    if (kind == "selection")
      invalid["event"] = "iced.surface.sample_draw_selected";
    audit.consume(invalid);
    CHECK_FALSE(audit.seen);
    if (kind != "selection")
      CHECK_FALSE(audit.valid);
  }
}

TEST_CASE("atlas stages require fresh complete draw identity and reject ambiguous sources",
          kAuditTags) {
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
    for (const auto* defect : {"source", "surface", "width", "height", "presentation", "row",
                               "clip", "missing", "clipped"}) {
      CAPTURE(index, defect);
      auto invalid_audit = complete;
      auto invalid_stage = stage;
      const std::string_view kind{defect};
      if (kind == "source")
        invalid_stage["source_instance"] = 2U;
      if (kind == "surface")
        invalid_stage["surface"] = "000000000000000b000000000000000d";
      if (kind == "width")
        invalid_stage["width"] = 1024U;
      if (kind == "height")
        invalid_stage["height"] = scalar(stage, "height") + 1U;
      if (kind == "presentation")
        invalid_stage["presentation_revision"] = 1U;
      if (kind == "row")
        invalid_stage["first_row"] = 99U;
      if (kind == "clip")
        invalid_stage["clip"][1] = 20.0;
      if (kind == "missing")
        invalid_audit.last_draw.reset();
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

TEST_CASE("atlas grid transitions belong only to consecutive stages on one allocation",
          kAuditTags) {
  constexpr std::array names{"fractional", "row1", "row2", "row10", "row9", "end", "restored"};
  const auto publish = [](AtlasDrawAudit& audit, Json draw) {
    for (const auto* event :
         {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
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
    if (index == 0U)
      publish(between_stages, atlas_draw_record(80U, 0U, 5U, -37.25));
  }
  CHECK(between_stages.valid);
  CHECK(between_stages.grid_round_trip);
  for (const auto* scenario :
       {"constant", "only-grow", "only-shrink", "surface-high", "surface-low", "width", "height"}) {
    INFO(scenario);
    const std::string_view kind{scenario};
    const bool replacement =
        kind == "surface-high" || kind == "surface-low" || kind == "width" || kind == "height";
    AtlasDrawAudit audit;
    // These valid draws contain a complete round trip but belong to no stage.
    for (std::uint64_t index = 0U; index != 3U; ++index)
      publish(audit, atlas_draw_record(10U + index, 0U, index == 1U ? 5U : 4U, 0.0));
    CHECK(audit.valid);
    CHECK_FALSE(audit.grid_round_trip);
    for (std::size_t index = 0U; index != names.size(); ++index) {
      std::uint64_t rows = 4U;
      if (kind == "only-grow")
        rows = index < 2U ? 4U : 5U;
      if (kind == "only-shrink")
        rows = index < 2U ? 5U : 4U;
      if (replacement)
        rows = index % 2U == 0U ? 5U : 4U;
      const std::array<std::uint64_t, 7U> first_rows{0U, 1U, 2U, 10U, 9U, 75U - rows, 0U};
      const double top = index == 5U ? 500.0 - static_cast<double>(rows) * 150.0
                                     : (index == 0U || index == 2U ? -37.25 : 0.0);
      auto draw = atlas_draw_record(30U + index, first_rows[index], rows, top);
      if (index != 0U) {
        if (kind == "surface-high")
          draw["surface"] = "000000000000000d000000000000000c";
        if (kind == "surface-low")
          draw["surface"] = "000000000000000b000000000000000d";
        if (kind == "width")
          draw["width"] = 1024U;
        if (kind == "height")
          draw["height"] = scalar(draw, "height") + 1U;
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
      CHECK(audit.staged_transitions ==
            (kind == "only-grow" ? 1U : (kind == "only-shrink" ? 2U : 0U)));
    }
  }
}

TEST_CASE("Source retirement remains independent of a retained sample arena", kAuditTags) {
  SurfaceAudit audit;
  replay_native(audit, 0U, 15U);
  replay_browser(audit, 0U, browser_live_stages);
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

TEST_CASE("Source withdrawal permits claimed initialization to finish before retirement",
          kAuditTags) {
  const auto native_early = GENERATE(false, true);
  const auto browser_early = GENERATE(false, true);
  const auto install_native_timeline = GENERATE(false, true);
  SurfaceAudit audit;
  for (const bool browser : {false, true}) {
    const std::array events =
        browser
            ? std::array{"firefox.workspace.source.admitted",
                         "firefox.workspace.source.claim_outcome", "firefox.workspace.source.ready",
                         "firefox.workspace.source.withdrawal", "firefox.workspace.source.retired"}
            : std::array{"presentation.source.admission.enqueued",
                         "presentation.source.admission.written", "presentation.source.ready",
                         "presentation.source.withdrawal", "presentation.source.retirement"};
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

TEST_CASE("Source cancellation settles the exact unclaimed admission without a ready product",
          kAuditTags) {
  const auto omitted = GENERATE("", "failure", "withdrawal", "retirement");
  SurfaceAudit audit;
  for (const auto* event :
       {"presentation.source.admission.enqueued", "presentation.source.admission.written",
        "presentation.source.withdrawal", "presentation.source.retirement"})
    audit.native(native_surface_record(event));
  audit.browser(browser_surface_record("firefox.workspace.source.admitted"));
  if (std::string_view{omitted} != "withdrawal")
    audit.browser(browser_surface_record("firefox.workspace.source.withdrawal"));
  auto cancelled = browser_surface_record("firefox.workspace.source.import_failed");
  cancelled["code"] = 1U;
  if (std::string_view{omitted} != "failure")
    audit.browser(cancelled);
  if (std::string_view{omitted} != "retirement")
    audit.browser(browser_surface_record("firefox.workspace.source.retired"));
  CHECK(audit.evidence_settled() == std::string_view{omitted}.empty());
  if (std::string_view{omitted}.empty()) {
    audit.browser(cancelled);
    CHECK_FALSE(audit.failure.empty());
  }
}

TEST_CASE("Compatibility submissions preserve each physical layer and reuse its recorded extent",
          "[workspace][audit][copy]") {
  SurfaceAudit audit;
  audit.require_command_trace = true;
  replay_browser(audit, 0, 9);
  const auto arena = SurfaceAudit::identity(arena_high, arena_low);
  const auto first = SurfaceAudit::identity(arena_high, 1012U);
  const auto next = SurfaceAudit::identity(arena_high, 1013U);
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
    audit.browser({{"event", "firefox.workspace.command_allocation"},
                   {"surface", arena},
                   {"source", source},
                   {"fixed_commands", 2U},
                   {"active_commands", active},
                   {"probe_commands", 2U},
                   {"release_commands", 1U}});
  };
  const auto record = [&](std::string_view command, unsigned slot, unsigned width,
                          unsigned release = 0, bool probe = false) {
    audit.browser({{"event", "firefox.workspace.copy_recorded"},
                   {"surface", arena},
                   {"source", source},
                   {"command_buffer", command},
                   {"layer", slot},
                   {"copy_width", width},
                   {"copy_height", width / 2U},
                   {"prior_release", release},
                   {"probe", probe}});
  };
  unsigned publication = 0;
  auto forward = [&](unsigned slot, unsigned active, unsigned copied, unsigned padding,
                     std::string_view command, bool fallback = false, bool probe = false) {
    ++publication;
    auto frame = browser_surface_record("firefox.workspace.frame_forwarded");
    frame.update({{"source", source},
                  {"presentation_revision", publication},
                  {"slot", slot},
                  {"copy_layer", slot},
                  {"content_width", active},
                  {"content_height", active / 2U},
                  {"padding_generation", padding},
                  {"command_buffer", command},
                  {"copy_width", copied},
                  {"copy_height", copied / 2U},
                  {"pixel_probe", probe},
                  {"transfer_sequence", publication},
                  {"timeline_ready", publication * 2U - 1U},
                  {"timeline_release", publication * 2U},
                  {"full_fallback", fallback}});
    audit.browser(frame);
    frame["event"] = "firefox.workspace.frame_dispatched";
    audit.browser(frame);
    return frame;
  };
  const auto complete_probe = [&](Json frame, bool corrupt, unsigned replace_at = 3U,
                                  const Json& replacement = nullptr) {
    frame["event"] = "firefox.workspace.padding_pixel";
    frame["completion"] = "Ok(true)";
    frame["marker_valid"] = true;
    const std::array points{std::pair{8U, 3U}, std::pair{7U, 4U}, std::pair{63U, 31U}};
    const std::array words{0U, UINT32_MAX, 11U};
    for (unsigned i = 0; i < points.size(); ++i) {
      frame.update({{"sample_index", i},
                    {"x", points[i].first},
                    {"y", points[i].second},
                    {"source_rgba", words[i]},
                    {"sample_rgba", words[i] + (corrupt && i == 2)}});
      if (i == replace_at)
        frame["source_rgba"] = frame["sample_rgba"] = replacement;
      audit.browser(frame);
    }
    frame["event"] = "firefox.workspace.copy_completed";
    audit.browser(frame);
  };
  const auto product = [&](unsigned slot) -> Json {
    return {{"fd_verified", true}, {"arena", arena}, {"backing", source},
            {"kind", 1U},          {"source", 23U},  {"publication", publication},
            {"slot", slot}};
  };
  Json canvas = Json::array();
  const auto capture = [&](unsigned slot) {
    canvas.push_back({{"canvas_product", product(slot)},
                      {"canvas_image_draws", 1U},
                      {"submission", publication}});
  };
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
    Json allocation{{"event", "firefox.workspace.command_allocation"},
                    {"surface", arena},
                    {"source", source},
                    {"fixed_commands", 2U},
                    {"active_commands", 0U},
                    {"probe_commands", 2U},
                    {"release_commands", 1U}};
    SECTION("absent") {
      allocation.erase("active_commands");
    }
    SECTION("null") {
      allocation["active_commands"] = nullptr;
    }
    SECTION("numeric string") {
      allocation["active_commands"] = "0";
    }
    SECTION("fractional") {
      allocation["active_commands"] = 0.5;
    }
    SECTION("negative") {
      allocation["active_commands"] = -1;
    }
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
    SECTION("both products drawn in one command buffer") {
      canvas.back()["submission"] = canvas.front().at("submission");
    }
    SECTION("second submit serial absent") {
      canvas.back().erase("submission");
    }
    SECTION("first submit serial zero") {
      canvas.front()["submission"] = 0;
    }
    SECTION("second submit serial negative") {
      canvas.back()["submission"] = -1;
    }
    SECTION("second submit serial malformed") {
      canvas.back()["submission"] = "5";
    }
    SECTION("collection ended before the second draw") {
      CHECK(audit.observe_canvas_copies(Json::array({canvas.front()}), false, 0).at("outcome") ==
            "missing_warmed_copy");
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
  CHECK(coverage.at("warmed").at("first_canvas").at("submission") !=
        coverage.at("warmed").at("canvas").at("submission"));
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
    const auto malformed = GENERATE(Json(nullptr), Json(false), Json("0"), Json(-1), Json(1.0),
                                    Json(std::uint64_t{UINT32_MAX} + 1U));
    record("probe0", 0, 8, 0, true);
    complete_probe(forward(0, 8, 8, 16, "probe0", false, true), false, position, malformed);
    CHECK_FALSE(audit.failure.empty());
  }
}

TEST_CASE("Source publication audit requires exact physical receiver receipts", kAuditTags) {
  for (const std::string_view fault :
       {"none", "missing", "duplicate", "reordered", "arena", "content", "presentation", "transfer",
        "source", "allocation", "source-generation", "source-width"}) {
    INFO("physical receipt fault: " << fault);
    SurfaceAudit audit;
    for (const auto* event : native_surface_events) {
      auto record = native_surface_record(event);
      if (std::string_view{event} == "presentation.source.read_submitted") {
        if (fault == "allocation")
          record["workspace_allocation"] = 999U;
        if (fault == "source")
          record["workspace_source_low"] = 999U;
      }
      if (std::string_view{event} == "presentation.source.ready") {
        if (fault == "source-generation")
          record["sequence"] = 8U;
        if (fault == "source-width")
          record["capacity_width"] = 65U;
      }
      audit.native(record);
    }
    for (const auto* event : browser_surface_events) {
      const std::string_view name{event};
      if (name == "firefox.workspace.copy_completed" && fault == "missing")
        continue;
      auto record = browser_surface_record(event);
      if (name == "firefox.workspace.frame_forwarded" && fault == "transfer") {
        record["transfer_sequence"] = 2U;
        record["timeline_ready"] = 3U;
        record["timeline_release"] = 4U;
      }
      if (name == "firefox.workspace.copy_completed") {
        if (fault == "arena")
          record["surface"] = SurfaceAudit::identity(arena_high, 13U);
        if (fault == "content")
          record["content_sequence"] = 24U;
        if (fault == "presentation")
          record["presentation_revision"] = 2U;
      }
      if (name == "firefox.workspace.frame_dispatched" && fault == "reordered")
        audit.browser(browser_surface_record("firefox.workspace.copy_completed"));
      audit.browser(record);
      if (name == "firefox.workspace.copy_completed" && fault == "duplicate")
        audit.browser(record);
    }
    CHECK(audit.evidence_settled() == (fault == "none"));
    CHECK(audit.joined_failure().empty() == (fault == "none"));
  }
}

TEST_CASE("Source publication joins survive independent drains and retirement before copy evidence",
          kAuditTags) {
  SurfaceAudit audit;
  for (const auto* event : browser_surface_events)
    if (std::string_view{event} != "firefox.workspace.copy_completed")
      audit.browser(browser_surface_record(event));
  replay_native(audit);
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

TEST_CASE("Direct fallback custody requires positive source read settlement without copy evidence",
          kAuditTags) {
  for (const std::string_view fault :
       {"none", "missing", "mode", "copy", "early-destruction", "pending-release"}) {
    INFO("direct receipt fault: " << fault);
    SurfaceAudit audit;
    const auto native = direct_native_records(audit, true);
    const auto browser = [&](const char* event) {
      audit.browser(browser_surface_record(event, arena_low, true));
    };
    for (std::size_t stage = 0U; stage < 13U; ++stage)
      native(native_surface_events[stage]);
    for (std::size_t stage = 0U; stage < browser_live_stages; ++stage) {
      if (std::string_view{browser_surface_events[stage]} == "firefox.workspace.copy_completed")
        continue;
      browser(browser_surface_events[stage]);
      if (std::string_view{browser_surface_events[stage]} == "iced.surface.texture_create")
        browser("iced.surface.source_texture_create");
    }
    REQUIRE(audit.failure.empty());
    CHECK(audit.evidence_settled());
    CHECK_FALSE(audit.joined_failure().empty());
    if (fault == "none") {
      const auto receipt = browser_surface_record("firefox.workspace.frame_dispatched");
      const Json product{{"fd_verified", true},
                         {"arena", receipt.at("arena")},
                         {"backing", receipt.at("source")},
                         {"kind", receipt.at("content_session")},
                         {"source", receipt.at("content_sequence")},
                         {"publication", receipt.at("presentation_revision")},
                         {"slot", receipt.at("slot")}};
      const auto canvas = Json::array(
          {{{"canvas_image_draws", 1U}, {"canvas_product", product}, {"submission", 1U}}});
      CHECK(audit.observe_canvas_copies(Json::array(), false, 0).at("outcome") ==
            "missing_submitted_route");
      const auto coverage = audit.observe_canvas_copies(canvas, false, 0);
      CHECK(coverage.at("outcome") == "copy_route_unavailable");
      CHECK(coverage.at("copies") == 0U);
      auto mixed = audit;
      replay_browser(mixed, 0, 8, 13U);
      auto allocation = browser_surface_record("firefox.workspace.command_allocation", 13U);
      allocation.update({{"fixed_commands", 2U},
                         {"active_commands", 0U},
                         {"probe_commands", 0U},
                         {"release_commands", 1U}});
      mixed.browser(allocation);
      CHECK(mixed.observe_canvas_copies(Json::array(), false, 0).at("outcome") ==
            "copy_route_unavailable");
      mixed.browser(browser_surface_record("firefox.workspace.source.ready", 13U));
      const auto routes = mixed.observe_canvas_copies(Json::array(), false, 0);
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
    if (fault != "pending-release")
      browser("iced.frame.draw_settled");
    if (fault == "early-destruction")
      browser("iced.surface.source_texture_destroyed");
    if (fault == "copy")
      browser("firefox.workspace.copy_completed");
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

TEST_CASE("Release-only custody settles exact GPU work without creating a page sample",
          kAuditTags) {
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
  const auto& state = audit.surfaces.at(SurfaceAudit::identity(arena_high, arena_low));
  CHECK(state.receipts.at(1U).release_only);
  CHECK(state.receipts.at(1U).direct_sampling == direct);
  CHECK(state.transfers.at({1U, 1U}).released);
  CHECK(state.samples.empty());
  CHECK(state.custody.empty());
  CHECK(audit.draws.empty());
}

TEST_CASE("Two completed outputs join independent presentation and release-only custody",
          kAuditTags) {
  SurfaceAudit audit;
  record_source_transfer(audit);
  for (std::size_t stage = 4U; stage < 15U; ++stage) {
    auto record = native_surface_record(native_surface_events[stage]);
    if (stage < 7U)
      record["surface_low"] = 1013U;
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
    const auto source = SurfaceAudit::identity(arena_high, 1013U);
    if (stage < 9U)
      record["surface"] = source;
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
  const auto& state = audit.surfaces.at(SurfaceAudit::identity(arena_high, arena_low));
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

TEST_CASE("Release-only receipts require unique physical identity and completion", kAuditTags) {
  const std::string fault = GENERATE(
      "missing_submission", "missing_completion", "duplicate_submission", "duplicate_completion",
      "source", "publication", "transfer", "session", "frame", "ready", "release", "slot", "layer");
  CAPTURE(fault);
  SurfaceAudit audit;
  record_source_transfer(audit);
  auto submitted = release_only_record("firefox.workspace.release_only_submitted");
  auto completed = release_only_record("firefox.workspace.release_only_completed");
  if (fault == "source")
    completed["source"] = SurfaceAudit::identity(arena_high, 13U);
  if (fault == "publication")
    completed["presentation_revision"] = 2U;
  if (fault == "transfer")
    completed["transfer_sequence"] = 2U;
  if (fault == "session")
    completed["content_session"] = 2U;
  if (fault == "frame")
    completed["content_sequence"] = 24U;
  if (fault == "ready")
    completed["timeline_ready"] = 3U;
  if (fault == "release")
    completed["timeline_release"] = 4U;
  if (fault == "slot" || fault == "layer")
    submitted[fault] = 0U;
  if (fault != "missing_submission")
    audit.browser(submitted);
  if (fault == "duplicate_submission")
    audit.browser(submitted);
  if (fault != "missing_completion")
    audit.browser(completed);
  if (fault == "duplicate_completion")
    audit.browser(completed);
  CHECK_FALSE(audit.evidence_settled());
}

TEST_CASE("Release-only terminal custody requires positive native completion or retained ownership",
          kAuditTags) {
  const bool retained = GENERATE(false, true);
  SurfaceAudit audit;
  record_source_transfer(audit, false);
  audit.browser(release_only_record("firefox.workspace.release_only_submitted"));
  audit.native({{"event", "shutdown.requested"}});
  audit.native({{"event", "shutdown.firefox_terminal"}});
  REQUIRE(audit.failure.empty());
  CHECK_FALSE(audit.evidence_settled());
  audit.native(native_surface_record(retained ? "presentation.terminal_read.retained"
                                              : "presentation.terminal_read.completed"));
  if (!retained)
    audit.native(native_surface_record("presentation.retirement"));
  REQUIRE(audit.evidence_settled());
  CHECK(audit.joined_failure().empty());
  const auto& state = audit.surfaces.at(SurfaceAudit::identity(arena_high, arena_low));
  CHECK(state.receipts.at(1U).stage == 2U);
  CHECK(state.transfers.at({1U, 1U}).terminal ==
        (retained ? SurfaceAudit::TerminalRead::Retained : SurfaceAudit::TerminalRead::Completed));
}

TEST_CASE("Capacity retry preserves logical publication with a new physical source transfer",
          kAuditTags) {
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

TEST_CASE("Unacquired offers reject invented physical settlement receipts", kAuditTags) {
  for (const auto* event : {"firefox.workspace.frame_released", "firefox.workspace.copy_completed",
                            "firefox.workspace.read_settled"}) {
    SurfaceAudit audit;
    record_source_transfer(audit, false);
    REQUIRE(audit.evidence_settled());
    audit.browser(browser_surface_record(event));
    CHECK_FALSE(audit.failure.empty());
  }
}

TEST_CASE("Detached unacquired offers retire without inventing physical read custody", kAuditTags) {
  SurfaceAudit audit;
  record_source_transfer(audit, false);
  audit.browser(browser_surface_record("firefox.workspace.source.withdrawal"));
  REQUIRE(audit.failure.empty());
  CHECK(audit.evidence_settled());
  const auto& state = audit.surfaces.at(SurfaceAudit::identity(arena_high, arena_low));
  CHECK(state.receipts.empty());
  CHECK_FALSE(state.transfers.begin()->second.releasing);
  CHECK(state.samples.empty());
}

TEST_CASE("Source admission audit requires canonical allocation provenance", kAuditTags) {
  for (const auto* field :
       {"sequence", "capacity_width", "capacity_height", "workspace_source_high",
        "workspace_source_low", "workspace_allocation", "workspace_bytes", "workspace_pitch",
        "workspace_width", "workspace_height"}) {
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

TEST_CASE("held placeholder motion evidence uses only the target hover interval", kAuditTags) {
  for (const std::string_view timing : {"earlier", "during", "later"}) {
    BrowserAudit audit;
    const Json motion{
      {"event", "integration.explore_mouse"},
      {"detail", "shared-input-admitted"},
      {"a", 150.0},
      {"b", 50.0},
      {"c", static_cast<std::uint64_t>(mmltk::controller::WorkspaceMouseKind::Motion)}};
    audit.consume(motion);
    auto draw = atlas_draw_record(77U, 10U, 4U, 0.0);
    draw["ready_slots"] = std::vector<bool>{true, false};
    for (const auto* event :
         {"iced.gallery.source", "iced.surface.sample_acquired", "iced.surface.draw_encoded"}) {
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
    if (timing == "during")
      audit.consume(motion);
    audit.consume({{"event", "integration.pending_hover"}, {"a", 41U}, {"b", 77U}});
    if (timing == "later")
      audit.consume(motion);
    CHECK(audit.held_placeholder_motion(41U, 77U) == (timing == "during"));
    CHECK_FALSE(audit.held_placeholder_motion(40U, 77U));
    CHECK_FALSE(audit.held_placeholder_motion(41U, 78U));
  }
}

TEST_CASE("fixed gallery return rejects any intermediate readiness or ready-pixel loss",
          kAuditTags) {
  for (const std::string_view defect : {"none", "placeholder", "missing-cell", "black-cell",
                                        "wrong-cell", "origin", "capacity", "clip"}) {
    INFO(defect);
    AtlasDrawAudit audit;
    constexpr std::array names{"return-cached", "return-aligned", "return-extra",
                               "return-restored"};
    for (std::size_t step = 0U; step < names.size(); ++step) {
      const auto rows = step == 2U ? 6U : 5U;
      auto draw = atlas_draw_record(300U + step, 0U, rows, step == 2U ? -75.0 : 0.0);
      draw["clip"][3] = 712.5;
      std::vector<std::uint64_t> indices(rows * 4U);
      std::iota(indices.begin(), indices.end(), 0U);
      draw["visible_indices"] = indices;
      draw["ready_slots"] = std::vector<bool>(indices.size(), true);
      if (step == 2U && defect == "placeholder")
        draw["ready_slots"][0] = false;
      auto source = draw;
      source["event"] = "iced.gallery.source";
      audit.consume(source);
      auto acquired = draw;
      acquired["event"] = "iced.surface.sample_acquired";
      audit.consume(acquired);
      if (step == 2U && defect == "origin")
        draw["row_origin"] = 8U;
      if (step == 2U && defect == "capacity")
        draw["content_height"] = 600U;
      if (step == 2U && defect == "clip")
        draw["clip"][3] = 750.0;
      audit.consume(draw);
      for (const auto index : indices) {
        if (step == 2U && defect == "missing-cell" && index == 0U)
          continue;
        auto pixel = draw;
        pixel["event"] = "integration.atlas_ready_cell";
        pixel["compiled_index"] = index;
        pixel["sampled_pixels"] = 16U;
        pixel["cell_sample_x"] = 50000U;
        pixel["cell_sample_y"] = 50000U;
        pixel["cell_sample_rgba"] =
            step == 2U && defect == "wrong-cell" && index == 0U ? 0xff806040U : 0xff705030U;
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

TEST_CASE("physical ledger distinguishes abandonment and rejects obsolete image copies",
          kAuditTags) {
  for (const std::string_view defect :
       {"none", "settlement", "early-release", "native-copy", "capture"}) {
    SurfaceAudit audit;
    replay_native(audit);
    for (const auto* event : browser_surface_events) {
      if (std::string_view{event} == "iced.surface.draw_submitted")
        continue;
      if (std::string_view{event} == "iced.frame.draw_settled") {
        if (defect == "early-release")
          audit.browser(browser_surface_record("iced.frame.sample_released"));
        if (defect == "settlement")
          continue;
        event = "iced.frame.draw_abandoned";
      }
      audit.browser(browser_surface_record(event));
    }
    if (defect == "native-copy")
      audit.native(native_surface_record("presentation.copy.started"));
    if (defect == "capture")
      audit.browser(browser_surface_record("iced.surface.capture_encoded"));
    CHECK(audit.joined_failure().empty() == (defect == "none"));
  }
}

TEST_CASE("read admission checks actual eligible demand and independently clipped neighbor windows",
          kAuditTags) {
  for (const std::string_view defect : {"none", "immediate", "preferred", "outside"}) {
    NativeAudit audit;
    Json admission{{"kind", "gui_runtime"},
                   {"event", "gallery.read.scheduled"},
                   {"sequence", 7U},
                   {"detail", 20U},
                   {"admission_position", 20U},
                   {"admission_columns", 4U},
                   {"admission_first_row", 6U},
                   {"admission_row_count", 5U},
                   {"admission_forward", true},
                   {"admission_tier", 2U},
                   {"admission_immediate_eligible", 0U},
                   {"admission_forward_eligible", 0U},
                   {"admission_backward_eligible", 7U}};
    if (defect == "immediate")
      admission["admission_immediate_eligible"] = 1U;
    if (defect == "preferred")
      admission["admission_forward_eligible"] = 1U;
    if (defect == "outside")
      admission["admission_position"] = 0U;
    audit.consume(admission);
    CHECK(audit.admission_seen);
    CHECK(audit.admission_priority_valid == (defect == "none"));
  }
}

TEST_CASE("cached viewport evidence joins initial readiness before new read admission",
          kAuditTags) {
  for (const bool forward : {false, true}) {
    for (const bool restored_first : {false, true}) {
      NativeAudit audit;
      audit.consume({{"kind", "gui_runtime"},
                     {"owner", "explore"},
                     {"event", "acceptance.placeholder.slot"},
                     {"sequence", 7U},
                     {"value", 0U},
                     {"detail", 20U},
                     {"capacity_width", 1U}});
      audit.consume({{"kind", "gui_runtime"},
                     {"owner", "explore"},
                     {"event", "acceptance.placeholder.slot"},
                     {"sequence", 7U},
                     {"value", 1U},
                     {"detail", 21U},
                     {"capacity_width", 0U}});
      const Json restored{{"kind", "gui_runtime"},
                          {"owner", "explore"},
                          {"event", "acceptance.placeholder.complete"},
                          {"sequence", 7U},
                          {"value", 2U},
                          {"capacity_width", 1U},
                          {"admission_columns", 2U},
                          {"admission_first_row", 10U},
                          {"admission_row_count", 1U},
                          {"admission_forward", forward}};
      const Json admission{{"kind", "gui_runtime"},
                           {"owner", "explore"},
                           {"event", "gallery.read.scheduled"},
                           {"sequence", 7U},
                           {"detail", 21U},
                           {"admission_position", 21U},
                           {"admission_columns", 2U},
                           {"admission_first_row", 10U},
                           {"admission_row_count", 1U},
                           {"admission_forward", forward},
                           {"admission_tier", 0U}};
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
