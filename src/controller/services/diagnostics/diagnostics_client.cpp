#include "diagnostics_client.h"
#include "common/io/event_fd.h"
#include "common/io/poll.h"
#include "pch_linux.h"
#include "pch_std.h"
#include "common/io/noexcept_io.h"

namespace mmltk::controller::services {
/// Shared writer state retained until output settles and a terminal result becomes visible.
struct DiagnosticsClient::State final {
  /// Owned copy of one bounded JSON object awaiting its newline.
  struct Record final {
    /// Fixed storage for encoded bytes excluding the line terminator.
    std::array<char, kRecordCapacity> bytes{};
    /// Valid byte count in the record buffer.
    std::size_t size = 0U;

    /// Copy a previously size-checked record into its queue slot.
    void assign(const DiagnosticRecord record) noexcept {
      size = record.json.size();
      std::memcpy(bytes.data(), record.json.data(), size);
    }
  };

  /// Adopt the output handle and choose who drives writes.
  explicit State(mmltk::common::io::ScopedFd adopted,
                 DiagnosticsExecutionPolicy next_policy) noexcept;
  /// Check capacity under lock, waiting only when requested with a background writer and rejecting
  /// permanently once sealed.
  [[nodiscard]] DiagnosticSubmitResult admit_locked(std::unique_lock<std::mutex>& lock,
                                                    std::size_t count, bool wait) noexcept;

  /// Count and reject submissions exceeding the per-record byte limit.
  [[nodiscard]] bool record_too_large(const DiagnosticRecord record) noexcept {
    if (record.json.size() <= kRecordCapacity)
      return false;
    dropped.fetch_add(1U, std::memory_order_relaxed);
    return true;
  }

  /// Notify the background writer while holding queue synchronization.
  void signal_locked() noexcept;
  /// Count all pending entries as dropped and clear both queues.
  void discard_locked() noexcept;

  /// Borrow the oldest regular entry before considering the reserved final record.
  [[nodiscard]] const Record* pending_locked() const noexcept {
    if (size != 0U)
      return &records[head];
    return terminal_pending ? &terminal_record : nullptr;
  }

  /// Count a successful write and notify producers that capacity is available.
  void retire_locked(const Record& record) noexcept {
    if (&record == &terminal_record)
      terminal_pending = false;
    else {
      head = (head + 1U) % kQueueCapacity;
      --size;
    }
    flushed.fetch_add(1U, std::memory_order_relaxed);
    drained.notify_all();
  }

