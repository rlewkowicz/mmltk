#include "pch_std.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "pch_json.h"
#include "audit_facts.h"
#include "audits/browser_audit.h"
#include "audits/native_audit.h"
#include "capture/pixel_audit.h"
#include "session.h"
#include "audits/surface_audit.h"
#include "backend/models/rfdetr/contract/encoder_pretraining.h"
#include "backend/models/rfdetr/contract/model_topology.h"
#include "controller/contracts/integration_control.h"
#include "controller/contracts/integration_scenarios.h"

namespace {
namespace rf = mmltk::backend::models::rfdetr;
using Json = nlohmann::json;
}  // namespace

namespace mmltk::acceptance::wayland {
TEST_CASE("Validate to Explore requires real gallery pixel evidence", "[workspace][audit][pixel]") {
  const auto defect = GENERATE("none", "control", "source", "presentation", "sampled", "visible",
                               "placeholder", "background", "missing_tile", "unbounded");
  BrowserAudit audit;
  Json record{{"event", "integration.workflow.pixels"},
              {"detail", "validate-to-explore"},
              {"control", "explore.gallery.workspace"},
              {"a", 7U},
              {"b", 9U},
              {"c", 64U},
              {"d", 48U},
              {"ready_tile", true},
              {"matched", true},
              {"compiled_index", 0U},
              {"sample_width", 8U},
              {"sample_height", 8U}};
  if (std::string_view{defect} == "control")
    record["control"] = "validate.detail.image";
  if (std::string_view{defect} == "source")
    record["a"] = 0U;
  if (std::string_view{defect} == "presentation")
    record["b"] = 0U;
  if (std::string_view{defect} == "sampled")
    record["c"] = 0U;
  if (std::string_view{defect} == "visible")
    record["d"] = 11U;
  if (std::string_view{defect} == "placeholder")
    record["ready_tile"] = false;
  if (std::string_view{defect} == "background") {
    record["d"] = 0U;
    record["matched"] = false;
  }
  if (std::string_view{defect} == "missing_tile")
    record.erase("compiled_index");
  if (std::string_view{defect} == "unbounded") {
    record["sample_width"] = 100U;
    record["c"] = 800U;
    record["d"] = 800U;
  }
  audit.consume(record);
  CHECK(audit.validate_to_explore_pixels == (std::string_view{defect} == "none"));
}

TEST_CASE("display confidence audit requires exact edits and reversible paired pixels",
          "[workspace][audit][validation]") {
  BrowserAudit audit;
  for (unsigned stage = 0U; stage < 9U; ++stage) {
    const double value = stage < 6U ? 0.437 : stage == 7U ? 1.0 : 0.0;
    const unsigned revision = stage < 6U ? 2U : stage - 3U;
    audit.consume({{"event", "integration.validation_confidence_edit"},
                   {"a", stage},
                   {"b", value},
                   {"c", revision},
                   {"d", 1U}});
    if (stage >= 6U)
      audit.consume({{"event", "integration.validation_confidence_pixels"},
                     {"control", "validate.samples.atlas"},
                     {"stage", stage},
                     {"threshold", value},
                     {"detections", 300U},
                     {"minimum", 0.01},
                     {"maximum", 0.25},
                     {"clean", 8U},
                     {"generation", 1U},
                     {"revision", revision},
                     {"different", stage == 7U ? 50U : 0U},
                     {"matched", true}});
  }
  REQUIRE(audit.validation_confidence_complete());
  SECTION("rounded value") {
    audit.validation_confidence_edits[0]["b"] = 0.44;
  }
  SECTION("arrow increment") {
    audit.validation_confidence_edits[3]["b"] = 1.0;
  }
  SECTION("extra persistence") {
    audit.validation_confidence_edits[4]["c"] = 3U;
  }
  SECTION("inference restarted") {
    audit.validation_confidence_pixels[1]["generation"] = 2U;
  }
  SECTION("clean regenerated") {
    audit.validation_confidence_pixels[1]["clean"] = 9U;
  }
  SECTION("no removed pixels") {
    audit.validation_confidence_pixels[1]["different"] = 0U;
  }
  SECTION("lower threshold did not restore") {
    audit.validation_confidence_pixels[2]["different"] = 20U;
  }
  SECTION("missing proof") {
    audit.validation_confidence_pixels.pop_back();
  }
  CHECK_FALSE(audit.validation_confidence_complete());
}

TEST_CASE("validation controls require rendered names right-preview placement and narrow stacking",
          "[workspace][audit][validation]") {
  BrowserAudit audit;
  for (const std::string stage : {"atlas", "wide", "narrow"}) {
    const bool wide = stage == "wide";
    audit.validation_layout[{stage, "validate.samples.atlas"}] = {500, 100, wide ? 570.0 : 300.0,
                                                                  400};
    audit.validation_layout[{stage, "validate.gt.group"}] = {500, 510, 250, 47};
    const double x = wide ? 768.0 : 500.0, y = wide ? 510.0 : 572.0;
    audit.validation_layout[{stage, "validate.pred.group"}] = {x, y, 250, 47};
    audit.validation_layout[{stage, "Ground truth"}] = {500, 510, 140, 21};
    audit.validation_layout[{stage, "Detections"}] = {x, y, 100, 21};
    audit.consume({{"event", "integration.validation_text"},
                   {"control", "Display confidence (preview only)"},
                   {"detail", stage},
                   {"a", 100},
                   {"b", 20},
                   {"c", 150},
                   {"d", 32}});
  }
  REQUIRE(audit.validation_layout_complete());
  SECTION("old ground truth spelling") {
    audit.validation_layout.erase({"atlas", "Ground truth"});
    audit.validation_layout[{"atlas", "Groundtruth"}] = {500, 510, 140, 21};
  }
  SECTION("missing detections label") {
    audit.validation_layout.erase({"narrow", "Detections"});
  }
  SECTION("separate confidence and preview labels") {
    audit.validation_layout.erase({"atlas", "Display confidence (preview only)"});
    audit.validation_layout[{"atlas", "Display confidence"}] = {100, 20, 150, 16};
    audit.validation_layout[{"atlas", "Preview only"}] = {100, 36, 150, 16};
  }
  SECTION("missing preview qualification") {
    audit.validation_layout.erase({"wide", "Display confidence (preview only)"});
    audit.validation_layout[{"wide", "Display confidence"}] = {100, 20, 150, 16};
  }
  SECTION("left preview") {
    audit.validation_layout[{"atlas", "validate.gt.group"}][0] = 100;
  }
  SECTION("clipped text") {
    audit.validation_layout[{"wide", "Ground truth"}][2] = 255;
  }
  SECTION("missing spacing") {
    audit.validation_layout[{"atlas", "validate.pred.group"}][1] = 557;
  }
  SECTION("unstacked narrow") {
    audit.validation_layout[{"narrow", "validate.pred.group"}] = {770, 510, 250, 47};
  }
  SECTION("wide layout still stacks") {
    audit.validation_layout[{"wide", "validate.pred.group"}] = {500, 572, 250, 47};
    audit.validation_layout[{"wide", "Detections"}] = {500, 572, 100, 21};
  }
  CHECK_FALSE(audit.validation_layout_complete());
}

TEST_CASE(
    "Scratch controls show the checked marker, active source and Resume state at every checkpoint",
    "[workspace][audit][scratch]") {
  BrowserAudit audit;
  const auto& encoder = *rf::find_encoder_pretraining_asset(rf::BackboneKind::PeCoreTiny);
  audit.consume({{"event", "integration.scratch.prepared"},
                 {"detail", encoder.sha256},
                 {"a", "2"},
                 {"b", "1"},
                 {"c", "0"}});
  audit.consume({{"event", "integration.scratch.fresh-session"}, {"a", "3"}});
  audit.consume({{"event", "integration.scratch.resumed-session"}, {"a", "4"}, {"b", "5"}});
  for (unsigned stage = 0; stage < 4; ++stage) {
    auto capture = [&](unsigned index, const char* control, Json counts) {
      counts.update({{"event", "integration.scratch.pixels"},
                     {"control", control},
                     {"stage", stage},
                     {"index", index},
                     {"sampled", 200},
                     {"matched", true}});
      audit.consume(counts);
    };
    capture(
        0, "train.model.from_scratch",
        {{"ordinary_ink", 19}, {"mark", stage == 1 ? 100 : 0}, {"outline", stage == 1 ? 0 : 32}});
    capture(1, "train.model.custom_weights", {{"ordinary", 153}, {"ordinary_ink", 20}});
    if (stage < 2)
      capture(2, "train.model.resume",
              {{"disabled", 140}, {"disabled_ink", 32}, {"ordinary_ink", 0}});
    else
      capture(2, "train.model.resume", {{"selected", 160}, {"selected_ink", 19}});
  }
  REQUIRE(audit.scratch_complete());
  SECTION("missing tick") {
    audit.scratch_pixels.at({1, 0})["mark"] = 0;
  }
  SECTION("stale check after restoration") {
    audit.scratch_pixels.at({3, 0})["mark"] = 25;
  }
  SECTION("unpainted source") {
    audit.scratch_pixels.at({2, 1})["ordinary_ink"] = 0;
  }
  SECTION("enabled Resume text on a disabled button") {
    audit.scratch_pixels.at({0, 2})["ordinary_ink"] = 13;
  }
  SECTION("missing active Resume fill") {
    audit.scratch_pixels.at({3, 2})["selected"] = 0;
  }
  CHECK_FALSE(audit.scratch_complete());
}

TEST_CASE("Benchmark override uses its declared accent on both label and outline",
          "[workspace][audit][benchmark]") {
  const int mismatch = GENERATE(-3, -2, -1, 0, 4, 8, 12);
  std::array colors{0.1, 0.7, 0.5, 1.0, 0.9, 0.9, 0.9, 1.0, 0.1, 0.7, 0.5, 1.0, 0.2, 0.2, 0.2, 1.0};
  if (mismatch == 4 || mismatch == 12)
    std::copy_n(colors.begin(), 4, colors.begin() + mismatch);
  else if (mismatch >= 0)
    colors[static_cast<std::size_t>(mismatch)] = 0.8;
  BrowserAudit audit;
  audit.consume({{"event", "integration.rendered_style"},
                 {"control", "train.dataset.benchmark_override"},
                 {"detail", "benchmark-accent"},
                 {"a", 0.1},
                 {"b", 0.7},
                 {"c", 0.5},
                 {"d", 1.0},
                 {"checkbox", colors},
                 {"render_key", "2"},
                 {"marker_ink", mismatch == -3 ? 0 : 32},
                 {"label_ink", mismatch == -2 ? 0 : 300}});
  CHECK(audit.benchmark_accent == (mismatch == -1));
}

TEST_CASE(
    "benchmark radio audit requires every real choice, current visibility and settled restoration",
    "[workspace][audit][benchmark]") {
  const bool baseline_enabled = GENERATE(false, true);
  const unsigned baseline_dataset = GENERATE(0U, 1U);
  const unsigned baseline_validation = GENERATE(0U, 1U, 2U);
  constexpr const char* benchmark_override = "train.dataset.benchmark_override";
  BrowserAudit audit;
  const auto record = [&](const char* event, const std::string& control, const char* detail,
                          std::array<double, 4> values) {
    audit.consume({{"event", event},
                   {"control", control},
                   {"detail", detail},
                   {"a", static_cast<std::uint64_t>(values[0])},
                   {"b", values[1]},
                   {"c", values[2]},
                   {"d", values[3]}});
  };
  record(
      "integration.benchmark_baseline", benchmark_override, "native-settled",
      {baseline_enabled ? 1.0 : 0.0, double(baseline_dataset), double(baseline_validation), 10.0});
  constexpr std::array controls{"train.dataset.benchmark.custom", "train.dataset.benchmark.coconut",
                                "train.dataset.validation.coconut",
                                "train.dataset.validation.stock",
                                "train.dataset.validation.coconut_stock"};

  struct Step {
    const char* control;
    unsigned dataset;
    unsigned validation;
    bool enabled;
  };

  const std::array sequence{
    Step{benchmark_override, baseline_dataset, baseline_validation, true},
    Step{controls[1], 1U, baseline_validation, true},
    Step{controls[3], 1U, 1U, true},
    Step{controls[4], 1U, 2U, true},
    Step{controls[2], 1U, 0U, true},
    Step{controls[0], 0U, 0U, true},
    Step{controls[1], 1U, 0U, true},
    Step{"train.dataset.browse", 1U, 0U, true},
    Step{controls[2U + baseline_validation], 1U, baseline_validation, true},
    Step{controls[baseline_dataset], baseline_dataset, baseline_validation, true},
    Step{benchmark_override, baseline_dataset, baseline_validation, baseline_enabled},
    Step{benchmark_override, baseline_dataset, baseline_validation, false}};
  for (std::size_t index = 0; index != sequence.size(); ++index) {
    const auto& step = sequence[index];
    const bool keyboard = index == 2U || index == 3U;
    record("integration.benchmark_click", step.control, keyboard ? "keyboard" : "real-click",
           {double(index), 1.0, 0.0, 0.0});
    if (keyboard)
      record("integration.workflow_keyboard", step.control, index == 2U ? "Space" : "Enter", {});
    record("integration.benchmark_choice", step.control, "native-settled",
           {double(index), double(step.dataset), double(step.validation), 11.0 + double(index)});
    for (std::size_t choice = 0; choice != controls.size(); ++choice) {
      const double present = step.enabled && (choice < 2U || step.dataset == 1U) ? 1.0 : 0.0;
      record("integration.benchmark_visibility", controls[choice], "current-tree",
             {double(index), present, present, 11.0 + double(index)});
    }
  }
  record("integration.benchmark_inactive", "train.dataset.browse", "unchanged",
         {7.0, 1.0, 18.0, 0.0});
  REQUIRE(audit.benchmark_choices_complete());
  if (baseline_enabled) {
    auto unchanged = audit;
    unchanged.benchmark_choices.at(0U).second[3] = 10.0;
    for (const char* control : controls)
      unchanged.benchmark_visibility.at({0U, control})[3] = 10.0;
    CHECK(unchanged.benchmark_choices_complete());
  }
  SECTION("missing inactive evidence") {
    audit.benchmark_inactive = false;
  }
  SECTION("missing option") {
    audit.benchmark_choices.erase(3U);
  }
  SECTION("missing focused activation") {
    audit.workflow_keyboard.erase(controls[3]);
  }
  SECTION("missing click") {
    audit.benchmark_clicks.erase(4U);
  }
  SECTION("missing hidden evidence") {
    audit.benchmark_visibility.erase({11U, controls[0]});
  }
  SECTION("cumulative rendered control cannot prove hidden") {
    audit.benchmark_visibility.at({11U, controls[0]})[2] = 1.0;
  }
  SECTION("unsettled choice") {
    audit.benchmark_choices.at(2U).second[3] = 10.0;
  }
  SECTION("wrong retained validation") {
    audit.benchmark_choices.at(10U).second[2] = 4.0;
  }
  SECTION("missing original state") {
    audit.benchmark_baseline.reset();
  }
  SECTION("local compile handoff missing") {
    audit.benchmark_choices.erase(11U);
  }
  CHECK_FALSE(audit.benchmark_choices_complete());
}

TEST_CASE("browser adapter evidence requires the compositor display device",
          "[workspace][audit][device]") {
  BrowserAudit audit;
  audit.consume({{"event", "firefox.adapter.selected"},
                 {"display_pci_bus_id", "0000:09:00.0"},
                 {"adapter_pci_bus_id", "0000:09:00.0"}});
  CHECK_FALSE(audit.failed_before_termination());
  const auto selected = GENERATE("", "0000:02:00.0");
  audit.consume({{"event", "firefox.adapter.selected"},
                 {"display_pci_bus_id", "0000:09:00.0"},
                 {"adapter_pci_bus_id", selected}});
  CHECK(audit.failed_before_termination());
}

TEST_CASE("pixel evidence joins exact physical samples and includes alpha",
          "[workspace][audit][pixel]") {
  const Json native{{"event", "presentation.pixel"},
                    {"surface_high", 1U},
                    {"surface_low", 2U},
                    {"presentation_revision", 7U},
                    {"source_session", 1U},
                    {"source_instance", 3U},
                    {"source_revision", 9U},
                    {"clean_revision", 8U},
                    {"source_observation_revision", 11U},
                    {"source_width", 384U},
                    {"source_height", 384U},
                    {"content_width", 384U},
                    {"content_height", 384U},
                    {"capacity_width", 894U},
                    {"capacity_height", 1080U},
                    {"allocation_generation", 2U},
                    {"transfer_sequence", 4U},
                    {"timeline_ready", 7U},
                    {"workspace_source_high", 3U},
                    {"workspace_source_low", 4U},
                    {"workspace_allocation", 8U},
                    {"sample_rgba", 0xff705030U}};
  const std::string surface = SurfaceAudit::native_identity(native);
  const auto pixel = [&](const char* event, const char* boundary) {
    Json record{{"event", event},
                {"boundary", boundary},
                {"surface", surface},
                {"source", "00000000000000030000000000000004"},
                {"presentation_revision", 7U},
                {"content_session", 1U},
                {"content_sequence", 9U},
                {"frame_revision", 9U},
                {"content_width", 384U},
                {"content_height", 384U},
                {"width", 894U},
                {"height", 1080U},
                {"transfer_sequence", 4U},
                {"timeline_ready", 7U},
                {"timeline_release", 8U},
                {"layer", 0U},
                {"slot", 1U},
                {"sample_rgba", 0xff705030U}};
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
  const auto fill = [&](PixelBoundaryAudit& audit, Json changed, bool missing = false,
                        bool all_black = false, std::string_view missing_owner = {},
                        std::uint64_t publication = 7U, bool direct = false) {
    constexpr std::array<unsigned, 5> coordinates{0U, 191U, 383U, 191U, 383U};
    for (std::size_t index = 0U; index < 25U; ++index) {
      for (auto record : {changed, mailbox, imported, native}) {
        if (direct && record.value("event", "") == "firefox.workspace.pixel")
          continue;
        record["direct_sampling"] = direct;
        if (!missing_owner.empty() && (record.value("boundary", "") == missing_owner ||
                                       record.value("event", "") == missing_owner))
          continue;
        if (missing && index == 24U && record.value("event", "") == "iced.surface.pixel")
          continue;
        record["presentation_revision"] = publication;
        record["sample_index"] = index;
        if (!record.contains("sample_x"))
          record["sample_x"] = coordinates[index % 5U];
        record["sample_y"] = coordinates[index / 5U];
        if (all_black)
          record["sample_rgba"] = 0xff000000U;
        audit.consume(record);
      }
    }
    auto edge = native;
    edge["event"] = "presentation.frame.edge";
    edge["presentation_revision"] = publication;
    edge["direct_sampling"] = direct;
    if (missing_owner != "presentation.frame.edge")
      audit.consume(edge);
    auto forwarded = imported;
    forwarded["event"] = "firefox.workspace.frame_forwarded";
    forwarded["presentation_revision"] = publication;
    forwarded["direct_sampling"] = direct;
    if (changed.value("typed_source", false)) {
      forwarded.update({{"typed_source", true},
                        {"source_generation", 15U},
                        {"source_epoch", 33U},
                        {"sample_pitch", 1216U},
                        {"sample_plane", changed.at("sample_plane")},
                        {"sample_swap", changed.at("sample_swap")},
                        {"sample_bias", 9U},
                        {"sample_range", 1400832U}});
    }
    if (missing_owner != "firefox.workspace.frame_forwarded")
      audit.consume(forwarded);
  };
  for (const bool direct : {false, true})
    for (const bool initially_complete : {false, true}) {
      PixelBoundaryAudit stream;
      stream.stream_history = true;
      constexpr std::uint64_t first = (1ULL << 60) + 7;
      fill(stream, owned, false, false, initially_complete ? "" : "iced.surface.pixel", first,
           direct);
      for (std::uint64_t publication = first + 1;
           publication <= first + kAcceptanceRecordLimit + 64; ++publication) {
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
      for (const auto joined : stream.joined)
        CHECK(joined == (direct ? 0U : 1U));
      CHECK(stream.copy_probe_omission_proven() == direct);
      auto conflicting = native;
      conflicting.update({{"presentation_revision", first},
                          {"direct_sampling", direct},
                          {"sample_index", 0U},
                          {"sample_x", 0U},
                          {"sample_y", 0U},
                          {"sample_rgba", 0x00705030U}});
      stream.consume(conflicting);
      CHECK_FALSE(stream.failure.empty());
      CHECK_FALSE(stream.raw_complete());
    }
  for (unsigned plane : {0U, 466944U})
    for (unsigned swap : {0U, 1U}) {
      auto typed = owned;
      typed.update({{"typed_source", true},
                    {"probe_stamp", 0x4d4d4c54U},
                    {"probe_width", 384U},
                    {"probe_height", 384U},
                    {"probe_request_word", 7U},
                    {"sample_plane", plane},
                    {"sample_swap", swap}});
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
    if (fault == "alpha")
      changed["sample_rgba"] = 0x00705030U;
    PixelBoundaryAudit direct;
    fill(direct, changed, fault == "missing", false, {}, 7U, true);
    if (fault == "copy")
      direct.consume(imported);
    if (fault == "source" || fault == "mode") {
      auto forwarded = imported;
      forwarded["event"] = "firefox.workspace.frame_forwarded";
      forwarded["direct_sampling"] = fault != "mode";
      if (fault == "source")
        forwarded["source"] = "00000000000000030000000000000005";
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
  for (const auto field : {"sample_rgba", "content_session", "frame_revision", "width", "height",
                           "layer", "slot", "sample_x"}) {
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
  for (const auto field :
       {"source_instance", "clean_revision", "source_observation_revision", "content_x",
        "allocation_generation", "capacity_width", "timeline_ready"}) {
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
  const auto audit_weight = [&](const Json& weight) {
    PixelBoundaryAudit result;
    fill(result, owned);
    auto changed = canvas;
    changed["source_weight"] = weight;
    result.consume(changed);
    return result;
  };
  for (const auto& weight : {Json{}, Json(-0.1), Json(1.1), Json("1")}) {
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
  all_black.consume(
      {{"event", "integration.viewer_complete"}, {"detail", "square"}, {"a", 7U}, {"b", 9U}});
  CHECK(all_black.failure.empty());
  CHECK(all_black.raw_complete());
  CHECK_FALSE(all_black.viewer_nonblack_complete());
  canvas["sample_rgba"] = 0xff705030U;
  const Json selected{
    {"event", "integration.viewer_complete"}, {"detail", "square"}, {"a", 7U}, {"b", 9U}};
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
    CHECK(dropped_edge.samples.at({surface, 7U})
              .native.at({"00000000000000030000000000000004", 4U})
              .publication_fact.empty());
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
    if (allocation)
      failed["source"] = "00000000000000030000000000000005";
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
    for (auto& receiver : unrelated.receivers)
      receiver.identity["transfer_sequence"] = scalar(failed, "transfer_sequence");
    reused_counter.samples.emplace(PixelBoundaryAudit::Key{surface, 8U}, std::move(unrelated));
    CHECK(reused_counter.probe_failure_evidence(target).complete());
    auto before_viewer = audit;
    before_viewer.successful_viewer.reset();
    CHECK(before_viewer.probe_failure_evidence(target).complete());
    CHECK_FALSE(before_viewer.probe_failure_complete(target));
    if (!allocation) {
      auto unrelated_content = audit;
      auto& publication = unrelated_content.samples.at({surface, 7U});
      const auto other_sequence =
          scalar(publication.receivers[0].identity, "content_sequence") + 1U;
      for (auto& [_, receipt_boundary] : publication.native) {
        receipt_boundary.identity["content_sequence"] = other_sequence;
        receipt_boundary.publication_fact["content_sequence"] = other_sequence;
      }
      for (auto& receipt_boundary : publication.receivers)
        receipt_boundary.identity["content_sequence"] = other_sequence;
      publication.forwarded["content_sequence"] = other_sequence;
      CHECK_FALSE(unrelated_content.probe_failure_complete(target));
      CHECK_FALSE(unrelated_content.probe_failure_evidence(target).complete());
      CHECK(audit.probe_failure_complete(target));
    }
    auto wrong_slot = audit;
    wrong_slot.probe_failures.front()["slot"] = 0U;
    if (!allocation)
      CHECK_FALSE(wrong_slot.probe_failure_complete(target));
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

TEST_CASE("composition evidence requires every card and kind in each column publication",
          "[workspace][audit][pixel]") {
  const auto fill = [](PixelBoundaryAudit& audit, std::string_view defect) {
    for (const auto columns : {4U, 10U}) {
      std::vector<unsigned> indices(columns + 2U, 1U);
      indices.front() = 3U;
      indices.back() = 8U;
      for (const auto card : {3U, 8U}) {
        for (unsigned kind = 0U; kind < 4U; ++kind) {
          if (defect == "missing" && columns == 10U && card == 8U && kind == 3U)
            continue;
          const auto origin = card == 3U ? 0.0 : 100.0;
          Json record{{"event", "integration.atlas_composition"},
                      {"surface", "surface"},
                      {"columns", columns},
                      {"presentation_revision", columns},
                      {"card", card},
                      {"kind", kind},
                      {"content_width", columns * 100U},
                      {"content_height", 300U},
                      {"image_x", 0.0},
                      {"image_y", 0.0},
                      {"image_width", columns * 100.0},
                      {"image_height", 200.0},
                      {"rows", 2U},
                      {"card_extent", 100U},
                      {"visible_indices", indices},
                      {"preview_x", 5.0},
                      {"preview_y", 5.0},
                      {"preview_size", 90.0},
                      {"sample_x", origin + 10.5},
                      {"sample_y", origin + 10.5},
                      {"canvas_x", origin + 14.45},
                      {"canvas_y", origin + 14.45},
                      {"expected", {120, 80, 40, 255}},
                      {"observed", {120, 80, 40, 255}}};
          if (defect == "gutter")
            record["canvas_x"] = origin + 10.5;
          if (defect == "wrong-slot")
            record["card"] = card == 3U ? 8U : 3U;
          if (defect == "mask-as-box" && kind == 2U)
            record["observed"] = {74, 80, 86, 255};
          if (defect == "mixed" && kind == 3U)
            record["presentation_revision"] = 99U;
          audit.consume(record);
        }
      }
      audit.consume({{"event", "integration.atlas_composition_complete"},
                     {"surface", "surface"},
                     {"columns", columns},
                     {"presentation_revision", columns},
                     {"cards", {3U, 8U}},
                     {"emitted", 8U},
                     {"content_width", columns * 100U},
                     {"content_height", 300U}});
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

TEST_CASE(
    "viewer continuity requires mapped routes foreground persistence and the same restored product",
    "[workspace][audit][pixel]") {
  constexpr std::uint64_t source = (1ULL << 53U) + 5U, presentation = source + 4U;
  const auto fill = [=](PixelBoundaryAudit& audit, std::string_view defect, bool persistence) {
    const auto event = [&](const char* name, const char* control = "", const char* detail = "",
                           std::uint64_t a = 0U, std::uint64_t b = 0U, std::uint64_t c = 0U,
                           std::uint64_t d = 0U) {
      audit.consume({{"event", name},
                     {"control", control},
                     {"detail", detail},
                     {"a", a},
                     {"b", b},
                     {"c", c},
                     {"d", d}});
    };
    for (unsigned kernel = 0U; kernel < 3U; ++kernel)
      event("integration.upscale_cached", "", "", 0U, 0U, kernel);
    event("integration.viewer_settings_preserved");
    event("integration.viewer_departure_started", "", "", 20U, persistence ? 1U : 0U, 30U);
    audit.consume({{"event", "upscale.stop.requested"}, {"observation_revision", 20U}});
    if (defect == "duplicate-stop")
      audit.consume({{"event", "upscale.stop.requested"}, {"observation_revision", 20U}});
    for (const bool train : {true, false}) {
      const auto* route = train ? "navigation.train" : "navigation.explore";
      if (defect != "direct")
        event("integration.navigation_message", route, train ? "Explore" : "Train");
      if (defect != "missing-outcome")
        event("integration.navigation_outcome", route, train ? "Train" : "Explore");
      if (persistence && defect != "missing-persistence")
        event("integration.route_state", route, "settings.reply", 1U);
      event("integration.viewer_route_confirmed", route,
            defect == "foreground" ? "Annotation"
            : train                ? "None"
                                   : "Upscale",
            train ? 31U : 32U, persistence ? 1U : 0U, 1U);
      if (train)
        event("integration.viewer_abandoned", "", "", 21U);
    }
    if (defect != "missing-basic")
      event("integration.viewer_basic_reentry", "", "automatic-completed-draw", source,
            presentation - 1U, 3U, 40U);
    event("integration.viewer_reconnected", "", "matching-completed-draw",
          defect == "different-product" ? source - 1U : source, presentation, 3U, 40U);
    if (defect != "missing-gallery")
      event("integration.explore_reopened", "", "usable-after-reopen", 60U, 61U, 10U, 128U);
  };
  for (const bool persistence : {false, true}) {
    PixelBoundaryAudit valid;
    fill(valid, "", persistence);
    CHECK(valid.continuity_complete());
    REQUIRE(valid.successful_viewer);
    CHECK(valid.successful_viewer->first == presentation);
    CHECK(valid.successful_viewer->second == source);
  }
  for (const auto defect :
       {"direct", "missing-outcome", "foreground", "missing-persistence", "duplicate-stop",
        "missing-basic", "different-product", "missing-gallery"}) {
    PixelBoundaryAudit audit;
    fill(audit, defect, true);
    CHECK_FALSE(audit.continuity_complete());
  }
}

void add_rendered_probe_audit_fixture(NativeAudit& audit,
                                      const NativeAudit::PaddingOrientation orientation,
                                      const std::uint64_t generation, const std::uint64_t slot,
                                      const std::uint64_t compiled_index,
                                      const std::uint64_t frame_revision) {
  const auto key = std::pair{generation, slot};
  audit.padded_card_slots.emplace(key, compiled_index);
  audit.padding_orientations.emplace(key, orientation);
  audit.rendered_probe_slots.emplace(key, compiled_index);
  audit.transition_probe_slots.emplace(key, compiled_index);
  audit.rendered_probe_frames.emplace(key, std::vector{frame_revision});
  audit.selected_overlay_slots.emplace(key,
                                       NativeAudit::OverlayDescriptorIdentity{1U, compiled_index});
  audit.hidden_overlay_slots.emplace(
      std::pair{generation - 1U, slot + 1U},
      NativeAudit::OverlayDescriptorIdentity{1U, compiled_index + 100U});
  audit.transformed_overlay_slots.emplace(key);
  audit.semantic_overlay_slots.emplace(key);
  audit.placeholder_slots[generation].emplace(slot, compiled_index);
  audit.patched_slots[generation].emplace(slot, compiled_index);
}

[[nodiscard]] NativeAudit rendered_probe_audit_fixture(const bool vertical = true,
                                                       const bool horizontal = true) {
  NativeAudit audit;
  if (vertical)
    add_rendered_probe_audit_fixture(audit, NativeAudit::PaddingOrientation::Vertical, 7U, 2U, 11U,
                                     50U);
  if (horizontal)
    add_rendered_probe_audit_fixture(audit, NativeAudit::PaddingOrientation::Horizontal, 8U, 3U,
                                     12U, 51U);
  return audit;
}

TEST_CASE("native probe joins retain strict ordinal ranges at maximum generation", kAuditTags) {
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
  audit.published_frames[generation].insert(audit.published_frames[generation].begin(),
                                            {{1U, 10U}, {2U, 20U}});
  audit.reconcile_rendered_probes(generation);
  CHECK(audit.rendered_probe_frames.at(key) == std::vector<std::uint64_t>{20U});
  audit.published_frames[generation].insert(audit.published_frames[generation].end(),
                                            {{6U, 60U}, {7U, 70U}});
  audit.reconcile_rendered_probes(generation);
  CHECK(audit.rendered_probe_frames.at(key) == std::vector<std::uint64_t>{60U, 70U});
  CHECK(audit.rendered_probe_frames.size() == 1U);
  audit.patched_slots[generation][2U] = 12U;
  audit.reconcile_rendered_probes(generation);
  CHECK(audit.causal_failure == "rendered probe patch identity");
  CHECK(audit.rendered_probe_frames.at(key) == std::vector<std::uint64_t>{60U, 70U});
}

TEST_CASE("rendered slot queries share fixed and wildcard geometry admission", kAuditTags) {
  BrowserAudit audit;
  const std::uint64_t source = GENERATE(50ULL, (1ULL << 53U) + 5U);
  const auto presentation = source + 4U, first_snapshot = source + 8U;
  const auto slot_record = [](std::uint64_t snapshot, std::uint64_t frame) {
    return Json{{"event", "integration.explore_slot"},
                {"a", std::to_string(snapshot)},
                {"b", std::to_string(frame)},
                {"c", 2U},
                {"d", 11U}};
  };
  const std::map<std::uint64_t, std::uint64_t> slots{{2U, 11U}};
  for (std::uint64_t snapshot = first_snapshot; snapshot < first_snapshot + 3U; ++snapshot)
    audit.consume(slot_record(snapshot, source));
  REQUIRE(audit.bounds_valid);
  const auto key = std::pair{presentation, source};
  const auto dispatch = [&](std::uint64_t frame, std::uint64_t draw) {
    audit.consume({{"event", "integration.surface_click_dispatched"},
                   {"control", kExploreGalleryControl},
                   {"detail", "real-canvas-pointer"},
                   {"a", std::to_string(frame)},
                   {"b", std::to_string(draw)},
                   {"c", "20.5"},
                   {"d", "30.25"}});
  };
  audit.consume({{"event", "integration.surface_geometry"},
                 {"detail", "shader-viewport"},
                 {"a", presentation},
                 {"b", source},
                 {"c", 640.0},
                 {"d", 320.0}});
  audit.consume({{"event", "integration.surface_scale"},
                 {"a", presentation},
                 {"b", source},
                 {"c", "1.25"},
                 {"d", "1.25"}});
  audit.consume({{"event", "integration.explore_augmentation"},
                 {"detail", "enabled-rendered-seed-zero"},
                 {"a", first_snapshot - 1U},
                 {"b", first_snapshot},
                 {"c", source - 1U},
                 {"d", source}});
  REQUIRE(audit.augmentation_enabled);
  const auto augmented_frame = audit.augmentation_frames.at(0U);
  audit.consume(
      {{"event", "integration.viewer_complete"}, {"a", presentation}, {"b", source}, {"c", 1U}});
  audit.consume({{"event", "integration.viewer_label_frame"},
                 {"detail", "exact-scene-product"},
                 {"a", presentation},
                 {"b", source},
                 {"c", 3U},
                 {"d", 0U}});
  REQUIRE(audit.viewer_complete);
  REQUIRE(audit.viewer_label_products.contains({3U, presentation}));
  audit.consume({{"event", "integration.surface_draw"},
                 {"detail", "draw"},
                 {"a", presentation - 1U},
                 {"b", source}});
  CHECK_FALSE(audit.surface_draws.contains(audit.viewer_presentation));
  CHECK_FALSE(audit.rendered_frame_for_slots(slots, augmented_frame, 0U));
  audit.consume({{"event", "integration.surface_draw"},
                 {"detail", "draw"},
                 {"a", presentation},
                 {"b", source}});
  CHECK(audit.surface_draws.contains(audit.viewer_presentation));
  CHECK(audit.rendered_frame_for_slots(slots, augmented_frame, 0U));
  audit.consume({{"event", "integration.explore_pointer_inverse"},
                 {"detail", "rendered-grid-slot"},
                 {"a", 2U},
                 {"b", 2U},
                 {"c", 11U},
                 {"d", first_snapshot}});
  audit.consume(
      {{"event", "integration.explore_pointer_scheduled"}, {"a", std::to_string(source)}});
  dispatch(source - 1U, presentation);
  dispatch(source, presentation - 1U);
  CHECK_FALSE(audit.pointer_dispatched);
  dispatch(source, presentation);
  REQUIRE(audit.pointer_dispatched);
  audit.consume({{"event", "integration.explore_pointer_selected"},
                 {"detail", "selected-from-dispatched-pointer"},
                 {"a", first_snapshot},
                 {"b", 2U},
                 {"c", 11U},
                 {"d", 11U}});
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
  audit.surface_geometries.push_back({.presentation_revision = presentation + 1U,
                                      .source_revision = 0U,
                                      .width = 640.0,
                                      .height = 320.0});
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
    for (const auto requested : std::array<std::uint64_t, 2>{0U, source})
      CHECK(audit.rendered_frame_for_slots(slots, requested, 0U) ==
            (width > 639.0 && width < 641.0));
  }
  audit.consume(slot_record(first_snapshot, source - 1U));
  CHECK_FALSE(audit.bounds_valid);
}

TEST_CASE("browser compile metrics accept zero drops and require consistent progress", kAuditTags) {
  const auto dropped = GENERATE(0U, 3U);
  const auto completed = GENERATE(0U, 4U);
  const Json metrics{{"event", "integration.compile_metrics"},
                     {"control", "train.compile_dataset.progress"},
                     {"detail", "elapsed-eta-throughput-dropped"},
                     {"a", 2U},
                     {"b", completed == 0U ? 0U : 8U},
                     {"c", completed == 0U ? 0U : 2U},
                     {"d", dropped}};
  BrowserAudit audit;
  audit.consume(metrics);
  CHECK_FALSE(audit.compile_metrics);
  audit.consume({{"event", "integration.compile_progress"},
                 {"control", "train.compile_dataset.progress"},
                 {"detail", completed == 0U ? "planning" : "compiling"},
                 {"a", 1U},
                 {"b", completed},
                 {"c", 20U},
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

TEST_CASE("Wayland workflow groups retain the ordered external names and viewer scripts",
          kAuditTags) {
  using Screen = controller::contracts::IntegrationScreenScenario;
  using Gate = controller::contracts::IntegrationWriterGate;
  STATIC_REQUIRE(controller::contracts::kIntegrationMaskMonitorResume == 0U);
  STATIC_REQUIRE(integration_writer_ordinal(Gate::Arm, Screen::Masks) == 1U);
  STATIC_REQUIRE(integration_writer_ordinal(Gate::Release, Screen::Masks) == 2U);
  STATIC_REQUIRE(controller::contracts::kIntegrationFirstKeypointArtifact == 2U);
  for (const auto screen :
       std::to_array<std::optional<Screen>>({std::nullopt, Screen::Full, Screen::Dma, Screen::Host,
                                             Screen::Permission, Screen::Refused})) {
    CHECK(integration_writer_ordinal(Gate::Arm, screen) == 0U);
    CHECK(integration_writer_ordinal(Gate::Release, screen) == 1U);
  }
  const auto application = workflow_profiles("application", true);
  const auto ordinary = workflow_profiles("application", false);
  const auto screens = workflow_profiles("screen", false);
  const auto all = workflow_profiles("", false);
  const std::array application_names{"workflows", "status-clipboard", "workflows-oom", "keypoints",
                                     "scratch"};
  const std::array application_scripts{"workflows", "workflows", "workflows", "keypoints",
                                       "scratch"};
  const std::array screen_names{"live-screen", "live-screen-masks", "live-screen-dma",
                                "live-screen-permission", "live-screen-refused"};
  const std::array screen_modes{Screen::Full, Screen::Masks, Screen::Dma, Screen::Permission,
                                Screen::Refused};
  REQUIRE(application.size() == application_names.size());
  REQUIRE(ordinary.size() == application_names.size() - 1);
  for (std::size_t i = 0; i < ordinary.size(); ++i)
    CHECK(ordinary[i].name == application_names[i]);
  REQUIRE(screens.size() == screen_names.size());
  REQUIRE(all.size() == application.size() + screens.size());
  for (std::size_t i = 0; i < application.size(); ++i) {
    CHECK(application[i].name == application_names[i]);
    CHECK(application[i].workflow_script() == application_scripts[i]);
    CHECK_FALSE(application[i].screen);
    CHECK(all[i].name == application_names[i]);
  }
  for (std::size_t i = 0; i < screens.size(); ++i) {
    CHECK(screens[i].name == screen_names[i]);
    CHECK(screens[i].workflow_script() == screen_names[i]);
    CHECK(screens[i].screen == screen_modes[i]);
    CHECK(controller::contracts::integration_screen_scenario(screen_names[i]) == screen_modes[i]);
    CHECK(all[application.size() + i].name == screen_names[i]);
  }
  for (const auto& profile : all) {
    const auto single = workflow_profiles("only:" + profile.name, false);
    REQUIRE(single.size() == 1U);
    CHECK(single.front().name == profile.name);
  }
  CHECK(controller::contracts::integration_screen_scenario("live-screen-host") == Screen::Host);
  CHECK_FALSE(controller::contracts::integration_screen_scenario("live-screen-extra"));
  CHECK_FALSE(controller::contracts::integration_screen_scenario("Live-Screen"));
  for (const auto* group : {"only:live-screen-host", "only:live-screen-extra", "only:", "other"})
    CHECK_THROWS_AS(static_cast<void>(workflow_profiles(group, false)), std::invalid_argument);
}

TEST_CASE("browser audit exposes distinct integration phases for progress deadlines", kAuditTags) {
  BrowserAudit audit;
  audit.consume({{"event", "integration.phase_progress"},
                 {"control", "startup"},
                 {"detail", "AwaitBootstrap"}});
  CHECK(audit.phase_progress_revision == 1U);
  CHECK(audit.phase_progress_class ==
        mmltk::controller::contracts::IntegrationProgressClass::startup);
  CHECK(audit.phase_progress_name == "AwaitBootstrap");
  audit.consume({{"event", "integration.phase_progress"},
                 {"control", "startup"},
                 {"detail", "AwaitBootstrap"}});
  CHECK(audit.phase_progress_revision == 1U);
  audit.consume({{"event", "integration.phase_progress"},
                 {"control", "work"},
                 {"detail", "AwaitCompileCompletion"}});
  CHECK(audit.phase_progress_revision == 2U);
  CHECK(audit.phase_progress_class == mmltk::controller::contracts::IntegrationProgressClass::work);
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
  audit.consume(
      {{"event", "integration.phase_progress"}, {"control", "unbounded"}, {"detail", "Unknown"}});
  CHECK_FALSE(audit.bounds_valid);
}

TEST_CASE("training progress joins native pass and measured bar across themes and widths",
          kAuditTags) {
  BrowserAudit audit;
  std::array<Json, 8> captures;
  for (unsigned index = 0; index < captures.size(); ++index) {
    const bool val = index % 2 != 0;
    const unsigned width = index >= 6 ? 200 : 400, completed = val ? 6 : 4, total = val ? 8 : 16;
    Json facts{{"case", index},
               {"saved", index == 2 || index == 3},
               {"phase", val ? "Validate" : "Train"},
               {"purpose", val ? "ScheduledValidation" : "None"},
               {"weights", val ? "Ema" : "Ordinary"},
               {"scope", "Model"},
               {"model", 0},
               {"generation", 1},
               {"sequence", val ? 9 : 3},
               {"dark", index >= 4},
               {"width", width},
               {"height", 30}};
    auto& capture = captures[index];
    capture = {{"event", "integration.workflow.progress"},
               {"control", "train.progress.bar"},
               {"detail", facts.dump()},
               {"a", completed},
               {"b", static_cast<int>(total)},
               {"c", width},
               {"d", width * completed / total}};
    if (val) {
      for (const auto* field : {"a", "b", "c", "d"})
        capture[field] = capture[field].dump();
    }
    audit.consume(capture);
  }
  REQUIRE(audit.training_progress_complete());
  SECTION("malformed raw capture") {
    auto& capture = captures.front();
    auto facts = Json::parse(capture.at("detail").get_ref<const std::string&>());
    SECTION("missing dark") {
      facts.erase("dark");
    }
    SECTION("missing saved") {
      facts.erase("saved");
    }
    SECTION("numeric flag") {
      facts["saved"] = 0;
    }
    SECTION("fractional case") {
      facts["case"] = 0.5;
    }
    SECTION("case larger than a 32-bit index") {
      facts["case"] = std::uint64_t{1} << 32;
    }
    SECTION("negative case") {
      facts["case"] = -1;
    }
    SECTION("wrong label type") {
      facts["phase"] = false;
    }
    SECTION("wrong geometry type") {
      facts["height"] = "30";
    }
    SECTION("zero geometry") {
      facts["width"] = 0;
    }
    SECTION("wrong identity type") {
      facts["sequence"] = "3";
    }
    SECTION("fractional identity") {
      facts["model"] = 0.5;
    }
    SECTION("negative identity") {
      facts["generation"] = -1;
    }
    SECTION("non-object detail") {
      facts = Json::array();
    }
    SECTION("wrong control type") {
      capture["control"] = true;
    }
    SECTION("fractional measurement") {
      capture["a"] = 4.5;
    }
    SECTION("malformed decimal measurement") {
      capture["c"] = "400px";
    }
    capture["detail"] = facts.dump();
    BrowserAudit rejected;
    for (const auto& record : captures)
      REQUIRE_NOTHROW(rejected.consume(record));
    CHECK(rejected.invalid_progress_bar);
    CHECK(rejected.training_progress_bars.front().is_null());
    CHECK_FALSE(rejected.training_progress_complete());
  }
  SECTION("stale capture") {
    SECTION("another pass") {
      audit.training_progress_bars[3]["sequence"] = 10;
    }
    SECTION("stale rectangle") {
      audit.training_progress_bars[7]["width"] = 400;
    }
    SECTION("old pixels") {
      audit.training_progress_bars[5]["filled"] = 100;
    }
    SECTION("missing purpose") {
      audit.training_progress_bars[1]["purpose"] = "None";
    }
    SECTION("wrong weights") {
      audit.training_progress_bars[5]["weights"] = "Ordinary";
    }
    CHECK_FALSE(audit.training_progress_complete());
  }
}

TEST_CASE("workflow deadlines advance only for new native progress in the waiting step",
          kAuditTags) {
  BrowserAudit audit;
  audit.consume({{"event", "integration.phase_progress"},
                 {"control", "work"},
                 {"detail", "Workflows(Trained)"}});
  Json progress{{"event", "integration.workflow.operation_progress"},
                {"control", "train.primary"},
                {"detail", "Training"},
                {"a", 1U},
                {"b", 2U}};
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
TEST_CASE("rendered_probe_audit_rejects_mismatched_identity",
          "[workspace_wayland_integration][rendered_probe_audit]") {
  NativeAudit self_contained;
  self_contained.consume({{"kind", "gui_runtime"},
                          {"owner", "explore"},
                          {"event", "explore.card.rendered_probe"},
                          {"sequence", 7U},
                          {"value", 2U},
                          {"detail", 11U},
                          {"capacity_width", 31U},
                          {"capacity_height", 3916U},
                          {"staging_bytes", (89ULL << 32U) | (1ULL << 16U) | 1ULL},
                          {"source_width", 89U},
                          {"source_height", 89U},
                          {"content_x", 0U},
                          {"content_y", 22U},
                          {"content_width", 89U},
                          {"content_height", 45U}});
  CHECK_FALSE(self_contained.causal_inconsistent);
  CHECK(self_contained.rendered_probe_slots.at({7U, 2U}) == 11U);
  CHECK(self_contained.padding_orientations.at({7U, 2U}) ==
        NativeAudit::PaddingOrientation::Vertical);
  const auto publish_frame = [](NativeAudit& audit, const std::uint64_t generation,
                                const std::uint64_t revision) {
    audit.consume({{"kind", "gui_runtime"},
                   {"owner", "explore"},
                   {"event", "explore.frame.published"},
                   {"sequence", generation},
                   {"value", revision}});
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
  CHECK(coalesced_publications.rendered_probe_frames.at(coalesced_key) ==
        std::vector{std::uint64_t{50U}, std::uint64_t{51U}});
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
  CHECK_FALSE(
      vertical_only.aligned_padding_orientation(NativeAudit::PaddingOrientation::Horizontal));
  CHECK_FALSE(vertical_only.aligned_overlay_pixels());
  const auto horizontal_only = rendered_probe_audit_fixture(false, true);
  CHECK(horizontal_only.aligned_padding_orientation(NativeAudit::PaddingOrientation::Horizontal));
  CHECK_FALSE(
      horizontal_only.aligned_padding_orientation(NativeAudit::PaddingOrientation::Vertical));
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
  mismatched_orientation.padding_orientations.at({7U, 2U}) =
      NativeAudit::PaddingOrientation::Horizontal;
  CHECK_FALSE(mismatched_orientation.aligned_overlay_pixels());
  auto mismatched_frame = rendered_probe_audit_fixture();
  mismatched_frame.rendered_probe_frames.at({7U, 2U}) = {0U};
  CHECK_FALSE(mismatched_frame.aligned_overlay_pixels());
  BrowserAudit browser;
  browser.surface_geometries.push_back(
      {.presentation_revision = 70U, .source_revision = 50U, .width = 640.0, .height = 320.0});
  browser.surface_geometries.push_back(
      {.presentation_revision = 71U, .source_revision = 51U, .width = 640.0, .height = 320.0});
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
}  // namespace mmltk::acceptance::wayland
