#include "src/controller/presentation/annotation_palette.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <array>
#include <algorithm>
#include <string_view>
#include <utility>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <span>
#include <string>
#include <vector>
#include <cmath>
#include <future>
#include <stdexcept>
#include <cstring>
#include <cuda_runtime_api.h>
#include "src/backend/media/live/live_candidate_facts.h"
#include "src/test_support/filesystem_test_utils.hpp"
#include "src/controller/presentation/visual_document.h"
#include "src/controller/subsystems/annotation/detail/annotation_document.h"
#include "src/controller/subsystems/annotation/detail/annotation_object_identity.h"
#include "src/controller/subsystems/annotation/detail/annotation_render_state.h"
#include "src/controller/subsystems/annotation/annotation_system.h"
#include "src/frameworks/serialization/serialization.h"
#include "src/controller/subsystems/annotation/detail/annotation_mask.h"
#include "src/controller/presentation/visual_runtime_owner.h"
#include "src/test_support/async_test_utils.hpp"
#include "src/test_support/cuda_test_utils.hpp"
namespace mmltk::controller {
namespace {
[[nodiscard]] contracts::AnnotationSceneContent test_scene(const std::string_view identity) {
 return {
  .document = contracts::WorkspaceResource::From(identity, 1U),
  .categories = {{.value = "object"}},
  .frame_width = 64U,
  .frame_height = 64U,
  .frame_ready = true,
 };
}
void open_and_select_first(subsystems::annotation::AnnotationDocument& editor, const contracts::AnnotationSceneContent& scene) {
 REQUIRE(editor.Open(scene).outcome == subsystems::annotation::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({AnnotationObjectEdit{0}}).outcome == subsystems::annotation::DocumentOutcome::Applied);
}
[[nodiscard]] subsystems::annotation::LoadedAnnotationDocument save_and_reload(
 subsystems::annotation::AnnotationDocument& editor, const contracts::AnnotationSceneContent& source, const std::filesystem::path& path) {
 REQUIRE(editor.Save(path.string()).outcome == subsystems::annotation::DocumentOutcome::Applied);
 auto loaded = subsystems::annotation::load_annotation_document(source, path.string());
 REQUIRE(loaded);
 return std::move(*loaded);
}
void apply_gesture(
 subsystems::annotation::AnnotationDocument& editor, AnnotationPointer& pointer, contracts::AnnotationPoint end, contracts::AnnotationPointerPhase phase = contracts::AnnotationPointerPhase::End) {
 REQUIRE(editor.Pointer(pointer).outcome == subsystems::annotation::DocumentOutcome::Applied);
 pointer.phase = phase;
 ++pointer.sequence;
 pointer.point = end;
 REQUIRE(editor.Pointer(pointer).outcome == subsystems::annotation::DocumentOutcome::Applied);
}
[[nodiscard]] contracts::AnnotationSceneContent save_and_read_scene(subsystems::annotation::AnnotationDocument& editor, const std::filesystem::path& path) {
 REQUIRE(editor.Save(path.string()).outcome == subsystems::annotation::DocumentOutcome::Applied);
 std::ifstream file{path, std::ios::binary};
 const std::vector<char> characters{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
 auto decoded = mmltk::frameworks::serialization::decode<contracts::AnnotationUiState>(
  {.first = std::as_bytes(std::span{characters})}, {.max_bytes = contracts::kAnnotationUiStateByteBudget, .max_items = contracts::kAnnotationUiStateByteBudget});
 REQUIRE(decoded.has_value());
 return std::move(decoded->scene);
}
TEST_CASE("Native Annotation hit testing owns tool targets and selected handle precedence") {
 namespace document = subsystems::annotation;
 using Tool = contracts::AnnotationTool;
 using Shape = contracts::AnnotationShape;
 using Role = contracts::AnnotationHandleRole;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://native-mouse-targets");
 scene.objects = {
  {.name = contracts::AnnotationText::From("point"), .shape = Shape::Point, .point = {12, 14}},
  {.name = contracts::AnnotationText::From("box"), .shape = Shape::Box, .box = {{10, 10}, {30, 30}}},
  {.name = contracts::AnnotationText::From("mask"), .shape = Shape::Mask, .box = {{3, 12}, {6, 13}}, .mask = {.runs = {{12, 3, 5}}, .present = true}},
  {.name = contracts::AnnotationText::From("spline"), .shape = Shape::Spline, .spline_knots = {{{20, 20}, {{10, 20}, true}, {{30, 20}, true}}}},
  {.name = contracts::AnnotationText::From("skeleton"),
   .shape = Shape::Skeleton,
   .skeleton_nodes = {{.key = "visible", .point = {40, 40}}, {.key = "hidden", .point = {55, 55}, .visibility = mmltk::backend::data::catalog::KeypointVisibility::Unannotated}}},
 };
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 const auto select = [&](std::uint16_t object) { REQUIRE(editor.Edit({.value = AnnotationObjectEdit{object}}).outcome == document::DocumentOutcome::Applied); };
 const auto hit = [&](contracts::AnnotationPoint point) {
  AnnotationPointer pointer{.interaction_id = 1U, .sequence = 1U, .point = point};
  REQUIRE(editor.ResolveTarget(pointer));
  return pointer.target;
 };
 select(0U);
 CHECK(hit({12, 14}) == contracts::AnnotationPointerTarget{0U, 0U, Role::Point});
 select(1U);
 CHECK(hit({5, 5}) == contracts::AnnotationPointerTarget{1U, 0U, Role::BoxCorner});
 CHECK(hit({34, 34}) == contracts::AnnotationPointerTarget{1U, 2U, Role::BoxCorner});
 select(3U);
 CHECK(hit({20, 20}) == contracts::AnnotationPointerTarget{3U, 0U, Role::SplineKnot});
 CHECK(hit({10, 20}) == contracts::AnnotationPointerTarget{3U, 0U, Role::SplineInHandle});
 CHECK(hit({30, 20}) == contracts::AnnotationPointerTarget{3U, 0U, Role::SplineOutHandle});
 select(4U);
 CHECK(hit({40, 40}) == contracts::AnnotationPointerTarget{4U, 0U, Role::SkeletonNode});
 CHECK_FALSE(hit({55, 55}).object);
 CHECK(hit({3.125F, 12.75F}).object == 2U);
 CHECK_FALSE(hit({6.0F, 12.75F}).object);
 for (const auto entry : mmltk::frameworks::reflection::enum_entries<Tool>()) {
  if (entry.value == Tool::Select) continue;
  const auto object = entry.value == Tool::Spline ? 3U : entry.value == Tool::Skeleton ? 4U : 2U;
  select(static_cast<std::uint16_t>(object));
  REQUIRE(editor.Edit({.value = AnnotationToolEdit{entry.value}}).outcome == document::DocumentOutcome::Applied);
  const auto target = hit({20.25F, 21.5F});
  if (entry.value == Tool::Box || entry.value == Tool::Point)
   CHECK_FALSE(target.object);
  else
   CHECK(target.object == object);
  CHECK_FALSE(target.element);
  CHECK_FALSE(target.role);
 }
}
TEST_CASE("Native Annotation body hits use reverse enabled-object order and exact point tolerance") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://native-body-hits");
 scene.objects = {
  {.name = contracts::AnnotationText::From("lower"), .shape = contracts::AnnotationShape::Point, .point = {20, 20}},
  {.name = contracts::AnnotationText::From("upper"), .shape = contracts::AnnotationShape::Point, .point = {20, 20}},
  {.name = contracts::AnnotationText::From("disabled"), .shape = contracts::AnnotationShape::Point, .point = {20, 20}, .enabled = false},
 };
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 AnnotationPointer pointer{.interaction_id = 1U, .sequence = 1U, .point = {26, 20}};
 REQUIRE(editor.ResolveTarget(pointer));
 CHECK(pointer.target.object == 1U);
 pointer.point.x = 26.125F;
 REQUIRE(editor.ResolveTarget(pointer));
 CHECK_FALSE(pointer.target.object);
}
void check_mask_hits(subsystems::annotation::AnnotationDocument& editor) {
 const auto& scene = editor.ui().scene;
 for (const auto& object : scene.objects) {
  REQUIRE(std::ranges::is_sorted(object.mask.runs));
  for (std::size_t i = 1; i < object.mask.runs.size(); ++i) {
   const auto& previous = object.mask.runs[i - 1];
   const auto& run = object.mask.runs[i];
   REQUIRE((previous.row != run.row || previous.last + 1U < run.first));
  }
 }
 for (float y : {-2.0F, 0.0F, 0.75F, 9.75F, 10.0F, 11.5F, 12.75F, 14.0F, 15.0F, 19.5F, 25.5F, 63.75F, 64.0F, 65536.0F}) {
  for (float x : {-1.0F, 0.0F, 0.25F, 3.0F, 5.999F, 6.0F, 9.75F, 10.0F, 11.5F, 12.75F, 14.999F, 15.0F, 20.0F, 25.5F, 63.75F, 64.0F}) {
   CAPTURE(x, y);
   contracts::AnnotationPointerTarget expected;
   if (const auto selected = editor.ui().editor.selected_object) {
    const auto& box = scene.objects[*selected].box;
    const std::array<contracts::AnnotationPoint, 4> corners{
     {{box.first.x - 5, box.first.y - 5}, {box.second.x + 4, box.first.y - 5}, {box.second.x + 4, box.second.y + 4}, {box.first.x - 5, box.second.y + 4}}
    };
    for (std::size_t i = 0; i < corners.size(); ++i) {
     if (std::hypot(x - corners[i].x, y - corners[i].y) <= 6.0F) {
      expected = {*selected, static_cast<std::uint16_t>(i), contracts::AnnotationHandleRole::BoxCorner};
      break;
     }
    }
   }
   if (!expected.object) {
    for (std::size_t i = scene.objects.size(); i-- != 0;) {
     const auto& object = scene.objects[i];
     if (object.enabled &&
         std::ranges::any_of(object.mask.runs, [x, y](auto run) { return run.row == static_cast<std::uint16_t>(std::clamp(y, 0.0F, 65535.0F)) && x >= run.first && x < run.last + 1.0F; })) {
      expected.object = static_cast<std::uint16_t>(i);
      break;
     }
    }
   }
   AnnotationPointer pointer{.interaction_id = 99U, .sequence = 1U, .point = {x, y}};
   REQUIRE(editor.ResolveTarget(pointer));
   CHECK(pointer.target == expected);
  }
 }
}
TEST_CASE("Annotation normalized mask membership preserves fractional hits and mutation history") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://mask-membership");
 contracts::AnnotationObject object{
  .name = contracts::AnnotationText::From("mask"),
  .shape = contracts::AnnotationShape::Mask,
  .mask = {.runs = {{14, 10, 14}, {0, 3, 5}, {12, 14, 14}, {10, 12, 14}, {10, 10, 12}, {11, 10, 10}, {11, 14, 14}, {12, 10, 10}, {13, 10, 10}, {13, 14, 14}}, .present = true}
 };
 scene.objects = {object, object, object};
 scene.objects.back().enabled = false;
 scene.objects.push_back({.name = contracts::AnnotationText::From("empty"), .shape = contracts::AnnotationShape::Mask});
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 check_mask_hits(editor);
 REQUIRE(editor.Edit({.value = AnnotationObjectEdit{1U}}).outcome == document::DocumentOutcome::Applied);
 check_mask_hits(editor);
 std::uint64_t interaction = 1;
 for (const auto tool : {contracts::AnnotationTool::MaskFill, contracts::AnnotationTool::MaskPaint, contracts::AnnotationTool::MaskErase, contracts::AnnotationTool::Select}) {
  const auto before = editor.ui().scene.objects;
  REQUIRE(editor.Edit({.value = AnnotationToolEdit{tool}}).outcome == document::DocumentOutcome::Applied);
  AnnotationPointer pointer{.interaction_id = interaction++, .sequence = 1U, .target = {.object = 1U}, .point = {12, 12}, .brush_radius = 2};
  apply_gesture(editor, pointer, tool == contracts::AnnotationTool::MaskFill ? pointer.point : contracts::AnnotationPoint{25, 25});
  const auto after = editor.ui().scene.objects;
  REQUIRE(after != before);
  REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::Select}}).outcome == document::DocumentOutcome::Applied);
  check_mask_hits(editor);
  REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
  CHECK(editor.ui().scene.objects == before);
  REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::Select}}).outcome == document::DocumentOutcome::Applied);
  check_mask_hits(editor);
  REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
  CHECK(editor.ui().scene.objects == after);
  REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::Select}}).outcome == document::DocumentOutcome::Applied);
  check_mask_hits(editor);
 }
}
TEST_CASE("Annotation private document owns pointer history and peer cancellation") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://annotation-test");
 REQUIRE(editor.Open(std::move(scene)).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::Box}}).outcome == document::DocumentOutcome::Applied);
 AnnotationPointer pointer{
  .phase = contracts::AnnotationPointerPhase::Begin,
  .interaction_id = 1U,
  .sequence = 1U,
  .point = {4.0F, 5.0F},
 };
 REQUIRE(editor.Pointer(pointer).outcome == document::DocumentOutcome::Applied);
 editor.PeerClosed();
 pointer.interaction_id = 2U;
 const auto pointer_revision = editor.ui().interaction_revision;
 const auto pointer_ui = editor.ui();
 REQUIRE(editor.Pointer(pointer).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().interaction_revision == pointer_revision);
 pointer.phase = contracts::AnnotationPointerPhase::Update;
 pointer.sequence = 2U;
 pointer.point = {12.0F, 14.0F};
 REQUIRE(editor.Pointer(pointer).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().interaction_revision == pointer_revision);
 CHECK(editor.ui() == pointer_ui);
 pointer.phase = contracts::AnnotationPointerPhase::End;
 pointer.sequence = 3U;
 pointer.point = {20.0F, 24.0F};
 REQUIRE(editor.Pointer(pointer).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().interaction_revision == pointer_revision + 1U);
 REQUIRE(editor.ui().scene.objects.size() == 1U);
 // CLEANUP-IGNORE: Pointer history and indexed-object history independently undo their own creation before different handle and redo assertions.
 REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.empty());
 REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.size() == 1U);
 auto reopened = editor.ui().scene;
 REQUIRE(editor.Open(std::move(reopened)).outcome == document::DocumentOutcome::Applied);
 CHECK_FALSE(editor.ui().tool_capabilities.empty());
 CHECK(editor.ui().valid());
}
TEST_CASE("Annotation private document enforces the canonical fixed text policy") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://annotation-text");
 REQUIRE(editor.Open(std::move(scene)).outcome == document::DocumentOutcome::Applied);
 const auto apply = [&editor](contracts::AnnotationText value) { return editor.Edit({.value = AnnotationCategoryEdit{std::move(value)}}).outcome; };
 CHECK(apply({}) == document::DocumentOutcome::Rejected);
 auto over_capacity = contracts::AnnotationText::From("x");
 over_capacity.size = static_cast<std::uint8_t>(over_capacity.bytes.size() + 1U);
 CHECK(apply(over_capacity) == document::DocumentOutcome::Rejected);
 auto control = contracts::AnnotationText{};
 control.bytes[0] = '\n';
 control.size = 1U;
 CHECK(apply(control) == document::DocumentOutcome::Rejected);
 auto nonzero_tail = contracts::AnnotationText::From("x");
 nonzero_tail.bytes[1] = 'y';
 CHECK(apply(nonzero_tail) == document::DocumentOutcome::Rejected);
 CHECK(apply(contracts::AnnotationText::From("category")) == document::DocumentOutcome::Applied);
}
TEST_CASE("Native annotation target identities survive index shifts and journal reversal") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://displayed-identities");
 contracts::AnnotationObject point{.name = contracts::AnnotationText::From("point"), .shape = contracts::AnnotationShape::Point, .point = {12.0F, 14.0F}};
 scene.objects = {point, point};
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 AnnotationRenderState displayed;
 editor.CaptureRender(displayed);
 REQUIRE(displayed.identities->size() == 2U);
 AnnotationPointer target{
  .phase = contracts::AnnotationPointerPhase::Update,
  .interaction_id = 1U,
  .sequence = 1U,
  .target = {.object = 1U, .element = 0U, .role = contracts::AnnotationHandleRole::Point},
  .identity = {.object = displayed.identities->at(1).object, .element = 1U},
  .point = {12.0F, 14.0F},
 };
 // CLEANUP-IGNORE: The same object-selection and deletion actions are deliberately repeated after redo to prove identity survives history reversal.
 REQUIRE(editor.Edit({.value = AnnotationObjectEdit{0U}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::Delete}}).outcome == document::DocumentOutcome::Applied);
 auto current_target = target;
 REQUIRE(editor.ResolveTarget(current_target));
 CHECK(current_target.target.object == 0U);
 auto begin = current_target;
 begin.phase = contracts::AnnotationPointerPhase::Begin;
 REQUIRE(editor.ResolveTarget(begin));
 CHECK(begin.identity == current_target.identity);
 // CLEANUP-IGNORE: Existing-target and preview-created identities exercise separate peer-close rollback paths and different subsequent resolution outcomes.
 REQUIRE(editor.Pointer(begin).outcome == document::DocumentOutcome::Applied);
 editor.PeerClosed();
 REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 current_target = target;
 REQUIRE(editor.ResolveTarget(current_target));
 CHECK(current_target.target.object == 1U);
 REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
 // CLEANUP-IGNORE: The same object-selection and deletion actions are deliberately repeated after redo to prove identity survives history reversal.
 REQUIRE(editor.Edit({.value = AnnotationObjectEdit{0U}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::Delete}}).outcome == document::DocumentOutcome::Applied);
 // CLEANUP-IGNORE: Undo is the operation under test for distinct object and spline identity histories, following independent failed-resolution assertions.
 CHECK_FALSE(editor.ResolveTarget(target));
 REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.ResolveTarget(target));
 CHECK(target.target.object == 0U);
 // Reusing a deleted index with a newly created object never reuses identity.
 REQUIRE(editor.Edit({.value = AnnotationSceneEdit{}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::Point}}).outcome == document::DocumentOutcome::Applied);
 AnnotationPointer create{.interaction_id = 2U, .sequence = 1U, .point = {20.0F, 20.0F}};
 apply_gesture(editor, create, {20.0F, 20.0F});
 CHECK_FALSE(editor.ResolveTarget(target));
 CHECK(displayed.scene->objects == scene.objects);
}
TEST_CASE("Native spline knot identities retain surviving elements across delete undo and redo") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://displayed-elements");
 contracts::AnnotationObject spline{.name = contracts::AnnotationText::From("spline"), .shape = contracts::AnnotationShape::Spline};
 spline.spline_knots = {{{12.0F, 12.0F}}, {{24.0F, 24.0F}}, {{36.0F, 36.0F}}};
 scene.objects = {spline};
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 AnnotationRenderState displayed;
 editor.CaptureRender(displayed);
 const auto& identity = displayed.identities->front();
 AnnotationPointer survivor{
  .phase = contracts::AnnotationPointerPhase::Update,
  .interaction_id = 1U,
  .sequence = 1U,
  .target = {.object = 0U, .element = 2U, .role = contracts::AnnotationHandleRole::SplineKnot},
  .identity = {.object = identity.object, .element = identity.elements[2]},
  .point = {36.0F, 36.0F},
 };
 auto removed = survivor;
 removed.target.element = 1U;
 removed.identity.element = identity.elements[1];
 REQUIRE(editor.Edit({.value = AnnotationObjectEdit{0U}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationSplineEdit{1U}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::SplineDeleteKnot}}).outcome == document::DocumentOutcome::Applied);
 // CLEANUP-IGNORE: The same surviving knot and removed-handle assertions intentionally bracket undo and redo of one deletion.
 REQUIRE(editor.ResolveTarget(survivor));
 CHECK(survivor.target.element == 1U);
 // CLEANUP-IGNORE: Undo is the operation under test for distinct object and spline identity histories, following independent failed-resolution assertions.
 CHECK_FALSE(editor.ResolveTarget(removed));
 REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.ResolveTarget(removed));
 CHECK(removed.target.element == 1U);
 REQUIRE(editor.ResolveTarget(survivor));
 CHECK(survivor.target.element == 2U);
 REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
 // CLEANUP-IGNORE: The same surviving knot and removed-handle assertions intentionally bracket undo and redo of one deletion.
 REQUIRE(editor.ResolveTarget(survivor));
 CHECK(survivor.target.element == 1U);
 CHECK_FALSE(editor.ResolveTarget(removed));
}
TEST_CASE("Creation preview identities become document identities at commit") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 REQUIRE(editor.Open(test_scene("direct://creation-preview")).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::Box}}).outcome == document::DocumentOutcome::Applied);
 AnnotationPointer create{.interaction_id = 1U, .sequence = 1U, .point = {4.0F, 5.0F}};
 REQUIRE(editor.Pointer(create).outcome == document::DocumentOutcome::Applied);
 create.phase = contracts::AnnotationPointerPhase::Update;
 ++create.sequence;
 create.point = {20.0F, 25.0F};
 REQUIRE(editor.Pointer(create).outcome == document::DocumentOutcome::Applied);
 AnnotationRenderState preview;
 editor.CaptureRender(preview);
 REQUIRE(preview.preview_identity != 0U);
 AnnotationPointer displayed{
  .phase = contracts::AnnotationPointerPhase::Update,
  .interaction_id = 2U,
  .sequence = 1U,
  .target = {.object = 0U},
  .identity = {.object = preview.preview_identity},
  .point = {10.0F, 12.0F},
 };
 CHECK_FALSE(editor.ResolveTarget(displayed));
 create.phase = contracts::AnnotationPointerPhase::End;
 ++create.sequence;
 REQUIRE(editor.Pointer(create).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.ResolveTarget(displayed));
 REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::Select}}).outcome == document::DocumentOutcome::Applied);
 auto begin = displayed;
 begin.phase = contracts::AnnotationPointerPhase::Begin;
 REQUIRE(editor.ResolveTarget(begin));
 CHECK(begin.identity.object == displayed.identity.object);
 // CLEANUP-IGNORE: Existing-target and preview-created identities exercise separate peer-close rollback paths and different subsequent resolution outcomes.
 REQUIRE(editor.Pointer(begin).outcome == document::DocumentOutcome::Applied);
 editor.PeerClosed();
 REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 CHECK_FALSE(editor.ResolveTarget(displayed));
 REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ResolveTarget(displayed));
 CHECK(preview.scene->objects.empty());
}
TEST_CASE("New indexed Annotation objects keep initial element identities through history") {
 namespace document = subsystems::annotation;
 for (const auto tool : {contracts::AnnotationTool::Spline, contracts::AnnotationTool::Skeleton}) {
  CAPTURE(tool);
  document::AnnotationDocument editor;
  REQUIRE(editor.Open(test_scene("direct://indexed-creation")).outcome == document::DocumentOutcome::Applied);
  REQUIRE(editor.Edit({.value = AnnotationToolEdit{tool}}).outcome == document::DocumentOutcome::Applied);
  AnnotationPointer create{.interaction_id = 1U, .sequence = 1U, .point = {12.0F, 14.0F}};
  REQUIRE(editor.Pointer(create).outcome == document::DocumentOutcome::Applied);
  AnnotationRenderState pending;
  editor.CaptureRender(pending);
  CHECK(pending.preview_identity == 0U);
  CHECK_FALSE(pending.preview_object);
  create.phase = contracts::AnnotationPointerPhase::End;
  ++create.sequence;
  REQUIRE(editor.Pointer(create).outcome == document::DocumentOutcome::Applied);
  AnnotationRenderState committed;
  editor.CaptureRender(committed);
  REQUIRE(committed.identities->size() == 1U);
  const auto identity = committed.identities->front();
  REQUIRE(identity.object != 0U);
  REQUIRE(identity.elements.size() == 1U);
  REQUIRE(identity.elements.front() != 0U);
  AnnotationPointer handle{
   .phase = contracts::AnnotationPointerPhase::Update,
   .interaction_id = 2U,
   .sequence = 1U,
   .target = {.object = 0U, .element = 0U, .role = tool == contracts::AnnotationTool::Spline ? contracts::AnnotationHandleRole::SplineKnot : contracts::AnnotationHandleRole::SkeletonNode},
   .identity = {.object = identity.object, .element = identity.elements.front()},
   .point = {12.0F, 14.0F},
  };
  REQUIRE(editor.ResolveTarget(handle));
  auto absent = handle;
  absent.identity.element = 0U;
  CHECK_FALSE(editor.ResolveTarget(absent));
  auto stale = handle;
  stale.identity.element = identity.object;
  // CLEANUP-IGNORE: Undo is the operation under test for distinct object and spline identity histories, following independent failed-resolution assertions.
  CHECK_FALSE(editor.ResolveTarget(stale));
  // CLEANUP-IGNORE: Pointer history and indexed-object history independently undo their own creation before different handle and redo assertions.
  REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
  CHECK(editor.ui().scene.objects.empty());
  CHECK_FALSE(editor.ResolveTarget(handle));
  REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
  REQUIRE(editor.ResolveTarget(handle));
  editor.CaptureRender(committed);
  REQUIRE(committed.identities->size() == 1U);
  CHECK(committed.identities->front() == identity);
  CHECK_FALSE(editor.ResolveTarget(stale));
 }
}
TEST_CASE("Visual document projection transforms every canonical spatial member with clipped crop coordinates") {
 auto source = std::make_shared<VisualDocument>();
 source->scene = test_scene("direct://all-geometry");
 contracts::AnnotationObject object{
  .name = contracts::AnnotationText::From("geometry"),
  .shape = contracts::AnnotationShape::Spline,
  .box = {{4.0F, 8.0F}, {60.0F, 64.0F}},
  .point = {20.0F, 24.0F},
  .mask_points = {{12.0F, 16.0F}, {56.0F, 60.0F}},
  .spline_knots = {{.point = {24.0F, 28.0F}, .in = {{4.0F, 8.0F}, true}, .out = {{60.0F, 64.0F}, true}}},
  .skeleton_nodes = {{.key = "node", .point = {32.0F, 36.0F}}},
 };
 source->scene.objects.push_back(object);
 REQUIRE(source->scene.valid());
 const auto scaled = scale_visual_document(source, {1U, 1U}, {4U, 4U});
 const auto& scaled_object = scaled->scene.objects.front();
 CHECK(scaled_object.mask_points.front() == contracts::AnnotationPoint{48.0F, 64.0F});
 CHECK(scaled_object.spline_knots.front().in.point == contracts::AnnotationPoint{16.0F, 32.0F});
 CHECK(scaled_object.spline_knots.front().out.point == contracts::AnnotationPoint{240.0F, 256.0F});
 CHECK(scaled_object.skeleton_nodes.front().point == contracts::AnnotationPoint{128.0F, 144.0F});
 const auto cropped = materialize_visual_document(*scaled, {256U, 256U}, {32U, 48U, 160U, 144U});
 REQUIRE(cropped.valid());
 CHECK(cropped.frame_width == 160U);
 CHECK(cropped.frame_height == 144U);
 const auto& projected = cropped.objects.front();
 CHECK(projected.box == contracts::AnnotationBox{{0.0F, 0.0F}, {160.0F, 144.0F}});
 CHECK(projected.point == contracts::AnnotationPoint{48.0F, 48.0F});
 CHECK(projected.mask_points == std::vector<contracts::AnnotationPoint>{{16.0F, 16.0F}, {160.0F, 144.0F}});
 CHECK(projected.spline_knots.front().point == contracts::AnnotationPoint{64.0F, 64.0F});
 CHECK(projected.spline_knots.front().in.point == contracts::AnnotationPoint{0.0F, 0.0F});
 CHECK(projected.spline_knots.front().out.point == contracts::AnnotationPoint{160.0F, 144.0F});
 CHECK(projected.skeleton_nodes.front().point == contracts::AnnotationPoint{96.0F, 96.0F});
 CHECK(source->scene.objects.front() == object);
}
TEST_CASE("Viewed masks import full catalogs and retain editable runs through history and atomic save") {
 namespace document = subsystems::annotation;
 auto source = std::make_shared<VisualDocument>();
 source->scene.document = contracts::WorkspaceResource::From("explore://mask", 1U);
 for (std::size_t index = 0U; index < 80U; ++index) source->scene.categories.push_back({.value = "class " + std::to_string(index)});
 source->scene.categories.back().value = "étiquette";
 source->scene.palette = mmltk::controller::annotation_class_palette(80U);
 source->scene.objects.push_back({
  .name = contracts::AnnotationText::From("striped mask"),
  .shape = contracts::AnnotationShape::Mask,
  .box = {{0.0F, 0.0F}, {64.0F, 64.0F}},
  .mask = {.present = true},
  .category = 79U,
 });
 source->mask_bounds = {{{0.125F, 0.0F, 0.875F, 1.0F}}};
 source->read_mask = [](std::size_t, VisualDocument::MaskScratch&) {
  return [](float x, float y) {
   const auto row = static_cast<unsigned>(y * 64.0F);
   return (row % 2U) == 0U && x >= 0.125F && x < 0.875F;
  };
 };
 const auto imported = materialize_visual_document(*source, {64U, 64U}, {});
 REQUIRE(imported.valid());
 REQUIRE(imported.objects.front().mask.runs.size() == 32U);
 REQUIRE(imported.categories.size() == 80U);
 CHECK(imported.objects.front().category == 79U);
 CHECK(imported.categories.back().value == "étiquette");
 CHECK(imported.palette == source->scene.palette);
 const auto scaled = scale_visual_document(source, {1U, 1U}, {4U, 4U});
 const auto cropped = materialize_visual_document(*scaled, {256U, 256U}, {32U, 32U, 192U, 192U});
 REQUIRE(cropped.valid());
 REQUIRE(cropped.objects.front().mask.runs.size() == 96U);
 CHECK(cropped.objects.front().mask.runs.front() == contracts::AnnotationMaskRun{0U, 0U, 191U});
 CHECK(cropped.palette == imported.palette);
 document::AnnotationDocument editor;
 REQUIRE(editor.Open(imported).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationObjectEdit{0}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationToolEdit{contracts::AnnotationTool::MaskErase}}).outcome == document::DocumentOutcome::Applied);
 AnnotationPointer pointer{
  .phase = contracts::AnnotationPointerPhase::Begin,
  .interaction_id = 1U,
  .sequence = 1U,
  .target = {.object = 0U},
  .point = {32.0F, 4.0F},
 };
 REQUIRE(editor.Pointer(pointer).outcome == document::DocumentOutcome::Applied);
 pointer.phase = contracts::AnnotationPointerPhase::End;
 pointer.sequence = 2U;
 REQUIRE(editor.Pointer(pointer).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.ui().scene.objects.front().mask != imported.objects.front().mask);
 CHECK(std::ranges::none_of(editor.ui().scene.objects.front().mask.runs, [](auto run) { return run.row == 4 && run.first <= 32 && run.last >= 32; }));
 const auto edited = editor.ui().scene;
 REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.front().mask == imported.objects.front().mask);
 REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects == edited.objects);
 CHECK(editor.ui().scene.categories == edited.categories);
 CHECK(editor.ui().scene.palette == edited.palette);
 CHECK(editor.ui().scene.document.revision > edited.document.revision);
 const auto saved_scene = editor.ui().scene;
 mmltk::testsupport::ScopedTempDir directory{"annotation-mask"};
 const auto path = directory.path() / "document.cbor";
 CHECK(save_and_read_scene(editor, path) == saved_scene);
 const auto saved_generation = editor.ui().save_generation;
 CHECK(saved_generation > 0U);
 for (std::uint64_t attempt = 1U; attempt <= 2U; ++attempt) {
  CHECK(editor.Save((directory.path() / "absent" / "document.cbor").string()).outcome == document::DocumentOutcome::Rejected);
  CHECK(editor.ui().save_generation == saved_generation + attempt);
  CHECK(editor.ui().save_status == contracts::AnnotationSaveStatus::Failed);
 }
 CHECK(editor.ui().scene == saved_scene);
}
TEST_CASE("Annotation import capacity failure leaves the open editable document unchanged") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 REQUIRE(editor.Open(test_scene("direct://kept")).outcome == document::DocumentOutcome::Applied);
 const auto kept = editor.ui();
 auto excessive = test_scene("direct://too-many");
 excessive.categories.resize(contracts::kAnnotationCategoryCapacity + 1U, mmltk::backend::data::catalog::ClassName{.value = "category"});
 CHECK(editor.Open(excessive).outcome != document::DocumentOutcome::Applied);
 CHECK(editor.ui() == kept);
 excessive = test_scene("direct://too-many-runs");
 excessive.objects.push_back(
  {.name = contracts::AnnotationText::From("mask"),
   .shape = contracts::AnnotationShape::Mask,
   .mask = {.runs = std::vector<contracts::AnnotationMaskRun>(contracts::kAnnotationMaskRunCapacity + 1U, {1U, 1U, 2U}), .present = true}});
 CHECK(editor.Open(std::move(excessive)).outcome != document::DocumentOutcome::Applied);
 CHECK(editor.ui() == kept);
 // Inject malformed current facts through the existing read-only observation
 // solely to verify mutation and persistence boundaries reject them unchanged.
 auto& malformed = const_cast<contracts::AnnotationUiState&>(editor.ui());
 malformed.editor.selected_object = 0U;
 const auto invalid = malformed;
 CHECK(editor.Edit({.value = AnnotationCategoryEdit{contracts::AnnotationText::From("refused")}}).outcome == document::DocumentOutcome::Rejected);
 mmltk::testsupport::ScopedTempDir directory{"annotation-invalid-current"};
 const auto destination = directory.path() / "invalid.cbor";
 CHECK(editor.Save(destination.string()).outcome == document::DocumentOutcome::Rejected);
 CHECK_FALSE(std::filesystem::exists(destination));
 CHECK(editor.ui() == invalid);
 malformed = kept;
 CHECK(editor.ui() == kept);
}
TEST_CASE("The native maximum object scene fits the bounded editable snapshot and persistence policy") {
 auto scene = test_scene("direct://maximum-scene");
 scene.objects.resize(contracts::kAnnotationObjectCapacity, {.name = contracts::AnnotationText::From("box"), .box = {{1.0F, 1.0F}, {63.0F, 63.0F}}});
 subsystems::annotation::AnnotationDocument editor;
 REQUIRE(editor.Open(std::move(scene)).outcome == subsystems::annotation::DocumentOutcome::Applied);
 std::vector<std::byte> encoded;
 REQUIRE(contracts::encode_annotation_persistence(editor.ui(), encoded));
 CHECK(encoded.size() <= contracts::kAnnotationUiStateByteBudget);
}
}  // namespace
}  // namespace mmltk::controller
TEST_CASE("Annotation valid repeated edits do not consume history and editing outlives the journal") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 c::contracts::AnnotationSceneContent scene{
  .document = c::contracts::WorkspaceResource::From("test://history", 1U),
  .categories = {{.value = "vehicle"}},
  .objects = {{.name = c::contracts::AnnotationText::From("box")}},
  .frame_width = 64,
  .frame_height = 64,
  .frame_ready = true
 };
 // CLEANUP-IGNORE: Open and object selection are explicit editor actions before independent history-idempotency and mask-cleanup operations.
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0}}).outcome == d::DocumentOutcome::Applied);
 const auto revision = editor.ui().document_revision;
 CHECK(editor.Edit({.value = c::AnnotationObjectEdit{0}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().document_revision == revision);
 for (unsigned index = 0; index < 80; ++index) REQUIRE(editor.Edit({.value = c::AnnotationSelectedObjectEdit{0, index % 2 != 0}}).outcome == d::DocumentOutcome::Applied);
 for (unsigned index = 0; index < 32; ++index) REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK_FALSE(editor.ui().can_undo);
 const auto exhausted = editor.ui();
 CHECK(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui() == exhausted);
 for (unsigned index = 0; index < 32; ++index) REQUIRE(editor.Edit({.value = c::AnnotationRedoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK_FALSE(editor.ui().can_redo);
 CHECK(editor.ui().scene.objects.front().enabled);
}
TEST_CASE("Annotation journal moves retain complete payloads and restore stored facts after live editor changes") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 namespace domain = c::contracts;
 d::AnnotationDocument editor;
 auto scene = c::test_scene("test://journal-owned-payloads");
 scene.objects = {
  {.name = domain::AnnotationText::From("attached mask"), .box = {{2, 2}, {24, 24}}, .mask = {.present = true}}, {.name = domain::AnnotationText::From("second"), .box = {{30, 30}, {50, 50}}}
 };
 for (std::uint16_t row = 0; row != 64U; ++row)
  for (std::uint16_t x = 0; x != 64U; x += 2U) scene.objects[0].mask.runs.push_back({row, x, x});
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 SECTION("Aggregate attached-mask capacity refuses duplication without consuming history") {
  scene.objects[0].mask.runs.resize(domain::kAnnotationMaskRunCapacity, {1U, 1U, 1U});
  REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
  REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0U}}).outcome == d::DocumentOutcome::Applied);
  const auto before = editor.ui();
  CHECK(editor.Edit({.value = c::AnnotationSidebarEdit{domain::AnnotationSidebarCommand::Duplicate}}).outcome == d::DocumentOutcome::Capacity);
  CHECK(editor.ui() == before);
  return;
 }
 SECTION("All admitted payload variants retain full history") {
  struct Expected {
   domain::AnnotationSceneContent scene;
   domain::AnnotationEditorFacts editor;
   std::vector<d::AnnotationObjectIdentity> identities;
  };
  const auto capture = [&] {
   c::AnnotationRenderState description;
   editor.CaptureRender(description);
   return Expected{editor.ui().scene, editor.ui().editor, *description.identities};
  };
  std::vector<std::pair<Expected, Expected>> history;
  const auto edit = [&](c::AnnotationEdit operation) {
   const auto before = capture();
   REQUIRE(editor.Edit(operation).outcome == d::DocumentOutcome::Applied);
   REQUIRE(editor.ui().document_revision == before.scene.document.revision + 1U);
   history.emplace_back(before, capture());
  };
  REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0U}}).outcome == d::DocumentOutcome::Applied);
  edit({.value = c::AnnotationSelectedObjectEdit{0U, false}});
  edit({.value = c::AnnotationCategoryEdit{domain::AnnotationText::From("added")}});
  REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{1U}}).outcome == d::DocumentOutcome::Applied);
  edit({.value = c::AnnotationSidebarEdit{domain::AnnotationSidebarCommand::RedrawBox}});
  edit({.value = c::AnnotationSidebarEdit{domain::AnnotationSidebarCommand::Duplicate}});
  edit({.value = c::AnnotationSidebarEdit{domain::AnnotationSidebarCommand::Delete}});
  edit({.value = c::AnnotationSceneEdit{}});
  const auto cleared = editor.ui();
  for (auto action : {domain::AnnotationSetupAction::PreviousFrame, domain::AnnotationSetupAction::NextFrame, domain::AnnotationSetupAction::ReloadFrame}) {
   CHECK(editor.Edit({.value = c::AnnotationSetupEdit{action}}).outcome == d::DocumentOutcome::Rejected);
   CHECK(editor.ui() == cleared);
  }
  const auto compare = [&](Expected expected) {
   expected.scene.document.revision = editor.ui().scene.document.revision;
   CHECK(editor.ui().scene == expected.scene);
   CHECK(editor.ui().editor == expected.editor);
   CHECK(capture().identities == expected.identities);
  };
  const auto change_live_facts = [&] {
   REQUIRE(editor.Edit({.value = c::AnnotationHoldEdit{!editor.ui().editor.hold_save}}).outcome == d::DocumentOutcome::Applied);
   REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{domain::AnnotationTool::Point}}).outcome == d::DocumentOutcome::Applied);
   if (!editor.ui().scene.objects.empty()) REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0U}}).outcome == d::DocumentOutcome::Applied);
  };
  for (auto entry = history.rbegin(); entry != history.rend(); ++entry) {
   change_live_facts();
   REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
   compare(entry->first);
  }
  CHECK_FALSE(editor.ui().can_undo);
  for (const auto& entry : history) {
   change_live_facts();
   REQUIRE(editor.Edit({.value = c::AnnotationRedoEdit{}}).outcome == d::DocumentOutcome::Applied);
   compare(entry.second);
  }
  CHECK_FALSE(editor.ui().can_redo);
  const auto exhausted = editor.ui();
  CHECK(editor.Edit({.value = c::AnnotationRedoEdit{}}).outcome == d::DocumentOutcome::Applied);
  CHECK(editor.ui() == exhausted);
  REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
  compare(history.back().first);
  const auto saved = editor.ui().scene;
  mmltk::testsupport::ScopedTempDir directory{"annotation-journal"};
  const auto path = directory.path() / "document.cbor";
  CHECK(c::save_and_read_scene(editor, path) == saved);
  REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0U}}).outcome == d::DocumentOutcome::Applied);
  REQUIRE(editor.Edit({.value = c::AnnotationSelectedObjectEdit{0U, true}}).outcome == d::DocumentOutcome::Applied);
  CHECK_FALSE(editor.ui().can_redo);
 }
}
TEST_CASE("Annotation brush follows every segment as one cancelable transaction") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 c::contracts::AnnotationSceneContent scene{
  .document = c::contracts::WorkspaceResource::From("test://brush", 1U), .categories = {{.value = "vehicle"}}, .frame_width = 64, .frame_height = 64, .frame_ready = true
 };
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{c::contracts::AnnotationTool::MaskPaint}}).outcome == d::DocumentOutcome::Applied);
 c::AnnotationPointer pointer{.interaction_id = 1, .sequence = 1, .point = {10, 10}, .brush_radius = 2};
 REQUIRE(editor.Pointer(pointer).outcome == d::DocumentOutcome::Applied);
 pointer.phase = c::contracts::AnnotationPointerPhase::Update;
 pointer.sequence = 2;
 pointer.point = {30, 10};
 REQUIRE(editor.Pointer(pointer).outcome == d::DocumentOutcome::Applied);
 pointer.phase = c::contracts::AnnotationPointerPhase::End;
 pointer.sequence = 3;
 pointer.point = {30, 30};
 REQUIRE(editor.Pointer(pointer).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.ui().scene.objects.size() == 1);
 const auto painted = editor.ui().scene.objects.front();
 CHECK(painted.shape == c::contracts::AnnotationShape::Mask);
 CHECK(std::ranges::any_of(painted.mask.runs, [](auto run) { return run.row == 10 && run.first <= 20 && run.last >= 20; }));
 // CLEANUP-IGNORE: Brush transactions and shape creation independently undo their own content before different identity and redo checks.
 REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.empty());
 // CLEANUP-IGNORE: Different edit transactions independently require redo to restore their own exact painted or transformed object.
 REQUIRE(editor.Edit({.value = c::AnnotationRedoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.front() == painted);
 pointer = {.interaction_id = 2, .sequence = 1, .target = {.object = 0}, .point = {50, 50}, .brush_radius = 2};
 c::apply_gesture(editor, pointer, pointer.point, c::contracts::AnnotationPointerPhase::Cancel);
 CHECK(editor.ui().scene.objects.front() == painted);
}
TEST_CASE("Annotation render descriptions retain exact previews independently of document reduction") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 for (const auto tool : {c::contracts::AnnotationTool::Box, c::contracts::AnnotationTool::MaskPaint}) {
  d::AnnotationDocument editor;
  c::contracts::AnnotationSceneContent scene{
   .document = c::contracts::WorkspaceResource::From("test://immutable-render", 1U), .categories = {{.value = "object"}}, .frame_width = 64U, .frame_height = 64U, .frame_ready = true
  };
  REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
  REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{tool}}).render_changed);
  CHECK_FALSE(editor.Edit({.value = c::AnnotationToolEdit{tool}}).render_changed);
  const auto committed = editor.ui().document_revision;
  c::AnnotationPointer pointer{.interaction_id = 1U, .sequence = 1U, .point = {4, 5}, .brush_radius = 2U};
  REQUIRE(editor.Pointer(pointer).render_changed);
  c::AnnotationRenderState held;
  editor.CaptureRender(held);
  REQUIRE(held.preview_object == 0U);
  const auto captured = held.ObjectAt(0U);
  pointer.phase = c::contracts::AnnotationPointerPhase::Update;
  ++pointer.sequence;
  CHECK_FALSE(editor.Pointer(pointer).render_changed);
  pointer.point = {20, 25};
  ++pointer.sequence;
  REQUIRE(editor.Pointer(pointer).render_changed);
  CHECK(editor.ui().document_revision == committed);
  CHECK(held.ObjectAt(0U) == captured);
  c::AnnotationRenderState latest;
  editor.CaptureRender(latest);
  CHECK(latest.scene == held.scene);
  CHECK(latest.ObjectAt(0U) != captured);
  pointer.phase = c::contracts::AnnotationPointerPhase::Cancel;
  ++pointer.sequence;
  REQUIRE(editor.Pointer(pointer).render_changed);
  CHECK(editor.ui().scene.objects.empty());
  editor.CaptureRender(latest);
  CHECK_FALSE(latest.preview_object);
  CHECK(latest.ObjectCount() == 0U);
  CHECK(held.ObjectAt(0U) == captured);
  CHECK(latest.scene == held.scene);
  ++pointer.sequence;
  const auto rejected = editor.Pointer(pointer);
  CHECK(rejected.outcome == d::DocumentOutcome::Rejected);
  CHECK_FALSE(rejected.render_changed);
 }
}
TEST_CASE("Annotation large committed scenes reuse bounded immutable storage across preview and source handoffs") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 auto scene = c::test_scene("test://retained-large");
 scene.objects.resize(c::contracts::kAnnotationObjectCapacity - 1U,
  {.name = c::contracts::AnnotationText::From("mask"), .shape = c::contracts::AnnotationShape::Mask, .box = {{1, 1}, {8, 8}}, .mask = {.runs = {{1, 1, 7}, {3, 1, 7}, {5, 1, 7}}, .present = true}});
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{c::contracts::AnnotationTool::Box}}).render_changed);
 c::AnnotationRenderState held, pending, scratch;
 editor.CaptureRender(held);
 const auto* original = held.scene.get();
 const auto original_revision = held.scene_revision;
 const auto* runs = held.scene->objects.front().mask.runs.data();
 c::AnnotationPointer pointer{.interaction_id = 1U, .sequence = 1U, .point = {4, 5}};
 REQUIRE(editor.Pointer(pointer).render_changed);
 editor.CaptureRender(pending);
 const auto first_preview = pending.preview;
 pointer.phase = c::contracts::AnnotationPointerPhase::Update;
 for (unsigned index = 0; index < 64U; ++index) {
  ++pointer.sequence;
  pointer.point = {10.0F + static_cast<float>(index % 16U), 30.0F};
  REQUIRE(editor.Pointer(pointer).render_changed);
  editor.CaptureRender(scratch);
  CHECK(scratch.scene.get() == original);
  CHECK(scratch.scene->objects.front().mask.runs.data() == runs);
  CHECK(scratch.scene_revision == original_revision);
  CHECK(pending.preview == first_preview);
  CHECK(scratch.preview.box.second == pointer.point);
 }
 // A committed edit cancels the live preview while both prior descriptions
 // retain their exact old scene and independently captured preview.
 REQUIRE(editor.Edit({.value = c::AnnotationClassEdit{0U}}).render_changed);
 editor.CaptureRender(scratch);
 CHECK_FALSE(scratch.preview_object);
 CHECK(scratch.scene == held.scene);
 REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0U}}).render_changed);
 editor.CaptureRender(scratch);
 CHECK(scratch.scene == held.scene);
 CHECK(scratch.identities == held.identities);
 CHECK(scratch.scene_revision != held.scene_revision);
 CHECK(scratch.editor.selected_object == 0U);
 CHECK_FALSE(held.editor.selected_object);
 std::array<const c::contracts::AnnotationSceneContent*, 4U> storage{original};
 std::size_t used = 1U;
 for (unsigned index = 0; index < 32U; ++index) {
  REQUIRE(editor.Edit({.value = c::AnnotationSelectedObjectEdit{0U, index % 2U != 0U}}).render_changed);
  editor.CaptureRender(scratch);
  const auto* address = scratch.scene.get();
  if (std::ranges::find(storage, address) == storage.end()) {
   CHECK(index < 4U);
   REQUIRE(used < storage.size());
   storage[used++] = address;
  }
  CHECK(held.scene->objects.front().enabled);
  CHECK(pending.preview == first_preview);
 }
 CHECK(used <= 4U);
 auto replacement = c::test_scene("test://replacement");
 replacement.frame_width = 32U;
 REQUIRE(editor.Open(std::move(replacement)).outcome == d::DocumentOutcome::Applied);
 editor.CaptureRender(scratch);
 CHECK(scratch.scene->frame_width == 32U);
 CHECK(scratch.ObjectCount() == 0U);
 CHECK(held.scene->frame_width == 64U);
 CHECK(held.ObjectCount() == scene.objects.size());
 CHECK(pending.preview == first_preview);
}
TEST_CASE("Annotation five immutable backings admit editor facts while document custody is exhausted") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 auto scene = c::test_scene("test://four-backings");
 scene.objects.push_back({.name = c::contracts::AnnotationText::From("box"), .box = {{4, 4}, {20, 20}}});
 // CLEANUP-IGNORE: Distinct annotation scenes are opened and selected before different custody and mask-cleanup mutations.
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0U}}).outcome == d::DocumentOutcome::Applied);
 std::array<c::AnnotationRenderState, 5U> held;
 editor.CaptureRender(held[0]);
 for (std::size_t index = 1U; index != held.size(); ++index) {
  REQUIRE(editor.Edit({.value = c::AnnotationSelectedObjectEdit{0U, index % 2U == 0U}}).outcome == d::DocumentOutcome::Applied);
  editor.CaptureRender(held[index]);
 }
 REQUIRE(editor.Edit({.value = c::AnnotationHoldEdit{true}}).outcome == d::DocumentOutcome::Applied);
 c::AnnotationRenderState scratch;
 editor.CaptureRender(scratch);
 CHECK(scratch.scene == held.back().scene);
 CHECK(scratch.editor.hold_save);
 CHECK_FALSE(held.back().editor.hold_save);
 REQUIRE(editor.Edit({.value = c::AnnotationSelectedObjectEdit{0U, false}}).outcome == d::DocumentOutcome::Applied);
 CHECK_THROWS_AS(editor.CaptureRender(scratch), std::logic_error);
 const auto reusable = held[0].scene.get();
 held[0].scene.reset();
 held[0].identities.reset();
 editor.CaptureRender(scratch);
 CHECK(scratch.scene.get() == reusable);
 CHECK_FALSE(scratch.scene->objects[0].enabled);
 CHECK_FALSE(held[1].scene->objects[0].enabled);
 CHECK(held[2].scene->objects[0].enabled);
 CHECK_FALSE(held[3].scene->objects[0].enabled);
 CHECK(held[4].scene->objects[0].enabled);
}
TEST_CASE("Annotation source replacement invalidates retained content even when scene revisions coincide") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 REQUIRE(editor.Open(c::test_scene("test://original")).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{c::contracts::AnnotationTool::Box}}).render_changed);
 c::AnnotationRenderState held, replacement;
 editor.CaptureRender(held);
 REQUIRE(editor.Open(c::test_scene("test://replacement")).outcome == d::DocumentOutcome::Applied);
 editor.CaptureRender(replacement);
 REQUIRE(replacement.scene_revision == held.scene_revision);
 CHECK(replacement.scene != held.scene);
 CHECK(replacement.scene->document != held.scene->document);
 CHECK(held.editor.tool == c::contracts::AnnotationTool::Box);
 CHECK(replacement.editor.tool == c::contracts::AnnotationTool::Select);
}
TEST_CASE("Annotation changing mask previews reuse their private high-water storage and survive committed edits") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 REQUIRE(editor.Open(c::test_scene("test://retained-mask")).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{c::contracts::AnnotationTool::MaskPaint}}).render_changed);
 c::AnnotationPointer pointer{.interaction_id = 1U, .sequence = 1U, .point = {10, 10}, .brush_radius = 2U};
 REQUIRE(editor.Pointer(pointer).render_changed);
 c::AnnotationRenderState held, latest;
 editor.CaptureRender(held);
 const auto initial = held.ObjectAt(0U);
 pointer.phase = c::contracts::AnnotationPointerPhase::Update;
 pointer.point = {30, 10};
 ++pointer.sequence;
 REQUIRE(editor.Pointer(pointer).render_changed);
 editor.CaptureRender(latest);
 const auto* buffer = latest.ObjectAt(0U).mask.runs.data();
 const auto capacity = latest.ObjectAt(0U).mask.runs.capacity();
 pointer.point = {20, 10};
 ++pointer.sequence;
 REQUIRE(editor.Pointer(pointer).render_changed);
 editor.CaptureRender(latest);
 CHECK(latest.ObjectAt(0U).mask.runs.data() == buffer);
 CHECK(latest.ObjectAt(0U).mask.runs.capacity() == capacity);
 CHECK(held.ObjectAt(0U) == initial);
 CHECK(latest.scene == held.scene);
 pointer.point = {30, 30};
 pointer.brush_radius = 3U;
 ++pointer.sequence;
 REQUIRE(editor.Pointer(pointer).render_changed);
 editor.CaptureRender(latest);
 const auto completed_preview = latest.ObjectAt(0U);
 pointer.phase = c::contracts::AnnotationPointerPhase::End;
 ++pointer.sequence;
 REQUIRE(editor.Pointer(pointer).render_changed);
 CHECK(editor.ui().scene.objects.front().mask == completed_preview.mask);
 CHECK(held.ObjectAt(0U) == initial);
 CHECK(held.scene->objects.empty());
 editor.CaptureRender(latest);
 CHECK_FALSE(latest.preview_object);
 CHECK(latest.scene != held.scene);
 CHECK(latest.ObjectAt(0U).mask == completed_preview.mask);
 REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).render_changed);
 CHECK(latest.ObjectAt(0U).mask == completed_preview.mask);
 REQUIRE(editor.Edit({.value = c::AnnotationRedoEdit{}}).render_changed);
 CHECK(editor.ui().scene.objects.front().mask == completed_preview.mask);
}
TEST_CASE("Annotation creates each supported shape in the selected native class") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 for (auto tool :
  {c::contracts::AnnotationTool::Box, c::contracts::AnnotationTool::Point, c::contracts::AnnotationTool::Spline, c::contracts::AnnotationTool::Skeleton, c::contracts::AnnotationTool::MaskPaint}) {
  d::AnnotationDocument editor;
  c::contracts::AnnotationSceneContent scene{
   .document = c::contracts::WorkspaceResource::From("test://create", 1U),
   .categories = {{.value = "first"}, {.value = "second"}},
   .palette = {{0, 1, 1}, {200, 0.5F, 0.8F}},
   .frame_width = 64,
   .frame_height = 64,
   .frame_ready = true
  };
  REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
  CHECK(editor.ui().scene.palette == scene.palette);
  CHECK(editor.ui().editor.selected_category == 0);
  REQUIRE(editor.Edit({.value = c::AnnotationClassEdit{1}}).outcome == d::DocumentOutcome::Applied);
  REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{tool}}).outcome == d::DocumentOutcome::Applied);
  c::AnnotationPointer pointer{.interaction_id = 1, .sequence = 1, .point = {10, 10}};
  c::apply_gesture(editor, pointer, {20, 20});
  REQUIRE(editor.ui().scene.objects.size() == 1);
  CHECK(editor.ui().scene.objects.front().category == 1);
  CHECK(editor.ui().scene.valid());
  // CLEANUP-IGNORE: Brush transactions and shape creation independently undo their own content before different identity and redo checks.
  REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
  CHECK(editor.ui().scene.objects.empty());
 }
}
TEST_CASE("Annotation mask fill and cleanup modify support and preserve tight pixel-edge bounds") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 c::contracts::AnnotationObject object{
  .name = c::contracts::AnnotationText::From("ring"),
  .shape = c::contracts::AnnotationShape::Mask,
  .box = {{10, 10}, {15, 15}},
  .mask = {.runs = {{10, 10, 14}, {11, 10, 10}, {11, 14, 14}, {12, 10, 10}, {12, 14, 14}, {13, 10, 10}, {13, 14, 14}, {14, 10, 14}, {40, 40, 40}}, .present = true}
 };
 c::contracts::AnnotationSceneContent scene{
  .document = c::contracts::WorkspaceResource::From("test://cleanup", 1U), .categories = {{.value = "mask"}}, .objects = {object}, .frame_width = 64, .frame_height = 64, .frame_ready = true
 };
 // CLEANUP-IGNORE: Open and object selection are explicit editor actions before independent history-idempotency and mask-cleanup operations.
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0}}).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationMaskCleanupEdit{c::contracts::AnnotationMaskCleanup::LargestComponent, 1}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.front().box == c::contracts::AnnotationBox{{10, 10}, {15, 15}});
 REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{c::contracts::AnnotationTool::MaskFill}}).outcome == d::DocumentOutcome::Applied);
 c::AnnotationPointer pointer{.interaction_id = 1, .sequence = 1, .target = {.object = 0}, .point = {12, 12}};
 c::apply_gesture(editor, pointer, pointer.point);
 CHECK(editor.ui().scene.objects.front().mask.runs.size() == 5);
 const auto filled_runs = editor.ui().scene.objects.front().mask.runs;
 REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationMaskCleanupEdit{c::contracts::AnnotationMaskCleanup::FillHoles, 1}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.front().mask.runs == filled_runs);
 for (auto operation :
  {c::contracts::AnnotationMaskCleanup::Dilate, c::contracts::AnnotationMaskCleanup::Erode, c::contracts::AnnotationMaskCleanup::Open, c::contracts::AnnotationMaskCleanup::Close,
   c::contracts::AnnotationMaskCleanup::FillHoles}) {
  CAPTURE(operation);
  REQUIRE(editor.Edit({.value = c::AnnotationMaskCleanupEdit{operation, 1}}).outcome == d::DocumentOutcome::Applied);
  CHECK(editor.ui().scene.valid());
  const bool expanded = operation == c::contracts::AnnotationMaskCleanup::Dilate;
  const auto first = static_cast<std::uint16_t>(expanded ? 9 : 10);
  const auto last = static_cast<std::uint16_t>(expanded ? 15 : 14);
  const auto& mask = editor.ui().scene.objects.front().mask;
  REQUIRE(mask.runs.size() == static_cast<std::size_t>(last - first + 1U));
  for (std::size_t row = 0U; row < mask.runs.size(); ++row) {
   CAPTURE(row);
   // The radius-one disk adds axial pixels; opening retains rounded corners.
   const bool inset = operation != c::contracts::AnnotationMaskCleanup::Erode && (row == 0U || row + 1U == mask.runs.size());
   CHECK(mask.runs[row].row == first + row);
   CHECK(mask.runs[row].first == first + static_cast<unsigned>(inset));
   CHECK(mask.runs[row].last == last - static_cast<unsigned>(inset));
  }
 }
}
namespace {
using MaskPixels = std::vector<std::uint8_t>;
MaskPixels scalar_disk(const MaskPixels& source, int width, int height, int radius, bool erode) {
 MaskPixels result(source.size());
 for (int y = 0; y < height; ++y) {
  for (int x = 0; x < width; ++x) {
   bool value = erode;
   for (int dy = -radius; dy <= radius && value == erode; ++dy) {
    for (int dx = -radius; dx <= radius; ++dx) {
     if (dx * dx + dy * dy > radius * radius) continue;
     const int sx = x + dx, sy = y + dy;
     const bool present = sx >= 0 && sx < width && sy >= 0 && sy < height && source[static_cast<std::size_t>(sy * width + sx)] != 0;
     if (present != erode) {
      value = present;
      break;
     }
    }
   }
   result[static_cast<std::size_t>(y * width + x)] = static_cast<std::uint8_t>(value);
  }
 }
 return result;
}
std::vector<mmltk::controller::contracts::AnnotationMaskRun> pixel_runs(const MaskPixels& pixels, int width, int height) {
 std::vector<mmltk::controller::contracts::AnnotationMaskRun> runs;
 for (int y = 0; y < height; ++y) {
  for (int x = 0; x < width; ++x) {
   if (!pixels[static_cast<std::size_t>(y * width + x)]) continue;
   const int first = x;
   while (x + 1 < width && pixels[static_cast<std::size_t>(y * width + x + 1)]) ++x;
   runs.push_back({static_cast<std::uint16_t>(y), static_cast<std::uint16_t>(first), static_cast<std::uint16_t>(x)});
  }
 }
 return runs;
}
}  // namespace
namespace mmltk::controller {
TEST_CASE("Persisted boolean skeleton nodes have an explicit three-state admission conversion", "[annotation][persistence][keypoints]") {
 namespace serial = mmltk::frameworks::serialization;
 namespace wire = serial::wire;
 auto scene = test_scene("direct://old-skeleton");
 scene.objects.push_back(
  {.name = contracts::AnnotationText::From("person"),
   .shape = contracts::AnnotationShape::Skeleton,
   .skeleton_nodes = {{"left shoulder", {8, 10}, mmltk::backend::data::catalog::KeypointVisibility::Visible}, {"右肩", {12, 10}, mmltk::backend::data::catalog::KeypointVisibility::Unannotated}},
   .skeleton_edges = {{0, 1}}});
 subsystems::annotation::AnnotationDocument editor;
 REQUIRE(editor.Open(scene).outcome == subsystems::annotation::DocumentOutcome::Applied);
 auto legacy = serial::reflected_value(editor.ui());
 REQUIRE(legacy);
 const auto member = [](wire::Value& value, std::string_view name) -> wire::Value& {
  auto& fields = std::get<wire::Value::Object>(value.storage);
  const auto found = std::ranges::find(fields, name, &wire::Value::Object::value_type::first);
  REQUIRE(found != fields.end());
  return found->second;
 };
 auto& old_scene = member(*legacy, "scene");
 std::erase_if(std::get<wire::Value::Object>(old_scene.storage), [](const auto& field) { return field.first == "keypoint_schemas"; });
 auto& object = std::get<wire::Value::Array>(member(old_scene, "objects").storage).front();
 auto& nodes = std::get<wire::Value::Array>(member(object, "skeleton_nodes").storage);
 for (std::size_t index = 0; index < nodes.size(); ++index)
  for (auto& [name, value] : std::get<wire::Value::Object>(nodes[index].storage))
   if (name == "visibility") {
    name = "visible";
    value = wire::Value{index == 0};
   }
 const wire::Limits limits{.max_bytes = contracts::kAnnotationUiStateByteBudget, .max_items = contracts::kAnnotationUiStateByteBudget};
 std::vector<std::byte> bytes;
 REQUIRE(wire::encode(*legacy, bytes, limits));
 const auto decoded = contracts::decode_annotation_persistence(bytes);
 REQUIRE(decoded);
 CHECK(decoded->scene == editor.ui().scene);
 CHECK(decoded->scene.objects[0].skeleton_nodes[0].visibility == mmltk::backend::data::catalog::KeypointVisibility::Visible);
 CHECK(decoded->scene.objects[0].skeleton_nodes[1].visibility == mmltk::backend::data::catalog::KeypointVisibility::Unannotated);
 auto current_visibility = serial::reflected_value(mmltk::backend::data::catalog::KeypointVisibility::Occluded);
 REQUIRE(current_visibility);
 std::get<wire::Value::Object>(nodes.front().storage).emplace_back("visibility", std::move(*current_visibility));
 REQUIRE(wire::encode(*legacy, bytes, limits));
 CHECK_FALSE(contracts::decode_annotation_persistence(bytes));
}
TEST_CASE("Class skeleton documents admit COCO and catalog limits through editing and paired reload", "[annotation][keypoints]") {
 namespace catalog = mmltk::backend::data::catalog;
 namespace document = subsystems::annotation;
 for (const bool maximum : {false, true}) {
  auto schema = catalog::coco_person_keypoint_schema();
  if (maximum) {
   schema = {};
   for (std::size_t index = 0; index < catalog::kKeypointsPerClassCapacity; ++index) {
    schema.names.push_back("joint-" + std::to_string(index) + std::string(240, 'x'));
    schema.horizontal_flip.push_back(static_cast<catalog::JointIndex>(index));
    schema.oks_sigmas.push_back(.1);
   }
   for (std::size_t distance = 1; schema.skeleton.size() < catalog::kSkeletonEdgeCapacity; ++distance)
    for (std::size_t index = 0; index + distance < schema.names.size() && schema.skeleton.size() < catalog::kSkeletonEdgeCapacity; ++index)
     schema.skeleton.push_back({static_cast<catalog::JointIndex>(index), static_cast<catalog::JointIndex>(index + distance)});
  }
  catalog::validate_keypoint_schema(schema);
  auto scene = test_scene("direct://schema-roundtrip");
  scene.keypoint_schemas = {schema};
  contracts::AnnotationObject object{.name = contracts::AnnotationText::From("person"), .shape = contracts::AnnotationShape::Skeleton};
  for (std::size_t joint = 0; joint < schema.names.size(); ++joint) object.skeleton_nodes.push_back({schema.names[joint], {10, 12}, static_cast<catalog::KeypointVisibility>(joint % 3)});
  for (const auto& edge : schema.skeleton) object.skeleton_edges.push_back({edge.first, edge.second});
  scene.objects.push_back(std::move(object));
  REQUIRE(scene.valid());
  document::AnnotationDocument editor;
  REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
  const auto apply = [&](auto value) { REQUIRE(editor.Edit({std::move(value)}).outcome == document::DocumentOutcome::Applied); };
  apply(AnnotationObjectEdit{0});
  apply(AnnotationSkeletonEdit{static_cast<std::uint16_t>(schema.names.size() - 1)});
  const auto before = editor.ui().scene;
  apply(AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::SkeletonShow});
  CHECK(editor.ui().scene.objects[0].skeleton_nodes.back().visibility == catalog::KeypointVisibility::Visible);
  apply(AnnotationUndoEdit{});
  auto restored = before;
  restored.document.revision = editor.ui().scene.document.revision;
  CHECK(editor.ui().scene == restored);
  apply(AnnotationRedoEdit{});
  const auto edge = schema.skeleton.front();
  apply(AnnotationSkeletonConnectionEdit{edge.first, edge.second, false});
  CHECK(editor.ui().scene.objects[0].skeleton_edges.size() == schema.skeleton.size() - 1);
  apply(AnnotationUndoEdit{});
  CHECK(editor.ui().scene.objects[0].skeleton_edges.size() == schema.skeleton.size());
  AnnotationRenderState displayed;
  editor.CaptureRender(displayed);
  const auto identity = displayed.identities->at(0);
  const auto joint = static_cast<std::uint16_t>(schema.names.size() - 1);
  AnnotationPointer move{
   .phase = contracts::AnnotationPointerPhase::Begin,
   .interaction_id = 1,
   .sequence = 1,
   .target = {.object = 0, .element = joint, .role = contracts::AnnotationHandleRole::SkeletonNode},
   .identity = {.object = identity.object, .element = identity.elements[joint]},
   .point = {10, 12}
  };
  apply_gesture(editor, move, {22, 24});
  CHECK(editor.ui().scene.objects[0].skeleton_nodes.back().point == contracts::AnnotationPoint{22, 24});
  apply(AnnotationUndoEdit{});
  CHECK(editor.ui().scene.objects[0].skeleton_nodes.back().point == contracts::AnnotationPoint{10, 12});
  apply(AnnotationRedoEdit{});
  editor.CaptureRender(displayed);
  CHECK(displayed.identities->at(0) == identity);
  mmltk::testsupport::ScopedTempDir root{"annotation-keypoints"};
  const auto path = root.path() / "pose.cbor";
  auto loaded = save_and_reload(editor, scene, path);
  CHECK(loaded.scene == editor.ui().scene);
  CHECK(loaded.scene.keypoint_schemas[0] == schema);
  auto edited_source = editor.ui().scene;
  ++edited_source.document.revision;
  CHECK(document::load_annotation_document(edited_source, path.string()).has_value());
  auto wrong_source = scene;
  ++wrong_source.frame_index;
  CHECK_FALSE(document::load_annotation_document(wrong_source, path.string()));
  auto oversized = scene;
  oversized.objects.resize(contracts::kAnnotationDocumentJointCapacity / schema.names.size() + 1, oversized.objects.front());
  const auto retained = editor.ui();
  CHECK(editor.Open(std::move(oversized)).outcome == document::DocumentOutcome::Rejected);
  CHECK(editor.ui() == retained);
 }
}
TEST_CASE("Schema reclassification maps joint identity by full name and reverses atomically", "[annotation][keypoints]") {
 namespace catalog = mmltk::backend::data::catalog;
 namespace document = subsystems::annotation;
 auto scene = test_scene("direct://schema-reclassification");
 scene.categories.push_back({.value = "other"});
 scene.keypoint_schemas = {{{"shared", "old"}, {{0, 1}}, {0, 1}, {.1, .1}}, {{"new", "shared"}, {{0, 1}}, {0, 1}, {.2, .3}}};
 scene.objects.push_back(
  {.name = contracts::AnnotationText::From("pose"),
   .shape = contracts::AnnotationShape::Skeleton,
   .skeleton_nodes = {{"shared", {8, 9}, catalog::KeypointVisibility::Occluded}, {"old", {12, 13}, catalog::KeypointVisibility::Visible}},
   .skeleton_edges = {{0, 1}}});
 document::AnnotationDocument editor;
 open_and_select_first(editor, scene);
 AnnotationRenderState before;
 editor.CaptureRender(before);
 REQUIRE(editor.Edit({AnnotationSelectedObjectEdit{1, true}}).outcome == document::DocumentOutcome::Applied);
 const auto& current = editor.ui().scene.objects[0];
 CHECK(current.skeleton_nodes[0].key == "new");
 CHECK(current.skeleton_nodes[0].visibility == catalog::KeypointVisibility::Unannotated);
 CHECK(current.skeleton_nodes[1] == scene.objects[0].skeleton_nodes[0]);
 // CLEANUP-OFF: Independent edits retain separate render snapshots and verify stable object identity before distinct joint mapping or clearing assertions.
 AnnotationRenderState after;
 editor.CaptureRender(after);
 CHECK(after.identities->at(0).object == before.identities->at(0).object);
 // CLEANUP-ON
 CHECK(after.identities->at(0).elements[1] == before.identities->at(0).elements[0]);
 CHECK(after.identities->at(0).elements[0] != before.identities->at(0).elements[1]);
 REQUIRE(editor.Edit({AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects == scene.objects);
 REQUIRE(editor.Edit({AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
 AnnotationRenderState redone;
 editor.CaptureRender(redone);
 CHECK(*redone.identities == *after.identities);
}
TEST_CASE("Explicit empty class schemas reject placement and retain reversible reclassification", "[annotation][keypoints]") {
 namespace document = subsystems::annotation;
 namespace catalog = mmltk::backend::data::catalog;
 namespace serial = mmltk::frameworks::serialization;
 auto scene = test_scene("direct://empty-schema");
 scene.categories.push_back({"empty"});
 scene.keypoint_schemas = {catalog::ClassKeypointSchema{{"a", "b"}, {{0, 1}}, {0, 1}, {.1, .1}}, {}};
 scene.objects.push_back(
  {.name = contracts::AnnotationText::From("pose"),
   .shape = contracts::AnnotationShape::Skeleton,
   .skeleton_nodes = {{"a", {8, 9}, catalog::KeypointVisibility::Occluded}, {"b", {10, 11}, catalog::KeypointVisibility::Visible}},
   .skeleton_edges = {{0, 1}}});
 document::AnnotationDocument editor;
 const auto apply = [&](auto edit) { REQUIRE(editor.Edit({std::move(edit)}).outcome == document::DocumentOutcome::Applied); };
 auto geometric = scene;
 geometric.objects = {
  {.name = contracts::AnnotationText::From("box"), .shape = contracts::AnnotationShape::Box, .box = {{1, 1}, {4, 4}}, .category = 1},
  {.name = contracts::AnnotationText::From("mask"), .shape = contracts::AnnotationShape::Mask, .box = {{1, 1}, {4, 4}}, .category = 1}
 };
 REQUIRE(editor.Open(geometric).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 apply(AnnotationObjectEdit{0});
 apply(AnnotationSkeletonEdit{1});
 AnnotationRenderState original;
 editor.CaptureRender(original);
 const auto selected = editor.ui().editor;
 apply(AnnotationSelectedObjectEdit{1, true});
 const auto empty = editor.ui().scene.objects;
 CHECK(empty[0].category == 1);
 CHECK(empty[0].skeleton_nodes.empty());
 CHECK(empty[0].skeleton_edges.empty());
 CHECK_FALSE(editor.ui().editor.selected_skeleton_joint);
 // CLEANUP-OFF: Independent edits retain separate render snapshots and verify stable object identity before distinct joint mapping or clearing assertions.
 AnnotationRenderState cleared;
 editor.CaptureRender(cleared);
 CHECK(cleared.identities->at(0).object == original.identities->at(0).object);
 // CLEANUP-ON
 CHECK(cleared.identities->at(0).elements.empty());
 apply(AnnotationUndoEdit{});
 CHECK(editor.ui().scene.objects == scene.objects);
 CHECK(editor.ui().editor == selected);
 AnnotationRenderState undone;
 editor.CaptureRender(undone);
 CHECK(*undone.identities == *original.identities);
 apply(AnnotationRedoEdit{});
 CHECK(editor.ui().scene.objects == empty);
 apply(AnnotationSelectedObjectEdit{0, true});
 const auto restored = editor.ui().scene.objects;
 REQUIRE(restored[0].skeleton_nodes.size() == 2);
 CHECK(restored[0].skeleton_nodes[0].key == "a");
 CHECK(restored[0].skeleton_nodes[1].key == "b");
 CHECK(restored[0].skeleton_nodes[0].visibility == catalog::KeypointVisibility::Unannotated);
 CHECK(restored[0].skeleton_edges == scene.objects[0].skeleton_edges);
 apply(AnnotationUndoEdit{});
 CHECK(editor.ui().scene.objects == empty);
 apply(AnnotationRedoEdit{});
 CHECK(editor.ui().scene.objects == restored);
 mmltk::testsupport::ScopedTempDir directory("annotation-empty-schema");
 const auto path = directory.path() / "empty.cbor";
 apply(AnnotationSelectedObjectEdit{1, true});
 const auto loaded = save_and_reload(editor, scene, path);
 CHECK(loaded.scene.objects == editor.ui().scene.objects);
 CHECK(loaded.scene.keypoint_schemas == scene.keypoint_schemas);
 // Placement cannot turn an explicitly empty class into a free-form skeleton.
 auto placement = scene;
 placement.objects.clear();
 REQUIRE(editor.Open(placement).outcome == document::DocumentOutcome::Applied);
 apply(AnnotationClassEdit{1});
 apply(AnnotationToolEdit{contracts::AnnotationTool::Skeleton});
 const auto before = editor.ui();
 AnnotationPointer point{.interaction_id = 1, .sequence = 1, .point = {12, 14}};
 REQUIRE(editor.Pointer(point).outcome == document::DocumentOutcome::Applied);
 point.phase = contracts::AnnotationPointerPhase::End;
 ++point.sequence;
 CHECK(editor.Pointer(point).outcome == document::DocumentOutcome::Rejected);
 CHECK(editor.ui().scene == before.scene);
 CHECK(editor.ui().can_undo == before.can_undo);
 // Loading old malformed content still uses the canonical scene admission.
 auto malformed = scene;
 malformed.objects[0].category = 1;
 CHECK_FALSE(malformed.valid());
 CHECK(editor.Open(malformed).outcome == document::DocumentOutcome::Rejected);
 CHECK(editor.ui().scene == before.scene);
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 auto value = serial::reflected_value(editor.ui());
 REQUIRE(value);
 auto& root = std::get<serial::wire::Value::Object>(value->storage);
 auto& encoded_scene = std::ranges::find(root, std::string{"scene"}, &serial::wire::Value::Object::value_type::first)->second;
 auto& fields = std::get<serial::wire::Value::Object>(encoded_scene.storage);
 auto& schemas = std::ranges::find(fields, std::string{"keypoint_schemas"}, &serial::wire::Value::Object::value_type::first)->second;
 auto empty_schema = serial::reflected_value(catalog::ClassKeypointSchema{});
 REQUIRE(empty_schema);
 std::get<serial::wire::Value::Array>(schemas.storage)[0] = std::move(*empty_schema);
 std::vector<std::byte> bytes;
 REQUIRE(serial::wire::encode(*value, bytes, {.max_bytes = contracts::kAnnotationUiStateByteBudget, .max_items = contracts::kAnnotationUiStateByteBudget}));
 {
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  REQUIRE(out.good());
 }
 const auto retained = editor.ui();
 CHECK_FALSE(document::load_annotation_document(scene, path.string()));
 CHECK(editor.ui() == retained);
 // No schema entry continues to admit the legacy free-form editor.
 placement.keypoint_schemas.clear();
 REQUIRE(editor.Open(placement).outcome == document::DocumentOutcome::Applied);
 apply(AnnotationClassEdit{1});
 apply(AnnotationToolEdit{contracts::AnnotationTool::Skeleton});
 point = {.interaction_id = 2, .sequence = 1, .point = {12, 14}};
 apply_gesture(editor, point, {12, 14});
 REQUIRE(editor.ui().scene.objects.size() == 1);
 CHECK(editor.ui().scene.objects[0].skeleton_nodes.size() == 1);
}
TEST_CASE("Aggregate skeleton bounds publish within the wire envelope and reject edits transactionally", "[annotation][keypoints][boundary]") {
 namespace catalog = mmltk::backend::data::catalog;
 namespace document = subsystems::annotation;
 auto scene = test_scene("direct://aggregate-skeletons");
 catalog::ClassKeypointSchema schema;
 contracts::AnnotationObject object{.name = contracts::AnnotationText::From("pose"), .shape = contracts::AnnotationShape::Skeleton};
 for (std::size_t index = 0; index < catalog::kKeypointsPerClassCapacity; ++index) {
  const auto name = "joint-" + std::to_string(index);
  schema.names.push_back(name);
  schema.horizontal_flip.push_back(static_cast<catalog::JointIndex>(index));
  schema.oks_sigmas.push_back(.1);
  object.skeleton_nodes.push_back({name, {10, 12}, catalog::KeypointVisibility::Visible});
 }
 scene.keypoint_schemas = {schema};
 scene.objects.resize(contracts::kAnnotationDocumentJointCapacity / schema.names.size(), object);
 document::AnnotationDocument editor;
 open_and_select_first(editor, scene);
 std::vector<std::byte> bytes;
 namespace serial = mmltk::frameworks::serialization;
 const serial::wire::Limits limits{.max_bytes = contracts::kAnnotationUiStateByteBudget, .max_items = contracts::kAnnotationUiStateByteBudget};
 REQUIRE(serial::encode(editor.ui(), bytes, limits));
 REQUIRE(serial::decode<contracts::AnnotationUiState>({.first = bytes}, limits));
 const auto retained = editor.ui();
 CHECK(editor.Edit({AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::Duplicate}}).outcome == document::DocumentOutcome::Capacity);
 CHECK(editor.ui() == retained);
}
TEST_CASE("Saved annotation binding distinguishes products sessions and crops while admitting explicit legacy attachment", "[annotation][persistence][identity]") {
 namespace document = subsystems::annotation;
 mmltk::testsupport::ScopedTempDir root{"annotation-source-binding"};
 auto source = std::make_shared<VisualDocument>();
 source->scene = test_scene("live://frame");
 source->BindResource(contracts::WorkspaceResource::From("live://frame", 7));
 const auto original = source->facts();
 const auto paired = materialize_visual_document(*source, {64, 64}, {0, 0, 32, 32});
 document::AnnotationDocument editor;
 REQUIRE(editor.Open(paired).outcome == document::DocumentOutcome::Applied);
 const auto path = root.path() / "bound.cbor";
 auto loaded = save_and_reload(editor, paired, path);
 CHECK_FALSE(loaded.legacy_source_attached);
 CHECK(loaded.scene.document.view() == paired.document.view());
 auto edited = paired;
 edited.document.revision += 123;
 CHECK(document::load_annotation_document(edited, path.string()));
 VisualDocument different;
 different.scene = source->scene;
 different.BindResource(contracts::WorkspaceResource::From("live://frame", 7));
 CHECK(different.facts().resource != original.resource);
 CHECK_FALSE(document::load_annotation_document(materialize_visual_document(different, {64, 64}, {0, 0, 32, 32}), path.string()));
 auto restarted = paired;
 auto restart_view = std::string(paired.document.view());
 const auto nonce = restart_view.find("/snapshot-") + std::string_view("/snapshot-").size();
 restart_view[nonce] = restart_view[nonce] == '0' ? '1' : '0';
 restarted.document = contracts::WorkspaceResource::From(restart_view, paired.document.revision);
 CHECK_FALSE(document::load_annotation_document(restarted, path.string()));
 CHECK_FALSE(document::load_annotation_document(materialize_visual_document(*source, {64, 64}, {1, 0, 32, 32}), path.string()));
 auto scaled = scale_visual_document(source, {64, 64}, {128, 128});
 CHECK(scaled->facts().resource == original.resource);
 CHECK(scaled->facts().meaning_identity != original.meaning_identity);
 CHECK(materialize_visual_document(*scaled, {128, 128}, {0, 0, 32, 32}).document.view() != paired.document.view());
 CHECK(source->facts() == original);
 // Constant resource documents have no historical pixel proof. Explicitly
 // loading compatible legacy geometry attaches it to the current image.
 auto legacy = paired;
 legacy.document = contracts::WorkspaceResource::From("live://frame", 1);
 REQUIRE(editor.Open(legacy).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Save(root.path().string()).outcome == document::DocumentOutcome::Applied);
 auto attached = document::load_annotation_document(paired, root.path().string());
 REQUIRE(attached);
 CHECK(attached->legacy_source_attached);
 CHECK(attached->scene.document.view() == paired.document.view());
 auto wrong_extent = paired;
 ++wrong_extent.frame_width;
 CHECK_FALSE(document::load_annotation_document(wrong_extent, root.path().string()));
 auto other_kind = paired;
 other_kind.document = contracts::WorkspaceResource::From("predict://image/snapshot-other", 1);
 CHECK_FALSE(document::load_annotation_document(other_kind, root.path().string()));
 REQUIRE(editor.Open(attached->scene).outcome == document::DocumentOutcome::Applied);
 auto rebound = save_and_reload(editor, paired, path);
 CHECK_FALSE(rebound.legacy_source_attached);
}
TEST_CASE("Skeleton source crop and Upscale preserve schema slots and label visibility", "[annotation][keypoints][visual]") {
 namespace catalog = mmltk::backend::data::catalog;
 const catalog::ClassKeypointSchema schema{{"inside", "outside", "occluded"}, {{0, 2}}, {0, 1, 2}, {.1, .2, .3}};
 auto source = std::make_shared<VisualDocument>();
 source->scene = test_scene("direct://crop-joints");
 source->scene.keypoint_schemas = {schema};
 source->AppendSourceObject({.name = contracts::AnnotationText::From("person")}, {},
  std::array<catalog::KeypointAnnotation, 3>{{{12, 14, catalog::KeypointVisibility::Visible}, {1, 1, catalog::KeypointVisibility::Visible}, {18, 20, catalog::KeypointVisibility::Occluded}}});
 auto cropped = materialize_visual_document(*source, {64, 64}, {10, 10, 20, 20}, {40, 60});
 REQUIRE(cropped.objects[0].skeleton_nodes.size() == 3);
 CHECK(cropped.objects[0].skeleton_nodes[0].point == contracts::AnnotationPoint{4, 12});
 CHECK(cropped.objects[0].skeleton_nodes[1].visibility == catalog::KeypointVisibility::Unannotated);
 CHECK(cropped.objects[0].skeleton_nodes[2].visibility == catalog::KeypointVisibility::Occluded);
 CHECK(cropped.keypoint_schemas[0] == schema);
 const auto upscaled = scale_visual_document(source, {64, 64}, {128, 192});
 const auto scene = materialize_visual_document(*upscaled, {128, 192}, {});
 CHECK(scene.objects[0].skeleton_nodes[0].point == contracts::AnnotationPoint{24, 42});
 CHECK(scene.keypoint_schemas[0] == schema);
}
}  // namespace mmltk::controller
TEST_CASE("Annotation disk cleanup agrees with scalar support for every admitted radius") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 using Operation = c::contracts::AnnotationMaskCleanup;
 for (int radius = c::contracts::kMinAnnotationMaskCleanupRadius; radius <= c::contracts::kMaxAnnotationMaskCleanupRadius; ++radius) {
  for (const auto extent : std::array<std::array<int, 2>, 4>{{{11, 9}, {1, 9}, {9, 1}, {67, 67}}}) {
   const int width = extent[0], height = extent[1];
   if (width == 67 && radius != c::contracts::kMaxAnnotationMaskCleanupRadius) continue;
   for (int support = 0; support < 3; ++support) {
    MaskPixels pixels(static_cast<std::size_t>(width * height), static_cast<std::uint8_t>(support == 1));
    if (support == 2) {
     for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = static_cast<std::uint8_t>(i % 7 == 0 || i % 11 == 0);
    }
    const auto grown = scalar_disk(pixels, width, height, radius, false);
    const auto shrunk = scalar_disk(pixels, width, height, radius, true);
    for (auto operation : {Operation::Dilate, Operation::Erode, Operation::Open, Operation::Close}) {
     CAPTURE(radius, width, height, support, operation);
     const auto expected = operation == Operation::Dilate  ? grown
                           : operation == Operation::Erode ? shrunk
                            : operation == Operation::Open ? scalar_disk(shrunk, width, height, radius, false)
                                                           : scalar_disk(grown, width, height, radius, true);
     c::contracts::AnnotationObject object{.shape = c::contracts::AnnotationShape::Mask, .mask = {.runs = pixel_runs(pixels, width, height)}};
     d::cleanup_mask(object, operation, static_cast<std::uint16_t>(radius), static_cast<std::uint16_t>(width), static_cast<std::uint16_t>(height));
     CHECK(object.mask.runs == pixel_runs(expected, width, height));
     CHECK(object.mask.present == std::ranges::any_of(expected, [](auto pixel) { return pixel != 0; }));
     CHECK(object.mask.cleanup == operation);
     CHECK(object.mask.cleanup_radius == radius);
    }
   }
  }
 }
}
TEST_CASE("Annotation cleanup preserves component ties and transient run admission") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 using Operation = c::contracts::AnnotationMaskCleanup;
 c::contracts::AnnotationObject object{.shape = c::contracts::AnnotationShape::Mask, .mask = {.runs = {{4, 4, 5}, {1, 1, 2}}}};
 d::cleanup_mask(object, Operation::LargestComponent, 32, 8, 8);
 CHECK(object.mask.runs == std::vector<c::contracts::AnnotationMaskRun>{{1, 1, 2}});
 // More than twice the run limit is produced before normalization, but
 // these overlapping disks reduce to one full-width run on every row.
 object.mask.runs.clear();
 constexpr auto dense_height = static_cast<std::uint16_t>(c::contracts::kAnnotationMaskRunCapacity / 128);
 for (std::uint16_t y = 0; y < dense_height; ++y)
  for (std::uint16_t x = 0; x < 256; x += 2) object.mask.runs.push_back({y, x, x});
 REQUIRE(object.mask.runs.size() == c::contracts::kAnnotationMaskRunCapacity);
 d::cleanup_mask(object, Operation::Dilate, 32, 256, dense_height);
 REQUIRE(object.mask.runs.size() == dense_height);
 for (std::uint16_t y = 0; y < dense_height; ++y) CHECK(object.mask.runs[y] == c::contracts::AnnotationMaskRun{y, 0, 255});
 // Disjoint radius-one crosses exceed the normalized capacity at the
 // existing transient checkpoint, retaining its exact error.
 object.mask.runs.clear();
 constexpr auto sparse_height = static_cast<std::uint16_t>(c::contracts::kAnnotationMaskRunCapacity / 64);
 for (std::uint16_t y = 1; y < sparse_height; y += 4)
  for (std::uint16_t x = 1; x < 1024; x += 4) object.mask.runs.push_back({y, x, x});
 CHECK_THROWS_WITH(d::cleanup_mask(object, Operation::Dilate, 1, 1024, sparse_height), "Mask run capacity exceeded");
 d::AnnotationDocument editor;
 auto scene = c::test_scene("test://cleanup-radius-admission");
 scene.objects = {{.name = c::contracts::AnnotationText::From("mask"), .shape = c::contracts::AnnotationShape::Mask, .mask = {.runs = {{32, 32, 32}}, .present = true}}};
 // CLEANUP-IGNORE: Distinct annotation scenes are opened and selected before different custody and mask-cleanup mutations.
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0U}}).outcome == d::DocumentOutcome::Applied);
 const auto before = editor.ui();
 for (const auto radius : std::array<std::uint16_t, 3>{0, 33, 65535}) {
  CHECK(editor.Edit({.value = c::AnnotationMaskCleanupEdit{Operation::Dilate, radius}}).outcome == d::DocumentOutcome::Rejected);
  CHECK(editor.ui().scene == before.scene);
  CHECK(editor.ui().document_revision == before.document_revision);
 }
}
TEST_CASE("Annotation boxes move and resize without changing their pixel content") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 c::contracts::AnnotationSceneContent scene{
  .document = c::contracts::WorkspaceResource::From("test://box", 1),
  .categories = {{.value = "box"}},
  .objects = {{.name = c::contracts::AnnotationText::From("box"), .box = {{10, 10}, {20, 20}}}},
  .frame_width = 64,
  .frame_height = 64,
  .frame_ready = true
 };
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 c::AnnotationPointer pointer{.interaction_id = 1, .sequence = 1, .target = {.object = 0}, .point = {15, 15}};
 c::apply_gesture(editor, pointer, {25, 25});
 CHECK(editor.ui().scene.objects.front().box == c::contracts::AnnotationBox{{20, 20}, {30, 30}});
 pointer = {.interaction_id = 2, .sequence = 1, .target = {.object = 0, .element = 2, .role = c::contracts::AnnotationHandleRole::BoxCorner}, .point = {30, 30}};
 c::apply_gesture(editor, pointer, {40, 45});
 CHECK(editor.ui().scene.objects.front().box == c::contracts::AnnotationBox{{20, 20}, {40, 45}});
}
TEST_CASE("Annotation saves directory targets as stable atomic document files") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 mmltk::testsupport::ScopedTempDir directory{"annotation-output-directory"};
 d::AnnotationDocument editor;
 c::contracts::AnnotationSceneContent scene{.document = c::contracts::WorkspaceResource::From("test://directory", 1)};
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 const auto output = directory.path() / "output";
 REQUIRE(editor.Save(output.string()).outcome == d::DocumentOutcome::Applied);
 REQUIRE(std::filesystem::is_directory(output));
 std::vector<std::filesystem::path> files;
 for (const auto& entry : std::filesystem::directory_iterator(output)) files.push_back(entry.path());
 REQUIRE(files.size() == 1);
 CHECK(files.front().extension() == ".cbor");
 REQUIRE(editor.Save(output.string()).outcome == d::DocumentOutcome::Applied);
 CHECK(std::distance(std::filesystem::directory_iterator(output), std::filesystem::directory_iterator{}) == 1);
}
TEST_CASE("Annotation native capabilities reject incompatible typed tools and targets") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 c::contracts::AnnotationSceneContent scene{
  .document = c::contracts::WorkspaceResource::From("test://capabilities", 1),
  .categories = {{.value = "class"}},
  .objects =
   {{.name = c::contracts::AnnotationText::From("box"), .box = {{1, 1}, {20, 20}}},
    {.name = c::contracts::AnnotationText::From("mask"), .shape = c::contracts::AnnotationShape::Mask, .mask = {.runs = {{10, 10, 20}}, .present = true}}},
  .frame_width = 64,
  .frame_height = 64,
  .frame_ready = true
 };
 for (const auto shape : {c::contracts::AnnotationShape::Point, c::contracts::AnnotationShape::Spline, c::contracts::AnnotationShape::Skeleton})
  scene.objects.push_back({.name = c::contracts::AnnotationText::From("geometry"), .shape = shape});
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 for (const auto index : std::array<std::uint16_t, 4>{0U, 2U, 3U, 4U}) {
  REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{index}}).outcome == d::DocumentOutcome::Applied);
  const auto before = editor.ui();
  for (auto tool : {c::contracts::AnnotationTool::MaskErase, c::contracts::AnnotationTool::MaskFill, c::contracts::AnnotationTool::ColorSample}) {
   CHECK(editor.Edit({.value = c::AnnotationToolEdit{tool}}).outcome == d::DocumentOutcome::Rejected);
   CHECK(editor.ui() == before);
   CHECK_FALSE(editor.ToolAvailable(tool, index));
  }
  auto colors = before.scene.objects[index].sup;
  colors.center.hue = 120.0F;
  colors.sampling = true;
  CHECK(editor.Edit({.value = c::AnnotationMaskColorsEdit{colors, before.scene.objects[index].nosup}}).outcome == d::DocumentOutcome::Rejected);
  CHECK(editor.ui() == before);
 }
 REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{1}}).outcome == d::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{c::contracts::AnnotationTool::ColorSample}}).outcome == d::DocumentOutcome::Applied);
 const auto sampled_before = editor.ui();
 auto colors = sampled_before.scene.objects[1].sup;
 const auto edit_colors = [&] { return editor.Edit({.value = c::AnnotationMaskColorsEdit{colors, sampled_before.scene.objects[1].nosup}}); };
 colors.center.hue = 361;
 CHECK(edit_colors().outcome == d::DocumentOutcome::Rejected);
 CHECK(editor.ui() == sampled_before);
 colors.center.hue = 360;
 REQUIRE(edit_colors().outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects[1].sup == colors);
 std::vector<std::byte> encoded;
 REQUIRE(c::contracts::encode_annotation_persistence(editor.ui(), encoded));
 CHECK(c::contracts::decode_annotation_persistence(encoded) == editor.ui());
 REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects == sampled_before.scene.objects);
 REQUIRE(editor.Edit({.value = c::AnnotationRedoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects[1].sup == colors);
 const auto before_pointer = editor.ui();
 c::AnnotationPointer pointer{.interaction_id = 1, .sequence = 1, .target = {.object = 0}, .point = {10, 10}};
 CHECK(editor.Pointer(pointer).outcome == d::DocumentOutcome::Rejected);
 CHECK(editor.ui() == before_pointer);
 CHECK(editor.ToolAvailable(c::contracts::AnnotationTool::ColorSample, 1));
 CHECK(std::ranges::any_of(editor.ui().tool_capabilities, [](auto capability) { return capability.tool == c::contracts::AnnotationTool::ColorSample && capability.available; }));
 REQUIRE(editor.Edit({.value = c::AnnotationObjectEdit{0}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().editor.tool == c::contracts::AnnotationTool::Select);
}
TEST_CASE("Indexed mask rows preserve fractional brush coverage and immutable stroke snapshots") {
 namespace c = mmltk::controller::contracts;
 namespace d = mmltk::controller::subsystems::annotation;
 d::MaskRows rows;
 d::MaskScratch scratch;
 c::AnnotationObject mask{.shape = c::AnnotationShape::Mask};
 rows.Assign(mask);
 const c::AnnotationPoint from{0.25F, 62.5F}, to{12.75F, 65.25F};
 rows.Stroke(from, to, 3U, 96U, 96U, false, scratch);
 const auto held = rows;
 rows.Materialize(mask);
 const auto painted = mask;
 std::array<bool, 96U * 96U> expected{};
 const auto steps = static_cast<unsigned>(std::ceil(std::max(std::abs(to.x - from.x), std::abs(to.y - from.y))));
 for (unsigned step = 0; step <= steps; ++step) {
  const float t = static_cast<float>(step) / static_cast<float>(steps);
  const c::AnnotationPoint center{from.x + t * (to.x - from.x), from.y + t * (to.y - from.y)};
  for (unsigned y = 0; y < 96U; ++y)
   for (unsigned x = 0; x < 96U; ++x) {
    const float dx = static_cast<float>(x) + 0.5F - center.x;
    const float dy = static_cast<float>(y) + 0.5F - center.y;
    if (dx * dx + dy * dy <= 9.0F) expected[y * 96U + x] = true;
   }
 }
 const auto pixels = [](const c::AnnotationObject& object) {
  std::array<bool, 96U * 96U> result{};
  for (const auto run : object.mask.runs)
   for (unsigned x = run.first; x <= run.last; ++x) result[run.row * 96U + x] = true;
  return result;
 };
 CHECK(pixels(mask) == expected);
 rows.Stroke({6.5F, 63.5F}, {6.5F, 63.5F}, 2U, 96U, 96U, true, scratch);
 rows.Materialize(mask);
 for (unsigned y = 0; y < 96U; ++y)
  for (unsigned x = 0; x < 96U; ++x) {
   const float dx = static_cast<float>(x) - 6.0F, dy = static_cast<float>(y) - 63.0F;
   if (dx * dx + dy * dy <= 4.0F) expected[y * 96U + x] = false;
  }
 CHECK(pixels(mask) == expected);
 held.Materialize(mask);
 CHECK(mask == painted);
 rows.Assign({.shape = c::AnnotationShape::Mask});
 rows.Materialize(mask);
 CHECK_FALSE(mask.mask.present);
 CHECK(mask.box == c::AnnotationBox{});
 held.Materialize(mask);
 CHECK(mask == painted);
}
TEST_CASE("Mask drag descriptions retain base intervals and commit exact transformed geometry") {
 namespace c = mmltk::controller;
 namespace d = c::subsystems::annotation;
 d::AnnotationDocument editor;
 auto scene = c::test_scene("test://mask-transform");
 scene.objects.push_back(
  {.name = c::contracts::AnnotationText::From("mask"), .shape = c::contracts::AnnotationShape::Mask, .box = {{10, 10}, {14, 12}}, .mask = {.runs = {{10, 10, 13}, {11, 11, 12}}, .present = true}});
 REQUIRE(editor.Open(scene).outcome == d::DocumentOutcome::Applied);
 c::AnnotationPointer pointer{.interaction_id = 1U, .sequence = 1U, .target = {.object = 0U}, .point = {11.25F, 10.5F}};
 REQUIRE(editor.Pointer(pointer).outcome == d::DocumentOutcome::Applied);
 pointer.phase = c::contracts::AnnotationPointerPhase::Update;
 pointer.point = {13.75F, 12.75F};
 ++pointer.sequence;
 REQUIRE(editor.Pointer(pointer).render_changed);
 c::AnnotationRenderState pending;
 editor.CaptureRender(pending);
 REQUIRE(pending.TransformsMask(0U));
 CHECK(&pending.DrawingObjectAt(0U) == &pending.scene->objects.front());
 CHECK(pending.DrawingObjectAt(0U).mask == scene.objects.front().mask);
 CHECK(pending.TargetBox(0U) == c::contracts::AnnotationBox{{12.5F, 12.25F}, {16.5F, 14.25F}});
 const auto transformed = pending.ObjectAt(0U);
 CHECK(transformed.box == c::contracts::AnnotationBox{{12, 12}, {17, 15}});
 pointer.phase = c::contracts::AnnotationPointerPhase::End;
 ++pointer.sequence;
 REQUIRE(editor.Pointer(pointer).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.front() == transformed);
 REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.front() == scene.objects.front());
 // CLEANUP-IGNORE: Different edit transactions independently require redo to restore their own exact painted or transformed object.
 REQUIRE(editor.Edit({.value = c::AnnotationRedoEdit{}}).outcome == d::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects.front() == transformed);
}
TEST_CASE("Native annotation raster retains allocation damage and exact mask-transform overlaps", "[annotation][hardware]") {
 namespace c = mmltk::controller;
 namespace gpu = mmltk::frameworks::gpu;
 if (mmltk::testsupport::checked_cuda_device_count() == 0) SKIP("CUDA device unavailable");
 std::promise<std::exception_ptr> done;
 c::detail::VisualRuntimeOwner owner(c::make_native_annotation_runtime_factory({.device = 0, .maximum_width = 64U, .maximum_height = 64U}), [&](auto failure) { done.set_value(failure); });
 const bool submitted = owner.SubmitOrdered([&](auto& runtime, std::stop_token) {
  cudaDeviceProp properties{};
  REQUIRE(cudaGetDeviceProperties(&properties, 0) == cudaSuccess);
  INFO(properties.name << " CC " << properties.major << '.' << properties.minor);
  auto& algorithm = dynamic_cast<c::AnnotationAlgorithm&>(*runtime.model());
  const auto open = [&](unsigned char value) {
   runtime.PublishInput(64U, 64U, [value](auto clean, auto, auto stream) {
    REQUIRE(cudaMemset2DAsync(
             reinterpret_cast<void*>(clean.data), clean.descriptor.pitch_bytes, value, clean.descriptor.row_bytes(), clean.descriptor.height, reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess);
   });
   const auto input = runtime.BorrowInput();
   algorithm.Open(input.plane(0U).plane(), {}, {64U, 64U});
  };
  open(49U);
  auto scene = std::make_shared<c::contracts::AnnotationSceneContent>(c::test_scene("test://native-raster"));
  scene->categories.push_back({.value = "second"});
  scene->palette = {{0, 1, 1}, {120, 1, 1}};
  scene->objects = {
   {.name = c::contracts::AnnotationText::From("first box"), .shape = c::contracts::AnnotationShape::Box, .box = {{4, 4}, {20, 20}}},
   {.name = c::contracts::AnnotationText::From("second box"), .shape = c::contracts::AnnotationShape::Box, .box = {{10, 4}, {26, 20}}, .category = 1U},
   {.name = c::contracts::AnnotationText::From("mask"), .shape = c::contracts::AnnotationShape::Mask, .box = {{6, 10}, {15, 16}}, .mask = {.present = true}}
  };
  for (std::uint16_t row = 10U; row != 16U; ++row) scene->objects.back().mask.runs.push_back({row, 6U, 14U});
  REQUIRE(scene->valid());
  c::AnnotationRenderState description;
  description.scene = scene;
  description.scene_revision = 1U;
  description.document_epoch = 1U;
  const auto render = [&](unsigned char clean_value, bool reject_semantic = false) {
   auto output = runtime.AcquireOutput();
   const auto input = runtime.BorrowInput();
   runtime.PublishRetained(output, 64U, 64U, [&](auto clean, auto semantic, auto stream) {
    if (reject_semantic) {
     auto invalid = semantic;
     invalid.descriptor.pitch_bytes = 0U;
     REQUIRE_THROWS_AS(algorithm.Render(description, input.plane(0U).plane(), clean, invalid, stream), std::runtime_error);
     // Consume the deliberately injected runtime error before the independent valid retry.
     REQUIRE(cudaGetLastError() == cudaErrorInvalidValue);
    }
    algorithm.Render(description, input.plane(0U).plane(), clean, semantic, stream);
   });
   runtime.CommitOutput(std::move(output));
   const auto product = runtime.Borrow();
   std::array<unsigned char, 64U * 64U * 4U> pixels;
   for (std::size_t plane = 0U; plane != 2U; ++plane) {
    const auto source = product.plane(plane).plane();
    REQUIRE(cudaMemcpy2D(pixels.data(), 64U * 4U, reinterpret_cast<const void*>(source.data), source.descriptor.pitch_bytes, 64U * 4U, 64U, cudaMemcpyDeviceToHost) == cudaSuccess);
    if (plane == 0U) CHECK(std::ranges::all_of(pixels, [clean_value](auto byte) { return byte == clean_value; }));
   }
   return pixels;
  };
  const auto pixel = [](const auto& pixels, unsigned x, unsigned y) {
   const auto offset = (y * 64U + x) * 4U;
   return std::array<unsigned char, 4U>{pixels[offset], pixels[offset + 1U], pixels[offset + 2U], pixels[offset + 3U]};
  };
  const auto original = render(49U);
  CHECK(pixel(original, 10U, 12U) == std::array<unsigned char, 4U>{255, 0, 0, 92});
  CHECK(pixel(original, 10U, 3U) == std::array<unsigned char, 4U>{0, 255, 0, 255});
  auto moved = std::make_shared<c::contracts::AnnotationSceneContent>(*scene);
  moved->objects.pop_back();
  moved->objects[1].box = {{30, 4}, {46, 20}};
  description.scene = moved;
  ++description.scene_revision;
  CHECK(pixel(render(49U), 10U, 12U) == std::array<unsigned char, 4U>{0, 0, 0, 0});
  const auto rotated = render(49U);
  CHECK(pixel(rotated, 10U, 12U) == std::array<unsigned char, 4U>{0, 0, 0, 0});
  CHECK(pixel(rotated, 29U, 12U) == std::array<unsigned char, 4U>{0, 255, 0, 255});
  description.scene = scene;
  ++description.scene_revision;
  description.preview_object = 2U;
  description.drag = c::AnnotationDragPreview{{.object = 2U}, {6, 12}, {8.5F, 14.25F}};
  const auto preview = render(49U);
  auto committed = std::make_shared<c::contracts::AnnotationSceneContent>(*scene);
  committed->objects[2] = description.ObjectAt(2U);
  description.scene = committed;
  description.preview_object.reset();
  description.drag.reset();
  ++description.scene_revision;
  CHECK(render(49U) == preview);
  CHECK(render(49U) == preview);
  open(82U);
  ++description.document_epoch;
  CHECK(render(82U) == preview);
  CHECK(render(82U) == preview);
  auto mixed = std::make_shared<c::contracts::AnnotationSceneContent>(*scene);
  mixed->objects = {
   {.name = c::contracts::AnnotationText::From("point"), .shape = c::contracts::AnnotationShape::Point, .point = {20, 8}, .mask = {.runs = {{44U, 40U, 52U}}, .present = true}},
   {.name = c::contracts::AnnotationText::From("spline"),
    .shape = c::contracts::AnnotationShape::Spline,
    .mask = {.runs = {{46U, 40U, 52U}}, .present = true},
    .spline_knots = {{{3, 20}}, {{12, 20}}}},
   {.name = c::contracts::AnnotationText::From("skeleton"),
    .shape = c::contracts::AnnotationShape::Skeleton,
    .mask = {.runs = {{48U, 40U, 52U}}, .present = true},
    .skeleton_nodes = {{.key = "first", .point = {4, 12}}, {.key = "second", .point = {12, 12}}},
    .skeleton_edges = {{0U, 1U}}},
   {.name = c::contracts::AnnotationText::From("masked box"), .shape = c::contracts::AnnotationShape::Box, .box = {{2, 2}, {10, 10}}, .mask = {.runs = {{50U, 40U, 52U}}, .present = true}},
   {.name = c::contracts::AnnotationText::From("covering box"), .shape = c::contracts::AnnotationShape::Box, .box = {{42, 41}, {55, 54}}, .category = 1U}
  };
  REQUIRE(mixed->valid());
  description.scene = mixed;
  description.editor.selected_object = 3U;
  ++description.scene_revision;
  const auto covered = render(82U);
  CHECK(render(82U) == covered);
  for (const unsigned row : {44U, 46U, 48U, 50U}) {
   CHECK(pixel(covered, 40U, row) == std::array<unsigned char, 4U>{0, 255, 0, 255});
   CHECK(pixel(covered, 46U, row) == std::array<unsigned char, 4U>{255, 0, 0, 92});
  }
  const auto compare_fresh = [&] {
   const auto incremental = render(82U);
   CHECK(render(82U) == incremental);
   open(82U);
   CHECK(render(82U) == incremental);
   CHECK(render(82U) == incremental);
   return incremental;
  };
  auto uncovered = std::make_shared<c::contracts::AnnotationSceneContent>(*mixed);
  uncovered->objects.back().box = {{56, 41}, {62, 54}};
  description.scene = uncovered;
  ++description.scene_revision;
  const auto exposed = compare_fresh();
  for (const unsigned row : {44U, 46U, 48U, 50U}) CHECK(pixel(exposed, 40U, row) == std::array<unsigned char, 4U>{255, 0, 0, 92});
  for (const auto point : std::array<std::array<unsigned, 2U>, 5U>{{{20U, 8U}, {8U, 20U}, {8U, 12U}, {1U, 6U}, {15U, 15U}}}) {
   CHECK(pixel(exposed, point[0], point[1]) == pixel(covered, point[0], point[1]));
   CHECK(pixel(exposed, point[0], point[1])[3] == 255U);
  }
  auto removed = std::make_shared<c::contracts::AnnotationSceneContent>(*uncovered);
  removed->objects.pop_back();
  description.scene = removed;
  ++description.scene_revision;
  const auto remaining = compare_fresh();
  CHECK(pixel(remaining, 55U, 46U) == std::array<unsigned char, 4U>{0, 0, 0, 0});
  for (const unsigned row : {44U, 46U, 48U, 50U}) CHECK(pixel(remaining, 40U, row) == std::array<unsigned char, 4U>{255, 0, 0, 92});
  auto reordered = std::make_shared<c::contracts::AnnotationSceneContent>(*removed);
  std::swap(reordered->objects[0], reordered->objects[2]);
  reordered->objects[1].enabled = false;
  reordered->palette = {{240, 1, 1}, {60, 1, 1}};
  description.scene = reordered;
  description.editor.selected_object = 0U;
  ++description.scene_revision;
  compare_fresh();
  auto expanded = std::make_shared<c::contracts::AnnotationSceneContent>(*reordered);
  expanded->objects[1].enabled = true;
  expanded->objects[1].spline_knots[0].out = {{8, 32}, true};
  expanded->objects[1].spline_knots[1].in = {{10, 32}, true};
  for (std::uint16_t row = 24U; row < 40U; ++row) expanded->objects[0].mask.runs.push_back({row, 16U, 35U});
  description.scene = expanded;
  description.editor.selected_object = 1U;
  ++description.scene_revision;
  const auto retried = render(82U, true);
  CHECK(compare_fresh() == retried);
  description.editor.selected_object.reset();
  ++description.scene_revision;
  compare_fresh();
  {
   c::subsystems::annotation::AnnotationDocument history;
   auto packed = c::test_scene("test://packed-membership");
   packed.palette = {{0, 1, 1}};
   packed.objects = {
    {.name = c::contracts::AnnotationText::From("first point"), .shape = c::contracts::AnnotationShape::Point, .point = {20, 8}, .mask = {.runs = {{44U, 10U, 18U}}, .present = true}},
    {.name = c::contracts::AnnotationText::From("middle point"), .shape = c::contracts::AnnotationShape::Point, .point = {12, 20}},
    {.name = c::contracts::AnnotationText::From("trailing point"), .shape = c::contracts::AnnotationShape::Point, .point = {30, 30}, .mask = {.runs = {{48U, 40U, 50U}}, .present = true}}
   };
   REQUIRE(history.Open(packed).outcome == c::subsystems::annotation::DocumentOutcome::Applied);
   REQUIRE(history.Edit({.value = c::AnnotationObjectEdit{2U}}).outcome == c::subsystems::annotation::DocumentOutcome::Applied);
   std::array<c::AnnotationRenderState, 4U> layouts;
   history.CaptureRender(layouts[0]);
   REQUIRE(history.Edit({.value = c::AnnotationSidebarEdit{c::contracts::AnnotationSidebarCommand::Delete}}).outcome == c::subsystems::annotation::DocumentOutcome::Applied);
   history.CaptureRender(layouts[1]);
   REQUIRE(history.Edit({.value = c::AnnotationUndoEdit{}}).outcome == c::subsystems::annotation::DocumentOutcome::Applied);
   history.CaptureRender(layouts[2]);
   REQUIRE(layouts[2].scene->objects == layouts[0].scene->objects);
   CHECK(*layouts[2].identities == *layouts[0].identities);
   auto spanning = std::make_shared<c::contracts::AnnotationSceneContent>(*layouts[2].scene);
   spanning->objects[0].mask.runs[0] = {44U, 11U, 19U};
   spanning->objects[2].point = {32, 30};
   layouts[3].scene = spanning;
   layouts[3].editor = layouts[2].editor;
   layouts[3].scene_revision = layouts[2].scene_revision + 1U;
   REQUIRE(spanning->valid());
   std::array<std::array<unsigned char, 64U * 64U * 4U>, 4U> expected;
   // Build fresh references before replay, so Open cannot erase the
   // packed membership history of removal followed by restoration.
   for (std::size_t index = 0U; index < layouts.size(); ++index) {
    description = layouts[index];
    open(82U);
    expected[index] = render(82U);
   }
   CHECK(pixel(expected[0], 45U, 48U) == std::array<unsigned char, 4U>{255, 0, 0, 92});
   CHECK(pixel(expected[1], 45U, 48U) == std::array<unsigned char, 4U>{0, 0, 0, 0});
   CHECK(expected[2] == expected[0]);
   CHECK(pixel(expected[3], 10U, 44U) == std::array<unsigned char, 4U>{0, 0, 0, 0});
   open(82U);
   for (std::size_t index = 0U; index < layouts.size(); ++index) {
    CAPTURE(index);
    description = layouts[index];
    // Deletion compacts the first point over the trailing mask's
    // words. The last change spans that restored mask and the
    // unchanged middle geometry in one aggregated host upload.
    CHECK(render(82U) == expected[index]);
    CHECK(render(82U) == expected[index]);
   }
  }
  c::subsystems::annotation::AnnotationDocument editor;
  REQUIRE(editor.Open(c::test_scene("test://fractional-box-raster")).outcome == c::subsystems::annotation::DocumentOutcome::Applied);
  REQUIRE(editor.Edit({.value = c::AnnotationToolEdit{c::contracts::AnnotationTool::Box}}).render_changed);
  c::AnnotationPointer pointer{.interaction_id = 1U, .sequence = 1U, .point = {16.25F, 19.25F}};
  REQUIRE(editor.Pointer(pointer).render_changed);
  editor.CaptureRender(description);
  compare_fresh();
  pointer.phase = c::contracts::AnnotationPointerPhase::Update;
  for (const auto point : std::array<c::contracts::AnnotationPoint, 7U>{{{16.5F, 19.5F}, {17.5F, 19.5F}, {16.5F, 20.5F}, {17.5F, 20.5F}, {32.75F, 38.25F}, {16.5F, 19.5F}, {32.75F, 38.25F}}}) {
   pointer.point = point;
   ++pointer.sequence;
   REQUIRE(editor.Pointer(pointer).render_changed);
   editor.CaptureRender(description);
   REQUIRE(description.preview_object == 0U);
   CHECK(description.ObjectAt(0U).box == c::contracts::AnnotationBox{{16.25F, 19.25F}, point});
   compare_fresh();
  }
  pointer.phase = c::contracts::AnnotationPointerPhase::End;
  ++pointer.sequence;
  REQUIRE(editor.Pointer(pointer).render_changed);
  editor.CaptureRender(description);
  const auto finished = compare_fresh();
  CHECK(pixel(finished, 24U, 18U)[3] == 255U);
  REQUIRE(editor.Edit({.value = c::AnnotationUndoEdit{}}).render_changed);
  editor.CaptureRender(description);
  compare_fresh();
  REQUIRE(editor.Edit({.value = c::AnnotationRedoEdit{}}).render_changed);
  editor.CaptureRender(description);
  CHECK(compare_fresh() == finished);
  pointer = {.interaction_id = 2U, .sequence = 1U, .point = {40.25F, 43.25F}};
  REQUIRE(editor.Pointer(pointer).render_changed);
  pointer.phase = c::contracts::AnnotationPointerPhase::Update;
  pointer.point = {40.5F, 43.5F};
  ++pointer.sequence;
  REQUIRE(editor.Pointer(pointer).render_changed);
  editor.CaptureRender(description);
  compare_fresh();
  pointer.phase = c::contracts::AnnotationPointerPhase::Cancel;
  ++pointer.sequence;
  REQUIRE(editor.Pointer(pointer).render_changed);
  editor.CaptureRender(description);
  CHECK(compare_fresh() == finished);
  return c::detail::VisualRuntimeOwner::Notification{[&] { done.set_value({}); }};
 });
 REQUIRE(submitted);
 auto result = done.get_future();
 const auto failure = mmltk::testsupport::await_test_future(result, "native retained annotation raster");
 if (failure) std::rethrow_exception(failure);
 owner.StopAndWait();
}
namespace mmltk::controller {
TEST_CASE("Annotation class admission preserves CBOR non-box content and journal identity", "[annotation][catalog]") {
 namespace document = subsystems::annotation;
 document::AnnotationDocument editor;
 auto scene = test_scene("direct://catalog-roundtrip");
 scene.categories = {{"background"}, {"point-object"}};
 scene.objects = {{.name = contracts::AnnotationText::From("retained point"), .shape = contracts::AnnotationShape::Point, .point = {12, 14}, .category = 1}};
 REQUIRE(editor.Open(scene).outcome == document::DocumentOutcome::Applied);
 const auto before = editor.ui();
 CHECK(editor.Edit({.value = AnnotationCategoryEdit{contracts::AnnotationText::From("background")}}).outcome == document::DocumentOutcome::Rejected);
 // CLEANUP-IGNORE: Atomic rejection and subsequent undo independently restore their own prior category and object state.
 CHECK(editor.ui().scene.categories == before.scene.categories);
 CHECK(editor.ui().scene.objects == before.scene.objects);
 REQUIRE(editor.Edit({.value = AnnotationCategoryEdit{contracts::AnnotationText::From("new-class")}}).outcome == document::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({.value = AnnotationUndoEdit{}}).outcome == document::DocumentOutcome::Applied);
 // CLEANUP-IGNORE: Atomic rejection and subsequent undo independently restore their own prior category and object state.
 CHECK(editor.ui().scene.categories == before.scene.categories);
 CHECK(editor.ui().scene.objects == before.scene.objects);
 REQUIRE(editor.Edit({.value = AnnotationRedoEdit{}}).outcome == document::DocumentOutcome::Applied);
 std::vector<std::byte> bytes;
 REQUIRE(contracts::encode_annotation_persistence(editor.ui(), bytes));
 const auto decoded = mmltk::frameworks::serialization::decode<contracts::AnnotationUiState>(
  {.first = bytes}, {.max_bytes = contracts::kAnnotationUiStateByteBudget, .max_items = contracts::kAnnotationUiStateByteBudget});
 REQUIRE(decoded);
 document::AnnotationDocument reopened;
 REQUIRE(reopened.Open(decoded->scene).outcome == document::DocumentOutcome::Applied);
 CHECK(reopened.ui().scene.categories == editor.ui().scene.categories);
 CHECK(reopened.ui().scene.objects == editor.ui().scene.objects);
 auto invalid = decoded->scene;
 invalid.categories.push_back(invalid.categories.front());
 CHECK(reopened.Open(std::move(invalid)).outcome == document::DocumentOutcome::Rejected);
 CHECK(reopened.ui().scene.objects == editor.ui().scene.objects);
}
TEST_CASE("Original imports restore stored aspect with fractional geometry without source-resolution allocation") {
 auto source = std::make_shared<VisualDocument>();
 source->scene = test_scene("compiled://stretch");
 source->scene.objects.push_back({.name = contracts::AnnotationText::From("fractional"), .shape = contracts::AnnotationShape::Box, .box = {{4.5F, 8.25F}, {24.5F, 28.75F}}});
 VisualFrame frame;
 frame.extent = {32U, 32U};
 frame.content = {0U, 0U, 32U, 32U};
 frame.source_extent = {4000U, 2000U};
 const VisualExtent target{32U, 16U};
 const auto canvas = materialize_visual_document(*source, frame.extent, frame.content, frame.extent);
 CHECK(canvas.frame_width == frame.extent.width);
 CHECK(canvas.frame_height == frame.extent.height);
 const auto imported = materialize_visual_document(*source, frame.extent, frame.content, target);
 CHECK(imported.frame_width == 32U);
 CHECK(imported.frame_height == 16U);
 CHECK(imported.objects.front().box == contracts::AnnotationBox{{4.5F, 4.125F}, {24.5F, 14.375F}});
 source->scene.objects.front().mask.present = true;
 source->mask_bounds = {{{0, 0, 1.0F / 32.0F, 1.0F / 32.0F}}};
 source->read_mask = [](std::size_t, VisualDocument::MaskScratch&) { return [](float x, float y) { return x < 1.0F / 32.0F && y < 1.0F / 32.0F; }; };
 const auto masked = materialize_visual_document(*source, frame.extent, frame.content, target);
 REQUIRE(masked.objects.front().mask.runs.size() == 1U);
 CHECK(masked.objects.front().mask.runs.front() == contracts::AnnotationMaskRun{0U, 0U, 0U});
 frame.content = {0U, 8U, 32U, 16U};
 const auto letterbox = materialize_visual_document(*source, frame.extent, frame.content, target);
 CHECK(letterbox.frame_width == target.width);
 CHECK(letterbox.frame_height == target.height);
}
TEST_CASE("Document materialization bounds empty and sparse mask queries independently of boxes") {
 auto source = std::make_shared<VisualDocument>();
 source->scene = test_scene("compiled://bounded");
 for (unsigned index = 0; index < 3; ++index)
  source->scene.objects.push_back({.name = contracts::AnnotationText::From("object " + std::to_string(index)), .box = {{24.25F, 24.5F}, {30.75F, 31.25F}}, .mask = {.present = index != 2}});
 source->mask_bounds = {{{0, 0, .0625F, .0625F}}, {}, {}};
 std::array<unsigned, 3> calls{};
 source->read_mask = [&calls](std::size_t index, VisualDocument::MaskScratch&) {
  return [&calls, index](float x, float y) {
   ++calls[index];
   return x < .0625F && y < .0625F;
  };
 };
 const auto imported = materialize_visual_document(*source, {32, 32}, {});
 CHECK(calls == std::array<unsigned, 3>{4, 0, 0});
 CHECK(imported.objects[0].mask.runs == std::vector<contracts::AnnotationMaskRun>{{0, 0, 1}, {1, 0, 1}});
 CHECK(imported.objects[1].mask.present);
 CHECK(imported.objects[1].mask.runs.empty());
 CHECK_FALSE(imported.objects[2].mask.present);
 CHECK(imported.objects[0].box == source->scene.objects[0].box);
 calls = {};
 const auto scaled = scale_visual_document(source, {1U, 1U}, {4U, 4U});
 const auto enlarged = materialize_visual_document(*scaled, {128, 128}, {});
 CHECK(calls == std::array<unsigned, 3>{64, 0, 0});
 CHECK(enlarged.objects[0].mask.runs.size() == 8);
 calls = {};
 const auto cropped = materialize_visual_document(*source, {32, 32}, {8, 8, 16, 16}, {32, 16});
 CHECK(calls == std::array<unsigned, 3>{});
 CHECK(cropped.objects[0].mask.runs.empty());
 source->mask_bounds[0][0] = -1;
 CHECK_THROWS_AS(materialize_visual_document(*source, {32, 32}, {}), contracts::InvalidIntentError);
 SECTION("Many source masks retain exact support within the document byte budget") {
  const auto height = GENERATE(128U, 320U);
  source->scene = test_scene("live://many-masks");
  source->scene.objects.resize(1500, {.name = contracts::AnnotationText::From("mask"), .shape = contracts::AnnotationShape::Mask, .mask = {.present = true}});
  source->mask_bounds.assign(source->scene.objects.size(), {0, 0, 1, 1});
  source->read_mask = [height](
                       std::size_t, VisualDocument::MaskScratch&) { return [height](float x, float y) { return x < .125F && static_cast<unsigned>(y * static_cast<float>(height)) % 2 == 0; }; };
  const auto dense = materialize_visual_document(*source, {32, height}, {});
  REQUIRE(dense.objects.size() == source->scene.objects.size());
  for (const auto& object : dense.objects) {
   REQUIRE(object.mask.runs.size() == height / 2);
   for (std::uint16_t row = 0; row < height / 2; ++row) CHECK(object.mask.runs[row] == contracts::AnnotationMaskRun{static_cast<std::uint16_t>(row * 2), 0, 3});
  }
  subsystems::annotation::AnnotationDocument editor;
  REQUIRE(editor.Open(dense).outcome == subsystems::annotation::DocumentOutcome::Applied);
  for (std::size_t index = 0; index < dense.objects.size(); ++index) CHECK(editor.ui().scene.objects[index].mask.runs == dense.objects[index].mask.runs);
  std::vector<std::byte> encoded;
  REQUIRE(contracts::encode_annotation_persistence(editor.ui(), encoded));
  const auto decoded = contracts::decode_annotation_persistence(encoded);
  REQUIRE(decoded);
  CHECK(decoded->scene.objects == editor.ui().scene.objects);
 }
}
TEST_CASE("Training object identities carry distinct origins through equal shapes and every history direction") {
 namespace doc = subsystems::annotation;
 using Applied = doc::DocumentOutcome;
 doc::AnnotationDocument editor;
 auto scene = test_scene("live://paired");
 scene.categories.push_back({"corrected"});
 scene.objects.assign(2, contracts::AnnotationObject{.name = contracts::AnnotationText::From("object"), .box = {{1, 1}, {8, 8}}});
 const std::array<backend::media::live::LiveCandidateOrigin, 2> origins{{{{4, 7}, 3, {0, 1}}, {{4, 7}, 3, {0, 2}}}};
 REQUIRE(editor.Open(scene, origins).outcome == Applied::Applied);
 const auto first = editor.identities()[0].object, second = editor.identities()[1].object;
 REQUIRE(first != second);
 const auto edit = [&](auto value) { REQUIRE(editor.Edit({value}).outcome == Applied::Applied); };
 const auto original_editor = editor.ui().editor;
 const auto revision = editor.ui().document_revision;
 edit(AnnotationMoveObjectEdit{second, 0});
 CHECK(editor.ui().scene.objects == scene.objects);
 CHECK(editor.ui().editor == original_editor);
 CHECK(editor.ui().document_revision == revision + 1U);
 CHECK(editor.identities()[0].candidate == origins[1]);
 edit(AnnotationUndoEdit{});
 CHECK(editor.identities()[0].object == first);
 CHECK(editor.identities()[1].object == second);
 edit(AnnotationObjectEdit{1});
 edit(AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::Duplicate});
 const auto duplicate = editor.identities()[2];
 CHECK(duplicate.object != second);
 CHECK(duplicate.candidate == origins[1]);
 edit(AnnotationMoveObjectEdit{duplicate.object, 0});
 CHECK(editor.identities()[0] == duplicate);
 CHECK(editor.identities()[1].candidate == origins[0]);
 edit(AnnotationSelectedObjectEdit{1, true});
 edit(AnnotationSidebarEdit{contracts::AnnotationSidebarCommand::Delete});
 CHECK(editor.identities()[0].object == first);
 edit(AnnotationUndoEdit{});
 CHECK(editor.identities()[0] == duplicate);
 CHECK(editor.ui().scene.objects[0].category == 1);
 edit(AnnotationRedoEdit{});
 edit(AnnotationObjectEdit{0});
 const auto before = editor.ui();
 CHECK(editor.ApplyMask(AnnotationMaskApplication::Replace, second, {{0, 1, 1}}).outcome == Applied::Rejected);
 CHECK(editor.ui() == before);
 const std::array<backend::data::RLEPair, 1> linear{{{62, 5}}};
 auto rows = split_selection_rows(linear, 64, 64);
 CHECK(rows == std::vector<contracts::AnnotationMaskRun>{{0, 62, 63}, {1, 0, 2}});
 REQUIRE(editor.ApplyMask(AnnotationMaskApplication::Replace, first, rows).outcome == Applied::Applied);
 CHECK(editor.identities()[0].candidate == origins[0]);
 edit(AnnotationUndoEdit{});
 CHECK(editor.ui().scene.objects[0] == scene.objects[0]);
 edit(AnnotationRedoEdit{});
 CHECK(editor.ui().scene.objects[0].mask.runs == rows);
 REQUIRE(editor.ApplyMask(AnnotationMaskApplication::Create, first, rows).outcome == Applied::Applied);
 CHECK_FALSE(editor.identities().back().candidate);
 CHECK(editor.identities()[1].candidate == origins[1]);
}
TEST_CASE("Annotation reorder history preserves mask storage, selected elements and candidate origins") {
 namespace doc = subsystems::annotation;
 const bool skeleton = GENERATE(false, true);
 auto scene = test_scene("live://reorder-history");
 contracts::AnnotationObject mask{
  .name = contracts::AnnotationText::From("object"), .shape = contracts::AnnotationShape::Mask, .box = {{1, 1}, {12, 12}}, .mask = {.runs = {{3, 2, 10}, {4, 2, 10}}, .present = true}
 };
 auto selected = mask;
 if (skeleton) {
  selected.shape = contracts::AnnotationShape::Skeleton;
  selected.skeleton_nodes = {{"nose", {2, 2}}, {"tail", {8, 8}}};
 } else {
  selected.shape = contracts::AnnotationShape::Spline;
  selected.spline_knots = {{{2, 2}}, {{8, 8}}};
 }
 scene.objects = {mask, selected, mask};
 const std::array<backend::media::live::LiveCandidateOrigin, 3> origins{{{{4, 7}, 3, {0, 0}}, {{4, 7}, 3, {0, 1}}, {{4, 7}, 3, {0, 2}}}};
 doc::AnnotationDocument editor;
 REQUIRE(editor.Open(scene, origins).outcome == doc::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({AnnotationObjectEdit{1}}).outcome == doc::DocumentOutcome::Applied);
 const AnnotationEdit select_element = skeleton ? AnnotationEdit{AnnotationSkeletonEdit{1}} : AnnotationEdit{AnnotationSplineEdit{1}};
 REQUIRE(editor.Edit(select_element).outcome == doc::DocumentOutcome::Applied);
 REQUIRE((skeleton ? editor.ui().editor.selected_skeleton_joint : editor.ui().editor.selected_spline_segment) == 1U);
 mmltk::testsupport::ScopedTempDir directory{"annotation-reorder"};
 REQUIRE(editor.Save((directory.path() / "document.cbor").string()).outcome == doc::DocumentOutcome::Applied);
 const auto saved = editor.ui().saved_revision;
 REQUIRE(saved == editor.ui().document_revision);
 AnnotationRenderState held;
 editor.CaptureRender(held);
 const auto initial_identities = *held.identities;
 REQUIRE(initial_identities.size() == origins.size());
 REQUIRE(initial_identities[0].object != initial_identities[2].object);
 REQUIRE(initial_identities[1].elements.size() == 2U);
 std::array<const contracts::AnnotationMaskRun*, 3> mask_storage{};
 for (std::size_t i = 0; i < origins.size(); ++i) {
  REQUIRE(initial_identities[i].candidate == origins[i]);
  mask_storage[i] = editor.ui().scene.objects[i].mask.runs.data();
 }
 const auto commit = [&](AnnotationEdit edit) {
  const auto& ui = editor.ui();
  const auto document_revision = ui.document_revision, scene_revision = ui.scene_revision, interaction_revision = ui.interaction_revision;
  const auto result = editor.Edit(edit);
  REQUIRE(result.outcome == doc::DocumentOutcome::Applied);
  CHECK(result.render_changed);
  CHECK(ui.document_revision == document_revision + 1U);
  CHECK(ui.scene_revision == scene_revision + 1U);
  CHECK(ui.interaction_revision == interaction_revision + 1U);
  CHECK(ui.saved_revision == saved);
  CHECK(ui.save_status == contracts::AnnotationSaveStatus::Idle);
 };
 using Order = std::array<std::uint16_t, 3>;
 constexpr std::array<Order, 3> orders{{{0, 1, 2}, {1, 2, 0}, {2, 0, 1}}};
 const auto check_order = [&](unsigned step) {
  CAPTURE(step);
  const auto& order = orders[(step <= 16U ? step : 32U - step) % orders.size()];
  REQUIRE(editor.ui().scene.objects.size() == order.size());
  REQUIRE(editor.identities().size() == order.size());
  auto facts = held.editor;
  for (std::uint16_t i = 0; i < order.size(); ++i) {
   const auto original = order[i];
   CHECK(editor.ui().scene.objects[i] == scene.objects[original]);
   CHECK(editor.ui().scene.objects[i].mask.runs.data() == mask_storage[original]);
   CHECK(editor.identities()[i] == initial_identities[original]);
   if (original == 1U) facts.selected_object = i;
  }
  CHECK(editor.ui().editor == facts);
  CHECK(held.scene->document.revision == saved);
  CHECK(held.scene->objects == scene.objects);
  CHECK(*held.identities == initial_identities);
 };
 for (unsigned step = 1; step <= 32U; ++step) {
  const bool forward = step <= 16U;
  const auto moved = editor.identities()[forward ? 0 : 2].object;
  commit({AnnotationMoveObjectEdit{moved, static_cast<std::uint16_t>(forward ? 2 : 0)}});
  check_order(step);
 }
 for (unsigned step = 32; step > 0; --step) {
  commit({AnnotationUndoEdit{}});
  check_order(step - 1U);
 }
 CHECK_FALSE(editor.ui().can_undo);
 REQUIRE(editor.ui().can_redo);
 const auto before = editor.ui();
 const auto id = initial_identities[0].object;
 const auto same = editor.Edit({AnnotationMoveObjectEdit{id, 0}});
 CHECK(same.outcome == doc::DocumentOutcome::Applied);
 CHECK_FALSE(same.render_changed);
 CHECK(editor.ui() == before);
 for (const auto invalid : {AnnotationMoveObjectEdit{id, 3}, AnnotationMoveObjectEdit{0, 1}}) {
  const auto result = editor.Edit({invalid});
  CHECK(result.outcome == doc::DocumentOutcome::Rejected);
  CHECK_FALSE(result.render_changed);
  CHECK(editor.ui() == before);
 }
 for (unsigned step = 1; step <= 32U; ++step) {
  commit({AnnotationRedoEdit{}});
  check_order(step);
 }
 CHECK_FALSE(editor.ui().can_redo);
 commit({AnnotationMoveObjectEdit{id, 2}});
 check_order(1);
 AnnotationRenderState reordered;
 editor.CaptureRender(reordered);
 commit({AnnotationSceneEdit{}});
 CHECK(editor.ui().scene.objects.empty());
 CHECK(editor.identities().empty());
 CHECK_FALSE(editor.ui().editor.selected_object);
 commit({AnnotationUndoEdit{}});
 CHECK(editor.ui().scene.objects == reordered.scene->objects);
 CHECK(std::ranges::equal(editor.identities(), *reordered.identities));
 CHECK(editor.ui().editor == reordered.editor);
 CHECK(held.scene->objects == scene.objects);
 CHECK(*held.identities == initial_identities);
}
TEST_CASE("Assist Add and Subtract edit a named skeleton in one history entry and preserve other objects") {
 auto scene = test_scene("live://skeleton-selection");
 scene.objects.push_back(
  {.name = contracts::AnnotationText::From("skeleton"),
   .shape = contracts::AnnotationShape::Skeleton,
   .box = {{1, 1}, {8, 8}},
   .skeleton_nodes = {{"nose", {2, 3}, backend::data::catalog::KeypointVisibility::Visible}}});
 scene.objects.push_back({.name = contracts::AnnotationText::From("box"), .box = {{8, 8}, {10, 10}}});
 subsystems::annotation::AnnotationDocument editor;
 open_and_select_first(editor, scene);
 const auto target = editor.identities()[0].object;
 const auto apply = [&](AnnotationMaskApplication mode, std::vector<contracts::AnnotationMaskRun> rows) {
  const auto revision = editor.ui().document_revision;
  REQUIRE(editor.ApplyMask(mode, target, std::move(rows)).outcome == subsystems::annotation::DocumentOutcome::Applied);
  CHECK(editor.ui().document_revision == revision + 1);
  CHECK(editor.ui().scene.objects[0].skeleton_nodes == scene.objects[0].skeleton_nodes);
  CHECK(editor.ui().scene.objects[0].shape == contracts::AnnotationShape::Skeleton);
  CHECK(editor.ui().scene.objects[1] == scene.objects[1]);
 };
 apply(AnnotationMaskApplication::Replace, {{1, 2, 5}});
 apply(AnnotationMaskApplication::Add, {{1, 4, 9}, {3, 1, 1}});
 const auto added = editor.ui().scene.objects[0];
 CHECK(added.mask.runs == std::vector<contracts::AnnotationMaskRun>{{1, 2, 9}, {3, 1, 1}});
 apply(AnnotationMaskApplication::Subtract, {{1, 4, 8}, {3, 0, 3}});
 const auto removed = editor.ui().scene.objects[0];
 CHECK(removed.mask.runs == std::vector<contracts::AnnotationMaskRun>{{1, 2, 3}, {1, 9, 9}});
 REQUIRE(editor.Edit({AnnotationUndoEdit{}}).outcome == subsystems::annotation::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects[0] == added);
 REQUIRE(editor.Edit({AnnotationRedoEdit{}}).outcome == subsystems::annotation::DocumentOutcome::Applied);
 CHECK(editor.ui().scene.objects[0] == removed);
 apply(AnnotationMaskApplication::Replace, {});
 CHECK(editor.ui().scene.objects[0].mask.present);
 CHECK(editor.ui().scene.objects[0].box == removed.box);
}
TEST_CASE("Assist composes authored contour support and journals the selected subelement across Create") {
 namespace doc = subsystems::annotation;
 const bool skeleton = GENERATE(false, true);
 auto scene = test_scene("live://authored-support");
 if (skeleton)
  scene.objects.push_back({.name = contracts::AnnotationText::From("object"), .shape = contracts::AnnotationShape::Skeleton, .box = {{1, 1}, {7, 7}}, .skeleton_nodes = {{"joint", {1, 1}}}});
 else
  scene.objects.push_back(
   {.name = contracts::AnnotationText::From("object"), .shape = contracts::AnnotationShape::Spline, .spline_knots = {{{1, 1}}, {{5, 1}}, {{5, 5}}, {{1, 5}}}, .spline_closed = true});
 const std::array<backend::media::live::LiveCandidateOrigin, 1> origin{{{{2, 1}, 3, {0, 0}}}};
 doc::AnnotationDocument editor;
 REQUIRE(editor.Open(scene, origin).outcome == doc::DocumentOutcome::Applied);
 const auto edit = [&](auto command) { REQUIRE(editor.Edit({command}).outcome == doc::DocumentOutcome::Applied); };
 edit(AnnotationObjectEdit{0});
 if (skeleton)
  edit(AnnotationSkeletonEdit{0});
 else
  edit(AnnotationSplineEdit{0});
 const auto id = editor.identities()[0].object;
 if (!skeleton) {
  const auto operation = GENERATE(AnnotationMaskApplication::Add, AnnotationMaskApplication::Subtract);
  REQUIRE(
   editor.ApplyMask(operation, id, operation == AnnotationMaskApplication::Add ? std::vector<contracts::AnnotationMaskRun>{{6, 1, 1}} : std::vector<contracts::AnnotationMaskRun>{{2, 3, 3}}).outcome ==
   doc::DocumentOutcome::Applied);
  const auto& derived = editor.ui().scene.objects[0].mask;
  REQUIRE(derived.present);
  if (operation == AnnotationMaskApplication::Add)
   CHECK(derived.runs == std::vector<contracts::AnnotationMaskRun>{{1, 1, 4}, {2, 1, 4}, {3, 1, 4}, {4, 1, 4}, {6, 1, 1}});
  else
   CHECK(derived.runs == std::vector<contracts::AnnotationMaskRun>{{1, 1, 4}, {2, 1, 2}, {2, 4, 4}, {3, 1, 4}, {4, 1, 4}});
  edit(AnnotationUndoEdit{});
  CHECK(editor.ui().scene.objects[0] == scene.objects[0]);
 }
 const auto before = editor.ui().editor;
 REQUIRE(editor.ApplyMask(AnnotationMaskApplication::Create, id, {{3, 3, 3}}).outcome == doc::DocumentOutcome::Applied);
 const auto manual = editor.identities()[1];
 CHECK_FALSE(manual.candidate);
 CHECK_FALSE(editor.ui().editor.selected_spline_segment);
 CHECK_FALSE(editor.ui().editor.selected_skeleton_joint);
 edit(AnnotationUndoEdit{});
 CHECK(editor.ui().editor == before);
 CHECK(editor.identities()[0].candidate == origin[0]);
 edit(AnnotationRedoEdit{});
 CHECK(editor.identities()[1] == manual);
 CHECK(editor.ui().editor.selected_object == 1);
}
TEST_CASE("Selection capacity is checked after row splitting and across the prospective document") {
 namespace doc = subsystems::annotation;
 constexpr std::size_t remaining_rows = 1024;
 const std::array<backend::data::RLEPair, 1> whole{{{0, remaining_rows + 1}}};
 CHECK_THROWS_AS(split_selection_rows(whole, 1, UINT16_MAX, remaining_rows), std::length_error);
 auto scene = test_scene("live://row-capacity");
 scene.frame_width = 512;
 scene.frame_height = static_cast<std::uint16_t>(contracts::kAnnotationMaskRunCapacity / 256);
 contracts::AnnotationObject occupied;
 occupied.name = contracts::AnnotationText::From("occupied");
 occupied.shape = contracts::AnnotationShape::Mask;
 occupied.mask.present = true;
 for (std::uint16_t y = 0; y < scene.frame_height; ++y)
  for (std::uint16_t x = 0; x < 512; x += 2) occupied.mask.runs.push_back({y, x, x});
 REQUIRE(occupied.mask.runs.size() == contracts::kAnnotationMaskRunCapacity);
 scene.objects.push_back(std::move(occupied));
 scene.objects.push_back({.name = contracts::AnnotationText::From("target"), .box = {{1, 1}, {4, 4}}});
 doc::AnnotationDocument editor;
 REQUIRE(editor.Open(scene).outcome == doc::DocumentOutcome::Applied);
 REQUIRE(editor.Edit({AnnotationObjectEdit{1}}).outcome == doc::DocumentOutcome::Applied);
 const auto original = editor.ui();
 CHECK(editor.ApplyMask(AnnotationMaskApplication::Replace, editor.identities()[1].object, {{2, 1, 2}}).outcome == doc::DocumentOutcome::Capacity);
 CHECK(editor.ui() == original);
 CHECK(editor.ApplyMask(AnnotationMaskApplication::Create, editor.identities()[1].object, {}).outcome == doc::DocumentOutcome::Rejected);
 CHECK(editor.ui() == original);
}
}  // namespace mmltk::controller
