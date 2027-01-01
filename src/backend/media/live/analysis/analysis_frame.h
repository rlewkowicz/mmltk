#pragma once
#include "backend/media/live/live_display_settings.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/media/live/gpu/live_device_types.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/media/live/decision/live_detection_completion.h"
#include "backend/media/live/live_decision.h"
#include <cstddef>
#include <utility>
#include <cstdint>
#include "frameworks/gpu/cuda/device_execution.h"
#include <memory>
#include <vector>

/// Coordinates Live media capture, analysis, frame presentation and retained outputs.
namespace mmltk::backend::media::live {
/// Keeps the assist preview available to consumers of an analyzed frame.
struct LiveAssistPlane final {
  /// Associate preview storage with a CUDA device and shared release diagnostics.
  explicit LiveAssistPlane(int device, std::shared_ptr<LiveCudaReleaseStatus> release)
      : storage(device, std::move(release)) {}

  /// Retains the preview allocation across rendering and playback.
  LiveRetainedCudaStorage storage;
  /// Measures reusable preview storage in bytes.
  std::size_t capacity{};
  /// Borrows interleaved color and alpha bytes in the retained device allocation.
  std::uint8_t* rgba{};
};

/// Owns refined mask data for the candidate targets of a decision pass.
struct LiveRefinedMasks final {
  /// Select the allocation device and share cleanup failures with the analysis owner.
  LiveRefinedMasks(int device, std::shared_ptr<LiveCudaReleaseStatus> release)
      : storage(device, std::move(release)) {}

  /// Keeps device pixels alive for the associated refinement targets.
  LiveRetainedCudaStorage storage;
  /// Counts device bytes available for refined mask pixels.
  std::size_t capacity{};
  /// Describes the refined areas and their slices of retained storage.
  std::vector<imaging::raster::AssistRefinement> targets;
};

/// Keeps the rasterized manual overlay alive independently of its producer slot.
struct LiveManualLayer final {
  /// Prepare retained layer storage with the compositor's device and release status.
  LiveManualLayer(int device, std::shared_ptr<LiveCudaReleaseStatus> release)
      : storage(device, std::move(release)) {}

  /// Owns the allocation backing the manual overlay view.
  LiveRetainedCudaStorage storage;
  /// Borrows the layer pixels and geometry for later composition.
  OverlayView view;
};

/// Preserves the original execution and policy context for rerendering a completed frame.
struct LiveAnalysisOrigin final {
  /// Selects the CUDA device on which analysis data resides.
  int device;
  /// Carries device placement into work performed after capture.
  gpu::DeviceExecution execution;
  /// Shares physical cleanup failures with consumers of the retained frame.
  std::shared_ptr<LiveCudaReleaseStatus> release;
  /// Retains the compiler used to reevaluate detection policy.
  std::shared_ptr<LivePolicyCompiler> policies;
};

/// Collects the clean source and optional completed analysis, decisions and overlay layers for one
/// rendering.
struct LiveAnalyzedInput {
  /// Keeps source pixels available for overlays without detector output.
  DeviceFrameLease raw_frame{};
  /// Retains the exact clean detector input and its results for Hold, assist and sampling.
  std::shared_ptr<const LiveDetectionCompletion> completion{};
  /// Identifies the display settings used to prepare this rendering.
  std::uint64_t display_revision{};
  /// Captures visual choices independently of later session edits.
  LiveDisplaySettings display{};
  /// Shares evaluated outcomes for the matching detection completion.
  std::shared_ptr<const LiveFrameDecisions> decisions{};
  /// Retains optional assist preview pixels until rendering finishes.
  std::shared_ptr<const LiveAssistPlane> preview{};
  /// Keeps the manual overlay selected for this frame.
  std::shared_ptr<const LiveManualLayer> manual{};
  /// Carries frame delay and playback information into presentation.
  LivePacing pacing{};
  /// Retains original tracking decisions for reevaluation of a paced held frame.
  std::shared_ptr<const LiveFrameDecisions> held_tracking{};

  /// Borrow the completion's preserved source when present or the raw overlay input otherwise.
  [[nodiscard]] const DeviceFrameLease& source() const noexcept {
    return completion ? completion->pixels_ : raw_frame;
  }

  /// Read the detection generation or zero when rendering raw input alone.
  [[nodiscard]] std::uint64_t generation() const noexcept {
    return completion ? completion->generation() : 0;
  }

  /// Borrow the analysis context from a required completion.
  [[nodiscard]] const auto& origin() const noexcept { return completion->origin_; }

  /// Borrow device annotations from a required completion for its remaining lifetime.
  [[nodiscard]] const auto& annotations() const noexcept { return completion->annotations_; }

  /// Check that a completion and its matching final decisions are both installed.
  [[nodiscard]] bool HasFinalDecisions() const noexcept {
    return completion && decisions && completion->HasFinalDecisions(*decisions);
  }
};
}  // namespace mmltk::backend::media::live
