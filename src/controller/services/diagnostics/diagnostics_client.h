#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include "common/io/scoped_fd.h"

namespace mmltk::controller::services {
/// One caller-supplied JSON object for the application trace.
struct DiagnosticRecord final {
  /// Borrow single-line JSON through submission, excluding its terminating newline.
  std::string_view json;
};
/// Immediate admission decision independent of eventual file delivery.
enum class DiagnosticSubmitResult : std::uint8_t {
  /// The queue copied the record for later output.
  Accepted,
  /// No enabled delivery state was available.
  Disabled,
  /// The requested space was unavailable under the current policy.
  Capacity,
  /// Encoded data exceeded the record or batch limit.
  RecordTooLarge,
  /// External input was empty, multiline or not a JSON object.
  InvalidJson,
  /// The writer can no longer accept new output.
  Closed,
  /// A nonwaiting submission could not acquire the queue lock.
  Contended,
};
/// Determines disposition of pending records when admission closes.
enum class DiagnosticsCloseMode : std::uint8_t {
  /// Attempt to write pending entries before closing output.
  Flush,
  /// Abandon remaining entries and count them as dropped.
  Discard
};
/// Choose where bounded JSONL delivery advances.
enum class DiagnosticsExecutionPolicy : std::uint8_t {
  /// An independent writer processes queued records and wakes capacity waiters.
  BackgroundWriter,
  /// The owner drives output during flush or close without a writer thread.
  CallerDriven
};
/// Final delivery disposition visible to shutdown observers.
enum class DiagnosticsTerminal : std::uint8_t {
  /// The writer has yet to settle output.
  Pending,
  /// Output closed without a reported delivery failure, including deliberate discard.
  Drained,
  /// A write or required-delivery obligation failed.
  Failed
};

/// Independent record and error totals sampled from the writer.
struct DiagnosticsCounters final {
  /// Entries admitted into regular or terminal storage.
  std::uint64_t accepted = 0U;
  /// Entries written with a trailing newline.
  std::uint64_t flushed = 0U;
  /// Entries counted as rejected or abandoned.
  std::uint64_t dropped = 0U;
  /// Writer I/O failures observed by the client.
  std::uint64_t write_failures = 0U;
};
class DiagnosticsProducer;

/// Application-owned bounded JSONL sink whose weak producers cannot prolong output after shutdown.
class DiagnosticsClient final {
public:
  /// Limit each encoded JSON object to 16 KiB before the newline.
  static constexpr std::size_t kRecordCapacity = 16U * 1024U;
  /// Hold up to 256 ordinary entries plus a separate final owner record.
  static constexpr std::size_t kQueueCapacity = 256U;
  /// Construct a disabled sink without opening output.
  DiagnosticsClient() noexcept = default;
  /// Truncate or create the trace file for background delivery, leaving the sink disabled on setup
  /// failure.
  explicit DiagnosticsClient(const std::filesystem::path& path) noexcept;
  /// Transfer descriptor ownership to a nonblocking background writer.
  explicit DiagnosticsClient(mmltk::common::io::ScopedFd descriptor) noexcept;
  /// Adopt a descriptor for the chosen execution policy, disabling on setup failure.
  DiagnosticsClient(mmltk::common::io::ScopedFd descriptor,
                    DiagnosticsExecutionPolicy policy) noexcept;
  /// Request discard unless a prior close already chose the shutdown mode.
  ~DiagnosticsClient() noexcept;
  /// Keep application shutdown authority unique.
  DiagnosticsClient(const DiagnosticsClient&) = delete;
  /// Disallow copying control of a live writer.
  DiagnosticsClient& operator=(const DiagnosticsClient&) = delete;
  /// Transfer writer ownership, leaving the source disabled.
  DiagnosticsClient(DiagnosticsClient&&) noexcept;
  /// Close the prior sink for discard before taking the incoming state.
  DiagnosticsClient& operator=(DiagnosticsClient&&) noexcept;
  /// Use the GUI trace path from MMLTK_GUI_TRACE_FILE or return a disabled client.
  [[nodiscard]] static DiagnosticsClient from_environment() noexcept;
  /// Check whether producers can currently submit observations.
  [[nodiscard]] bool enabled() const noexcept;
  /// Return a weak submission capability without transferring shutdown control.
  [[nodiscard]] DiagnosticsProducer producer() const noexcept;
  /// Read current record and failure counts, returning zeros without a writer.
  [[nodiscard]] DiagnosticsCounters counters() const noexcept;
  /// Borrow the terminal readiness descriptor or receive minus one if unavailable.
  [[nodiscard]] int terminal_fd() const noexcept;
  /// Observe final disposition, treating a disabled client without state as drained.
  [[nodiscard]] DiagnosticsTerminal terminal() const noexcept;
  /// Write pending entries directly or wait for a running background writer to drain or fail,
  /// returning immediately if background closure has begun.
  void flush() noexcept;
  /// End admission and request flush or discard without waiting for background closure, failing
  /// delivery if required operations remain outstanding.
  void close(DiagnosticsCloseMode mode = DiagnosticsCloseMode::Flush) noexcept;
  /// Block until output has reached its terminal disposition.
  void wait_closed() noexcept;

private:
  /// Borrow the initialized client’s queue lock for controlled contention tests.
  [[nodiscard]] std::mutex& queue_mutex_for_test() noexcept;
  /// Wait up to two seconds for a producer to block on capacity.
  [[nodiscard]] bool wait_for_capacity_waiter_for_test() noexcept;
  friend struct DiagnosticsClientTestAccess;
  /// Require nonblocking output and establish the selected writer and terminal notification
  /// resources.
  void initialize(mmltk::common::io::ScopedFd descriptor,
                  DiagnosticsExecutionPolicy policy) noexcept;
  struct State;
  /// Shared storage retained by admitted operations and the running writer.
  std::shared_ptr<State> state_;
  friend class DiagnosticsProducer;
};

/// Weak submission capability that becomes inactive when its client closes.
class DiagnosticsProducer final {
public:
  /// Temporarily retain queue state while encoding and admitting diagnostic data.
  class Operation final {
  public:
    /// Start detached from any diagnostic queue.
    Operation() noexcept = default;
    /// Settle any outstanding complete-delivery registration.
    ~Operation() noexcept;
    /// Share queue state and independently register an obligation only when copying an unsettled
    /// complete-delivery operation.
    Operation(const Operation& other) noexcept;
    /// Transfer state and its outstanding registration exactly once.
    Operation(Operation&& other) noexcept;
    /// Swap in the supplied operation and settle displaced ownership.
    Operation& operator=(Operation other) noexcept;
    /// Check retained state and current queue enablement.
    [[nodiscard]] bool enabled() const noexcept;
    /// Validate a single-line JSON object and wait for background capacity when necessary.
    [[nodiscard]] DiagnosticSubmitResult submit(DiagnosticRecord record) const noexcept;
    /// Validate the record and attempt admission without waiting for queue capacity or lock
    /// ownership.
    [[nodiscard]] DiagnosticSubmitResult try_submit(DiagnosticRecord record) const noexcept;

