#include "pch_std.h"
#include <catch2/catch_test_macros.hpp>
#include <stb_image_write.h>
#include "pch_json.h"
#include "audit_facts.h"
#include "browser_audit.h"
#include "control_bounds.h"
#include "native_audit.h"
#include "acceptance/tests/workflow_wayland_inputs.h"
#include "backend/data/compiler/dataset_compile_progress.h"
#include "backend/models/rfdetr/contract/model_topology.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "controller/contracts/compute.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/process/subprocess_test_utils.hpp"

namespace {
namespace rf = mmltk::backend::models::rfdetr;
using Json = nlohmann::json;
}  // namespace

namespace mmltk::acceptance::wayland {
namespace {
using EditFacts = void (*)(Json&);

struct DatasetFrame final {
  const char* work = "Pixels · 1,234 / 5,678";
  const char* acquisition = "Acquisition\nNo acquisition needed · 0 KiB";
  const char* pixels = "Pixels\nCompiling image pixels · 2,345 / 9,876 images";
  EditFacts edit_track = nullptr;
  unsigned generation_offset = 0U;
  bool emit_facts = true;
  unsigned key = 100U;
};

constexpr DatasetFrame opening_frame{.acquisition = "Acquisition", .pixels = nullptr};
constexpr DatasetFrame wrong_generation{.generation_offset = 1U};

void native_dataset_frame(BrowserAudit& audit, std::uint64_t generation, DatasetFrame frame = {}) {
  using mmltk::backend::data::DatasetCompileUnit;
  audit.consume({{"event", "integration.compile_progress"},
                 {"control", "train.compile_dataset.progress"},
                 {"detail", "pixels"},
                 {"a", generation},
                 {"b", 1234},
                 {"c", 5678},
                 {"d", 0}});
  const auto row = [&](const char* id, const char* caption, Json facts, bool work = false) {
    facts["generation"] = generation + frame.generation_offset;
    if (!work && frame.edit_track)
      frame.edit_track(facts);
    if (caption)
      audit.consume({{"event", "integration.dataset_draw"},
                     {"control", id},
                     {"detail", caption},
                     {"a", 1},
                     {"b", 2},
                     {"c", 100},
                     {"d", 32}});
    if (frame.emit_facts)
      audit.consume(
          {{"event", work ? "integration.dataset_native_work" : "integration.dataset_native_track"},
           {"control", id},
           {"detail", facts.dump()}});
  };
  row("train.dataset.progress.work", frame.work,
      {{"phase", 6U}, {"completed", 1234U}, {"total", 5678U}}, true);
  row("train.dataset.progress.acquisition", frame.acquisition,
      {{"activity", 1U},
       {"unit", static_cast<std::uint8_t>(DatasetCompileUnit::Bytes)},
       {"completed", 0U},
       {"total", 0U},
       {"known", true},
       {"active", false},
       {"complete", true},
       {"invalidated", 0U}});
  row("train.dataset.progress.labels", "Labels/masks\nWaiting · 2,345 / 9,876 rows",
      {{"activity", 0U},
       {"unit", static_cast<std::uint8_t>(DatasetCompileUnit::Rows)},
       {"completed", 2345U},
       {"total", 9876U},
       {"known", true},
       {"active", false},
       {"complete", false},
       {"invalidated", 0U}});
  row("train.dataset.progress.pixels", frame.pixels,
      {{"activity", 5U},
       {"unit", static_cast<std::uint8_t>(DatasetCompileUnit::Images)},
       {"completed", 2345U},
       {"total", 9876U},
       {"known", true},
       {"active", true},
       {"complete", false},
       {"invalidated", 0U}});
  audit.consume({{"event", "integration.dataset_frame"}, {"a", frame.key}});
}

void native_compile_resizes(BrowserAudit& audit, std::uint64_t generation,
                            EditFacts edit = nullptr) {
  for (unsigned step = 0; step < 4; ++step) {
    const unsigned width = step == 0 ? 480 : 960, height = step == 0 ? 900 : 720;
    Json facts{{"step", step},
               {"generation", generation},
               {"before_revision", 2U},
               {"revision", 3U},
               {"root_revision", 3U},
               {"css", {width, height}},
               {"backing", {width, height}},
               {"configured", {width, height}},
               {"root", {0, 0, width, height}},
               {"ui_root", {0, 0, width, height}},
               {"root_scale", 1},
               {"device_scale", 1},
               {"inputs", 0},
               {"viewport", {width, height}},
               {"prior_viewport", {1280, 1024}},
               {"request_sequence", 4U},
               {"root_before_draw", 5U},
               {"ui_root_sequence", 6U},
               {"transition",
                {{"event", "iced.window.presented"},
                 {"sequence", 7U},
                 {"pending_resize", false},
                 {"width", width},
                 {"height", height}}}};
    if (edit)
      edit(facts);
    audit.consume({{"event", "integration.compile_resize"},
                   {"control", "train.compile_dataset.progress"},
                   {"detail", facts.dump()}});
  }
}
}  // namespace

TEST_CASE("Annotation uses the full desktop width and overflows only below the minimum",
          kAuditTags) {
  for (const auto& [viewport, page] : std::array<std::pair<double, double>, 7>{{{1019, 1020},
                                                                                {1020, 1020},
                                                                                {1500, 1500},
                                                                                {1920, 1920},
                                                                                {2560, 2560},
                                                                                {1920, 1500},
                                                                                {1019, 1019}}}) {
    BrowserAudit audit;
    audit.consume({{"event", "integration.annotation_layout"},
                   {"detail", viewport < 1020 ? "narrow" : "wide"},
                   {"a", page * 0.62},
                   {"b", page * 0.19},
                   {"c", page},
                   {"d", viewport}});
    CHECK(audit.annotation_layout_valid == (page == std::max(1020.0, viewport)));
  }
  for (const auto& [center, right, valid] :
       std::array<std::tuple<int, int, bool>, 5>{{{637, 258, true},
                                                  {380, 258, false},
                                                  {637, 485, false},
                                                  {637, 0, false},
                                                  {430, 460, false}}}) {
    BrowserAudit audit;
    audit.consume({{"event", "integration.annotation_layout"},
                   {"detail", "wide"},
                   {"a", center},
                   {"b", right},
                   {"c", 1122},
                   {"d", 1122}});
    CHECK(audit.annotation_layout_valid == valid);
  }
}

TEST_CASE("active compile resize evidence requires current native state and a new presented root",
          kAuditTags) {
  const auto check = [](bool valid, EditFacts edit = nullptr) {
    BrowserAudit audit;
    native_dataset_frame(audit, 1U);
    native_compile_resizes(audit, 1U, edit);
    CHECK(audit.compile_resize_complete(1U) == valid);
  };
  check(true);
  check(true, [](Json& facts) { facts["revision"] = facts["root_revision"] = 2U; });
  check(false, [](Json& facts) { facts["root"][2] = facts["css"][0].get<unsigned>() - 100U; });
  check(false, [](Json& facts) { facts["ui_root"][2] = facts["css"][0].get<unsigned>() - 100U; });
  check(false, [](Json& facts) { facts["configured"][1] = facts["css"][1].get<unsigned>() - 1U; });
  check(false, [](Json& facts) { facts["inputs"] = 1; });
  check(false, [](Json& facts) { facts["revision"] = 1; });
  check(false, [](Json& facts) { facts["root_revision"] = 2; });
  check(false, [](Json& facts) { facts["root_before_draw"] = 3; });
  check(false, [](Json& facts) { facts["ui_root_sequence"] = 4; });
  check(false, [](Json& facts) { facts["transition"]["sequence"] = 6; });
  check(false, [](Json& facts) { facts["transition"]["pending_resize"] = true; });
  check(false, [](Json& facts) { facts["transition"]["event"] = "iced.window.requested"; });
  check(false, [](Json& facts) { facts["prior_viewport"] = facts["viewport"]; });
}

TEST_CASE("native drawn work requires correlated exact captions and track meaning", kAuditTags) {
  const auto check = [](bool valid, DatasetFrame frame) {
    BrowserAudit audit;
    native_dataset_frame(audit, 1U, frame);
    CHECK(audit.compile_tracks.size() == (valid ? 3U : 0U));
    CHECK(audit.dataset_native_generations.contains(1U) == valid);
  };
  check(true, {});
  check(false, opening_frame);
  check(false, {.work = nullptr});
  check(false, {.work = "Pixels · 2,345 / 9,876"});
  check(false, {.work = "Pixels · 1234 / 5678"});
  check(false, {.pixels = ""});
  check(false, {.pixels = "Pixels\nWaiting · 2,345 / 9,876 images"});
  check(false, {.pixels = "Pixels\nCompiling image pixels · 2,345 / 9,876 rows"});
  check(false, {.edit_track = [](Json& facts) { facts.erase("unit"); }});
  check(false, {.edit_track = [](Json& facts) { facts["unit"] = 255U; }});
  check(false, wrong_generation);
  check(false, {.emit_facts = false});
  check(false, {.key = 200U});
  check(false, {.key = 102U});
}

TEST_CASE("native captions wait for complete exposure without forgiving corrupt facts",
          kAuditTags) {
  const auto check = [](bool valid, DatasetFrame frame) {
    BrowserAudit audit;
    native_dataset_frame(audit, 1U, frame);
    CHECK_FALSE(audit.dataset_native_generations.contains(1U));
    CHECK(audit.dataset_native_valid == valid);
    native_dataset_frame(audit, 1U);
    CHECK(audit.dataset_native_generations.contains(1U));
    CHECK(audit.dataset_native_valid == valid);
  };
  check(true, opening_frame);
  check(false, wrong_generation);
}

TEST_CASE("successful compile cannot replace real active cancellation and restart", kAuditTags) {
  BrowserAudit audit;
  const auto bounds = [&](const char* control, const char* detail, double y, double height) {
    audit.consume({{"event", "integration.control_bounds"},
                   {"control", control},
                   {"detail", detail},
                   {"a", 10},
                   {"b", y},
                   {"c", 200},
                   {"d", height}});
  };
  bounds("train.compile_dataset.progress", "compile-placement", 30.0, 180.0);
  bounds("train.compile_dataset", "compile-placement", 214.0, 28.0);
  audit.consume({{"event", "integration.dataset_complete"}, {"a", 1U}});
  CHECK_FALSE(audit.dataset_complete);
  native_dataset_frame(audit, 1U);
  native_compile_resizes(audit, 1U);
  audit.consume({{"event", "integration.compile_cancelled"},
                 {"detail", "native-inactive"},
                 {"a", 1U},
                 {"b", 0U}});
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

TEST_CASE("drawn Coconut geometry rejects clipping, alignment and text regressions", kAuditTags) {
  for (const bool narrow : {false, true})
    for (const std::string defect :
         {"none", "wrapped", "fractional-wrap", "missing-viewport", "missing-paint", "clip-leak",
          "non-peer", "wrong-indent", "flattened", "description-gap", "description-alignment",
          "description-size", "recovery-size", "recovery-double-size", "recovery-fractional",
          "missing-reference", "recovery-reference", "recovery-line-height"}) {
      BrowserAudit audit;
      const auto rectangle = [&](const char* event, const std::string& id,
                                 std::array<double, 4> bounds) {
        audit.consume({{"event", event},
                       {"control", id},
                       {"a", bounds[0]},
                       {"b", bounds[1]},
                       {"c", bounds[2]},
                       {"d", bounds[3]}});
      };
      if (defect != "missing-viewport")
        rectangle("integration.dataset_viewport", "dataset.presentation", {0, 0, 400, 400});
      rectangle("integration.dataset_draw", "train.dataset.benchmark_choices", {10, 10, 380, 350});
      rectangle("integration.dataset_draw", "train.dataset.coconut_options", {10, 80, 380, 250});
      const auto paint = [&](const std::string& id, std::array<double, 4> bounds,
                             std::array<double, 4> label, std::array<double, 4> clip, double size,
                             double line) {
        rectangle("integration.dataset_draw", id, bounds);
        if (defect == "missing-paint")
          return;
        rectangle("integration.dataset_paint", id, bounds);
        rectangle("integration.dataset_label", id, label);
        if (defect == "clip-leak")
          clip[1] -= 1.0;
        rectangle("integration.dataset_clip", id, clip);
        rectangle("integration.dataset_font", id, {size, line, 0, 0});
      };
      paint("train.dataset.benchmark.custom", {10, 10, 150, 20}, {34, 10.9, 126, 18.2},
            {10, 10, 380, 350}, 14, 18.2);
      const double peer_x = defect == "non-peer" ? 12.0 : 10.0;
      paint("train.dataset.benchmark.coconut", {peer_x, 40, 150, 20},
            {peer_x + 24, 40.9, 126, 18.2}, {10, 10, 380, 350}, 14, 18.2);
      const double child_x = defect == "flattened" ? 10.0 : narrow ? 26.0 : 34.0;
      // The real Setup sidebar leaves at most 205 pixels for this caption.
      // Correct small text therefore wraps even in the ordinary-width window.
      const double recovery_height = defect == "recovery-double-size"  ? 62.4
                                     : defect == "recovery-size"       ? 36.4
                                     : defect == "recovery-fractional" ? 39.0
                                                                       : 31.2;
      const auto recovery_x = defect == "wrong-indent" ? child_x + 4 : child_x;
      paint("train.dataset.coconut.recover_dropped_masks", {recovery_x, 90, 229, recovery_height},
            {recovery_x + 24, 90, 205, recovery_height}, {10, 80, 380, 250}, 12, 15.6);
      if (defect != "missing-paint" && defect != "missing-reference")
        rectangle("integration.dataset_label_reference",
                  "train.dataset.coconut.recover_dropped_masks",
                  {defect == "recovery-reference" ? 204.0 : 205.0,
                   defect == "recovery-fractional" ? 39.0 : 31.2, 12,
                   defect == "recovery-line-height" ? 16.0 : 15.6});
      double y = 160;
      for (const auto* id : {"train.dataset.validation.coconut", "train.dataset.validation.stock",
                             "train.dataset.validation.coconut_stock"}) {
        paint(id, {child_x, y, 200, 20}, {child_x + 24, y + 0.9, 176, 18.2}, {10, 80, 380, 250}, 14,
              18.2);
        const double x = child_x + (defect == "description-alignment" ? 26 : 24);
        const double height = defect == "wrapped"           ? 31.2
                              : defect == "fractional-wrap" ? 23.4
                                                            : 15.6;
        const double top = y + (defect == "description-gap" && y == 160 ? 24 : narrow ? 22 : 25);
        paint(std::string(id) + ".description", {x, top, 205, height}, {x, top, 205, height},
              {10, 80, 380, 250}, defect == "description-size" ? 14 : 12, 15.6);
        y += 60;
      }
      audit.consume({{"event", "integration.dataset_frame"}, {"a", narrow ? 121U : 5U}});
      CHECK(audit.dataset_geometry_valid == (defect == "none" || defect == "wrapped"));
      CHECK(audit.failed_before_termination() ==
            (!audit.dataset_geometry_valid || !audit.dataset_dividers_valid));
      if (defect == "none" || defect == "wrapped") {
        CHECK(audit.dataset_coconut_layouts.contains({narrow, "recovery"}));
        CHECK(audit.dataset_coconut_layouts.size() == 5U);
      }
      CHECK_FALSE(audit.dataset_transitions_complete());
    }
}

TEST_CASE("Dataset transitions reject moved and resized absolute viewports", kAuditTags) {
  for (std::size_t dimension = 0; dimension < 5U; ++dimension) {
    BrowserAudit audit;
    std::array<double, 5> viewport{0, 0, 400, 400, 0};
    const auto frame = [&](std::uint64_t key) {
      audit.consume({{"event", "integration.dataset_viewport"},
                     {"a", viewport[0]},
                     {"b", viewport[1]},
                     {"c", viewport[2]},
                     {"d", viewport[3]}});
      audit.consume({{"event", "integration.dataset_frame"}, {"a", key}, {"b", viewport[4]}});
    };
    frame(20U);
    CHECK(audit.dataset_geometry_valid);
    viewport[dimension] += 1.0;
    frame(1U);
    CHECK_FALSE(audit.dataset_geometry_valid);
  }
}

TEST_CASE("Dataset reversal joins actual closing and reopening draws before settlement",
          kAuditTags) {
  for (const std::string defect :
       {"none", "missing-baseline", "missing-closing", "missing-reopening", "settled-close",
        "wrong-full", "duplicate"}) {
    BrowserAudit audit;
    if (defect != "missing-baseline")
      audit.dataset_transition_frames[25U].push_back({0, 217, 0, 0, 0, 0, 0, 0, 0});
    if (defect != "missing-closing")
      audit.dataset_transition_frames[6U].push_back({0, 180, 0, 0, 0, 0, 0, 0, 0});
    if (defect != "missing-reopening")
      audit.dataset_transition_frames[6U].push_back({0, 190, 0, 0, 0, 0, 0, 0, 0});
    const Json record{{"event", "integration.dataset_reversal"},
                      {"control", "train.dataset.coconut_options"},
                      {"detail", "actual-draw"},
                      {"a", defect == "wrong-full" ? 218 : 217},
                      {"b", defect == "settled-close" ? 0 : 180},
                      {"c", 190},
                      {"d", 1U}};
    audit.consume(record);
    if (defect == "duplicate")
      audit.consume(record);
    CHECK(audit.dataset_reversal == (defect == "none"));
  }
}

TEST_CASE("Dataset component audit rejects source and lifecycle presentation substitutions",
          kAuditTags) {
  for (const std::string defect :
       {"none", "raw-bytes", "duplicate-cache", "false-total", "wrong-work", "terminal-bars"}) {
    BrowserAudit audit;
    const auto row = [&](const char* id, const std::string& detail) {
      audit.consume({{"event", "integration.dataset_draw"},
                     {"control", id},
                     {"detail", detail},
                     {"a", 10},
                     {"b", 10},
                     {"c", 200},
                     {"d", 50}});
    };
    row("train.dataset.progress.area", "");
    row("train.dataset.progress.work",
        defect == "wrong-work" ? "Pixels · 2,345 / 9,876" : "Pixels · 1,234 / 5,678");
    row("train.dataset.progress.acquisition",
        defect == "false-total" ? "Acquisition\nAcquiring sources · 2.3 KiB / 9.6 KiB"
                                : "Acquisition\nAcquiring sources · 2.3 KiB / ?");
    row("train.dataset.progress.labels", "Labels/masks\nWaiting · 2,345 / 9,876");
    row("train.dataset.progress.pixels", "Pixels\nCompiling image pixels · 2,345 / 9,876 images");
    row("train.dataset.progress.source.objects365v2",
        defect == "raw-bytes" ? "Objects365 v2 · Cached\n91268055040 · 345491 images"
        : defect == "duplicate-cache"
            ? "Objects365 v2 · Cached\n85.0 GiB · 345,491 images\nCache hit"
            : "Objects365 v2 · Cached\n85.0 GiB · 345,491 images");
    audit.consume(
        {{"event", "integration.dataset_frame"}, {"a", defect == "terminal-bars" ? 205U : 200U}});
    audit.consume({{"event", "integration.dataset_fixture"},
                   {"a", defect == "terminal-bars" ? 5U : 0U},
                   {"b", defect == "terminal-bars" ? 205U : 200U},
                   {"c", 4U},
                   {"d", 1U}});
    CHECK(audit.dataset_presentation_valid == (defect == "none"));
    CHECK(audit.compile_tracks.empty());
  }
}

TEST_CASE("Dataset terminal presentation requires complete captions and collapsed failure rows",
          kAuditTags) {
  for (const bool complete : {false, true}) {
    BrowserAudit audit;
    const auto draw = [&](std::string_view caption, double height) {
      audit.consume({{"event", "integration.dataset_draw"},
                     {"control", "train.dataset.progress.area"},
                     {"detail", caption},
                     {"a", 10},
                     {"b", 10},
                     {"c", 200},
                     {"d", height}});
      audit.consume({{"event", "integration.dataset_frame"}, {"a", 207U}});
    };
    draw("Completed", 15.6);
    CHECK(audit.dataset_presentation_valid);
    CHECK_FALSE(audit.dataset_fixture_caption_frame);
    if (complete)
      draw("Completed\nLocal fixture output", 37.2);
    audit.consume(
        {{"event", "integration.dataset_fixture"}, {"a", 7U}, {"b", 207U}, {"c", 4U}, {"d", 1U}});
    CHECK(audit.dataset_presentation_valid == complete);
  }
  for (const std::string defect : {"none", "retained-text", "retained-space"}) {
    BrowserAudit audit;
    audit.consume({{"event", "integration.dataset_draw"},
                   {"control", "train.dataset.progress.area"},
                   {"detail", defect == "retained-text" ? "Failed" : ""},
                   {"a", 10},
                   {"b", 10},
                   {"c", 200},
                   {"d", defect == "retained-space" ? 15.6 : 0.0}});
    audit.consume({{"event", "integration.dataset_frame"}, {"a", 206U}});
    audit.consume(
        {{"event", "integration.dataset_fixture"}, {"a", 6U}, {"b", 206U}, {"c", 4U}, {"d", 1U}});
    CHECK(audit.dataset_presentation_valid == (defect == "none"));
  }
}

TEST_CASE("Dataset divider pixel audit requires both geometry and matching color evidence",
          kAuditTags) {
  for (const std::string defect :
       {"none", "missing-stroke", "short-span", "extra-gap", "wrong-color", "off-center"}) {
    BrowserAudit audit;
    audit.consume({{"event", "integration.dataset_divider_pixels"},
                   {"control", "train.dataset.benchmark_divider"},
                   {"a", 200U},
                   {"b", 200},
                   {"c", defect == "short-span" ? 150 : 200},
                   {"d", defect == "missing-stroke" ? 0 : 1},
                   {"scale", 1},
                   {"center", 7.5},
                   {"centroid", defect == "off-center" ? 6.5 : 7.5},
                   {"gap", defect == "extra-gap" ? 1 : 0},
                   {"matched", defect != "wrong-color"}});
    CHECK(audit.dataset_divider_pixels.size() == (defect == "none" ? 1U : 0U));
  }
}

TEST_CASE("Dataset sampled progress is joined to each phase and track", kAuditTags) {
  for (unsigned stage = 0; stage < 9U; ++stage) {
    const auto sample = [&](bool stale) {
      BrowserAudit audit;
      auto bars = Json::array();
      if (stage < 4U || stale) {
        for (unsigned i = 0; i < 3U; ++i) {
          const bool blank = stage < 2U && i == 0U;
          const unsigned filled = stale && i == 2U ? 99U : stage >= 2 ? 196U : blank ? 0U : 44U;
          bars.push_back({{"blank", blank},
                          {"radius", 2},
                          {"width", 200},
                          {"checked", blank || stage >= 2 ? 196U : 194U},
                          {"filled", filled}});
        }
      }
      audit.consume({{"event", "integration.dataset_pixels"},
                     {"detail", stage == 6U ? "empty-component" : "component-canvas"},
                     {"a", 200U + stage},
                     {"b", 200U},
                     {"c", stage == 6U ? 0U : 500U},
                     {"d", stage == 6U ? 0U : 25U},
                     {"bars", bars}});
      return audit.dataset_fixture_pixels.contains(200U + stage);
    };
    CHECK(sample(false));
    CHECK_FALSE(sample(true));
  }
}

TEST_CASE("Dataset presentation requires complete scoped custody evidence", kAuditTags) {
  for (const std::string defect : {"none",
                                   "missing",
                                   "duplicate",
                                   "stale-scope",
                                   "wrong-key",
                                   "retired-read",
                                   "extra-snapshot",
                                   "missing-count",
                                   "missing-stimulus",
                                   "conflicting-outcome",
                                   "missing-rendered",
                                   "retired-rendered",
                                   "duplicate-rendered",
                                   "missing-deferred",
                                   "failed-restoration",
                                   "unchanged-owner",
                                   "missing-drain",
                                   "post-retirement-work",
                                   "replacement-scratch",
                                   "replacement-report"}) {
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
        for (const auto* id :
             {"train.dataset.benchmark_divider", "train.dataset.dimensions_divider"})
          audit.dataset_divider_pixels.emplace(key, id);
      }
      audit.dataset_fixture_frames[base + 5U] = {100.0, 60.0, 20.0};
    }
    CHECK_FALSE(audit.dataset_presentation_complete());
    for (unsigned step = 1U; step <= 6U; ++step) {
      const bool stimulus = step == 1U || step == 2U || step == 4U || step == 5U;
      const bool observed = step == 1U || step == 3U || step == 6U;
      Json record{{"event", "integration.dataset_custody"},
                  {"control", "dataset.presentation"},
                  {"detail", "admitted"},
                  {"case", step},
                  {"scope", 100U + step},
                  {"key", 200U},
                  {"snapshots", 0U},
                  {"reads", 0U},
                  {"reports", 0U},
                  {"stimulus", false},
                  {"owner", step == 6U ? 2U : 1U}};
      audit.consume(record);
      if (stimulus) {
        record["detail"] = "stimulus";
        record["stimulus"] = true;
        if (step == 4U) {
          record["original_width"] = 640U;
          record["current_width"] = 641U;
        }
        if (!(defect == "missing-stimulus" && step == 1U))
          audit.consume(record);
      }
      auto deferred = record;
      deferred["detail"] = "deferred";
      deferred["current_owner"] = step == 5U ? 2U : 1U;
      deferred["owner_current"] = step != 5U;
      deferred["request_current"] = step == 4U;
      deferred["current_scope"] = step == 2U ? 103U : step == 4U ? 104U : 0U;
      deferred["current_key"] = step == 5U ? 0U : 200U;
      deferred["geometry_current"] = step != 4U;
      if (step == 4U && defect != "missing-deferred")
        audit.consume(deferred);
      if (observed || (step == 2U && defect == "retired-rendered")) {
        for (unsigned index = 0U; index < 3U; ++index) {
          if (defect == "missing-rendered" && step == 3U && index == 0U)
            continue;
          audit.consume({{"event", index == 0U ? "integration.dataset_pixels"
                                               : "integration.dataset_divider_pixels"},
                         {"control", index == 0U ? "dataset.presentation"
                                     : index == 1U || defect == "duplicate-rendered"
                                         ? "train.dataset.benchmark_divider"
                                         : "train.dataset.dimensions_divider"},
                         {"a", 200U},
                         {"custody_scope", 100U + step},
                         {"custody_case", step}});
        }
      }
      record["detail"] = observed ? "observed" : "invalidated";
      record["snapshots"] = observed ? 1U : 0U;
      record["reads"] = observed ? 3U : 0U;
      record["reports"] = observed ? 3U : 0U;
      if (step == 2U) {
        if (defect == "stale-scope")
          record["scope"] = 101U;
        if (defect == "wrong-key")
          record["key"] = 201U;
        if (defect == "retired-read")
          record["reads"] = 1U;
        if (defect == "missing-count")
          record.erase("reports");
        if (defect == "conflicting-outcome")
          record["detail"] = "observed";
      }
      if (step == 3U && defect == "extra-snapshot")
        record["snapshots"] = 2U;
      if (!(step == 2U && defect == "missing"))
        audit.consume(record);
      if (step == 2U && defect == "duplicate")
        audit.consume(record);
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
          if (defect == "unchanged-owner")
            extra["current_owner"] = 1U;
          audit.consume(extra);
        }
        if (step != 4U)
          audit.consume(deferred);
        if (step == 4U) {
          extra["detail"] = "restored";
          extra["current_width"] = defect == "failed-restoration" ? 641U : 640U;
          audit.consume(extra);
        }
        extra["detail"] = "drained";
        extra["restored"] = true;
        extra["scratch_unchanged"] = true;
        extra["reports_unchanged"] = true;
        if (step == 2U && defect == "post-retirement-work")
          extra["reads"] = 1U;
        if (step == 5U && defect == "replacement-scratch")
          extra["scratch_empty"] = false;
        if (step == 5U && defect == "replacement-report")
          extra["owner_reports"] = 1U;
        if (!(step == 2U && defect == "missing-drain"))
          audit.consume(extra);
      }
    }
    CHECK(audit.dataset_presentation_complete() == (defect == "none"));
  }
}

