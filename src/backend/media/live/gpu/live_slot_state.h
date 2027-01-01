#pragma once
#include <atomic>
#include <cstdint>
#include <utility>

namespace mmltk::backend::media::live {
/// Encodes exclusive ownership transitions of a reusable Live producer slot.
enum class SlotState : std::uint8_t {
  /// Allows a producer to reserve this slot for new work.
  Free,
  /// Indicates producer access during preparation or asynchronous upload.
  Uploading,
  /// Offers a completed slot for acquisition or replacement.
  Published,
  /// Assigns return responsibility to a reader holding the slot.
  Acquired,
  /// Grants exclusive access for completion processing before another publication.
  Completing,
  /// Preserves a slot whose physical resources cannot safely be reused.
  Terminal,
};

/// Encode a slot phase as the unsigned value stored in its atomic state.
[[nodiscard]] constexpr std::uint32_t slot_state_value(const SlotState state) noexcept {
  return static_cast<std::uint32_t>(state);
}

/// Acquire the published state and compare it with the expected phase.
[[nodiscard]] inline bool slot_state_is(const std::atomic<std::uint32_t>& state,
                                        const SlotState expected) noexcept {
  return state.load(std::memory_order_acquire) == slot_state_value(expected);
}

/// Release a slot state after making associated data changes visible.
inline void publish_live_slot_state(std::atomic<std::uint32_t>& state,
                                    const SlotState value) noexcept {
  state.store(slot_state_value(value), std::memory_order_release);
}

/// Atomically exchange an expected phase for the desired phase, reporting whether it matched.
[[nodiscard]] inline bool transition_slot_state(std::atomic<std::uint32_t>& state,
                                                const SlotState expected,
                                                const SlotState desired) noexcept {
  auto encoded_expected = slot_state_value(expected);
  return state.compare_exchange_strong(encoded_expected, slot_state_value(desired),
                                       std::memory_order_acq_rel);
}

/// Claim exclusive completion ownership from the expected slot phase.
[[nodiscard]] inline bool claim_live_slot(std::atomic<std::uint32_t>& state,
                                          const SlotState expected) noexcept {
  return transition_slot_state(state, expected, SlotState::Completing);
}

/// Notify the completion listener only after successfully claiming an uploading slot.
template <class Slot>
void complete_live_upload(Slot& slot) noexcept {
  if (claim_live_slot(slot.state, SlotState::Uploading))
    slot.completed->notify();
}

/// Accept an existing completion claim or claim a live slot, skipping free and terminal states.
[[nodiscard]] inline bool claim_live_slot_retirement(std::atomic<std::uint32_t>& state) noexcept {
  const auto current = static_cast<SlotState>(state.load(std::memory_order_acquire));
  if (current == SlotState::Completing)
    return true;
  if (current == SlotState::Free || current == SlotState::Terminal)
    return false;
  return claim_live_slot(state, current);
}

/// Clear the latest index to minus one only if it still names this slot.
inline void clear_latest_live_slot(std::atomic<int>& latest, const std::uint32_t slot) noexcept {
  int expected = static_cast<int>(slot);
  static_cast<void>(latest.compare_exchange_strong(expected, -1, std::memory_order_acq_rel,
                                                   std::memory_order_acquire));
}

/// Reports a producer reservation and whether it displaced an unclaimed offer.
template <class Slot>
struct ReusableLiveSlot final {
  /// Borrows the reserved slot or remains null when none could be claimed.
  Slot* slot = nullptr;
  /// Distinguishes replacement of published output from reservation of unused storage.
  bool replaced = false;
};

/// Prefer a free slot, then the specified latest publication and finally any other unclaimed
/// publication.
template <class Slot>
[[nodiscard]] ReusableLiveSlot<Slot> reserve_live_slot(
    Slot* const slots, const std::uint32_t count,
    const std::atomic<int>* const latest = nullptr) noexcept {
  for (std::uint32_t index = 0U; index < count; ++index) {
    if (transition_slot_state(slots[index].state, SlotState::Free, SlotState::Uploading))
      return {.slot = &slots[index]};
  }
  const int candidate = latest == nullptr ? -1 : latest->load(std::memory_order_acquire);
  if (candidate >= 0 && candidate < static_cast<int>(count) &&
      claim_live_slot(slots[candidate].state, SlotState::Published)) {
    // CLEANUP-IGNORE: Separate preferred-slot and fallback searches publish through the canonical slot-state helper and return the acquired reservation.
    publish_live_slot_state(slots[candidate].state, SlotState::Uploading);
    return {.slot = &slots[candidate], .replaced = true};
  }
  for (std::uint32_t index = 0U; index < count; ++index) {
    if (static_cast<int>(index) == candidate)
      continue;
    if (claim_live_slot(slots[index].state, SlotState::Published)) {
      // CLEANUP-IGNORE: Separate preferred-slot and fallback searches publish through the canonical slot-state helper and return the acquired reservation.
      publish_live_slot_state(slots[index].state, SlotState::Uploading);
      return {.slot = &slots[index], .replaced = true};
    }
  }
  return {};
}

/// Scrub the owner's previous logical contents before releasing the requested slot state.
template <class Scrub>
void publish_live_owner_slot(std::atomic<std::uint32_t>& state, const SlotState published,
                             Scrub&& scrub) noexcept {
  std::forward<Scrub>(scrub)();
  publish_live_slot_state(state, published);
}

/// Withdraw a matching latest index and scrub the slot before publishing its new state.
template <class Scrub>
void publish_latest_live_owner_slot(std::atomic<int>& latest, const std::uint32_t index,
                                    std::atomic<std::uint32_t>& state, const SlotState published,
                                    Scrub&& scrub) noexcept {
  clear_latest_live_slot(latest, index);
  publish_live_owner_slot(state, published, std::forward<Scrub>(scrub));
}
}  // namespace mmltk::backend::media::live