  private:
    /// Disable admission, discard pending records and mark required delivery failed unless the
    /// terminal result is already published.
    void fail_delivery() const noexcept;
    /// Require bounded nonempty text without carriage returns or line feeds.
    [[nodiscard]] static bool single_line(std::string_view json) noexcept;
    /// Commit admitted entries and signal the writer, sealing admission on the final record and
    /// failing delivery if other required operations remain.
    [[nodiscard]] DiagnosticSubmitResult commit_locked(std::size_t count,
                                                       bool terminal = false) const noexcept;
    /// Discharge this operation’s complete-delivery registration once under the queue lock.
    void settle_complete_locked() const noexcept;
    /// Apply validation and waiting policy before copying one record into the queue.
    [[nodiscard]] DiagnosticSubmitResult submit(DiagnosticRecord record, bool wait_for_capacity,
                                                bool validate = true) const noexcept;
    /// Use the reserved slot for a preencoded final fact without waiting for normal capacity.
    [[nodiscard]] DiagnosticSubmitResult submit_terminal_encoded(
        DiagnosticRecord record) const noexcept;
    /// Encode one indexed record into borrowed storage and report the byte count.
    using EncodedBatchWriter = bool (*)(void*, std::size_t, std::span<char>, std::size_t&) noexcept;
    /// Admit an entire bounded batch only if every record encodes successfully.
    [[nodiscard]] DiagnosticSubmitResult submit_encoded_batch(std::size_t count, void* context,
                                                              EncodedBatchWriter writer,
                                                              bool complete) const noexcept;

    /// Submit trusted output without reparsing, optionally waiting for capacity.
    [[nodiscard]] DiagnosticSubmitResult submit_encoded(DiagnosticRecord record,
                                                        bool complete) const noexcept {
      return submit(record, complete, false);
    }
    friend class RuntimeDiagnosticTarget;
    /// Retain queue state and register complete delivery only while enabled.
    explicit Operation(std::shared_ptr<DiagnosticsClient::State> state,
                       bool complete = false) noexcept;
    /// Shared queue reference valid throughout the operation.
    std::shared_ptr<DiagnosticsClient::State> state_;
    /// This operation still owes a complete-delivery settlement.
    mutable bool complete_active_ = false;
    friend class DiagnosticsProducer;
  };

  /// Create an inactive producer without a queue.
  DiagnosticsProducer() noexcept = default;
  /// Lock the weak reference for one submission operation.
  [[nodiscard]] Operation acquire() const noexcept;
  /// Check whether a newly acquired operation can submit.
  [[nodiscard]] bool enabled() const noexcept;

private:
  /// Retain queue state with completion accounting across encoding.
  [[nodiscard]] Operation acquire_complete() const noexcept;
  friend class RuntimeDiagnosticTarget;
  /// Check for a retained background writer state independently of whether its queue is still
  /// enabled.
  [[nodiscard]] bool supports_complete_delivery() const noexcept;
  friend class RuntimeDiagnostics;
  /// Borrow the application writer through weak ownership.
  explicit DiagnosticsProducer(std::weak_ptr<DiagnosticsClient::State> state) noexcept;
  /// Nonowning link to the application’s diagnostic queue.
  std::weak_ptr<DiagnosticsClient::State> state_;
  friend class DiagnosticsClient;
};
}  // namespace mmltk::controller::services
