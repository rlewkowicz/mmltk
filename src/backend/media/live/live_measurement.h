#pragma once
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/status.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/media/live/live_capture_geometry.h"
#include "src/common/io/file_digest.h"
#include <array>
#include <vector>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <tuple>
#include "src/frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::media::live::performance {
// These ordinals are physical slots in the v2 mapping. Their names are report keys.
enum class DurationMetric : std::uint8_t {
 source_timestamp_to_gpu = 0,
 arrival_to_visible_commit = 1,
 estimated_arrival_to_visible_commit = 2,
 source_timestamp_to_visible_commit = 3,
 estimated_source_timestamp_to_visible_commit = 4,
 complete_provider_wall = 5,
 physical_detector_span = 6,
};
MMLTK_REFLECT_ENUM(DurationMetric)
[[nodiscard]] constexpr bool measures_source_age(DurationMetric metric) noexcept {
 return metric == DurationMetric::source_timestamp_to_gpu || metric == DurationMetric::source_timestamp_to_visible_commit ||
        metric == DurationMetric::estimated_source_timestamp_to_visible_commit;
}
enum class CounterMetric : std::uint8_t {
 unavailable_source_timestamps = 0,
 invalid_source_clocks = 1,
 missing_display_source = 2,
 invalid_display_clocks = 3,
 untimed_feedback_at_notice = 4,
 overlapping_loss_reports = 5,
 invalid_provider_clocks = 6,
 presented_analyzed_products = 7,
 estimated_analyzed_products = 8,
 discarded = 9,
 hidden = 10,
 unavailable_feedback = 11,
 capture_drops_observed = 12,
 ingress_drops = 13,
 model_drops = 14,
 ingress_slot_allocations = 15,
 ingress_occupancy_peak_at_publication = 16,
 ingress_replaced = 17,
};
MMLTK_REFLECT_ENUM(CounterMetric)
enum class CopyMetric : std::uint8_t {
 camera_h2d = 0,
 screen_shm_h2d = 1,
 screen_dma_d2d = 2,
 receiver_clean = 3,
 receiver_semantic = 4,
};
MMLTK_REFLECT_ENUM(CopyMetric)

template <class Metric, class Value>
class MetricValues final {
 static constexpr auto entries = frameworks::reflection::enum_entries<Metric>();
 static_assert([] {
  for (std::size_t i = 0; i < entries.size(); ++i)
   if (static_cast<std::size_t>(entries[i].value) != i) return false;
  return true;
 }());
 std::array<Value, entries.size()> values_{};

public:
 [[nodiscard]] auto& operator[](this auto& self, Metric metric) noexcept { return self.values_[static_cast<std::size_t>(metric)]; }
 template <class Visitor>
 void for_each(Visitor&& visit) const {
  template for (constexpr auto entry : entries) { visit(entry, (*this)[entry.value]); }
 }
};

// The packaged performance fixture supplies this shared mapping before startup.
// Each window is armed once. Only the external owner reads sample storage,
// after the measured application has exited.
struct LiveMeasurement final {
 struct Samples {
  std::atomic<std::uint32_t> count{};
  std::array<std::uint64_t, 2048> ns{};
  void add(std::uint64_t value) noexcept {
   const auto index = count.fetch_add(1, std::memory_order_relaxed);
   if (index < ns.size()) ns[index] = value;
  }
 };
 struct Rectangles {
  std::atomic<std::uint64_t> bytes{}, count{};
  void add(std::size_t row_bytes, std::size_t rows) noexcept {
   bytes.fetch_add(row_bytes * rows, std::memory_order_relaxed);
   count.fetch_add(1, std::memory_order_relaxed);
  }
 };
 struct Window {
  std::uint64_t begin_ns{}, end_ns{};
  bool instrumented{};
  MetricValues<DurationMetric, Samples> durations;
  MetricValues<CounterMetric, std::atomic<std::uint64_t>> counters;
  MetricValues<CopyMetric, Rectangles> copies;
 };
 static constexpr std::uint64_t signature = 0x4d4d4c544b4d5302ULL;
 std::uint64_t version = signature;
 std::atomic<bool> attached{};
 std::atomic<unsigned> published{}, selected{}; // one-based, zero outside a window
 std::array<Window, 8> windows{};
 [[nodiscard]] unsigned published_count() const noexcept {
  const auto count = published.load(std::memory_order_acquire);
  return count <= windows.size() ? count : 0;
 }
 [[nodiscard]] Window* selected_window() noexcept {
  const auto index = selected.load(std::memory_order_acquire);
  if (!index || index > published_count()) return nullptr;
  auto& window = windows[index - 1];
  return window.instrumented ? &window : nullptr;
 }
 [[nodiscard]] Window* at(std::uint64_t completed) noexcept {
  if (!completed) return nullptr;
  for (auto i = published_count(); i > 0; --i) {
   auto& w = windows[i - 1];
   if (completed >= w.begin_ns) return w.instrumented && completed < w.end_ns ? &w : nullptr;
  }
  return nullptr;
 }
 void lost(std::uint64_t first, std::uint64_t last) noexcept {
  if (!first || last < first) return;
  const auto count = published_count();
  for (unsigned i = 0; i < count; ++i) {
   auto& w = windows[i];
   if (w.instrumented && first < w.end_ns && last >= w.begin_ns) ++w.counters[CounterMetric::overlapping_loss_reports];
  }
 }
 [[nodiscard]] static LiveMeasurement* configured() noexcept;
 [[nodiscard]] static Window* active() noexcept;
};

