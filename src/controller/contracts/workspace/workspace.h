#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::controller::contracts {
/// Maximum byte length of a workspace resource name.
inline constexpr std::size_t kWorkspaceResourceCapacity = 256U;
/// Maximum byte length of a revisioned workspace path.
inline constexpr std::size_t kWorkspacePathCapacity = 1024U;

namespace detail {
/// Require nonempty text without ASCII control bytes or DEL.
[[nodiscard]] constexpr bool workspace_text_valid(const std::string_view value) noexcept {
  return !value.empty() && std::ranges::all_of(value, [](const unsigned char character) {
    return character >= 0x20U && character != 0x7FU;
  });
}

/// Check nonzero revision, valid text length and zero-filled unused storage.
template <std::size_t Capacity>
[[nodiscard]] constexpr bool workspace_storage_valid(const std::array<char, Capacity>& storage,
                                                     const std::uint16_t size,
                                                     const std::uint64_t revision) noexcept {
  return size != 0U && size <= storage.size() && revision != 0U &&
         workspace_text_valid({storage.data(), size}) &&
         std::ranges::all_of(storage.begin() + static_cast<std::ptrdiff_t>(size), storage.end(),
                             [](const char character) { return character == '\0'; });
}

/// Fixed-capacity workspace text paired with a revision, with no heap allocation.
template <std::size_t Capacity>
struct WorkspaceValue final {
  /// Owned character bytes, zero-filled beyond the active prefix.
  std::array<char, Capacity> storage{};
  /// Length of the active text in bytes.
  std::uint16_t size = 0U;
  /// Nonzero version associated with this resource or path.
  std::uint64_t revision = 0U;

  /// Validate the text, unused tail and revision together.
  [[nodiscard]] bool valid() const noexcept {
    return workspace_storage_valid(storage, size, revision);
  }

  /// Borrow the active prefix while the value remains alive and unchanged, or return an empty view
  /// if invalid.
  [[nodiscard]] std::string_view view() const noexcept {
    return valid() ? std::string_view{storage.data(), size} : std::string_view{};
  }

  /// Copy acceptable text and a positive revision, returning an empty invalid value on failure.
  [[nodiscard]] static WorkspaceValue From(const std::string_view value,
                                           const std::uint64_t revision) noexcept {
    WorkspaceValue result{};
    if (value.size() > result.storage.size() || !workspace_text_valid(value) || revision == 0U)
      return result;
    result.size = static_cast<std::uint16_t>(value.size());
    std::copy_n(value.data(), result.size, result.storage.data());
    result.revision = revision;
    return result;
  }

  /// Compare the complete storage, text length and revision in that order.
  auto operator<=>(const WorkspaceValue&) const = default;
};
}  // namespace detail

/// Revisioned resource identifier with the workspace name budget.
using WorkspaceResource = detail::WorkspaceValue<kWorkspaceResourceCapacity>;
/// Revisioned path with the larger workspace path budget.
using WorkspacePath = detail::WorkspaceValue<kWorkspacePathCapacity>;

namespace detail {
/// Expose reflected storage, length and revision for bounded resource identifiers.
MMLTK_REFLECT_FIELDS(WorkspaceValue<kWorkspaceResourceCapacity>)
/// Supply field metadata for the path-capacity specialization of workspace text.
MMLTK_REFLECT_FIELDS(WorkspaceValue<kWorkspacePathCapacity>)
}  // namespace detail
}  // namespace mmltk::controller::contracts
