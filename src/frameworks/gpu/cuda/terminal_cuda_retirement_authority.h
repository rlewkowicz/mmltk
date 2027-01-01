#pragma once
#include <cuda_runtime_api.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mmltk::frameworks::gpu {
/// Snapshot admission, outstanding reservations and permanently retained CUDA resources.
struct TerminalCudaRetirementFact final {
  /// Indicate that new retirement reservations are closed.
  bool terminal = false;
  /// Number of slots already holding retained resources.
  std::size_t occupancy = 0U;
  /// Number of live leases awaiting installation or release.
  std::size_t reservations = 0U;
  /// First recorded terminal error, initially CUDA success.
  cudaError_t first_failure = cudaSuccess;
};

/// Hold a shared resource owner in movable inline storage for possible terminal retention.
class TerminalCudaCustody final {
public:
  /// Begin without any retained resource.
  TerminalCudaCustody() noexcept = default;
  /// Prevent accidental duplication of the custody handoff.
  TerminalCudaCustody(const TerminalCudaCustody&) = delete;
  /// Disallow copying a resource reference into another custody record.
  TerminalCudaCustody& operator=(const TerminalCudaCustody&) = delete;

  /// Move the inline owner and leave the source empty.
  TerminalCudaCustody(TerminalCudaCustody&& other) noexcept { Take(other); }

  /// Release current custody before accepting another owner's reference.
  TerminalCudaCustody& operator=(TerminalCudaCustody&& other) noexcept {
    if (this != &other) {
      Reset();
      Take(other);
    }
    return *this;
  }

  /// Drop an ordinary retained reference when this object is destroyed.
  ~TerminalCudaCustody() noexcept { Reset(); }

  /// Move a nonempty shared owner into inline storage, terminating on null input.
  template <class T>
  [[nodiscard]] static TerminalCudaCustody Share(std::shared_ptr<T>&& owner) noexcept {
    /// Concrete shared pointer type preserved by the inline move and destruction callbacks.
    using SharedOwner = std::shared_ptr<T>;
    static_assert(sizeof(SharedOwner) <= kStorageBytes);
    static_assert(alignof(SharedOwner) <= kStorageAlignment);
    if (!owner)
      std::terminate();
    TerminalCudaCustody custody;
    std::construct_at(reinterpret_cast<SharedOwner*>(custody.storage_.data()), std::move(owner));
    custody.move_ = [](void* destination, void* source) noexcept {
      auto* const typed_source = std::launder(reinterpret_cast<SharedOwner*>(source));
      std::construct_at(reinterpret_cast<SharedOwner*>(destination), std::move(*typed_source));
      std::destroy_at(typed_source);
    };
    custody.destroy_ = [](void* storage) noexcept {
      std::destroy_at(std::launder(reinterpret_cast<SharedOwner*>(storage)));
    };
    return custody;
  }

  /// Test whether an owner is present.
  [[nodiscard]] explicit operator bool() const noexcept { return destroy_ != nullptr; }

private:
  /// Reserve enough bytes for a type-erased shared pointer.
  static constexpr std::size_t kStorageBytes = sizeof(std::shared_ptr<void>);
  /// Alignment required for the stored shared owner.
  static constexpr std::size_t kStorageAlignment = alignof(std::shared_ptr<void>);
  /// Move the concrete owner between storage locations and destroy its source.
  using MoveOperation = void (*)(void*, void*) noexcept;
  /// Destroy the stored owner using its original pointer type.
  using DestroyOperation = void (*)(void*) noexcept;

  /// Transfer the inline reference and its callbacks, leaving the source inert.
  void Take(TerminalCudaCustody& other) noexcept {
    if (!other)
      return;
    const MoveOperation move = other.move_;
    const DestroyOperation destroy = other.destroy_;
    move(storage_.data(), other.storage_.data());
    move_ = move;
    destroy_ = destroy;
    other.move_ = nullptr;
    other.destroy_ = nullptr;
  }

  /// Destroy any present reference and clear both callbacks.
  void Reset() noexcept {
    if (destroy_ != nullptr)
      destroy_(storage_.data());
    move_ = nullptr;
    destroy_ = nullptr;
  }

  /// Aligned bytes containing a shared owner only while custody is occupied.
  alignas(kStorageAlignment) std::array<std::byte, kStorageBytes> storage_{};
  /// Move callback specialized for the retained owner type.
  MoveOperation move_ = nullptr;
  /// Release callback whose presence denotes initialized custody.
  DestroyOperation destroy_ = nullptr;
};
class TerminalCudaRetirementAuthority;

/// Reserve one owner slot before allocating resources that might need permanent retention.
class TerminalCudaRetirementLease final {
public:
  /// Create a lease with no claim on any slot.
  TerminalCudaRetirementLease() noexcept = default;
  /// Enforce a single claimant for each slot generation.
  TerminalCudaRetirementLease(const TerminalCudaRetirementLease&) = delete;
  /// Prevent copying another lease over an existing claim.
  TerminalCudaRetirementLease& operator=(const TerminalCudaRetirementLease&) = delete;
  /// Transfer the reservation without allocating another slot.
  TerminalCudaRetirementLease(TerminalCudaRetirementLease&&) noexcept;
  /// Return an unused reservation before taking the source's claim.
  TerminalCudaRetirementLease& operator=(TerminalCudaRetirementLease&&) noexcept;
  /// Return an unconsumed slot to its still-live authority.
  ~TerminalCudaRetirementLease() noexcept;