// Independent extension leaves the immutable v2 mapping byte-for-byte usable.
// A sample joins userspace DQBUF to acquisition of that exact V4L2 lease.
struct CaptureNotificationMeasurement final {
 static constexpr std::uint64_t signature = 0x4d4d4c544b434e01ULL;
 std::uint64_t version = signature;
 std::array<LiveMeasurement::Samples, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows;
 [[nodiscard]] static CaptureNotificationMeasurement* configured() noexcept;
 void observe(std::uint64_t dequeue_ns) noexcept;
};
// A window samples the packing operation on its executing processor. The
// producer's negotiated transport identifies CPU SHM and GPU DMA-BUF time.
struct ScreenPackMeasurement final {
 static constexpr std::uint64_t signature = 0x4d4d4c544b535001ULL;
 std::uint64_t version = signature;
 std::array<LiveMeasurement::Samples, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
 [[nodiscard]] static LiveMeasurement::Samples* active() noexcept;
};
enum class UsbDuration : std::uint8_t { first_chunk_to_write, write_before_final_request, final_request_to_ready, first_chunk_to_physical_completion, physical_completion_before_final_request, first_mapped_store_wall };
MMLTK_REFLECT_ENUM(UsbDuration)
enum class AnalysisDuration : std::uint8_t {
 arrival_to_analyzed_commit, estimated_arrival_to_analyzed_commit, source_timestamp_to_analyzed_commit,
 estimated_source_timestamp_to_analyzed_commit, readback_submission, readback_physical_settlement
};
MMLTK_REFLECT_ENUM(AnalysisDuration)
struct AnalysisReadbackTotals {
 // The pending count and each physically transferable native plane have stable, compile-time names.
 static constexpr auto members = [] consteval {
  std::vector<std::meta::info> slots{^^ml::runtime::AnalysisAnnotationStorage::count};
  for (auto m : std::meta::nonstatic_data_members_of(^^ml::runtime::AnalysisAnnotationStorage, std::meta::access_context::current()))
   if (std::meta::type_of(m) == ^^ml::runtime::AnalysisDeviceBuffer) slots.push_back(m);
  return std::define_static_array(slots);
 }();
 static consteval std::size_t slot(std::meta::info member) {
  for (std::size_t i=0;i<members.size();++i) if (members[i]==member) return i;
  throw "unregistered compact readback member";
 }
 std::array<LiveMeasurement::Rectangles,members.size()> attempted{}, submitted{};
 std::array<std::atomic<std::uint64_t>,members.size()> submit_ns{};
};
struct AnalysisMeasurement {
 static constexpr std::uint64_t signature = 0x4d4d4c544b414e02ULL;
 std::uint64_t version = signature;
 std::atomic<bool> attached{};
 struct Crop {
  imaging::VisualRegion source{};
  std::array<char,32> operation{}, provider{}, input_scalar{}, score_scalar{}, precision{};
  std::uint32_t input_resolution{};
  std::array<std::uint32_t,3> scores{};
  std::uint32_t selected{}, ordered{};
  std::uint64_t key_bytes{},eager_key_bytes{},captured_key_bytes{},provider_generation{};
  bool masks{},keypoints{},proposals{},admitted_masks{},admitted_keypoints{},measure_detector{},file_present{},descriptor_present{},companion_present{};
  common::io::Sha256Digest file{}, descriptor{}, companion{};
  bool operator==(const Crop&) const = default;
 };
 struct Treatment {
  capture::CaptureSessionIdentity capture{};
  std::uint64_t session{}, model{}, installation{};
  LiveGeometryIdentity geometry{};
  imaging::VisualExtent extent{};
  imaging::VisualRegion sampled{};
  std::uint32_t count{};
  std::array<Crop,ml::runtime::kMaximumAnalysisRegions> crops{};
  bool operator==(const Treatment&) const = default;
 };
 struct Window {
  MetricValues<AnalysisDuration,LiveMeasurement::Samples> durations;
  AnalysisReadbackTotals readback;
  // One writer per group. The fixture reads only after process exit.
  struct Frame {
   capture::SourceArrival arrival{};
   std::uint64_t model{}, detector_end{};
   bool operator==(const Frame&) const = default;
  };
  struct Provider { Frame frame; std::uint64_t settled{}; };
  struct Commit { Frame frame; std::uint64_t produced{},product{},stamp{}; bool estimated{}; };
  static constexpr auto capacity=std::tuple_size_v<decltype(LiveMeasurement::Samples::ns)>;
  std::array<Provider,capacity> providers{};
  std::array<Commit,capacity> commits{};
  std::uint64_t commit_count{};
  Treatment treatment{};
  std::uint64_t provider_frames{}, incomplete_frames{}, mismatched_frames{};
  std::uint64_t display_session{}, display_model{}, display_changes{}, missing_source{}, invalid_source{};
  std::uint64_t readback_failures{};
  void observe(const Treatment& next, capture::SourceArrival arrival, std::uint64_t detector_end, std::uint64_t settled, bool complete) noexcept;
  void presented(Frame frame,std::uint64_t produced,std::uint64_t product,std::uint64_t stamp,bool estimated) noexcept;
 };
 std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
 [[nodiscard]] static AnalysisMeasurement* configured() noexcept;
 [[nodiscard]] static Window* at(const LiveMeasurement::Window*) noexcept;
};
// Admission records are immutable to fixture readers after the video node detaches.
struct UsbCaptureMeasurement final {
 static constexpr std::uint64_t signature=0x4d4d4c544b554202ULL;
 std::uint64_t version=signature;
 struct Mode {
  capture::CaptureTransport transport{};
  std::uint32_t width{},height{},stride{},fourcc{},colorspace{},quantization{},encoding{},transfer{};
  capture::SourceRate rate{};
  std::array<char,64> port{};
  double speed{};
  std::uint32_t request_bytes{},depth{};
  bool persistent{},registered{};
 };
 struct Window {
  MetricValues<UsbDuration,LiveMeasurement::Samples> timing;
  std::atomic<std::uint64_t> frames{},corrupt{},drops{},bytes{};
  std::atomic<std::uint64_t> early_submissions{},early_completions{};
  void record(const capture::UsbFrameObservation&,std::uint64_t window_begin) noexcept;
  std::atomic<std::uint64_t> pts_frames{},scr_frames{};
  std::atomic<std::uint32_t> last_pts{},last_scr{},last_sof{};
  std::atomic<unsigned> minimum_unreaped{UINT32_MAX},maximum_unreaped{};
  MetricValues<capture::UsbWork,LiveMeasurement::Rectangles> work;
 };
 std::array<Window,std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
 enum class Failure : unsigned { None, Unavailable, Capture, Restoration };
 std::array<char,384> failure_reason{};
 std::atomic<Failure> failure{};
 void failed(const capture::Status&,bool admitted,bool restored) noexcept;
 std::array<Mode,8> modes{};
 std::atomic<unsigned> published{};
 [[nodiscard]] static UsbCaptureMeasurement* configured() noexcept;
 void admit(const capture::CaptureFormatInfo&) noexcept;
 void observe(const capture::UsbFrameObservation&) noexcept;
 void work(capture::UsbWork,std::uint64_t,std::size_t,unsigned submitted_unreaped=0) noexcept;
};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free && std::atomic<std::uint32_t>::is_always_lock_free &&
              std::atomic<unsigned>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
