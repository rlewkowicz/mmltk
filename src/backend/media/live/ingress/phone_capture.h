#pragma once
#include "backend/media/capture/capture_types.h"
#include "backend/media/capture/detail/arrival_rate_limit.h"
#include "live_capture.h"
#include "backend/media/video/video_frame_convert.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <memory>
#include <stop_token>
#include <string>
/// Names the FFmpeg frame whose shared ownership keeps a decoded GPU surface alive.
struct AVFrame;

namespace mmltk::backend::media::live {
class LivePhysicalCudaContext;
struct LiveDataPlaneConfig;

/// Describes the requested oriented source and crop as six consecutive 32-bit values shared with
/// Rust.
struct PhoneView {
  /// Gives the full oriented source dimensions in pixels.
  VisualExtent source{};
  /// Selects a source-space rectangle or an empty region for the raw camera.
  VisualRegion crop{};
  /// Compare source dimensions and crop coordinates before requesting a view change.
  bool operator==(const PhoneView&) const = default;
};

/// Matches the C-compatible metadata accompanying one compressed phone access unit.
struct PhoneInfo {
  /// Measures elapsed receiver queue time in nanoseconds.
  std::uint64_t age_ns{};
  /// Counts dropped access units reported by the phone receiver.
  std::uint64_t drops{};
  /// Specifies clockwise rotation in quarter turns.
  std::uint32_t rotation{};
  /// Reports the announced frame cadence in frames per second.
  std::uint32_t fps{};
  /// Requests decoder flushing before this access unit is submitted.
  std::uint32_t restart{};
  /// Describes the oriented source and any crop represented by this transmission.
  PhoneView view{};
};

// The Rust view is [source width, source height, x, y, width, height].
static_assert(std::is_standard_layout_v<PhoneView> && std::is_trivially_copyable_v<PhoneView> &&
              sizeof(PhoneView) == 24 && alignof(PhoneView) == 4);
static_assert(offsetof(PhoneView, source) == 0 && offsetof(PhoneView, crop) == 8);
static_assert(offsetof(VisualExtent, width) == 0 && offsetof(VisualExtent, height) == 4);
static_assert(offsetof(VisualRegion, x) == 0 && offsetof(VisualRegion, y) == 4 &&
              offsetof(VisualRegion, width) == 8 && offsetof(VisualRegion, height) == 12);
static_assert(std::is_standard_layout_v<PhoneInfo> && std::is_trivially_copyable_v<PhoneInfo> &&
              sizeof(PhoneInfo) == 56 && alignof(PhoneInfo) == 8);
static_assert(offsetof(PhoneInfo, age_ns) == 0 && offsetof(PhoneInfo, drops) == 8 &&
              offsetof(PhoneInfo, rotation) == 16 && offsetof(PhoneInfo, fps) == 20 &&
              offsetof(PhoneInfo, restart) == 24 && offsetof(PhoneInfo, view) == 28);
/// Reserves 256 bytes including the terminator for pairing text or an endpoint error.
inline constexpr std::size_t kPhoneMessageCapacity = 256;
/// Reserves 65 bytes for a 64-character fingerprint and terminator.
inline constexpr std::size_t kPhoneFingerprintCapacity = 65;
/// Allows two concurrent GPU conversions in addition to decoder, mailbox and consumer ownership.
inline constexpr unsigned kPhoneConversions = 2;

/// Keeps a decoded NV12 picture and its source-coordinate mapping available for asynchronous
/// conversion.
struct PhonePicture {
  /// Pins the FFmpeg CUDA frame until all submitted conversions have settled.
  std::shared_ptr<AVFrame> surface;
  /// Borrows decoded planes and carries their color interpretation and rotation.
  video::VideoColorConversion color{};
  /// Gives encoded pixel dimensions after applying orientation.
  VisualExtent encoded{};
  /// Preserves Live source coordinates within receiver capacity across adaptive encoding changes.
  VisualExtent extent{};
  /// Identifies the source rectangle already cropped by the sender, empty for a full image.
  VisualRegion transmitted{};
  /// Associates the decoded frame with its original receipt time and source order.
  capture::SourceArrival arrival{};
  /// Borrows the event signaling completion of hardware decode.
  cudaEvent_t ready{};
  /// Map a valid crop back to NV12 pixels and queue packed conversion at the supplied byte pitch,
  /// requiring an exact match for sender-cropped input.
  [[nodiscard]] cudaError_t convert(VisualRegion, std::uint8_t*, std::size_t pitch, cudaStream_t,
                                    frameworks::gpu::SourceChannels) const;
};

/// Receives compressed phone video and publishes the newest hardware-decoded image across
/// reconnects.
class PhoneCapture final {
public:
  /// Classifies the outcome of one nonblocking ingestion drain.
  enum class Result {
    /// Indicates no available picture or one skipped by the rate limiter.
    Idle,
    /// Makes a newly admitted decoded picture available for conversion.
    Frame,
    /// Reports a connection boundary before exposing a replacement picture.
    Disconnected
  };
  /// Wakes the ingestion owner using a caller-retained opaque context without throwing.
  using Wake = void (*)(std::uintptr_t) noexcept;
  /// Start the receiver and decoder on the selected GPU, borrowing configuration and notification
  /// targets through worker shutdown.
  PhoneCapture(const LiveDataPlaneConfig&, LivePhysicalCudaContext, Wake, std::uintptr_t,
               capture::SourceArrivalListener);
  /// Stop phone decoding and release the receiver endpoint.
  ~PhoneCapture();
  /// Keep the endpoint and decode thread under one owner.
  PhoneCapture(const PhoneCapture&) = delete;
  /// Prevent replacement of an endpoint still delivering wake notifications.
  PhoneCapture& operator=(const PhoneCapture&) = delete;
  /// Wake and join the decoder before closing the receiver, tolerating repeated closure.
  void close() noexcept;
  /// Reconfigure arrival admission against the current negotiated rate.
  void set_rate_cap(capture::SourceRate);
  /// Request raw camera for previews or full source and send only changed crop selections.
  void request_view(const LiveFrameGeometry&);
  /// Report a disconnect before any reconnect picture, advance freshness before rate limiting and
  /// rethrow decoder failure.
  [[nodiscard]] Result next();

