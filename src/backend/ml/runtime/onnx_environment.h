#pragma once
#include <onnxruntime_cxx_api.h>

namespace mmltk::backend::ml::runtime {
/// Serializes ONNX environment acquisition and release because singleton deletion extends beyond
/// the runtime's reference-count lock.
class OnnxEnvironment final {
public:
  /// Acquire a process environment under the shared lock with the supplied logging level and
  /// identifier.
  OnnxEnvironment(OrtLoggingLevel, const char* log_id);
  /// Explicitly release the native environment under the same lock used for acquisition.
  ~OnnxEnvironment() noexcept;
  /// Avoid creating a second releasing owner by copy construction.
  OnnxEnvironment(const OnnxEnvironment&) = delete;
  /// Prevent assignment from bypassing synchronized release.
  OnnxEnvironment& operator=(const OnnxEnvironment&) = delete;
  /// Keep the environment reference fixed to this scope for its full lifetime.
  OnnxEnvironment(OnnxEnvironment&&) = delete;
  /// Forbid transfer over an already acquired process environment.
  OnnxEnvironment& operator=(OnnxEnvironment&&) = delete;

  /// Borrow the environment for session construction while this owner is alive.
  [[nodiscard]] Ort::Env& get() noexcept { return environment_; }

private:
  /// Owns the native reference explicitly released before wrapper destruction.
  Ort::Env environment_{nullptr};
};
}  // namespace mmltk::backend::ml::runtime