  /// Write queued objects and newlines synchronously until empty or failed.
  void flush_locked() noexcept;
  /// Count a write error and terminate delivery.
  void fail_writer_locked() noexcept;
  /// Settle mutable I/O before exposing one immutable result and signaling observers.
  void publish_terminal_locked() noexcept;
  /// Wait for control notifications and optionally output writability.
  [[nodiscard]] bool wait_for_writer_event(bool output_pending) noexcept;
  /// Drive nonblocking output on the self-retained writer, retaining a partly written record in its
  /// slot until settled.
  void run() noexcept;
  /// Honor the first close mode, marking delivery failed if any complete-delivery operations remain
  /// outstanding.
  void close(DiagnosticsCloseMode mode) noexcept;
  /// Owned nonblocking destination for newline-delimited JSON.
  mmltk::common::io::ScopedFd descriptor;
  /// Counter signaling work or a shutdown request.
  mmltk::common::io::ScopedFd wake;
  /// Readable event notifying observers after output closure.
  mmltk::common::io::ScopedFd terminal_wake;
  /// Immutable choice between background and caller-driven execution.
  const DiagnosticsExecutionPolicy policy;
  /// Bounded circular storage for ordinary JSON objects.
  std::array<Record, kQueueCapacity> records{};
  /// Dedicated slot for the final owner observation.
  Record terminal_record{};
  /// Serializes queue mutation, admission and shutdown.
  std::mutex mutex;
  /// Condition shared by capacity, flush and closure waiters.
  std::condition_variable drained;
  /// Index of the next ordinary entry to write.
  std::size_t head = 0U;
  /// Number of queued ordinary records.
  std::size_t size = 0U;
  /// Count of producers currently waiting for space.
  std::size_t capacity_waiters = 0U;
  /// Outstanding required operations that must settle before closure or another operation’s
  /// terminal submission.
  std::size_t complete_operations = 0U;
  /// The reserved final record still needs writing.
  bool terminal_pending = false;
  /// No further records may enter after close was requested.
  bool closing = false;
  /// Pending output should be abandoned at shutdown.
  bool discard = false;
  /// Delivery failed before the terminal decision.
  bool failed = false;
  /// Immutable disposition once output resources have settled.
  std::atomic<DiagnosticsTerminal> terminal{DiagnosticsTerminal::Pending};
  /// Fast admission check for producers before collecting facts.
  std::atomic<bool> enabled{true};
  /// Number of records admitted including the final observation.
  std::atomic<std::uint64_t> accepted{0U};
  /// Number of records written with their line endings.
  std::atomic<std::uint64_t> flushed{0U};
  /// Rejected or discarded records accounted by the queue.
  std::atomic<std::uint64_t> dropped{0U};
  /// Count of output errors terminating delivery.
  std::atomic<std::uint64_t> write_failures{0U};
};

namespace {
/// Require object delimiters and valid JSON syntax without propagating parse failure.
[[nodiscard]] bool valid_json_object(const std::string_view json) noexcept {
  const std::size_t first = json.find_first_not_of(" \t");
  const std::size_t last = json.find_last_not_of(" \t");
  if (first == std::string_view::npos || json[first] != '{' || json[last] != '}')
    return false;
  try {
    return nlohmann::json::accept(json);
  } catch (...) {
    return false;
  }
}

/// Create or truncate the trace destination for nonblocking output, returning empty on failure.
[[nodiscard]] mmltk::common::io::ScopedFd open_diagnostics_file(
    const std::filesystem::path& path) noexcept {
  if (path.empty())
    return {};
  return mmltk::common::io::ScopedFd{
    ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NONBLOCK, 0600)};
}

/// Ensure the adopted descriptor uses nonblocking writes under either execution policy.
[[nodiscard]] bool make_nonblocking(const int descriptor) noexcept {
  int flags = -1;
  do {
    flags = ::fcntl(descriptor, F_GETFL);
  } while (flags < 0 && errno == EINTR);
  if (flags < 0)
    return false;
  int result = -1;
  do {
    result = ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}
}  // namespace

DiagnosticsClient::State::State(mmltk::common::io::ScopedFd adopted,
                                const DiagnosticsExecutionPolicy next_policy) noexcept
    : descriptor(std::move(adopted)), policy(next_policy) {
}

DiagnosticSubmitResult DiagnosticsClient::State::admit_locked(std::unique_lock<std::mutex>& lock,
                                                              const std::size_t count,
                                                              const bool wait) noexcept {
  // Retiring the terminal record releases its storage, never admission.
  const auto closed = [&] {
    return !enabled.load(std::memory_order_relaxed) || closing || failed || descriptor.get() < 0;
  };
  if (closed())
    return DiagnosticSubmitResult::Closed;
  if (count > kQueueCapacity - size) {
    if (!wait || policy == DiagnosticsExecutionPolicy::CallerDriven) {
      dropped.fetch_add(count, std::memory_order_relaxed);
      return DiagnosticSubmitResult::Capacity;
    }
    ++capacity_waiters;
    drained.notify_all();
    drained.wait(lock, [&] { return closed() || count <= kQueueCapacity - size; });
    --capacity_waiters;
    if (closed())
      return DiagnosticSubmitResult::Closed;
  }
  return DiagnosticSubmitResult::Accepted;
}

void DiagnosticsClient::State::signal_locked() noexcept {
  const std::uint64_t one = 1U;
  while (::write(wake.get(), &one, sizeof(one)) < 0) {
    if (errno == EINTR)
      continue;
    return;
  }
}

void DiagnosticsClient::State::discard_locked() noexcept {
  dropped.fetch_add(size + static_cast<std::size_t>(terminal_pending), std::memory_order_relaxed);
  head = 0U;
  size = 0U;
  terminal_pending = false;
}

void DiagnosticsClient::State::flush_locked() noexcept {
  while (const Record* record = pending_locked()) {
    if (!mmltk::common::io::try_write_all_noexcept(descriptor.get(),
                                                   {record->bytes.data(), record->size}) ||
        !mmltk::common::io::try_write_all_noexcept(descriptor.get(), "\n")) {
      fail_writer_locked();
      return;
    }
    retire_locked(*record);
  }
}

void DiagnosticsClient::State::fail_writer_locked() noexcept {
  write_failures.fetch_add(1U, std::memory_order_relaxed);
  failed = true;
  publish_terminal_locked();
}

void DiagnosticsClient::State::publish_terminal_locked() noexcept {
  if (terminal.load(std::memory_order_relaxed) != DiagnosticsTerminal::Pending)
    return;
  // This owns the final transition.  All mutable I/O state settles before
  // the immutable terminal fact is visible; writer execution only releases
  // its self-retained State after this point.
  enabled.store(false, std::memory_order_release);
  discard_locked();
  descriptor.reset();
  terminal.store(failed ? DiagnosticsTerminal::Failed : DiagnosticsTerminal::Drained,
                 std::memory_order_release);
  drained.notify_all();
  const std::uint64_t one = 1U;
  while (::write(terminal_wake.get(), &one, sizeof(one)) < 0) {
    if (errno == EINTR)
      continue;
    break;
  }
}

bool DiagnosticsClient::State::wait_for_writer_event(const bool output_pending) noexcept {
  std::array<pollfd, 2U> events{{
    {.fd = wake.get(), .events = POLLIN, .revents = 0},
    {.fd = output_pending ? descriptor.get() : -1, .events = POLLOUT, .revents = 0},
  }};
  const nfds_t event_count = output_pending ? nfds_t{2U} : nfds_t{1U};
  const int ready = mmltk::common::io::poll_descriptors({events.data(), event_count});
  if (ready < 0 || (events[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
    return false;
  if ((events[0].revents & POLLIN) == 0)
    return true;
  const auto consumed = mmltk::common::io::read_counter_fd(wake.get());
  return consumed.bytes == static_cast<ssize_t>(sizeof(consumed.count)) ||
         (consumed.bytes < 0 && consumed.error == EAGAIN);
}

void DiagnosticsClient::State::run() noexcept {
  const auto writer_failed = [this] {
    std::lock_guard lock(mutex);
    fail_writer_locked();
  };
  sigset_t blocked_signals{};
  if (::sigemptyset(&blocked_signals) != 0 || ::sigaddset(&blocked_signals, SIGPIPE) != 0 ||
      ::pthread_sigmask(SIG_BLOCK, &blocked_signals, nullptr) != 0) {
    writer_failed();
    return;
  }
  std::size_t output_offset = 0U;
  for (;;) {
    const Record* active = nullptr;
    {
      std::lock_guard lock(mutex);
      if (discard) {
        publish_terminal_locked();
        return;
      }
      // Only this writer retires records. A partial write keeps its slot across waits.
      active = pending_locked();
      if (!active && (closing || failed)) {
        publish_terminal_locked();
        return;
      }
    }
    if (active == nullptr) {
      if (wait_for_writer_event(false))
        continue;
      writer_failed();
      return;
    }
    const bool writing_record = output_offset < active->size;
    const char* const bytes = writing_record ? active->bytes.data() + output_offset : "\n";
    const std::size_t remaining = writing_record ? active->size - output_offset : 1U;
    ssize_t written = -1;
    do {
      written = ::write(descriptor.get(), bytes, remaining);
    } while (written < 0 && errno == EINTR);
    if (written > 0) {
      output_offset += static_cast<std::size_t>(written);
      if (output_offset != active->size + 1U)
        continue;
      std::lock_guard lock(mutex);
      retire_locked(*active);
      output_offset = 0U;
      if (discard || (closing && !pending_locked())) {
        publish_terminal_locked();
        return;
      }
      continue;
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      {
        std::lock_guard lock(mutex);
        if (discard)
          continue;
        if (closing) {
          fail_writer_locked();
          return;
        }
      }
      if (wait_for_writer_event(true))
        continue;
    }
    writer_failed();
    return;
  }
}

void DiagnosticsClient::State::close(const DiagnosticsCloseMode mode) noexcept {
  {
    std::lock_guard lock(mutex);
    if (!closing) {
      closing = true;
      failed = failed || complete_operations != 0U;
      discard = mode == DiagnosticsCloseMode::Discard;
      enabled.store(false, std::memory_order_release);
    }
    if (policy == DiagnosticsExecutionPolicy::CallerDriven) {
      if (!discard)
        flush_locked();
      publish_terminal_locked();
      return;
    }
    drained.notify_all();
    signal_locked();
  }
}

DiagnosticsClient::DiagnosticsClient(const std::filesystem::path& path) noexcept {
  initialize(open_diagnostics_file(path), DiagnosticsExecutionPolicy::BackgroundWriter);
}

DiagnosticsClient::DiagnosticsClient(mmltk::common::io::ScopedFd descriptor) noexcept {
  initialize(std::move(descriptor), DiagnosticsExecutionPolicy::BackgroundWriter);
}

DiagnosticsClient::DiagnosticsClient(mmltk::common::io::ScopedFd descriptor,
                                     const DiagnosticsExecutionPolicy policy) noexcept {
  initialize(std::move(descriptor), policy);
}

void DiagnosticsClient::initialize(mmltk::common::io::ScopedFd descriptor,
                                   const DiagnosticsExecutionPolicy policy) noexcept {
  if (descriptor.get() < 0)
    return;
  // Every descriptor admitted by this sink has the same nonblocking I/O
  // contract. CallerDriven uses the synchronous owner path, so retaining a
  // blocking descriptor would violate the same teardown guarantee.
  if (!make_nonblocking(descriptor.get()))
    return;
  try {
    state_ = std::make_shared<State>(std::move(descriptor), policy);
  } catch (...) {
    return;
  }
  const auto create_wake = [&](mmltk::common::io::ScopedFd& wake_descriptor) {
    const int wake = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake < 0) {
      state_.reset();
      return false;
    }
    wake_descriptor.reset(wake);
    return true;
  };
  if (!create_wake(state_->terminal_wake))
    return;
  if (policy == DiagnosticsExecutionPolicy::BackgroundWriter) {
    if (!create_wake(state_->wake))
      return;
    try {
      // The execution's capture is its sole lifetime owner after the
      // client releases its handle.  Detaching at creation makes every
      // client teardown path nonblocking and prevents std::thread's
      // joinable-destructor termination contract.
      std::thread([state = state_]() noexcept { state->run(); }).detach();
    } catch (...) {
      std::lock_guard lock(state_->mutex);
      state_->failed = true;
      state_->publish_terminal_locked();
    }
  }
}

DiagnosticsClient::~DiagnosticsClient() noexcept {
  close(DiagnosticsCloseMode::Discard);
}

DiagnosticsClient::DiagnosticsClient(DiagnosticsClient&& other) noexcept
    : state_(std::move(other.state_)) {
}

DiagnosticsClient& DiagnosticsClient::operator=(DiagnosticsClient&& other) noexcept {
  if (this == &other)
    return *this;
  close(DiagnosticsCloseMode::Discard);
  state_ = std::move(other.state_);
  return *this;
}

DiagnosticsClient DiagnosticsClient::from_environment() noexcept {
  const char* const path = std::getenv("MMLTK_GUI_TRACE_FILE");
  return path != nullptr && *path != '\0' ? DiagnosticsClient{std::filesystem::path{path}}
                                          : DiagnosticsClient{};
}

bool DiagnosticsClient::enabled() const noexcept {
  return state_ != nullptr && state_->enabled.load(std::memory_order_acquire);
}

DiagnosticsProducer DiagnosticsClient::producer() const noexcept {
  return DiagnosticsProducer{state_};
}

DiagnosticsCounters DiagnosticsClient::counters() const noexcept {
  if (state_ == nullptr)
    return {};
  return {.accepted = state_->accepted.load(),
          .flushed = state_->flushed.load(),
          .dropped = state_->dropped.load(),
          .write_failures = state_->write_failures.load()};
}

int DiagnosticsClient::terminal_fd() const noexcept {
  return state_ == nullptr ? -1 : state_->terminal_wake.get();
}

DiagnosticsTerminal DiagnosticsClient::terminal() const noexcept {
  return state_ == nullptr ? DiagnosticsTerminal::Drained
                           : state_->terminal.load(std::memory_order_acquire);
}

void DiagnosticsClient::flush() noexcept {
  if (state_ == nullptr)
    return;
  if (state_->policy == DiagnosticsExecutionPolicy::CallerDriven) {
    std::lock_guard lock(state_->mutex);
    state_->flush_locked();
    return;
  }
  std::unique_lock lock(state_->mutex);
  if (state_->closing || state_->failed || !state_->pending_locked())
    return;
  state_->signal_locked();
  state_->drained.wait(lock, [&] { return !state_->pending_locked() || state_->failed; });
}

void DiagnosticsClient::close(const DiagnosticsCloseMode mode) noexcept {
  if (state_ != nullptr)
    state_->close(mode);
}

void DiagnosticsClient::wait_closed() noexcept {
  if (state_ == nullptr)
    return;
  std::unique_lock lock{state_->mutex};
  state_->drained.wait(lock, [this] {
    return state_->terminal.load(std::memory_order_acquire) != DiagnosticsTerminal::Pending;
  });
}

DiagnosticsProducer::Operation DiagnosticsProducer::acquire() const noexcept {
  return Operation{state_.lock()};
}

DiagnosticsProducer::Operation DiagnosticsProducer::acquire_complete() const noexcept {
  return Operation{state_.lock(), true};
}

bool DiagnosticsProducer::enabled() const noexcept {
  return acquire().enabled();
}

bool DiagnosticsProducer::supports_complete_delivery() const noexcept {
  const auto state = state_.lock();
  return state && state->policy == DiagnosticsExecutionPolicy::BackgroundWriter;
}

DiagnosticsProducer::DiagnosticsProducer(std::weak_ptr<DiagnosticsClient::State> state) noexcept
    : state_(std::move(state)) {
}

DiagnosticsProducer::Operation::Operation(std::shared_ptr<DiagnosticsClient::State> state,
                                          const bool complete) noexcept
    : state_(std::move(state)) {
  if (!state_ || !complete)
    return;
  std::lock_guard lock(state_->mutex);
  if (state_->enabled.load(std::memory_order_acquire)) {
    ++state_->complete_operations;
    complete_active_ = true;
  }
}

DiagnosticsProducer::Operation::~Operation() noexcept {
  if (!complete_active_)
    return;
  std::lock_guard lock(state_->mutex);
  settle_complete_locked();
}

DiagnosticsProducer::Operation::Operation(const Operation& other) noexcept : state_(other.state_) {
  if (!other.complete_active_)
    return;
  std::lock_guard lock(state_->mutex);
  ++state_->complete_operations;
  complete_active_ = true;
}

DiagnosticsProducer::Operation::Operation(Operation&& other) noexcept
    : state_(std::move(other.state_)),
      complete_active_(std::exchange(other.complete_active_, false)) {
}

DiagnosticsProducer::Operation& DiagnosticsProducer::Operation::operator=(
    Operation other) noexcept {
  state_.swap(other.state_);
  std::swap(complete_active_, other.complete_active_);
  return *this;
}

bool DiagnosticsProducer::Operation::single_line(const std::string_view json) noexcept {
  return !json.empty() && json.size() <= DiagnosticsClient::kRecordCapacity &&
         json.find_first_of("\r\n") == std::string_view::npos;
}

DiagnosticSubmitResult DiagnosticsProducer::Operation::commit_locked(
    const std::size_t count, const bool terminal) const noexcept {
  if (!terminal)
    state_->size += count;
  state_->accepted.fetch_add(count, std::memory_order_relaxed);
  if (terminal) {
    state_->terminal_pending = true;
    state_->failed =
        state_->failed || state_->complete_operations > static_cast<std::size_t>(complete_active_);
    state_->enabled.store(false, std::memory_order_release);
    state_->drained.notify_all();
  }
  settle_complete_locked();
  if (state_->policy == DiagnosticsExecutionPolicy::BackgroundWriter)
    state_->signal_locked();
  return DiagnosticSubmitResult::Accepted;
}

void DiagnosticsProducer::Operation::settle_complete_locked() const noexcept {
  if (complete_active_) {
    --state_->complete_operations;
    complete_active_ = false;
  }
}

bool DiagnosticsProducer::Operation::enabled() const noexcept {
  return state_ != nullptr && state_->enabled.load(std::memory_order_acquire);
}

void DiagnosticsProducer::Operation::fail_delivery() const noexcept {
  if (!state_)
    return;
  std::lock_guard lock(state_->mutex);
  if (state_->terminal.load(std::memory_order_acquire) != DiagnosticsTerminal::Pending)
    return;
  state_->failed = true;
  state_->discard = true;
  state_->enabled.store(false, std::memory_order_release);
  state_->drained.notify_all();
  if (state_->policy == DiagnosticsExecutionPolicy::BackgroundWriter)
    state_->signal_locked();
  else
    state_->publish_terminal_locked();
}

DiagnosticSubmitResult DiagnosticsProducer::Operation::submit(
    const DiagnosticRecord record) const noexcept {
  return submit(record, true);
}

DiagnosticSubmitResult DiagnosticsProducer::Operation::try_submit(
    const DiagnosticRecord record) const noexcept {
  return submit(record, false);
}

std::mutex& DiagnosticsClient::queue_mutex_for_test() noexcept {
  return state_->mutex;
}

bool DiagnosticsClient::wait_for_capacity_waiter_for_test() noexcept {
  std::unique_lock lock(state_->mutex);
  return state_->drained.wait_for(lock, std::chrono::seconds{2},
                                  [&] { return state_->capacity_waiters != 0U; });
}

DiagnosticSubmitResult DiagnosticsProducer::Operation::submit(const DiagnosticRecord record,
                                                              const bool wait_for_capacity,
                                                              const bool validate) const noexcept {
  // RuntimeDiagnosticTarget checks enabled before encoding. Recheck before
  // external parsing or a blocking lock. Try-submit checks under the lock.
  if (!state_ ||
      ((validate || wait_for_capacity) && !state_->enabled.load(std::memory_order_acquire)))
    return DiagnosticSubmitResult::Disabled;
  if (wait_for_capacity && !validate && state_->policy == DiagnosticsExecutionPolicy::CallerDriven)
    return DiagnosticSubmitResult::Capacity;
  if (state_->record_too_large(record))
    return DiagnosticSubmitResult::RecordTooLarge;
  if (validate && (!single_line(record.json) || !valid_json_object(record.json))) {
    state_->dropped.fetch_add(1U, std::memory_order_relaxed);
    return DiagnosticSubmitResult::InvalidJson;
  }
  std::unique_lock lock(state_->mutex, std::defer_lock);
  if (wait_for_capacity) {
    lock.lock();
  } else if (!lock.try_lock()) {
    if (!enabled())
      return DiagnosticSubmitResult::Disabled;
    state_->dropped.fetch_add(1U, std::memory_order_relaxed);
    return DiagnosticSubmitResult::Contended;
  }
  const auto admission = state_->admit_locked(lock, 1U, wait_for_capacity);
  if (admission != DiagnosticSubmitResult::Accepted)
    return admission;
  auto& target = state_->records[(state_->head + state_->size) % DiagnosticsClient::kQueueCapacity];
  target.assign(record);
  return commit_locked(1U);
}

DiagnosticSubmitResult DiagnosticsProducer::Operation::submit_terminal_encoded(
    const DiagnosticRecord record) const noexcept {
  if (state_ == nullptr || !state_->enabled.load(std::memory_order_acquire))
    return DiagnosticSubmitResult::Disabled;
  if (state_->record_too_large(record))
    return DiagnosticSubmitResult::RecordTooLarge;
  std::lock_guard lock(state_->mutex);
  if (state_->closing || state_->failed || state_->descriptor.get() < 0)
    return DiagnosticSubmitResult::Closed;
  if (state_->terminal_pending) {
    state_->dropped.fetch_add(1U, std::memory_order_relaxed);
    return DiagnosticSubmitResult::Capacity;
  }
  if (!enabled())
    return DiagnosticSubmitResult::Closed;
  state_->terminal_record.assign(record);
  return commit_locked(1U, true);
}

DiagnosticSubmitResult DiagnosticsProducer::Operation::submit_encoded_batch(
    const std::size_t count, void* const context, const EncodedBatchWriter writer,
    const bool complete) const noexcept {
  if (state_ == nullptr || !state_->enabled.load(std::memory_order_acquire))
    return DiagnosticSubmitResult::Disabled;
  if (count == 0U)
    return DiagnosticSubmitResult::Accepted;
  if (writer == nullptr || count > DiagnosticsClient::kQueueCapacity) {
    state_->dropped.fetch_add(count, std::memory_order_relaxed);
    return DiagnosticSubmitResult::RecordTooLarge;
  }
  std::unique_lock lock(state_->mutex);
  if (complete && state_->policy == DiagnosticsExecutionPolicy::CallerDriven)
    return DiagnosticSubmitResult::Capacity;
  const auto admission = state_->admit_locked(lock, count, complete);
  if (admission != DiagnosticSubmitResult::Accepted)
    return admission;
  for (std::size_t index = 0U; index < count; ++index) {
    auto& target =
        state_->records[(state_->head + state_->size + index) % DiagnosticsClient::kQueueCapacity];
    std::size_t encoded_size = 0U;
    if (!writer(context, index, target.bytes, encoded_size) || encoded_size == 0U ||
        encoded_size > DiagnosticsClient::kRecordCapacity) {
      state_->dropped.fetch_add(count, std::memory_order_relaxed);
      return DiagnosticSubmitResult::RecordTooLarge;
    }
    target.size = encoded_size;
  }
  return commit_locked(count);
}
}  // namespace mmltk::controller::services
