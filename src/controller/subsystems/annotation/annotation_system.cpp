#include <new>
#include <semaphore>
#include <stop_token>
#include <type_traits>
#include "detail/annotation_training_writer.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "controller/contracts/workspace/workspace.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "controller/presentation/runtime/workspace_input.h"
#include "annotation_system.h"
#include "detail/annotation_document.h"
#include "detail/annotation_render_state.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/runtime/system_image_worker.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include "common/types/generation.h"
#include "common/system/execution_policy.h"

namespace mmltk::controller {
namespace {
/// Names the document reduction and persistence operations controlled by Annotation.
namespace document = subsystems::annotation;
/// Provides reviewed sample identities and publication dispositions.
namespace live = backend::media::live;
/// Provides clean image sampling and selection evaluation during review.
namespace raster = backend::imaging::raster;
/// Supplies image ownership and failure types shared by the workers.
namespace gpu = frameworks::gpu;
/// Identifies the image runtime responsible for Annotation GPU publication.
using Runtime = mmltk::frameworks::gpu::SystemImageRuntime;

/// Remaps categories and schemas into profile order, dropping unmatched objects.
void apply_annotation_profile(contracts::AnnotationSceneContent& scene, std::string_view id) {
  /// Resolves the RF-DETR learning profile and its ordered class names.
  namespace rf = backend::models::rfdetr;
  if (id.empty())
    return;
  const auto& classes = rf::learning_profile(id).classes;
  std::vector<std::optional<std::uint16_t>> remap(scene.categories.size());
  std::vector<backend::data::catalog::ClassKeypointSchema> schemas;
  if (!scene.keypoint_schemas.empty())
    schemas.resize(classes.size());
  for (std::size_t i = 0; i < scene.categories.size(); ++i) {
    const auto found = std::ranges::find(classes, scene.categories[i].value);
    if (found == classes.end())
      continue;
    remap[i] = static_cast<std::uint16_t>(found - classes.begin());
    if (i < scene.keypoint_schemas.size())
      schemas[*remap[i]] = std::move(scene.keypoint_schemas[i]);
  }
  std::erase_if(scene.objects, [&](const auto& object) { return !remap.at(object.category); });
  for (auto& object : scene.objects)
    object.category = *remap[object.category];
  scene.categories.clear();
  for (const auto& name : classes)
    scene.categories.push_back({std::string(name)});
  scene.keypoint_schemas = std::move(schemas);
  scene.palette.clear();
}

/// Requires the current image runtime to own an Annotation renderer.
[[nodiscard]] AnnotationAlgorithm& annotation_algorithm(Runtime& runtime) {
  auto* algorithm = dynamic_cast<AnnotationAlgorithm*>(runtime.model());
  if (!algorithm)
    throw std::runtime_error("Annotation renderer is unavailable");
  return *algorithm;
}
}  // namespace

/// Coordinates input reduction and GPU work through ordered completion delivery.
class AnnotationSystem::Impl final {
  /// Reuses mask transfer storage when importing source document geometry.
  VisualDocument::MaskScratch mask_readback_;
  friend class AnnotationSystem;
  /// Groups document commands that must settle in admission order.
  using Command = std::variant<AnnotationOpen, AnnotationEditRequest, AnnotationSave,
                               AnnotationLoad, AnnotationRefineRequest, AnnotationAssistRequest,
                               AnnotationReviewTarget, AnnotationTrainingSave>;

  /// Separates peer input streams so outstanding gestures cannot cross connections.
  struct PeerBoundary final {};

  /// Orders mouse events and document commands around peer changes.
  using InputRecord = std::variant<WorkspaceMouse, Command, PeerBoundary>;
  /// Transfers a single GPU completion action to the input worker.
  using Completion = std::move_only_function<void()>;

public:
  /// Validates source access and connects worker completion, failure and render callbacks.
  Impl(const VisualDeviceSettings settings, VisualRuntimeFactory factory,
       ExactVisualDocumentBorrower borrow_source, HeldVisualTrainingBorrower borrow_training,
       SystemEventSink<event_type> events, const VisualDiagnosticSink diagnostics)
      : settings_(settings),
        borrow_source_(std::move(borrow_source)),
        borrow_training_(std::move(borrow_training)),
        events_(std::move(events)),
        diagnostics_(diagnostics),
        writer_([this](AnnotationTrainingSave receipt) {
          {
            std::scoped_lock lock(mutex_);
            training_result_ = std::move(receipt);
          }
          input_worker_.Wake();
        }),
        renderer_(std::move(factory),
                  [this](std::exception_ptr failure) { RendererFailed(failure); }),
        input_worker_([this](std::stop_token stop) { Reduce(stop); },
                      [this](std::exception_ptr failure) { Failed(failure); },
                      [this] {
                        if (input_policy_) {
                          input_policy_->Restore();
                          input_policy_.reset();
                        }
                      }) {
    redo_seeds_.reserve(backend::imaging::kAssistSeedCapacity);
    if (!settings_.valid() || !borrow_source_)
      throw contracts::InvalidIntentError("Annotation device settings are invalid");
    renderer_.RegisterContinuation(
        [this](Runtime& runtime, std::stop_token stop) {
          RenderPending(runtime, stop);
          return detail::VisualRuntimeOwner::Notification{};
        },
        {}, true, detail::VisualRuntimeOwner::ContinuationCancellation::PreserveOrderedInput);
  }

  /// Waits for worker shutdown while all shared mailboxes remain alive.
  ~Impl() { Shutdown(); }

  /// Rejects invalid source frames before entering the command queue.
  [[nodiscard]] AnnotationSnapshot Open(AnnotationOpen request) {
    if (!request.source.valid())
      throw contracts::InvalidIntentError("Annotation source image is unavailable");
    return Admit(Command{std::move(request)});
  }

  /// Schedules document reduction in order with mouse input.
  [[nodiscard]] AnnotationSnapshot Edit(AnnotationEditRequest request) {
    return Admit(Command{std::move(request)});
  }

  /// Rejects an empty destination before scheduling document persistence.
  [[nodiscard]] AnnotationSnapshot Save(AnnotationSave request) {
    if (request.destination.empty())
      throw contracts::InvalidIntentError("Annotation save destination is unavailable");
    return Admit(Command{std::move(request)});
  }

  /// Requires a source path before admitting scene replacement.
  [[nodiscard]] AnnotationSnapshot Load(AnnotationLoad request) {
    if (request.source.empty())
      throw contracts::InvalidIntentError("Annotation document path is unavailable");
    return Admit(Command{std::move(request)});
  }

  /// Inserts a gesture boundary when switching input ownership.
  void SetInputPeer(std::uint64_t epoch) {
    {
      std::scoped_lock lock(mutex_);
      if (input_epoch_ != epoch)
        input_.Push(PeerBoundary{});
      input_epoch_ = epoch;
    }
    input_worker_.Wake();
  }

  /// Rejects stopped workers and mouse events outside the current peer.
  void Input(WorkspaceMouse mouse) {
    {
      std::scoped_lock lock(mutex_);
      if (stopping_)
        throw contracts::UnavailableError("Annotation input worker is unavailable");
      if (!mouse.belongs_to(visual_source::kind, input_epoch_))
        throw contracts::InvalidIntentError("Annotation mouse ownership is invalid");
      input_.Push(std::move(mouse));
    }
    input_worker_.Wake();
  }

  /// Queues a disconnect boundary or stops both workers if delivery fails.
  void PeerClosed() noexcept {
    try {
      SetInputPeer(0U);
    } catch (...) {
      {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
      }
      input_worker_.RequestStop();
      renderer_.RequestStop();
    }
  }

  /// Marks busy work cancelled and wakes the input worker without blocking.
  [[nodiscard]] AnnotationSnapshot Stop() noexcept {
    AnnotationSnapshot snapshot;
    {
      std::scoped_lock lock(mutex_);
      if (state_.busy && !state_.cancellation_requested) {
        state_.cancellation_requested = true;
        AdvanceUi();
      }
      snapshot = state_;
    }
    input_worker_.Wake();
    return snapshot;
  }

  /// Joins workers before releasing reviewed pixels and any baseline parked behind output pressure.
  void Shutdown() noexcept {
    {
      std::scoped_lock lock(mutex_);
      stopping_ = true;
    }
    input_worker_.RequestStop();
    renderer_.RequestStop();
    // GPU completions may still post to the input mailbox until the renderer
    // has joined. All mailbox/document/resource storage outlives both workers.
    writer_.Shutdown();
    renderer_.StopAndWait();
    input_worker_.WaitStopped();
    reviewed_pixels_ = {};
    // A render parked behind output pressure may still retain its baseline.
    // Both execution owners are quiescent before releasing that product.
    pending_baseline_ = {};
    renderer_.FinishStoppedRetirement();
  }

  /// Checks both execution owners for completed shutdown.
  [[nodiscard]] bool stopped() const noexcept {
    return input_worker_.stopped() && renderer_.stopped();
  }

