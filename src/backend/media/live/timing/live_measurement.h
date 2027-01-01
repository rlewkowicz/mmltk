#pragma once
#include "backend/media/capture/capture_types.h"
#include "backend/media/live/analysis_duration.h"
#include "backend/media/capture/status.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <tuple>
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::media::live::performance {
/// Assign nanosecond observations to fixed shared-memory positions whose reflected names serve as
/// report keys.
enum class DurationMetric : std::uint8_t {
  /// Measure producer timestamp to GPU readiness when both clocks are valid.
  source_timestamp_to_gpu = 0,
  /// Measure arrival to a source's first visible commit in this processing generation when its
  /// timestamp is confirmed.
  arrival_to_visible_commit = 1,
  /// Measure arrival to first visibility when the compositor time is estimated.
  estimated_arrival_to_visible_commit = 2,
  /// Measure production to first visibility in this processing generation when source and confirmed
  /// display times are usable.
  source_timestamp_to_visible_commit = 3,
  /// Measure producer timestamp to first estimated visibility for a source with a valid clock.
  estimated_source_timestamp_to_visible_commit = 4,
  /// Measure full provider wall time from request start through completion.
  complete_provider_wall = 5,
  /// Measure the observed detector interval from begin to end independently of provider overhead.
  physical_detector_span = 6,
};
MMLTK_REFLECT_ENUM(DurationMetric)

/// Identify durations requiring a valid original producer timestamp.
[[nodiscard]] constexpr bool measures_source_age(DurationMetric metric) noexcept {
  return metric == DurationMetric::source_timestamp_to_gpu ||
         metric == DurationMetric::source_timestamp_to_visible_commit ||
         metric == DurationMetric::estimated_source_timestamp_to_visible_commit;
}
/// Index event totals and occupancy observations in the fixed measurement layout.
enum class CounterMetric : std::uint8_t {
  /// Count GPU-ready frames lacking a producer timestamp.
  unavailable_source_timestamps = 0,
  /// Count producer timestamps later than GPU readiness.
  invalid_source_clocks = 1,
  /// Count first display observations with no producer timestamp.
  missing_display_source = 2,
  /// Count inconsistent presentation or producer times encountered in display accounting.
  invalid_display_clocks = 3,
  /// Attribute feedback without a usable timestamp to the interval in which it was received.
  untimed_feedback_at_notice = 4,
  /// Count loss reports intersecting each sampled interval or lacking usable bounds at notice.
  overlapping_loss_reports = 5,
  /// Count measured provider completions missing a start or preceding that start.
  invalid_provider_clocks = 6,
  /// Count first eligible analyzed product proofs from confirmed presentation feedback.
  presented_analyzed_products = 7,
  /// Count first eligible analyzed product proofs from estimated presentation feedback.
  estimated_analyzed_products = 8,
  /// Count discarded commits that leave the preceding display in place.
  discarded = 9,
  /// Count compositor feedback reporting a hidden surface.
  hidden = 10,
  /// Count nonvisible feedback other than discard and hidden outcomes.
  unavailable_feedback = 11,
  /// Accumulate positive changes in the capture owner's reported drop total.
  capture_drops_observed = 12,
  /// Count observed frames dropped during ingress processing.
  ingress_drops = 13,
  /// Count analysis inputs dropped before they yield accepted output.
  model_drops = 14,
  /// Count new ingress slot allocations in the sampled interval.
  ingress_slot_allocations = 15,
  /// Keep the maximum number of occupied ingress slots observed at publication.
  ingress_occupancy_peak_at_publication = 16,
  /// Count previous published ingress frames reclaimed by newer output.
  ingress_replaced = 17,
  /// Count successful CUDA registrations of the GL ordering image on direct desktop routes.
  desktop_registrations = 18,
  /// Reserve a mapped counter for desktop texture creation observations.
  desktop_texture_creations = 19,
  /// Reserve a mapped counter for desktop texture retirement observations.
  desktop_texture_retirements = 20,
};
MMLTK_REFLECT_ENUM(CounterMetric)
/// Classify pixel traffic by operation for separate byte and occurrence totals.
enum class CopyMetric : std::uint8_t {
  /// Track camera image rows submitted from host storage to the device.
  camera_h2d = 0,
  /// Count transfers and packed screen bytes uploaded from shared-memory staging.
  screen_shm_h2d = 1,
  /// Measure device copies from private desktop packing textures to slot storage.
  screen_dma_d2d = 2,
  /// Count clean pixel bytes copied to the receiving workspace plane.
  receiver_clean = 3,
  /// Count semantic pixel bytes copied to the receiving workspace plane.
  receiver_semantic = 4,
  /// Account for packed three-channel camera conversion output.
  camera_conversion = 5,
  /// Account for direct desktop writes into device pool storage.
  desktop_conversion = 6,
  /// Measure packed clean pixel transfers back to host memory.
  output_readback = 7,
  /// Count bytes written to display output by observed image operations.
  composition = 8,
  /// Measure bytes written when saving clean pixels before editing.
  preimage = 9,
  /// Measure bytes written when restoring the saved source.
  restoration = 10,
  /// Count bytes modified by observed in-place pixel operations.
  in_place = 11,
  /// Measure clean pixel format conversion for drawing or raw readback.
  clean_conversion = 12,
};
MMLTK_REFLECT_ENUM(CopyMetric)

/// Map contiguous enum positions to fixed-size storage and reject mismatched ordinals at compile
/// time.
template <class Metric, class Value>
class MetricValues final {
  /// Keep reflected metric entries in physical storage order.
  static constexpr auto entries = frameworks::reflection::enum_entries<Metric>();
  static_assert(frameworks::reflection::enum_values_match_positions<Metric>(),
                "metric values must match physical slots");
  /// Store one value per declared metric with no runtime name lookup.
  std::array<Value, entries.size()> values_{};

public:
  /// Borrow the value at a valid metric ordinal preserving the caller's constness.
  [[nodiscard]] auto& operator[](this auto& self, Metric metric) noexcept {
    return self.values_[static_cast<std::size_t>(metric)];
  }

  /// Visit reflected entries and their stored values in declaration order.
  template <class Visitor>
  void for_each(Visitor&& visit) const {
    template for (constexpr auto entry : entries) {
      visit(entry, (*this)[entry.value]);
    }
  }
};

/// Expose fixture-supplied storage armed once per window for external sample inspection after
/// application exit.
struct LiveMeasurement final {
  /// Append duration samples to fixed storage while preserving evidence of overflow.
  struct Samples {
    /// Count attempted samples including those exceeding the nanosecond array.
    std::atomic<std::uint32_t> count{};
    /// Keep the bounded prefix of measured durations in nanoseconds.
    std::array<std::uint64_t, analysis_inventory_capacity> ns{};

    /// Claim an index atomically and store the supplied nanoseconds only when space remains.
    void add(std::uint64_t value) noexcept {
      const auto index = count.fetch_add(1, std::memory_order_relaxed);
      if (index < ns.size())
        ns[index] = value;
    }
  };

  /// Aggregate logical byte traffic and operation count across rectangular transfers.
  struct Rectangles {
    /// Accumulate active row width times row count in bytes.
    std::atomic<std::uint64_t> bytes{};
    /// Count submitted observations independently of their byte volume.
    std::atomic<std::uint64_t> count{};

    /// Charge one rectangle using the supplied logical row bytes and number of rows.
    void add(std::size_t row_bytes, std::size_t rows) noexcept {
      bytes.fetch_add(row_bytes * rows, std::memory_order_relaxed);
      count.fetch_add(1, std::memory_order_relaxed);
    }
  };

  /// Snapshot actual camera or screen transport and layout facts for interval consistency checks.
  struct Route {
    /// Report oriented screen width or camera source width in pixels.
    std::uint32_t width{};
    /// Report oriented screen height or camera source height in pixels.
    std::uint32_t height{};
    /// Preserve the negotiated camera or desktop four-character format code.
    std::uint32_t pixel_format{};
    /// Record camera bytes per line or the absolute first desktop plane stride.
    std::uint32_t pitch{};
    /// Give the frame numerator of the negotiated frames-per-second fraction.
    std::uint32_t numerator{};
    /// Give the seconds denominator paired with the negotiated rate numerator.
    std::uint32_t denominator{};
    /// Identify the active video-device transport when observed.
    capture::CaptureTransport camera{capture::CaptureTransport::Auto};
    /// Identify the selected screen transport independently of producer storage.
    capture::DesktopTransport desktop{capture::DesktopTransport::Auto};
    /// Distinguish qualification captures from ordinary route observations.
    bool qualification_run{};
    /// Report whether the active source route has been verified.
    bool verified{};
    /// Preserve the camera's active HDMI input indication.
    bool active_hdmi{};
    /// Identify the producer's DRM layout modifier for desktop imports.
    std::uint64_t modifier{};
    /// Locate up to four desktop planes by byte displacement.
    std::array<std::uint32_t, 4> offsets{};
    /// Record signed desktop row strides in bytes for each supplied plane.
    std::array<std::int32_t, 4> strides{};
    /// Preserve screen color range, primaries, transfer and matrix in order.
    std::array<std::uint32_t, 4> color{};
    /// Locate the visible rectangle by pixel origin, width and height before orientation.
    std::array<std::uint32_t, 4> visible{};
    /// Report the full desktop buffer width in pixels before visible cropping.
    std::uint32_t buffer_width{};
    /// Report the full desktop buffer height in pixels before visible cropping.
    std::uint32_t buffer_height{};
    /// Preserve the producer transform used to orient the visible image.
    std::uint32_t transform{};
    /// Bound the populated entries of the desktop plane layout arrays.
    std::uint32_t plane_count{};
    /// Identify the original SPA video format independently of DRM encoding.
    std::uint32_t spa_format{};
    /// Mark a received screen buffer backed by DMA-BUF.
    bool dma{};
    /// Indicate blue-first channel ordering on the received desktop source.
    bool bgr{};
    /// Record the negotiated byte width of a source pixel.
    std::uint8_t bytes_per_pixel{};
    /// Distinguish nonneutral received desktop layout evidence from route declarations.
    bool received{};
    /// Compare every recorded transport, format, layout and qualification field.
    bool operator==(const Route&) const = default;
  };

  static_assert(sizeof(Route) == 128);

  /// Collect observations for one externally published half-open measurement interval.
  struct Window {
    /// Include timestamps at or after this monotonic nanosecond boundary.
    std::uint64_t begin_ns{};
    /// Exclude timestamps at or beyond this monotonic nanosecond boundary.
    std::uint64_t end_ns{};
    /// Enable recording for this published interval when set.
    bool instrumented{};
    /// Publish availability of the initial route snapshot to readers.
    std::atomic<bool> route_known{};
    /// Latch any difference from the first observed route.
    std::atomic<bool> route_changed{};
    /// Keep independent bounded distributions of stage times in nanoseconds.
    MetricValues<DurationMetric, Samples> durations;
    /// Store event totals and peaks by reflected counter metric.
    MetricValues<CounterMetric, std::atomic<std::uint64_t>> counters;
    /// Accumulate logical byte totals and occurrences by transfer kind.
    MetricValues<CopyMetric, Rectangles> copies;
    /// Preserve the first observed route as the comparison baseline.
    Route route{};

    /// Publish the first route and flag subsequent differences without replacing that baseline.
    void observe_route(Route current) noexcept {
      if (route_known.load(std::memory_order_acquire)) {
        if (route != current)
          route_changed.store(true, std::memory_order_release);
      } else {
        route = current;
        route_known.store(true, std::memory_order_release);
      }
    }
  };

  /// Require this signature and the exact mapping size before accepting fixture storage.
  static constexpr std::uint64_t signature = 0x4d4d4c544b4d5306ULL;
  /// Use the configured base path unchanged for the primary measurement file.
  static constexpr char suffix[] = "";
  /// Place the layout signature at the start of the primary shared record.
  std::uint64_t version = signature;
  /// Signal successful attachment by the measured application.
  std::atomic<bool> attached{};
  /// Publish how many consecutive window descriptors can be read.
  std::atomic<unsigned> published{};
  /// Select the active window by one-based index with zero disabling direct sampling.
  std::atomic<unsigned> selected{};
  /// Reserve fixed timing intervals for general and capture-specific observations.
  std::array<Window, 7 + capture_window_count> windows{};

  /// Return the published window count or zero when it exceeds storage.
  [[nodiscard]] unsigned published_count() const noexcept {
    const auto count = published.load(std::memory_order_acquire);
    return count <= windows.size() ? count : 0;
  }

  /// Borrow the selected published instrumented window or return null without checking current
  /// time.
  [[nodiscard]] Window* selected_window() noexcept {
    const auto index = selected.load(std::memory_order_acquire);
    if (!index || index > published_count())
      return nullptr;
    auto& window = windows[index - 1];
    return window.instrumented ? &window : nullptr;
  }

  /// Search published intervals newest first and return the first started window only if
  /// instrumented and still open at the given nonzero monotonic nanosecond timestamp.
  [[nodiscard]] Window* at(std::uint64_t completed) noexcept {
    if (!completed)
      return nullptr;
    for (auto i = published_count(); i > 0; --i) {
      auto& w = windows[i - 1];
      if (completed >= w.begin_ns)
        return w.instrumented && completed < w.end_ns ? &w : nullptr;
    }
    return nullptr;
  }

  /// Increment every instrumented interval intersecting a valid inclusive feedback loss range.
  void lost(std::uint64_t first, std::uint64_t last) noexcept {
    if (!first || last < first)
      return;
    const auto count = published_count();
    for (unsigned i = 0; i < count; ++i) {
      auto& w = windows[i];
      if (w.instrumented && first < w.end_ns && last >= w.begin_ns)
        ++w.counters[CounterMetric::overlapping_loss_reports];
    }
  }

  /// Attach once to the verified file named by MMLTK_LIVE_MEASUREMENT or return null.
  [[nodiscard]] static LiveMeasurement* configured() noexcept;
  /// Borrow the selected instrumented window only while the current monotonic time falls inside it.
  [[nodiscard]] static Window* active() noexcept;
};

/// Measure delay from userspace V4L2 dequeue to acquisition of that same buffer lease.
struct CaptureNotificationMeasurement final {
  /// Validate the layout of the capture notification companion.
  static constexpr std::uint64_t signature = 0x4d4d4c544b434e02ULL;
  /// Append this extension to locate V4L2 notification samples.
  static constexpr char suffix[] = ".capture";
  /// Identify capture notification storage at the start of its mapped file.
  std::uint64_t version = signature;
  /// Keep lease acquisition delays alongside the corresponding primary intervals.
  std::array<LiveMeasurement::Samples, std::tuple_size_v<decltype(LiveMeasurement::windows)>>
      windows;
  /// Borrow the checked capture notification mapping or return null if unavailable.
  [[nodiscard]] static CaptureNotificationMeasurement* configured() noexcept;
  /// Sample nanoseconds since dequeue only for an active selection and a timestamp within the
  /// acquisition interval.
  void observe(std::uint64_t dequeue_ns) noexcept;
};

/// Measure packing on the executing CPU for shared memory or GPU for DMA-BUF.
struct ScreenPackMeasurement final {
  /// Validate the independently mapped desktop packing sample layout.
  static constexpr std::uint64_t signature = 0x4d4d4c544b535002ULL;
  /// Append this extension to locate screen packing observations.
  static constexpr char suffix[] = ".screen";
  /// Identify the packing sample format at the beginning of the file.
  std::uint64_t version = signature;
  /// Keep per-interval packing durations classified by the negotiated source route.
  std::array<LiveMeasurement::Samples, std::tuple_size_v<decltype(LiveMeasurement::windows)>>
      windows{};
  /// Borrow the selected screen packing sample sink or return null when inactive.
  [[nodiscard]] static LiveMeasurement::Samples* active() noexcept;
};
/// Measure USB capture and assembly stages in nanoseconds including overlap with outstanding
/// requests.
enum class UsbDuration : std::uint8_t {
  /// Measure first chunk arrival to the first write submission.
  first_chunk_to_write,
  /// Measure how far first submission preceded the last request, using zero otherwise.
  write_before_final_request,
  /// Measure delay from the final request to frame readiness.
  final_request_to_ready,
  /// Measure first chunk arrival to first verified write settlement.
  first_chunk_to_physical_completion,
  /// Measure how far first settlement preceded the last request, using zero otherwise.
  physical_completion_before_final_request,
  /// Measure the first mapped-store operation from host entry through the recorded write.
  first_mapped_store_wall,
  /// Accumulate time between reaping a batch and queueing subsequent requests.
  queue_empty_after_reap,
  /// Accumulate host time spent reaping completed USB request batches.
  reap,
  /// Accumulate time establishing device visibility after transfer completion.
  visibility,
  /// Measure host wall time across assembly submissions and their settlement.
  assembly_wall,
  /// Measure CUDA event time spent assembling frames when device timing is available.
  assembly_gpu
};
MMLTK_REFLECT_ENUM(UsbDuration)

/// Share bounded USB interval observations and retain admission facts for inspection after video
/// node detachment.
struct UsbCaptureMeasurement final {
  /// Require the USB companion's expected layout signature at attachment.
  static constexpr std::uint64_t signature = 0x4d4d4c544b554207ULL;
  /// Append this extension to locate USB capture evidence.
  static constexpr char suffix[] = ".usb";
  /// Identify the USB observation format at the beginning of the mapping.
  std::uint64_t version = signature;

  /// Preserve one admitted USB transport, video format and physical input configuration.
  struct Mode {
    /// Record the actual capture transport chosen at admission.
    capture::CaptureTransport transport{};
    /// Give the negotiated USB frame width in pixels.
    std::uint32_t width{};
    /// Give the negotiated USB frame height in pixels.
    std::uint32_t height{};
    /// Record the admitted capture format's bytes per line.
    std::uint32_t stride{};
    /// Preserve the admitted pixel format's four-character code.
    std::uint32_t fourcc{};
    /// Record the negotiated video color space identifier.
    std::uint32_t colorspace{};
    /// Identify the negotiated sample quantization range.
    std::uint32_t quantization{};
    /// Preserve the negotiated YCbCr encoding identifier.
    std::uint32_t encoding{};
    /// Preserve the admitted color transfer function.
    std::uint32_t transfer{};
    /// Store the negotiated video frame rate as a rational value.
    capture::SourceRate rate{};
    /// Keep the USB path using at most 63 bytes plus a terminator.
    std::array<char, 64> port{};
    /// Report link speed in megabits per second or zero if unreported.
    double speed{};
    /// Give the configured byte capacity of one USB request.
    std::uint32_t request_bytes{};
    /// Record the negotiated number of requests in the USB queue.
    std::uint32_t depth{};
    /// Indicate use of a persistent USB DMA mapping.
    bool persistent{};
    /// Indicate whether CUDA registration was established for the USB path.
    bool registered{};
    /// Retain the active HDMI source indication observed at USB admission.
    bool active_hdmi{};
    /// Distinguish a USB qualification run from ordinary capture.
    bool qualification_run{};
    /// Record physical input timing separately from negotiated frame cadence.
    capture::CaptureInputTiming input_timing{};
  };

  /// Collect USB frame clocks, traffic, queue occupancy and assembly outcomes by interval.
  struct Window {
    /// Keep one USB frame observation including device clocks and any loss indicators.
    struct Clock {
      /// Attribute the USB frame to its original source timing and identity.
      capture::SourceArrival arrival{};
      /// Record frame readiness in monotonic nanoseconds when available.
      std::uint64_t ready_ns{};
      /// Stamp the final contributing USB request in monotonic nanoseconds.
      std::uint64_t last_request_ns{};
      /// Retain the raw device presentation timestamp when its presence flag is set.
      std::uint32_t pts{};
      /// Retain the raw source clock reference when reported by the device.
      std::uint32_t scr{};
      /// Count discarded predecessors encountered during assembly of this observation.
      std::uint32_t discarded{};
      /// Preserve the USB start-of-frame value paired with the source clock reference.
      std::uint16_t sof{};
      /// Distinguish an actual zero device presentation timestamp from absence.
      bool pts_present{};
      /// Distinguish an actual zero source clock reference from absence.
      bool scr_present{};
      /// Mark a damaged frame independently of previously discarded frames.
      bool corrupt{};
      /// Indicate that the observed frame did not contribute to the delivered frame totals.
      bool dropped{};
      /// Count request batches queued while assembling this frame.
      std::uint32_t batches{};
      /// Count completed assembly passes over the incoming data.
      std::uint32_t rounds{};
      /// Record the largest number of requests queued in any contributing batch.
      std::uint32_t peak_queued{};
      /// Stamp the first contributing input chunk in monotonic nanoseconds.
      std::uint64_t first_chunk_ns{};
      /// Report payload bytes dispatched for the observed frame.
      std::uint64_t dispatched_bytes{};
    };

    static_assert(sizeof(Clock) == 96 && offsetof(Clock, first_chunk_ns) == 80 &&
                  offsetof(Clock, batches) == 68 && offsetof(Clock, pts) == 48 &&
                  offsetof(Clock, sof) == 60);
    /// Keep the bounded prefix of individual USB clock observations including dropped frames.
    std::array<Clock, analysis_inventory_capacity> clocks{};
    /// Count all USB frame observations even when their clock records exceed capacity.
    std::atomic<std::uint32_t> clock_count{};
    /// Keep stage durations and overlap measurements by USB timing metric.
    MetricValues<UsbDuration, LiveMeasurement::Samples> timing;
    /// Count nondropped USB frames in the interval.
    std::atomic<std::uint64_t> frames{};
    /// Count discarded predecessors plus observations flagged corrupt.
    std::atomic<std::uint64_t> corrupt{};
    /// Count USB observations explicitly marked dropped.
    std::atomic<std::uint64_t> drops{};
    /// Accumulate dispatched payload bytes for nondropped frames.
    std::atomic<std::uint64_t> bytes{};
    /// Count timed first writes submitted before the final USB request.
    std::atomic<std::uint64_t> early_submissions{};
    /// Count timed first writes physically settled before the final USB request.
    std::atomic<std::uint64_t> early_completions{};
    /// Record clocks and damage before excluding dropped frames and require ordered timestamps for
    /// transfer overlap.
    void record(const capture::UsbFrameObservation&, std::uint64_t window_begin) noexcept;
    /// Count nondropped frames carrying a device presentation timestamp.
    std::atomic<std::uint64_t> pts_frames{};
    /// Count nondropped frames carrying a source clock reference.
    std::atomic<std::uint64_t> scr_frames{};
    /// Keep the latest observed device presentation timestamp from a nondropped frame.
    std::atomic<std::uint32_t> last_pts{};
    /// Keep the latest observed source clock reference from a nondropped frame.
    std::atomic<std::uint32_t> last_scr{};
    /// Keep the USB frame counter paired with the latest source clock reference.
    std::atomic<std::uint32_t> last_sof{};
    /// Track the smallest submitted but unreaped count on reap, initially the unsigned 32-bit
    /// maximum.
    std::atomic<unsigned> minimum_unreaped{UINT32_MAX};
    /// Track the largest submitted but unreaped count on reap.
    std::atomic<unsigned> maximum_unreaped{};
    /// Charge USB operation counts and bytes by transfer or bookkeeping stage.
    MetricValues<capture::UsbWork, LiveMeasurement::Rectangles> work;
  };

  /// Match USB observations to primary measurement windows by index.
  std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
  /// Classify the first reported USB failure while preserving restoration precedence.
  enum class Failure : unsigned {
    /// No failing USB status has been published.
    None,
    /// A known physical absence prevented device admission.
    Unavailable,
    /// A capture operation failed outside the known absence and restoration cases.
    Capture,
    /// Video restoration failed and takes priority over the capture failure category.
    Restoration
  };
  /// Preserve up to 383 bytes of the first USB failure message.
  std::array<char, 384> failure_reason{};
  /// Publish the first non-success classification after saving its explanation.
  std::atomic<Failure> failure{};
  /// Ignore success and later errors, classifying known pre-admission absence separately when
  /// restoration succeeded.
  void failed(const capture::Status&, bool admitted, bool restored) noexcept;
  /// Keep up to eight USB admission snapshots for fixture inspection after detachment.
  std::array<Mode, 8> modes{};
  /// Publish the mode count or capacity plus one for overflow or an oversized USB path.
  std::atomic<unsigned> published{};
  /// Borrow the verified USB companion or return null when primary or companion storage is
  /// unavailable.
  [[nodiscard]] static UsbCaptureMeasurement* configured() noexcept;
  /// Append an immutable admission snapshot and flag capacity or path overflow instead of
  /// truncating.
  void admit(const capture::CaptureFormatInfo&) noexcept;
  /// Assign an observation by ingress, arrival, readiness or last request time in that order.
  void observe(const capture::UsbFrameObservation&) noexcept;
  /// Charge bytes to a timed USB operation and update unreaped queue extrema for reap observations.
  void work(capture::UsbWork, std::uint64_t, std::size_t, unsigned submitted_unreaped = 0) noexcept;
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free &&
              std::atomic<std::uint32_t>::is_always_lock_free &&
              std::atomic<unsigned>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
// v5 shared measurement ABI. Older mappings fail size and signature checks.
static_assert(std::is_standard_layout_v<LiveMeasurement>);
static_assert(sizeof(std::atomic<bool>) == 1 && sizeof(bool) == 1 &&
              sizeof(std::atomic<unsigned>) == 4 && sizeof(std::atomic<std::uint32_t>) == 4);
static_assert(sizeof(LiveMeasurement::Samples) == 131080 &&
              alignof(LiveMeasurement::Samples) == 8 &&
              offsetof(LiveMeasurement::Samples, count) == 0 &&
              offsetof(LiveMeasurement::Samples, ns) == 8);
static_assert(sizeof(std::atomic<std::uint64_t>) == 8 && alignof(std::atomic<std::uint64_t>) == 8);
static_assert(sizeof(LiveMeasurement::Rectangles) == 16 &&
              alignof(LiveMeasurement::Rectangles) == 8 &&
              offsetof(LiveMeasurement::Rectangles, bytes) == 0 &&
              offsetof(LiveMeasurement::Rectangles, count) == 8);
static_assert(sizeof(LiveMeasurement::Window) == 918088 && alignof(LiveMeasurement::Window) == 8 &&
              offsetof(LiveMeasurement::Window, begin_ns) == 0 &&
              offsetof(LiveMeasurement::Window, end_ns) == 8 &&
              offsetof(LiveMeasurement::Window, instrumented) == 16 &&
              offsetof(LiveMeasurement::Window, durations) == 24 &&
              offsetof(LiveMeasurement::Window, counters) == 917584 &&
              offsetof(LiveMeasurement::Window, copies) == 917752);
static_assert(sizeof(LiveMeasurement) == 9180904 && alignof(LiveMeasurement) == 8 &&
              offsetof(LiveMeasurement, version) == 0 && offsetof(LiveMeasurement, attached) == 8 &&
              offsetof(LiveMeasurement::Window, route) == 917960 &&
              offsetof(LiveMeasurement, published) == 12 &&
              offsetof(LiveMeasurement, selected) == 16 &&
              offsetof(LiveMeasurement, windows) == 24);
}  // namespace mmltk::backend::media::live::performance
