#pragma once
#include <cstdint>
#if !defined(__CUDACC__)
#include "frameworks/reflection/reflection_metadata.h"
#endif
namespace mmltk::backend::ml::runtime {
/// Classifies the logical outcome of an analysis request separately from device status.
enum class AnalysisTerminal : std::uint8_t {
  /// Indicates issued outputs whose physical completion must still be observed before use.
  Completed,
  /// Declines work without publishing a completion or results.
  Refused,
  /// Rejects malformed request data or inconsistent survivor counts.
  InvalidInput,
  /// Withdraws analysis without publishing its output.
  Cancelled,
  /// Indicates an unmet execution dependency such as missing shared provider ownership.
  DependencyFailure,
  /// Reports a physical failure or an invalid provider completion.
  ExecutionFailure,
};
#if !defined(__CUDACC__)
MMLTK_REFLECT_ENUM(AnalysisTerminal)
#endif
}  // namespace mmltk::backend::ml::runtime