// ABI of the v2 file shared with immutable packages. The dense ordinals above
// index contiguous elements with the following legacy offsets and strides.
static_assert(std::is_standard_layout_v<LiveMeasurement>);
static_assert(sizeof(std::atomic<bool>) == 1 && sizeof(bool) == 1 && sizeof(std::atomic<unsigned>) == 4 && sizeof(std::atomic<std::uint32_t>) == 4);
static_assert(sizeof(LiveMeasurement::Samples) == 16392 && alignof(LiveMeasurement::Samples) == 8 &&
              offsetof(LiveMeasurement::Samples, count) == 0 && offsetof(LiveMeasurement::Samples, ns) == 8);
static_assert(sizeof(std::atomic<std::uint64_t>) == 8 && alignof(std::atomic<std::uint64_t>) == 8);
static_assert(sizeof(LiveMeasurement::Rectangles) == 16 && alignof(LiveMeasurement::Rectangles) == 8 &&
              offsetof(LiveMeasurement::Rectangles, bytes) == 0 && offsetof(LiveMeasurement::Rectangles, count) == 8);
static_assert(sizeof(LiveMeasurement::Window) == 114992 && alignof(LiveMeasurement::Window) == 8 &&
              offsetof(LiveMeasurement::Window, begin_ns) == 0 && offsetof(LiveMeasurement::Window, end_ns) == 8 &&
              offsetof(LiveMeasurement::Window, instrumented) == 16 && offsetof(LiveMeasurement::Window, durations) == 24 &&
              offsetof(LiveMeasurement::Window, counters) == 114768 && offsetof(LiveMeasurement::Window, copies) == 114912);
static_assert(sizeof(LiveMeasurement) == 919960 && alignof(LiveMeasurement) == 8 &&
              offsetof(LiveMeasurement, version) == 0 && offsetof(LiveMeasurement, attached) == 8 && offsetof(LiveMeasurement, published) == 12 &&
              offsetof(LiveMeasurement, selected) == 16 && offsetof(LiveMeasurement, windows) == 24);
} // namespace mmltk::backend::media::live::performance
