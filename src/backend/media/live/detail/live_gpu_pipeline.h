#pragma once
#include "live_device_types.h"
#include "../live_analysis_measurement.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/imaging/raster/image_operations.h"
#include "src/frameworks/gpu/cuda/device_frame_continuation.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>
namespace mmltk::backend::media::live {
namespace detail {
cudaError_t produce_frame(gpu::DeviceFrameGeneration*,gpu::DeviceFrameGeneration,bool,cudaStream_t);
cudaError_t arm_frame(gpu::DeviceFrameContinuation*,gpu::DeviceFrameAdmission*,unsigned long long,std::uint64_t,std::uint64_t,std::uint64_t,cudaStream_t);
cudaError_t withdraw_frame(gpu::DeviceFrameAdmission*,unsigned long long,cudaStream_t);
cudaError_t dispatch_frame(gpu::DeviceFrameContinuation*, std::uint64_t, cudaGraphExec_t, cudaStream_t);
cudaError_t complete_frame(gpu::DeviceFrameContinuation*, cudaStream_t);
cudaError_t stamp_frame(std::uint64_t*, cudaStream_t, const std::uint64_t* ready=nullptr, std::uint64_t* visible=nullptr, const bool* enabled=nullptr);
cudaError_t fingerprint(const void*, std::size_t, std::uint64_t*, cudaStream_t);
}
class LiveGpuPipeline final {
 using Provider = std::shared_ptr<ml::runtime::AnalysisProvider>;
 using Input = ml::runtime::AnalysisInput;
 using Annotation = ml::runtime::AnalysisAnnotationStorage;
 using Transform = imaging::raster::PlanarTransform;
 using Crop = imaging::raster::PlanarCrop;
 static constexpr auto maximum = ml::runtime::kMaximumAnalysisRegions;
 struct Control {
  gpu::DeviceFrameContinuation frame;
  std::uint64_t forward_begin{},forward_end[maximum]{},correlation{};
  std::uint64_t visible{}, start{}, ends[maximum]{};
  Crop crops[maximum]{};
  std::uint64_t fingerprint{};
  gpu::DeviceFrameAdmission comparison{};
  gpu::DeviceFrameGeneration replay{};
 };
 struct Execution;
 std::vector<std::unique_ptr<Execution>> slots_;
 Execution* selected_{};
 Transform plan_{};
 std::array<Input,maximum> inputs_{};
 std::unique_ptr<gpu::PinnedHostBuffer> storage_;
 Control* host_{};
 Control* device_{};
 cudaEvent_t ready_{}, begin_{}, end_{};
 std::array<cudaEvent_t,maximum> observed_{};
 std::uint64_t generation_{};
 cudaStream_t main_{};
 LiveDispatch facts_{};
 bool observing_{}, measuring_{}, installed_{};
 LiveDispatchComparison comparison_{};
 std::array<std::uint64_t,4> resize_times_{};
 bool combined_{}, nearest_{};
 std::uint64_t submitted_ns_{}, branch_start_ns_{},descriptor_bytes_{};
 performance::GpuMeasurement::Device observed_device_{};
 unsigned long long ticket_{};
 gpu::DeviceFrameAdmission* admission_{};
 std::shared_ptr<const void> admission_owner_;
 bool publishing_{};
 std::uint64_t host_anchor_{};
 gpu::DeviceFrameGeneration expected_{};
 void Arm(gpu::DeviceFrameAdmission*,std::uint64_t,std::uint64_t);
 void Consume(const DeviceFrameView&,const gpu::DeviceFrameGeneration*);
 void Tune();
 void Resize(bool nearest, bool combined);
 void Install(Execution&, std::span<const Provider>, std::span<Annotation>);
 [[nodiscard]] bool SeparateInputs(const DeviceFrameView&) const noexcept;
 [[nodiscard]] bool Independent(const DeviceFrameLease&) const noexcept;
 void Compare(const DeviceFrameView&);
 [[nodiscard]] std::uint64_t Fingerprint();
 void Publish(const DeviceFrameView&);
 [[nodiscard]] bool Settle(bool device);
 void CountReadback();
public:
 LiveGpuPipeline();
 ~LiveGpuPipeline();
 LiveGpuPipeline(const LiveGpuPipeline&) = delete;
 LiveGpuPipeline& operator=(const LiveGpuPipeline&) = delete;
 [[nodiscard]] bool Prepare(const DeviceFrameLease&, std::uint64_t, std::size_t, std::span<const Provider>, std::span<const cudaStream_t>, std::span<Annotation>);
 [[nodiscard]] bool CanPublish(const DeviceFrameLease&) const noexcept;
 void Arm(const DeviceFrameLease&);
 void Withdraw();
 [[nodiscard]] gpu::DeviceFrameDisposition disposition() const noexcept {return host_->frame.disposition;}
 // The capture publisher holds its source lease across the handoff. Generated
 // work runs exclusively on the analysis stream.
 void SourceReady(const DeviceFrameLease&);
 void Submit(const DeviceFrameView&,std::span<const cudaStream_t>);
 [[nodiscard]] bool Captured() const noexcept;
 [[nodiscard]] const void* Destination(std::size_t i) const noexcept { return inputs_[i].tensor.device_data; }
 [[nodiscard]] ml::runtime::DetectorExecution Finish(std::span<Annotation>);
 void EndBranch(std::size_t,cudaStream_t);
 void SettleBranches();
 void Observe(performance::GpuMeasurement::Window*,const DeviceFrameView&,std::uint64_t,std::uint64_t,
              const performance::GpuMeasurement::Provider&,const performance::GpuMeasurement::Admission&);
 [[nodiscard]] const LiveDispatch& facts() const noexcept { return facts_; }
 [[nodiscard]] cudaError_t Close() noexcept;
};
}  // namespace mmltk::backend::media::live