TEST_CASE("workflow action pixels require a complete measured label and balanced frame insets",
          kAuditTags) {
  for (const auto height : {46.0, 68.0}) {
    const Json record{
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
    for (const auto& [field, index, value] :
         std::initializer_list<std::tuple<const char*, std::size_t, double>>{
           {"screen_bounds", 0, 12.0},
           {"screen_bounds", 1, 100.0},
           {"screen_bounds", 2, 199.0},
           {"screen_bounds", 3, height + 1.0},
           {"frame_bounds", 2, 201.0},
           {"frame_bounds", 3, height + 3.0},
           {"clip_bounds", 0, 11.0},
           {"clip_bounds", 1, 101.0},
           {"label_bounds", 0, 10.0},
           {"label_bounds", 3, 0.0}}) {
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

TEST_CASE("training inputs remain compact separated and contained at desktop widths", kAuditTags) {
  const auto check = [](const Bounds grid, std::array<Bounds, 7> fields) {
    CHECK(grid.contains_compact_inputs(fields));
    auto changed = fields;
    for (auto& field : changed)
      field.width *= 0.4;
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
  check({20, 40, 612, 190}, {{{20, 66, 112, 28},
                              {226, 66, 112, 28},
                              {432, 66, 112, 28},
                              {20, 131, 112, 28},
                              {226, 131, 112, 28},
                              {432, 131, 112, 28},
                              {20, 197, 112, 28}}});
  check({20, 40, 818, 125}, {{{20, 66, 112, 28},
                              {226, 66, 112, 28},
                              {432, 66, 112, 28},
                              {638, 66, 112, 28},
                              {20, 131, 112, 28},
                              {226, 131, 112, 28},
                              {432, 131, 112, 28}}});
  const Bounds card{20, 40, 1504, 320};
  const std::array<Bounds, 3> workers{{{20, 66, 216, 28}, {242, 66, 216, 28}, {20, 100, 216, 32}}};
  const std::array<Bounds, 3> validation{
    {{520, 66, 216, 28}, {742, 66, 216, 28}, {520, 120, 216, 28}}};
  CHECK(contains_worker_controls(card, workers, 438));
  const std::array<Bounds, 3> stacked{{{20, 66, 216, 28}, {20, 120, 216, 28}, {20, 154, 216, 32}}};
  const std::array<Bounds, 3> paired{{{20, 66, 202, 28}, {228, 66, 202, 28}, {20, 100, 216, 32}}};
  CHECK(contains_worker_controls(card, stacked, 384));
  CHECK(contains_worker_controls(card, stacked, 409.99));
  CHECK_FALSE(contains_worker_controls(card, paired, 409.99));
  CHECK(contains_worker_controls(card, paired, 410));
  CHECK_FALSE(contains_worker_controls(card, stacked, 410));
  const Bounds first_column{card.x, card.y, (card.width - 32.0) / 3.0, card.height};
  CHECK(contains_worker_controls(first_column, workers, 438));
  auto shifted = workers;
  for (auto& field : shifted)
    field.x += first_column.width + 16.0;
  CHECK(contains_worker_controls(card, shifted, 438));
  CHECK_FALSE(contains_worker_controls(first_column, shifted, 438));
  CHECK(card.contains_compact_inputs(validation));
  CHECK(card.contains_separated({workers, validation}));
  auto changed = workers;
  changed[1].x = 236;
  CHECK_FALSE(contains_worker_controls(card, changed, 438));
  changed = workers;
  changed.back().y = 94;
  CHECK_FALSE(contains_worker_controls(card, changed, 438));
  changed.back() = validation.front();
  CHECK_FALSE(card.contains_separated({changed, validation}));
  auto incomplete = validation;
  incomplete.back().width = 438;
  CHECK_FALSE(card.contains_compact_inputs(incomplete));
  CHECK_FALSE(card.contains_compact_inputs(std::array{Bounds{20, 160, 1504, 28}}));
}

TEST_CASE("status paragraphs preserve a readable text size and one normal-height line",
          kAuditTags) {
  for (const auto& [size, normal] :
       {std::pair{12.0, 12.0}, {13.5, 14.0}, {18.0, 20.0}, {10.0, 10.0}}) {
    BrowserAudit audit;
    const double line = normal + 5.0;
    audit.consume({{"event", "integration.dataset_status_reference"},
                   {"a", normal},
                   {"b", 12.0},
                   {"c", line},
                   {"d", 0.5}});
    audit.consume({{"event", "integration.dataset_status_font"},
                   {"a", size},
                   {"b", normal},
                   {"c", line},
                   {"d", line}});
    CHECK(audit.dataset_status_valid);
  }
  for (const auto values :
       {std::array{8.0, 15.6, 15.6}, std::array{12.5, 15.6, 15.6}, std::array{11.5, 15.6, 15.6},
        std::array{12.0, 10.4, 10.4}, std::array{12.0, 15.6, 31.2}}) {
    BrowserAudit audit;
    audit.consume({{"event", "integration.dataset_status_reference"},
                   {"a", 12.0},
                   {"b", 12.0},
                   {"c", 15.6},
                   {"d", 0.5}});
    audit.consume({{"event", "integration.dataset_status_font"},
                   {"a", values[0]},
                   {"b", 12.0},
                   {"c", values[1]},
                   {"d", values[2]}});
    CHECK_FALSE(audit.dataset_status_valid);
  }
}

TEST_CASE("Dataset readable text requires the exact narrow compiling frame", kAuditTags) {
  for (const std::string defect :
       {"none", "wide-frame", "native-frame", "short-caption", "wrong-caption", "wide-row",
        "missing-fit", "missing-reference", "too-small", "wrong-step", "short-line", "wrapped",
        "stale-frame"}) {
    BrowserAudit audit;
    if (defect != "missing-fit" && defect != "missing-reference")
      audit.consume({{"event", "integration.dataset_status_reference"},
                     {"control", "train.dataset.progress.pixels"},
                     {"a", 12.0},
                     {"b", 12.0},
                     {"c", 15.6},
                     {"d", 0.5}});
    if (defect != "missing-fit")
      audit.consume({{"event", "integration.dataset_status_font"},
                     {"control", "train.dataset.progress.pixels"},
                     {"a", defect == "too-small"    ? 9.5
                           : defect == "wrong-step" ? 9.25
                                                    : 12.0},
                     {"b", 12.0},
                     {"c", defect == "short-line" ? 12.35 : 15.6},
                     {"d", defect == "wrapped" ? 31.2 : 15.6}});
    if (defect == "stale-frame")
      audit.consume({{"event", "integration.dataset_frame"}, {"a", 209U}});
    audit.consume({{"event", "integration.dataset_draw"},
                   {"control", "integration.dataset.fixture"},
                   {"a", 0.0},
                   {"b", 0.0},
                   {"c", 224.0},
                   {"d", 600.0}});
    audit.consume({{"event", "integration.dataset_draw"},
                   {"control", "train.dataset.benchmark_divider"},
                   {"a", 12.0},
                   {"b", 12.0},
                   {"c", 200.0},
                   {"d", 9.0}});
    audit.consume({{"event", "integration.dataset_draw"},
                   {"control", "train.dataset.progress.pixels"},
                   {"detail", defect == "short-caption" ? "Pixels\nComplete"
                              : defect == "wrong-caption"
                                  ? "Pixels\nWaiting · 2,345 / 9,876"
                                  : "Pixels\nCompiling image pixels · 2,345 / 9,876 images"},
                   {"a", 12},
                   {"b", 30},
                   {"c", defect == "wide-row" ? 336.0 : 200.0},
                   {"d", 43.2}});
    audit.consume({{"event", "integration.dataset_frame"},
                   {"a", defect == "wide-frame"     ? 209U
                         : defect == "native-frame" ? 100U
                                                    : 200U}});
    CHECK(audit.dataset_narrow_status_readable == (defect == "none"));
    CHECK_FALSE(audit.dataset_pixels_status_font);
  }
}
}  // namespace mmltk::acceptance::wayland

TEST_CASE("validation saved output audit requires six exact published sample identities",
          "[workspace][audit][output]") {
  mmltk::acceptance::wayland::BrowserAudit audit;
  for (unsigned index : {2U, 9U, 1U, 15U, 8U, 3U})
    audit.validation_saved_samples.push_back(
        {{"a", 4U},
         {"b", index},
         {"c", 6U},
         {"control", "output/validate/run-0001/samples"},
         {"detail", "sample-" + std::to_string(index) + ".png"}});
  audit.consume({{"event", "integration.validation_progressive"},
                 {"detail", "opened"},
                 {"control", "4:2"},
                 {"a", 4U},
                 {"b", 1U},
                 {"c", 1U},
                 {"d", 7U}});
  audit.consume({{"event", "integration.validation_progressive"},
                 {"detail", "closed"},
                 {"a", 4U},
                 {"b", 6U},
                 {"c", 0U},
                 {"d", 8U}});
  for (unsigned index = 0U; index < 6U; ++index)
    audit.consume({{"event", "integration.validation_restored_tile"},
                   {"a", 4U},
                   {"b", index},
                   {"c", 20U},
                   {"d", 20U}});
  REQUIRE(audit.validation_samples_complete());
  SECTION("duplicate saved identity") {
    audit.validation_saved_samples.back()["b"] = 2U;
  }
  SECTION("detail opened with no later sample") {
    audit.validation_progressive.front()["b"] = 6U;
  }
  SECTION("selected sample from another generation") {
    audit.validation_progressive.front()["control"] = "3:2";
  }
  SECTION("selected sample absent from closed atlas") {
    audit.validation_progressive.front()["control"] = "4:99";
  }
  SECTION("detail opened after completion") {
    audit.validation_progressive.front()["c"] = 0U;
  }
  SECTION("close retained the old frame") {
    audit.validation_progressive.back()["d"] = 7U;
  }
  SECTION("close restored another generation") {
    audit.validation_progressive.back()["a"] = 3U;
  }
  SECTION("missing tile pixels") {
    audit.validation_restored_tiles.pop_back();
  }
  SECTION("black tile pixels") {
    audit.validation_restored_tiles.back()["d"] = 0U;
  }
  SECTION("duplicate tile pixels") {
    audit.validation_restored_tiles.back()["b"] = 0U;
  }
  CHECK_FALSE(audit.validation_samples_complete());
}

namespace mmltk::acceptance::wayland {
TEST_CASE("prediction output evidence decodes real files and rejects suffix-only claims",
          "[workspace][audit][prediction]") {
  mmltk::testsupport::ScopedTempDir temporary("prediction-output-audit");
  const auto root = temporary.path();
  std::filesystem::create_directory(root / "samples");
  const std::array<std::uint8_t, 12> pixels{255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
  REQUIRE(stbi_write_png((root / "sample.png").c_str(), 2, 2, 3, pixels.data(), 6) != 0);
  REQUIRE(stbi_write_png((root / "samples" / "sample-3.png").c_str(), 2, 2, 3, pixels.data(), 6) !=
          0);
  const auto generated = mmltk::testsupport::run_subprocess_capture_output(
      {"ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=red:size=16x16:rate=4:duration=2",
       "-c:v", "libx264", "-bf", "0", "-f", "matroska", "-live", "1",
       (root / "prediction.mkv").string()});
  REQUIRE(generated.exit_code == 0);
  std::filesystem::copy_file(root / "prediction.mkv", root / "prediction.partial.mkv");
  BrowserAudit audit;
  const auto output_record = [&](std::string_view stage, const std::filesystem::path& file,
                                 std::optional<unsigned> samples,
                                 std::optional<unsigned> processed) {
    Json record{{"event", "integration.prediction.output"},
                {"detail", stage},
                {"control", (root / file).string()},
                {"c", 0.0},
                {"d", 1.0}};
    if (samples)
      record["a"] = *samples;
    if (processed)
      record["b"] = *processed;
    return record;
  };
  audit.consume(output_record("compiled", "samples/sample-3.png", 1U, 1U));
  const auto image = output_record("image", "sample.png", 1U, 1U);
  audit.consume(image);
  const auto video = output_record("video", "prediction.mkv", std::nullopt, 8U);
  audit.consume(video);
  audit.consume(output_record("stop", "prediction.partial.mkv", std::nullopt, std::nullopt));
  CHECK(std::ranges::all_of(audit.prediction_outputs, [](bool value) { return value; }));
  for (int index = 0; index < 3; ++index)
    audit.consume({{"event", "integration.prediction.saving"}, {"a", index}, {"b", 1U}});
  CHECK(std::ranges::all_of(audit.prediction_saving_controls, [](bool value) { return value; }));
  std::filesystem::create_directories(root / "empty" / ".mmltk-run-claim");
  for (const auto* stage : {"compiled", "image"})
    audit.consume({{"event", "integration.prediction.no_output"},
                   {"detail", stage},
                   {"control", (root / "empty").string()},
                   {"a", 1U}});
  CHECK(std::ranges::all_of(audit.prediction_no_outputs, [](bool value) { return value; }));
  std::ofstream(root / "empty" / "unexpected.json") << "{}";
  audit.consume({{"event", "integration.prediction.no_output"},
                 {"detail", "image"},
                 {"control", (root / "empty").string()},
                 {"a", 1U}});
  CHECK_FALSE(audit.prediction_no_outputs[1]);
  std::ofstream(root / "prediction.mkv", std::ios::trunc) << "not video";
  audit.consume(video);
  CHECK_FALSE(audit.prediction_outputs[2]);
  std::filesystem::remove(root / "sample.png");
  audit.consume(image);
  CHECK_FALSE(audit.prediction_outputs[1]);
}
}  // namespace mmltk::acceptance::wayland

TEST_CASE("workflow GPU evidence requires ordered cards and selected native runs",
          "[workspace][audit][gpu]") {
  mmltk::acceptance::wayland::BrowserAudit audit;
  for (const std::string name : {"train", "validate", "predict", "export"}) {
    audit.workflow_gpu_selected[name] = {1, 3, 2, 1};
    audit.workflow_gpu_operations[name].insert(1U);
    audit.consume(
        {{"event", "integration.workflow.operation_admitted"}, {"control", name}, {"a", 1U}});
    audit.consume_native_gpu({{"event", "workflow.gpu_execution"},
                              {"participant", name},
                              {"owner", name == "train"      ? "training"
                                        : name == "validate" ? "validation"
                                        : name == "predict"  ? "prediction"
                                                             : "export"},
                              {"sequence", 1U},
                              {"value", 0U},
                              {"detail", 1U},
                              {"device", 1}});
    for (const std::string stage : {"light", "dark", "wide", "narrow"}) {
      const double width = stage == "narrow" ? 158.0 : 230.0;
      audit.workflow_gpu_layout[{stage, name + ".card.output"}] = {100, 100, width, 70};
      audit.workflow_gpu_layout[{stage, name + ".card.gpu"}] = {100, 177, width, 123};
      if (name != "export") {
        std::size_t index = 0;
        const std::size_t columns = stage == "narrow" ? 1U : 2U;
        for (const auto& [precision, caption] :
             std::array{std::pair{"fp32", "FP32"}, std::pair{"fp16", "AMP FP16"},
                        std::pair{"bf16", "AMP BF16"}}) {
          const auto x = 112.0 + 105.0 * static_cast<double>(index % columns),
                     y = 190.0 + 30.0 * static_cast<double>(index / columns);
          audit.workflow_gpu_layout[{stage, name + ".precision." + precision}] = {
            x, y, columns == 1U ? 134.0 : 101.0, 24};
          audit.workflow_gpu_layout[{stage, name + ".label." + caption}] = {x + 20.0, y + 2.0, 79,
                                                                            20};
          ++index;
          audit.consume({{"event", "integration.workflow_precision_focus"},
                         {"control", name + ".precision." + precision},
                         {"a", 1U}});
          audit.consume({{"event", "integration.workflow_keyboard"},
                         {"control", name + ".precision." + precision},
                         {"detail", "Enter"}});
          audit.consume({{"event", "integration.workflow_precision_selected"},
                         {"control", name},
                         {"detail", precision},
                         {"a", 3U},
                         {"b", 1U}});
        }
      }
    }
  }
  REQUIRE(audit.workflow_gpus_complete());
  const Json second_export_run{{"event", "workflow.gpu_execution"},
                               {"participant", "export"},
                               {"owner", "export"},
                               {"sequence", 2U},
                               {"value", 0U},
                               {"detail", 1U},
                               {"device", 1}};
  SECTION("admitted cancellation without progress needs no invented execution") {
    audit.consume(
        {{"event", "integration.workflow.operation_admitted"}, {"control", "export"}, {"a", 2U}});
    CHECK(audit.workflow_gpus_complete());
    return;
  }
  SECTION("admitted execution before progress is accepted") {
    audit.consume(
        {{"event", "integration.workflow.operation_admitted"}, {"control", "export"}, {"a", 2U}});
    audit.consume_native_gpu(second_export_run);
    CHECK(audit.workflow_gpus_complete());
    return;
  }
  SECTION("extra native generation has no admission") {
    audit.consume_native_gpu(second_export_run);
  }
  SECTION("missing workflow") {
    audit.workflow_gpu_runs.erase({"export", 1U});
  }
  SECTION("wrong native selection") {
    audit.workflow_gpu_runs[{"predict", 1U}][0] = 0;
  }
  SECTION("unobserved operation cannot satisfy evidence") {
    audit.workflow_gpu_operations["export"] = {2U};
  }
  SECTION("frontend selector echo is not native evidence") {
    audit.workflow_gpu_runs.erase({"export", 1U});
    audit.consume({{"event", "integration.workflow_gpu_run"},
                   {"control", "export"},
                   {"a", 1},
                   {"b", 1},
                   {"c", 1},
                   {"d", 1}});
  }
  SECTION("duplicate native rank") {
    audit.consume_native_gpu({{"event", "workflow.gpu_execution"},
                              {"participant", "train"},
                              {"owner", "training"},
                              {"sequence", 1U},
                              {"value", 0U},
                              {"detail", 1U},
                              {"device", 1}});
  }
  SECTION("missing native rank") {
    audit.workflow_gpu_runs[{"train", 1U}] = {1, -1};
  }
  SECTION("card above output") {
    audit.workflow_gpu_layout[{"light", "validate.card.gpu"}][1] = 0;
  }
  SECTION("narrow missing") {
    audit.workflow_gpu_layout.erase({"narrow", "train.card.gpu"});
  }
  SECTION("precision radio missing") {
    audit.workflow_gpu_layout.erase({"light", "validate.precision.bf16"});
  }
  SECTION("precision label missing") {
    audit.workflow_gpu_layout.erase({"wide", "validate.label.AMP FP16"});
  }
  SECTION("precision label overflows radio") {
    audit.workflow_gpu_layout[{"light", "train.label.FP32"}][2] = 112;
  }
  SECTION("precision radio overlaps previous row") {
    audit.workflow_gpu_layout[{"light", "train.precision.bf16"}][1] = 213;
  }
  SECTION("precision focus absent") {
    audit.workflow_keyboard.erase("train.precision.fp16");
  }
  SECTION("precision selection unsettled") {
    audit.workflow_precision_selected["predict"].erase("fp16");
  }
  SECTION("multi GPU falls back to zero") {
    audit.workflow_gpu_selected["export"][0] = 0;
    audit.workflow_gpu_runs[{"export", 1U}][0] = 0;
  }
  CHECK_FALSE(audit.workflow_gpus_complete());
}

TEST_CASE(
    "training source pixels require stable identity and original observations after coalescing and "
    "reconnect",
    "[workspace][audit][training]") {
  mmltk::acceptance::wayland::BrowserAudit audit;

  struct Stage {
    unsigned source, points, original;
    unsigned generation = 0, cursor = 0;
  };

  constexpr std::array<Stage, 10> stages{{{1, 103, 10},
                                          {2, 103, 11},
                                          {2, 103, 11},
                                          {0, 103, 12},
                                          {1, 6, 4, 51, 100},
                                          {2, 6, 5, 51, 100},
                                          {2, 12, 11, 51, 200},
                                          {2, 12, 11, 52, 200},
                                          {0, 12, 12, 52, 200},
                                          {0, 103, 12}}};
  CHECK_FALSE(audit.training_sources_complete());
  for (const bool run : {false, true}) {
    for (std::size_t index = 0; index < stages.size(); ++index) {
      const auto& stage = stages[index];
      audit.consume(
          {{"event", run ? "integration.training_source_run" : "integration.training_sources"},
           {"control", "train.metrics.plot"},
           {"detail", "retained-pixels"},
           {"a", index},
           {"b", run ? unsigned(stage.generation != 0) : stage.source},
           {"c", run ? stage.generation : stage.points},
           {"d", run ? stage.cursor : stage.original}});
    }
    CHECK(audit.training_sources_complete() == run);
  }
  REQUIRE(audit.training_sources_complete());
  SECTION("saved source switch cannot change opened generation") {
    audit.training_source_runs[5][2] = 0;
  }
  SECTION("later page preserves nondefault source") {
    audit.training_sources[6][1] = 1;
  }
  SECTION("saved reconnect preserves nondefault source") {
    audit.training_sources[7][1] = 1;
  }
  SECTION("saved reconnect rebinds native generation") {
    audit.training_source_runs[7][2] = 51;
  }
  SECTION("saved paging retains its cursor") {
    audit.training_source_runs[6][3] = 100;
  }
  SECTION("live return retains its independent source") {
    audit.training_sources[9][1] = 1;
  }
  SECTION("duplicate cannot satisfy bounded evidence") {
    audit.training_sources.push_back(audit.training_sources.back());
  }
  SECTION("coalesced current is not an original observation") {
    audit.training_sources[1][3] = 103;
  }
  SECTION("reconnect retains nondefault selection") {
    audit.training_sources[2][1] = 1;
  }
  SECTION("synchronized records have their own identity") {
    audit.training_sources[3][1] = 2;
  }
  CHECK_FALSE(audit.training_sources_complete());
}

namespace mmltk::acceptance::wayland {
TEST_CASE("Keypoint evidence requires current paired catalog retained derived and clean pixels",
          "[workspace][audit][keypoints]") {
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
    PixelCase{"keypoint-predict-upscale", "workflow.visual.workspace", 17, 17, 17, 0, false, false,
              false},
    PixelCase{"live-capture-only", "workflow.visual.workspace", 100, 80, 0, 0, true, false, false},
    PixelCase{"live-production-analysis", "workflow.visual.workspace", 17, 17, 17, 0, false, false,
              false},
    PixelCase{"live-zero-detections", "workflow.visual.workspace", 100, 80, 0, 0, true, false,
              false},
    PixelCase{"live-filtered-detections", "workflow.visual.workspace", 100, 80, 0, 0, true, false,
              false},
    PixelCase{"live-new-model-restart", "workflow.visual.workspace", 17, 17, 17, 0, false, false,
              false},
    PixelCase{"live-failure-raw", "workflow.visual.workspace", 100, 80, 0, 0, true, false, false},
    PixelCase{"live-upscale", "workflow.visual.workspace", 17, 17, 17, 0, false, false, false},
    PixelCase{"live-import-clean", "workflow.visual.workspace", 17, 17, 0, 17, false, true, false},
    PixelCase{"catalog-pe-image", "workflow.visual.workspace", 17, 17, 0, 17, false, false, true},
  };
  constexpr std::uint64_t filtered = (1ULL << 53U) + 3U;
  const auto presentation = std::to_string(filtered + 7U);
  for (const auto& record : cases) {
    const auto name = std::string_view{record.stage};
    const auto revision = std::to_string(filtered + (name == "live-failure-raw"       ? 1U
                                                     : name == "live-zero-detections" ? 2U
                                                                                      : 0U));
    audit.consume(
        {{"event", "integration.workflow.pixels"},
         {"detail", record.stage},
         {"control", record.control},
         {"a", revision},
         {"b", presentation},
         {"c", record.sampled},
         {"d", record.matched},
         {"native_joints", record.joints},
         {"analyzed", std::string_view(record.stage) == "live-filtered-detections" ||
                          std::string_view(record.stage) == "live-zero-detections"},
         {"analyzed_empty", std::string_view(record.stage) == "live-filtered-detections" ||
                                std::string_view(record.stage) == "live-zero-detections"},
         {"matched", true},
         {"oks_pixels", 24U},
         {"current_receipt", true},
         {"drawn_source", revision},
         {"drawn_presentation", presentation},
         {"clean_import", record.clean},
         {"catalog_image", record.catalog},
         {"source_samples", record.source_samples},
         {"variation", 30U}});
  }
  for (bool empty : {false, true})
    audit.consume({{"event", "integration.workflow.completed"},
                   {"detail", empty ? "live-empty-document" : "live-filtered-document"},
                   {"a", std::to_string(filtered + (empty ? 2U : 0U))},
                   {"b", "0"},
                   {"c", std::to_string(filtered + 10U + empty)}});
  REQUIRE(audit.keypoint_pixels_complete());
  SECTION("reused imported document epoch") {
    audit.live_imports["live-empty-document"]["c"] =
        audit.live_imports.at("live-filtered-document").at("c");
  }
  SECTION("adjacent analyzed document") {
    audit.live_imports["live-empty-document"]["a"] = std::to_string(filtered + 1U);
  }
  SECTION("adjacent submitted draw") {
    audit.keypoint_pixels["live-filtered-detections"]["drawn_source"] =
        std::to_string(filtered + 1U);
  }
  SECTION("filtered detection leaked into the editor") {
    audit.live_imports["live-filtered-document"]["b"] = "1";
  }
  SECTION("missing import count") {
    audit.live_imports["live-empty-document"].erase("b");
  }
  SECTION("wrong image") {
    audit.keypoint_pixels["keypoint-predict"]["a"] = 0;
  }
  SECTION("wrong control") {
    audit.keypoint_pixels["keypoint-validate"]["control"] = "predict";
  }
  SECTION("missing joint") {
    audit.keypoint_pixels["live-production-analysis"]["d"] = 16;
  }
  SECTION("only background") {
    audit.keypoint_pixels["live-zero-detections"]["d"] = 0;
  }
  SECTION("lost analyzed empty distinction") {
    audit.keypoint_pixels["live-zero-detections"]["analyzed_empty"] = false;
  }
  SECTION("no OKS pixels") {
    audit.keypoint_pixels["keypoint-validate"]["oks_pixels"] = 0;
  }
  SECTION("missing path") {
    audit.keypoint_pixels.erase("live-new-model-restart");
  }
  SECTION("missing failure pixels") {
    audit.keypoint_pixels.erase("live-failure-raw");
  }
  SECTION("failure read another product") {
    audit.keypoint_pixels["live-failure-raw"]["a"] = 3;
    audit.keypoint_pixels["live-failure-raw"]["drawn_source"] = 3;
  }
  SECTION("stale receipt") {
    audit.keypoint_pixels["live-failure-raw"]["current_receipt"] = false;
  }
  SECTION("stale presentation") {
    audit.keypoint_pixels["live-upscale"]["drawn_presentation"] = 7;
  }
  SECTION("missing Live derived pixels") {
    audit.keypoint_pixels.erase("live-upscale");
  }
  SECTION("burned imported object") {
    audit.keypoint_pixels["live-import-clean"]["d"] = 16;
  }
  SECTION("blank catalog image") {
    audit.keypoint_pixels["catalog-pe-image"]["variation"] = 0;
  }
  CHECK_FALSE(audit.keypoint_pixels_complete());
}

TEST_CASE("Catalog workflow evidence joins canonical prepared models to actual native operations",
          "[workspace][audit][keypoints][model]") {
  BrowserAudit audit;
  std::string pe, pose;
  std::uint64_t pose_model = 0;
  for (std::size_t row = 0; row < rf::kPresetCatalog.size(); ++row) {
    const auto& preset = rf::kPresetCatalog[row];
    const bool keypoints = preset.task == rf::ModelTask::Keypoints;
    if (keypoints)
      pose = preset.preset_name;
    else if (preset.backbone.kind == rf::BackboneKind::PeCoreTiny && pe.empty())
      pe = preset.preset_name;
    const auto model = row + 11U, generation = keypoints ? 2U : row + 3U;
    if (keypoints)
      pose_model = model;
    for (const auto stage : {"prepared", "completed"})
      audit.consume({{"event", "integration.keypoint.catalog"},
                     {"control", preset.preset_name},
                     {"detail", stage},
                     {"a", model},
                     {"b", std::string_view(stage) == "prepared" ? 0U : generation},
                     {"c", preset.resolution},
                     {"d", row}});
    audit.consume_native_gpu({{"event", "workflow.gpu_execution"},
                              {"owner", keypoints ? "training" : "prediction"},
                              {"participant", keypoints ? "train" : "predict"},
                              {"sequence", generation},
                              {"value", 0U},
                              {"detail", 1U},
                              {"device", 0}});
  }
  audit.consume({{"event", "integration.keypoint.training-artifact"},
                 {"control", "/session/training/catalog-keypoint/model.pt"},
                 {"detail", "actual-run"},
                 {"a", pose_model},
                 {"b", 2U},
                 {"c", 4U},
                 {"d", .5}});
  audit.consume({{"event", "integration.keypoint.training-output"},
                 {"control", "/session/training/catalog-keypoint"},
                 {"detail", "actual-run"},
                 {"a", pose_model},
                 {"b", 2U},
                 {"c", 4U},
                 {"d", .5}});
  REQUIRE(audit.keypoint_catalog_complete());
  SECTION("selection only") {
    audit.keypoint_catalog.erase({pe, "completed"});
  }
  SECTION("custom compact model") {
    audit.keypoint_catalog.at({pose, "prepared"})["control"] = "rf-detr-nano";
  }
  SECTION("wrong resolution") {
    audit.keypoint_catalog.at({pose, "completed"})["c"] = 64;
  }
  SECTION("old operation") {
    audit.keypoint_catalog.at({pe, "completed"})["b"] = 1;
  }
  SECTION("wrong prepared model") {
    audit.keypoint_catalog.at({pose, "completed"})["a"] = 11;
  }
  SECTION("no native execution") {
    audit.workflow_gpu_runs.erase({"train", 2});
  }
  SECTION("wrong artifact run") {
    audit.keypoint_training_artifact["b"] = 1;
  }
  SECTION("wrong output run") {
    audit.keypoint_training_output["detail"] = "another-run";
  }
  SECTION("missing output identity") {
    audit.keypoint_training_output.erase("a");
  }
  CHECK_FALSE(audit.keypoint_catalog_complete());
}

TEST_CASE("Catalog keypoint training requires matching native admission and successful settlement",
          "[workspace][audit][keypoints][model]") {
  NativeAudit audit;
  const auto& preset = *std::ranges::find_if(
      rf::kPresetCatalog, [](const auto& value) { return value.task == rf::ModelTask::Keypoints; });
  const auto message = "requested_preset=" + std::string(preset.preset_name) +
                       " requested_resolution=" + std::to_string(preset.resolution) +
                       " prepared_preset=" + std::string(preset.preset_name) +
                       " prepared_resolution=" + std::to_string(preset.resolution) +
                       " validation=input test=";
  audit.consume({{"kind", "gui_runtime"},
                 {"owner", "training"},
                 {"event", "training.inputs"},
                 {"sequence", 2U},
                 {"detail", preset.resolution},
                 {"message", message}});
  REQUIRE_FALSE(audit.CatalogTrainingCompleted(2, preset.preset_name, preset.resolution));
  audit.consume(
      {{"kind", "gui_runtime"},
       {"owner", "training"},
       {"event", "training.operation.settled"},
       {"sequence", 2U},
       {"detail",
        static_cast<unsigned>(mmltk::controller::contracts::ComputeOperationOutcome::Succeeded)}});
  REQUIRE(audit.CatalogTrainingCompleted(2, preset.preset_name, preset.resolution));
  SECTION("wrong generation") {
    CHECK_FALSE(audit.CatalogTrainingCompleted(1, preset.preset_name, preset.resolution));
  }
  SECTION("wrong architecture") {
    CHECK_FALSE(audit.CatalogTrainingCompleted(2, "rf-detr-nano", preset.resolution));
  }
  SECTION("wrong resolution") {
    CHECK_FALSE(audit.CatalogTrainingCompleted(2, preset.preset_name, 64));
  }
  SECTION("cancelled") {
    audit.catalog_training_terminals.at(2)["detail"] =
        static_cast<unsigned>(mmltk::controller::contracts::ComputeOperationOutcome::Cancelled);
    CHECK_FALSE(audit.CatalogTrainingCompleted(2, preset.preset_name, preset.resolution));
  }
}

TEST_CASE("Expected Live provider failure is armed for one exact component artifact and cause",
          "[workspace][audit][live]") {
  const std::string artifact = "/retained/fixture/export/model.onnx";
  Json failure{{"kind", "gui_runtime"},
               {"owner", "live"},
               {"event", "worker.failure"},
               {"message", "selected model artifact is unavailable: " + artifact +
                               " (No such file or directory)"}};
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
  SECTION("unrelated component") {
    failure["owner"] = "predict";
  }
  SECTION("unrelated artifact") {
    failure["message"] =
        "Live RF-DETR analysis provider for /user/model.onnx: open failed: No such file or "
        "directory";
  }
  SECTION("GPU failure") {
    failure["message"] =
        "Live RF-DETR analysis provider for " + artifact + ": CUDA completion failed";
  }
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

TEST_CASE("Acceptance artifact mutation restores only its session export on failure and scope exit",
          "[workspace][fixture][live]") {
  const mmltk::testsupport::ScopedTempDir root{"live-artifact-custody"};
  const auto exported = root / "export" / "model.onnx";
  const auto alternate = root / "alternate.onnx";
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
    SECTION("restores removed export on cancellation") {
    }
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
