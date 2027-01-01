#pragma once
#include "live_device_types.h"
#include "live_gpu_publication.h"
#include "backend/media/live/live_analysis_measurement.h"
#include "backend/media/live/live_dispatch.h"
#include "backend/ml/runtime/analysis_capture.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/detector_execution.h"
#include "backend/imaging/raster/image_operations.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <cuda_runtime_api.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace mmltk::backend::media::live {
/// Prepares final crop tensors and coordinates host or qualified device launches against retained
/// frame storage.
class LiveGpuPipeline final {
  /// Shares one detector provider per active crop.
  using Provider = std::shared_ptr<ml::runtime::AnalysisProvider>;
  /// Describes a provider-owned tensor destination and normalization policy.
  using Input = ml::runtime::AnalysisInput;
  /// Carries one crop's device outputs and survivor count through execution.
  using Annotation = ml::runtime::AnalysisAnnotationStorage;
  /// Specifies source layout, normalization and target tensor geometry for compatible adjacent
  /// crops.
  using Transform = imaging::raster::PlanarTransform;
  /// Maps one source pixel rectangle directly to its final device input.
  using Crop = imaging::raster::PlanarCrop;
  /// Bounds fixed crop descriptors, timestamps and branch synchronization by the analysis region
  /// limit.
  static constexpr auto maximum = ml::runtime::kMaximumAnalysisRegions;

  /// Defines the shared host and CUDA layout for admission, timing, transforms and qualification.
  struct Control {
    /// Carries the lane's execution receipt at the start of the transferable control block.
    detail::DeviceFrameContinuation frame;
    /// Marks GPU time in nanoseconds after resizing and before detector execution.
    std::uint64_t forward_begin{};
    /// Records each branch's GPU inference end in nanoseconds before selection.
    std::uint64_t forward_end[maximum]{};
    /// Provides the trailing device timestamp paired with a host observation.
    std::uint64_t correlation{};
    /// Copies optional producer visibility time for measuring dispatch delay.
    std::uint64_t visible{};
    /// Marks the start of observed analysis work on the GPU timeline.
    std::uint64_t start{};
    /// Records per-crop GPU completion timestamps including selection.
    std::uint64_t ends[maximum]{};
    /// Stores the active rectangles and independent destination bindings in crop order.
    Crop crops[maximum]{};
    /// Accumulates a device comparison value for initialized output bytes.
    std::uint64_t fingerprint{};
    /// Provides private admission words so qualification cannot consume a live producer ticket.
    detail::DeviceFrameAdmission comparison{};
    /// Holds the synthetic publication referring to the same retained input during qualification.
    detail::DeviceFrameGeneration replay{};
  };

