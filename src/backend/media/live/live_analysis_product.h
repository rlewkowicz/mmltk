#pragma once
#include "src/backend/media/live/live_frame_id.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/imaging/raster/image_assist.h"
#include <array>
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <cuda_runtime_api.h>
namespace mmltk::backend::media::live {
namespace performance { struct AnalysisReadbackTotals; }
struct LiveFrameDecisions;
struct LiveAnalyzedInput;
class LiveDetectionCompletion;
namespace test_support {
struct LiveAnalysisFixture;
}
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
 [[nodiscard]] static LiveRetainedMasks Binary(const imaging::raster::AssistRefinement&, std::shared_ptr<const void>, int device);
 ml::runtime::AnalysisDeviceBuffer plane{};
 LiveMaskStorage storage;
 std::size_t count{};
 [[nodiscard]] LiveMaskRead Read(std::size_t instance, std::unique_ptr<frameworks::gpu::PinnedHostBuffer>& scratch) const;
};
struct LiveAnalysisRegion final {
 [[nodiscard]] imaging::raster::AssistInstance Instance(std::size_t index) const;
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
// One compact projection of the initialized candidates, including deferred mask reads.
class LiveCandidateProduct final {
public:
 enum class Storage : std::uint8_t { Host, Pinned };
 using Allocate = std::shared_ptr<void> (*)(std::size_t, Storage);
 using DeviceCopy = cudaError_t (*)(void*, const void*, std::size_t, std::uintptr_t) noexcept;
 struct CopySubmission {
  cudaError_t status;
  bool attempted;
 };
 explicit LiveCandidateProduct(Storage storage = Storage::Host, Allocate allocation = nullptr);
 ~LiveCandidateProduct();
 LiveCandidateProduct(const LiveCandidateProduct&) = delete;
 LiveCandidateProduct& operator=(const LiveCandidateProduct&) = delete;
 void Reset(LiveFrameId = {}) noexcept;
 // Size reusable host pages for one admitted device output before submission.
 void ReserveReadback(const ml::runtime::AnalysisAnnotationStorage&);
 void ReserveReadback(std::span<const ml::runtime::AnalysisAnnotationStorage>);
 void PrepareDevice(LiveFrameId, std::uint32_t width, std::uint32_t height, std::span<const mmltk::backend::ml::runtime::AnalysisAnnotationStorage>, LiveMaskStorage masks = {});
 [[nodiscard]] CopySubmission EnqueueDeviceCopy(std::uintptr_t stream, DeviceCopy = nullptr, performance::AnalysisReadbackTotals* = nullptr) noexcept;
 // Publish initialized spans after the compact transfer has physically completed.
 void CompleteDeviceCopy();
 // Failure/Stop may discard a product after the same stream has settled.
 void SettleDeviceCopy() noexcept;
 void CopyFrom(const LiveCandidateProduct&);
 [[nodiscard]] LiveFrameId frame() const noexcept;
 [[nodiscard]] bool ready() const noexcept;
 [[nodiscard]] bool analyzed() const noexcept;
 [[nodiscard]] std::span<const LiveAnalysisRegion> regions() const noexcept;
 [[nodiscard]] std::size_t capacity_bytes() const noexcept;

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
// A receiver shares the bound immutable candidates or copies independently owned values.
class LiveAnalysisProduct final {
public:
 using Storage = LiveCandidateProduct::Storage;
 using Allocate = LiveCandidateProduct::Allocate;
 explicit LiveAnalysisProduct(Storage storage = Storage::Host, Allocate allocation = nullptr) : owned_(storage, allocation) {}
 LiveAnalysisProduct(const LiveAnalysisProduct&) = delete;
 LiveAnalysisProduct& operator=(const LiveAnalysisProduct&) = delete;
 void Reset(LiveFrameId = {}) noexcept;
 void CopyFrom(const LiveAnalysisProduct&);
 [[nodiscard]] const std::shared_ptr<const LiveDetectionCompletion>& completion() const noexcept;
 [[nodiscard]] const std::shared_ptr<const LiveFrameDecisions>& decisions() const noexcept;
 [[nodiscard]] LiveFrameId frame() const noexcept { return values_->frame(); }
 [[nodiscard]] bool ready() const noexcept { return values_->ready(); }
 [[nodiscard]] bool analyzed() const noexcept { return values_->analyzed(); }
 [[nodiscard]] std::span<const LiveAnalysisRegion> regions() const noexcept { return values_->regions(); }
 [[nodiscard]] std::size_t capacity_bytes() const noexcept { return values_->capacity_bytes(); }

private:
 void Bind(std::shared_ptr<const LiveAnalyzedInput>);
 LiveCandidateProduct owned_;
 const LiveCandidateProduct* values_ = &owned_;
 std::shared_ptr<const LiveAnalyzedInput> rendering_;
 friend class LiveCompositor;
 friend class LiveHeldRenderer;
 friend struct test_support::LiveAnalysisFixture;
};
}  // namespace mmltk::backend::media::live
