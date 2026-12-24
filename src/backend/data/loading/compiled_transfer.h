#pragma once
#include <atomic>
#include <bit>
#include <cerrno>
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
 ReadCancelled() : std::runtime_error("tensor read cancelled") {}
};
struct TensorDraw final {
 std::uint64_t sample{};
 tensor::Payload payload{};
};
struct TensorRead final {
 std::uint32_t draws{}, fragments{}, cache_hits{}, physical{}, cancellations{};
 std::uint64_t useful{}, padded{}, peak_bytes{};
 std::uint32_t peak_depth{}, completed{}, verified{}, verification_batches{}, repeats{};
 std::chrono::nanoseconds controller_wait{};
 std::uint64_t controller_cpu_ns{};
};
// Explicit diagnostic window for standalone benchmarks. A reader retains the
// counter storage through worker retirement, even if its window closes early.
class CompiledTransferWindow final {
public:
 struct Counts {
  std::atomic<std::uint64_t> host{}, file{}, raw{}, physical{}, hits{}, aliases{}, h2d_readers{}, gdr_readers{}, file_readers{}, raw_readers{}, compatibility{};
 };
 CompiledTransferWindow();
 ~CompiledTransferWindow();
 CompiledTransferWindow(const CompiledTransferWindow&) = delete;
 CompiledTransferWindow& operator=(const CompiledTransferWindow&) = delete;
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
 void (*report)(void*, Phase, unsigned originals, unsigned cancellations) noexcept = nullptr;
 void (*completed)(void*, const frameworks::gpu::DmaGrant&) noexcept = nullptr;
 void (*assignment)(void*, unsigned controller, unsigned preferred_device, unsigned rank, unsigned shard, int device, std::uint64_t sample, std::uint32_t issued) noexcept = nullptr;
 void (*issued)(void*, const TensorRead&, std::chrono::nanoseconds) noexcept = nullptr;
 std::uint64_t (*cpu_clock)() noexcept = nullptr;
 // The read owns the draw indices until its joined workers return. A chunk is
 // identified by that draw and its offset in the whole padded extent.
 enum class Edge : std::uint8_t { Queued, Submitted, Partial, Retry, SubmissionFailed, Unsubmitted, Unresolved, Unmatched, Original, Cancelled, Visible, Verified, Published };
 struct Stamp {
  Edge edge{};
  std::chrono::steady_clock::time_point at{};
  unsigned draw{}, offset{}, bytes{};
  int result{};
  std::uint64_t sha_gpu_ns{};  // charged once to the first draw of a shared batch
  unsigned shard{};
  std::uint64_t file_offset{}, user_data{};
  bool cancellation{};
 };
 void (*timing)(void*, Stamp) noexcept = nullptr;
 // Failure-only inspection after the original I/O and verification stream
 // settle. The CUDA address is borrowed only for this callback; it grants no
 // publication authority and must not be retained or written.
 void (*invalid)(void*, unsigned shard, const frameworks::gpu::DmaGrant&, const void* address, std::uint32_t status) noexcept = nullptr;
 // Observational only. A short enter accepts the prefix in SQE order,
 // including when the cancellation targets are a sparse original mask.
 static void attempt(std::uint64_t& pending, int result, auto emit) noexcept {
  const bool progress = result > 0 && result <= std::popcount(pending);
  int accepted = progress ? result : 0;
  for (auto bits = pending; bits; bits &= bits - 1) {
   const auto id = static_cast<unsigned>(std::countr_zero(bits));
   if (accepted) {
    --accepted;
    pending &= pending - 1;
    emit(id, Edge::Submitted);
   } else
    emit(id, progress ? Edge::Partial : result == -EINTR ? Edge::Retry : Edge::SubmissionFailed);
  }
 }
 static void incomplete(std::uint64_t outstanding, std::uint64_t pending, auto emit) noexcept {
  for (auto bits = outstanding; bits; bits &= bits - 1) {
   const auto id = static_cast<unsigned>(std::countr_zero(bits));
   emit(id, pending & (1ULL << id) ? Edge::Unsubmitted : Edge::Unresolved);
  }
 }
};
struct DiskResources final {
 std::uint32_t registrations{}, status_allocations{}, streams{}, events{};
 std::uint64_t status_bytes{}, raw_host_bytes{};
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
 // Explicit integrity validation. Production trusts the immutable object and
 // qualified route, then publishes complete, device-visible transfers.
 bool verify_payload = false;
 // Immutable admission subset. Unselected members are never registered.
 std::uint64_t shards = UINT64_MAX;
 // Distributed planning may discover a usable subset before assigning draws.
 bool compatible_shards = false;
};
}  // namespace mmltk::backend::data
