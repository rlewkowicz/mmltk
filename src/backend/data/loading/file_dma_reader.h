#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/common/io/file_memory.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::backend::data {
namespace detail {
class DiskRing;
[[nodiscard]] std::shared_ptr<DiskRing> register_disk_files(std::span<const common::io::FileHandle>,frameworks::gpu::DeviceDmaPool&,unsigned depth);
}
struct TensorDraw final {
 std::uint64_t sample{};
 tensor::Payload payload{};
};
struct TensorFragment final {
 std::uint32_t draw{}, relative{};
 tensor::Sample sample{};
 tensor::Payload payload{};
 frameworks::gpu::DeviceDmaPool::Lease lease;
};
struct TensorRead final {
 std::uint32_t draws{}, fragments{}, cache_hits{}, physical{}, cancellations{};
 std::uint64_t useful{}, padded{}, peak_bytes{};
 std::uint32_t peak_depth{}, verified{}, verification_batches{}, repeats{};
};
// Optional physical transfer observation on the issuing worker. A submitted
// event names the exact wave. Every settled event counts both CQE classes.
struct DiskTransferObservation final {
 enum class Phase : std::uint8_t { Submitted, Settled };
 void* context{};
 void (*report)(void*,Phase,unsigned originals,unsigned cancellations) noexcept = nullptr;
 void (*verified)(void*,const frameworks::gpu::DmaGrant&) noexcept = nullptr;
};
struct DiskResources final {
 std::uint32_t registrations{}, status_allocations{}, streams{}, events{};
 std::uint64_t status_bytes{};
 bool operator==(const DiskResources&) const = default;
};
struct DiskQueue final {
 std::uint32_t depth = 16, chunk = 1U << 20;
 bool cache = true;
 DiskTransferObservation observation{};
};
// Owned by one physical I/O worker, inside its DeviceDmaSession. Each call
// consumes a prefix of ordered draws. On slot pressure retain the suffix and
// resume from the consumer queue's completion event. Consumer leases must
// reserve TrySubmitDeferred before exposing pointers to a terminal stream.
class FileDmaReader final {
public:
 FileDmaReader(std::shared_ptr<const tensor::Object>, frameworks::gpu::DeviceDmaPool&, std::string consumers, DiskQueue = {});
 ~FileDmaReader();
 FileDmaReader(const FileDmaReader&) = delete;
 FileDmaReader& operator=(const FileDmaReader&) = delete;
 [[nodiscard]] DiskResources resources() const noexcept;
 [[nodiscard]] const frameworks::gpu::DmaCapability& capability() const noexcept;
 // Probe consumes cold grants through digest and physical release. It never
 // exports source pointers and never enables application reads on its own.
 [[nodiscard]] TensorRead probe(std::span<const TensorDraw>, std::stop_token = {});
 void admit(const frameworks::gpu::DmaEvidence&);
 [[nodiscard]] TensorRead read(std::span<const TensorDraw>, std::span<TensorFragment>, std::stop_token = {});
private:
 struct State;
 std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::data
