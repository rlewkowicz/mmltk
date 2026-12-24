#pragma once
#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include "src/controller/presentation/presentation_system.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_workspace.h"
namespace mmltk::controller::test_support {
// Injects context/import storage for the native slot's display reservation and retirement.
struct NativePresentationWriterTestAccess final {
 [[nodiscard]] static std::unique_ptr<PresentationNativeWriter> Create(
  mmltk::frameworks::gpu::DeviceContext, PresentationNativeConfiguration, std::shared_ptr<mmltk::frameworks::gpu::ImageWorkspace>, VisualDiagnosticSink = {});
 static void RetireSource(PresentationNativeWriter&);
 [[nodiscard]] static std::expected<std::span<const std::byte>, PresentationNativeProgress> ReserveDisplayWrite(PresentationNativeWriter&, const VisualSourceReader&, const VisualSourceObservation&);
 [[nodiscard]] static bool ConfirmDisplayContent(PresentationNativeWriter&, mmltk::frameworks::gpu::ImageWorkspaceContent);
};
}  // namespace mmltk::controller::test_support
