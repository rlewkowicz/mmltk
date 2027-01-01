#pragma once
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include "backend/data/compiled/compiled_payload.h"

namespace mmltk::frameworks::gpu {
struct DmaGrant;
}

namespace mmltk::backend::data {
/// Distinguish a cancelled tensor read from storage and verification failures.
struct ReadCancelled final : std::runtime_error {
  /// Provide the standard cancellation detail for an interrupted read.
  ReadCancelled() : std::runtime_error("tensor read cancelled") {}
};

/// Request a particular payload from one stable dataset sample.
struct TensorDraw final {
  /// Identify the sample within the admitted split.
  std::uint64_t sample{};
  /// Choose pixels, numeric targets or shared semantics for this request.
  tensor::Payload payload{};
};

/// Summarize logical draws and physical work performed by a tensor read.
struct TensorRead final {
  /// Count accepted payload requests including repeated selections.
  std::uint32_t draws{};
  /// Count the returned slot fragments across all accepted draws.
  std::uint32_t fragments{};
  /// Count fragments served from previously retained complete extents.
  std::uint32_t cache_hits{};
  /// Count physical transfer operations issued by the controllers.
  std::uint32_t physical{};
  /// Count cancellation activity during physical submission.
  std::uint32_t cancellations{};
  /// Sum logical payload bytes for newly transferred extents.
  std::uint64_t useful{};
  /// Sum the corresponding transfer lengths including alignment padding.
  std::uint64_t padded{};
  /// Sum peak bytes in flight observed by the participating controllers.
  std::uint64_t peak_bytes{};
  /// Sum the controllers' individual peak outstanding request counts.
  std::uint32_t peak_depth{};
  /// Count new payloads that completed physical processing.
  std::uint32_t completed{};
  /// Count payloads that passed explicit integrity checking.
  std::uint32_t verified{};
  /// Track how many grouped integrity launches were issued.
  std::uint32_t verification_batches{};
  /// Count repeated extents coalesced within the read.
  std::uint32_t repeats{};
  /// Accumulate controller dispatch delay as a nanosecond duration.
  std::chrono::nanoseconds controller_wait{};
  /// Sum observed controller thread CPU time in nanoseconds.
  std::uint64_t controller_cpu_ns{};
};

/// Open one standalone measurement window. Admitted readers retain their counters through worker
/// retirement even after the window closes.
class CompiledTransferWindow final {
public:
  /// Accumulate thread-safe transfer quantities and admissions across participating readers.
  struct Counts {
    /// Count bytes entering through host-side copies.
    std::atomic<std::uint64_t> host{};
    /// Count padded bytes transferred from filesystem-backed tensors.
    std::atomic<std::uint64_t> file{};
    /// Count padded bytes transferred from dedicated raw regions.
    std::atomic<std::uint64_t> raw{};
    /// Accumulate actual storage operations across readers.
    std::atomic<std::uint64_t> physical{};
    /// Accumulate fragments satisfied by the retained cache.
    std::atomic<std::uint64_t> hits{};
    /// Count redundant payloads avoided by sharing selected extents.
    std::atomic<std::uint64_t> aliases{};
    /// Count readers admitted for host-to-device copies.
    std::atomic<std::uint64_t> h2d_readers{};
    /// Count readers admitted for mapped device writes through GDRCopy.
    std::atomic<std::uint64_t> gdr_readers{};
    /// Count direct readers of file-backed tensors.
    std::atomic<std::uint64_t> file_readers{};
    /// Count direct readers of raw tensor regions.
    std::atomic<std::uint64_t> raw_readers{};
    /// Count readers carrying a nonempty compatibility explanation.
    std::atomic<std::uint64_t> compatibility{};
  };

  /// Install a new process-wide measurement target or reject an overlapping window.
  CompiledTransferWindow();
  /// End registration for new readers while existing readers keep their own references.
  ~CompiledTransferWindow();
  /// Keep withdrawal of the active window under a single owner.
  CompiledTransferWindow(const CompiledTransferWindow&) = delete;
  /// Prevent replacing the counters associated with a live window.
  CompiledTransferWindow& operator=(const CompiledTransferWindow&) = delete;

  /// Borrow this window's atomic totals while its owner remains alive.
  [[nodiscard]] const Counts& counts() const noexcept { return *counts_; }

private:
  friend class CompiledSourceReader;
  /// Publish the current optional counter owner to newly admitted readers.
  static std::atomic<std::shared_ptr<Counts>> active_;
  /// Keep measurement storage shared with participating readers.
  std::shared_ptr<Counts> counts_;
};

/// Provide optional nonthrowing observations of disk submission, settlement and visibility.
struct DiskTransferObservation final {
  /// Distinguish submission notifications from physical retirement notifications.
  enum class Phase : std::uint8_t {
    /// Report work accepted for processing by the storage path.
    Submitted,
    /// Report that submitted work has reached settlement.
    Settled
  };
  /// Borrow caller state until all callbacks and issuing workers have returned.
  void* context{};
  /// Report original and cancellation counts for the specified phase.
  void (*report)(void*, Phase, unsigned originals, unsigned cancellations) noexcept = nullptr;
  /// Observe a completed physical grant while its storage is still held.
  void (*completed)(void*, const frameworks::gpu::DmaGrant&) noexcept = nullptr;
  /// Report the controller, preferred and actual devices, rank, shard, sample and newly issued
  /// padded bytes.
  void (*assignment)(void*, unsigned controller, unsigned preferred_device, unsigned rank,
                     unsigned shard, int device, std::uint64_t sample,
                     std::uint32_t issued) noexcept = nullptr;
  /// Report a read summary and the associated nanosecond duration.
  void (*issued)(void*, const TensorRead&, std::chrono::nanoseconds) noexcept = nullptr;
  /// Supply an optional thread CPU clock for controller observations.
  std::uint64_t (*cpu_clock)() noexcept = nullptr;
  // The read owns the draw indices until its joined workers return. A chunk is
  // identified by that draw and its offset in the whole padded extent.
  /// Classify a timestamp within submission, completion and publication of a read.
  enum class Edge : std::uint8_t {
    /// Mark an operation ready for physical submission.
    Queued,
    /// Mark an operation accepted by the underlying submission mechanism.
    Submitted,
    /// Mark work left over after a short successful submission.
    Partial,
    /// Mark work eligible for retry following interruption.
    Retry,
    /// Identify an operation whose submission attempt failed.
    SubmissionFailed,
    /// Distinguish a request that never entered the kernel.
    Unsubmitted,
    /// Identify submitted work with no confirmed completion.
    Unresolved,
    /// Flag a completion that cannot be correlated with the outstanding requests.
    Unmatched,
    /// Record the original request's completion result.
    Original,
    /// Record a cancellation request's completion result.
    Cancelled,
    /// Mark transferred data visible to the GPU consumer.
    Visible,
    /// Record an explicit integrity result for the selected extent.
    Verified,
    /// Mark an immutable source available to its readers.
    Published
  };

