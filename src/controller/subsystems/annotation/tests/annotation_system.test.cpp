#include <new>
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "support/annotation_system_fixture.h"
#include "controller/subsystems/explore/tests/support/explore_system_fixture.h"
#include "controller/presentation/tests/support/visual_system_fixture.h"
#include "controller/subsystems/annotation/annotation_system.h"
#include "controller/subsystems/explore/explore_system.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include "frameworks/gpu/tests/fake_image_backend.h"
#include "test_support/image_test_utils.hpp"
#include "support/annotation_test_utils.hpp"
#include "controller/subsystems/annotation/detail/annotation_render_state.h"
#include "controller/presentation/runtime/workspace_input.h"
#include "frameworks/gpu/image/image_workspace.h"
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// CLEANUP-IGNORE: Namespace and using declarations provide test-local names; the fixture algorithms already have shared owners.
namespace mmltk::controller {
namespace {
namespace test = mmltk::testsupport;
using namespace visual_test_support;
using mmltk::frameworks::gpu::test_support::FakeImageBackend;
using mmltk::frameworks::gpu::test_support::RuntimeFactory;
using mmltk::testsupport::TestNotification;
using namespace std::chrono_literals;

struct AnnotationRenderHold final {
  std::shared_ptr<AnnotationRenderProbe> probe = std::make_shared<AnnotationRenderProbe>();
  std::shared_ptr<MutationCommitProbe> hold = std::make_shared<MutationCommitProbe>();
  std::future<void> entered = hold->committed.get_future();
};

struct AnnotationInput final {
  std::shared_ptr<FakeImageBackend> backend = std::make_shared<FakeImageBackend>();
  OpenedExplore source{backend, {32U, 32U}};
};

struct AnnotationFixture final {
  AnnotationInput input;
  TestNotification events;
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(input.backend),
                              borrow_exactly_from(input.source.system()),
                              {},
                              events.sink(),
                              test::annotation_render_evidence()};
};

auto settle_annotation_on_exit(AnnotationSystem& annotation, std::promise<void>& release) {
  return test::ScopedTestCleanup{[&annotation, &release] {
    test::release_test_promise(release);
    annotation.Shutdown();
  }};
}

void complete_annotation_box_drag(AnnotationSystem& annotation, TestNotification& events,
                                  std::uint64_t peer) {
  // CLEANUP-IGNORE: The box-drag oracle owns its edit receipt; browser-host gesture routing has a separate interaction boundary.
  const auto edit = test::edit_annotation(
      annotation, events, {.edit = {.value = AnnotationToolEdit{contracts::AnnotationTool::Box}}});
  const auto before = annotation.snapshot().ui;
  annotation.Input(
      test::annotation_mouse(annotation, peer, WorkspaceMouseKind::Press, {1.25F, 2.5F}));
  annotation.Input(
      test::annotation_mouse(annotation, peer, WorkspaceMouseKind::Motion, {10.75F, 12.125F}));
  auto release = test::annotation_mouse(annotation, peer, WorkspaceMouseKind::Release, {});
  release.point.reset();  // An outside release commits the last accepted motion.
  annotation.Input(release);
  REQUIRE(events.Wait(
      [&] { return annotation.snapshot().ui.document_revision > before.document_revision; }));
  const auto after = annotation.snapshot().ui;
  REQUIRE(after.scene.objects.size() == before.scene.objects.size() + 1U);
  CHECK(after.scene.objects.back().box ==
        contracts::AnnotationBox{{1.25F, 2.5F}, {10.75F, 12.125F}});
  CHECK(after.can_undo);
}

std::shared_ptr<VisualDocument> annotation_mask_document(std::string_view resource) {
  auto document = std::make_shared<VisualDocument>();
  document->scene.document = contracts::WorkspaceResource::From(resource, 1U);
  document->scene.categories = {{.value = "object"}};
  document->scene.objects = {{.name = contracts::AnnotationText::From("mask"),
                              .shape = contracts::AnnotationShape::Mask,
                              .box = {{1, 1}, {16, 16}}}};
  return document;
}

TEST_CASE(
    "Annotation imports the ordinary paired document and retains receiver pixels after source "
    "release") {
  auto backend = std::make_shared<FakeImageBackend>();
  std::optional<MutableVisualSource> source(std::in_place, backend, VisualExtent{16U, 16U}, 37U);
  auto document = annotation_mask_document("validation://sample");
  document->scene.categories[0].value = "ground truth";
  document->scene.objects[0].mask.present = true;
  document->mask_bounds = {{{0.25F, 0.25F, 0.5F, 0.5F}}};
  document->read_mask = [](std::size_t object, VisualDocument::MaskScratch&) {
    return [object](float x, float y) {
      return object == 0U && x >= 0.25F && x < 0.5F && y >= 0.25F && y < 0.5F;
    };
  };
  auto frame = source->frame();
  frame.source.kind = GENERATE(PresentationSourceKind::Validation, PresentationSourceKind::Live);
  std::atomic_uint exact_reads{}, training_reads{};
  HeldVisualTrainingBorrower held;
  if (frame.source.kind == PresentationSourceKind::Live && GENERATE(false, true)) {
    held = [&](const VisualFrame&) {
      ++training_reads;
      return VisualTrainingDocumentRead{};
    };
  }
  TestNotification events;
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend),
                              [&](const VisualFrame& requested) {
                                ++exact_reads;
                                if (!source || requested != frame)
                                  return VisualDocumentRead{};
                                auto result = source->BorrowExact(source->frame());
                                result.document = document;
                                return result;
                              },
                              std::move(held),
                              events.sink(),
                              test::annotation_render_evidence()};
  test::open_annotation(annotation, events, frame);
  REQUIRE(exact_reads.load() == 1);
  CHECK(training_reads.load() == 0);
  CHECK_FALSE(annotation.snapshot().training_source);
  const auto scene = annotation.snapshot().ui.scene;
  REQUIRE(scene.objects.size() == 1U);
  CHECK(scene.categories[0].value == "ground truth");
  REQUIRE(scene.objects[0].mask.runs.size() == 4U);
  CHECK(scene.objects[0].mask.runs.front() == contracts::AnnotationMaskRun{4U, 4U, 7U});
  source.reset();
  document.reset();
  // CLEANUP-IGNORE: Different systems borrow their retained products before independent pixel, extent and semantic assertions.
  auto owned = annotation.BorrowFrame();
  test::require_layered_image(owned);
  CHECK(*reinterpret_cast<const std::uint8_t*>(owned.plane(0U).plane().data) == 37U);
  const auto rendered = annotation.snapshot().frame;
  const std::array planes{owned.plane(0U).plane(), owned.plane(1U).plane()};
  owned = {};
  const contracts::AnnotationSceneContent blank{
    .document = contracts::WorkspaceResource::From("direct://annotation", rendered.revision),
    .categories = {{.value = "object"}},
  };
  std::uint64_t previous_meaning = 0U;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const auto read = annotation.BorrowDocument(rendered);
    REQUIRE(read.valid());
    REQUIRE(read.pixels.plane_count() == planes.size());
    for (std::size_t i = 0; i < planes.size(); ++i) {
      const auto& plane = read.pixels.plane(i);
      CHECK(plane.revision() == rendered.revision);
      CHECK(plane.plane().allocation == planes[i].allocation);
      CHECK(plane.plane().descriptor == planes[i].descriptor);
      CHECK(plane.plane().data == planes[i].data);
    }
    CHECK(read.document->scene == blank);
    CHECK(read.document->mask_bounds.empty());
    CHECK_FALSE(read.document->read_mask);
    CHECK_FALSE(read.image_metadata);
    const auto facts = read.document->facts();
    CHECK(facts.valid());
    CHECK(facts.meaning_identity != previous_meaning);
    previous_meaning = facts.meaning_identity;
  }
  auto mismatch = rendered;
  ++mismatch.extent.width;
  CHECK_FALSE(annotation.BorrowDocument(mismatch).valid());
  mismatch = rendered;
  ++mismatch.source.instance;
  CHECK_FALSE(annotation.BorrowDocument(mismatch).valid());
  mismatch = rendered;
  mismatch.source.kind = frame.source.kind;
  CHECK_FALSE(annotation.BorrowDocument(mismatch).valid());
  CHECK_FALSE(annotation.BorrowDocument({}).valid());
  CHECK(annotation.snapshot().ui.scene == scene);
  static_cast<void>(hold_annotation_frame(annotation, events, contracts::AnnotationTool::Box));
  const auto updated = annotation.snapshot().frame;
  REQUIRE(updated.revision > rendered.revision);
  CHECK_FALSE(annotation.BorrowDocument(rendered).valid());
  CHECK(annotation.BorrowDocument(updated).valid());
}

