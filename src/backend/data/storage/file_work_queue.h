#pragma once
#include "compile_execution.h"
#include "compile_trace_selection.h"
#include <cstddef>
#include <cstdint>
#include <array>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace mmltk::common::concurrency {
class WorkerPool;
}

namespace mmltk::backend::data::detail {
/// Bounds borrowed file operations with prepared slots. Keep contexts, descriptors and output spans
/// alive until completion settles. Compile workers claim a class grant before dispatch and return
/// the CPU before running callbacks. Runtime dispatch uses the existing reader pool.
class FileWorkQueue final {
  struct Impl;

public:
  /// Describes a physical call and its optional completion notification.
  struct Operation {
    /// Borrowed argument supplied to the call and runtime readiness callback.
    void* context = nullptr;
    /// Invokes the physical operation when no capturing callable is supplied.
    void (*call)(void*) = nullptr;
    /// Receives the physical error or cancellation once for accepted work. A thrown error
    /// propagates if the call succeeded.
    std::function<void(std::exception_ptr)> completed{};
    /// Capturing alternative that takes precedence over the context call.
    std::function<void()> work{};
    /// Selects the compile producer and CPU grant class.
    CompileWorkClass service_class = CompileWorkClass::Output;
    /// Producer-reported transfer size used by selected trace events.
    std::uint64_t bytes = 0;
  };

  /// Queue snapshot with optional per-operation measurements and cumulative service totals.
  struct Observation {
    /// Slots queued or claimed before physical admission, grouped by class.
    std::array<std::size_t, static_cast<std::size_t>(CompileWorkClass::Count)> queued{};
    /// Physically admitted operations per service class.
    std::array<std::size_t, static_cast<std::size_t>(CompileWorkClass::Count)> running{};
    /// Retiring operations per service class.
    std::array<std::size_t, static_cast<std::size_t>(CompileWorkClass::Count)> completing{};
    /// Occupied slots including unsubmitted reservations.
    std::size_t records = 0;
    /// Total number of prepared slots.
    std::size_t capacity = 0;
    /// Configured number of compile dispatchers.
    std::size_t services = 0;
    /// Dispatchers occupied at snapshot time.
    std::size_t busy = 0;
    /// Cumulative count of traced submissions.
    std::uint64_t admitted = 0;
    /// Cumulative count of traced retirements.
    std::uint64_t completed = 0;
    /// Admission sequence for correlating events about one operation.
    std::uint64_t operation = 0;
    /// Reported transfer size for this operation.
    std::uint64_t bytes = 0;
    /// Wall time in nanoseconds spent in the physical call.
    std::uint64_t duration_ns = 0;
    /// Elapsed nanoseconds from admission to dispatch measurement or cancellation retirement.
    std::uint64_t queue_ns = 0;
    /// Thread CPU nanoseconds consumed by the measured physical call.
    std::uint64_t cpu_ns = 0;
    /// Measures completion callback time and capture release in nanoseconds, excluding runtime
    /// readiness delivery.
    std::uint64_t callback_ns = 0;
    /// Page faults serviced without storage reads during the call.
    std::uint64_t minor_faults = 0;
    /// Page faults requiring storage reads during the call.
    std::uint64_t major_faults = 0;
    /// Sum of measured transfer sizes for retired operations.
    std::uint64_t total_bytes = 0;
    /// Cumulative queue delay in nanoseconds.
    std::uint64_t total_queue_ns = 0;
    /// Total measured wall nanoseconds in physical calls.
    std::uint64_t total_physical_ns = 0;
    /// Cumulative measured CPU nanoseconds for physical work.
    std::uint64_t total_cpu_ns = 0;
    /// Total callback retirement time in nanoseconds.
    std::uint64_t total_callback_ns = 0;
    /// Accumulated minor faults across retired calls.
    std::uint64_t total_minor_faults = 0;
    /// Accumulated major faults across retired calls.
    std::uint64_t total_major_faults = 0;
    /// Indicates missing measurements in the current sample or accumulated totals.
    bool incomplete = false;
    /// Operation class, with the count sentinel used for queue-wide observations.
    CompileWorkClass work_class = CompileWorkClass::Count;
    /// Reports an error at the observed stage of the operation.
    bool failed = false;
  };