  /// Copies image metadata only for the requested current frame.
  [[nodiscard]] std::optional<AnnotationImageMetadata> ImageSnapshot(
      const VisualFrame& frame) const {
    std::scoped_lock lock(mutex_);
    if (state_.frame != frame)
      return std::nullopt;
    return image_;
  }

  /// Takes a coherent copy of controls and frame identity.
  [[nodiscard]] AnnotationSnapshot snapshot() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

  /// Matches a borrowed image against the visible Annotation revision.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const {
    return borrow_matching_visual_product(mutex_, state_.frame, renderer_);
  }

private:
  /// Queues a command, advances busy state and returns the admission observation.
  [[nodiscard]] AnnotationSnapshot Admit(Command command) {
    AnnotationSnapshot admitted;
    {
      std::scoped_lock lock(mutex_);
      if (stopping_)
        throw contracts::UnavailableError("Annotation input worker is unavailable");
      input_.Push(std::move(command));
      ++pending_commands_;
      if (!state_.busy)
        state_.cancellation_requested = false;
      state_.busy = true;
      AdvanceUi();
      admitted = state_;
    }
    input_worker_.Wake();
    return admitted;
  }

  /// Advances control revisions while preserving capacity for a reserved refinement.
  void AdvanceUi() {
    const auto next =
        common::types::next_generation(state_.revision, refinement_reserved_ ? 1U : 0U);
    if (!next)
      throw std::overflow_error("monotonic identity exhausted");
    state_.revision = state_.ui_revision = *next;
  }

  /// Transfers a completion to the reducer and wakes it for delivery.
  void Post(Completion completion) noexcept {
    {
      std::scoped_lock lock(mutex_);
      completion_ = std::move(completion);
    }
    input_worker_.Wake();
  }

  /// Prioritizes GPU completions and eligible writer receipts before further ordered input.
  void Reduce(std::stop_token stop) {
    while (!stop.stop_requested()) {
      Completion completion;
      std::optional<AnnotationTrainingSave> receipt;
      std::optional<InputRecord> record;
      {
        std::scoped_lock lock(mutex_);
        if (stopping_)
          return;
        if (completion_)
          completion = std::move(completion_);
        else if (training_result_ && !refinement_reserved_)
          receipt = std::exchange(training_result_, {});
        else if (gpu_continuation_)
          return;
        else
          record = input_.Pop();
      }
      if (completion) {
        completion();
        continue;
      }
      if (receipt) {
        TrainingFinished(std::move(*receipt));
        continue;
      }
      if (!record)
        return;
      std::visit(
          [this](auto value) {
            /// Selects the input handling path for the active record alternative.
            using Value = decltype(value);
            if constexpr (std::same_as<Value, WorkspaceMouse>)
              ReduceMouse(value);
            else if constexpr (std::same_as<Value, Command>)
              Execute(std::move(value));
            else {
              const bool preview_changed = CancelGesture();
              bool ready;
              {
                std::scoped_lock lock(mutex_);
                ready = state_.ready;
              }
              if (preview_changed && ready)
                QueueRender();
            }
          },
          std::move(*record));
    }
  }

  /// Clears button tracking and reports whether cancellation removed document preview geometry.
  [[nodiscard]] bool CancelGesture() noexcept {
    pointer_.reset();
    right_pressed_ = false;
    return document_.PeerClosed();
  }

  /// Consumes stale input as cancellation and excludes right-button viewport panning from edits.
  void ReduceMouse(const WorkspaceMouse& mouse) {
    bool stale, ready;
    {
      std::scoped_lock lock(mutex_);
      stale = mouse.document_epoch != state_.input_document_epoch;
      ready = state_.ready;
    }
    if (stale || mouse.kind == WorkspaceMouseKind::Cancel) {
      // A retained record can outlive its document while Open completes.
      // Consume it as cancellation, without changing replacement UI facts.
      if (CancelGesture() && ready)
        QueueRender();
      return;
    }
    if (!ready) {
      static_cast<void>(CancelGesture());
      if (mouse.kind == WorkspaceMouseKind::Press && mouse.button == WorkspaceMouseButton::Left &&
          mouse.point)
        Reject("Annotation source image is unavailable", false);
      return;
    }
    if (mouse.button == WorkspaceMouseButton::Right) {
      if (mouse.kind == WorkspaceMouseKind::Press)
        right_pressed_ = true;
      if (mouse.kind == WorkspaceMouseKind::Release)
        right_pressed_ = false;
    }
    // Right-button movement belongs to the local viewport pan. Its native
    // record is consumed without moving an overlapping left-button edit.
    if (mouse.kind == WorkspaceMouseKind::Motion && right_pressed_)
      return;
    const bool begin =
        mouse.kind == WorkspaceMouseKind::Press && mouse.button == WorkspaceMouseButton::Left;
    const bool end =
        mouse.kind == WorkspaceMouseKind::Release && mouse.button == WorkspaceMouseButton::Left;
    if (!begin && !end && mouse.kind != WorkspaceMouseKind::Motion)
      return;
    if (begin) {
      if (!mouse.point)
        return;
      if (!document_.ui().scene.frame_ready) {
        Reject("Annotation image coordinates are unavailable", false);
        return;
      }
      if (document_.PeerClosed())
        QueueRender();
      pointer_.emplace();
      pointer_->interaction_id = next_interaction_ =
          mmltk::common::types::advance_monotonic_identity(next_interaction_);
      pointer_->sequence = 1U;
      pointer_->phase = contracts::AnnotationPointerPhase::Begin;
    } else {
      if (!pointer_)
        return;
      ++pointer_->sequence;
      pointer_->phase =
          end ? contracts::AnnotationPointerPhase::End : contracts::AnnotationPointerPhase::Update;
    }
    if (mouse.point)
      pointer_->point = {mouse.point->x, mouse.point->y};
    pointer_->brush_radius = mouse.brush_radius;
    auto pointer = *pointer_;
    if (!document_.ResolveTarget(pointer)) {
      if (CancelGesture() && ready)
        QueueRender();
      Reject("Annotation gesture target is unavailable", false);
      return;
    }
    pointer_ = pointer;
    const auto prior = document_.ui().scene_revision;
    auto result = document_.Pointer(pointer);
    if (end)
      pointer_.reset();
    if (result.outcome != document::DocumentOutcome::Applied)
      Reject(std::move(result.detail), false);
    if (prior != document_.ui().scene_revision)
      InstallUi(false);
    if (result.render_changed)
      QueueRender();
    if (result.outcome == document::DocumentOutcome::Applied && end &&
        document_.ui().editor.tool == contracts::AnnotationTool::ColorSample &&
        document_.ToolAvailable(contracts::AnnotationTool::ColorSample, pointer.target.object))
      Sample(pointer);
  }

  /// Checks for requested cancellation or subsystem shutdown under lock.
  [[nodiscard]] bool CancelRequested() const {
    std::scoped_lock lock(mutex_);
    return state_.cancellation_requested || stopping_;
  }

  /// Dispatches one admitted request and settles cancellation before beginning command-specific
  /// work.
  void Execute(Command command) {
    {
      std::scoped_lock lock(mutex_);
      active_command_ = true;
    }
    if (CancelRequested()) {
      InstallUi(true);
      return;
    }
    std::visit(
        [this](auto request) {
          /// Identifies the command payload for compile-time dispatch to its document operation.
          using Request = decltype(request);
          if constexpr (std::same_as<Request, AnnotationOpen>)
            OpenSource(request, {});
          else if constexpr (std::same_as<Request, AnnotationRefineRequest>) {
            bool stale;
            {
              std::lock_guard lock(mutex_);
              stale = request.epoch != state_.input_document_epoch;
            }
            if (stale)
              Reject("Refine refused because the editable document changed", true);
            else
              OpenSource({request.source,
                          {0, 0, request.source.extent.width, request.source.extent.height},
                          request.source.extent},
                         request.hold);
          } else if constexpr (std::same_as<Request, AnnotationAssistRequest>)
            StartAssist(std::move(request));
          else if constexpr (std::same_as<Request, AnnotationReviewTarget> ||
                             std::same_as<Request, AnnotationTrainingSave>)
            SaveReviewed(std::move(request));
          else if constexpr (std::same_as<Request, AnnotationLoad>) {
            try {
              // Admission and file I/O run on the same ordered document worker as edits.
              // A file supplies meaning only; the current receiver-owned pixels remain
              // paired by resource identity and checked geometry before replacement.
              {
                std::scoped_lock lock(mutex_);
                if (!state_.ready)
                  throw contracts::InvalidIntentError(
                      "Annotation reload requires a ready paired image");
              }
              auto loaded =
                  document::load_annotation_document(document_.ui().scene, request.source);
              if (!loaded)
                throw contracts::InvalidIntentError(
                    "Annotation document is invalid or does not match the current source image and "
                    "geometry");
              if (CancelRequested()) {
                InstallUi(true);
                return;
              }
              const auto result = document_.Open(std::move(loaded->scene));
              if (result.outcome != document::DocumentOutcome::Applied) {
                Reject(result.detail, true);
                return;
              }
              static_cast<void>(CancelGesture());
              FinishReplacement(Replacement::Load, loaded->legacy_source_attached);
            } catch (const std::exception& error) {
              Reject(error.what(), true);
            }
          } else {
            bool ready;
            {
              std::scoped_lock lock(mutex_);
              ready = state_.ready;
            }
            if (!ready) {
              Reject("Annotation source image is unavailable", true);
              return;
            }
            auto result = [&] {
              if constexpr (std::same_as<Request, AnnotationSave>)
                return document_.Save(request.destination);
              else {
                pointer_.reset();
                return document_.Edit(request.edit);
              }
            }();
            const bool applied = ApplyResult(std::move(result), true);
            if constexpr (std::same_as<Request, AnnotationEditRequest>) {
              if (applied)
                diagnostics_.Emit([&] {
                  return VisualDiagnosticFact{
                    .system = contracts::DiagnosticOwner::Annotation,
                    .operation = VisualDiagnosticOperation::DocumentEdited,
                    .device = settings_.device,
                    .generation = document_.ui().document_revision};
                });
            }
          }
        },
        std::move(command));
  }

