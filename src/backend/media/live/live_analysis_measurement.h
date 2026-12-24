#pragma once
#include "live_measurement.h"
#include "live_dispatch.h"
#include "src/backend/ml/runtime/analysis_activity.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "analysis_duration.h"
#include "live_capture_geometry.h"
#include "live_frame_id.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/ml/runtime/analysis_ranking.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/common/io/file_digest.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
namespace mmltk::backend::media::live::performance {
struct AnalysisReadbackTotals {
 // The pending count and each physically transferable native plane have stable, compile-time names.
 static constexpr auto members = [] consteval {
  std::array<std::meta::info, 1 + ml::runtime::kAnalysisDeviceBufferMembers.size()> slots{^^ml::runtime::AnalysisAnnotationStorage::count};
  std::ranges::copy(ml::runtime::kAnalysisDeviceBufferMembers, slots.begin() + 1);
  return slots;
 }();
 static consteval std::size_t slot(std::meta::info member) {
  for (std::size_t i = 0; i < members.size(); ++i)
   if (members[i] == member) return i;
  throw "unregistered compact readback member";
 }
 std::array<LiveMeasurement::Rectangles, members.size()> attempted{}, submitted{};
 std::array<std::atomic<std::uint64_t>, members.size()> submit_ns{};
 void record(std::size_t index, std::size_t bytes, std::uint64_t duration_ns, bool success) noexcept {
  submit_ns[index].fetch_add(duration_ns, std::memory_order_relaxed);
  attempted[index].add(bytes, 1);
  if (success) submitted[index].add(bytes, 1);
 }
 template <class Visitor>
 void for_each(Visitor&& visit) const {
  template for (constexpr auto member : members) {
   constexpr auto index = slot(member);
   visit(std::meta::identifier_of(member), attempted[index], submitted[index], submit_ns[index]);
  }
 }
};
struct AnalysisMeasurement {
 static constexpr std::uint64_t signature = 0x4d4d4c544b414e0aULL;
 std::uint64_t version = signature;
 std::atomic<bool> attached{};
 AnalysisCoverage coverage{};
 struct Crop {
  imaging::VisualRegion source{};
  std::array<char, 32> operation{}, provider{}, input_scalar{}, score_scalar{}, precision{};
  std::uint32_t input_resolution{};
  std::array<std::uint32_t, 3> scores{};
  std::uint32_t selected{}, ordered{};
  std::uint64_t key_bytes{}, eager_key_bytes{}, captured_key_bytes{}, provider_generation{};
  bool masks{}, keypoints{}, proposals{}, admitted_masks{}, admitted_keypoints{}, measure_detector{}, file_present{}, descriptor_present{}, companion_present{};
  common::io::Sha256Digest file{}, descriptor{}, companion{};
  [[nodiscard]] bool record_ranking(const ml::runtime::AnalysisRankingWork&) noexcept;
  bool operator==(const Crop&) const = default;
 };
 struct Treatment {
  capture::CaptureSessionIdentity capture{};
  std::uint64_t session{}, model{}, installation{};
  LiveGeometryIdentity geometry{};
  imaging::VisualExtent extent{};
  imaging::VisualRegion sampled{};
  std::uint32_t count{};
  std::array<Crop, ml::runtime::kMaximumAnalysisRegions> crops{};
  bool operator==(const Treatment&) const = default;
 };
 struct Window {
  MetricValues<AnalysisDuration, LiveMeasurement::Samples> durations;
  AnalysisReadbackTotals readback;
  // One writer per group. The fixture reads only after process exit.
  struct Frame {
   capture::SourceArrival arrival{};
   std::uint64_t model{}, detector_end{};
   [[nodiscard]] auto key() const noexcept { return std::tuple{arrival.session, arrival.ordinal, arrival.monotonic_ns, arrival.ingress_ns, model, detector_end}; }
   [[nodiscard]] bool valid() const noexcept { return arrival.session && arrival.ordinal && arrival.monotonic_ns && model && detector_end >= arrival.monotonic_ns; }
   bool operator==(const Frame&) const = default;
  };
  struct Provider {
   Frame frame;
   std::uint64_t settled{};
  };
  struct Commit {
   Frame frame;
   std::uint64_t produced{}, product{}, stamp{};
   bool estimated{};
   [[nodiscard]] bool valid() const noexcept { return frame.valid() && frame.detector_end <= product && product <= stamp; }
   void visit_ages(auto&& visit) const {
    const auto& endpoints = analyzed_endpoints[estimated];
    visit(endpoints.arrival.value, stamp - frame.arrival.monotonic_ns);
    if (produced && produced <= product) visit(endpoints.source.value, stamp - produced);
   }
  };
  static constexpr auto capacity = analysis_inventory_capacity;
  static_assert(capacity == std::tuple_size_v<decltype(LiveMeasurement::Samples::ns)>);
  std::array<Provider, capacity> providers{};
  std::array<Commit, capacity> commits{};
  std::uint64_t commit_count{};
  Treatment treatment{};
  std::uint64_t provider_frames{}, incomplete_frames{}, mismatched_frames{};
  std::uint64_t display_session{}, display_model{}, display_changes{}, missing_source{}, invalid_source{};
  std::uint64_t readback_failures{};
  // Each stream appends independently. Every event is assigned to the original
  // ingress interval, even if the physical reader finishes in a later one.
  template <class T, std::size_t N = capacity>
  struct Inventory {
   std::atomic<std::uint32_t> count{};
   std::array<T, N> entries{};
   void add(T value) noexcept {
    const auto index = count.fetch_add(1, std::memory_order_relaxed);
    if (index < N) entries[index] = value;
   }
  };
  struct Ready {
   capture::SourceArrival arrival{};
   std::uint64_t origin{}, gpu{};
   LiveFrameId frame{};
  };
  struct Presentation {
   capture::SourceArrival arrival{};
   std::uint64_t product{}, revision{}, detector{}, stamp{}, texture{};
   bool estimated{};
   std::uint64_t model{}, peer{};
   std::uint32_t surface{};
   std::uint64_t publication{};
  };
  struct Release {
   capture::SourceArrival arrival{};
   std::uint64_t revision{}, settled{}, allocation{}, output_bytes{}, source_epoch{}, source_generation{};
   std::uint32_t slot{}, offset{}, span{};
   bool sampled{}, edited{}, independent{}, peer{};
   std::uint64_t model{}, composition{}, device{}, transfer{};
   std::uint64_t sampled_epoch{}, sampled_generation{}, sampled_revision{}, publication{};
   std::uint32_t sampled_slot{}, sampled_offset{}, sampled_span{};
   std::uint32_t useful{}, padded{}, initialized{}, source_aliases{}, callbacks{};
   std::uint64_t pool_resident{};
   bool operator==(const Release&) const = default;
  };
  static_assert(sizeof(Presentation) == 112 && offsetof(Presentation, model) == 80);
  static_assert(sizeof(Release) == 200 && offsetof(Release, pool_resident) == 192 && offsetof(Release, model) == 96 && offsetof(Release, sampled_epoch) == 128);
  // Only the submission flag
  // selects an inventory instead of occupying a field in the mapped record.
  static constexpr auto receipt_fields = frameworks::reflection::materialize<Release>([]<class, class Fields>() consteval {
   using Receipt = frameworks::gpu::ImageReadReceipt;
   static_assert(std::is_same_v<decltype(Receipt::submission), bool>);
   static_assert(std::is_trivially_copyable_v<Release>);
   constexpr auto target = [](std::meta::info field) consteval {
    if (field == ^^Receipt::composition_ns) return ^^Release::composition;
    if (field == ^^Receipt::device_incarnation) return ^^Release::device;
    for (const auto member : Fields::members)
     if (std::meta::identifier_of(member) == std::meta::identifier_of(field)) return member;
    throw "unmapped GPU read receipt field";
   };
   constexpr auto fields = frameworks::gpu::kImageReadReceiptMembers;
   std::array<std::pair<std::meta::info, std::meta::info>, fields.size() - 1> result{};
   std::size_t count{};
   for (const auto field : fields) {
    if (field == ^^Receipt::submission) continue;
    const auto member = target(field);
    for (std::size_t i = 0; i < count; ++i)
     if (result[i].second == member) throw "duplicate GPU read receipt destination";
    result[count++] = {field, member};
   }
   if (count != result.size()) throw "incomplete GPU read receipt projection";
   return result;
  });
  Inventory<capture::SourceArrival> arrivals;
  Inventory<Ready> ready;
  Inventory<Provider> settled;
  Inventory<Presentation, 2 * capacity> physical;
  Inventory<Release, 2 * capacity> submissions, releases;
  Inventory<capture::SourceArrival, 512> trailing;
  struct Operation {
   std::uint64_t session{}, ordinal{};
   frameworks::gpu::ImageTransferSample sample{};
  };
  Inventory<Operation, 3 * capacity> operations;
  void observe_read(Release, const frameworks::gpu::ImageReadReceipt&, std::uint64_t stamp) noexcept;
  void observe(const Treatment& next, capture::SourceArrival arrival, std::uint64_t detector_end, std::uint64_t completed, bool complete) noexcept;
  void presented(Frame frame, std::uint64_t produced, std::uint64_t product, std::uint64_t stamp, bool estimated) noexcept;
 };
 std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
 std::atomic<std::uint64_t> completed{};
 // Opt-in fixture scheduling only. Capture never reads or waits on this clock.
 class SourcePhase {
 public:
  struct Reading {
   std::uint64_t stamp{}, period{}, intervals{};
   [[nodiscard]] std::uint64_t align(std::uint64_t earliest) const noexcept;
  };
  void observe(capture::SourceArrival) noexcept;
  [[nodiscard]] Reading read() const noexcept;

