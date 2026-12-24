#pragma once
#include <functional>
#include <memory>
#include <vector>
#include "src/controller/subsystems/annotation/detail/annotation_object_identity.h"
#include "src/frameworks/gpu/runtime/system_image_runtime.h"
namespace mmltk::controller {
struct AnnotationTrainingSave;
struct VisualTrainingMeaning;
namespace contracts {
struct AnnotationSceneContent;
}
}  // namespace mmltk::controller
namespace mmltk::controller::subsystems::annotation {
// One independent admitted revision. The CPU write and GPU workspace share a
// worker so neither can overwrite pinned RGB while DirectoryWriter encodes it.
class AnnotationTrainingWriter final {
public:
 struct Revision {
  std::shared_ptr<const VisualTrainingMeaning> meaning;
  std::shared_ptr<const contracts::AnnotationSceneContent> scene;
  std::shared_ptr<const std::vector<AnnotationObjectIdentity>> identities;
  frameworks::gpu::SystemImageRuntime::CompletedOutput pixels;
 };
 using Result = std::function<void(AnnotationTrainingSave)>;
 explicit AnnotationTrainingWriter(Result);
 ~AnnotationTrainingWriter();
 void Write(AnnotationTrainingSave, Revision);
 void Confirm(AnnotationTrainingSave);
 void Shutdown() noexcept;

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::subsystems::annotation