  static_assert(std::is_standard_layout_v<Control> && std::is_trivially_copyable_v<Control>);
  static_assert(offsetof(Control, frame) == 0 &&
                offsetof(Control, visible) ==
                    offsetof(Control, correlation) + sizeof(Control::correlation));
  static_assert(offsetof(Control, crops) == offsetof(Control, ends) + sizeof(Control::ends));
  struct Execution;
  /// Owns graph resources separately for each reusable result slot.
  std::vector<std::unique_ptr<Execution>> slots_;
  /// Borrows the execution selected for the current result reservation.
  Execution* selected_{};
  /// Groups contiguous crops with identical final tensor transformations.
  std::array<Transform, maximum> transforms_{};
  /// Bounds the initialized crop prefix for this configuration.
  unsigned count_{};
  /// Identifies the crop responsible for an in-progress preparation or validation failure.
  std::optional<std::size_t> preparing_;
  /// Caches provider input bindings for the active generation.
  std::array<Input, maximum> inputs_{};
  /// Owns pinned host memory for descriptors and completion readback.
  std::unique_ptr<gpu::PinnedHostBuffer> storage_;
  /// Borrows the host control block within the pinned allocation.
  Control* host_{};
  /// Points to the matching control allocation referenced by device kernels and graphs.
  Control* device_{};
  /// Orders input reuse and publishes prepared tensors across execution streams.
  cudaEvent_t ready_{};
  /// Starts elapsed-time measurement for matched setup alternatives.
  cudaEvent_t begin_{};
  /// Ends timed setup work and permits completion synchronization.
  cudaEvent_t end_{};
  /// Joins independently submitted crop timing observations on the main stream.
  std::array<cudaEvent_t, maximum> observed_{};
  /// Identifies the model configuration accepted by installed graph receipts.
  std::uint64_t generation_{};
  /// Borrows the first crop's stream for preprocessing and graph submission.
  cudaStream_t main_{};
  /// Records active resize choices, qualification and dispatch eligibility.
  LiveDispatch facts_{};
  /// Enables installation of optional GPU observation resources.
  bool observing_{};
  /// Tracks whether this operation falls in a selected measurement window.
  bool measuring_{};
  /// Marks setup or qualification performed during this preparation.
  bool installed_{};
  /// Selects automatic dispatch or a matched host or device comparison.
  LiveDispatchComparison comparison_{};
  /// Stores average resize nanoseconds for nearest and bilinear sampling with grouped or separate
  /// crops.
  std::array<std::uint64_t, 4> resize_times_{};
  /// Enables fused launches for adjacent crops sharing the same transform.
  bool combined_{};
  /// Selects nearest-neighbor sampling in place of bilinear interpolation.
  bool nearest_{};
  /// Measures elapsed host submission time in nanoseconds when observation is active.
  std::uint64_t submitted_ns_{};
  /// Anchors the host interval through submission of the final independent branch.
  std::uint64_t branch_start_ns_{};
  /// Counts the control bytes uploaded for this observed operation.
  std::uint64_t descriptor_bytes_{};
  /// Preserves GPU ordinal, UUID and name when available for diagnostics.
  performance::GpuMeasurement::Device observed_device_{};
  /// Identifies the most recently armed opportunity for one consumer.
  unsigned long long ticket_{};
  /// Borrows the active admission words until withdrawal or successful completion.
  detail::DeviceFrameAdmission* admission_{};
  /// Keeps live admission memory resident independently of the prior frame lease.
  std::shared_ptr<const void> admission_owner_;
  /// Distinguishes producer-triggered settlement from host-submitted graph completion.
  bool publishing_{};
  /// Provides the steady-clock nanosecond sample paired with trailing GPU correlation.
  std::uint64_t host_anchor_{};
  /// Preserves the expected source address and generation for receipt validation.
  detail::DeviceFrameGeneration expected_{};
  /// Reserve a fresh ticket for a session, lower ordinal bound and active model generation.
  void Arm(detail::DeviceFrameAdmission*, std::uint64_t, std::uint64_t);
  /// Wait for source readiness and copy a compile-time-bounded slice of the execution descriptor.
  template <std::size_t Offset, std::size_t Bytes>
  void Upload(const DeviceFrameView&, const char* wait, const char* copy);
  /// Grant access to an immutable producer publication and launch the dispatcher that checks it.
  void Consume(const DeviceFrameView&, const detail::DeviceFrameGeneration*);
  /// Time equal resize workloads on one leased frame before inference and fix sampling for matched
  /// comparisons.
  void Tune();
  /// Write crops directly into their provider tensors with the selected sampling and grouping.
  void Resize(bool nearest, bool combined);
  /// Capture complete detection branches, declining incompatible graphs and preserving the host
  /// route where supported.
  void Install(Execution&, std::span<const Provider>, std::span<Annotation>);
  /// Reject any byte overlap between input tensor allocations and the current physical source.
  [[nodiscard]] bool SeparateInputs(const DeviceFrameView&) const noexcept;
  /// Require a valid independently retained, full-length packed source with compatible layout,
  /// separate stream and disjoint inputs.
  [[nodiscard]] bool Independent(const DeviceFrameLease&) const noexcept;
  /// Warm and time host and device entry points on the same retained frame, comparing initialized
  /// output before selecting generated launch.
  void Compare(const DeviceFrameView&);
  /// Validate settled counts and initialized planes, then return their combined device-computed
  /// fingerprint after synchronizing.
  [[nodiscard]] std::uint64_t Fingerprint();
  /// Upload a complete source descriptor and launch the selected graph from the host.
  void Publish(const DeviceFrameView&);
  /// Synchronize count and receipt reads, returning false for an unissued withdrawn or superseded
  /// generation and throwing on mismatches.
  [[nodiscard]] bool Settle(bool device);

public:
  /// Start without allocated controls, selected branches or a qualified publisher.
  LiveGpuPipeline();
  /// Attempt graph, event and control cleanup without propagating an error.
  ~LiveGpuPipeline();
  /// Keep executable bindings unique to this pipeline and its result slots.
  LiveGpuPipeline(const LiveGpuPipeline&) = delete;
  /// Prevent assignment over retained provider and publication resources.
  LiveGpuPipeline& operator=(const LiveGpuPipeline&) = delete;
  /// Require matching crop and output counts and disjoint square float or half RGB inputs,
  /// returning false for unavailable or provider-managed preprocessing.
  [[nodiscard]] bool Prepare(const DeviceFrameLease&, std::uint64_t, std::size_t,
                             std::span<const Provider>, std::span<const cudaStream_t>,
                             std::span<Annotation>);