  /// Installs accepted editor facts or delivers refusal, scheduling redraw only when required.
  bool ApplyResult(document::DocumentResult result, bool settle_command) {
    const bool applied = result.outcome == document::DocumentOutcome::Applied;
    if (applied)
      InstallUi(settle_command);
    else
      Reject(std::move(result.detail), settle_command);
    if (result.render_changed)
      QueueRender();
    return applied;
  }
  /// Distinguishes scene replacement over existing pixels from a new image import.
  enum class Replacement {
    /// Attaches decoded scene content to the current ready image.
    Load,
    /// Installs an imported image as the new ready editing source.
    Open
  };

  /// Detaches previous training state and advances input identity before redrawing.
  void FinishReplacement(Replacement source, bool legacy = false) {
    {
      std::scoped_lock lock(mutex_);
      DetachTraining();
      if (source == Replacement::Open) {
        gpu_continuation_ = false;
        state_.ready = true;
      }
      state_.legacy_source_attached = legacy;
      state_.input_document_epoch =
          common::types::advance_monotonic_identity(state_.input_document_epoch);
    }
    InstallUi(true);
    QueueRender();
  }

  /// Releases review pixels, provenance and assist history during locked document replacement.
  void DetachTraining() noexcept {
    training_.reset();
    reviewed_pixels_ = {};
    assist_preview_.reset();
    redo_seeds_.clear();
    state_.assist = {};
    recipe_revision_ = 0;
    state_.candidate_count = 0;
    state_.training_source.reset();
  }

  /// Captures exact source, revision, selection and recipe facts for review admission.
  AnnotationReviewTarget ReviewTarget() const noexcept {
    const auto& ui = document_.ui();
    return {
      state_.input_document_epoch,
      training_ ? training_->source.document.meaning_identity : 0,
      ui.document_revision,
      ui.editor.selected_object ? document_.identities()[*ui.editor.selected_object].object : 0,
      recipe_revision_,
      ui.editor.selected_category};
  }

  /// Requires a matching target and readable training pixels on the active document.
  bool MatchesReviewLocked(const AnnotationReviewTarget& target) const noexcept {
    return state_.ready && training_ && document_.ui().scene.frame_ready &&
           target == ReviewTarget() && reviewed_pixels_.valid();
  }

  /// Copies retained candidate evidence only for the matching source and valid index.
  AnnotationCandidateResult ReadCandidate(AnnotationCandidateRequest request) const {
    std::scoped_lock lock(mutex_);
    if (!training_ || request.epoch != state_.input_document_epoch ||
        request.meaning != training_->source.document.meaning_identity ||
        request.index >= training_->candidates.size())
      throw contracts::InvalidIntentError("Training candidate source expired");
    return {request, training_->candidates[request.index]};
  }

  /// Freezes a reviewed revision or confirms the original uncertain write before another save.
  template <class Request>
  void SaveReviewed(Request request) {
    try {
      std::unique_lock lock(mutex_);
      const auto prior = state_.training_save;
      if (prior.generation && prior.sample.disposition == live::LiveSampleDisposition::Pending)
        throw std::runtime_error("Reviewed publication is pending");
      if constexpr (std::same_as<Request, AnnotationTrainingSave>) {
        if (!prior.MatchesUncertain(request))
          throw std::runtime_error("Original uncertain publication is unavailable");
        writer_.Confirm(prior);
        state_.training_save.sample.disposition = live::LiveSampleDisposition::Pending;
      } else {
        if (!MatchesReviewLocked(request))
          throw std::runtime_error("Reviewed document or pixels expired");
        if (prior.generation && prior.sample.disposition == live::LiveSampleDisposition::Uncertain)
          throw std::runtime_error("Confirm the unresolved reviewed publication first");
        const auto& source = training_->source;
        if (!source.save_error.empty() || source.destination.empty())
          throw std::runtime_error(source.save_error.empty() ? "No training destination"
                                                             : source.save_error);
        const auto generation = common::types::advance_monotonic_identity(prior.generation);
        AnnotationTrainingSave receipt{
          generation,
          request.epoch,
          request.revision,
          {source.frame, source.model, generation, 1, live::LiveSampleOrigin::Reviewed}};
        receipt.sample.crop = source.crop;
        AnnotationRenderState frozen;
        document_.CaptureRender(frozen);
        document::AnnotationTrainingWriter::Revision captured{
          training_, std::move(frozen.scene), std::move(frozen.identities), reviewed_pixels_};
        writer_.Write(receipt, std::move(captured));
        state_.training_save = std::move(receipt);
      }
      lock.unlock();
      InstallUi(true);
    } catch (const std::exception& e) {
      Reject(e.what(), true);
    }
  }

  /// Publishes a writer receipt only when its generation is still current.
  void TrainingFinished(AnnotationTrainingSave result) {
    AnnotationSnapshot snapshot;
    {
      std::scoped_lock lock(mutex_);
      if (state_.training_save.generation != result.generation)
        return;
      state_.training_save = std::move(result);
      AdvanceUi();
      snapshot = state_;
    }
    Publish(AnnotationChanged{std::move(snapshot)});
  }