  /// Correlate a transfer event with a logical draw and byte range while its issuing read remains
  /// alive.
  struct Stamp {
    /// Identify the transition recorded by this observation.
    Edge edge{};
    /// Timestamp the observation using a monotonic clock.
    std::chrono::steady_clock::time_point at{};
    /// Index the draw within the current read until its workers join.
    unsigned draw{};
    /// Locate the chunk relative to the complete padded payload in bytes.
    unsigned offset{};
    /// Record the observed chunk length in bytes.
    unsigned bytes{};
    /// Preserve the operation's reported completion or submission status.
    int result{};
    /// Attribute a shared batch's GPU verification time in nanoseconds to its first draw only.
    std::uint64_t sha_gpu_ns{};
    /// Identify the physical member serving the observed request.
    unsigned shard{};
    /// Locate the transfer in bytes within its storage source.
    std::uint64_t file_offset{};
    /// Correlate an asynchronous completion with its submission record.
    std::uint64_t user_data{};
    /// Distinguish a cancellation request from the corresponding original request.
    bool cancellation{};
  };

  /// Deliver a timestamp and its transfer identity to the observer.
  void (*timing)(void*, Stamp) noexcept = nullptr;
  /// Inspect a failed read only after I/O and verification settle. Borrow the CUDA address
  /// read-only during this call with no authority to publish it.
  void (*invalid)(void*, unsigned shard, const frameworks::gpu::DmaGrant&, const void* address,
                  std::uint32_t status) noexcept = nullptr;

  /// Remove accepted submissions from the pending mask and classify each original bit, including
  /// sparse cancellation sets.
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
        emit(id, progress           ? Edge::Partial
                 : result == -EINTR ? Edge::Retry
                                    : Edge::SubmissionFailed);
    }
  }

  /// Classify outstanding entries as never submitted or still awaiting confirmed settlement.
  static void incomplete(std::uint64_t outstanding, std::uint64_t pending, auto emit) noexcept {
    for (auto bits = outstanding; bits; bits &= bits - 1) {
      const auto id = static_cast<unsigned>(std::countr_zero(bits));
      emit(id, pending & (1ULL << id) ? Edge::Unsubmitted : Edge::Unresolved);
    }
  }
};

/// Report the persistent resources allocated to a disk reader.
struct DiskResources final {
  /// Count admitted storage registrations.
  std::uint32_t registrations{};
  /// Count owned verification status buffers.
  std::uint32_t status_allocations{};
  /// Count CUDA streams retained for reader work.
  std::uint32_t streams{};
  /// Count synchronization or timing events retained by the reader.
  std::uint32_t events{};
  /// Report the memory footprint of verification status storage in bytes.
  std::uint64_t status_bytes{};
  /// Measure host scratch capacity used for raw source processing in bytes.
  std::uint64_t raw_host_bytes{};
  /// Count allocations backing the raw host scratch range.
  std::uint32_t raw_host_allocations{};
  /// Compare resource counts and byte capacities for consistency.
  bool operator==(const DiskResources&) const = default;
};

/// Configure bounded disk work, observation and optional payload validation.
struct DiskQueue final {
  /// Limit each issuing queue to between one and 32 concurrent requests, defaulting to 16.
  std::uint32_t depth = 16;
  /// Choose a power-of-two chunk size from 64 KiB through 4 MiB compatible with member alignment,
  /// defaulting to 1 MiB.
  std::uint32_t chunk = 1U << 20;
  /// Permit reuse of retained immutable sample extents.
  bool cache = true;
  /// Provide callbacks borrowed for the lifetime of reader operations.
  DiskTransferObservation observation{};
  /// Associate controller assignments with this distributed participant.
  unsigned rank{};
  /// Attach dedicated measurements independently of the standalone observation window.
  std::shared_ptr<CompiledTransferWindow::Counts> counters{};
  /// Enable per-read integrity checks before publication. Ordinary transfers require completion and
  /// device visibility.
  bool verify_payload = false;
  /// Select the immutable subset of members to register using a shard bit mask.
  std::uint64_t shards = UINT64_MAX;
  /// Allow planning to discover a compatible subset before distributing draws.
  bool compatible_shards = false;
};
}  // namespace mmltk::backend::data