TEST_CASE("Annotation profiles open with the complete ordered class palette") {
  namespace rf = mmltk::backend::models::rfdetr;
  auto [input, events, annotation] = AnnotationFixture{};
  auto& source = input.source;
  for (const auto& profile : rf::learning_profiles().profiles) {
    auto request = test::test_annotation_open(source.system().snapshot().frame);
    request.learning_profile = profile.key;
    const auto epoch = annotation.snapshot().input_document_epoch;
    static_cast<void>(annotation.Open(request));
    const auto scene = await_visual_snapshot(annotation, events, [&](const auto& state) {
                         return state.input_document_epoch != epoch && state.ready;
                       }).ui.scene;
    REQUIRE(scene.categories.size() == profile.classes.size());
    CHECK(scene.palette.size() == profile.classes.size());
    for (std::size_t i = 0; i < profile.classes.size(); ++i)
      CHECK(scene.categories[i].value == profile.classes[i]);
  }
}

TEST_CASE("Annotation peer closure orders accepted input before replacement gestures") {
  auto [input, events, annotation] = AnnotationFixture{};
  auto& source = input.source;
  test::open_annotation(annotation, events, source.system().snapshot().frame);
  auto edited =
      annotation.Edit({.edit = {.value = AnnotationToolEdit{contracts::AnnotationTool::Box}}});
  test::await_annotation_command(annotation, events, edited.revision);
  annotation.SetInputPeer(1U);
  const auto before = annotation.snapshot().ui.scene.objects.size();
  const auto mouse = [&](std::uint64_t peer, WorkspaceMouseKind kind, WorkspacePoint point) {
    annotation.Input(test::annotation_mouse(annotation, peer, kind, point));
  };
  mouse(1U, WorkspaceMouseKind::Press, {2, 3});
  mouse(1U, WorkspaceMouseKind::Motion, {4, 5});
  annotation.PeerClosed();
  annotation.SetInputPeer(2U);
  mouse(2U, WorkspaceMouseKind::Press, {6, 7});
  mouse(2U, WorkspaceMouseKind::Release, {8, 9});
  REQUIRE(
      events.Wait([&] { return annotation.snapshot().ui.scene.objects.size() == before + 1U; }));
  CHECK(annotation.snapshot().ui.scene.objects.back().box ==
        contracts::AnnotationBox{{6, 7}, {8, 9}});
  CHECK(annotation.snapshot().ready);
}