  /// Validates review identity and seed history before scheduling cancellable assist evaluation.
  void StartAssist(AnnotationAssistRequest request) {
    /// Names assist actions used to distinguish preview changes from committed edits.
    using Op = AnnotationAssistOperation;
    AnnotationAssistState draft;
    Runtime::CompletedOutput product;
    try {
      if (!frameworks::reflection::enum_contains(request.operation) ||
          !frameworks::reflection::enum_contains(request.application) ||
          !frameworks::reflection::enum_contains(request.click.operation) ||
          !std::isfinite(request.opacity) || request.opacity < 0 || request.opacity > 1)
        throw std::invalid_argument("Invalid Annotation assist request");
      std::unique_lock lock(mutex_);
      if (!MatchesReviewLocked(request.target))
        throw std::invalid_argument("Annotation assist target or source expired");
      const auto op = request.operation;
      if ((op == Op::Pick || op == Op::Seed || op == Op::Apply) &&
          (request.drawn != state_.frame || !request.drawn.valid() ||
           (op == Op::Apply && image_.assist_revision != recipe_revision_)))
        throw std::invalid_argument("Assist requires the exact drawn frame and selection");
      draft = state_.assist;
      product = reviewed_pixels_;
      if (request.operation == Op::Cancel) {
        state_.assist = {};
        assist_preview_.reset();
        redo_seeds_.clear();
        recipe_revision_ = common::types::advance_monotonic_identity(recipe_revision_);
        lock.unlock();
        InstallUi(true);
        QueueRender();
        return;
      }
      if (request.operation == Op::Preview) {
        if (!request.recipe.valid() || request.recipe.seeds != draft.recipe.seeds)
          throw std::invalid_argument("Assist recipe or seed history is invalid");
        draft.recipe = std::move(request.recipe);
        draft.opacity = request.opacity;
        draft.inverted = request.inverted;
      } else if (request.operation == Op::Apply && !draft.preview)
        throw std::invalid_argument("Preview the selection before applying it");
      if ((request.operation == Op::Seed &&
           draft.recipe.seeds.size() == backend::imaging::kAssistSeedCapacity) ||
          (request.operation == Op::UndoSeed && draft.recipe.seeds.empty()) ||
          (request.operation == Op::RedoSeed && redo_seeds_.empty()))
        throw std::invalid_argument("Requested assist seed history operation is unavailable");
      if (request.operation == Op::UndoSeed)
        draft.recipe.seeds.pop_back();
      if (request.operation == Op::RedoSeed)
        draft.recipe.seeds.push_back(redo_seeds_.back());
      gpu_continuation_ = true;
    } catch (const std::exception& e) {
      Reject(e.what(), true);
      return;
    }
    if (!renderer_.SubmitOrdered([this, request = std::move(request), product = std::move(product),
                                  draft = std::move(draft)](Runtime&, std::stop_token stop) mutable
                                     -> detail::VisualRuntimeOwner::Notification {
          std::vector<contracts::AnnotationMaskRun> rows;
          std::shared_ptr<gpu::ImageBuffer> preview;
          try {
            auto read = product.Borrow();
            if (!read.valid())
              throw std::runtime_error("Annotation assist image expired");
            auto context = read.plane(0).context();
            auto image = raster::AssistImage::FromCompletedClean(std::move(read));
            const auto size = image.extent;
            if (!assist_workspace_ || !assist_stream_ || assist_context_ != context) {
              assist_stream_.reset();
              assist_workspace_ = std::make_unique<raster::ImageAssistWorkspace>(context);
              assist_context_ = context;
              preview_buffers_ = {};
              assist_stream_ = std::make_unique<gpu::ImageStream>(context);
            }
            auto& workspace = *assist_workspace_;
            const auto frame = workspace.Bind(std::move(image));
            try {
              const auto& click = request.click;
              if (request.operation == Op::Pick) {
                draft.swatch = workspace.Pick(frame, click.x, click.y);
                draft.recipe.color.swatch = *draft.swatch;
              }
              const raster::AssistLayer layer{&draft.recipe, {}, 1.F, draft.inverted};
              const auto layers = std::span{&layer, 1};
              if (request.operation == Op::Seed) {
                if (!workspace.EligibleSeed(frame, layer, click.x, click.y, click.shape, stop))
                  throw std::invalid_argument("Selection click is outside eligible support");
                draft.recipe.seeds.push_back(click);
              }
              if (request.operation == Op::Apply) {
                raster::AssistCompactSelection selection{contracts::kAnnotationMaskRunCapacity};
                if (!workspace.Evaluate(frame, layers, {}, {}, {.layer = 0},
                                        {.compact_selection = &selection}, {}, stop))
                  throw std::runtime_error("Selection application cancelled");
                rows = split_selection_rows(selection.runs, size.width, size.height);
              } else {
                auto slot = std::ranges::find_if(preview_buffers_, [](const auto& buffer) {
                  return !buffer || buffer.use_count() == 1;
                });
                if (slot == preview_buffers_.end())
                  throw std::length_error("Annotation assist preview buffers are in use");
                if (!*slot)
                  *slot = std::make_shared<gpu::ImageBuffer>(context);
                preview = *slot;
                preview->Write(
                    *assist_stream_, gpu::ImagePlaneKind::Semantic, size.width, size.height,
                    [&](auto out, auto) {
                      const auto consume = [&](raster::AssistDeviceResult result,
                                               std::uintptr_t stream) {
                        gpu::ensure_cuda_ok(
                            cudaMemcpy2DAsync(
                                reinterpret_cast<void*>(out.data), out.descriptor.pitch_bytes,
                                result.heatmap_rgba, size.width * 4, size.width * 4, size.height,
                                cudaMemcpyDeviceToDevice, reinterpret_cast<cudaStream_t>(stream)),
                            "retain Annotation selection preview");
                      };
                      if (!workspace.Evaluate(
                              frame, layers, {}, {},
                              {.layer = 0, .opacity = draft.opacity, .heatmap = true},
                              {.custody = raster::AssistLease::Allocation(preview)}, consume, stop))
                        throw std::runtime_error("Annotation assist preview cancelled");
                      workspace.Wait();
                    });
              }
            } catch (const gpu::ImageStreamExecutionFailure&) {
              throw;
            } catch (const gpu::CudaContextFailure&) {
              throw;
            } catch (...) {
              workspace.ReleaseFrame(frame);
              throw;
            }
            workspace.ReleaseFrame(frame);
          } catch (const gpu::CudaContextFailure&) {
            throw;
          } catch (const gpu::ImageStreamExecutionFailure&) {
            throw;
          } catch (const gpu::CudaError& error) {
            if (error.shared_failure())
              throw;
            return AbortNotification(std::string(error.what()));
          } catch (const std::exception& error) {
            return AbortNotification(std::string(error.what()));
          }
          return [this, request = std::move(request), draft = std::move(draft),
                  preview = std::move(preview), rows = std::move(rows)]() mutable {
            Post([this, request = std::move(request), draft = std::move(draft),
                  preview = std::move(preview), rows = std::move(rows)]() mutable {
              if (CancelRequested()) {
                AbortGpuCommand();
                return;
              }
              {
                std::unique_lock lock(mutex_);
                if (!state_.ready || request.target != ReviewTarget()) {
                  lock.unlock();
                  AbortGpuCommand("Document or selection changed during assist");
                  return;
                }
                if (request.operation == Op::Apply) {
                  lock.unlock();
                  document::DocumentResult applied;
                  try {
                    applied = document_.ApplyMask(request.application, request.target.object,
                                                  std::move(rows));
                  } catch (const std::bad_alloc&) {
                    AbortGpuCommand("Insufficient memory for mask application");
                    return;
                  }
                  if (applied.outcome != document::DocumentOutcome::Applied) {
                    AbortGpuCommand(std::move(applied.detail));
                    return;
                  }
                  lock.lock();
                }
                if (request.operation == Op::UndoSeed)
                  redo_seeds_.push_back(state_.assist.recipe.seeds.back());
                else if (request.operation == Op::RedoSeed)
                  redo_seeds_.pop_back();
                else if (request.operation == Op::Seed ||
                         (request.operation == Op::Preview &&
                          draft.recipe != state_.assist.recipe) ||
                         request.operation == Op::Pick)
                  redo_seeds_.clear();
                draft.can_redo = !redo_seeds_.empty();
                draft.preview = bool(preview);
                state_.assist = std::move(draft);
                assist_preview_ = std::move(preview);
                recipe_revision_ = common::types::advance_monotonic_identity(recipe_revision_);
                gpu_continuation_ = false;
              }
              InstallUi(true);
              QueueRender();
            });
          };
        }))
      AbortGpuCommand("Annotation assist renderer unavailable");
  }

  /// Converts recoverable preparation failures to command refusals while propagating shared GPU
  /// faults.
  detail::VisualRuntimeOwner::Notification RefineRefusal(std::exception_ptr failure) {
    try {
      std::rethrow_exception(failure);
    } catch (const gpu::CudaError& error) {
      if (error.shared_failure())
        return {};
    } catch (const contracts::InvalidIntentError&) {
    } catch (const std::bad_alloc&) {
    } catch (const std::length_error&) {
    } catch (...) {
      return {};
    }
    return AbortNotification(visual_failure_detail(failure, "Annotation refinement refused"));
  }

  /// Stages replacement scene and control snapshots before receiver promotion. The reducer admits
  /// its own thread policy and settles its writer receipt.
  struct Refinement final {
    /// Owns the independently prepared document until installation on the input worker.
    std::unique_ptr<document::AnnotationDocument> document;
    /// Retains candidate evidence and provenance for the new editable scene.
    std::shared_ptr<const VisualTrainingMeaning> meaning;
    /// Pins finalized review pixels during transfer between execution owners.
    Runtime::CompletedOutput pixels;
    /// Pairs the first refined image identity with its new input epoch.
    AnnotationImageMetadata image;
    /// Holds the prepared snapshot to move into controller storage.
    AnnotationSnapshot state;
    /// Preserves a separate snapshot for delivery after installation.
    AnnotationSnapshot event;
    /// Identifies the first rendering of the staged replacement document.
    std::uint64_t render_generation{};
    /// Carries input admission failure back to the waiting renderer.
    std::exception_ptr refusal;
    /// Unblocks promotion on input acceptance or cancellation with room for both signals.
    std::counting_semaphore<2> input_ready{0};
  };

  /// Derives input thread affinity and NUMA placement from runtime execution when available.
  static std::optional<common::system::ExecutionPolicyRequest> InputPolicy(const Runtime& runtime) {
    const auto* execution = runtime.execution();
    if (!execution)
      return {};
    return common::system::ExecutionPolicyRequest{
      execution->placement.cpus, "annot-input", 0U, execution->placement.numa_node, -10, false};
  }

  /// Installs the first supplied execution policy for the input worker lifetime.
  void InstallInputPolicy(const std::optional<common::system::ExecutionPolicyRequest>& policy) {
    if (policy && !input_policy_)
      input_policy_.emplace(*policy);
  }

  /// Reserves revision capacity and preserves the writer receipt before signaling the renderer.
  void ReserveRefinement(
      Refinement& next,
      const std::optional<common::system::ExecutionPolicyRequest>& policy) noexcept {
    try {
      // No other reducer command can change the receipt in this turn. Its next
      // completion remains in the writer mailbox only across the final promotion.
      {
        std::scoped_lock lock(mutex_);
        next.event.training_save = state_.training_save;
      }
      InstallInputPolicy(policy);
      {
        std::scoped_lock lock(mutex_);
        static_cast<void>(common::types::advance_monotonic_identity(state_.revision));
        refinement_reserved_ = true;
      }
    } catch (...) {
      next.refusal = std::current_exception();
    }
    next.input_ready.release();
  }

