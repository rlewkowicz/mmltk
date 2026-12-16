#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
#include "src/frameworks/gpu/image/image_source_binding.h"
namespace mmltk::frameworks::gpu {
// Execution-owner storage. Reused only after settlement of the issuing stream.
class ImageTransferTimer final {
public:
 ImageTransferTimer() = default;
 ImageTransferTimer(const ImageTransferTimer&) = delete;
 ImageTransferTimer& operator=(const ImageTransferTimer&) = delete;
 ~ImageTransferTimer();
 void Begin(ImageTransferProbe, ImagePixelTransfer, std::uint64_t read, std::uint64_t write, std::uintptr_t stream, std::uint32_t reserved_root = 0, std::uint32_t secondary_resident = 0) noexcept;
 void End(std::uintptr_t stream) noexcept;
 void Complete(bool settled) noexcept;

private:
 ImageTransferProbe probe_{};
 ImageTransferSample sample_{};
 cudaEvent_t begin_{}, end_{};
 bool started_{}, timed_{};
};
}  // namespace mmltk::frameworks::gpu
