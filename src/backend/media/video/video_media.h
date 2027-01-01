#pragma once
#include <cstdint>
#include <memory>
#include <optional>

namespace mmltk::backend::media::video {
/// Preserves original video timing independently of any floating-point presentation time.
struct VideoTiming final {
  /// Optional best-effort presentation timestamp in source time-base ticks.
  std::optional<std::int64_t> pts;
  /// Frame duration in source ticks, with zero indicating no supplied duration.
  std::int64_t duration = 0;
  /// Numerator of the number of seconds represented by one timestamp tick.
  int time_base_numerator = 0;
  /// Denominator of the source timestamp scale.
  int time_base_denominator = 1;
};
class VideoFileSink;

/// Oriented image geometry and rate with independently retained timing and audio declarations.
class VideoMediaInfo final {
public:
  struct State;
  /// Displayed width in pixels after applying the stream orientation.
  std::uint32_t width = 0;
  /// Displayed height in pixels after applying the stream orientation.
  std::uint32_t height = 0;
  /// Frame count in the reported video rate fraction.
  int rate_numerator = 0;
  /// Seconds represented by the reported video rate fraction.
  int rate_denominator = 1;

private:
  /// Shared immutable audio and timing facts retained independently of the decoder.
  std::shared_ptr<const State> state_;
  friend class VideoFileSource;
  friend class VideoFileSink;
};

/// Retains one demuxed audio packet for forwarding without transcoding.
class VideoAudioPacket final {
public:
  struct State;

private:
  /// Shared immutable packet ownership allowing copies to outlive the source callback.
  std::shared_ptr<const State> state_;
  friend class VideoFileSource;
  friend class VideoFileSink;
};
}  // namespace mmltk::backend::media::video