  /// Promotes the prepared document, training pixels and matching controls without throwing.
  void InstallRefinement(Refinement& next) noexcept {
    static_assert(std::is_nothrow_move_assignable_v<AnnotationSnapshot>);
    static_assert(std::is_nothrow_move_assignable_v<AnnotationImageMetadata>);
    static_cast<void>(CancelGesture());
    document_.Install(*next.document);
    render_generation_ = next.render_generation;
    {
      std::scoped_lock lock(mutex_);
      DetachTraining();
      training_ = std::move(next.meaning);
      reviewed_pixels_ = std::move(next.pixels);
      image_ = std::move(next.image);
      next.state.training_save = std::move(state_.training_save);
      next.state.revision = next.state.ui_revision = state_.revision + 1;
      state_ = std::move(next.state);
      state_.review_target = ReviewTarget();
      gpu_continuation_ = refinement_reserved_ = false;
      SettleCommand();
      next.event.revision = next.event.ui_revision = state_.revision;
      next.event.busy = state_.busy;
      next.event.review_target = state_.review_target;
    }
    Publish(AnnotationChanged{std::move(next.event)});
  }

  /// Binds an unscaled retained crop while preserving independent input access for sampling.
  gpu::ImageWorkspaceObservation BindClean(Runtime::OutputCandidate& candidate,
                                           const gpu::BorrowedImageReadView& input,
                                           VisualExtent target) const {
    const auto* binding = input.source();
    if (!binding || target.width != input_crop_.width || target.height != input_crop_.height)
      return candidate.ObserveWorkspace();
    auto retained = *binding;
    // The input remains independently readable for picking and export.
    retained.transparent = false;
    const auto region = retained.view.crop(
        {input_crop_.x, input_crop_.y, target.width, target.height}, retained.extent_bytes());
    if (!region)
      throw std::runtime_error("Annotation clean view exceeds its source grant");
    retained.view = *region;
    candidate.BindSource(std::move(retained));
    return candidate.ObserveWorkspace();
  }

  /// Transfers source pixels into runtime custody and returns a borrow of that input.
  [[nodiscard]] gpu::BorrowedImageProductReadView CopyInput(
      Runtime& runtime, VisualDocumentRead& source, VisualTrainingDocumentRead* held = nullptr) {
    const auto paths = runtime.CopyInputFrom(std::move(source.pixels));
    if (held)
      *held = {};
    diagnostics_.Emit([&] {
      return VisualDiagnosticFact{.system = contracts::DiagnosticOwner::Annotation,
                                  .operation = VisualDiagnosticOperation::CopyCompleted,
                                  .device = settings_.device,
                                  .copy_path = paths[0]};
    });
    return runtime.BorrowInput();
  }

  /// Configures renderer geometry and remembers the admitted crop for clean binding.
  void OpenInput(AnnotationAlgorithm& algorithm, gpu::ImagePlaneView clean,
                 const AnnotationOpen& request) {
    algorithm.Open(clean, request.crop, request.target);
    input_crop_ = request.crop;
  }

  /// Clears queued drawing and releases any baseline held for output retry.
  void DiscardPendingRender() {
    {
      std::scoped_lock lock(render_mutex_);
      pending_render_ = false;
    }
    pending_baseline_ = {};
  }

  /// Builds exact frame metadata and includes rendered evidence only when diagnostics are enabled.
  [[nodiscard]] AnnotationImageMetadata RenderedImage(const AnnotationRenderState& description,
                                                      VisualExtent extent, std::uint64_t revision,
                                                      std::uint64_t clean,
                                                      std::uint64_t assist) const {
    AnnotationImageMetadata image{.frame = visual_frame(visual_source::identity, extent, revision),
                                  .assist_revision = assist,
                                  .input_document_epoch = description.document_epoch};
    image.frame.clean_revision = clean;
    if (diagnostics_.valid())
      image.diagnostics.emplace(
          AnnotationRenderedFacts{description.generation, description.document_epoch,
                                  description.scene_revision, description.editor});
    return image;
  }

  /// Renders the first refined image and permits cancellation before final promotion.
  detail::VisualRuntimeOwner::Notification StageRefinement(
      Runtime& runtime, VisualTrainingDocumentRead source, AnnotationOpen request,
      std::unique_ptr<document::AnnotationDocument> prepared,
      std::shared_ptr<const VisualTrainingMeaning> training,
      std::optional<VisualTrainingSource> source_facts, std::stop_token stop) {
    try {
      AnnotationRenderState first;
      prepared->CaptureRender(first);
      {
        std::scoped_lock lock(mutex_);
        first.document_epoch =
            common::types::advance_monotonic_identity(state_.input_document_epoch);
      }
      first.generation = common::types::advance_monotonic_identity(render_generation_);
      const auto target = request.target;
      const auto input = CopyInput(runtime, source.exact, &source);
      const auto clean = input.plane(0).plane();
      auto& algorithm = annotation_algorithm(runtime);
      OpenInput(algorithm, clean, request);
      auto out = runtime.AcquireOutput(stop);
      if (!out.valid())
        throw contracts::InvalidIntentError("First refined image could not be reserved");
      const auto baseline = BindClean(out, input.plane(0), target);
      runtime.PublishRetained(out, target.width, target.height,
                              [&](auto pixels, auto overlay, auto stream) {
                                algorithm.Render(first, clean, pixels, overlay, stream);
                              });
      runtime.FinalizeWorkspace(out, algorithm.WorkspaceCoverage(baseline));
      auto next = std::make_shared<Refinement>();
      next->document = std::move(prepared);
      next->meaning = std::move(training);
      next->render_generation = first.generation;
      auto& state = next->state;
      state.input_document_epoch = first.document_epoch;
      state.ready = true;
      state.training_source = std::move(source_facts);
      state.candidate_count = static_cast<std::uint32_t>(next->meaning->candidates.size());
      state.ui = next->document->ui();
      next->image = RenderedImage(first, target, out.revision(), out.revision(), 0);
      state.frame = next->image.frame;
      next->event = state;
      Completion install = [this, next]() noexcept {
        InstallRefinement(*next);
      };
      detail::VisualRuntimeOwner::Notification promote =
          [this, next, install = std::move(install)]() mutable noexcept {
            DiscardPendingRender();
            clean_epoch_ = next->state.input_document_epoch;
            clean_revision_ = next->pixels.revision();
            Post(std::move(install));
          };
      Post([this, next, policy = InputPolicy(runtime)] { ReserveRefinement(*next, policy); });
      // Shutdown may stop the input worker before it accepts this last mailbox
      // item. Both releases are bounded and the queued item retains its storage.
      std::stop_callback cancel(stop, [&] { next->input_ready.release(); });
      next->input_ready.acquire();
      if (stop.stop_requested())
        return AbortNotification();
      if (next->refusal)
        std::rethrow_exception(next->refusal);
      {
        std::scoped_lock lock(mutex_);
        if (stopping_ || state_.cancellation_requested || !renderer_.TryCompleteActiveWork())
          return AbortNotification();
      }
      next->pixels = runtime.CommitFinalizedOutput(std::move(out));
      return promote;
    } catch (const gpu::CudaContextFailure&) {
      throw;
    } catch (const gpu::ImageFailure&) {
      throw;
    } catch (const gpu::CudaError&) {
      throw;
    } catch (const std::exception& error) {
      throw contracts::InvalidIntentError(error.what());
    }
  }

