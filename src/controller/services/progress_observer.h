#pragma once
#include <concepts>
#include <functional>
#include <memory>
#include <type_traits>

namespace mmltk::controller::services {
/// Synchronous observer whose caller retains callback ownership until every reporter has settled.
template <class Value, bool NoThrow = true>
struct ProgressObserver final {
  /// Borrowed state passed unchanged to the report callback.
  void* context{};
  /// Optional receiver borrowing a progress value during invocation.
  void (*report)(void*, const Value&) noexcept(NoThrow) = nullptr;

  /// Invoke the optional receiver inside a nonthrowing call, so a manually installed callback must
  /// contain its exceptions.
  void operator()(const Value& value) const noexcept {
    if (report)
      report(context, value);
  }

  /// Bind an existing callable by reference and isolate exceptions raised by its invocation.
  template <class Callback>
    requires std::is_object_v<Callback> && std::invocable<const Callback&, const Value&>
  [[nodiscard]] static ProgressObserver Borrow(Callback& callback) noexcept {
    return {.context = const_cast<void*>(static_cast<const void*>(std::addressof(callback))),
            .report = [](void* context, const Value& value) noexcept {
              try {
                std::invoke(*static_cast<const Callback*>(context), value);
              } catch (...) {
              }
            }};
  }
};
}  // namespace mmltk::controller::services
