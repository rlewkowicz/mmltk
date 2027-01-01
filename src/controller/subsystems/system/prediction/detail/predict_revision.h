#pragma once
#include <cstdint>
#include "common/types/generation.h"
#include <optional>
#include "controller/contracts/application_boundary.h"

namespace mmltk::controller::detail {
/// Budgets prediction revisions for cancellation, termination, pending frames and possible
/// retirement failure. Two completed frame observations can remain outstanding. Repeated stop
/// requests consume no more revisions.
class PredictRevision final {
public:
  /// Reserves five subsequent observations or rejects admission on revision exhaustion.
  [[nodiscard]] static std::uint64_t Admit(const std::uint64_t current) {
    const auto next = common::types::next_generation(current, 5U);
    if (!next)
      throw contracts::FailedError("prediction observation revision exhausted");
    return *next;
  }

  /// Skips replaceable progress when the remaining mandatory revisions would be consumed.
  [[nodiscard]] static constexpr std::optional<std::uint64_t> Progress(
      const std::uint64_t current, const bool cancellation_requested) noexcept {
    return common::types::next_generation(current, cancellation_requested ? 4U : 5U);
  }

  /// Reserves four later observations when recording the first cancellation request.
  [[nodiscard]] static constexpr std::optional<std::uint64_t> Cancel(
      const std::uint64_t current) noexcept {
    return common::types::next_generation(current, 4U);
  }

  /// Allows two outstanding frame observations and a failure after the terminal revision.
  [[nodiscard]] static constexpr std::optional<std::uint64_t> Complete(
      const std::uint64_t current) noexcept {
    return common::types::next_generation(current, 3U);
  }

  /// Advances frame visibility while preserving outstanding operation and retirement observations.
  [[nodiscard]] static constexpr std::optional<std::uint64_t> Frame(
      const std::uint64_t current, const bool active, const bool cancellation_requested) noexcept {
    return active ? Progress(current, cancellation_requested)
                  : common::types::next_generation(current, 1U);
  }

  /// Consumes the next available revision for failure without reserving further transitions.
  [[nodiscard]] static constexpr std::optional<std::uint64_t> Fail(
      const std::uint64_t current) noexcept {
    return common::types::next_generation(current, 0U);
  }
};
}  // namespace mmltk::controller::detail