  /// Borrows and prepares source documents on the renderer to avoid blocking input delivery.
  void OpenSource(AnnotationOpen request, std::optional<std::uint64_t> refine) {
    // Source borrowing and materialization can wait on another producer and
    // therefore belong to GPU preparation, never to the receive callback.
    {
      std::scoped_lock lock(mutex_);
      gpu_continuation_ = true;
    }
    if (!renderer_.SubmitDiscrete(
            [this, request, refine](Runtime& runtime, std::stop_token stop) mutable
                -> detail::VisualRuntimeOwner::Notification {
              if (stop.stop_requested() || CancelRequested())
                return AbortNotification();
              const auto crop = request.crop;
              const auto target = request.target;
              VisualDocumentRead ordinary;
              VisualTrainingDocumentRead held;
              auto& source = refine ? held.exact : ordinary;
              std::unique_ptr<document::AnnotationDocument> prepared;
              std::shared_ptr<const VisualTrainingMeaning> training;
              std::optional<VisualTrainingSource> source_facts;
              try {
                if (refine) {
                  if (request.source.source.kind != PresentationSourceKind::Live ||
                      !borrow_training_)
                    throw contracts::InvalidIntentError(
                        "Refine requires the selected held inference frame");
                  held = borrow_training_(request.source);
                } else
                  ordinary = borrow_source_(request.source);
                if (!source.valid() || !visual_product_matches_frame(request.source, source.pixels))
                  throw contracts::InvalidIntentError("Annotation source image is unavailable");
                const auto descriptor = source.pixels.plane(0U).plane().descriptor;
                if (descriptor.width > settings_.maximum_width ||
                    descriptor.height > settings_.maximum_height ||
                    !crop.fits_within(request.source.extent) || !target.valid() ||
                    target.width > crop.width || target.height > crop.height ||
                    target.width > settings_.maximum_width ||
                    target.height > settings_.maximum_height)
                  throw contracts::InvalidIntentError(
                      "Annotation import geometry is invalid or exceeds device bounds");
                if (refine) {
                  if (!held.materialize)
                    throw contracts::InvalidIntentError(
                        "Refine requires the selected held inference frame");
                  auto snapshot = held.materialize(*refine);
                  const auto& facts = snapshot.meaning.source;
                  if (facts.crop) {
                    const auto region = facts.sample_region;
                    if (!region.fits_within(target) ||
                        facts.target != VisualExtent{region.width, region.height} ||
                        facts.size != live::LiveSaveSize::Capture ||
                        (facts.original && facts.original->crop != facts.crop))
                      throw contracts::InvalidIntentError(
                          "The selected learning crop does not match the held image");
                    request.crop = region;
                    request.target = facts.target;
                  }
                  if (!*refine || snapshot.meaning.source.hold != *refine ||
                      snapshot.meaning.source.document != source.document->facts() ||
                      snapshot.meaning.source.document.resource != snapshot.scene.document ||
                      facts.capture.sampled.width != target.width ||
                      facts.capture.sampled.height != target.height ||
                      snapshot.scene.frame_width != request.target.width ||
                      snapshot.scene.frame_height != request.target.height ||
                      descriptor.width != target.width || descriptor.height != target.height ||
                      snapshot.origins.size() != snapshot.scene.objects.size())
                    throw contracts::InvalidIntentError(
                        "Training source does not match its pixels and native crop");
                  if (!snapshot.meaning.source.frame.valid() ||
                      !snapshot.meaning.source.capture.valid() ||
                      snapshot.meaning.candidates.size() > contracts::kAnnotationObjectCapacity)
                    throw contracts::InvalidIntentError(
                        "Training frame and capture provenance are invalid");
                  auto raw = snapshot.meaning.candidates.begin();
                  for (const auto& origin : snapshot.origins) {
                    if (origin.authored_layer) {
                      const auto& layers = snapshot.meaning.policy.layers;
                      if (origin.frame != snapshot.meaning.source.frame ||
                          origin.model != snapshot.meaning.source.model ||
                          !std::ranges::any_of(layers, [&](const auto& layer) {
                            return layer.id.value == *origin.authored_layer && layer.create_mask &&
                                   layer.target;
                          }))
                        throw contracts::InvalidIntentError(
                            "Training mask lacks its authored layer");
                      continue;
                    }
                    raw =
                        std::find_if(raw, snapshot.meaning.candidates.end(), [&](const auto& fact) {
                          return fact.decision.region == origin.index.region &&
                                 fact.decision.candidate == origin.index.candidate;
                        });
                    if (origin.frame != snapshot.meaning.source.frame ||
                        origin.model != snapshot.meaning.source.model ||
                        raw == snapshot.meaning.candidates.end())
                      throw contracts::InvalidIntentError(
                          "Training object lacks its original frame candidate");
                    ++raw;
                  }
                  prepared = document_.PrepareOpen(std::move(snapshot.scene), snapshot.origins);
                  source_facts = snapshot.meaning.source;
                  training =
                      std::make_shared<const VisualTrainingMeaning>(std::move(snapshot.meaning));
                } else {
                  auto scene = materialize_visual_document(*source.document, request.source.extent,
                                                           crop, target, &mask_readback_);
                  apply_annotation_profile(scene, request.learning_profile);
                  prepared = document_.PrepareOpen(std::move(scene), {});
                }
              } catch (const gpu::CudaContextFailure&) {
                throw;
              } catch (const gpu::ImageFailure&) {
                throw;
              } catch (const gpu::CudaError& error) {
                if (!refine || error.shared_failure())
                  throw;
                return AbortNotification(std::string(error.what()));
              } catch (const std::bad_alloc&) {
                return AbortNotification(
                    "Annotation source materialization exceeds available memory");
              } catch (const contracts::InvalidIntentError& error) {
                return AbortNotification(std::string(error.what()));
              } catch (const std::exception& error) {
                if (!refine)
                  throw;
                return AbortNotification(std::string(error.what()));
              }
              if (stop.stop_requested() || CancelRequested())
                return AbortNotification();
              if (refine)
                return StageRefinement(runtime, std::move(held), request, std::move(prepared),
                                       std::move(training), std::move(source_facts), stop);
              DiscardPendingRender();
              renderer_.SetOutputRetry(false);
              const auto input = CopyInput(runtime, source);
              auto& algorithm = annotation_algorithm(runtime);
              const auto plane = input.plane(0U).plane();
              std::exception_ptr preparation_failure;
              try {
                OpenInput(algorithm, plane, request);
              } catch (...) {
                preparation_failure = std::current_exception();
              }
              if (preparation_failure)
                return [this, preparation_failure] {
                  Post([this, preparation_failure] { Failed(preparation_failure); });
                };
              // Copy completion has committed receiver storage. A later Stop must
              // not leave that source paired with the old editable document.
              return [this, prepared = std::move(prepared),
                      policy = InputPolicy(runtime)]() mutable {
                Post([this, prepared = std::move(prepared), policy = std::move(policy)]() mutable {
                  InstallInputPolicy(policy);
                  static_cast<void>(CancelGesture());
                  document_.Install(*prepared);
                  FinishReplacement(Replacement::Open);
                  diagnostics_.Emit([&] {
                    return VisualDiagnosticFact{
                      .system = contracts::DiagnosticOwner::Annotation,
                      .operation = VisualDiagnosticOperation::DocumentOpened,
                      .device = settings_.device,
                      .generation = document_.ui().document_revision};
                  });
                });
              };
            },
            AbortNotification(), refine.has_value(), {},
            refine ? std::optional{detail::VisualRuntimeOwner::RetainedReceiver{
                       2, "Previous editable images are still in use"}}
                   : std::nullopt,
            refine ? detail::VisualRuntimeOwner::StagedRefusal{[this](std::exception_ptr failure) {
              return RefineRefusal(failure);
            }}
                   : detail::VisualRuntimeOwner::StagedRefusal{}))
      AbortGpuCommand("Annotation renderer is unavailable");
  }

  /// Releases command reservations and resumes pending rendering after cancellation or refusal.
  void AbortGpuCommand(std::optional<std::string> rejection = {}) {
    {
      std::scoped_lock lock(render_mutex_);
      if (pending_render_)
        static_cast<void>(renderer_.NotifyContinuation());
    }
    {
      std::scoped_lock lock(mutex_);
      gpu_continuation_ = refinement_reserved_ = false;
    }
    if (rejection)
      Reject(std::move(*rejection), true);
    else
      InstallUi(true);
  }

  /// Owns any failure text across renderer notification and input worker completion. Cancellation
  /// and allocation failure fit inline.
  template <class Reason = std::nullopt_t>
  detail::VisualRuntimeOwner::Notification AbortNotification(Reason reason = std::nullopt) {
    return [this, reason = std::move(reason)]() mutable {
      Post([this, reason = std::move(reason)]() mutable { AbortGpuCommand(std::move(reason)); });
    };
  }

  /// Applies the sampled support color only after successful uncancelled sampling.
  void FinishSample(AnnotationPointer pointer, std::optional<contracts::AnnotationColor> color) {
    const bool cancelled = CancelRequested();
    {
      std::scoped_lock lock(mutex_);
      gpu_continuation_ = sampling_ = false;
      SettleBusy();
    }
    if (cancelled || !color) {
      InstallUi(false);
      return;
    }
    if (!document_.ResolveTarget(pointer)) {
      Reject("The sampled annotation target no longer exists", false);
      return;
    }
    const auto object = document_.ui().scene.objects.at(*pointer.target.object);
    auto supported = object.sup;
    supported.center = *color;
    supported.sampling = true;
    auto selected = document_.Edit({.value = AnnotationObjectEdit{*pointer.target.object}});
    const bool selection_changed = selected.render_changed;
    auto result = selected.outcome == document::DocumentOutcome::Applied
                      ? document_.Edit({.value = AnnotationMaskColorsEdit{supported, object.nosup}})
                      : std::move(selected);
    result.render_changed = result.render_changed || selection_changed;
    ApplyResult(std::move(result), false);
  }