// CLEANUP-IGNORE: Annotation receiver-copy rejection and Upscale high-water publication are distinct system tests.
TEST_CASE("Annotation renderer failure retires resources and allows source restart") {
  auto [backend, source] = AnnotationInput{};
  auto probe = std::make_shared<AnnotationRenderProbe>();
  TestNotification events;
  std::atomic_uint64_t failures{0U};
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend, probe),
                              borrow_exactly_from(source.system()),
                              {},
                              [&](AnnotationSystem::event_type event) {
                                if (std::holds_alternative<AnnotationFailed>(event))
                                  ++failures;
                                events.notify();
                              },
                              test::annotation_render_evidence()};
  probe->fail_open = true;
  static_cast<void>(annotation.Open(test::test_annotation_open(source.system().snapshot().frame)));
  // CLEANUP-IGNORE: Different visual owners report different failures; the wait and readiness assertion are independent system outcomes.
  REQUIRE(events.Wait([&] { return failures.load() == 1U; }));
  CHECK_FALSE(annotation.snapshot().ready);
  CHECK_FALSE(annotation.BorrowFrame().valid());
  test::open_annotation(annotation, events, source.system().snapshot().frame);
  const auto committed = annotation.snapshot().ui;
  test::press_annotation_right(annotation, 1U, {3, 4});
  probe->fail_render = true;
  static_cast<void>(
      annotation.Edit({.edit = {.value = AnnotationToolEdit{contracts::AnnotationTool::Box}}}));
  REQUIRE(events.Wait([&] { return failures.load() == 2U; }));
  CHECK_FALSE(annotation.snapshot().ready);
  CHECK_FALSE(annotation.BorrowFrame().valid());
  CHECK(annotation.snapshot().ui.document_revision >= committed.document_revision);
  test::open_annotation(annotation, events, source.system().snapshot().frame);
  complete_annotation_box_drag(annotation, events, 1U);
  CHECK(failures.load() == 2U);
}

