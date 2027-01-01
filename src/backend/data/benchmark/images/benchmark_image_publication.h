#pragma once
#include "acquisition/detail/benchmark_archive.h"
#include "benchmark_image_input.h"
#include "benchmark_image_facts.h"
#include "pipeline/detail/benchmark_pipeline.h"
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "compile_resources.h"
#include "common/types/cancellation_observation.h"
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Copies forward archive members into bounded storage, delivering readiness on file completion and
/// settling accepted writes on the controller. Callers retain source identity, generation, repair
/// and eligibility decisions.
class BenchmarkImagePublication final {
  /// Shares input availability with payloads that can outlive the publishing controller.
  struct Buffers {
    /// Protects slot counts and disconnection of the readiness observer.
    std::mutex mutex;
    /// Counts unclaimed input slots available to the reader.
    std::size_t free = 0;
    /// Borrows the return notifier only while the publishing controller is alive.
    detail::CompileExecution::Readiness* readiness = nullptr;
  };

public:
  /// Retains writable member bytes and the grants needed to finish publication.
  struct Payload {
    /// Creates an unassigned input without a pool slot.
    Payload() = default;
    /// Releases all grants before returning the slot and notifying any live controller.
    ~Payload();
    /// Prevents copying responsibility for a single buffer return.
    Payload(const Payload&) = delete;
    /// Prevents replacement of a live pooled payload by assignment.
    Payload& operator=(const Payload&) = delete;
    /// Keeps the encoded input workspace charged through its last borrower.
    detail::CompileAllowance allowance;
    /// Borrows the allocated member range for archive reading and subsequent publication.
    std::span<std::uint8_t> encoded;

  private:
    friend class BenchmarkImagePublication;
    /// Keeps slot accounting alive independently of the publication owner.
    std::shared_ptr<Buffers> pool;
    /// Protects write descriptors reserved before taking input workspace.
    detail::CompileAllowance output;
    /// Retains the descriptor returned after a suspended decoder was restored and released.
    detail::CompileAllowance restored_output;
    /// Marks a decoder resumed from this input's protected continuation.
    bool restored_decoder = false;
    /// Owns the member buffer for synchronous operation without scheduler-backed memory.
    std::vector<std::uint8_t> standalone;
  };

  /// Shares one admitted payload across the controller and an accepted write.
  using Input = std::shared_ptr<Payload>;
  /// Receives a borrowed image fact and any write or readiness exception on controller settlement.
  using Settled = std::function<void(const CachedImageReady&, std::exception_ptr)>;
  /// Borrows the archive, directory descriptor and optional pipeline for two to eight scheduled
  /// writes or one standalone write at a time.
  BenchmarkImagePublication(std::filesystem::path,
                            mmltk::common::concurrency::CancellationObservation,
                            detail::StorageReservationPool*, detail::CompileAllowance,
                            BenchmarkCompilePipeline*, int directory, bool retain_encoded,
                            BenchmarkArchive&, const BenchmarkTraceSink&);
  /// Attempts to suspend the reader and drain writes before detaching notifications from surviving
  /// inputs.
  ~BenchmarkImagePublication();
  /// Keeps one controller responsible for all accepted file operations.
  BenchmarkImagePublication(const BenchmarkImagePublication&) = delete;
  /// Disables assignment of a controller with active reservations or callbacks.
  BenchmarkImagePublication& operator=(const BenchmarkImagePublication&) = delete;
  /// Reserves a publication slot and input for a member of one byte through 32 MiB, waiting for
  /// resources as needed.
  [[nodiscard]] Input acquire(std::size_t);
  /// Fills an admitted input from the current or supplied archive position and recovers write
  /// capacity after decoder restoration.
  void read(const Input&, const BenchmarkArchive::MemberPosition* = nullptr);
  /// Requires complete JPEG or PNG markers and a settlement callback, with the caller responsible
  /// for failures before acceptance. Capture source tickets before admission. Neither callback may
  /// borrow the archive cursor.
  void submit(std::uint64_t, Input, BenchmarkImageHeader, CachedImageReadySink, Settled);
  /// Settles completed writes on the calling controller without waiting for all outstanding work.
  void reap();
  /// Waits for all accepted publications and processes their controller callbacks.
  void finish();

private:
  /// Borrows the optional scheduler and persistent file service through publication.
  BenchmarkCompilePipeline* execution_;
  /// Borrows the open output directory used for relative cache writes.
  int directory_;
  /// Allows readiness to retain pooled encoded input when resource pressure permits.
  bool retain_encoded_;
  /// Accounts for cache file allocations under the supplied parent storage pool.
  detail::StorageReservationPool storage_;
  /// Observes cancellation during acquisition, replay and cache publication.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Retains the source lifecycle grant used for reader and writer admission.
  detail::CompileAllowance parent_;
  /// Borrows the controller-owned archive cursor for reads, suspension and exact replay.
  BenchmarkArchive& reader_;
  /// Receives optional resource-pressure and file-queue diagnostics.
  BenchmarkTraceSink trace_;
  /// Shares input slot availability with outstanding payloads.
  std::shared_ptr<Buffers> buffers_ = std::make_shared<Buffers>();
  /// Protects the admission wake generation while the controller prepares to wait.
  std::mutex resource_mutex_;
  /// Wakes the controller after a relevant resource change or interruption.
  std::condition_variable resource_changed_;
  /// Distinguishes a fresh admission wake from the state already inspected.
  std::uint64_t resource_generation_ = 0;
  /// Subscribes to scheduler resources, pressure and local changes for controller retries.
  std::unique_ptr<detail::CompileExecution::Readiness> readiness_;
  /// Signals returned input buffers and allows pressure to trigger reader suspension.
  std::unique_ptr<detail::CompileExecution::Readiness> buffer_readiness_;
  /// Bounds accepted writes and retains controller settlements until completion.
  BenchmarkCompletionWindow writes_;
};
}  // namespace mmltk::backend::data::benchmark_internal
