#include <new>
#include <semaphore>
#include <stop_token>
#include <type_traits>
#include "detail/annotation_training_writer.h"
#include "src/backend/imaging/raster/image_assist.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/controller/presentation/visual_training_document.h"
#include "src/controller/presentation/workspace_input.h"
#include "src/controller/subsystems/annotation/annotation_system.h"
#include "src/controller/subsystems/annotation/detail/annotation_document.h"
#include "src/controller/subsystems/annotation/detail/annotation_render_state.h"
#include "src/controller/presentation/visual_runtime_owner.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/runtime/system_image_worker.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <filesystem>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include "src/common/types/generation.h"
namespace mmltk::controller {
namespace {
namespace document = subsystems::annotation;
namespace live = backend::media::live;
namespace raster = backend::imaging::raster;
namespace gpu = frameworks::gpu;
using Runtime = mmltk::frameworks::gpu::SystemImageRuntime;
[[nodiscard]] AnnotationAlgorithm& annotation_algorithm(Runtime& runtime) {
 auto* algorithm = dynamic_cast<AnnotationAlgorithm*>(runtime.model());
 if (!algorithm) throw std::runtime_error("Annotation renderer is unavailable");
 return *algorithm;
}
}  // namespace
class AnnotationSystem::Impl final {
 VisualDocument::MaskScratch mask_readback_;
 friend class AnnotationSystem;
 using Command = std::variant<AnnotationOpen, AnnotationEditRequest, AnnotationSave, AnnotationLoad, AnnotationRefineRequest, AnnotationAssistRequest, AnnotationReviewTarget, AnnotationTrainingSave>;
 struct PeerBoundary final {};
 using InputRecord = std::variant<WorkspaceMouse, Command, PeerBoundary>;
 using Completion = std::move_only_function<void()>;

public:
 Impl(const VisualDeviceSettings settings, VisualRuntimeFactory factory, ExactVisualDocumentBorrower borrow_source, HeldVisualTrainingBorrower borrow_training, SystemEventSink<event_type> events,
  const VisualDiagnosticSink diagnostics)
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
       renderer_(std::move(factory), [this](std::exception_ptr failure) { RendererFailed(failure); }),
       input_worker_([this](std::stop_token stop) { Reduce(stop); }, [this](std::exception_ptr failure) { Failed(failure); }, [this] {
        if (input_policy_) {
         input_policy_->Restore();
         input_policy_.reset();
        }
       }) {
  redo_seeds_.reserve(backend::imaging::kAssistSeedCapacity);
  if (!settings_.valid() || !borrow_source_) throw contracts::InvalidIntentError("Annotation device settings are invalid");
  renderer_.RegisterContinuation([this](Runtime& runtime, std::stop_token stop) {
   RenderPending(runtime, stop);
   return detail::VisualRuntimeOwner::Notification{};
  }, {}, true, detail::VisualRuntimeOwner::ContinuationCancellation::PreserveOrderedInput);
 }
 ~Impl() { Shutdown(); }
 [[nodiscard]] AnnotationSnapshot Open(AnnotationOpen request) {
  if (!request.source.valid()) throw contracts::InvalidIntentError("Annotation source image is unavailable");
  return Admit(Command{std::move(request)});
 }
 [[nodiscard]] AnnotationSnapshot Edit(AnnotationEditRequest request) { return Admit(Command{std::move(request)}); }
 [[nodiscard]] AnnotationSnapshot Save(AnnotationSave request) {
  if (request.destination.empty()) throw contracts::InvalidIntentError("Annotation save destination is unavailable");
  return Admit(Command{std::move(request)});
 }
 [[nodiscard]] AnnotationSnapshot Load(AnnotationLoad request) {
  if (request.source.empty()) throw contracts::InvalidIntentError("Annotation document path is unavailable");
  return Admit(Command{std::move(request)});
 }
 void SetInputPeer(std::uint64_t epoch) {
  {
   std::scoped_lock lock(mutex_);
   if (input_epoch_ != epoch) input_.Push(PeerBoundary{});
   input_epoch_ = epoch;
  }
  input_worker_.Wake();
 }
 void Input(WorkspaceMouse mouse) {
  {
   std::scoped_lock lock(mutex_);
   if (stopping_) throw contracts::UnavailableError("Annotation input worker is unavailable");
   if (!mouse.valid() || mouse.source != PresentationSourceKind::Annotation || mouse.peer_epoch != input_epoch_) throw contracts::InvalidIntentError("Annotation mouse ownership is invalid");
   input_.Push(std::move(mouse));
  }
  input_worker_.Wake();
 }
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
 [[nodiscard]] bool stopped() const noexcept { return input_worker_.stopped() && renderer_.stopped(); }
 [[nodiscard]] std::optional<AnnotationImageMetadata> ImageSnapshot(const VisualFrame& frame) const {
  std::scoped_lock lock(mutex_);
  if (state_.frame != frame) return std::nullopt;
  return image_;
 }
 [[nodiscard]] AnnotationSnapshot snapshot() const {
  std::scoped_lock lock(mutex_);
  return state_;
 }
 [[nodiscard]] VisualSourceObservation ObserveSource() const {
  std::scoped_lock lock(mutex_);
  return visual_source::Observe(state_);
 }
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const {
  VisualFrame committed;
  {
   std::scoped_lock lock(mutex_);
   committed = state_.frame;
  }
  return borrow_matching_visual_product(committed, renderer_);
 }

private:
 [[nodiscard]] AnnotationSnapshot Admit(Command command) {
  AnnotationSnapshot admitted;
  {
   std::scoped_lock lock(mutex_);
   if (stopping_) throw contracts::UnavailableError("Annotation input worker is unavailable");
   input_.Push(std::move(command));
   ++pending_commands_;
   if (!state_.busy) state_.cancellation_requested = false;
   state_.busy = true;
   AdvanceUi();
   admitted = state_;
  }
  input_worker_.Wake();
  return admitted;
 }
 void AdvanceUi() {
  const auto next = common::types::advance_monotonic_identity(state_.revision);
  if (refinement_reserved_) static_cast<void>(common::types::advance_monotonic_identity(next));
  state_.revision = state_.ui_revision = next;
 }
 void Post(Completion completion) noexcept {
  {
   std::scoped_lock lock(mutex_);
   completion_ = std::move(completion);
  }
  input_worker_.Wake();
 }
 void Reduce(std::stop_token stop) {
  while (!stop.stop_requested()) {
   Completion completion;
   std::optional<AnnotationTrainingSave> receipt;
   std::optional<InputRecord> record;
   {
    std::scoped_lock lock(mutex_);
    if (stopping_) return;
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
   if (!record) return;
   std::visit([this](auto value) {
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
     if (preview_changed && ready) QueueRender();
    }
   }, std::move(*record));
  }
 }
 [[nodiscard]] bool CancelGesture() noexcept {
  pointer_.reset();
  right_pressed_ = false;
  return document_.PeerClosed();
 }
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
   if (CancelGesture() && ready) QueueRender();
   return;
  }
  if (!ready) {
   static_cast<void>(CancelGesture());
   if (mouse.kind == WorkspaceMouseKind::Press && mouse.button == WorkspaceMouseButton::Left && mouse.point) Reject("Annotation source image is unavailable", false);
   return;
  }
  if (mouse.button == WorkspaceMouseButton::Right) {
   if (mouse.kind == WorkspaceMouseKind::Press) right_pressed_ = true;
   if (mouse.kind == WorkspaceMouseKind::Release) right_pressed_ = false;
  }
  // Right-button movement belongs to the local viewport pan. Its native
  // record is consumed without moving an overlapping left-button edit.
  if (mouse.kind == WorkspaceMouseKind::Motion && right_pressed_) return;
  const bool begin = mouse.kind == WorkspaceMouseKind::Press && mouse.button == WorkspaceMouseButton::Left;
  const bool end = mouse.kind == WorkspaceMouseKind::Release && mouse.button == WorkspaceMouseButton::Left;
  if (!begin && !end && mouse.kind != WorkspaceMouseKind::Motion) return;
  if (begin) {
   if (!mouse.point) return;
   if (!document_.ui().scene.frame_ready) {
    Reject("Annotation image coordinates are unavailable", false);
    return;
   }
   if (document_.PeerClosed()) QueueRender();
   pointer_.emplace();
   pointer_->interaction_id = next_interaction_ = mmltk::common::types::advance_monotonic_identity(next_interaction_);
   pointer_->sequence = 1U;
   pointer_->phase = contracts::AnnotationPointerPhase::Begin;
  } else {
   if (!pointer_) return;
   ++pointer_->sequence;
   pointer_->phase = end ? contracts::AnnotationPointerPhase::End : contracts::AnnotationPointerPhase::Update;
  }
  if (mouse.point) pointer_->point = {mouse.point->x, mouse.point->y};
  pointer_->brush_radius = mouse.brush_radius;
  auto pointer = *pointer_;
  if (!document_.ResolveTarget(pointer)) {
   if (CancelGesture() && ready) QueueRender();
   Reject("Annotation gesture target is unavailable", false);
   return;
  }
  pointer_ = pointer;
  const auto prior = document_.ui().scene_revision;
  auto result = document_.Pointer(pointer);
  if (end) pointer_.reset();
  if (result.outcome != document::DocumentOutcome::Applied) Reject(std::move(result.detail), false);
  if (prior != document_.ui().scene_revision) InstallUi(false);
  if (result.render_changed) QueueRender();
  if (result.outcome == document::DocumentOutcome::Applied && end && document_.ui().editor.tool == contracts::AnnotationTool::ColorSample &&
      document_.ToolAvailable(contracts::AnnotationTool::ColorSample, pointer.target.object))
   Sample(pointer);
 }
 [[nodiscard]] bool CancelRequested() const {
  std::scoped_lock lock(mutex_);
  return state_.cancellation_requested || stopping_;
 }
 void Execute(Command command) {
  {
   std::scoped_lock lock(mutex_);
   active_command_ = true;
  }
  if (CancelRequested()) {
   InstallUi(true);
   return;
  }
  std::visit([this](auto request) {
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
     OpenSource({request.source, {0, 0, request.source.extent.width, request.source.extent.height}, request.source.extent}, request.hold);
   } else if constexpr (std::same_as<Request, AnnotationAssistRequest>)
    StartAssist(std::move(request));
   else if constexpr (std::same_as<Request, AnnotationReviewTarget> || std::same_as<Request, AnnotationTrainingSave>)
    SaveReviewed(std::move(request));
   else if constexpr (std::same_as<Request, AnnotationLoad>) {
    try {
     // Admission and file I/O run on the same ordered document worker as edits.
     // A file supplies meaning only; the current receiver-owned pixels remain
     // paired by resource identity and checked geometry before replacement.
     {
      std::scoped_lock lock(mutex_);
      if (!state_.ready) throw contracts::InvalidIntentError("Annotation reload requires a ready paired image");
     }
     auto loaded = document::load_annotation_document(document_.ui().scene, request.source);
     if (!loaded) throw contracts::InvalidIntentError("Annotation document is invalid or does not match the current source image and geometry");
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
     {
      std::scoped_lock lock(mutex_);
      DetachTraining();
      state_.legacy_source_attached = loaded->legacy_source_attached;
      state_.input_document_epoch = mmltk::common::types::advance_monotonic_identity(state_.input_document_epoch);
     }
     InstallUi(true);
     QueueRender();
    } catch (const std::exception& error) { Reject(error.what(), true); }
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
    const auto result = [&] {
     if constexpr (std::same_as<Request, AnnotationSave>)
      return document_.Save(request.destination);
     else {
      pointer_.reset();
      return document_.Edit(request.edit);
     }
    }();
    if (result.outcome == document::DocumentOutcome::Applied)
     InstallUi(true);
    else
     Reject(result.detail, true);
    if (result.render_changed) QueueRender();
    if constexpr (std::same_as<Request, AnnotationEditRequest>) {
     if (result.outcome == document::DocumentOutcome::Applied)
      diagnostics_.Emit([&] {
       return VisualDiagnosticFact{
        .system = contracts::DiagnosticOwner::Annotation, .operation = VisualDiagnosticOperation::DocumentEdited, .device = settings_.device, .generation = document_.ui().document_revision
       };
      });
    }
   }
  }, std::move(command));
 }
 // Called under mutex on the ordered document worker during a source cutover.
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
 AnnotationReviewTarget ReviewTarget() const noexcept {
  const auto& ui = document_.ui();
  return {
   state_.input_document_epoch, training_ ? training_->source.document.meaning_identity : 0, ui.document_revision,
   ui.editor.selected_object ? document_.identities()[*ui.editor.selected_object].object : 0, recipe_revision_, ui.editor.selected_category
  };
 }
 AnnotationCandidateResult ReadCandidate(AnnotationCandidateRequest request) const {
  std::scoped_lock lock(mutex_);
  if (!training_ || request.epoch != state_.input_document_epoch || request.meaning != training_->source.document.meaning_identity || request.index >= training_->candidates.size())
   throw contracts::InvalidIntentError("Training candidate source expired");
  return {request, training_->candidates[request.index]};
 }
 template <class Request>
 void SaveReviewed(Request request) {
  try {
   std::unique_lock lock(mutex_);
   const auto prior = state_.training_save;
   if (prior.generation && prior.sample.disposition == live::LiveSampleDisposition::Pending) throw std::runtime_error("Reviewed publication is pending");
   if constexpr (std::same_as<Request, AnnotationTrainingSave>) {
    if (!prior.generation || prior.sample.disposition != live::LiveSampleDisposition::Uncertain || request.generation != prior.generation || request.sample != prior.sample ||
        request.epoch != prior.epoch || request.revision != prior.revision || request.first != prior.first || request.last != prior.last)
     throw std::runtime_error("Original uncertain publication is unavailable");
    writer_.Confirm(prior);
    state_.training_save.sample.disposition = live::LiveSampleDisposition::Pending;
   } else {
    if (!training_ || !state_.ready || !document_.ui().scene.frame_ready || request != ReviewTarget() || !reviewed_pixels_.valid()) throw std::runtime_error("Reviewed document or pixels expired");
    if (prior.generation && prior.sample.disposition == live::LiveSampleDisposition::Uncertain) throw std::runtime_error("Confirm the unresolved reviewed publication first");
    const auto& source = training_->source;
    if (!source.save_error.empty() || source.destination.empty()) throw std::runtime_error(source.save_error.empty() ? "No training destination" : source.save_error);
    const auto generation = common::types::advance_monotonic_identity(prior.generation);
    AnnotationTrainingSave receipt{generation, request.epoch, request.revision, {source.frame, source.model, generation, 1, live::LiveSampleOrigin::Reviewed}};
    AnnotationRenderState frozen;
    document_.CaptureRender(frozen);
    document::AnnotationTrainingWriter::Revision captured{training_, std::move(frozen.scene), std::move(frozen.identities), reviewed_pixels_};
    writer_.Write(receipt, std::move(captured));
    state_.training_save = std::move(receipt);
   }
   lock.unlock();
   InstallUi(true);
  } catch (const std::exception& e) { Reject(e.what(), true); }
 }
 void TrainingFinished(AnnotationTrainingSave result) {
  AnnotationSnapshot snapshot;
  {
   std::scoped_lock lock(mutex_);
   if (state_.training_save.generation != result.generation) return;
   state_.training_save = std::move(result);
   AdvanceUi();
   snapshot = state_;
  }
  Publish(AnnotationChanged{std::move(snapshot)});
 }
 void StartAssist(AnnotationAssistRequest request) {
  using Op = AnnotationAssistOperation;
  AnnotationAssistState draft;
  Runtime::CompletedOutput product;
  try {
   if (!frameworks::reflection::enum_contains(request.operation) || !frameworks::reflection::enum_contains(request.application) || !frameworks::reflection::enum_contains(request.click.operation) ||
       !std::isfinite(request.opacity) || request.opacity < 0 || request.opacity > 1)
    throw std::invalid_argument("Invalid Annotation assist request");
   std::unique_lock lock(mutex_);
   if (!state_.ready || !training_ || !document_.ui().scene.frame_ready || request.target != ReviewTarget() || !reviewed_pixels_.valid())
    throw std::invalid_argument("Annotation assist target or source expired");
   const auto op = request.operation;
   if ((op == Op::Pick || op == Op::Seed || op == Op::Apply) && (request.drawn != state_.frame || !request.drawn.valid() || (op == Op::Apply && image_.assist_revision != recipe_revision_)))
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
    if (!request.recipe.valid() || request.recipe.seeds != draft.recipe.seeds) throw std::invalid_argument("Assist recipe or seed history is invalid");
    draft.recipe = std::move(request.recipe);
    draft.opacity = request.opacity;
    draft.inverted = request.inverted;
   } else if (request.operation == Op::Apply && !draft.preview)
    throw std::invalid_argument("Preview the selection before applying it");
   if ((request.operation == Op::Seed && draft.recipe.seeds.size() == backend::imaging::kAssistSeedCapacity) || (request.operation == Op::UndoSeed && draft.recipe.seeds.empty()) ||
       (request.operation == Op::RedoSeed && redo_seeds_.empty()))
    throw std::invalid_argument("Requested assist seed history operation is unavailable");
   if (request.operation == Op::UndoSeed) draft.recipe.seeds.pop_back();
   if (request.operation == Op::RedoSeed) draft.recipe.seeds.push_back(redo_seeds_.back());
   gpu_continuation_ = true;
  } catch (const std::exception& e) {
   Reject(e.what(), true);
   return;
  }
  if (!renderer_.SubmitOrdered(
       [this, request = std::move(request), product = std::move(product), draft = std::move(draft)](Runtime&, std::stop_token stop) mutable -> detail::VisualRuntimeOwner::Notification {
   std::vector<contracts::AnnotationMaskRun> rows;
   std::shared_ptr<gpu::ImageBuffer> preview;
   try {
    auto read = product.Borrow();
    if (!read.valid()) throw std::runtime_error("Annotation assist image expired");
    auto context = read.plane(0).context();
    auto image = raster::AssistImage::FromCompletedClean(std::move(read));
    const auto size = image.extent;
    if (!assist_workspace_ || !assist_stream_ || assist_context_ != context) {
     assist_stream_.reset();
     assist_workspace_ = std::make_unique<raster::ImageAssistWorkspace>(context, 128U << 20);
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
      raster::AssistSeedQuery query{0, click.x, click.y};
      const bool brush = click.shape == backend::imaging::AssistSeedShape::Brush;
      if (brush ? !draft.recipe.connected || click.x >= size.width || click.y >= size.height : !workspace.Evaluate(frame, layers, {}, {}, {}, {.seed = &query}, {}, stop) || !query.eligible)
       throw std::invalid_argument("Selection click is outside eligible support");
      draft.recipe.seeds.push_back(click);
     }
     if (request.operation == Op::Apply) {
      raster::AssistCompactSelection selection{contracts::kAnnotationMaskRunCapacity};
      if (!workspace.Evaluate(frame, layers, {}, {}, {.layer = 0}, {.compact_selection = &selection}, {}, stop)) throw std::runtime_error("Selection application cancelled");
      rows = split_selection_rows(selection.runs, size.width, size.height);
     } else {
      auto slot = std::ranges::find_if(preview_buffers_, [](const auto& buffer) { return !buffer || buffer.use_count() == 1; });
      if (slot == preview_buffers_.end()) throw std::length_error("Annotation assist preview buffers are in use");
      if (!*slot) *slot = std::make_shared<gpu::ImageBuffer>(context);
      preview = *slot;
      preview->Write(*assist_stream_, gpu::ImagePlaneKind::Semantic, size.width, size.height, [&](auto out, auto) {
       const auto consume = [&](raster::AssistDeviceResult result, std::uintptr_t stream) {
        gpu::ensure_cuda_ok(cudaMemcpy2DAsync(reinterpret_cast<void*>(out.data), out.descriptor.pitch_bytes, result.heatmap_rgba, size.width * 4, size.width * 4, size.height, cudaMemcpyDeviceToDevice,
                             reinterpret_cast<cudaStream_t>(stream)),
         "retain Annotation selection preview");
       };
       if (!workspace.Evaluate(frame, layers, {}, {}, {.layer = 0, .opacity = draft.opacity, .heatmap = true}, {.custody = raster::AssistLease::Allocation(preview)}, consume, stop))
        throw std::runtime_error("Annotation assist preview cancelled");
       workspace.Wait();
      });
     }
    } catch (const gpu::ImageStreamExecutionFailure&) { throw; } catch (const gpu::CudaContextFailure&) {
     throw;
    } catch (...) {
     workspace.ReleaseFrame(frame);
     throw;
    }
    workspace.ReleaseFrame(frame);
   } catch (const gpu::CudaContextFailure&) { throw; } catch (const gpu::ImageStreamExecutionFailure&) {
    throw;
   } catch (const gpu::CudaError& error) {
    if (error.shared_failure()) throw;
    return [this, detail = std::string(error.what())] { Post([this, detail] { FinishRejected(detail); }); };
   } catch (const std::exception& error) {
    return [this, detail = std::string(error.what())] { Post([this, detail] { FinishRejected(detail); }); };
   }
   return [this, request = std::move(request), draft = std::move(draft), preview = std::move(preview), rows = std::move(rows)]() mutable {
    Post([this, request = std::move(request), draft = std::move(draft), preview = std::move(preview), rows = std::move(rows)]() mutable {
     if (CancelRequested()) {
      FinishCancelled();
      return;
     }
     {
      std::unique_lock lock(mutex_);
      if (!state_.ready || request.target != ReviewTarget()) {
       lock.unlock();
       FinishRejected("Document or selection changed during assist");
       return;
      }
      if (request.operation == Op::Apply) {
       lock.unlock();
       document::DocumentResult applied;
       try {
        applied = document_.ApplyMask(request.application, request.target.object, std::move(rows));
       } catch (const std::bad_alloc&) {
        FinishRejected("Insufficient memory for mask application");
        return;
       }
       if (applied.outcome != document::DocumentOutcome::Applied) {
        FinishRejected(applied.detail);
        return;
       }
       lock.lock();
      }
      if (request.operation == Op::UndoSeed)
       redo_seeds_.push_back(state_.assist.recipe.seeds.back());
      else if (request.operation == Op::RedoSeed)
       redo_seeds_.pop_back();
      else if (request.operation == Op::Seed || (request.operation == Op::Preview && draft.recipe != state_.assist.recipe) || request.operation == Op::Pick)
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
   FinishRejected("Annotation assist renderer unavailable");
 }
 void ResumePendingRender() {
  std::scoped_lock lock(render_mutex_);
  if (pending_render_) static_cast<void>(renderer_.NotifyContinuation());
 }
 detail::VisualRuntimeOwner::Notification RefineRefusal(std::exception_ptr failure) {
  try {
   std::rethrow_exception(failure);
  } catch (const gpu::CudaError& error) {
   if (error.shared_failure()) return {};
  } catch (const contracts::InvalidIntentError&) {
  } catch (const std::bad_alloc&) {
  } catch (const std::length_error&) {
  } catch (...) { return {}; }
  return [this, detail = visual_failure_detail(failure, "Annotation refinement refused")] { Post([this, detail] { FinishRejected(detail); }); };
 }
 // Both snapshots own their new scene before the physical receiver can be promoted.
 // The reducer owns admission of its thread policy and settlement of its writer receipt.
 struct Refinement final {
  std::unique_ptr<document::AnnotationDocument> document;
  std::shared_ptr<const VisualTrainingMeaning> meaning;
  Runtime::CompletedOutput pixels;
  AnnotationImageMetadata image;
  AnnotationSnapshot state, event;
  std::uint64_t render_generation{};
  std::exception_ptr refusal;
  std::counting_semaphore<2> input_ready{0};
 };
 void ReserveRefinement(Refinement& next, const std::optional<common::system::ExecutionPolicyRequest>& policy) noexcept {
  try {
   // No other reducer command can change the receipt in this turn. Its next
   // completion remains in the writer mailbox only across the final promotion.
   {
    std::scoped_lock lock(mutex_);
    next.event.training_save = state_.training_save;
   }
   if (policy && !input_policy_) input_policy_.emplace(*policy);
   {
    std::scoped_lock lock(mutex_);
    static_cast<void>(common::types::advance_monotonic_identity(state_.revision));
    refinement_reserved_ = true;
   }
  } catch (...) { next.refusal = std::current_exception(); }
  next.input_ready.release();
 }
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
 gpu::ImageWorkspaceObservation BindClean(Runtime::OutputCandidate& candidate, const gpu::BorrowedImageReadView& input, VisualExtent target) const {
  const auto* binding = input.source();
  if (!binding || target.width != input_crop_.width || target.height != input_crop_.height) return candidate.ObserveWorkspace();
  auto retained = *binding;
  // The input remains independently readable for picking and export.
  retained.transparent = false;
  const auto region = retained.view.crop({input_crop_.x, input_crop_.y, target.width, target.height}, retained.extent_bytes());
  if (!region) throw std::runtime_error("Annotation clean view exceeds its source grant");
  retained.view = *region;
  candidate.BindSource(std::move(retained));
  return candidate.ObserveWorkspace();
 }
 detail::VisualRuntimeOwner::Notification StageRefinement(Runtime& runtime, VisualTrainingDocumentRead source, AnnotationOpen request, std::unique_ptr<document::AnnotationDocument> prepared,
  std::shared_ptr<const VisualTrainingMeaning> training, std::optional<VisualTrainingSource> source_facts, std::stop_token stop) {
  try {
   AnnotationRenderState first;
   prepared->CaptureRender(first);
   {
    std::scoped_lock lock(mutex_);
    first.document_epoch = common::types::advance_monotonic_identity(state_.input_document_epoch);
   }
   first.generation = common::types::advance_monotonic_identity(render_generation_);
   const auto target = request.target;
   const auto paths = runtime.CopyInputFrom(std::move(source.exact.pixels));
   source = {};
   diagnostics_.Emit(
    [&] { return VisualDiagnosticFact{.system = contracts::DiagnosticOwner::Annotation, .operation = VisualDiagnosticOperation::CopyCompleted, .device = settings_.device, .copy_path = paths[0]}; });
   const auto input = runtime.BorrowInput();
   const auto clean = input.plane(0).plane();
   auto& algorithm = annotation_algorithm(runtime);
   algorithm.Open(clean, request.crop, target);
   input_crop_ = request.crop;
   auto out = runtime.AcquireOutput(stop);
   if (!out.valid()) throw contracts::InvalidIntentError("First refined image could not be reserved");
   const auto baseline = BindClean(out, input.plane(0), target);
   runtime.PublishRetained(out, target.width, target.height, [&](auto pixels, auto overlay, auto stream) { algorithm.Render(first, clean, pixels, overlay, stream); });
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
   state.frame = visual_frame({PresentationSourceKind::Annotation, 1U}, target, out.revision());
   state.frame.clean_revision = state.frame.revision;
   next->image.frame = state.frame;
   next->image.input_document_epoch = first.document_epoch;
   if (diagnostics_.valid()) next->image.diagnostics.emplace(AnnotationRenderedFacts{first.generation, first.document_epoch, first.scene_revision, first.editor});
   next->event = state;
   Completion install = [this, next]() noexcept { InstallRefinement(*next); };
   detail::VisualRuntimeOwner::Notification promote = [this, next, install = std::move(install)]() mutable noexcept {
    {
     std::scoped_lock lock(render_mutex_);
     pending_render_ = false;
    }
    pending_baseline_ = {};
    clean_epoch_ = next->state.input_document_epoch;
    clean_revision_ = next->pixels.revision();
    Post(std::move(install));
   };
   std::optional<common::system::ExecutionPolicyRequest> policy;
   if (const auto* execution = runtime.execution()) policy.emplace(common::system::ExecutionPolicyRequest{execution->placement.cpus, "annot-input", 0U, execution->placement.numa_node, -10, false});
   Post([this, next, policy = std::move(policy)] { ReserveRefinement(*next, policy); });
   // Shutdown may stop the input worker before it accepts this last mailbox
   // item. Both releases are bounded and the queued item retains its storage.
   std::stop_callback cancel(stop, [&] { next->input_ready.release(); });
   next->input_ready.acquire();
   if (stop.stop_requested()) return [this] { Post([this] { FinishCancelled(); }); };
   if (next->refusal) std::rethrow_exception(next->refusal);
   {
    std::scoped_lock lock(mutex_);
    if (stopping_ || state_.cancellation_requested || !renderer_.TryCompleteActiveWork()) return [this] { Post([this] { FinishCancelled(); }); };
   }
   next->pixels = runtime.CommitFinalizedOutput(std::move(out));
   return promote;
  } catch (const gpu::CudaContextFailure&) { throw; } catch (const gpu::ImageFailure&) {
   throw;
  } catch (const gpu::CudaError&) { throw; } catch (const std::exception& error) {
   throw contracts::InvalidIntentError(error.what());
  }
 }
 void OpenSource(AnnotationOpen request, std::optional<std::uint64_t> refine) {
  // Source borrowing and materialization can wait on another producer and
  // therefore belong to GPU preparation, never to the receive callback.
  {
   std::scoped_lock lock(mutex_);
   gpu_continuation_ = true;
  }
  if (!renderer_.SubmitDiscrete(
       [this, request, refine](Runtime& runtime, std::stop_token stop) -> detail::VisualRuntimeOwner::Notification {
   if (stop.stop_requested() || CancelRequested()) return [this] { Post([this] { FinishCancelled(); }); };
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
     if (request.source.source.kind != PresentationSourceKind::Live || !borrow_training_) throw contracts::InvalidIntentError("Refine requires the selected held inference frame");
     held = borrow_training_(request.source);
    } else
     ordinary = borrow_source_(request.source);
    if (!source.valid() || !visual_product_matches_frame(request.source, source.pixels)) throw contracts::InvalidIntentError("Annotation source image is unavailable");
    const auto descriptor = source.pixels.plane(0U).plane().descriptor;
    if (descriptor.width > settings_.maximum_width || descriptor.height > settings_.maximum_height || !crop.fits_within(request.source.extent) || !target.valid() || target.width > crop.width ||
        target.height > crop.height || target.width > settings_.maximum_width || target.height > settings_.maximum_height)
     throw contracts::InvalidIntentError("Annotation import geometry is invalid or exceeds device bounds");
    if (refine) {
     if (!held.materialize) throw contracts::InvalidIntentError("Refine requires the selected held inference frame");
     auto snapshot = held.materialize(*refine);
     if (!*refine || snapshot.meaning.source.hold != *refine || snapshot.meaning.source.document != source.document->facts() || snapshot.meaning.source.document.resource != snapshot.scene.document ||
         snapshot.meaning.source.capture.sampled.width != target.width || snapshot.meaning.source.capture.sampled.height != target.height || snapshot.scene.frame_width != target.width ||
         snapshot.scene.frame_height != target.height || descriptor.width != target.width || descriptor.height != target.height || snapshot.origins.size() != snapshot.scene.objects.size())
      throw contracts::InvalidIntentError("Training source does not match its pixels and native crop");
     if (!snapshot.meaning.source.frame.valid() || !snapshot.meaning.source.capture.valid() || snapshot.meaning.candidates.size() > contracts::kAnnotationObjectCapacity)
      throw contracts::InvalidIntentError("Training frame and capture provenance are invalid");
     auto raw = snapshot.meaning.candidates.begin();
     for (const auto& origin : snapshot.origins) {
      if (origin.authored_layer) {
       const auto& layers = snapshot.meaning.policy.layers;
       if (origin.frame != snapshot.meaning.source.frame || origin.model != snapshot.meaning.source.model ||
           !std::ranges::any_of(layers, [&](const auto& layer) { return layer.id.value == *origin.authored_layer && layer.create_mask && layer.target; }))
        throw contracts::InvalidIntentError("Training mask lacks its authored layer");
       continue;
      }
      raw = std::find_if(raw, snapshot.meaning.candidates.end(), [&](const auto& fact) { return fact.decision.region == origin.index.region && fact.decision.candidate == origin.index.candidate; });
      if (origin.frame != snapshot.meaning.source.frame || origin.model != snapshot.meaning.source.model || raw == snapshot.meaning.candidates.end())
       throw contracts::InvalidIntentError("Training object lacks its original frame candidate");
      ++raw;
     }
     prepared = document_.PrepareOpen(std::move(snapshot.scene), snapshot.origins);
     source_facts = snapshot.meaning.source;
     training = std::make_shared<const VisualTrainingMeaning>(std::move(snapshot.meaning));
    } else
     prepared = document_.PrepareOpen(materialize_visual_document(*source.document, request.source.extent, crop, target, &mask_readback_), {});
   } catch (const gpu::CudaContextFailure&) { throw; } catch (const gpu::ImageFailure&) {
    throw;
   } catch (const gpu::CudaError& error) {
    if (!refine || error.shared_failure()) throw;
    return [this, detail = std::string(error.what())] { Post([this, detail] { FinishRejected(detail); }); };
   } catch (const std::bad_alloc&) {
    return [this] { Post([this] { FinishRejected("Annotation source materialization exceeds available memory"); }); };
   } catch (const contracts::InvalidIntentError& error) {
    return [this, detail = std::string(error.what())] { Post([this, detail] { FinishRejected(detail); }); };
   } catch (const std::exception& error) {
    if (!refine) throw;
    return [this, detail = std::string(error.what())] { Post([this, detail] { FinishRejected(detail); }); };
   }
   if (stop.stop_requested() || CancelRequested()) return [this] { Post([this] { FinishCancelled(); }); };
   if (refine) return StageRefinement(runtime, std::move(held), request, std::move(prepared), std::move(training), std::move(source_facts), stop);
   {
    std::scoped_lock lock(render_mutex_);
    pending_render_ = false;
   }
   pending_baseline_ = {};
   renderer_.SetOutputRetry(false);
   const auto paths = runtime.CopyInputFrom(std::move(source.pixels));
   diagnostics_.Emit(
    [&] { return VisualDiagnosticFact{.system = contracts::DiagnosticOwner::Annotation, .operation = VisualDiagnosticOperation::CopyCompleted, .device = settings_.device, .copy_path = paths[0U]}; });
   const auto input = runtime.BorrowInput();
   auto& algorithm = annotation_algorithm(runtime);
   const auto plane = input.plane(0U).plane();
   std::exception_ptr preparation_failure;
   try {
    algorithm.Open(plane, crop, target);
    input_crop_ = crop;
   } catch (...) { preparation_failure = std::current_exception(); }
   if (preparation_failure) return [this, preparation_failure] { Post([this, preparation_failure] { Failed(preparation_failure); }); };
   std::optional<mmltk::common::system::ExecutionPolicyRequest> policy;
   if (const auto* execution = runtime.execution()) policy = mmltk::common::system::ExecutionPolicyRequest{execution->placement.cpus, "annot-input", 0U, execution->placement.numa_node, -10, false};
   // Copy completion has committed receiver storage. A later Stop must
   // not leave that source paired with the old editable document.
   return [this, prepared = std::move(prepared), policy = std::move(policy)]() mutable {
    Post([this, prepared = std::move(prepared), policy = std::move(policy)]() mutable {
     if (policy && !input_policy_) input_policy_.emplace(*policy);
     static_cast<void>(CancelGesture());
     document_.Install(*prepared);
     {
      std::scoped_lock lock(mutex_);
      gpu_continuation_ = false;
      DetachTraining();
      state_.ready = true;
      state_.legacy_source_attached = false;
      state_.input_document_epoch = mmltk::common::types::advance_monotonic_identity(state_.input_document_epoch);
     }
     InstallUi(true);
     QueueRender();
     diagnostics_.Emit([&] {
      return VisualDiagnosticFact{
       .system = contracts::DiagnosticOwner::Annotation, .operation = VisualDiagnosticOperation::DocumentOpened, .device = settings_.device, .generation = document_.ui().document_revision
      };
     });
    });
   };
  }, [this] { Post([this] { FinishCancelled(); }); }, refine.has_value(), {},
       refine ? std::optional{detail::VisualRuntimeOwner::RetainedReceiver{2, "Previous editable images are still in use"}} : std::nullopt,
       refine ? detail::VisualRuntimeOwner::StagedRefusal{[this](std::exception_ptr failure) { return RefineRefusal(failure); }} : detail::VisualRuntimeOwner::StagedRefusal{}))
   FinishRejected("Annotation renderer is unavailable");
 }
 void FinishCancelled() {
  ResumePendingRender();
  {
   std::scoped_lock lock(mutex_);
   gpu_continuation_ = refinement_reserved_ = false;
  }
  InstallUi(true);
 }
 void FinishRejected(std::string detail) {
  ResumePendingRender();
  {
   std::scoped_lock lock(mutex_);
   gpu_continuation_ = refinement_reserved_ = false;
  }
  Reject(std::move(detail), true);
 }
 void FinishSample(AnnotationPointer pointer, std::optional<contracts::AnnotationColor> color) {
  const bool cancelled = CancelRequested();
  {
   std::scoped_lock lock(mutex_);
   gpu_continuation_ = sampling_ = false;
   state_.busy = pending_commands_ != 0U || sampling_;
   state_.cancellation_requested = false;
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
  auto result = selected.outcome == document::DocumentOutcome::Applied ? document_.Edit({.value = AnnotationMaskColorsEdit{supported, object.nosup}}) : std::move(selected);
  result.render_changed = result.render_changed || selection_changed;
  if (result.outcome != document::DocumentOutcome::Applied)
   Reject(std::move(result.detail), false);
  else
   InstallUi(false);
  if (result.render_changed) QueueRender();
 }
 void Sample(AnnotationPointer pointer) {
  {
   std::scoped_lock lock(mutex_);
   gpu_continuation_ = sampling_ = true;
   state_.busy = true;
  }
  InstallUi(false);
  if (!renderer_.SubmitOrdered([this, pointer](Runtime& runtime, std::stop_token stop) -> detail::VisualRuntimeOwner::Notification {
   std::optional<contracts::AnnotationColor> color;
   if (!stop.stop_requested() && !CancelRequested()) color = annotation_algorithm(runtime).Sample(pointer.point);
   return [this, pointer, color] { Post([this, pointer, color] { FinishSample(pointer, color); }); };
  }))
   throw contracts::UnavailableError("Annotation color sampling is unavailable");
 }
 AnnotationSnapshot CaptureUi(bool settle) {
  std::scoped_lock lock(mutex_);
  const auto target = ReviewTarget();
  if (assist_preview_ && (state_.review_target.revision != target.revision || state_.review_target.object != target.object || state_.review_target.category != target.category)) {
   state_.assist.preview = false;
   assist_preview_.reset();
   recipe_revision_ = common::types::advance_monotonic_identity(recipe_revision_);
  }
  state_.ui = document_.ui();
  state_.review_target = ReviewTarget();
  if (settle) SettleCommand();
  AdvanceUi();
  return state_;
 }
 void SettleCommand() noexcept {
  active_command_ = false;
  if (pending_commands_) --pending_commands_;
  state_.busy = pending_commands_ != 0U || sampling_;
  state_.cancellation_requested = false;
 }
 void InstallUi(bool settle) { Publish(AnnotationChanged{CaptureUi(settle)}); }
 void DiagnoseRender(VisualDiagnosticOperation operation, const AnnotationRenderState& description, const Runtime::CompletedOutput* baseline = nullptr, std::uint64_t revision = 0U) const noexcept {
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
     .source = {.source_session = presentation_source_session(PresentationSourceKind::Annotation), .source_instance = 1U, .source_revision = revision}
    }
   };
  });
 }
 void QueueRender() {
  {
   std::scoped_lock lock(mutex_);
   if (!state_.ready) return;
   scratch_render_.document_epoch = state_.input_document_epoch;
  }
  document_.CaptureRender(scratch_render_);
  scratch_render_.assist_preview = assist_preview_;
  scratch_render_.assist_revision = assist_preview_ ? recipe_revision_ : 0;
  scratch_render_.generation = render_generation_ = mmltk::common::types::advance_monotonic_identity(render_generation_);
  {
   std::scoped_lock lock(render_mutex_);
   std::swap(scratch_render_, pending_description_);
   pending_render_ = true;
   DiagnoseRender(VisualDiagnosticOperation::AnnotationRenderQueued, pending_description_);
  }
  if (!renderer_.NotifyContinuation()) throw contracts::UnavailableError("Annotation renderer is unavailable");
 }
 void RenderPending(Runtime& runtime, std::stop_token stop) {
  if (stop.stop_requested()) return;
  {
   std::scoped_lock lock(render_mutex_);
   if (!pending_render_) {
    renderer_.SetOutputRetry(false);
    return;
   }
  }
  if (!pending_baseline_.valid()) pending_baseline_ = runtime.Completed();
  if (diagnostics_.valid()) {
   std::scoped_lock lock(render_mutex_);
   DiagnoseRender(VisualDiagnosticOperation::AnnotationOutputAcquireStarted, pending_description_, &pending_baseline_);
  }
  auto output = renderer_.TryAcquireOutput(runtime, pending_baseline_, mmltk::frameworks::gpu::ImagePlanePreservation::Clean);
  if (!output.valid()) {
   if (diagnostics_.valid()) {
    std::scoped_lock lock(render_mutex_);
    DiagnoseRender(VisualDiagnosticOperation::AnnotationOutputUnavailable, pending_description_, &pending_baseline_);
   }
   return;
  }
  {
   std::scoped_lock lock(render_mutex_);
   if (!pending_render_) return;
   std::swap(active_description_, pending_description_);
   pending_render_ = false;
  }
  const auto& description = active_description_;
  DiagnoseRender(VisualDiagnosticOperation::AnnotationOutputAcquired, description, &pending_baseline_);
  const VisualExtent extent{description.scene->frame_width, description.scene->frame_height};
  const bool fresh_source = clean_epoch_ != description.document_epoch;
  const auto input = runtime.BorrowInput();
  const auto baseline = BindClean(output, input.plane(0), extent);
  runtime.PublishRetained(output, extent.width, extent.height, [&](auto clean, auto semantic, auto stream) {
   annotation_algorithm(runtime).Render(description, input.plane(0U).plane(), clean, semantic, stream);
  }, mmltk::frameworks::gpu::ImageSubmission::Enqueue);
  runtime.FinalizeWorkspace(output, annotation_algorithm(runtime).WorkspaceCoverage(baseline));
  renderer_.DeferCompletion(runtime, [this, &runtime, output = std::move(output), fresh_source, extent]() mutable {
   const auto& completed_description = active_description_;
   auto completed = runtime.CommitOutput(std::move(output));
   if (fresh_source) {
    clean_epoch_ = completed_description.document_epoch;
    clean_revision_ = runtime.OutputFacts().revision;
   }
   auto frame = visual_frame({PresentationSourceKind::Annotation, 1U}, extent, runtime.OutputFacts().revision);
   frame.clean_revision = clean_revision_;
   std::optional<AnnotationRenderedFacts> evidence;
   if (diagnostics_.valid())
    evidence = AnnotationRenderedFacts{completed_description.generation, completed_description.document_epoch, completed_description.scene_revision, completed_description.editor};
   {
    std::scoped_lock lock(mutex_);
    if (!state_.ready) return;
    if (completed_description.document_epoch != state_.input_document_epoch) return;
    if (training_) reviewed_pixels_ = std::move(completed);
    state_.frame = frame;
    image_ = {frame, std::move(evidence), completed_description.assist_revision, completed_description.document_epoch};
   }
   Publish(VisualSourceChanged{});
   DiagnoseRender(VisualDiagnosticOperation::AnnotationRenderPublished, completed_description, &pending_baseline_, frame.revision);
  });
 }
 void Reject(std::string detail, bool settle) { Publish(AnnotationFailed{CaptureUi(settle), std::move(detail)}); }
 void RendererFailed(std::exception_ptr failure) noexcept {
  pending_baseline_ = {};
  failure = mmltk::frameworks::gpu::combine_image_failures(failure, renderer_.FinishDeferredRetirement());
  clean_epoch_ = clean_revision_ = 0U;
  {
   std::scoped_lock lock(render_mutex_);
   pending_render_ = false;
  }
  try {
   Post([this, failure] { Failed(failure); });
  } catch (...) { std::terminate(); }
 }
 void Failed(std::exception_ptr failure) noexcept {
  auto detail = visual_failure_detail(failure, "Annotation worker failed");
  AnnotationSnapshot failed;
  static_cast<void>(CancelGesture());
  {
   std::scoped_lock lock(mutex_);
   // Failure settles the executing operation. Later admitted commands
   // retain their order, including an Open that can restore the source.
   if (active_command_ && pending_commands_) --pending_commands_;
   active_command_ = false;
   gpu_continuation_ = refinement_reserved_ = sampling_ = false;
   reviewed_pixels_ = {};
   state_.ready = false;
   state_.frame = {};
   image_.diagnostics.reset();
   state_.busy = pending_commands_ != 0U;
   state_.cancellation_requested = false;
   state_.ui = document_.ui();
   AdvanceUi();
   failed = state_;
  }
  report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Annotation, settings_.device, detail);
  Publish(AnnotationFailed{std::move(failed), std::move(detail)});
  input_worker_.Wake();
 }
 template <class Event>
 void Publish(Event event) noexcept {
  publish_visual_event_noexcept(events_, event_type{std::move(event)});
 }
 VisualDeviceSettings settings_;
 ExactVisualDocumentBorrower borrow_source_;
 HeldVisualTrainingBorrower borrow_training_;
 SystemEventSink<event_type> events_;
 VisualDiagnosticSink diagnostics_;
 mutable std::mutex mutex_;
 AnnotationSnapshot state_;
 AnnotationImageMetadata image_;
 WorkspaceInputQueue<InputRecord> input_;
 Completion completion_;
 std::optional<AnnotationTrainingSave> training_result_;
 std::uint64_t input_epoch_ = 0U;
 std::uint64_t next_interaction_ = 0U;
 std::size_t pending_commands_ = 0U;
 bool active_command_ = false;
 bool refinement_reserved_ = false;
 std::optional<AnnotationPointer> pointer_;
 bool right_pressed_ = false;
 bool gpu_continuation_ = false, sampling_ = false, stopping_ = false;
 document::AnnotationDocument document_;
 std::optional<mmltk::common::system::ScopedExecutionPolicy> input_policy_;
 std::uint64_t render_generation_ = 0U;
 AnnotationRenderState scratch_render_, pending_description_, active_description_;
 std::mutex render_mutex_;
 bool pending_render_ = false;
 Runtime::CompletedOutput pending_baseline_;
 VisualRegion input_crop_{};
 std::uint64_t clean_epoch_ = 0U, clean_revision_ = 0U;
 std::shared_ptr<const VisualTrainingMeaning> training_;
 Runtime::CompletedOutput reviewed_pixels_;
 std::shared_ptr<gpu::ImageBuffer> assist_preview_;
 std::array<std::shared_ptr<gpu::ImageBuffer>, 5> preview_buffers_{};
 std::unique_ptr<gpu::ImageStream> assist_stream_;
 std::optional<gpu::DeviceContext> assist_context_;
 std::unique_ptr<raster::ImageAssistWorkspace> assist_workspace_;
 std::vector<backend::imaging::AssistSeed> redo_seeds_;
 std::uint64_t recipe_revision_{};
 document::AnnotationTrainingWriter writer_;
 detail::VisualRuntimeOwner renderer_;
 mmltk::frameworks::gpu::SystemImageWorker input_worker_;
};
AnnotationSystem::AnnotationSystem(VisualDeviceSettings settings, VisualRuntimeFactory factory, ExactVisualDocumentBorrower borrow_source, HeldVisualTrainingBorrower borrow_training,
 SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), std::move(borrow_source), std::move(borrow_training), std::move(events), diagnostics)) {}