TEST_CASE(
    "Annotation unavailable source settles ordered input and commands before queued Open "
    "recovery") {
  const auto tool =
      GENERATE(contracts::AnnotationTool::Box, contracts::AnnotationTool::ColorSample);
  const bool request_stop = GENERATE(false, true);
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {32U, 32U}};
  auto semantic = annotation_mask_document("test://unavailable-source");
  AnnotationRenderHold render;
  TestNotification events;
  std::mutex observations_mutex;
  std::vector<AnnotationFailed> failures;
  std::vector<std::uint64_t> failure_render_counts;
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend, render.probe),
                              source.WithDocument(semantic),
                              {},
                              [&](AnnotationSystem::event_type event) {
                                if (const auto* failure = std::get_if<AnnotationFailed>(&event)) {
                                  std::scoped_lock lock(observations_mutex);
                                  failures.push_back(*failure);
                                  failure_render_counts.push_back(render.probe->calls.load());
                                }
                                events.notify();
                              },
                              test::annotation_render_evidence()};
  auto release = settle_annotation_on_exit(annotation, render.hold->release);
  test::open_annotation(annotation, events, source.frame());
  annotation.SetInputPeer(1U);
  auto command =
      annotation.Edit({.edit = {.value = AnnotationCategoryEdit{
                                  contracts::AnnotationText::From("retained history")}}});
  test::await_annotation_command(annotation, events, command.revision);
  command = annotation.Edit({.edit = {.value = AnnotationObjectEdit{0U}}});
  test::await_annotation_command(annotation, events, command.revision);
  auto retained = hold_annotation_frame(annotation, events, tool);
  const auto prior = annotation.snapshot();
  REQUIRE(prior.ui.can_undo);
  const auto rendered = render.probe->calls.load();
  {
    std::scoped_lock lock(render.probe->mutex);
    render.probe->open_hold = render.hold;
  }
  render.probe->fail_open = true;
  static_cast<void>(annotation.Open(test::test_annotation_open(source.frame())));
  REQUIRE(render.entered.wait_for(2s) == std::future_status::ready);
  for (const auto kind :
       {WorkspaceMouseKind::Press, WorkspaceMouseKind::Motion, WorkspaceMouseKind::Release})
    annotation.Input(test::annotation_mouse(annotation, 1U, kind, {4.25F, 5.125F}));
  // Empty and passive captures share admission without manufacturing edits.
  for (const auto entry : mmltk::frameworks::reflection::enum_entries<WorkspaceMouseKind>()) {
    auto mouse = test::annotation_mouse(annotation, 1U, entry.value, {});
    mouse.point.reset();
    annotation.Input(mouse);
  }
  command = annotation.Edit({.edit = {.value = AnnotationUndoEdit{}}});
  CHECK(command.busy);
  test::ScopedTempDir saved{"mmltk-annotation-source-readiness"};
  const auto destination = saved / "annotation.cbor";
  CHECK(annotation.Save({.destination = destination.string()}).busy);
  CHECK(annotation.snapshot().ui.save_generation == prior.ui.save_generation);
  CHECK(annotation.Open(test::test_annotation_open(source.frame())).busy);
  if (request_stop)
    CHECK(annotation.Stop().cancellation_requested);
  render.hold->release.set_value();
  REQUIRE(events.Wait([&] {
    const auto state = annotation.snapshot();
    return state.ready && !state.busy &&
           state.input_document_epoch == prior.input_document_epoch + 1U;
  }));
  {
    std::scoped_lock lock(observations_mutex);
    REQUIRE(failures.size() == 4U);
    CHECK(failures.front().detail == "deterministic source preparation failure");
    for (std::size_t index = 0U; index != failures.size(); ++index) {
      CHECK_FALSE(failures[index].snapshot.ready);
      CHECK(failures[index].snapshot.busy);
      CHECK_FALSE(failures[index].snapshot.cancellation_requested);
      CHECK(failures[index].snapshot.ui == prior.ui);
      CHECK(failure_render_counts[index] == rendered);
      if (index != 0U)
        CHECK(failures[index].detail == "Annotation source image is unavailable");
    }
  }
  const auto shown = annotation.ImageSnapshot(annotation.snapshot().frame);
  REQUIRE(shown);
  CHECK(shown->input_document_epoch == prior.input_document_epoch);
  CHECK_FALSE(std::filesystem::exists(destination));
  CHECK(render.probe->samples.load() == 0U);
  REQUIRE(retained.valid());
  retained = {};
  REQUIRE(events.Wait([&] {
    const auto recovered = annotation.ImageSnapshot(annotation.snapshot().frame);
    return recovered && recovered->input_document_epoch == prior.input_document_epoch + 1U;
  }));
  complete_annotation_box_drag(annotation, events, 1U);
  command = annotation.Save({.destination = destination.string()});
  test::await_annotation_saved(annotation, events, command.revision);
  CHECK(annotation.snapshot().ui.save_generation > 0U);
  CHECK(std::filesystem::exists(destination));
}

TEST_CASE(
    "Annotation rejects an unavailable or oversized incoming document and retains its editor and "
    "pixels") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {512U, 256U}};
  auto rejected_document = std::make_shared<VisualDocument>();
  rejected_document->scene.document = contracts::WorkspaceResource::From("test://oversized", 1U);
  rejected_document->scene.categories = {{.value = "object"}};
  SECTION("object capacity") {
    rejected_document->scene.objects.resize(contracts::kAnnotationObjectCapacity + 1U);
  }
  SECTION("materialized mask capacity") {
    rejected_document->scene.objects.push_back({.shape = contracts::AnnotationShape::Mask,
                                                .box = {{0.0F, 0.0F}, {512.0F, 256.0F}},
                                                .mask = {.present = true}});
    rejected_document->mask_bounds.resize(rejected_document->scene.objects.size(), {0, 0, 1, 1});
    rejected_document->read_mask = [](std::size_t, VisualDocument::MaskScratch&) {
      return [](float x, float) {
        return static_cast<unsigned>(x * 512.0F) % 2U == 0U;
      };
    };
  }
  SECTION("source mask cannot materialize") {
    rejected_document->scene.objects.push_back({.shape = contracts::AnnotationShape::Mask,
                                                .box = {{0.0F, 0.0F}, {1.0F, 1.0F}},
                                                .mask = {.present = true}});
    rejected_document->mask_bounds.resize(1, {0, 0, 1, 1});
    SECTION("scratch capacity refused") {
      rejected_document->read_mask =
          [](std::size_t, VisualDocument::MaskScratch&) -> VisualDocument::MaskSampler {
        throw std::bad_alloc{};
      };
    }
    SECTION("unavailable") {
      rejected_document->read_mask =
          [](std::size_t, VisualDocument::MaskScratch&) -> VisualDocument::MaskSampler {
        return {};
      };
    }
  }
  bool reject_incoming = false;
  TestNotification events;
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend),
                              [&](const VisualFrame& frame) {
                                auto borrowed = source.BorrowExact(frame);
                                if (reject_incoming)
                                  borrowed.document = rejected_document;
                                return borrowed;
                              },
                              {},
                              events.sink(),
                              test::annotation_render_evidence()};
  test::open_annotation(annotation, events, source.frame());
  static_cast<void>(annotation.Edit(
      {.edit = {.value =
                    AnnotationCategoryEdit{contracts::AnnotationText::From("kept category")}}}));
  REQUIRE(events.Wait([&] { return !annotation.snapshot().busy; }));
  static_cast<void>(annotation.Edit({.edit = {.value = AnnotationUndoEdit{}}}));
  REQUIRE(events.Wait([&] { return !annotation.snapshot().busy; }));
  test::await_annotation_render(annotation, events);
  const auto prior = annotation.snapshot();
  const auto copies = backend->same_copies.load(std::memory_order_acquire);
  const auto pixel =
      *reinterpret_cast<const std::uint8_t*>(annotation.BorrowFrame().plane(0U).plane().data);
  reject_incoming = true;
  static_cast<void>(annotation.Open(test::test_annotation_open(source.frame())));
  REQUIRE(events.Wait([&] { return !annotation.snapshot().busy; }));
  CHECK(annotation.snapshot().ready);
  CHECK(annotation.snapshot().ui == prior.ui);
  CHECK(annotation.snapshot().frame == prior.frame);
  CHECK(backend->same_copies.load(std::memory_order_acquire) == copies);
  REQUIRE(annotation.BorrowFrame().valid());
  CHECK(*reinterpret_cast<const std::uint8_t*>(annotation.BorrowFrame().plane(0U).plane().data) ==
        pixel);
  static_cast<void>(annotation.Edit({.edit = {.value = AnnotationRedoEdit{}}}));
  REQUIRE(events.Wait([&] { return !annotation.snapshot().busy; }));
  CHECK(annotation.snapshot().ui.document_revision == prior.ui.document_revision + 1U);
  REQUIRE(annotation.snapshot().ui.scene.categories.size() ==
          prior.ui.scene.categories.size() + 1U);
  CHECK(annotation.snapshot().ui.scene.categories.back().value == "kept category");
  reject_incoming = false;
  static_cast<void>(annotation.Open(test::test_annotation_open(source.frame())));
  REQUIRE(events.Wait([&] {
    return !annotation.snapshot().busy &&
           backend->same_copies.load(std::memory_order_acquire) > copies;
  }));
  CHECK(annotation.snapshot().ready);
  CHECK(annotation.snapshot().ui.scene.categories.size() == prior.ui.scene.categories.size());
}

