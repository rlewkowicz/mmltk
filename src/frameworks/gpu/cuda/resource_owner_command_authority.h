#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>

namespace mmltk::frameworks::gpu {
/// Borrow an executor's identity checks and failure notification without exposing its
/// implementation.
class ResourceOwnerWorkerCapability final {
public:
  /// Test whether the calling worker matches the supplied opaque identity.
  using IsCurrent = bool (*)(const void*, std::uintptr_t) noexcept;
  /// Ask the matching worker to stop accepting work after failure.
  using FailCurrent = bool (*)(const void*, std::uintptr_t) noexcept;
  /// Create an invalid capability that cannot authorize resource commands.
  constexpr ResourceOwnerWorkerCapability() noexcept = default;

  /// Borrow executor state and callbacks for the lifetime of all derived command bindings.
  constexpr ResourceOwnerWorkerCapability(const void* const context, const std::uintptr_t identity,
                                          const IsCurrent is_current,
                                          const FailCurrent fail_current_callback) noexcept
      : context_(context),
        identity_(identity),
        is_current_(is_current),
        fail_current_(fail_current_callback) {}

  /// Require nonnull state, a nonzero identity and both callbacks.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return context_ != nullptr && identity_ != 0U && is_current_ != nullptr &&
           fail_current_ != nullptr;
  }

  /// Require a valid capability and a positive worker identity check.
  [[nodiscard]] bool current() const noexcept {
    return valid() && is_current_(context_, identity_);
  }

  /// Return whether the executor accepted failure for the identified worker.
  [[nodiscard]] bool fail_current() const noexcept {
    return valid() && fail_current_(context_, identity_);
  }

  /// Expose the executor's opaque token, with zero reserved for invalid identity.
  [[nodiscard]] constexpr std::uintptr_t identity() const noexcept { return identity_; }

private:
  /// Borrowed executor context supplied to both callbacks.
  const void* context_ = nullptr;
  /// Stable token distinguishing the worker independently of its thread ID.
  std::uintptr_t identity_ = 0U;
  /// Callback checking the current executor route before entry.
  IsCurrent is_current_ = nullptr;
  /// Route for reporting physical failure to the admitting worker.
  FailCurrent fail_current_ = nullptr;
};

/// Thread-local command identities and delivery exclusion shared by resource owners.
namespace detail {
/// Distinguish an owner's authorized worker from its designated construction thread.
struct ResourceOwnerCommandIdentity final {
  /// Remember the creating thread alongside the supplied executor capability.
  explicit ResourceOwnerCommandIdentity(const ResourceOwnerWorkerCapability worker_in) noexcept
      : worker(worker_in), mandated_owner_thread(std::this_thread::get_id()) {}

  /// Identify the worker eligible to enter this owner's command scope.
  ResourceOwnerWorkerCapability worker{};
  /// Thread allowed to assume owner duties without entering through the executor.
  std::thread::id mandated_owner_thread{};
};

/// Allow at most three distinct simultaneous command identities per thread.
inline constexpr std::size_t kMaximumResourceOwnerCommandIdentities = 3U;
/// Current thread's active identities, with the primary owner first.
inline thread_local std::array<const ResourceOwnerCommandIdentity*,
                               kMaximumResourceOwnerCommandIdentities>
    current_resource_owner_commands{};
/// Number of populated identity slots on this thread.
inline thread_local std::size_t current_resource_owner_command_count = 0U;
/// Nesting level of application callbacks that exclude resource commands.
inline thread_local std::size_t resource_owner_delivery_depth = 0U;
}  // namespace detail

// The one execution-context exclusion boundary for application deliveries.
// CUDA/resource commands cannot be entered while user or product-ready code
// is running, including re-entry from a callback on an owner worker.
/// Exclude resource commands while application delivery code runs, including nested callbacks.
class ResourceOwnerDeliveryScope final {
public:
  /// Enter delivery only when no resource commands are active on this thread.
  ResourceOwnerDeliveryScope() noexcept {
    if (detail::current_resource_owner_command_count != 0U)
      return;
    ++detail::resource_owner_delivery_depth;
    active_ = true;
  }

  /// Keep each successful delivery entry paired with a single exit.
  ResourceOwnerDeliveryScope(const ResourceOwnerDeliveryScope&) = delete;
  /// Prevent assignment from disturbing the current delivery nesting depth.
  ResourceOwnerDeliveryScope& operator=(const ResourceOwnerDeliveryScope&) = delete;

