#pragma once
#include <shared_mutex>
#include <functional>
#include <memory>
#include <utility>

namespace mmltk::backend::media::live {
/// Serializes listener replacement against concurrent Live state notifications.
class LiveStateSignal {
public:
  /// Receives a change notification without an attached state payload.
  using Listener = std::function<void()>;
  /// Exclusively replace or clear the callback after notifications return, outside any callback on
  /// this signal.
  void set_listener(Listener listener);
  /// Invoke the installed listener under shared access and contain callback exceptions.
  void notify() const noexcept;

private:
  /// Allows simultaneous notifications while excluding listener changes.
  mutable std::shared_mutex mutex_;
  /// Stores the optional callback until explicitly replaced or cleared.
  Listener listener_;
};
}  // namespace mmltk::backend::media::live
