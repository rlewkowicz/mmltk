#pragma once
#include <cstdint>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <utility>
#include "common/io/scoped_fd.h"

/// Manage the shared event counter and the request state of each cancellation handle.
namespace mmltk::common::concurrency::detail {

/// Signal a borrowed eventfd. A saturated nonblocking counter already carries the wakeup.
/// @return True if the request was written or the counter was already full.
[[nodiscard]] bool signal_cancellation_descriptor(int descriptor) noexcept;

/// Check readiness immediately without reading the counter.
/// @return True for input, error or hangup. A failed poll or POLLNVAL alone returns false.
[[nodiscard]] bool cancellation_descriptor_requested(int descriptor) noexcept;

/// Duplicate the shared counter into a separately owned close-on-exec descriptor.
/// @param descriptor Borrowed cancellation handle.
/// @param purpose Diagnostic context for a failed duplication.
/// @return A new descriptor numbered at least three. The caller owns it.
/// @throws std::system_error The kernel could not duplicate the descriptor.
[[nodiscard]] int duplicate_cancellation_descriptor(int descriptor, const char* purpose);

/// Create an initially clear, nonblocking eventfd and a duplicate for its observer.
/// @return Two owned close-on-exec descriptors in source and token order.
/// @throws std::system_error Creation or duplication failed. Any opened descriptor is closed.
[[nodiscard]] std::pair<int, int> mint_cancellation_descriptors();

/// Own one write handle and permit a single cancellation attempt through it.
/// Serialize requests on this instance. Different emitters can signal the same counter.
class CancellationEmitter final {
public:
  /// Start without a counter. Requests on this emitter return false.
  CancellationEmitter() noexcept = default;

  /// Adopt the supplied descriptor. Its first request can signal the counter.
  explicit CancellationEmitter(int descriptor) noexcept : descriptor_(descriptor) {}

  /// Check whether this emitter holds a nonnegative descriptor, including after a request.
  [[nodiscard]] bool valid() const noexcept { return descriptor_.get() >= 0; }

  /// Attempt to signal once. Even a failed write consumes this emitter's attempt.
  /// @return False for an empty emitter, a repeated request or a failed signal.
  [[nodiscard]] bool request_cancel() noexcept {
    if (!valid() || std::exchange(requested_, true))
      return false;
    return signal_cancellation_descriptor(descriptor_.get());
  }

  /// Create another owned descriptor for the same counter, using purpose as error context.
  /// @throws std::logic_error The emitter has no descriptor.
  /// @throws std::system_error Descriptor duplication failed.
  [[nodiscard]] int duplicate_descriptor(const char* purpose) const {
    if (!valid())
      throw std::logic_error("cannot duplicate an empty cancellation source");
    return duplicate_cancellation_descriptor(descriptor_.get(), purpose);
  }

private:
  /// Own the descriptor independently of every other handle to the counter.
  mmltk::common::io::ScopedFd descriptor_;
  /// Record an attempted signal on this emitter, regardless of the kernel write result.
  bool requested_ = false;
};
}  // namespace mmltk::common::concurrency::detail

namespace mmltk::common::concurrency {
template <class Tag>
class EventCancellationToken;
template <class Tag, bool CancelOnDestruction>
class EventCancellationSource;

/// Signal cancellation through a duplicate handle for the domain selected by Tag.
/// Destroying a signal simply closes its descriptor, even when its source cancels on destruction.
template <class Tag>
class EventCancellationSignal final {
public:
  /// Construct an empty signal that can later receive a handle by move assignment.
  EventCancellationSignal() noexcept = default;

  /// Report whether the signal still owns a descriptor. A previous request leaves it valid.
  [[nodiscard]] bool valid() const noexcept { return emitter_.valid(); }

  /// Try once to wake the shared token. Serialize calls on this handle.
  /// @return True for a successful wakeup, including a saturated counter. Empty, repeated
  /// and failed requests return false.
  [[nodiscard]] bool RequestCancel() noexcept { return emitter_.request_cancel(); }

private:
  /// Adopt the duplicate supplied by the matching source.
  explicit EventCancellationSignal(const int descriptor) noexcept : emitter_(descriptor) {}

