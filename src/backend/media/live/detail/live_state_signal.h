#pragma once
#include <shared_mutex>
#include <functional>
#include <memory>
#include <utility>
namespace mmltk::backend::media::live {
class LiveStateSignal {
public:
 using Listener = std::function<void()>;
 void set_listener(Listener listener);
 void notify() const noexcept;

private:
 mutable std::shared_mutex mutex_;
 Listener listener_;
};
}  // namespace mmltk::backend::media::live
