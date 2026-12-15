#pragma once
#include <memory>
#include <span>
#include "src/common/io/file_memory.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
namespace mmltk::backend::data::detail {
class DiskRing;
[[nodiscard]] std::shared_ptr<DiskRing> register_disk_files(std::span<const common::io::FileHandle>, frameworks::gpu::DeviceDmaPool&, unsigned depth);
}  // namespace mmltk::backend::data::detail
