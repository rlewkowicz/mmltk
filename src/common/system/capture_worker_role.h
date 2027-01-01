#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <sched.h>
#include <span>
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::common::system {
/// Dense role ordinals index reserved worker CPUs and identify the same workers in supervisor
/// packets.
enum class CaptureWorkerRole : std::uint8_t {
  /// Own stream admission, process monitoring and retirement.
  Readiness = 0,
  /// Assign the first USB writer lane to its dedicated worker core.
  Writer0 = 1,
  /// Identify the second independently placed USB writer lane.
  Writer1 = 2,
  /// Reserve the final worker slot for the third USB writer lane.
  Writer2 = 3
};
MMLTK_REFLECT_ENUM(CaptureWorkerRole)
static_assert(frameworks::reflection::enum_values_match_positions<CaptureWorkerRole>(),
              "capture role ordinals must be dense");
/// All admitted roles in CPU assignment order, beginning with the readiness owner.
inline constexpr auto capture_worker_roles = [] consteval {
  constexpr auto entries = frameworks::reflection::enum_entries<CaptureWorkerRole>();
  std::array<CaptureWorkerRole, entries.size()> roles{};
  for (std::size_t i = 0; i < entries.size(); ++i)
    roles[i] = entries[i].value;
  return roles;
}();
static_assert(capture_worker_roles.front() == CaptureWorkerRole::Readiness);
/// Borrow the writer-only suffix, indexed from zero by USB lane.
inline constexpr auto capture_writer_roles = std::span{capture_worker_roles}.subspan<1>();

/// Describe the USB video function accompanying a capture registration. The supervisor can check an
/// opened V4L2 device alongside the streaming usbfs descriptor.
struct CaptureUsbFunction final {
  /// V4L2 selection descriptor in the readiness peer at entry, otherwise minus one.
  int selected_video_fd = -1;
  /// USB interface number for video control.
  std::uint8_t control{};
  /// USB interface number selected for video streaming.
  std::uint8_t stream{};
  /// Request a supervisor-provided kernel capture session on the direct USB route.
  bool kernel_session{};

  /// Identify a direct USB function by distinct control and streaming interface numbers.
  [[nodiscard]] bool direct() const noexcept { return control != stream; }
};

/// Scheduling contract applied by the worker and checked independently by the supervisor.
struct CaptureWorkerScheduling final {
  /// Linux scheduler policy required for the admitted thread.
  int policy;
  /// Real-time scheduling priority expected for this policy.
  int priority;
};

/// Require round-robin real-time scheduling at priority 10 for capture workers.
inline constexpr CaptureWorkerScheduling capture_worker_scheduling{SCHED_RR, 10};
}  // namespace mmltk::common::system
