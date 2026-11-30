#pragma once
#include <cstdint>
#if !defined(__CUDACC__)
#include "src/frameworks/reflection/reflection_metadata.h"
#endif
namespace mmltk::backend::ml::runtime {
enum class AnalysisTerminal : std::uint8_t {
 Completed,
 Refused,
 InvalidInput,
 Cancelled,
 DependencyFailure,
 ExecutionFailure,
};
#if !defined(__CUDACC__)
MMLTK_REFLECT_ENUM(AnalysisTerminal)
#endif
}  // namespace mmltk::backend::ml::runtime