  /// Read the crop being prepared when attributing a branch-specific error.
  [[nodiscard]] std::optional<std::size_t> preparing_crop() const noexcept { return preparing_; }

  /// Check that generated dispatch is selected and the source supports independent retirement.
  [[nodiscard]] bool CanPublish(const DeviceFrameLease&) const noexcept;
  /// Retain a qualified source's admission owner and arm only for later ordinals in its session.
  void Arm(const DeviceFrameLease&);
  /// Withdraw the current ticket and wait for its stream before releasing the admission owner.
  void Withdraw();

  /// Read the last host receipt after the associated control transfer has settled.
  [[nodiscard]] detail::DeviceFrameDisposition disposition() const noexcept {
    return host_->frame.disposition;
  }

  /// Submit on the analysis stream while the publisher holds the source lease, sending incompatible
  /// reads through cancellation.
  void SourceReady(const DeviceFrameLease&);
  /// Submit a waiting frame through the host graph or prepare tensors and order each provider
  /// stream after resize.
  void Submit(const DeviceFrameView&, std::span<const cudaStream_t>);
  /// Check whether a complete graph is installed for the selected slot.
  [[nodiscard]] bool Captured() const noexcept;

  /// Borrow the provider's device input address for an active crop index.
  [[nodiscard]] const void* Destination(std::size_t i) const noexcept {
    return inputs_[i].tensor.device_data;
  }

  /// Settle one output per branch, returning empty timing on withdrawal and throwing on invalid
  /// crops unless a full failure span is supplied.
  [[nodiscard]] ml::runtime::DetectorExecution Finish(std::span<Annotation>,
                                                      std::span<const char*> failures = {});
  /// Record an observed branch end on its stream and finish host timing after the last submission.
  void EndBranch(std::size_t, cudaStream_t);
  /// Join observed branch events and synchronize timing readback only during measurement.
  void SettleBranches();
  /// Record bounded layout, transfer, timing and launch evidence for an optional GPU measurement
  /// window.
  void Observe(performance::GpuMeasurement::Window*, const DeviceFrameView&, std::uint64_t,
               std::uint64_t, const performance::GpuMeasurement::Provider&,
               const performance::GpuMeasurement::Admission&);

  /// Borrow current dispatch eligibility, qualification results and submission choices.
  [[nodiscard]] const LiveDispatch& facts() const noexcept { return facts_; }

  /// After work settles release graph resources before controls, returning the first CUDA error
  /// without clearing failed handles.
  [[nodiscard]] cudaError_t Close() noexcept;
};
}  // namespace mmltk::backend::media::live