  /// Keep this signal's attempt state independent of other writers on the same counter.
  detail::CancellationEmitter emitter_;
  template <class, bool>
  friend class EventCancellationSource;
};

/// Own a pollable observation handle for the domain selected by Tag.
/// Cancellation stays visible to every observer while the event counter remains unread.
template <class Tag>
class EventCancellationToken final {
public:
  /// Create an empty token. Its cancelled() query returns true.
  EventCancellationToken() noexcept = default;

  /// Check for an owned descriptor after construction, move or release.
  [[nodiscard]] bool valid() const noexcept { return descriptor_.get() >= 0; }

  /// Observe cancellation without consuming the wakeup.
  /// @return True for an empty token or when the descriptor reports input, error or hangup.
  /// A failed poll of a held descriptor returns false.
  [[nodiscard]] bool cancelled() const noexcept {
    if (!valid())
      return true;
    return detail::cancellation_descriptor_requested(descriptor_.get());
  }

  /// Borrow the descriptor for polling while this token owns it.
  /// Reading it would clear the shared cancellation indication. Empty tokens return -1.
  [[nodiscard]] int descriptor() const noexcept { return descriptor_.get(); }

  /// Transfer the descriptor and its close responsibility to the caller.
  /// @return The previous descriptor or -1 if empty. Subsequent queries see an empty token.
  [[nodiscard]] int release() noexcept { return descriptor_.release(); }

private:
  /// Adopt the observer descriptor created alongside the source.
  explicit EventCancellationToken(const int descriptor) noexcept : descriptor_(descriptor) {}

  /// Keep the event counter alive independently of the source's lifetime.
  mmltk::common::io::ScopedFd descriptor_;
  template <class, bool>
  friend class EventCancellationSource;
};

/// Own a cancellation request handle paired with a token of the same Tag.
/// Each duplicate has its own single request attempt. All refer to the same counter.
/// CancelOnDestruction controls whether dropping or replacing a source requests cancellation.
template <class Tag, bool CancelOnDestruction>
class EventCancellationSource final {
public:
  /// Observer type returned with a newly minted source for this domain.
  using Token = EventCancellationToken<Tag>;
  /// Write handle whose destruction always leaves the cancellation state unchanged.
  using Signal = EventCancellationSignal<Tag>;

  /// Start empty without creating an eventfd.
  EventCancellationSource() noexcept = default;

  /// Attempt cancellation if the ownership policy requires it, then close this handle.
  ~EventCancellationSource() noexcept {
    if constexpr (CancelOnDestruction) {
      static_cast<void>(RequestCancel());
    }
  }

  /// Require DuplicateSource() to acquire a second independently owned handle.
  EventCancellationSource(const EventCancellationSource&) = delete;

  /// Prevent implicit duplication of the descriptor and its destruction policy.
  EventCancellationSource& operator=(const EventCancellationSource&) = delete;

  /// Transfer the descriptor and request state without triggering cancellation on the moved handle.
  EventCancellationSource(EventCancellationSource&& other) noexcept
      : emitter_(std::move(other.emitter_)) {}

  /// Apply the destruction policy to the old counter before transferring the incoming
  /// descriptor and its request state. Self-assignment leaves the source unchanged.
  EventCancellationSource& operator=(EventCancellationSource&& other) noexcept {
    if (this == &other)
      return *this;
    if constexpr (CancelOnDestruction) {
      static_cast<void>(RequestCancel());
    }
    emitter_ = std::move(other.emitter_);
    return *this;
  }

  /// Report descriptor ownership independently of whether cancellation has been requested.
  [[nodiscard]] bool valid() const noexcept { return emitter_.valid(); }

  /// Try to wake the paired token once through this source. Serialize calls on this handle.
  /// @return False when empty, already attempted or unable to signal. A saturated counter
  /// counts as success.
  [[nodiscard]] bool RequestCancel() noexcept { return emitter_.request_cancel(); }