 private:
  // Only the capture writer accesses this bounded recent history.
  capture::SourceArrival previous_{};
  std::array<std::uint64_t, 65> recent_{};
  std::uint32_t cursor_{}, count_{};
  std::atomic<std::uint64_t> revision_{}, stamp_{}, span_{}, intervals_{};
 } source_phase;
 [[nodiscard]] static frameworks::gpu::ImageReadObserver read_observer(capture::SourceArrival, std::uint64_t model, const frameworks::gpu::ImageSourceBinding&) noexcept;
 static void arrived(capture::SourceArrival) noexcept;
 [[nodiscard]] static Window* source(capture::SourceArrival) noexcept;
 [[nodiscard]] static AnalysisMeasurement* configured() noexcept;
 [[nodiscard]] static Window* at(const LiveMeasurement::Window*) noexcept;
};
static_assert(sizeof(AnalysisMeasurement::Window::Provider) == 56 && sizeof(AnalysisMeasurement::Window::Commit) == 80);
static_assert(sizeof(AnalysisMeasurement) == 24 + sizeof(AnalysisMeasurement::windows) + sizeof(AnalysisMeasurement::SourcePhase) && alignof(AnalysisMeasurement) == 8 &&
              offsetof(AnalysisMeasurement, version) == 0 && offsetof(AnalysisMeasurement, attached) == 8 && offsetof(AnalysisMeasurement, coverage) == 9 &&
              offsetof(AnalysisMeasurement, windows) == 16);
// Source dispositions are independent of optional GPU timing. A cancelled
// retry is an intermediate event and cannot stand in for a terminal outcome.
enum class SourceDisposition : std::uint8_t {
 IngressReplaced,
 PendingReplaced,
 StalePending,
 ResultPressure,
 PreparationInterrupted,
 CancelledRetry,
 Cancelled,
 Superseded,
 Disabled,
 DrainReplaced,
 CaptureReplaced
};
MMLTK_REFLECT_ENUM(SourceDisposition)
struct SourceMeasurement {
 static constexpr std::uint64_t signature = 0x4d4d4c544b535202ULL;
 std::uint64_t version = signature;
 struct Entry {
  capture::SourceArrival arrival{};
  SourceDisposition disposition{};
  std::uint64_t producer_ns{}, replacement_ordinal{};
 };
 using Window = AnalysisMeasurement::Window::Inventory<Entry, 2 * analysis_inventory_capacity>;
 std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
 static SourceMeasurement* configured() noexcept;
 static void record(capture::SourceArrival, SourceDisposition, std::uint64_t producer_ns = 0, std::uint64_t replacement_ordinal = 0) noexcept;
};
// Independently versioned companion. Existing provider and presentation
// mappings remain unchanged. Both writers use the same physical identity.
struct GpuMeasurement {
 static constexpr std::uint64_t signature = 0x4d4d4c544b475002ULL;
 static const std::size_t source_metadata_bytes, ingress_metadata_bytes;
 std::uint64_t version = signature;
 using Provider = AnalysisMeasurement::Window::Provider;
 struct Admission {
  ml::runtime::AnalysisActivity activity{};
  std::uint64_t sample_ns{}, result_ns{}, arm_ns{}, forward_ns{};
  bool observed{}, sample_requested{};
 };
 struct Frame {
  Provider provider{};
  Admission admission{};
  std::uint64_t queue_ns{}, submit_ns{}, ready_to_dispatch_ns{}, elapsed_ns{}, input_bytes{}, output_bytes{};
  std::uint64_t issued{}, settled{}, ticket{};
  std::uint32_t crops{};
  LiveQualification qualification{};
  bool nearest{}, combined{}, installed{}, captured{}, eligible{}, originated_at_source{};
  std::array<std::uint64_t, ml::runtime::kMaximumAnalysisRegions> crop_ns{};
  std::array<std::uintptr_t, ml::runtime::kMaximumAnalysisRegions> inputs{};
 };
 struct Device {
  int ordinal{-1};
  std::array<char, 256> name{};
  std::array<std::uint8_t, 16> uuid{};
 };
 struct Layout {
  std::uint64_t slot{}, source_bytes{}, offset{}, span{}, pitch{}, grant_alignment{}, alignment{}, aligned_input_bytes{};
  bool pool{}, independent_read{};
  bool operator==(const Layout&) const = default;
 };
 struct Decision {
  Provider provider{};
  std::uint64_t elapsed_ns{};
 };
 struct Window {
  std::array<Frame, analysis_inventory_capacity> frames{};
  std::uint64_t count{};
  Device device{};
  Layout layout{};
  std::uint64_t layout_changes{};
  std::array<char, 256> reason{};
  AnalysisMeasurement::Window::Inventory<Decision> decisions;
  std::array<std::uint64_t, 4> resize_times{};
  std::uint64_t control_bytes{};
 };
 std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
 static GpuMeasurement* configured() noexcept;
 static Window* at(const LiveMeasurement::Window*) noexcept;
};
// The mmap owns its text and three score extents. Other ranking fields retain the exact native scalar type.
template <std::meta::info Field>
[[nodiscard]] consteval std::meta::info ranking_crop_member() {
 return frameworks::reflection::materialize<AnalysisMeasurement::Crop>([]<class, class Fields>() consteval {
  template for (constexpr auto member : Fields::members) {
   if constexpr (std::meta::identifier_of(member) == ml::runtime::analysis_ranking_key(Field)) {
    using Value = std::remove_cvref_t<decltype(ml::runtime::ranking_report_value<Field>(std::declval<const ml::runtime::AnalysisRankingWork&>()))>;
    using Mapped = typename[:std::meta::type_of(member):];
    using Expected = std::conditional_t<std::is_same_v<Value, std::string_view>, std::array<char, 32>, Value>;
    static_assert(std::is_same_v<Mapped, Expected>, "incompatible mapped analysis ranking field");
    return member;
   }
  }
  throw "missing mapped analysis ranking field";
 });
}
template <std::meta::info Field>
[[nodiscard]] constexpr decltype(auto) ranking_report_value(const AnalysisMeasurement::Crop& crop) noexcept {
 constexpr auto member = ranking_crop_member<Field>();
 const auto& value = crop.[:member:];
 if constexpr (std::is_same_v<typename[:std::meta::type_of(Field):], std::string_view>)
  return std::string_view(value.begin(), std::ranges::find(value, '\0'));
 else
  return (value);
}
}  // namespace mmltk::backend::media::live::performance