TEST_CASE("Annotation reduces input and settles commands while rendering is held") {
  auto [backend, source] = AnnotationInput{};
  AnnotationRenderHold render;
  TestNotification events;
  std::atomic_uint64_t held_scene{0U};
  std::atomic_bool older_completed{false};
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend, render.probe),
                              borrow_exactly_from(source.system()),
                              {},
                              events.sink(),
                              test::annotation_render_evidence()};
  // CLEANUP-IGNORE: The existing cancellation guard and opening helper retain independent renderer lifetimes for different annotation scenarios.
  auto release = settle_annotation_on_exit(annotation, render.hold->release);
  test::open_annotation(annotation, events, source.system().snapshot().frame);
  const auto initial = annotation.snapshot();
  {
    std::scoped_lock lock(render.probe->mutex);
    render.probe->hold = render.hold;
  }
  static_cast<void>(
      annotation.Edit({.edit = {.value = AnnotationToolEdit{contracts::AnnotationTool::Box}}}));
  REQUIRE(render.entered.wait_for(2s) == std::future_status::ready);
  held_scene = annotation.snapshot().ui.scene_revision;
  annotation.SetInputPeer(1U);
  for (const auto kind :
       {WorkspaceMouseKind::Press, WorkspaceMouseKind::Motion, WorkspaceMouseKind::Release}) {
    const float coordinate = kind == WorkspaceMouseKind::Press    ? 2.0F
                             : kind == WorkspaceMouseKind::Motion ? 4.0F
                                                                  : 6.0F;
    annotation.Input(test::annotation_mouse(annotation, 1U, kind, {coordinate, coordinate + 1.0F}));
  }
  REQUIRE(events.Wait(
      [&] { return annotation.snapshot().ui.document_revision > initial.ui.document_revision; }));
  CHECK(annotation.snapshot().frame == initial.frame);
  const auto committed = annotation.snapshot().ui.document_revision;
  const auto command =
      test::edit_annotation(annotation, events, {.edit = {.value = AnnotationUndoEdit{}}});
  CHECK(annotation.snapshot().ui.document_revision > committed);
  const auto document_epoch = annotation.snapshot().input_document_epoch;
  static_cast<void>(annotation.Open(test::test_annotation_open(source.system().snapshot().frame)));
  CHECK(annotation.Stop().cancellation_requested);
  render.hold->release.set_value();
  REQUIRE(events.Wait([&] { return !annotation.snapshot().busy; }));
  CHECK(annotation.snapshot().input_document_epoch == document_epoch);
  test::await_annotation_render(annotation, events);
  CHECK(annotation.snapshot().frame.revision > initial.frame.revision);
  CHECK(render.probe->exact_content.load());
}

