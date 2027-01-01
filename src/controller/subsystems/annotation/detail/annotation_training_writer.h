#pragma once
#include <functional>
#include <memory>
#include <vector>
#include "annotation_object_identity.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"

namespace mmltk::controller {
struct AnnotationTrainingSave;
struct VisualTrainingMeaning;

namespace contracts {
struct AnnotationSceneContent;
}
}  // namespace mmltk::controller

namespace mmltk::controller::subsystems::annotation {
/// Serializes reviewed saves so encoding retains exclusive access to prepared RGB.
class AnnotationTrainingWriter final {
public:
  /// Freezes image, annotations and provenance for one independent reviewed publication.
  struct Revision {
    /// Retains source geometry, policy and candidate evidence used for review.
    std::shared_ptr<const VisualTrainingMeaning> meaning;
    /// Supplies the exact edited content admitted for this save.
    std::shared_ptr<const contracts::AnnotationSceneContent> scene;
    /// Links scene objects to stable identifiers and original candidates.
    std::shared_ptr<const std::vector<AnnotationObjectIdentity>> identities;
    /// Keeps clean image storage available through RGB preparation.
    frameworks::gpu::SystemImageRuntime::CompletedOutput pixels;
  };

  /// Receives publication or confirmation outcomes on the writer thread.
  using Result = std::function<void(AnnotationTrainingSave)>;
  /// Starts a dedicated writer delivering receipts to the supplied callback.
  explicit AnnotationTrainingWriter(Result);
  /// Waits for admitted publication work before releasing writer resources.
  ~AnnotationTrainingWriter();
  /// Submits one frozen revision and rejects overlapping or stopped submissions.
  void Write(AnnotationTrainingSave, Revision);
  /// Checks a previous uncertain range through its original publication writer.
  void Confirm(AnnotationTrainingSave);
  /// Stops accepting work and waits for the current receipt to finish.
  void Shutdown() noexcept;

private:
  class Impl;
  /// Owns the publication queue and context-specific GPU preparation workspace.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::subsystems::annotation
