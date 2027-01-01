#pragma once
#include <compare>
#include <cstdint>

namespace mmltk::common::types {
/// Keep identifiers from different tag domains distinct while retaining an unsigned 64-bit
/// representation.
template <typename Tag>
class StrongId final {
public:
  /// Construct the absent identifier with value zero.
  constexpr StrongId() noexcept = default;

  /// Wrap the supplied numeric identity explicitly, preserving zero as the absent value.
  explicit constexpr StrongId(const std::uint64_t value) noexcept : value_(value) {}

  /// Return the underlying number for serialization or communication across a boundary.
  [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

  /// Test whether this identifier has a nonzero value.
  [[nodiscard]] explicit constexpr operator bool() const noexcept { return value_ != 0U; }

  /// Order and compare identifiers with the same tag by numeric value.
  auto operator<=>(const StrongId&) const = default;

private:
  /// Stored unsigned identity, initialized to the reserved zero value.
  std::uint64_t value_ = 0U;
};
}  // namespace mmltk::common::types