TEST_CASE(
    "Annotation Open consumes retained prior-document input and accepts the replacement gesture") {
  const auto terminal = GENERATE(WorkspaceMouseKind::Release, WorkspaceMouseKind::Cancel);
  auto [backend, source] = AnnotationInput{};
  AnnotationRenderHold render;
  TestNotification events;
  std::atomic_uint64_t failures{0U};
  std::mutex observations_mutex;
  std::vector<control::AnnotationSnapshot> replacements;
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend, render.probe),
                              borrow_exactly_from(source.system()),
                              {},
                              [&](AnnotationSystem::event_type event) {
                                if (std::holds_alternative<AnnotationFailed>(event))
                                  ++failures;
                                if (const auto* changed = std::get_if<AnnotationChanged>(&event);
                                    changed && changed->snapshot.input_document_epoch == 2U) {
                                  std::scoped_lock lock(observations_mutex);
                                  replacements.push_back(changed->snapshot);
                                }
                                events.notify();
                              }};
  // CLEANUP-IGNORE: The existing cancellation guard and opening helper retain independent renderer lifetimes for different annotation scenarios.
  auto release = settle_annotation_on_exit(annotation, render.hold->release);
  test::open_annotation(annotation, events, source.system().snapshot().frame);
  auto right = test::press_annotation_right(annotation, 1U, {3, 4});
  {
    std::scoped_lock lock(render.probe->mutex);
    render.probe->open_hold = render.hold;
  }
  static_cast<void>(annotation.Open(test::test_annotation_open(source.system().snapshot().frame)));
  REQUIRE(render.entered.wait_for(2s) == std::future_status::ready);
  for (std::size_t index = 0U; index != 128U; ++index) {
    auto motion = right;
    motion.kind = WorkspaceMouseKind::Motion;
    motion.point = WorkspacePoint{static_cast<float>(index % 16U) + 0.25F, 5.125F};
    annotation.Input(motion);
  }
  right.kind = terminal;
  annotation.Input(right);
  // This no-op tool command is an ordinary FIFO settlement boundary after
  // every old-document record, with no input acknowledgement or test hook.
  static_cast<void>(
      annotation.Edit({.edit = {.value = AnnotationToolEdit{contracts::AnnotationTool::Select}}}));
  render.hold->release.set_value();
  REQUIRE(events.Wait([&] {
    std::scoped_lock lock(observations_mutex);
    return replacements.size() >= 2U && !replacements.back().busy;
  }));
  {
    std::scoped_lock lock(observations_mutex);
    REQUIRE(replacements.size() == 2U);
    CHECK(replacements.front().ui == replacements.back().ui);
    CHECK(annotation.snapshot().ui == replacements.front().ui);
  }
  CHECK(failures.load() == 0U);
  CHECK(annotation.snapshot().input_document_epoch == 2U);
  complete_annotation_box_drag(annotation, events, 1U);
  CHECK(failures.load() == 0U);
}

TEST_CASE(
    "Annotation color sampling completes before following document commands under output "
    "pressure") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource source{backend, {32U, 32U}};
  auto semantic = annotation_mask_document("test://sample-mask");
  auto probe = std::make_shared<AnnotationRenderProbe>();
  auto sample = std::make_shared<MutationCommitProbe>();
  auto entered = sample->committed.get_future();
  TestNotification events;
  AnnotationSystem annotation{kDevice,
                              TestAnnotationAlgorithm::CreateRuntime(backend, probe),
                              source.WithDocument(semantic),
                              {},
                              events.sink(),
                              test::annotation_render_evidence()};
  auto release = settle_annotation_on_exit(annotation, sample->release);
  test::open_annotation(annotation, events, source.frame());
  auto edit = annotation.Edit({.edit = {.value = AnnotationObjectEdit{0U}}});
  test::await_annotation_command(annotation, events, edit.revision);
  auto held = hold_annotation_frame(annotation, events, contracts::AnnotationTool::ColorSample);
  {
    std::scoped_lock lock(probe->mutex);
    probe->sample_hold = sample;
  }
  annotation.SetInputPeer(1U);
  annotation.Input(test::annotation_mouse(annotation, 1U, WorkspaceMouseKind::Press, {4, 5}));
  annotation.Input(test::annotation_mouse(annotation, 1U, WorkspaceMouseKind::Release, {4, 5}));
  REQUIRE(entered.wait_for(2s) == std::future_status::ready);
  SECTION("ordered document backlog") {
    for (std::size_t index = 0U; index != 64U; ++index) {
      annotation.Input(test::annotation_mouse(annotation, 1U, WorkspaceMouseKind::Motion,
                                              {static_cast<float>(index) + 0.25F, 5.125F}));
      CHECK(annotation.Edit({.edit = {.value = AnnotationUndoEdit{}}}).busy);
      CHECK(annotation.Edit({.edit = {.value = AnnotationRedoEdit{}}}).busy);
    }
    const auto undo = annotation.Edit({.edit = {.value = AnnotationUndoEdit{}}});
    CHECK(undo.busy);
    sample->release.set_value();
    test::await_annotation_command(annotation, events, undo.revision);
    CHECK_FALSE(annotation.snapshot().ui.scene.objects[0].sup.sampling);
    edit = annotation.Edit({.edit = {.value = AnnotationRedoEdit{}}});
    test::await_annotation_command(annotation, events, edit.revision);
    CHECK(annotation.snapshot().ui.scene.objects[0].sup.sampling);
    CHECK(annotation.snapshot().ui.scene.objects[0].sup.center.hue == 120.0F);
  }
  SECTION("Stop cancels sampling while later document work remains admissible") {
    CHECK(annotation.Stop().cancellation_requested);
    const auto categories = annotation.snapshot().ui.scene.categories.size();
    edit = annotation.Edit({.edit = {.value = AnnotationCategoryEdit{
                                       contracts::AnnotationText::From("after sample")}}});
    CHECK(edit.busy);
    sample->release.set_value();
    test::await_annotation_command(annotation, events, edit.revision);
    CHECK_FALSE(annotation.snapshot().ui.scene.objects[0].sup.sampling);
    CHECK(annotation.snapshot().ui.scene.categories.size() == categories + 1U);
    CHECK_FALSE(annotation.snapshot().cancellation_requested);
    CHECK_FALSE(annotation.snapshot().busy);
  }
  held = {};
}