  /// Borrow the admitted picture until the next drain, retaining its surface separately for queued
  /// conversion.
  [[nodiscard]] const PhonePicture& picture() const noexcept { return picture_; }

  /// Borrow the endpoint's pairing text for this owner's lifetime.
  [[nodiscard]] const std::string& pairing() const noexcept { return pairing_; }

  /// Borrow the receiver fingerprint advertised with the active pairing.
  [[nodiscard]] const std::string& fingerprint() const noexcept { return fingerprint_; }

  /// Read the capture identity allocated for this phone owner.
  [[nodiscard]] capture::CaptureSessionIdentity identity() const noexcept { return identity_; }

  /// Snapshot announced and negotiated frame rates since the last connection boundary.
  [[nodiscard]] capture::SourceCadence cadence() const noexcept { return cadence_; }

  /// Return transport and mailbox drops associated with the last consumed picture.
  [[nodiscard]] std::uint64_t drops() const noexcept { return drops_; }

private:
  struct Decoder;
  /// Owns codec resources, exchange slots and decoder synchronization.
  std::unique_ptr<Decoder> decoder_;
  /// Wait for receiver notifications, decode available packets and publish a failure or latest
  /// picture to ingestion.
  void decode(const LiveDataPlaneConfig&, LivePhysicalCudaContext, std::stop_token);
  /// Decode one low-delay access unit into an idle CUDA surface, requesting resynchronization on
  /// corruption and failing on the third consecutive error.
  bool decode_one(PhonePicture&, PhoneInfo&, int);
  /// Limits oriented source dimensions to the configured output receiver capacity.
  const VisualExtent capacity_;
  /// Keeps a single capture session identity across phone reconnect epochs.
  const capture::CaptureSessionIdentity identity_{capture::allocate_capture_session_id(), 1};
  /// Reports each consumed picture's arrival before cadence filtering.
  capture::SourceArrivalListener arrived_;
  /// Admits decoded pictures according to requested and negotiated cadence.
  capture::ArrivalRateLimit limit_;
  /// Preserves the requested rate limit across connection resets.
  capture::SourceRate cap_{};
  /// Tracks the currently announced source and negotiated frame rate.
  capture::SourceCadence cadence_{};
  /// Holds the current reader's decoded picture until the next drain.
  PhonePicture picture_{};
  /// Suppresses duplicate view requests within a connection.
  PhoneView requested_{};
  /// Defers a newly reconnected image until after delivery of its disconnect boundary.
  bool replay_{};
  /// Retains the receiver's endpoint pairing message.
  std::string pairing_;
  /// Stores the peer verification fingerprint returned on successful startup.
  std::string fingerprint_;
  /// Owns the opaque receiver handle until shutdown consumes it.
  void* server_{};
  /// Notifies ingestion of a fresh envelope or worker failure.
  Wake wake_;
  /// Borrows the opaque wake target throughout decoder operation.
  std::uintptr_t context_;
  /// Assigns increasing source ordinals to successfully decoded pictures.
  std::uint64_t ordinal_{};
  /// Caches the latest combined receiver and mailbox drop count.
  std::uint64_t drops_{};
  /// Tracks the last connection boundary observed by ingestion.
  std::uint64_t epoch_{};
};

extern "C" {
/// Open with a wake target valid through close and writable 256-byte message and 65-byte
/// fingerprint buffers, returning null with diagnostics on failure.
void* mmltk_phone_open(PhoneCapture::Wake, std::uintptr_t, char*, char*);
/// Consume a valid receiver handle once and join its listener after interrupting pending work.
void mmltk_phone_close(void*);
/// Discard queued pictures and require a keyframe to resume decoding.
void mmltk_phone_resync(void*);
/// Copy the requested oriented view into the active receiver queue.
void mmltk_phone_view(void*, const PhoneView*);
/// Copy an Annex B unit into caller-padded storage and return its length, zero for idle, empty or
/// oversized input, minus one for disconnect or minus two for listener failure.
int mmltk_phone_read(void*, std::uint8_t*, std::size_t, PhoneInfo*);
}
}  // namespace mmltk::backend::media::live
