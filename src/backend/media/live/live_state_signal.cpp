#include "detail/live_state_signal.h"
#include <mutex>

namespace mmltk::backend::media::live {
void LiveStateSignal::set_listener(Listener listener) {
  std::unique_lock lock(mutex_);
  listener_ = std::move(listener);
}

void LiveStateSignal::notify() const noexcept {
  std::shared_lock lock(mutex_);
  if (!listener_)
    return;
  try {
    listener_();
  } catch (...) {
  }
}
}  // namespace mmltk::backend::media::live