  /// Opt-in trace sink called outside admission locks on submitting or servicing threads.
  using Observer = CompileTraceSink<const Observation&>;

  /// Registers a runtime capacity callback whose lifetime extends through queue drain.
  struct RuntimeReadiness {
    /// Borrowed receiver passed before the retired operation's context.
    void* context = nullptr;
    /// May retry submission after capacity returns. Never wait on the retired completion here
    /// because settlement follows return. The second argument identifies the retired operation.
    /// Both its completion and join retain context custody until the callback returns.
    void (*available)(void*, void*) noexcept = nullptr;
  };

  /// Borrows compile execution and starts a positive dispatcher count within its worker budget.
  FileWorkQueue(CompileExecution&, std::size_t records, std::size_t services = 1, Observer = {});
  /// Borrows an existing runtime pool and prepares one task per record without opening compile
  /// classes.
  FileWorkQueue(mmltk::common::concurrency::WorkerPool&, std::size_t records,
                RuntimeReadiness = {nullptr, nullptr});
  /// Cancels pending work, waits for outstanding slots and notifications, then joins dispatchers.
  ~FileWorkQueue();
  /// Disallows copying a queue with outstanding worker registrations.
  FileWorkQueue(const FileWorkQueue&) = delete;
  /// Prevents overwriting a queue that owns active reservations.
  FileWorkQueue& operator=(const FileWorkQueue&) = delete;

  /// Holds one slot while a producer prepares captures. Release unused reservations before joining
  /// the queue. Successful submission transfers the operation to the queue, which delivers its
  /// callback exactly once before settlement, including on cancellation before execution.
  class Reservation final {
  public:
    /// Returns an unused slot without delivering callbacks.
    ~Reservation();
    /// Transfers the obligation to submit or return a reserved slot.
    Reservation(Reservation&&) noexcept;
    /// Returns the previous slot before taking another reservation.
    Reservation& operator=(Reservation&&) noexcept;
    /// Prevents multiple submissions against one slot.
    Reservation(const Reservation&) = delete;
    /// Forbids sharing return responsibility between reservations.
    Reservation& operator=(const Reservation&) = delete;
    /// Consumes a live reservation on successful admission. Rejects empty work or a changed service
    /// class.
    [[nodiscard]] CompileExecution::Completion submit(Operation);

  private:
    friend class FileWorkQueue;
    /// Binds a claimed slot to the shared queue state.
    Reservation(std::shared_ptr<Impl>, std::size_t);
    /// Returns any unconsumed slot and releases its owner.
    void release() noexcept;
    /// Keeps record storage alive until submission or release.
    std::shared_ptr<Impl> owner_;
    /// Position of the claimed slot in prepared storage.
    std::size_t index_ = 0;
  };

  /// Claims a slot or returns empty on saturation without retaining caller resources. Invalid
  /// classes, local stop and execution interruption throw.
  [[nodiscard]] std::optional<Reservation> try_reserve_record(
      CompileWorkClass = CompileWorkClass::Output);
  /// Returns completion on acceptance or empty on temporary saturation. Rejection throws. Only
  /// accepted work receives a callback.
  [[nodiscard]] std::optional<CompileExecution::Completion> try_submit(Operation);
  /// Checks capacity without reserving it. Compile callers capture admission generation first to
  /// avoid missing a wake. Capacity return and cancellation wake the execution owner.
  [[nodiscard]] bool has_capacity() const;
  /// Reports whether the producer needs to compute transfer size for tracing.
  [[nodiscard]] bool observes_operation_bytes() const noexcept;
  /// Waits for admission and returns a completion handle. Blocking submission from a compile lane
  /// throws.
  [[nodiscard]] CompileExecution::Completion submit(Operation);
  /// Waits for settlement, lending a compile callback's dispatcher to queued work while retaining
  /// its slot.
  void wait(const CompileExecution::Completion&);
  /// Waits until every slot has returned and runtime readiness callbacks have finished.
  void join();
  /// Closes admission and settles queued work. Calls already running keep their context until
  /// physical return.
  void cancel() noexcept;

private:
  /// Shared scheduler storage retained by workers and pending reservations.
  std::shared_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(FileWorkQueue::Observation)
}  // namespace mmltk::backend::data::detail
