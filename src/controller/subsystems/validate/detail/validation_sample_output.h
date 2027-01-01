#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include "controller/contracts/workflow/validation_display.h"
#include "controller/subsystems/system/compute_runtime.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "backend/models/rfdetr/inference/validate.h"
#include "backend/imaging/raster/rendered_image_writer.h"
#include "controller/subsystems/system/prediction/detail/prediction_preview.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/image/device_context.h"

namespace mmltk::controller::detail {
/// Writes selected validation samples, sharing each immutable capture with optional preview.
/// Validation supplies the selection and save policy.
class ValidationSampleOutput final {
public:
  /// Installs optional PNG encoding, publication and retirement services.
  ValidationSampleOutput(DirectComputeConfiguration, VisualDeviceSettings, ComputeArtifactSink,
                         mmltk::backend::imaging::raster::RenderedImageWriter::PngEncoder = {},
                         std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> = {},
                         mmltk::frameworks::gpu::CudaContextApi = {});
  /// Releases ordinary output state after the caller has finished delivery.
  ~ValidationSampleOutput();
  /// Flushes prior work and admits up to six distinct indices with confidence in [0, 1]. A
  /// placement change can replace a headless receiver after flushing.
  void Begin(std::filesystem::path, contracts::ValidationRunPreview, std::span<const std::uint32_t>,
             DirectComputeConfiguration = {});
  /// Pins the visual capture context and rejects replacement while output remains retained.
  void UseCaptureContext(mmltk::frameworks::gpu::DeviceContext);
  /// Rejects unselected or repeated deliveries and propagates CUDA operation errors. Returns any
  /// raw frame captured and defers ordinary capture or drawing failures to Finish.
  [[nodiscard]] std::shared_ptr<const PredictionPreviewFrame> Capture(
      mmltk::backend::models::rfdetr::ValidationSampleView&);
  /// Flushes pending output, rethrows stored failures and optionally requires every selected
  /// sample.
  void Finish(bool require_complete);
  /// Reports whether GPU custody failure has disabled further sample output.
  [[nodiscard]] bool HasUnsafeCustody() const noexcept;
  /// Borrows the shared admission and retention owner for validation execution.
  [[nodiscard]] const std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>&
  RetirementAuthority() const noexcept;

private:
  class Impl;
  /// Keeps terminal retention available independently of individual sample runs.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
  /// Shares output dependencies with the physical recovery path.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::detail
