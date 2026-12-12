#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <sched.h>
#include <span>
#include "src/frameworks/reflection/reflection_metadata.h"

namespace mmltk::common::system {
// Dense values index the CPU assignment and identify roles in placement packets and observations.
enum class CaptureWorkerRole : std::uint8_t { Readiness = 0, Writer0 = 1, Writer1 = 2, Writer2 = 3 };
MMLTK_REFLECT_ENUM(CaptureWorkerRole)

inline constexpr auto capture_worker_roles = [] consteval {
 constexpr auto entries = frameworks::reflection::enum_entries<CaptureWorkerRole>();
 std::array<CaptureWorkerRole, entries.size()> roles{};
 for (std::size_t i = 0; i < entries.size(); ++i) {
  if (static_cast<std::size_t>(entries[i].value) != i) throw "capture role ordinals must be dense";
  roles[i] = entries[i].value;
 }
 return roles;
}();
static_assert(capture_worker_roles.front() == CaptureWorkerRole::Readiness);
inline constexpr auto capture_writer_roles = std::span{capture_worker_roles}.subspan<1>();

struct CaptureWorkerScheduling final {
 int policy;
 int priority;
};
inline constexpr CaptureWorkerScheduling capture_worker_scheduling{SCHED_RR, 10};
}  // namespace mmltk::common::system
