#pragma once
#include <array>
#include <cstddef>
#include <string_view>

namespace mmltk::controller::services {
/// Owned path bytes passed between settings workers while filesystem objects stay local to store
/// calls.
class SettingsLocation final {
public:
  /// Retain up to 512 path bytes without requiring a trailing null.
  static constexpr std::size_t kCapacity = 512U;

  /// Copy a nonempty path within capacity or leave the location invalid.
  explicit SettingsLocation(const std::string_view value) noexcept {
    if (value.empty() || value.size() > kCapacity)
      return;
    for (std::size_t index = 0U; index != value.size(); ++index)
      bytes_[index] = value[index];
    size_ = value.size();
  }

  /// Check whether a path was accepted at construction.
  [[nodiscard]] bool valid() const noexcept { return size_ != 0U; }

  /// Borrow the retained bytes for the location’s lifetime.
  [[nodiscard]] std::string_view value() const noexcept { return {bytes_.data(), size_}; }

private:
  /// Inline storage avoiding dependencies on caller-owned path objects.
  std::array<char, kCapacity> bytes_{};
  /// Number of valid path bytes, zero for an invalid location.
  std::size_t size_ = 0U;
};
}  // namespace mmltk::controller::services