TEST_CASE(
    "Reviewed confirmation binds only an outstanding uncertain publication with its exact "
    "receipt") {
  using Status = backend::media::live::LiveSampleDisposition;
  AnnotationTrainingSave original{
    .generation = 7, .epoch = 9, .revision = 23, .sample = {.ordinal = 3}, .first = 3, .last = 5};
  original.Fail(Status::Uncertain, std::string(513, 'a'));
  CHECK(original.detail == std::string(512, 'a'));
  auto request = original;
  request.detail.clear();
  CHECK(original.MatchesUncertain(request));
  for (auto field : {&AnnotationTrainingSave::generation, &AnnotationTrainingSave::epoch,
                     &AnnotationTrainingSave::revision}) {
    auto changed = request;
    ++(changed.*field);
    CHECK_FALSE(original.MatchesUncertain(changed));
  }
  for (auto field : {&AnnotationTrainingSave::first, &AnnotationTrainingSave::last}) {
    auto changed = request;
    ++(changed.*field);
    CHECK_FALSE(original.MatchesUncertain(changed));
  }
  ++request.sample.ordinal;
  CHECK_FALSE(original.MatchesUncertain(request));
  for (const auto disposition : {Status::Pending, Status::Failed, Status::Published}) {
    auto settled = original;
    settled.sample.disposition = disposition;
    CHECK_FALSE(settled.MatchesUncertain(settled));
  }
  original.generation = 0;
  CHECK_FALSE(original.MatchesUncertain(original));
}

TEST_CASE("Refused Refine preserves the active scene, frame, epoch and history") {
  auto [input, events, annotation] = AnnotationFixture{};
  auto& source = input.source;
  const auto frame = source.system().snapshot().frame;
  test::open_annotation(annotation, events, frame);
  test::await_annotation_render(annotation, events);
  const auto before = annotation.snapshot();
  for (const auto epoch : {before.input_document_epoch, before.input_document_epoch + 1}) {
    auto admitted = annotation.Refine({frame, epoch, 1});
    test::await_annotation_command(annotation, events, admitted.revision);
    auto after = annotation.snapshot();
    CHECK(after.ready);
    CHECK(after.ui == before.ui);
    CHECK(after.frame == before.frame);
    CHECK(after.input_document_epoch == before.input_document_epoch);
    CHECK_FALSE(after.training_source);
  }
}

