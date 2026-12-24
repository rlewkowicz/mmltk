#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <string>
namespace mmltk::backend::media::live {
enum class LiveDispatchComparison : std::uint8_t { Automatic, Host, Device };
MMLTK_REFLECT_ENUM(LiveDispatchComparison)
enum class LiveQualification : std::uint8_t { Unsupported, Matched, Slower, ParityFailure };
MMLTK_REFLECT_ENUM(LiveQualification)
struct LiveDispatch final {
 LiveQualification qualification{};
 bool nearest{}, combined{}, device_eligible{}, device_launched{};
 MMLTK_MAX_NAME_BYTES std::string reason{};
 bool operator==(const LiveDispatch&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDispatch)
}  // namespace mmltk::backend::media::live
