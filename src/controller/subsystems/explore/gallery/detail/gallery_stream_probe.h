#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <cuda_runtime_api.h>
#include "backend/imaging/explore/detail/explore_render_cuda_abi.h"
#include "backend/imaging/explore/explore_render_storage.h"
#include "controller/contracts/diagnostic_context.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/subsystems/explore/explore_render_facts.h"
#include "controller/subsystems/explore/explore_algorithm.h"
#include "gallery_buffer_family.h"
#include "gallery_read_scheduler.h"
#include "backend/models/rfdetr/augmentation/gpu_augment.h"
#include "gallery_host_allocations.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/runtime/system_image_model.h"

namespace mmltk::controller {
class ExploreAcceptanceGate;
}

namespace mmltk::controller::explore_detail {
struct GalleryProductState;
class GalleryDescriptorStorage;
class GalleryStream;
class GalleryThumbnailCache;

/// Owns optional GPU pixel probes at a stable address through stream retirement.
class GalleryStreamProbe final {
  friend class GalleryStream;
  friend struct NativeExploreStorageTestAccess;

public:
  /// Configures diagnostic device, event sink and optional acceptance controls.
  GalleryStreamProbe(int, VisualDiagnosticSink, std::shared_ptr<ExploreAcceptanceGate>);
  /// Prevents copying state referenced by asynchronous probe callbacks.
  GalleryStreamProbe(const GalleryStreamProbe&) = delete;
  /// Forbids replacing storage while diagnostic submissions may still reference it.
  GalleryStreamProbe& operator=(const GalleryStreamProbe&) = delete;

private:
  /// Provides reusable byte capacity for diagnostic readback storage.
  using Buffer = mmltk::backend::imaging::explore::ExploreHighWaterBuffer;
  /// Identifies pinned host memory for asynchronous result delivery.
  using Memory = mmltk::backend::imaging::explore::ExploreBufferMemory;

  /// Pairs GPU measurement storage with its pinned readback buffer.
  struct Family final {
    /// Receives 64-bit counters, checksums and sample facts from diagnostic kernels.
    Buffer semantic_count_device_;
    /// Holds completed probe facts for host-side event emission.
    Buffer semantic_count_pinned_{Memory::PinnedHost};
  };

  /// Tracks pinned probe allocations for checked release.
  ExploreHostAllocations host_allocations_;
  /// Applies common binding and release to both measurement buffers.
  GalleryBufferFamily<Family> storage_;
  /// Identifies the GPU producing these observations.
  int device_;
  /// Receives completed probe evidence and optional measurement failures.
  VisualDiagnosticSink diagnostics_;
  /// Supplies optional stream submission controls to integration fixtures.
  std::shared_ptr<ExploreAcceptanceGate> acceptance_;

  /// Describes the physical image region associated with one asynchronous measurement.
  struct RenderedProbe final {
    /// Links sampled pixels to the rendering demand that produced them.
    std::uint64_t generation = 0U;
    /// Identifies the gallery position under observation.
    std::uint64_t slot = 0U;
    /// Records the physical dataset image underlying the sampled card.
    std::uint32_t compiled_index = 0U;
    /// Borrows the semantic region used for counting nontransparent pixels.
    mmltk::backend::imaging::explore::detail::ExploreRenderTargetViewAbi count_target{};
    /// Borrows the clean region used to compute a pixel checksum.
    mmltk::backend::imaging::explore::detail::ExploreRenderTargetViewAbi checksum_target{};
    /// Carries reference imagery and content bounds for card comparison.
    mmltk::backend::imaging::explore::detail::ExploreRenderedCardProbeAbi probe{};
    /// Records the augmentation seed used to reproduce this card.
    std::uint64_t seed = 0U;
    /// Reports whether image augmentation preview was requested.
    bool augmented = false;
    /// Indicates that a rendering card descriptor was available.
    bool card = false;
    /// Marks availability of an annotation selected for pixel inspection.
    bool probe_annotation = false;
    /// Associates measurements with the compiled artifact under inspection.
    std::uint64_t dataset_identity = 0U;
    /// Records the sampled image's erasure key when available.
    std::uint64_t image_key = 0U;
    /// Provides compiled source width and height in pixels.
    std::array<std::uint32_t, 2U> source_extent{};
    /// Distinguishes probes including the full grid of card samples.
    bool sampled_card = false;
    /// Separates configured transformation availability from preview enablement.
    bool augmentation_config_enabled = false;
  };