  /// Leave the delivery boundary only when entry succeeded.
  ~ResourceOwnerDeliveryScope() noexcept {
    if (active_)
      --detail::resource_owner_delivery_depth;
  }

  /// Test whether application delivery was admitted.
  [[nodiscard]] explicit operator bool() const noexcept { return active_; }

private:
  /// Remember whether construction incremented this thread's delivery depth.
  bool active_ = false;
};

/// Report whether the current thread is inside application delivery.
[[nodiscard]] inline bool resource_owner_delivery_active() noexcept {
  return detail::resource_owner_delivery_depth != 0U;
}

/// Keep the identity alive through scope exit. Enter and unwind command scopes on the same thread
/// in nesting order.
class ResourceOwnerCommandScope final {
public:
  /// Create an inactive scope representing refused or absent authorization.
  ResourceOwnerCommandScope() noexcept = default;
  /// Prevent two scopes from restoring the same authorization snapshot.
  ResourceOwnerCommandScope(const ResourceOwnerCommandScope&) = delete;
  /// Protect the current thread's nested command order from copy assignment.
  ResourceOwnerCommandScope& operator=(const ResourceOwnerCommandScope&) = delete;

  /// Transfer the prior authorization snapshot and deactivate the source.
  ResourceOwnerCommandScope(ResourceOwnerCommandScope&& other) noexcept
      : previous_(other.previous_),
        previous_count_(std::exchange(other.previous_count_, 0U)),
        active_(std::exchange(other.active_, false)),
        restore_(std::exchange(other.restore_, false)) {}

  /// Disallow overwriting an active restoration obligation by move assignment.
  ResourceOwnerCommandScope& operator=(ResourceOwnerCommandScope&&) = delete;

  /// Reinstate earlier command identities if this entry introduced an owner.
  ~ResourceOwnerCommandScope() noexcept {
    if (!active_ || !restore_)
      return;
    detail::current_resource_owner_commands = previous_;
    detail::current_resource_owner_command_count = previous_count_;
  }

  /// Test whether commands were admitted for the requested identity.
  [[nodiscard]] explicit operator bool() const noexcept { return active_; }

private:
  /// Reject delivery reentry, invalid ownership, wrong required worker or excess distinct owners.
  explicit ResourceOwnerCommandScope(const detail::ResourceOwnerCommandIdentity* identity,
                                     const bool require_expected_worker) noexcept
      : previous_(detail::current_resource_owner_commands),
        previous_count_(detail::current_resource_owner_command_count) {
    if (identity == nullptr || resource_owner_delivery_active())
      return;
    if (!identity->worker.valid())
      return;
    if (require_expected_worker) {
      if (!identity->worker.current())
        return;
    }
    for (std::size_t index = 0U; index != detail::current_resource_owner_command_count; ++index) {
      if (detail::current_resource_owner_commands[index] == identity) {
        active_ = true;
        return;
      }
    }
    if (detail::current_resource_owner_command_count ==
        detail::current_resource_owner_commands.size())
      return;
    detail::current_resource_owner_commands[detail::current_resource_owner_command_count++] =
        identity;
    active_ = true;
    restore_ = true;
  }

  /// Thread-local identities saved before a new owner was admitted.
  std::array<const detail::ResourceOwnerCommandIdentity*,
             detail::kMaximumResourceOwnerCommandIdentities>
      previous_{};
  /// Original number of active identities to restore on exit.
  std::size_t previous_count_ = 0U;
  /// Include successful reentry when reporting scope admission.
  bool active_ = false;
  /// Distinguish newly installed authority from reentry into an existing scope.
  bool restore_ = false;
  friend class ResourceOwnerCommandAuthority;
  friend class ResourceOwnerCommandBinding;
};

/// Share one owner's command identity across resources while borrowing the underlying worker route.
class ResourceOwnerCommandBinding final {
public:
  /// Create an unbound identity that cannot enter a command scope.
  ResourceOwnerCommandBinding() noexcept = default;

  /// Require this exact identity among the thread's active commands outside delivery.
  [[nodiscard]] bool authorized() const noexcept {
    if (!valid() || resource_owner_delivery_active())
      return false;
    for (std::size_t index = 0U; index != detail::current_resource_owner_command_count; ++index)
      if (detail::current_resource_owner_commands[index] == identity_.get())
        return true;
    return false;
  }

