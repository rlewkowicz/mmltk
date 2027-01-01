#pragma once
#include <exception>
#include <string_view>

namespace mmltk::common::types {
/// Borrow the standard exception's message or the matching absent or nonstandard fallback. Keep the
/// exception and fallback storage alive while using the view.
[[nodiscard]] inline std::string_view exception_message(const std::exception_ptr& failure,
                                                        std::string_view absent,
                                                        std::string_view nonstandard) noexcept {
  try {
    if (failure)
      std::rethrow_exception(failure);
  } catch (const std::exception& error) {
    return error.what();
  } catch (...) {
    return nonstandard;
  }
  return absent;
}
}  // namespace mmltk::common::types
