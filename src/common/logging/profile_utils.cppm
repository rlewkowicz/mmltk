module;
#include <cstdint>
/// Opt-in elapsed-time and numeric profiling with scoped NVTX timeline annotations.
export module mmltk.common.logging.profile_utils;

export namespace mmltk::common::logging {
/// Opaque ARGB range color with only the red channel at full intensity.
inline constexpr std::uint32_t nvtx_color_red = 0xFFFF0000U;
/// Opaque green timeline marker with no red or blue component.
inline constexpr std::uint32_t nvtx_color_green = 0xFF00FF00U;
/// Opaque blue ARGB used for ranges such as packed-mask encoding.
inline constexpr std::uint32_t nvtx_color_blue = 0xFF0000FFU;
/// Opaque yellow for distinguishing ranges such as dense mask intersection.
inline constexpr std::uint32_t nvtx_color_yellow = 0xFFFFFF00U;
/// Opaque orange used when tracing staged prediction encoding.
inline constexpr std::uint32_t nvtx_color_orange = 0xFFFFA500U;
/// Opaque ARGB range color with red and blue channels both set to 128.
inline constexpr std::uint32_t nvtx_color_purple = 0xFF800080U;
/// Opaque cyan produced by full green and blue channels.
inline constexpr std::uint32_t nvtx_color_cyan = 0xFF00FFFFU;
/// Opaque magenta combining full red and blue at maximum alpha.
inline constexpr std::uint32_t nvtx_color_magenta = 0xFFFF00FFU;

/// Measure a lexical scope as one profile call when profiling is enabled at entry.
class ScopedProfile final {
public:
  /// Borrow a null-terminated metric name that must survive until scope exit.
  explicit ScopedProfile(const char* name) noexcept;
  /// Record one elapsed duration for an active scope, including exits during unwinding.
  ~ScopedProfile();
  /// Keep a single recorder for each entered timing scope.
  ScopedProfile(const ScopedProfile&) = delete;
  /// Prevent an assignment from replacing an in-progress interval.
  ScopedProfile& operator=(const ScopedProfile&) = delete;

private:
  /// Borrowed label consumed when recording the completed duration.
  const char* name_ = nullptr;
  /// Steady-clock nanoseconds captured on entry to an enabled scope.
  std::uint64_t start_ns_ = 0U;
  /// Remember whether timing began even if profiling is enabled later.
  bool active_ = false;
};

/// Balance a per-thread NVTX range around a scope when profiling is enabled.
class ScopedNvtxRange final {
public:
  /// Push an ASCII-labeled range in the supplied packed ARGB color on the current thread when
  /// enabled.
  ScopedNvtxRange(const char* name, std::uint32_t color) noexcept;
  /// Destroy on the entering thread to pop its active NVTX range.
  ~ScopedNvtxRange();
  /// Prevent a copy from popping an additional NVTX stack entry.
  ScopedNvtxRange(const ScopedNvtxRange&) = delete;
  /// Preserve the pairing between the original push and the eventual pop.
  ScopedNvtxRange& operator=(const ScopedNvtxRange&) = delete;

private:
  /// Track whether this instance owes a range pop on scope exit.
  bool active_ = false;
};

/// Report runtime opt-in, always returning false in builds without profiling support.
[[nodiscard]] bool profile_enabled() noexcept;
/// Enable profiling for subsequent operations when support was compiled in.
void profile_enable() noexcept;
/// Record one unsigned delta as a sample contributing to the named metric's total and extrema.
void profile_add_value(const char* name, std::uint64_t delta);
/// Record an absolute sample as the latest value while retaining prior samples for aggregate
/// statistics.
void profile_set_value(const char* name, std::uint64_t value);
/// Record one externally measured call duration in nanoseconds under the supplied name.
void profile_record_duration_ns(const char* name, std::uint64_t elapsed_ns);
/// Set the optional prefix for the process-wide overall aggregate.
void profile_set_process_label(const char* label);
/// Group subsequent iteration snapshots under the supplied label or unnamed when empty.
void profile_set_run_label(const char* label);
/// Discard the unfinished iteration and restart timing without disturbing captured runs.
void profile_reset_iteration();
/// Close the current interval, retaining nonempty measurements under the supplied label or current
/// run name.
void profile_capture_iteration(const char* label);
/// Attempt a single log write for an enabled session, including pending metrics. Later flushes do
/// nothing.
void profile_flush();
}  // namespace mmltk::common::logging
