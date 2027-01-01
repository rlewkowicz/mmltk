#pragma once
#include "video_media.h"
#include "backend/media/codec_resources.h"
#include <cstdint>
#include <memory>
#include <vector>
extern "C" {
#include <libavformat/avformat.h>
}

namespace mmltk::backend::media::video {
/// Independent source timing and audio descriptions used to initialize synchronized output.
struct VideoMediaInfo::State final {
  /// Owned copy of one audio stream declaration for Matroska remuxing.
  struct Track final {
    /// Input stream index used to route corresponding audio packets.
    int source = -1;
    /// Original stream disposition flags copied to the output track.
    int disposition = 0;
    /// Seconds per source audio timestamp tick.
    AVRational time_base{};
    /// Retained source tags copied into the destination audio stream.
    codec::Owned<AVDictionary, av_dict_free> metadata;
    /// Owned codec parameters including the audio format’s initialization data.
    codec::Owned<AVCodecParameters, avcodec_parameters_free> parameters{avcodec_parameters_alloc()};
  };

  /// Video stream time base used when initializing the output encoder.
  AVRational time_base{};
  /// Input start time in microseconds subtracted from audio and video timestamps, zero if unknown.
  std::int64_t origin_us = 0;
  /// Audio tracks in source order, limited to 64 declarations.
  std::vector<std::unique_ptr<Track>> audio;
};

/// Keeps an FFmpeg packet reference alive independently of demuxer reuse.
struct VideoAudioPacket::State final {
  /// Owned packet retaining the encoded audio bytes and source timestamps.
  codec::Packet packet{av_packet_alloc()};
};
}  // namespace mmltk::backend::media::video