  /// Check the retained identity and its executor callbacks without entering a scope.
  [[nodiscard]] bool valid() const noexcept {
    return identity_ != nullptr && identity_->worker.valid();
  }

  /// Reuse current authorization or verify the calling worker before entry.
  [[nodiscard]] ResourceOwnerCommandScope EnterWorker() const noexcept {
    if (authorized())
      return ResourceOwnerCommandScope{identity_.get(), false};
    return ResourceOwnerCommandScope{identity_.get(), true};
  }

  /// Borrow this owner only when the named primary already occupies the first command slot.
  [[nodiscard]] ResourceOwnerCommandScope EnterDelegated(
      const ResourceOwnerCommandBinding& primary) const noexcept {
    if (resource_owner_delivery_active() || !valid() || !primary.valid() ||
        detail::current_resource_owner_command_count == 0U ||
        detail::current_resource_owner_commands[0U] != primary.identity_.get())
      return {};
    return ResourceOwnerCommandScope{identity_.get(), false};
  }

  /// Permit existing authorization or the original designated thread, excluding active application
  /// deliveries.
  [[nodiscard]] ResourceOwnerCommandScope EnterMandatedOwnerThread() const noexcept {
    if (resource_owner_delivery_active())
      return {};
    if (authorized())
      return ResourceOwnerCommandScope{identity_.get(), false};
    if (!valid() || identity_->mandated_owner_thread != std::this_thread::get_id())
      return {};
    return ResourceOwnerCommandScope{identity_.get(), false};
  }

  /// Return the bound worker token or zero for an invalid binding.
  [[nodiscard]] std::uintptr_t worker_identity() const noexcept {
    return valid() ? identity_->worker.identity() : 0U;
  }

private:
  /// Retain the authority's immutable identity without acquiring thread-local permission.
  explicit ResourceOwnerCommandBinding(
      std::shared_ptr<const detail::ResourceOwnerCommandIdentity> identity) noexcept
      : identity_(std::move(identity)) {}

  /// Shared identity used for exact scope membership checks.
  std::shared_ptr<const detail::ResourceOwnerCommandIdentity> identity_{};
  friend class ResourceOwnerCommandAuthority;
};

/// Establish a stable command identity for a physical owner and its dependent resources.
class ResourceOwnerCommandAuthority final {
public:
  /// Allocate an immutable identity pairing the supplied worker with the calling thread.
  explicit ResourceOwnerCommandAuthority(const ResourceOwnerWorkerCapability worker)
      : identity_(std::make_shared<const detail::ResourceOwnerCommandIdentity>(worker)) {}

  /// Issue shared bindings instead of copying the authority itself.
  ResourceOwnerCommandAuthority(const ResourceOwnerCommandAuthority&) = delete;
  /// Preserve the identity already distributed to dependent resources.
  ResourceOwnerCommandAuthority& operator=(const ResourceOwnerCommandAuthority&) = delete;
  /// Keep the authority at its original owner during command execution.
  ResourceOwnerCommandAuthority(ResourceOwnerCommandAuthority&&) = delete;
  /// Disallow swapping an established route for a moved-in identity.
  ResourceOwnerCommandAuthority& operator=(ResourceOwnerCommandAuthority&&) = delete;

  /// Return a shareable binding without entering the worker.
  [[nodiscard]] ResourceOwnerCommandBinding binding() const noexcept {
    return ResourceOwnerCommandBinding{identity_};
  }

  /// Check whether the registered worker capability can support authorization.
  [[nodiscard]] bool valid() const noexcept {
    return identity_ != nullptr && identity_->worker.valid();
  }

  /// Attempt command admission using the authority's own worker identity.
  [[nodiscard]] ResourceOwnerCommandScope EnterWorker() const noexcept {
    return binding().EnterWorker();
  }

private:
  /// Immutable identity shared with bindings for this resource family.
  std::shared_ptr<const detail::ResourceOwnerCommandIdentity> identity_{};
};

/// Request failure of the primary active worker only, returning false during delivery or without
/// authority.
[[nodiscard]] inline bool fail_current_resource_worker() noexcept {
  if (resource_owner_delivery_active() || detail::current_resource_owner_command_count == 0U)
    return false;
  const auto* const identity = detail::current_resource_owner_commands[0U];
  return identity != nullptr && identity->worker.fail_current();
}
}  // namespace mmltk::frameworks::gpu
