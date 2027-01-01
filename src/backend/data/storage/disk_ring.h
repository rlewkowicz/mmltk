#pragma once
#include <memory>
#include <span>
#include "common/io/file_memory.h"
#include "frameworks/gpu/memory/device_dma_pool.h"

namespace mmltk::backend::data::detail {
class DiskRing;
/// Register a nonempty bounded member set and device arena on a shared disk ring with the requested
/// queue depth.
[[nodiscard]] std::shared_ptr<DiskRing> register_disk_files(std::span<const common::io::FileHandle>,
                                                            frameworks::gpu::DeviceDmaPool&,
                                                            unsigned depth);
}  // namespace mmltk::backend::data::detail