  /// Reserves the first seven 64-bit words before grid sample data.
  static constexpr std::size_t kCardSamplesOffset = 7U;
  /// Counts 64-bit words required for one complete probe result.
  static constexpr std::size_t kProbeFacts =
      kCardSamplesOffset +
      mmltk::backend::imaging::explore::detail::ExploreRenderedCardSampleGridAbi::kSampleCount *
          mmltk::backend::imaging::explore::detail::ExploreRenderedCardSampleGridAbi::
              kWordsPerSample;
  /// Preallocates one observation record per bounded visible card.
  std::array<RenderedProbe, kExploreVisibleItemCapacity> probes_{};
  /// Counts measurements awaiting transfer from the rendering stream.
  std::size_t probe_count_ = 0U;
  /// Bounds the result records consumed by the current host callback.
  std::size_t submitted_probes_ = 0U;
  /// Protects measurement buffers while diagnostic transfer or delivery is outstanding.
  std::atomic_bool probes_pending_{false};
  /// Orders asynchronous readback separately from the main rendering stream.
  cudaStream_t diagnostic_stream_ = nullptr;
  /// Signals completion of measurements before diagnostic readback begins.
  cudaEvent_t probes_ready_ = nullptr;
  /// Suspends further optional probing after a diagnostic resource or submission error.
  bool probes_disabled_ = false;
  /// Queues semantic counts and clean checksums, isolating probe failures from rendering.
  void DiagnoseRendered(const GalleryProductState&, const GalleryDescriptorStorage&,
                        mmltk::frameworks::gpu::ImagePlaneView, const GalleryThumbnailCache*,
                        mmltk::frameworks::gpu::ImagePlaneView,
                        mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t, std::uint64_t,
                        std::uint64_t, std::uint32_t, std::optional<std::size_t>, std::uint32_t,
                        std::uint32_t, std::uint32_t, std::uint32_t);
  /// Reports transformed annotation bounds and retained interval counts when diagnostics are
  /// enabled.
  static void DiagnoseDescriptors(const GalleryDescriptorStorage&, VisualDiagnosticSink, int,
                                  std::uint64_t, std::uint64_t, std::size_t, std::size_t,
                                  std::size_t);
  /// Records prepared augmentation inputs without affecting image submission on diagnostic failure.
  static void DiagnosePreparedImage(const ExploreRenderPlan&, const GalleryReadScheduler&,
                                    const mmltk::backend::models::rfdetr::GpuAugmentationExecutor&,
                                    VisualDiagnosticSink, const GalleryReadScheduler::Lane&,
                                    std::size_t, std::size_t) noexcept;
  /// Orders diagnostic copies after rendering and schedules host collection of submitted probes.
  void FlushProbes(std::uintptr_t);
  /// Creates a nonblocking stream and synchronization event or disables further probes.
  bool InitializeProbes() noexcept;
  /// Emits transferred records before releasing pending status for buffer reuse.
  void CollectProbes() noexcept;
  /// Formats measured coverage and checksum evidence with the originating image context.
  void EmitProbe(const RenderedProbe&, const std::uint64_t*) const noexcept;
  /// Serializes row-major pixel grids with red in the low byte of packed RGBA.
  void EmitCardSamples(const RenderedProbe&, const std::uint64_t*) const noexcept;
  /// Checks stream settlement before destruction and preserves resources when synchronization
  /// fails.
  mmltk::frameworks::gpu::SystemImageModel::Release ReleaseProbesChecked(
      decltype(&cudaStreamSynchronize), cudaError_t&) noexcept;

  /// Builds a probe observation tagged with its GPU and demand generation.
  [[nodiscard]] VisualDiagnosticFact Diagnostic(VisualDiagnosticOperation operation,
                                                std::uint64_t generation) const noexcept {
    return {.system = contracts::DiagnosticOwner::Explore,
            .operation = operation,
            .device = device_,
            .generation = generation};
  }
};
}  // namespace mmltk::controller::explore_detail
