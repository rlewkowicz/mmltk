#pragma once
#include "src/backend/media/live/live_frame_id.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include <array>
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <cuda_runtime_api.h>
namespace mmltk::backend::media::live {
struct LiveFrameDecisions;
struct LiveAnalyzedInput;
// Completed host projection of one region. Spans are borrowed from the owning
// product, retain canonical joint values, and contain only the initialized prefix.
struct LiveMaskRead {
 const void* data{};
 std::uint32_t width{}, height{};
 ml::runtime::AnalysisElementType type{};
 [[nodiscard]] bool contains(unsigned x, unsigned y, unsigned source_width, unsigned source_height) const noexcept;
};
struct LiveMaskStorage final {
 using Read = const void* (*)(int, const void*, std::size_t, std::unique_ptr<frameworks::gpu::PinnedHostBuffer>&);
 std::shared_ptr<const void> custody;
 int device{};
 Read read{};
};
struct LiveRetainedMasks final {
 ml::runtime::AnalysisDeviceBuffer plane{};
 LiveMaskStorage storage;
 std::size_t count{};
 [[nodiscard]] LiveMaskRead Read(std::size_t instance, std::unique_ptr<frameworks::gpu::PinnedHostBuffer>& scratch) const;
};
struct LiveAnalysisRegion final {
 mmltk::backend::ml::runtime::AnalysisRegion source_region{};
 mmltk::backend::data::catalog::ClassReferenceDomain class_domain{};
 std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog;
 std::size_t count = 0;
 std::uint32_t keypoint_capacity = 0;
 bool masks_available = false, keypoints_available = false;
 std::span<const std::array<float, 4>> boxes_xyxy{};
 std::span<const std::array<float, 4>> proposals_xyxy{};
 std::span<const std::int32_t> class_references{};
 std::span<const float> confidences{};
 std::span<const std::array<std::uint8_t, 3>> colors_rgb{};
 LiveRetainedMasks masks{};
 std::span<const mmltk::backend::ml::runtime::AnalysisKeypoint> keypoints{};
 std::span<const std::int32_t> keypoint_counts{};
};
// Compact values use the compositor's pinned readback and the receiver's reusable
// host copy. Both retain immutable mask allocations independently of the engine.
class LiveAnalysisProduct final {
public:
 enum class Storage : std::uint8_t { Host, Pinned };
 using Allocate = std::shared_ptr<void> (*)(std::size_t, Storage);
 using DeviceCopy = cudaError_t (*)(void*, const void*, std::size_t, std::uintptr_t) noexcept;
 explicit LiveAnalysisProduct(Storage storage = Storage::Host, Allocate allocation = nullptr);
 ~LiveAnalysisProduct();
 LiveAnalysisProduct(const LiveAnalysisProduct&) = delete;
 LiveAnalysisProduct& operator=(const LiveAnalysisProduct&) = delete;
 void Reset(LiveFrameId = {}) noexcept;
 void PrepareDevice(LiveFrameId, std::uint32_t width, std::uint32_t height, std::span<const mmltk::backend::ml::runtime::AnalysisAnnotationStorage>, LiveMaskStorage masks = {});
 [[nodiscard]] cudaError_t EnqueueDeviceCopy(std::uintptr_t stream, DeviceCopy = nullptr) noexcept;
 // Called on the existing physical completion boundary, before analyzer release.
 void CompleteDeviceCopy();
 // Failure/Stop may discard a product after the same stream has settled.
 void SettleDeviceCopy() noexcept;
 void CopyFrom(const LiveAnalysisProduct&);
 void BindAnalysis(std::shared_ptr<const LiveAnalyzedInput>);
 [[nodiscard]] const std::shared_ptr<const LiveAnalyzedInput>& retained_input() const noexcept { return input_; }
 [[nodiscard]] const std::shared_ptr<const LiveFrameDecisions>& decisions() const noexcept { return decisions_; }
 [[nodiscard]] LiveFrameId frame() const noexcept;
 [[nodiscard]] bool ready() const noexcept;
 [[nodiscard]] bool analyzed() const noexcept;
 [[nodiscard]] std::span<const LiveAnalysisRegion> regions() const noexcept;
 [[nodiscard]] std::size_t capacity_bytes() const noexcept;

private:
 std::shared_ptr<const LiveAnalyzedInput> input_;
 std::shared_ptr<const LiveFrameDecisions> decisions_;
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::live