AnnotationSystem::~AnnotationSystem() = default;
AnnotationSnapshot AnnotationSystem::Open(AnnotationOpen request) { return impl_->Open(std::move(request)); }
AnnotationSnapshot AnnotationSystem::Refine(AnnotationRefineRequest request) {
 if (!request.source.valid() || !request.hold) throw contracts::InvalidIntentError("Refine requires a held frame");
 return impl_->Admit(std::move(request));
}
AnnotationSnapshot AnnotationSystem::Assist(AnnotationAssistRequest request) { return impl_->Admit(std::move(request)); }
AnnotationSnapshot AnnotationSystem::SaveTrainingSample(AnnotationReviewTarget target) { return impl_->Admit(target); }
AnnotationSnapshot AnnotationSystem::ConfirmTrainingSample(AnnotationTrainingSave receipt) { return impl_->Admit(std::move(receipt)); }
AnnotationCandidateResult AnnotationSystem::ReadCandidate(AnnotationCandidateRequest request) const { return impl_->ReadCandidate(request); }
void AnnotationSystem::Input(WorkspaceMouse mouse) { impl_->Input(std::move(mouse)); }
void AnnotationSystem::SetInputPeer(std::uint64_t epoch) { impl_->SetInputPeer(epoch); }
AnnotationSnapshot AnnotationSystem::Edit(AnnotationEditRequest request) { return impl_->Edit(std::move(request)); }
AnnotationSnapshot AnnotationSystem::Save(AnnotationSave request) { return impl_->Save(std::move(request)); }
AnnotationSnapshot AnnotationSystem::Load(AnnotationLoad request) { return impl_->Load(std::move(request)); }
AnnotationSnapshot AnnotationSystem::Stop() noexcept { return impl_->Stop(); }
void AnnotationSystem::PeerClosed() noexcept { impl_->PeerClosed(); }
void AnnotationSystem::Shutdown() noexcept { impl_->Shutdown(); }
bool AnnotationSystem::stopped() const noexcept { return impl_->stopped(); }
// CLEANUP-IGNORE: These direct methods expose Annotation's sealed owner; Live and Upscale retain independent system ownership.
AnnotationSnapshot AnnotationSystem::snapshot() const { return impl_->snapshot(); }
std::optional<AnnotationImageMetadata> AnnotationSystem::ImageSnapshot(const VisualFrame& frame) const { return impl_->ImageSnapshot(frame); }
// CLEANUP-IGNORE: Annotation forwards its sealed source API to its own owner and the existing shared renderer.
VisualSourceObservation AnnotationSystem::ObserveSource() const { return impl_->ObserveSource(); }
mmltk::frameworks::gpu::BorrowedImageProductReadView AnnotationSystem::BorrowFrame() const { return impl_->BorrowFrame(); }
mmltk::frameworks::gpu::BorrowedImageWorkspace AnnotationSystem::BorrowWorkspace() const { return impl_->renderer_.BorrowWorkspace(); }
mmltk::frameworks::gpu::ImageWorkspaceObservation AnnotationSystem::ObserveWorkspace() const { return impl_->renderer_.ObserveWorkspace(); }
void AnnotationSystem::RequestWorkspace(VisualWorkspaceRequest request) { impl_->renderer_.RequestWorkspace(std::move(request)); }
}  // namespace mmltk::controller
