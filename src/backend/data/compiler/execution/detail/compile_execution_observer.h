#pragma once
#include <concepts>
#include <functional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mmltk::backend::data::detail {
struct CompileExecutionSnapshot;

/// Select which diagnostics an execution should collect independently of admission policy.
struct CompileExecutionObservationDemand {
  /// Accumulate scheduler cost counters and timing measurements.
  bool aggregates = false;
  /// Enable complete point-in-time execution observations.
  bool snapshots = false;
  /// Report refusals caused by a lack of scheduler records.
  bool record_rejections = false;
  /// Report unsuccessful requests to retain successor work.
  bool continuation_rejections = false;
  /// Include evidence for individual resource reservation decisions.
  bool reservations = false;
  /// Request a final observation when execution retires.
  bool retired = false;

  /// Test whether any observation has been requested.
  [[nodiscard]] bool any() const noexcept {
    return aggregates || snapshots || record_rejections || continuation_rejections ||
           reservations || retired;
  }

  /// Determine whether to retain individual admission decisions for the requested diagnostics.
  [[nodiscard]] bool detailed_demands() const noexcept {
    return snapshots || record_rejections || continuation_rejections || reservations;
  }

  /// Enable every supported observation category.
  [[nodiscard]] static constexpr CompileExecutionObservationDemand all() noexcept {
    return {true, true, true, true, true, true};
  }
};

/// Pair an immutable collection policy with a snapshot consumer.
class CompileExecutionObserver final {
  /// Keep the effective observation flags, cleared for an empty callback.
  CompileExecutionObservationDemand demand_{};
  /// Deliver named observations using borrowed snapshot data.
  std::function<void(std::string_view, const CompileExecutionSnapshot&)> delivery_;

public:
  /// Disable collection and delivery by default.
  CompileExecutionObserver() = default;

  /// Enable every diagnostic category for the supplied consumer.
  template <class F>
    requires(!std::same_as<std::remove_cvref_t<F>, CompileExecutionObserver> &&
             std::is_invocable_r_v<void, F&, std::string_view, const CompileExecutionSnapshot&>)
  CompileExecutionObserver(F&& delivery)
      : CompileExecutionObserver(CompileExecutionObservationDemand::all(),
                                 std::forward<F>(delivery)) {}

  /// Select specific diagnostics and disable them if the supplied consumer is empty.
  template <class F>
    requires std::is_invocable_r_v<void, F&, std::string_view, const CompileExecutionSnapshot&>
  CompileExecutionObserver(CompileExecutionObservationDemand demand, F&& delivery)
      : demand_(demand), delivery_(std::forward<F>(delivery)) {
    if (!delivery_)
      demand_ = {};
  }

  /// Require both an installed consumer and at least one enabled category.
  [[nodiscard]] explicit operator bool() const noexcept { return delivery_ && demand_.any(); }

  /// Borrow the effective flags to avoid unnecessary diagnostic work.
  [[nodiscard]] const CompileExecutionObservationDemand& demand() const noexcept { return demand_; }

  /// Invoke the installed consumer synchronously with the event name and snapshot.
  void operator()(std::string_view event, const CompileExecutionSnapshot& value) const {
    if (delivery_)
      delivery_(event, value);
  }
};
}  // namespace mmltk::backend::data::detail
