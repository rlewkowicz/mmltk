#pragma once
#include <algorithm>
#include <concepts>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace mmltk::backend::data {
/// Shares immutable event prefix selection, treating an empty prefix list as unrestricted.
class CompileTraceSelection final {
  /// Retains the optional list across copies of the trace selection.
  std::shared_ptr<const std::vector<std::string>> prefixes_;

public:
  /// Accept every event when no prefixes are configured.
  CompileTraceSelection() = default;

  /// Take ownership of nonempty prefix lists and use unrestricted selection for an empty list.
  explicit CompileTraceSelection(std::vector<std::string> prefixes)
      : prefixes_(prefixes.empty()
                      ? nullptr
                      : std::make_shared<const std::vector<std::string>>(std::move(prefixes))) {}

  /// Check whether the event starts with any enabled prefix or filtering is disabled.
  [[nodiscard]] bool accepts(std::string_view event) const noexcept {
    return !prefixes_ || std::ranges::any_of(*prefixes_, [&](const auto& prefix) {
      return event.starts_with(prefix);
    });
  }
};

/// Carries selection with delivery across adapters while producers retain payload and error policy.
template <class Payload>
class CompileTraceSink final {
  /// Filters normal event names before delivery.
  CompileTraceSelection selection_;
  /// Receives a borrowed event name and a payload of the producer's chosen type.
  std::function<void(std::string_view, Payload)> delivery_;

public:
  /// Create a disconnected sink that accepts no events.
  CompileTraceSink() = default;

  /// Attach a compatible callable with unrestricted event selection.
  template <class F>
    requires(!std::same_as<std::remove_cvref_t<F>, CompileTraceSink> &&
             std::is_invocable_r_v<void, F&, std::string_view, Payload>)
  CompileTraceSink(F&& delivery) : delivery_(std::forward<F>(delivery)) {}

  /// Pair the supplied event selection with its typed delivery callback.
  template <class F>
    requires std::is_invocable_r_v<void, F&, std::string_view, Payload>
  CompileTraceSink(CompileTraceSelection selection, F&& delivery)
      : selection_(std::move(selection)), delivery_(std::forward<F>(delivery)) {}

  /// Check that delivery is installed independently of any selected prefix.
  [[nodiscard]] explicit operator bool() const noexcept { return bool(delivery_); }

  /// Require both a delivery callback and a matching event name.
  [[nodiscard]] bool accepts(std::string_view event) const noexcept {
    return delivery_ && selection_.accepts(event);
  }

  /// Borrow the selection to propagate it through another adapter.
  [[nodiscard]] const CompileTraceSelection& selection() const noexcept { return selection_; }

  /// Deliver selected events and pass an empty setup-failure event through regardless of prefixes.
  void operator()(std::string_view event, Payload payload) const {
    // Empty event is the once-only setup-failure channel and bypasses filtering.
    if (delivery_ && (event.empty() || selection_.accepts(event)))
      delivery_(event, payload);
  }
};
}  // namespace mmltk::backend::data
