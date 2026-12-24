/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_webgpu_WorkspaceTrace_h
#define mozilla_webgpu_WorkspaceTrace_h

#include <cerrno>
#include <cinttypes>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

#include "mozilla/TimeStamp.h"

namespace mozilla::webgpu {

inline bool WorkspaceTraceEnabled() {
  static const bool enabled = [] {
    const char* const destination = std::getenv("MMLTK_GUI_TRACE_FILE");
    return destination && destination[0];
  }();
  return enabled;
}

template <class Format>
void TraceWorkspace(Format&& aFormat) {
  if (!WorkspaceTraceEnabled()) return;
  // Collect timestamps and format only when explicitly enabled. One write
  // keeps processes from interleaving fields within a diagnostic record.
  char line[1024];
  const int length = aFormat(line, sizeof(line));
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(line)) return;
  ssize_t written;
  do {
    written = ::write(STDERR_FILENO, line, static_cast<size_t>(length));
  } while (written < 0 && errno == EINTR);
}

inline void TraceWorkspaceFrame(
    const char* aPhase, uint64_t aSurfaceHigh, uint64_t aSurfaceLow,
    uint64_t aLayer, uint32_t aSlot, uint64_t aSession, uint64_t aSequence,
    uint64_t aPresentation, uint64_t aTransfer, uint32_t aWidth,
    uint32_t aHeight, uint64_t aSourceHigh, uint64_t aSourceLow,
    bool aDirect, bool aCopyComplete) {
  TraceWorkspace([&](char* line, size_t capacity) {
    return std::snprintf(
        line, capacity,
        "{\"event\":\"firefox.workspace.%s\",\"surface\":\"%016" PRIx64
        "%016" PRIx64 "\",\"layer\":%" PRIu64
        ",\"slot\":%" PRIu32 ",\"content_session\":%" PRIu64
        ",\"content_sequence\":%" PRIu64
        ",\"presentation_revision\":%" PRIu64
        ",\"transfer_sequence\":%" PRIu64
        ",\"content_width\":%" PRIu32 ",\"content_height\":%" PRIu32
        ",\"source\":\"%016" PRIx64 "%016" PRIx64
        "\",\"direct_sampling\":%s,\"copy_complete\":%s,\"monotonic_ns\":%" PRIu64 "}\n",
        aPhase, aSurfaceHigh, aSurfaceLow, aLayer, aSlot, aSession, aSequence,
        aPresentation, aTransfer, aWidth, aHeight, aSourceHigh, aSourceLow,
        aDirect ? "true" : "false", aCopyComplete ? "true" : "false",
        TimeStamp::Now().RawClockMonotonicNanosecondsSinceBoot());
  });
}

}  // namespace mozilla::webgpu

#endif
