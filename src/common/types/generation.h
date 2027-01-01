#pragma once
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>

namespace mmltk::common::types {
/// Return the current identity plus a positive step, throwing on a zero step or unsigned overflow.
[[nodiscard]] inline std::uint64_t advance_monotonic_identity(const std::uint64_t current,
                                                              const std::uint64_t step = 1U) {
  if (step == 0U || current > std::numeric_limits<std::uint64_t>::max() - step)
    throw std::overflow_error("monotonic identity exhausted");
  return current + step;
}

/// Return the current nonzero identity and add the step, rejecting zero identities and overflow. A
/// zero step leaves the counter unchanged.
[[nodiscard]] inline std::uint64_t take_monotonic_identity(std::uint64_t& next,
                                                           const std::uint64_t step = 1U) {
  if (next == 0U || next > std::numeric_limits<std::uint64_t>::max() - step)
    throw std::overflow_error("monotonic identity exhausted");
  const std::uint64_t result = next;
  next += step;
  return result;
}

/// Return the next generation only when the requested number of later values will remain available.
[[nodiscard]] constexpr std::optional<std::uint64_t> next_generation(
    std::uint64_t frontier, std::uint64_t reserve_after = 0U) noexcept {
  if (std::numeric_limits<std::uint64_t>::max() - frontier <= reserve_after)
    return std::nullopt;
  return frontier + 1U;
}

/// Atomically increment and return the prior value when it meets the minimum and can advance.
/// Relaxed ordering provides no publication guarantee.
[[nodiscard]] inline std::optional<std::uint64_t> try_increment_identity(
    std::atomic<std::uint64_t>& counter, const std::uint64_t minimum) noexcept {
  auto current = counter.load(std::memory_order_relaxed);
  while (current >= minimum && current != std::numeric_limits<std::uint64_t>::max()) {
    if (counter.compare_exchange_weak(current, current + 1U, std::memory_order_relaxed,
                                      std::memory_order_relaxed))
      return current;
  }
  return std::nullopt;
}

/// Advance the generation in place or return false without wrapping at the maximum value.
[[nodiscard]] constexpr bool advance_generation(std::uint64_t& generation) noexcept {
  const auto next = next_generation(generation);
  if (!next)
    return false;
  generation = *next;
  return true;
}
}  // namespace mmltk::common::types
