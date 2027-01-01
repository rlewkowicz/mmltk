#pragma once
#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include "controller/presentation/presentation_system.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_workspace.h"

/// Controller fixtures that exercise real presentation ownership boundaries.
namespace mmltk::controller::test_support {
/// Injects a device context and import storage for testing reservation and retirement.
struct NativePresentationWriterTestAccess final {
  /// Construct a writer sharing the supplied nonnull workspace and its device dimensions.
  [[nodiscard]] static std::unique_ptr<PresentationNativeWriter> Create(
      mmltk::frameworks::gpu::DeviceContext, PresentationNativeConfiguration,
      std::shared_ptr<mmltk::frameworks::gpu::ImageWorkspace>, VisualDiagnosticSink = {});
  /// Request retirement of every admitted source and pump once.
  static void RetireSource(PresentationNativeWriter&);
  /// Reserve the native writer's first source and borrow its metadata until reuse, reporting
  /// unavailable or superseded writes.
  [[nodiscard]] static std::expected<std::span<const std::byte>, PresentationNativeProgress>
  ReserveDisplayWrite(PresentationNativeWriter&, const VisualSourceReader&,
                      const VisualSourceObservation&);
  /// Require completed matching content on the first source and cancel conflicting reservations.
  [[nodiscard]] static bool ConfirmDisplayContent(PresentationNativeWriter&,
                                                  mmltk::frameworks::gpu::ImageWorkspaceContent);
};
}  // namespace mmltk::controller::test_support