  /// Give another owner an independent attempt to wake the token.
  /// The signal shares the counter, can outlive this source and closes silently.
  /// @throws std::logic_error The source is empty.
  /// @throws std::system_error Descriptor duplication failed.
  [[nodiscard]] Signal DuplicateSignal() const {
    return Signal{duplicate_descriptor("cancellation signal")};
  }

  /// Acquire an additional source with the same destruction policy and a fresh request attempt.
  /// When cancellation on destruction is enabled, dropping either source can wake the token.
  /// @throws std::logic_error The source is empty.
  /// @throws std::system_error Descriptor duplication failed.
  [[nodiscard]] EventCancellationSource DuplicateSource() const {
    return EventCancellationSource{duplicate_descriptor("cancellation source")};
  }

  /// Create a new cancellation channel with a clear counter.
  /// @return A source and its token, each owning a separate handle to the same eventfd.
  /// @throws std::system_error The kernel could not create both handles.
  [[nodiscard]] static std::pair<EventCancellationSource, Token> Mint() {
    const auto [owner, token] = detail::mint_cancellation_descriptors();
    return {EventCancellationSource{owner}, Token{token}};
  }

private:
  /// Adopt a newly created or duplicated source descriptor.
  explicit EventCancellationSource(const int descriptor) noexcept : emitter_(descriptor) {}

  /// Obtain an owned close-on-exec handle for a new writer, using purpose in system errors.
  /// @throws std::logic_error The source is empty.
  /// @throws std::system_error The descriptor could not be duplicated.
  [[nodiscard]] int duplicate_descriptor(const char* const purpose) const {
    return emitter_.duplicate_descriptor(purpose);
  }

  /// Own this source's descriptor and remember whether its request was attempted.
  detail::CancellationEmitter emitter_;
};

/// Forward a stop request to a private event source for the lifetime of this scope.
/// Keep the bridge alive while a consumer relies on stop forwarding. Teardown removes
/// the callback and waits for a callback running on another thread before releasing the pair.
template <class Source>
class ScopedEventCancellation final {
public:
  /// Observation handle issued by the selected source type.
  using Token = typename Source::Token;

  /// Mint a channel and attach it to stop. Registration can signal the source immediately
  /// if stopping was already requested.
  /// @throws std::system_error The event channel could not be created.
  explicit ScopedEventCancellation(const std::stop_token stop)
      : cancellation_(Source::Mint()), callback_(stop, Request{&cancellation_.first}) {}

  /// Keep a single owner for the callback registration and its channel.
  ScopedEventCancellation(const ScopedEventCancellation&) = delete;

  /// Prevent replacement of a channel with another scope's registration.
  ScopedEventCancellation& operator=(const ScopedEventCancellation&) = delete;

  /// Keep the source at the address retained by the stop callback.
  ScopedEventCancellation(ScopedEventCancellation&&) = delete;

  /// Prevent an active registration from being moved to another address.
  ScopedEventCancellation& operator=(ScopedEventCancellation&&) = delete;

  /// Borrow the token while this bridge lives. After ConsumeToken() the referenced token is empty.
  [[nodiscard]] const Token& token() const noexcept { return cancellation_.second; }

  /// Move the observation handle to a consumer while this scope retains the callback
  /// and source. Repeated calls yield an empty token.
  [[nodiscard]] Token ConsumeToken() noexcept { return std::move(cancellation_.second); }

private:
  /// Forward the stop notification without transferring ownership of the event source.
  struct Request final {
    /// Borrow the source stored in the enclosing scope until callback teardown completes.
    Source* source;

    /// Attempt the wakeup on the thread invoking the callback and discard the result.
    void operator()() const noexcept { static_cast<void>(source->RequestCancel()); }
  };

  /// Retain the source and any unconsumed token until the callback is unregistered.
  std::pair<Source, Token> cancellation_;
  /// Register last so destruction settles callbacks before releasing their target.
  std::stop_callback<Request> callback_;
};
}  // namespace mmltk::common::concurrency
