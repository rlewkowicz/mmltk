#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>

namespace mmltk::frameworks::gpu {
struct DmaGrant;
}

namespace mmltk::backend::data {
namespace tensor {
enum class Payload : std::uint8_t { Image, Numeric, Semantics };
}
struct ReadCancelled final : std::runtime_error {
 ReadCancelled():std::runtime_error("tensor read cancelled") {}
};
struct TensorDraw final {
 std::uint64_t sample{};
 tensor::Payload payload{};
};
struct TensorRead final {
 std::uint32_t draws{}, fragments{}, cache_hits{}, physical{}, cancellations{};
 std::uint64_t useful{}, padded{}, peak_bytes{};
 std::uint32_t peak_depth{}, verified{}, verification_batches{}, repeats{};
 std::chrono::nanoseconds controller_wait{};
 std::uint64_t controller_cpu_ns{};
};
// Explicit diagnostic window for standalone benchmarks. A reader retains the
// counter storage through worker retirement, even if its window closes early.
class CompiledTransferWindow final {
public:
 struct Counts {
  std::atomic<std::uint64_t> host{},file{},raw{},physical{},hits{},aliases{},h2d_readers{},gdr_readers{},file_readers{},raw_readers{},compatibility{};
 };
 CompiledTransferWindow();
 ~CompiledTransferWindow();
 CompiledTransferWindow(const CompiledTransferWindow&)=delete;
 CompiledTransferWindow& operator=(const CompiledTransferWindow&)=delete;
 [[nodiscard]] const Counts& counts() const noexcept { return *counts_; }
private:
 friend class CompiledSourceReader;
 static std::atomic<std::shared_ptr<Counts>> active_;
 std::shared_ptr<Counts> counts_;
};
// Optional physical transfer observation on the issuing worker. A submitted
// event names the exact wave. Every settled event counts both CQE classes.
struct DiskTransferObservation final {
 enum class Phase : std::uint8_t { Submitted, Settled };
 void* context{};
 void (*report)(void*,Phase,unsigned originals,unsigned cancellations) noexcept = nullptr;
 void (*verified)(void*,const frameworks::gpu::DmaGrant&) noexcept = nullptr;
 void (*assignment)(void*,unsigned controller,unsigned preferred_device,unsigned rank,unsigned shard,int device,std::uint64_t sample,std::uint32_t issued) noexcept = nullptr;
 void (*issued)(void*,const TensorRead&,std::chrono::nanoseconds) noexcept = nullptr;
 std::uint64_t (*cpu_clock)() noexcept=nullptr;
};
struct DiskResources final {
 std::uint32_t registrations{}, status_allocations{}, streams{}, events{};
 std::uint64_t status_bytes{},raw_host_bytes{};
 std::uint32_t raw_host_allocations{};
 bool operator==(const DiskResources&) const = default;
};
struct DiskQueue final {
 std::uint32_t depth = 16, chunk = 1U << 20;
 bool cache = true;
 DiskTransferObservation observation{};
 unsigned rank{};
 // A direct measurement belongs to this reader, independent of any standalone window.
 std::shared_ptr<CompiledTransferWindow::Counts> counters{};
};
}  // namespace mmltk::backend::data