  /// Report whether the lease can still install custody.
  [[nodiscard]] explicit operator bool() const noexcept { return owner_ != nullptr; }

  /// Consume the reservation and custody together, terminating if either is empty.
  void Install(TerminalCudaCustody&& custody, cudaError_t failure) && noexcept;

private:
  /// Bind a specific slot generation to its issuing authority.
  TerminalCudaRetirementLease(TerminalCudaRetirementAuthority& owner, std::size_t slot,
                              std::uint64_t generation) noexcept
      : owner_(&owner), slot_(slot), generation_(generation) {}

  /// Return the reservation once and detach from its authority.
  void release() noexcept;
  /// Borrowed issuing authority that must outlive the lease.
  TerminalCudaRetirementAuthority* owner_ = nullptr;
  /// Index of the exclusively reserved storage location.
  std::size_t slot_ = 0U;
  /// Reservation identity distinguishing successive uses of the same slot.
  std::uint64_t generation_ = 0U;
  friend class TerminalCudaRetirementAuthority;
};

// Narrow construction-time authority seen by physical resource owners.
// Concrete storage retains a caller-supplied fixed capacity.
/// Reserve terminal storage before physical owners begin work that may prevent safe destruction.
class TerminalCudaRetirementAuthority {
public:
  /// Construct the common interface without allocating retirement storage.
  TerminalCudaRetirementAuthority() = default;
  /// Allow destruction through the interface after outstanding leases have settled.
  virtual ~TerminalCudaRetirementAuthority() = default;
  /// Prevent duplicate issuers for a single set of reservations.
  TerminalCudaRetirementAuthority(const TerminalCudaRetirementAuthority&) = delete;
  /// Keep existing leases associated with their original issuing object.
  TerminalCudaRetirementAuthority& operator=(const TerminalCudaRetirementAuthority&) = delete;
  /// Test whether admission remains open independently of remaining capacity.
  [[nodiscard]] virtual bool admission_open() const noexcept = 0;
  /// Claim a slot or return no value if unavailable.
  [[nodiscard]] virtual std::optional<TerminalCudaRetirementLease> Reserve() noexcept = 0;
  /// Observe terminal state, retained resources and unconsumed leases together.
  [[nodiscard]] virtual TerminalCudaRetirementFact fact() const noexcept = 0;

protected:
  /// Issue a lease for an already reserved slot and generation.
  [[nodiscard]] static TerminalCudaRetirementLease MakeLease(
      TerminalCudaRetirementAuthority& owner, const std::size_t slot,
      const std::uint64_t generation) noexcept {
    return TerminalCudaRetirementLease{owner, slot, generation};
  }

  /// Return an unused slot matching the lease generation.
  virtual void Release(std::size_t, std::uint64_t) noexcept = 0;
  /// Accept custody into a matching reservation without another capacity decision.
  virtual void Install(std::size_t, std::uint64_t, TerminalCudaCustody&&, cudaError_t) noexcept = 0;
  friend class TerminalCudaRetirementLease;
};

inline TerminalCudaRetirementLease::TerminalCudaRetirementLease(
    TerminalCudaRetirementLease&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)),
      slot_(other.slot_),
      generation_(other.generation_) {
}

inline TerminalCudaRetirementLease& TerminalCudaRetirementLease::operator=(
    TerminalCudaRetirementLease&& other) noexcept {
  if (this != &other) {
    // CLEANUP-IGNORE: Pixel-storage and terminal-retirement leases release different owners and transfer different identity fields.
    release();
    owner_ = std::exchange(other.owner_, nullptr);
    slot_ = other.slot_;
    generation_ = other.generation_;
  }
  return *this;
}

inline TerminalCudaRetirementLease::~TerminalCudaRetirementLease() noexcept {
  release();
}

inline void TerminalCudaRetirementLease::release() noexcept {
  if (owner_ == nullptr)
    return;
  owner_->Release(slot_, generation_);
  owner_ = nullptr;
}

inline void TerminalCudaRetirementLease::Install(TerminalCudaCustody&& custody,
                                                 const cudaError_t failure) && noexcept {
  if (owner_ == nullptr || !custody)
    std::terminate();
  TerminalCudaRetirementAuthority* const owner = std::exchange(owner_, nullptr);
  owner->Install(slot_, generation_, std::move(custody), failure);
}

/// Require a reservation before allocation and throw if the authority refuses.
[[nodiscard]] inline TerminalCudaRetirementLease ReserveTerminalCudaLease(
    TerminalCudaRetirementAuthority& owner) {
  auto lease = owner.Reserve();
  if (!lease.has_value())
    throw std::runtime_error(
        "terminal CUDA custody reservation refused before resource allocation");
  return std::move(*lease);
}
}  // namespace mmltk::frameworks::gpu