TEST_CASE(
    "Refine preserves receiver pixels and journal through input and first-output allocation "
    "refusal") {
  auto backend = std::make_shared<FakeImageBackend>();
  MutableVisualSource live{backend, {16, 16}, 19};
  auto meaning = std::make_shared<VisualDocument>();
  meaning->BindResource(contracts::WorkspaceResource::From("live://staged", 1));
  const auto frame = [&] {
    auto f = live.frame();
    f.source.kind = PresentationSourceKind::Live;
    return f;
  };
  AnnotationRenderHold render;
  TestNotification events;
  std::mutex observations;
  std::optional<control::AnnotationSnapshot> promoted;
  VisualFrame promoted_frame{};
  const auto borrow_exact = [&](const VisualFrame& f) -> VisualDocumentRead {
    if (f != frame())
      return {};
    auto read = live.BorrowExact(live.frame());
    read.document = meaning;
    return read;
  };
  // Match the native receiver: retain reviewed pixels while the other output is edited.
  AnnotationSystem editor{kDevice,
                          TestAnnotationAlgorithm::CreateRuntime(backend, render.probe, 2U),
                          borrow_exact,
                          [&](const VisualFrame& f) {
                            VisualTrainingDocumentRead read{borrow_exact(f)};
                            if (!read.exact.valid())
                              return read;
                            read.materialize = [&, f](std::uint64_t hold) {
                              VisualTrainingDocument doc;
                              const auto size = f.extent;
                              doc.meaning.source = {
                                .document = meaning->facts(),
                                .frame = {2, f.revision},
                                .model = 1,
                                .hold = hold,
                                .capture = {backend::media::live::LiveSource::VideoDevice,
                                            {2, 1},
                                            size,
                                            {0, 0, size.width, size.height}}};
                              doc.scene = {.document = meaning->facts().resource,
                                           .categories = {{"object"}},
                                           .frame_width = static_cast<std::uint16_t>(size.width),
                                           .frame_height = static_cast<std::uint16_t>(size.height),
                                           .frame_ready = true};
                              return doc;
                            };
                            return read;
                          },
                          [&](AnnotationSystem::event_type event) {
                            if (auto* changed = std::get_if<AnnotationChanged>(&event);
                                changed && changed->snapshot.input_document_epoch == 2) {
                              std::scoped_lock lock(observations);
                              if (!promoted) {
                                promoted = std::move(changed->snapshot);
                                promoted_frame = editor.ObserveSource().frame;
                              }
                            }
                            events.notify();
                          },
                          test::annotation_render_evidence()};
  auto release = settle_annotation_on_exit(editor, render.hold->release);
  auto refine = [&] {
    auto admitted = editor.Refine({frame(), editor.snapshot().input_document_epoch, 1});
    test::await_annotation_command(editor, events, admitted.revision);
  };
  refine();
  REQUIRE(editor.snapshot().ready);
  (void)test::edit_annotation(editor, events,
                              {AnnotationCategoryEdit{contracts::AnnotationText::From("kept")}});
  test::await_annotation_render(editor, events);
  const auto original = editor.snapshot();
  live.Publish({32, 32}, 68);
  backend->FailAfter(FakeImageBackend::FailurePoint::AllocatePlane, GENERATE(0, 1, 2));
  refine();
  REQUIRE(editor.snapshot().ready);
  CHECK(editor.snapshot().frame == original.frame);
  CHECK(editor.snapshot().ui == original.ui);
  CHECK(editor.snapshot().review_target == original.review_target);
  CHECK(*reinterpret_cast<const std::uint8_t*>(editor.BorrowFrame().plane(0).plane().data) == 19);
  (void)test::edit_annotation(editor, events, {AnnotationUndoEdit{}});
  test::await_annotation_render(editor, events);
  CHECK(editor.snapshot().ui.scene.categories.size() == 1);
  (void)test::edit_annotation(editor, events, {AnnotationRedoEdit{}});
  test::await_annotation_render(editor, events);
  CHECK(editor.snapshot().ui.scene.categories == original.ui.scene.categories);
  auto old_pixels = editor.BorrowFrame();
  const auto prior = editor.snapshot();
  enum class Promotion {
    Immediate,
    QueuedEdit,
    Stop
  };
  const auto promotion = GENERATE(Promotion::Immediate, Promotion::QueuedEdit, Promotion::Stop);
  std::uint64_t admitted_revision = 0;
  if (promotion == Promotion::Immediate) {
    refine();
  } else {
    {
      std::scoped_lock lock(render.probe->mutex);
      render.probe->hold = render.hold;
    }
    const auto command = editor.Refine({frame(), prior.input_document_epoch, 1});
    REQUIRE(render.entered.wait_for(2s) == std::future_status::ready);
    CHECK(editor.snapshot().ui == prior.ui);
    if (promotion == Promotion::QueuedEdit)
      admitted_revision =
          editor.Edit({AnnotationCategoryEdit{contracts::AnnotationText::From("queued")}}).revision;
    else
      REQUIRE(editor.Stop().cancellation_requested);
    render.hold->release.set_value();
    test::await_annotation_command(editor, events, command.revision);
    if (promotion == Promotion::Stop) {
      CHECK(editor.snapshot().input_document_epoch == prior.input_document_epoch);
      CHECK(editor.snapshot().frame == prior.frame);
      CHECK(editor.snapshot().ui == prior.ui);
      refine();
    }
  }
  REQUIRE(editor.snapshot().ready);
  REQUIRE(editor.snapshot().input_document_epoch == original.input_document_epoch + 1);
  const auto refined = editor.ImageSnapshot(editor.snapshot().frame);
  REQUIRE(refined);
  CHECK(refined->input_document_epoch == original.input_document_epoch + 1);
  CHECK(editor.snapshot().frame.extent == VisualExtent{32, 32});
  REQUIRE(events.Wait([&] {
    std::scoped_lock lock(observations);
    return promoted.has_value();
  }));
  {
    std::scoped_lock lock(observations);
    CHECK(promoted->busy == (promotion == Promotion::QueuedEdit));
    CHECK_FALSE(promoted->cancellation_requested);
    REQUIRE(promoted->ui.scene.categories.size() == 1);
    CHECK(promoted->ui.scene.categories.front().value == "object");
    CHECK(promoted->ui.document_revision == promoted->review_target.revision);
    REQUIRE(promoted_frame.valid());
    CHECK(promoted_frame.clean_revision == promoted_frame.revision);
    CHECK(promoted->revision > admitted_revision);
  }
  if (promotion == Promotion::QueuedEdit)
    CHECK(editor.snapshot().ui.scene.categories.size() == 2);
  CHECK(*reinterpret_cast<const std::uint8_t*>(old_pixels.plane(0).plane().data) == 19);
  CHECK(*reinterpret_cast<const std::uint8_t*>(editor.BorrowFrame().plane(0).plane().data) == 68);
  (void)test::edit_annotation(editor, events,
                              {AnnotationCategoryEdit{contracts::AnnotationText::From("new")}});
  test::await_annotation_render(editor, events);
}
}  // namespace
}  // namespace mmltk::controller
