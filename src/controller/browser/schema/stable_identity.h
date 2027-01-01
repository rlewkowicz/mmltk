#pragma once
#include <cstdint>
#include <string_view>
#include "common/types/stable_identity.h"

namespace mmltk::controller::browser {
/// Derive a nonzero identity from the owner spelling, appending a dot and the member spelling when
/// supplied.
[[nodiscard]] constexpr std::uint64_t application_stable_id(
    const std::string_view owner, const std::string_view member = {}) noexcept {
  std::uint64_t value = mmltk::common::types::append(mmltk::common::types::kOffset, owner);
  if (!member.empty()) {
    value = mmltk::common::types::append_byte(value, static_cast<unsigned char>('.'));
    value = mmltk::common::types::append(value, member);
  }
  return mmltk::common::types::nonzero(value);
}

/// Extend an endpoint identity with the exact field spelling and reserve zero for missing
/// identities.
[[nodiscard]] constexpr std::uint64_t application_field_stable_id(
    const std::uint64_t endpoint, const std::string_view field) noexcept {
  return mmltk::common::types::nonzero(mmltk::common::types::append(endpoint, field));
}
}  // namespace mmltk::controller::browser
