#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <utility>
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
namespace mmltk::frameworks::gpu {
class DeviceContext;
// The preimage is an immutable, separately charged patch of a specific
// source generation. Its pointer never serves as a DMA or graphics claim.
struct ImagePreimage final {
 const std::shared_ptr<const void> storage;
 DeviceDmaPool* const pool;
 const DmaGrant original;
 const SourceImageView crop;
 const ImagePlaneView saved;
 ImagePreimage(const ImagePreimage&) = delete;

private:
 friend class ImagePixelHistory;
 ImagePreimage(std::shared_ptr<const void> memory, DeviceDmaPool* owner, DmaGrant grant, SourceImageView view, ImagePlaneView plane)
     : storage(std::move(memory)), pool(owner), original(grant), crop(view), saved(plane) {}
};
class ImagePixelHistory final {
 struct State;

public:
 enum class Snapshot : std::uint8_t { Unavailable, Pending, Ready, Failed };
 using Draw = std::function<void(ImagePlaneView, std::uintptr_t)>;
 using Observe = decltype(ImageSourceBinding::observe_transfer);
 explicit ImagePixelHistory(DeviceContext, std::size_t bytes, std::size_t patch_limit = kDmaSlotBytes);
 ~ImagePixelHistory() noexcept;
 ImagePixelHistory(const ImagePixelHistory&) = delete;
 ImagePixelHistory& operator=(const ImagePixelHistory&) = delete;
 // The rendering owner serializes edit and undo requests.
 // The mutable reader stays with that owner through Finish.
 [[nodiscard]] bool Begin(DmaImageRead&, ImageRegion damage, std::uintptr_t source_ready = 0, Observe = nullptr, ImageTransferProbe = {});
 [[nodiscard]] bool Finish(DmaImageRead&, const Draw&, std::stop_token cancel = {});
 [[nodiscard]] bool Undo(DmaImageRead&);
 [[nodiscard]] Snapshot status() const noexcept;
 [[nodiscard]] bool rolled_back() const noexcept;
 [[nodiscard]] std::size_t resident_bytes() const noexcept;
 [[nodiscard]] std::size_t reserved_bytes() const noexcept;
 [[nodiscard]] std::size_t patch_bytes() const noexcept;
 [[nodiscard]] std::shared_ptr<const ImagePreimage> Original() const noexcept;
 [[nodiscard]] bool Reset() noexcept;

private:
 std::unique_ptr<State> state_;
};
}  // namespace mmltk::frameworks::gpu
