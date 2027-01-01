#include "presentation_acceptance_gate.h"
#include <utility>

namespace mmltk::controller {
void PresentationAcceptanceGate::SetWake(std::function<void()> wake) {
  std::scoped_lock lock(mutex_);
  wake_ = std::move(wake);
}

void PresentationAcceptanceGate::SetObserver(std::function<void(Receipt)> observer) {
  std::scoped_lock lock(mutex_);
  observer_ = std::move(observer);
}

bool PresentationAcceptanceGate::Arm() {
  std::scoped_lock lock(mutex_);
  if (stopped_ || armed_ || held_ || !observer_)
    return false;
  armed_ = true;
  capacity_seen_ = false;
  return true;
}

bool PresentationAcceptanceGate::Release() {
  std::function<void()> wake;
  {
    std::scoped_lock lock(mutex_);
    if (stopped_ || !held_)
      return false;
    held_ = false;
    wake = wake_;
  }
  if (wake)
    wake();
  return true;
}

bool PresentationAcceptanceGate::Hold(const Receipt receipt) {
  std::function<void(Receipt)> observe;
  bool capacity = false;
  {
    std::scoped_lock lock(mutex_);
    if (stopped_)
      return false;
    if (held_)
      return true;
    if (!armed_)
      return false;
    armed_ = false;
    held_ = true;
    receipt_ = receipt;
    observe = observer_;
    capacity = capacity_seen_;
  }
  if (observe)
    observe(receipt);
  if (capacity)
    ObserveCapacity();
  return true;
}

void PresentationAcceptanceGate::ObserveCapacity() {
  std::function<void(Receipt)> observe;
  Receipt receipt;
  {
    std::scoped_lock lock(mutex_);
    if (stopped_ || (!armed_ && !held_))
      return;
    capacity_seen_ = true;
    if (!held_ || receipt_.boundary == Boundary::Capacity)
      return;
    receipt_.boundary = Boundary::Capacity;
    receipt = receipt_;
    observe = observer_;
  }
  if (observe)
    observe(receipt);
}

void PresentationAcceptanceGate::HoldSupersession(const std::uint64_t high,
                                                  const std::uint64_t low) {
  std::function<void(Receipt)> observe;
  {
    std::scoped_lock lock(mutex_);
    if (stopped_ || supersession_held_)
      return;
    supersession_held_ = true;
    observe = observer_;
  }
  if (observe)
    observe({.source_high = high, .source_low = low, .boundary = Boundary::Supersession});
}

bool PresentationAcceptanceGate::SupersessionHeld() {
  std::scoped_lock lock(mutex_);
  return supersession_held_;
}

bool PresentationAcceptanceGate::ReleaseSupersession() {
  std::function<void()> wake;
  {
    std::scoped_lock lock(mutex_);
    if (stopped_ || !supersession_held_)
      return false;
    supersession_held_ = false;
    wake = wake_;
  }
  if (wake)
    wake();
  return true;
}

void PresentationAcceptanceGate::Stop() noexcept {
  std::function<void()> wake;
  {
    std::scoped_lock lock(mutex_);
    stopped_ = true;
    armed_ = false;
    held_ = false;
    supersession_held_ = false;
    wake = std::move(wake_);
    observer_ = {};
  }
  if (wake)
    wake();
}
}  // namespace mmltk::controller