  /// Schedules an ordered GPU pick and pauses further input until completion.
  void Sample(AnnotationPointer pointer) {
    {
      std::scoped_lock lock(mutex_);
      gpu_continuation_ = sampling_ = true;
      state_.busy = true;
    }
    InstallUi(false);
    if (!renderer_.SubmitOrdered([this, pointer](Runtime& runtime, std::stop_token stop)
                                     -> detail::VisualRuntimeOwner::Notification {
          std::optional<contracts::AnnotationColor> color;
          if (!stop.stop_requested() && !CancelRequested())
            color = annotation_algorithm(runtime).Sample(pointer.point);
          return [this, pointer, color] {
            Post([this, pointer, color] { FinishSample(pointer, color); });
          };
        }))
      throw contracts::UnavailableError("Annotation color sampling is unavailable");
  }

  /// Freezes editor facts and invalidates assist previews for a changed selection.
  AnnotationSnapshot CaptureUi(bool settle) {
    std::scoped_lock lock(mutex_);
    auto target = ReviewTarget();
    if (assist_preview_ && (state_.review_target.revision != target.revision ||
                            state_.review_target.object != target.object ||
                            state_.review_target.category != target.category)) {
      state_.assist.preview = false;
      assist_preview_.reset();
      recipe_revision_ = common::types::advance_monotonic_identity(recipe_revision_);
      target = ReviewTarget();
    }
    state_.ui = document_.ui();
    state_.review_target = target;
    if (settle)
      SettleCommand();
    AdvanceUi();
    return state_;
  }

  /// Removes one pending command and recomputes outstanding work.
  void SettleCommand() noexcept {
    active_command_ = false;
    if (pending_commands_)
      --pending_commands_;
    SettleBusy();
  }

  /// Derives busy state from queued work and sampling, clearing the cancellation flag.
  void SettleBusy() noexcept {
    state_.busy = pending_commands_ != 0U || sampling_;
    state_.cancellation_requested = false;
  }

  /// Delivers the refreshed editor snapshot with optional command settlement.
  void InstallUi(bool settle) { Publish(AnnotationChanged{CaptureUi(settle)}); }

  /// Emits gated render evidence linking source, document and output revisions.
  void DiagnoseRender(VisualDiagnosticOperation operation, const AnnotationRenderState& description,
                      const Runtime::CompletedOutput* baseline = nullptr,
                      std::uint64_t revision = 0U) const noexcept {
    diagnostics_.Emit([&] {
      return VisualDiagnosticFact{
        .system = contracts::DiagnosticOwner::Annotation,
        .operation = operation,
        .device = settings_.device,
        .generation = description.generation,
        .value = description.scene_revision,
        .detail = description.document_epoch,
        .context = {
          .capacity_width = description.scene ? description.scene->frame_width : 0U,
          .capacity_height = description.scene ? description.scene->frame_height : 0U,
          .frame_revision = revision,
          .condition = baseline && baseline->valid() ? 1U : 0U,
          .source = {.source_session = presentation_source_session(visual_source::identity.kind),
                     .source_instance = visual_source::identity.instance,
                     .source_revision = revision}}};
    });
  }

  /// Replaces the pending render with a fresh immutable document description.
  void QueueRender() {
    {
      std::scoped_lock lock(mutex_);
      if (!state_.ready)
        return;
      scratch_render_.document_epoch = state_.input_document_epoch;
    }
    document_.CaptureRender(scratch_render_);
    scratch_render_.assist_preview = assist_preview_;
    scratch_render_.assist_revision = assist_preview_ ? recipe_revision_ : 0;
    scratch_render_.generation = render_generation_ =
        mmltk::common::types::advance_monotonic_identity(render_generation_);
    {
      std::scoped_lock lock(render_mutex_);
      std::swap(scratch_render_, pending_description_);
      pending_render_ = true;
      DiagnoseRender(VisualDiagnosticOperation::AnnotationRenderQueued, pending_description_);
    }
    if (!renderer_.NotifyContinuation())
      throw contracts::UnavailableError("Annotation renderer is unavailable");
  }

  /// Preserves the baseline across output pressure and publishes only the matching document epoch.
  void RenderPending(Runtime& runtime, std::stop_token stop) {
    if (stop.stop_requested())
      return;
    {
      std::scoped_lock lock(render_mutex_);
      if (!pending_render_) {
        renderer_.SetOutputRetry(false);
        return;
      }
    }
    if (!pending_baseline_.valid())
      pending_baseline_ = runtime.Completed();
    if (diagnostics_.valid()) {
      std::scoped_lock lock(render_mutex_);
      DiagnoseRender(VisualDiagnosticOperation::AnnotationOutputAcquireStarted,
                     pending_description_, &pending_baseline_);
    }
    auto output = renderer_.TryAcquireOutput(runtime, pending_baseline_,
                                             mmltk::frameworks::gpu::ImagePlanePreservation::Clean);
    if (!output.valid()) {
      if (diagnostics_.valid()) {
        std::scoped_lock lock(render_mutex_);
        DiagnoseRender(VisualDiagnosticOperation::AnnotationOutputUnavailable, pending_description_,
                       &pending_baseline_);
      }
      return;
    }
    {
      std::scoped_lock lock(render_mutex_);
      if (!pending_render_)
        return;
      std::swap(active_description_, pending_description_);
      pending_render_ = false;
    }
    const auto& description = active_description_;
    DiagnoseRender(VisualDiagnosticOperation::AnnotationOutputAcquired, description,
                   &pending_baseline_);
    const VisualExtent extent{description.scene->frame_width, description.scene->frame_height};
    const bool fresh_source = clean_epoch_ != description.document_epoch;
    const auto input = runtime.BorrowInput();
    const auto baseline = BindClean(output, input.plane(0), extent);
    runtime.PublishRetained(
        output, extent.width, extent.height,
        [&](auto clean, auto semantic, auto stream) {
          annotation_algorithm(runtime).Render(description, input.plane(0U).plane(), clean,
                                               semantic, stream);
        },
        mmltk::frameworks::gpu::ImageSubmission::Enqueue);
    runtime.FinalizeWorkspace(output, annotation_algorithm(runtime).WorkspaceCoverage(baseline));
    renderer_.DeferCompletion(
        runtime, [this, &runtime, output = std::move(output), fresh_source, extent]() mutable {
          const auto& completed_description = active_description_;
          auto completed = runtime.CommitOutput(std::move(output));
          if (fresh_source) {
            clean_epoch_ = completed_description.document_epoch;
            clean_revision_ = runtime.OutputFacts().revision;
          }
          const auto revision = runtime.OutputFacts().revision;
          auto image = RenderedImage(completed_description, extent, revision, clean_revision_,
                                     completed_description.assist_revision);
          {
            std::scoped_lock lock(mutex_);
            if (!state_.ready)
              return;
            if (completed_description.document_epoch != state_.input_document_epoch)
              return;
            if (training_)
              reviewed_pixels_ = std::move(completed);
            state_.frame = image.frame;
            image_ = std::move(image);
          }
          Publish(VisualSourceChanged{});
          DiagnoseRender(VisualDiagnosticOperation::AnnotationRenderPublished,
                         completed_description, &pending_baseline_, revision);
        });
  }

  /// Reports a refused request together with updated editor state.
  void Reject(std::string detail, bool settle) {
    Publish(AnnotationFailed{CaptureUi(settle), std::move(detail)});
  }

  /// Retires failed renderer storage and transfers combined failure reporting to the reducer.
  void RendererFailed(std::exception_ptr failure) noexcept {
    pending_baseline_ = {};
    failure = mmltk::frameworks::gpu::combine_image_failures(failure,
                                                             renderer_.FinishDeferredRetirement());
    clean_epoch_ = clean_revision_ = 0U;
    {
      std::scoped_lock lock(render_mutex_);
      pending_render_ = false;
    }
    try {
      Post([this, failure] { Failed(failure); });
    } catch (...) {
      std::terminate();
    }
  }

