#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <string>

namespace mmltk::backend::media::live {
/// Select the comparison workload's entry point after graph parity and timing checks.
enum class LiveDispatchComparison : std::uint8_t {
  /// Use device dispatch only when qualified and no slower than the matched host graph.
  Automatic,
  /// Force the matched host entry point for comparison under fixed resize settings.
  Host,
  /// Choose the parity-checked device entry point for comparison even if its timings are slower.
  Device
};
MMLTK_REFLECT_ENUM(LiveDispatchComparison)
/// Report the qualification result separately from any comparison override.
enum class LiveQualification : std::uint8_t {
  /// No usable matched dispatch comparison was established for this source.
  Unsupported,
  /// Device output matched and aggregate launch timing did not exceed the host result.
  Matched,
  /// Device output matched but aggregate timing exceeded that of the host graph.
  Slower,
  /// The selected device output fingerprint differed from the matched host result.
  ParityFailure
};
MMLTK_REFLECT_ENUM(LiveQualification)

/// Describe resize choices, qualification and actual dispatch for a Live execution.
struct LiveDispatch final {
  /// Preserve the device comparison outcome independently of the selected entry point.
  LiveQualification qualification{};
  /// Use nearest-neighbor sampling when set and bilinear sampling otherwise.
  bool nearest{};
  /// Group compatible crop transforms into shared resize launches when set.
  bool combined{};
  /// Require a compared publisher and a source permitting independent retirement.
  bool device_eligible{};
  /// Identify an execution actually launched through device publication.
  bool device_launched{};
  /// Explain an unavailable or overridden dispatch path in bounded display text.
  MMLTK_MAX_NAME_BYTES std::string reason{};
  /// Compare qualification, transform choices, dispatch evidence and explanation.
  bool operator==(const LiveDispatch&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDispatch)
}  // namespace mmltk::backend::media::live
