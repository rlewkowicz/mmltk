/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_widget_WorkspacePresentationClock_h
#define mozilla_widget_WorkspacePresentationClock_h

#include <stdint.h>
#include <time.h>
#include <limits>
#include <optional>

namespace mozilla::widget {

struct WorkspacePresentationTime {
  uint64_t ns;
  bool estimated;
};

// The native capture clock is CLOCK_MONOTONIC. A RAW compositor timestamp
// needs a fresh local clock correlation: its epoch and rate may differ.
// Bound the clock-read interval to the protocol's recommended 1 ms precision.
// Unknown clocks and failed/ambiguous observations remain unavailable.
template <typename ReadClock = decltype(&clock_gettime)>
std::optional<WorkspacePresentationTime> WorkspacePresentationTimestamp(
    int64_t aClock, uint64_t aSeconds, uint32_t aNsec,
    ReadClock aReadClock = &clock_gettime) {
  constexpr uint64_t second = 1000000000;
  if (aNsec >= second ||
      aSeconds > (std::numeric_limits<uint64_t>::max() - aNsec) / second) {
    return std::nullopt;
  }
  const uint64_t stamp = aSeconds * second + aNsec;
  if (aClock == CLOCK_MONOTONIC) return WorkspacePresentationTime{stamp, false};
  if (aClock != CLOCK_MONOTONIC_RAW) return std::nullopt;

  const auto read = [&](clockid_t aId) -> std::optional<uint64_t> {
    timespec value{};
    if (aReadClock(aId, &value) != 0 || value.tv_sec < 0 ||
        value.tv_nsec < 0 || uint64_t(value.tv_nsec) >= second ||
        uint64_t(value.tv_sec) >
            (std::numeric_limits<uint64_t>::max() - uint64_t(value.tv_nsec)) / second) {
      return std::nullopt;
    }
    return uint64_t(value.tv_sec) * second + uint64_t(value.tv_nsec);
  };
  const auto before = read(CLOCK_MONOTONIC);
  const auto raw = read(CLOCK_MONOTONIC_RAW);
  const auto after = read(CLOCK_MONOTONIC);
  if (!before || !raw || !after || *after < *before ||
      *after - *before > 1000000 || stamp > *raw) {
    return std::nullopt;
  }
  const uint64_t midpoint = *before + (*after - *before) / 2;
  const uint64_t age = *raw - stamp;
  if (age > midpoint) return std::nullopt;
  return WorkspacePresentationTime{midpoint - age, true};
}

}  // namespace mozilla::widget

#endif