  /// Settles only the failing operation so later queued imports can restore editing.
  void Failed(std::exception_ptr failure) noexcept {
    auto detail = visual_failure_detail(failure, "Annotation worker failed");
    AnnotationSnapshot failed;
    static_cast<void>(CancelGesture());
    {
      std::scoped_lock lock(mutex_);
      // Failure settles the executing operation. Later admitted commands
      // retain their order, including an Open that can restore the source.
      gpu_continuation_ = refinement_reserved_ = sampling_ = false;
      reviewed_pixels_ = {};
      state_.ready = false;
      state_.frame = {};
      image_.diagnostics.reset();
      if (active_command_)
        SettleCommand();
      else
        SettleBusy();
      state_.ui = document_.ui();
      AdvanceUi();
      failed = state_;
    }
    report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Annotation,
                                 settings_.device, detail);
    Publish(AnnotationFailed{std::move(failed), std::move(detail)});
    input_worker_.Wake();
  }

  /// Delivers a typed visual event without propagating sink exceptions.
  template <class Event>
  void Publish(Event event) noexcept {
    publish_visual_event_noexcept(events_, event_type{std::move(event)});
  }

  /// Limits imported geometry and identifies the GPU for worker diagnostics.
  VisualDeviceSettings settings_;
  /// Borrows exact source pixels and scene content for ordinary imports.
  ExactVisualDocumentBorrower borrow_source_;
  /// Provides held inference content and deferred training document materialization.
  HeldVisualTrainingBorrower borrow_training_;
  /// Receives control, image and failure notifications from the subsystem.
  SystemEventSink<event_type> events_;
  /// Collects optional observations of rendering and document operations.
  VisualDiagnosticSink diagnostics_;
  /// Protects published snapshots, command admission and worker mailboxes.
  mutable std::mutex mutex_;
  /// Holds current editor, publication and interaction observations.
  AnnotationSnapshot state_;
  /// Describes the exact product named by the current frame.
  AnnotationImageMetadata image_;
  /// Orders commands and gestures around changes in peer ownership.
  WorkspaceInputQueue<InputRecord> input_;
  /// Stores the next completion to run on the input worker.
  Completion completion_;
  /// Parks a completed publication receipt during refinement promotion.
  std::optional<AnnotationTrainingSave> training_result_;
  /// Identifies the workspace peer currently authorized to send mouse events.
  std::uint64_t input_epoch_ = 0U;
  /// Allocates nonzero identifiers for successive left-button gestures.
  std::uint64_t next_interaction_ = 0U;
  /// Counts admitted commands awaiting settlement, including the active command.
  std::size_t pending_commands_ = 0U;
  /// Distinguishes an executing command from asynchronous work during failure recovery.
  bool active_command_ = false;
  /// Defers writer receipts while replacement snapshots are promoted.
  bool refinement_reserved_ = false;
  /// Retains the current interaction sequence and native target across mouse motion.
  std::optional<AnnotationPointer> pointer_;
  /// Suppresses edit motion while the viewport owns a right-button pan.
  bool right_pressed_ = false;
  /// Pauses ordinary input until GPU work posts its continuation.
  bool gpu_continuation_ = false;
  /// Keeps busy state active during an outstanding color pick.
  bool sampling_ = false;
  /// Rejects further input and requests cancellation across workers.
  bool stopping_ = false;
  /// Owns editable scene and journal state on the ordered input worker.
  document::AnnotationDocument document_;
  /// Restores input thread placement as the worker exits.
  std::optional<mmltk::common::system::ScopedExecutionPolicy> input_policy_;
  /// Assigns increasing identities to queued document renderings.
  std::uint64_t render_generation_ = 0U;
  /// Provides input-owned storage for preparing the next render.
  AnnotationRenderState scratch_render_;
  /// Keeps the latest requested description available for renderer acquisition.
  AnnotationRenderState pending_description_;
  /// Remains exclusively available to the renderer through GPU completion.
  AnnotationRenderState active_description_;
  /// Serializes description exchanges between reducer and rendering worker.
  std::mutex render_mutex_;
  /// Indicates that a newer description awaits a writable image slot.
  bool pending_render_ = false;
  /// Retains completed output across retries caused by receiver capacity pressure.
  Runtime::CompletedOutput pending_baseline_;
  /// Defines the selected source rectangle for direct clean-plane binding.
  VisualRegion input_crop_{};
  /// Identifies which installed document supplied the current clean pixels.
  std::uint64_t clean_epoch_ = 0U;
  /// Preserves clean image identity across semantic-only redraws.
  std::uint64_t clean_revision_ = 0U;
  /// Shares original training meaning with candidate reads and reviewed publications.
  std::shared_ptr<const VisualTrainingMeaning> training_;
  /// Pins a completed image for assist evaluation and training saves.
  Runtime::CompletedOutput reviewed_pixels_;
  /// Keeps the active overlay alive across render description handoffs.
  std::shared_ptr<gpu::ImageBuffer> assist_preview_;
  /// Reuses five preview allocations only when no external render retains them.
  std::array<std::shared_ptr<gpu::ImageBuffer>, 5> preview_buffers_{};
  /// Orders GPU work for generating selection overlays.
  std::unique_ptr<gpu::ImageStream> assist_stream_;
  /// Tracks device placement for assist workspace and preview buffer reuse.
  std::optional<gpu::DeviceContext> assist_context_;
  /// Reuses image sampling and selection resources on the current GPU.
  std::unique_ptr<raster::ImageAssistWorkspace> assist_workspace_;
  /// Retains undone clicks available for ordered seed restoration.
  std::vector<backend::imaging::AssistSeed> redo_seeds_;
  /// Invalidates stale preview applications when assist history or selection changes.
  std::uint64_t recipe_revision_{};
  /// Serializes reviewed publication separately from interactive document work.
  document::AnnotationTrainingWriter writer_;
  /// Owns ordered GPU commands, output publication and image retirement.
  detail::VisualRuntimeOwner renderer_;
  /// Serializes editable state changes and completion receipt installation.
  mmltk::frameworks::gpu::SystemImageWorker input_worker_;
};

AnnotationSystem::AnnotationSystem(VisualDeviceSettings settings, VisualRuntimeFactory factory,
                                   ExactVisualDocumentBorrower borrow_source,
                                   HeldVisualTrainingBorrower borrow_training,
                                   SystemEventSink<event_type> events,
                                   VisualDiagnosticSink diagnostics)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), std::move(borrow_source),
                                   std::move(borrow_training), std::move(events), diagnostics)) {
}

AnnotationSystem::~AnnotationSystem() = default;

AnnotationSnapshot AnnotationSystem::Open(AnnotationOpen request) {
  return impl_->Open(std::move(request));
}

AnnotationSnapshot AnnotationSystem::Refine(AnnotationRefineRequest request) {
  if (!request.source.valid() || !request.hold)
    throw contracts::InvalidIntentError("Refine requires a held frame");
  return impl_->Admit(std::move(request));
}

AnnotationSnapshot AnnotationSystem::Assist(AnnotationAssistRequest request) {
  return impl_->Admit(std::move(request));
}

AnnotationSnapshot AnnotationSystem::SaveTrainingSample(AnnotationReviewTarget target) {
  return impl_->Admit(target);
}

AnnotationSnapshot AnnotationSystem::ConfirmTrainingSample(AnnotationTrainingSave receipt) {
  return impl_->Admit(std::move(receipt));
}

AnnotationCandidateResult AnnotationSystem::ReadCandidate(
    AnnotationCandidateRequest request) const {
  return impl_->ReadCandidate(request);
}

void AnnotationSystem::Input(WorkspaceMouse mouse) {
  impl_->Input(std::move(mouse));
}

void AnnotationSystem::SetInputPeer(std::uint64_t epoch) {
  impl_->SetInputPeer(epoch);
}

AnnotationSnapshot AnnotationSystem::Edit(AnnotationEditRequest request) {
  return impl_->Edit(std::move(request));
}

AnnotationSnapshot AnnotationSystem::Save(AnnotationSave request) {
  return impl_->Save(std::move(request));
}

AnnotationSnapshot AnnotationSystem::Load(AnnotationLoad request) {
  return impl_->Load(std::move(request));
}

AnnotationSnapshot AnnotationSystem::Stop() noexcept {
  return impl_->Stop();
}

void AnnotationSystem::PeerClosed() noexcept {
  impl_->PeerClosed();
}

void AnnotationSystem::Shutdown() noexcept {
  impl_->Shutdown();
}

bool AnnotationSystem::stopped() const noexcept {
  return impl_->stopped();
}

// CLEANUP-IGNORE: These direct methods expose Annotation's sealed owner; Live and Upscale retain independent system ownership.
AnnotationSnapshot AnnotationSystem::snapshot() const {
  return impl_->snapshot();
}

std::optional<AnnotationImageMetadata> AnnotationSystem::ImageSnapshot(
    const VisualFrame& frame) const {
  return impl_->ImageSnapshot(frame);
}

VisualSourceObservation AnnotationSystem::ObserveSource() const {
  return visual_source::Observe(impl_->mutex_, impl_->state_);
}

mmltk::frameworks::gpu::BorrowedImageProductReadView AnnotationSystem::BorrowFrame() const {
  return impl_->BorrowFrame();
}

VisualDocumentRead AnnotationSystem::BorrowDocument(const VisualFrame& frame) const {
  if (!frame.valid() || frame.source != visual_source::identity)
    return {};
  auto pixels = borrow_matching_visual_product(frame, BorrowFrame());
  if (!pixels.valid())
    return {};
  auto blank = std::make_shared<VisualDocument>();
  blank->scene.document = contracts::WorkspaceResource::From("direct://annotation", frame.revision);
  blank->scene.categories.push_back({.value = "object"});
  return {std::move(pixels), std::move(blank)};
}

detail::VisualRuntimeOwner& AnnotationSystem::WorkspaceOwner() const noexcept {
  return impl_->renderer_;
}
template class VisualWorkspaceProducer<AnnotationSystem>;
}  // namespace mmltk::controller
