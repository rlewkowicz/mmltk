#pragma once
#include <string>
#include "frameworks/reflection/reflection_metadata.h"

/// Define the source populations shared by cleanup dispatch and report generation.
namespace mmltk::tools::cleanup {
/// Choose one detector configuration and its source eligibility rules.
enum class CleanupProfile {
  /// Inspect native product sources for repeated implementation patterns.
  cpp,
  /// Inspect Iced Rust and authored Studio sources.
  frontend,
  /// Inspect standalone tooling independently of product sources.
  tools
};
MMLTK_REFLECT_ENUM(CleanupProfile)
/// Enumerate supported profiles in declaration order for multi-profile runs.
inline constexpr auto profiles = frameworks::reflection::enum_entries<CleanupProfile>();

/// Construct the report generator’s option from the registered profile spelling.
[[nodiscard]] inline std::string profile_selector(CleanupProfile profile) {
  return "--" + std::string(frameworks::reflection::enum_name(profile));
}
}  // namespace mmltk::tools::cleanup
