#pragma once
#include "timing/live_measurement.h"
#include "live_dispatch.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "analysis_duration.h"
#include "live_capture_geometry.h"
#include "live_frame_id.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/media/capture/capture_types.h"
#include "backend/ml/runtime/analysis_ranking.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "common/io/file_digest.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include "frameworks/reflection/reflection_metadata.h"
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
/// Accumulate compact host readback traffic and submission time by native result plane.
struct AnalysisReadbackTotals {
  /// List the pending count first followed by every physically transferable device member.
  static constexpr auto members = [] consteval {
    std::array<std::meta::info, 1 + ml::runtime::kAnalysisDeviceBufferMembers.size()> slots{
      ^^ml::runtime::AnalysisAnnotationStorage::count};
    std::ranges::copy(ml::runtime::kAnalysisDeviceBufferMembers, slots.begin() + 1);
    return slots;
  }();

  /// Resolve a reflected member's counter index at compile time and reject unregistered members.
  static consteval std::size_t slot(std::meta::info member) {
    for (std::size_t i = 0; i < members.size(); ++i)
      if (members[i] == member)
        return i;
    throw "unregistered compact readback member";
  }

  /// Count all requested transfers and bytes, including refused submissions.
  std::array<LiveMeasurement::Rectangles, members.size()> attempted{};
  /// Count only transfers and bytes accepted for asynchronous readback.
  std::array<LiveMeasurement::Rectangles, members.size()> submitted{};
  /// Accumulate host submission time in nanoseconds per plane across successes and failures.
  std::array<std::atomic<std::uint64_t>, members.size()> submit_ns{};

  /// Charge one attempt to a valid plane index and include accepted work in submitted totals.
  void record(std::size_t index, std::size_t bytes, std::uint64_t duration_ns,
              bool success) noexcept {
    submit_ns[index].fetch_add(duration_ns, std::memory_order_relaxed);
    attempted[index].add(bytes, 1);
    if (success)
      submitted[index].add(bytes, 1);
  }

  /// Visit each native name with its attempted traffic, accepted traffic and submission time.
  template <class Visitor>
  void for_each(Visitor&& visit) const {
    template for (constexpr auto member : members) {
      constexpr auto index = slot(member);
      visit(std::meta::identifier_of(member), attempted[index], submitted[index], submit_ns[index]);
    }
  }
};

/// Share optional analysis observations with a fixture across matching Live measurement windows.
struct AnalysisMeasurement {
  /// Identify the expected layout of the mapped analysis companion.
  static constexpr std::uint64_t signature = 0x4d4d4c544b414e0aULL;
  /// Append this extension to the primary measurement path for analysis observations.
  static constexpr char suffix[] = ".analysis";
  /// Store the expected signature at the start of the mapped record.
  std::uint64_t version = signature;
  /// Publish that the measuring process has attached and initialized coverage.
  std::atomic<bool> attached{};
  /// Identify the accounting rule for distinct analyzed forwards.
  AnalysisCoverage coverage{};

  /// Keep an owned snapshot of geometry, ranking work and artifact identity for one analyzed crop.
  struct Crop {
    /// Locate this crop in original source pixels after applying the sampled region offset.
    imaging::VisualRegion source{};
    /// Store the ranking operation name in up to 31 bytes plus a terminator.
    std::array<char, 32> operation{};
    /// Identify the scoring implementation independently of its installation generation.
    std::array<char, 32> provider{};
    /// Record the scalar representation of the submitted input tensor.
    std::array<char, 32> input_scalar{};
    /// Retain the scalar format used for the ranking scores.
    std::array<char, 32> score_scalar{};
    /// Preserve the execution precision label when reported, leaving the array empty otherwise.
    std::array<char, 32> precision{};
    /// Require a nonzero model input resolution in pixels for complete ranking evidence.
    std::uint32_t input_resolution{};
    /// Retain all three extents of the rank-three score tensor.
    std::array<std::uint32_t, 3> scores{};
    /// Count candidates selected per score row.
    std::uint32_t selected{};
    /// Count candidates ordered within each score row.
    std::uint32_t ordered{};
    /// Report active ranking key bytes, which can alias storage retained for eager execution.
    std::uint64_t key_bytes{};
    /// Report ranking key bytes retained outside graph capture.
    std::uint64_t eager_key_bytes{};
    /// Report ranking key bytes owned by graph capture storage.
    std::uint64_t captured_key_bytes{};
    /// Identify the observed provider generation for this crop's route.
    std::uint64_t provider_generation{};
    /// Indicate that masks participated in ranking work.
    bool masks{};
    /// Indicate that keypoints participated in ranking work.
    bool keypoints{};
    /// Identify ranking work involving proposal geometry.
    bool proposals{};
    /// Record whether mask output was admitted independently of model capabilities.
    bool admitted_masks{};
    /// Record whether keypoint output was admitted for this request.
    bool admitted_keypoints{};
    /// Distinguish requests that enabled detector timing.
    bool measure_detector{};
    /// Qualify the required artifact file digest for comparison.
    bool file_present{};
    /// Mark the descriptor digest as available for this model artifact.
    bool descriptor_present{};
    /// Mark the companion digest as available for this model artifact.
    bool companion_present{};
    /// Identify model file contents by SHA-256 when the artifact is available.
    common::io::Sha256Digest file{};
    /// Retain the optional descriptor SHA-256 independently of the model file.
    common::io::Sha256Digest descriptor{};
    /// Retain the optional companion SHA-256 alongside the model artifact.
    common::io::Sha256Digest companion{};
    /// Copy native ranking fields into owned storage and report incomplete names, resolution or
    /// score rank.
    [[nodiscard]] bool record_ranking(const ml::runtime::AnalysisRankingWork&) noexcept;
    /// Compare all crop facts including provider identity, ranking shape and optional digest
    /// presence.
    bool operator==(const Crop&) const = default;
  };

  /// Describe the complete capture geometry and model configuration associated with a measured
  /// forward.
  struct Treatment {
    /// Identify the capture configuration that supplied the analyzed device view.
    capture::CaptureSessionIdentity capture{};
    /// Associate treatment evidence with the source arrival's session.
    std::uint64_t session{};
    /// Distinguish the model generation under evaluation.
    std::uint64_t model{};
    /// Identify the installed provider set used by this forward.
    std::uint64_t installation{};
    /// Distinguish capture geometry revisions within the source session.
    LiveGeometryIdentity geometry{};
    /// Bound all recorded crop regions in original source pixels.
    imaging::VisualExtent extent{};
    /// Place the sampled input rectangle within the complete source extent.
    imaging::VisualRegion sampled{};
    /// Report the number of crop outputs, including any excess that makes the treatment incomplete.
    std::uint32_t count{};
    /// Store evidence in output routing order up to the maximum analysis region count.
    std::array<Crop, ml::runtime::kMaximumAnalysisRegions> crops{};
    /// Compare the entire treatment to detect drift within a measurement interval.
    bool operator==(const Treatment&) const = default;
  };

  /// Collect bounded analysis evidence with one writer per observation group for inspection after
  /// process exit.
  struct Window {
    /// Accumulate nanosecond samples by analysis stage.
    MetricValues<AnalysisDuration, LiveMeasurement::Samples> durations;
    /// Break down compact device readback attempts and costs for this measurement interval.
    AnalysisReadbackTotals readback;

    /// Identify one measured detector forward by source arrival, model generation and detector end.
    /// Each group has one writer. The fixture reads the data after process exit.
    struct Frame {
      /// Carry the original capture clocks and ordinal through provider and display observations.
      capture::SourceArrival arrival{};
      /// Keep results from distinct model generations separate even for an identical source.
      std::uint64_t model{};
      /// Record detector completion in monotonic nanoseconds, with zero for an unmeasured endpoint.
      std::uint64_t detector_end{};

      /// Order forward observations by source session, ordinal, arrival clocks, model and detector
      /// completion.
      [[nodiscard]] auto key() const noexcept {
        return std::tuple{arrival.session,    arrival.ordinal, arrival.monotonic_ns,
                          arrival.ingress_ns, model,           detector_end};
      }

      /// Require nonzero source identity, arrival time and model with detector end no earlier than
      /// arrival.
      [[nodiscard]] bool valid() const noexcept {
        return arrival.session && arrival.ordinal && arrival.monotonic_ns && model &&
               detector_end >= arrival.monotonic_ns;
      }

      /// Match a physical display observation to the exact measured forward.
      bool operator==(const Frame&) const = default;
    };

    /// Pair a forward identity with completion of its provider work.
    struct Provider {
      /// Identify the arriving source and model whose detector endpoint was observed.
      Frame frame;
      /// Record provider settlement in steady-clock nanoseconds, including work after the detector.
      std::uint64_t settled{};
    };

    /// Associate one analyzed forward with its earliest qualifying presentation observation.
    struct Commit {
      /// Key display age measurements to the exact analyzed forward.
      Frame frame;
      /// Retain the optional producer timestamp in nanoseconds for source age calculation.
      std::uint64_t produced{};
      /// Record product time in nanoseconds between detector completion and presentation.
      std::uint64_t product{};
      /// Record the observed or estimated presentation time in monotonic nanoseconds.
      std::uint64_t stamp{};
      /// Distinguish inferred presentation timing from confirmed physical feedback.
      bool estimated{};

      /// Require a valid forward followed in order by product and presentation timestamps.
      [[nodiscard]] bool valid() const noexcept {
        return frame.valid() && frame.detector_end <= product && product <= stamp;
      }

      /// Visit arrival age and any valid source age in nanoseconds using endpoints matched to the
      /// feedback quality.
      void visit_ages(auto&& visit) const {
        const auto& endpoints = analyzed_endpoints[estimated];
        visit(endpoints.arrival.value, stamp - frame.arrival.monotonic_ns);
        if (produced && produced <= product)
          visit(endpoints.source.value, stamp - produced);
      }
    };

    /// Bound each core evidence array to the primary timing sample capacity.
    static constexpr auto capacity = analysis_inventory_capacity;
    static_assert(capacity == std::tuple_size_v<decltype(LiveMeasurement::Samples::ns)>);
    /// Keep provider observations starting and ending in this interval, including incomplete
    /// treatment evidence.
    std::array<Provider, capacity> providers{};
    /// Retain the earliest valid presentation per distinct forward sorted by its full identity.
    std::array<Commit, capacity> commits{};
    /// Count distinct commits up to capacity plus one to signal overflow while preserving known
    /// rows.
    std::uint64_t commit_count{};
    /// Use the first provider observation as the comparison baseline for this interval.
    Treatment treatment{};
    /// Count all recorded provider observations even after the bounded array fills.
    std::uint64_t provider_frames{};
    /// Count provider observations lacking complete timing, crop, artifact or ranking evidence.
    std::uint64_t incomplete_frames{};
    /// Count later provider observations that differ from the first treatment.
    std::uint64_t mismatched_frames{};
    /// Remember the capture session of the first distinct analyzed presentation.
    std::uint64_t display_session{};
    /// Remember the model generation of the first distinct analyzed presentation.
    std::uint64_t display_model{};
    /// Count additional distinct presentations whose session or model differs from the baseline.
    std::uint64_t display_changes{};
    /// Reserve a mapped counter for missing producer clocks while age reports check individual
    /// commits.
    std::uint64_t missing_source{};
    /// Reserve a mapped counter for inconsistent producer clocks while age reports validate each
    /// product.
    std::uint64_t invalid_source{};
    /// Count failed compact analysis readbacks in this interval.
    std::uint64_t readback_failures{};

    /// Append bounded events independently so delayed readers can report against the original
    /// ingress interval.
    template <class T, std::size_t N = capacity>
    struct Inventory {
      /// Count attempted appends even beyond storage capacity for overflow detection.
      std::atomic<std::uint32_t> count{};
      /// Hold the first bounded set of records for inspection after writers have stopped.
      std::array<T, N> entries{};

      /// Claim one slot atomically and skip the store when the inventory is already full.
      void add(T value) noexcept {
        const auto index = count.fetch_add(1, std::memory_order_relaxed);
        if (index < N)
          entries[index] = value;
      }
    };

    /// Link source arrival and optional producer time to publication of a GPU-ready ingress frame.
    struct Ready {
      /// Locate the ingress observation in its originating capture interval.
      capture::SourceArrival arrival{};
      /// Record producer time in nanoseconds or zero when unavailable.
      std::uint64_t origin{};
      /// Record the ingress GPU readiness timestamp in steady nanoseconds.
      std::uint64_t gpu{};
      /// Join the source observation to its Live session and frame sequence.
      LiveFrameId frame{};
    };

    /// Record individual current-generation presentation observations before aggregation by
    /// analyzed forward.
    struct Presentation {
      /// Attribute physical feedback to the original source interval.
      capture::SourceArrival arrival{};
      /// Carry the displayed product timestamp in steady nanoseconds.
      std::uint64_t product{};
      /// Identify the product revision represented by this feedback.
      std::uint64_t revision{};
      /// Retain the commit's detector end in nanoseconds when the image was analyzed.
      std::uint64_t detector{};
      /// Capture the presentation feedback's monotonic timestamp in nanoseconds.
      std::uint64_t stamp{};
      /// Match this feedback to the submitted display texture identity.
      std::uint64_t texture{};
      /// Mark physical observations timed by estimation rather than confirmation.
      bool estimated{};
      /// Identify the generation of the model associated with the displayed product.
      std::uint64_t model{};
      /// Retain the product peer epoch only when presentation feedback agrees.
      std::uint64_t peer{};
      /// Identify the surface on which the product was presented.
      std::uint32_t surface{};
      /// Correlate this display observation with the workspace publication.
      std::uint64_t publication{};
    };

    /// Join a capture grant snapshot with the workspace's submission or release receipt without
    /// retaining pixels.
    struct Release {
      /// Identify the captured source to which this read belongs.
      capture::SourceArrival arrival{};
      /// Match the received workspace product revision to the displayed image.
      std::uint64_t revision{};
      /// Stamp observation of the submission or release callback in steady nanoseconds.
      std::uint64_t settled{};
      /// Distinguish the physical workspace allocation used by the reader.
      std::uint64_t allocation{};
      /// Report the workspace output allocation size in bytes.
      std::uint64_t output_bytes{};
      /// Identify the epoch of the original capture ticket.
      std::uint64_t source_epoch{};
      /// Identify the original grant generation within its source slot.
      std::uint64_t source_generation{};
      /// Record the original capture ticket's pool slot index.
      std::uint32_t slot{};
      /// Locate the original view in bytes including the capture grant displacement.
      std::uint32_t offset{};
      /// Measure byte coverage of the original view including intervening row gaps.
      std::uint32_t span{};
      /// Indicate that the workspace actually sampled a retained DMA source.
      bool sampled{};
      /// Count an edited image only when its source was actually sampled.
      bool edited{};
      /// Mark a source lease charged to independent reader capacity.
      bool independent{};
      /// Identify a reader using the peer-device sampling path.
      bool peer{};
      /// Associate the read with the model generation passed to the observer.
      std::uint64_t model{};
      /// Record availability of composed content in steady-clock nanoseconds.
      std::uint64_t composition{};
      /// Distinguish device incarnations owning the workspace allocation.
      std::uint64_t device{};
      /// Join related receipt observations by the transfer identity supplied by the reader.
      std::uint64_t transfer{};
      /// Record the DMA ticket epoch actually sampled by the reader.
      std::uint64_t sampled_epoch{};
      /// Record the slot generation actually retained for workspace sampling.
      std::uint64_t sampled_generation{};
      /// Identify the source revision published by the sampled grant.
      std::uint64_t sampled_revision{};
      /// Preserve the workspace publication identifier from this read receipt.
      std::uint64_t publication{};
      /// Identify the pool slot actually used for workspace sampling.
      std::uint32_t sampled_slot{};
      /// Locate the sampled view in bytes including its grant displacement.
      std::uint32_t sampled_offset{};
      /// Measure the sampled byte span through its last pixel including row gaps.
      std::uint32_t sampled_span{};
      /// Count useful bytes in the original source request.
      std::uint32_t useful{};
      /// Count source grant bytes reserved after padding.
      std::uint32_t padded{};
      /// Record initialized bytes in the original grant at observer creation.
      std::uint32_t initialized{};
      /// Snapshot shared source owners when the observer is created, saturating at the unsigned
      /// 32-bit limit.
      std::uint32_t source_aliases{};
      /// Count available pool callbacks at the time of source observation.
      std::uint32_t callbacks{};
      /// Record resident bytes of the original DMA pool backing.
      std::uint64_t pool_resident{};
      /// Compare all capture and workspace receipt facts including timing.
      bool operator==(const Release&) const = default;
    };

    static_assert(sizeof(Presentation) == 112 && offsetof(Presentation, model) == 80);
    static_assert(sizeof(Release) == 200 && offsetof(Release, pool_resident) == 192 &&
                  offsetof(Release, model) == 96 && offsetof(Release, sampled_epoch) == 128);
    /// Project each receipt field once at compile time, using the submission flag solely to choose
    /// an inventory.
    static constexpr auto receipt_fields =
        frameworks::reflection::materialize<Release>([]<class, class Fields>() consteval {
          /// Use the GPU reader's native receipt type to validate the mapped projection.
          using Receipt = frameworks::gpu::ImageReadReceipt;
          static_assert(std::is_same_v<decltype(Receipt::submission), bool>);
          static_assert(std::is_trivially_copyable_v<Release>);
          constexpr auto target = [](std::meta::info field) consteval {
            if (field == ^^Receipt::composition_ns)
              return ^^Release::composition;
            if (field == ^^Receipt::device_incarnation)
              return ^^Release::device;
            for (const auto member : Fields::members)
              if (std::meta::identifier_of(member) == std::meta::identifier_of(field))
                return member;
            throw "unmapped GPU read receipt field";
          };
          constexpr auto fields = frameworks::gpu::kImageReadReceiptMembers;
          std::array<std::pair<std::meta::info, std::meta::info>, fields.size() - 1> result{};
          std::size_t count{};
          for (const auto field : fields) {
            if (field == ^^Receipt::submission)
              continue;
            const auto member = target(field);
            for (std::size_t i = 0; i < count; ++i)
              if (result[i].second == member)
                throw "duplicate GPU read receipt destination";
            result[count++] = {field, member};
          }
          if (count != result.size())
            throw "incomplete GPU read receipt projection";
          return result;
        });
    /// Record capture arrivals whose ingress time selects this interval.
    Inventory<capture::SourceArrival> arrivals;
    /// Associate each GPU-ready ingress publication with its source arrival.
    Inventory<Ready> ready;
    /// Count completed provider observations against their source interval even when completed
    /// later.
    Inventory<Provider> settled;
    /// Keep individual physical presentation observations with capacity for repeated feedback.
    Inventory<Presentation, 2 * capacity> physical;
    /// Store read submission receipts separately from delayed physical releases.
    Inventory<Release, 2 * capacity> submissions;
    /// Track physical read returns independently of when the workspace submitted them.
    Inventory<Release, 2 * capacity> releases;
    /// Keep up to 512 later arrivals within one second after this interval to bound known drain
    /// time.
    Inventory<capture::SourceArrival, 512> trailing;

    /// Correlate one image transfer observation with the source that incurred its cost.
    struct Operation {
      /// Identify the capture session of the observed pixel operation.
      std::uint64_t session{};
      /// Identify the arriving source frame within its capture session.
      std::uint64_t ordinal{};
      /// Carry the transfer kind, timing, logical traffic and physical storage costs.
      frameworks::gpu::ImageTransferSample sample{};
    };

    /// Retain up to three times the base inventory capacity for observed image transfers.
    Inventory<Operation, 3 * capacity> operations;
    /// Combine capture facts with the receipt, stamp it and route it to submission or release
    /// storage.
    void observe_read(Release, const frameworks::gpu::ImageReadReceipt&,
                      std::uint64_t stamp) noexcept;
    /// Record provider completion and count incomplete or changed treatments against the first
    /// observation.
    void observe(const Treatment& next, capture::SourceArrival arrival, std::uint64_t detector_end,
                 std::uint64_t completed, bool complete) noexcept;
    /// Insert a valid analyzed commit by identity, preferring earlier feedback and confirmation on
    /// tied timestamps.
    void presented(Frame frame, std::uint64_t produced, std::uint64_t product, std::uint64_t stamp,
                   bool estimated) noexcept;
  };

  /// Align analysis evidence arrays with the primary measurement interval indices.
  std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
  /// Count completed provider forwards even outside an active sampling interval.
  std::atomic<std::uint64_t> completed{};

  /// Publish a recent source phase for opt-in fixture scheduling without blocking capture.
  class SourcePhase {
  public:
    /// Pair the last observed ingress timestamp with an estimated average arrival period.
    struct Reading {
      /// Anchor alignment to the latest available ingress or arrival time in nanoseconds.
      std::uint64_t stamp{};
      /// Estimate nanoseconds per arrival from the contiguous recent history.
      std::uint64_t period{};
      /// Count consecutive measured spacings contributing to the average.
      std::uint64_t intervals{};
      /// Align to a midpoint for 32 or more intervals at 1 to 1000 ms cadence, preserving times
      /// before the anchor, over two seconds later or at risk of overflow.
      [[nodiscard]] std::uint64_t align(std::uint64_t earliest) const noexcept;
    };

    /// Update cadence from a valid arrival and restart history on discontinuity or clock reversal.
    void observe(capture::SourceArrival) noexcept;
    /// Return a coherent estimate or an empty reading if publication overlaps the read.
    [[nodiscard]] Reading read() const noexcept;

  private:
    /// Detect session changes, missing ordinals and nonincreasing timestamps on the capture thread.
    capture::SourceArrival previous_{};
    /// Retain the latest 65 consecutive timestamps privately on the capture writer.
    std::array<std::uint64_t, 65> recent_{};
    /// Select the circular history slot for the next accepted timestamp.
    std::uint32_t cursor_{};
    /// Track valid recent timestamps up to the fixed history capacity.
    std::uint32_t count_{};
    /// Use odd or changing revisions to reject overlapping reads without retrying.
    std::atomic<std::uint64_t> revision_{};
    /// Publish the newest source timestamp in nanoseconds alongside its history span.
    std::atomic<std::uint64_t> stamp_{};
    /// Publish elapsed nanoseconds from the oldest retained arrival to the newest.
    std::atomic<std::uint64_t> span_{};
    /// Publish the number of intervals covered by the shared time span.
    std::atomic<std::uint64_t> intervals_{};
  };

  /// Provide fixture scheduling with a cadence estimate independent of capture decisions.
  SourcePhase source_phase;

  /// Build a scalar-only read callback or return empty when unmeasured or allocation fails.
  [[nodiscard]] static frameworks::gpu::ImageReadObserver read_observer(
      capture::SourceArrival, std::uint64_t model,
      const frameworks::gpu::ImageSourceBinding&) noexcept;
  /// Update source phase and attribute validated arrivals to their ingress interval and applicable
  /// drain tails.
  static void arrived(capture::SourceArrival) noexcept;
  /// Find the mapped interval by ingress time with arrival time as fallback, returning null outside
  /// collection.
  [[nodiscard]] static Window* source(capture::SourceArrival) noexcept;
  /// Borrow the verified analysis mapping for this process or return null when unavailable.
  [[nodiscard]] static AnalysisMeasurement* configured() noexcept;
  /// Map a primary measurement window to analysis storage at the same index or return null.
  [[nodiscard]] static Window* at(const LiveMeasurement::Window*) noexcept;
};

static_assert(sizeof(AnalysisMeasurement::Window::Provider) == 56 &&
              sizeof(AnalysisMeasurement::Window::Commit) == 80);
static_assert(sizeof(AnalysisMeasurement) == 24 + sizeof(AnalysisMeasurement::windows) +
                                                 sizeof(AnalysisMeasurement::SourcePhase) &&
              alignof(AnalysisMeasurement) == 8 && offsetof(AnalysisMeasurement, version) == 0 &&
              offsetof(AnalysisMeasurement, attached) == 8 &&
              offsetof(AnalysisMeasurement, coverage) == 9 &&
              offsetof(AnalysisMeasurement, windows) == 16);
/// Classify source outcomes independently of optional CUDA timing, distinguishing retry from final
/// disposition.
enum class SourceDisposition : std::uint8_t {
  /// A newer ingress publication displaced this frame before consumption.
  IngressReplaced,
  /// A newer analysis candidate replaced the pending frame.
  PendingReplaced,
  /// A source arrival was already obsolete when offered or selected for analysis.
  StalePending,
  /// Retention or result capacity prevented this source from advancing to analysis.
  ResultPressure,
  /// Stop, cancellation or a configuration change interrupted preparation before dispatch.
  PreparationInterrupted,
  /// An unissued request remains current and has been put back for another attempt.
  CancelledRetry,
  /// An unissued request was discarded without a retry or confirmed newer replacement.
  Cancelled,
  /// A prepared or dispatched candidate lost relevance before it could yield an accepted result.
  Superseded,
  /// Analysis was unavailable, disabled or failed when the frame arrived.
  Disabled,
  /// A newer arrival displaced this candidate while draining the capture source before publication.
  DrainReplaced,
  /// A later ordinal replaced an already published candidate at capture.
  CaptureReplaced
};
MMLTK_REFLECT_ENUM(SourceDisposition)

/// Store source dispositions in an independent mapped companion keyed to the original arrivals.
struct SourceMeasurement {
  /// Validate the mapped layout used for source replacement and cancellation records.
  static constexpr std::uint64_t signature = 0x4d4d4c544b535202ULL;
  /// Append this extension to the configured path for source disposition storage.
  static constexpr char suffix[] = ".source";
  /// Identify the source observation format at the beginning of its mapping.
  std::uint64_t version = signature;

  /// Preserve the disposition and any known replacement relationship for one source arrival.
  struct Entry {
    /// Select the original measurement interval and identify the displaced or cancelled arrival.
    capture::SourceArrival arrival{};
    /// Classify the observed transition, which may precede a later terminal event.
    SourceDisposition disposition{};
    /// Keep the original producer timestamp in nanoseconds or zero when unavailable.
    std::uint64_t producer_ns{};
    /// Identify a newer ordinal in the same source session when known.
    std::uint64_t replacement_ordinal{};
  };

  /// Allow twice the base inventory capacity for multiple transitions per source.
  using Window = AnalysisMeasurement::Window::Inventory<Entry, 2 * analysis_inventory_capacity>;
  /// Index disposition observations alongside the primary measurement intervals.
  std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
  /// Borrow verified source disposition storage or return null without a usable mapping.
  static SourceMeasurement* configured() noexcept;
  /// Trace a transition when enabled and append it to the measured window of the original ingress.
  static void record(capture::SourceArrival, SourceDisposition, std::uint64_t producer_ns = 0,
                     std::uint64_t replacement_ordinal = 0) noexcept;
};

/// Collect independently versioned GPU evidence using the same physical forward identity as
/// analysis.
struct GpuMeasurement {
  /// Match the expected GPU evidence layout before writing the shared file.
  static constexpr std::uint64_t signature = 0x4d4d4c544b475002ULL;
  /// Derive the GPU companion filename from the configured measurement path.
  static constexpr char suffix[] = ".gpu";
  /// Report storage per device source generation descriptor in bytes.
  static const std::size_t source_metadata_bytes;
  /// Report storage per GPU ingress admission descriptor in bytes.
  static const std::size_t ingress_metadata_bytes;
  /// Place the expected GPU format signature at the start of the mapping.
  std::uint64_t version = signature;
  /// Reuse the provider settlement identity to join device and presentation evidence.
  using Provider = AnalysisMeasurement::Window::Provider;

  /// Collect per-request admission costs and activity before and during the forward.
  struct Admission {
    /// Accumulate allocation, binding and transfer activity attributable to this analysis request.
    ml::runtime::AnalysisActivity activity{};
    /// Measure host time spent reserving sample capacity in nanoseconds.
    std::uint64_t sample_ns{};
    /// Measure host time spent acquiring result storage in nanoseconds.
    std::uint64_t result_ns{};
    /// Measure host time spent arming source admission in nanoseconds.
    std::uint64_t arm_ns{};
    /// Report the measured detector interval in nanoseconds when available.
    std::uint64_t forward_ns{};
    /// Mark requests for which resource activity observation was enabled.
    bool observed{};
    /// Distinguish a measured sample reservation from a skipped reservation.
    bool sample_requested{};
  };

  /// Record dispatch, device completion and memory facts for one measured analysis request.
  struct Frame {
    /// Link pipeline evidence to its detector endpoint and provider settlement.
    Provider provider{};
    /// Carry activity and capacity waits collected for the same forward.
    Admission admission{};
    /// Measure nanoseconds from source arrival to forward start, returning zero for unavailable
    /// ordering.
    std::uint64_t queue_ns{};
    /// Record measured host submission duration in nanoseconds for the selected dispatch path.
    std::uint64_t submit_ns{};
    /// Measure device nanoseconds from source visibility to execution start when available.
    std::uint64_t ready_to_dispatch_ns{};
    /// Take the longest observed interval in nanoseconds from visibility to crop completion.
    std::uint64_t elapsed_ns{};
    /// Sum byte capacities of all active input tensors before alignment rounding.
    std::uint64_t input_bytes{};
    /// Record the reserved analysis result capacity in bytes.
    std::uint64_t output_bytes{};
    /// Preserve the source ordinal recorded at device issue for a captured execution.
    std::uint64_t issued{};
    /// Preserve the source ordinal recorded at physical completion of the captured execution.
    std::uint64_t settled{};
    /// Correlate the captured continuation with its source admission ticket.
    std::uint64_t ticket{};
    /// Bound the number of populated tensor address and crop timing entries.
    std::uint32_t crops{};
    /// Record the selected execution's device dispatch qualification.
    LiveQualification qualification{};
    /// Identify nearest-neighbor input resizing as opposed to bilinear sampling.
    bool nearest{};
    /// Indicate whether compatible planar crops share a resize launch.
    bool combined{};
    /// Mark setup work such as installing descriptors, preparing an execution or comparing dispatch
    /// paths.
    bool installed{};
    /// Indicate that the selected execution has a complete captured graph.
    bool captured{};
    /// Record device dispatch eligibility independently of which path actually launched.
    bool eligible{};
    /// Require a matching ticketed publication, admission and completed device ordinal for source
    /// attribution.
    bool originated_at_source{};
    /// Measure each crop's completion from device visibility in nanoseconds when timing is valid.
    std::array<std::uint64_t, ml::runtime::kMaximumAnalysisRegions> crop_ns{};
    /// Retain numeric input tensor addresses for comparison without extending their lifetime.
    std::array<std::uintptr_t, ml::runtime::kMaximumAnalysisRegions> inputs{};
  };

  /// Snapshot the active CUDA device identity when the pipeline is observed.
  struct Device {
    /// Store the driver device index or minus one when identification failed.
    int ordinal{-1};
    /// Keep the driver-reported device label in fixed mapped storage.
    std::array<char, 256> name{};
    /// Preserve the device's 16-byte CUDA identity.
    std::array<std::uint8_t, 16> uuid{};
  };

  /// Describe observed source storage and aligned tensor demand without authorizing writes to read
  /// grants.
  struct Layout {
    /// Report padded grant size in bytes or private allocation size for a nonpool frame.
    std::uint64_t slot{};
    /// Report useful grant bytes or the full private allocation capacity.
    std::uint64_t source_bytes{};
    /// Locate the first source pixel in bytes relative to its grant or allocation base.
    std::uint64_t offset{};
    /// Measure bytes through the last active pixel including internal row padding.
    std::uint64_t span{};
    /// Record the byte stride of consecutive source rows.
    std::uint64_t pitch{};
    /// Preserve requested DMA alignment in bytes when a pool backs the source.
    std::uint64_t grant_alignment{};
    /// Round each input tensor's capacity to this byte boundary for layout accounting.
    std::uint64_t alignment{};
    /// Sum byte capacities after individually rounding tensor sizes to the selected alignment.
    std::uint64_t aligned_input_bytes{};
    /// Distinguish a retained pool grant from private source storage.
    bool pool{};
    /// Indicate whether this grant consumes a separate read allowance.
    bool independent_read{};
    /// Detect any change in source layout, charging or aligned input cost.
    bool operator==(const Layout&) const = default;
  };

  /// Associate the first decision evaluation's cost with a completed provider observation.
  struct Decision {
    /// Identify the forward supplying the initial decision and its provider completion time.
    Provider provider{};
    /// Measure initial decision work in steady-clock nanoseconds within the sampled window.
    std::uint64_t elapsed_ns{};
  };

  /// Aggregate per-forward device evidence and independently arriving initial decision timings.
  struct Window {
    /// Retain the first bounded set of prepared and completed forwards in this interval.
    std::array<Frame, analysis_inventory_capacity> frames{};
    /// Count observed pipeline frames even after the evidence array fills.
    std::uint64_t count{};
    /// Record the first observed execution device as the interval baseline.
    Device device{};
    /// Keep the first observed source layout for subsequent comparisons.
    Layout layout{};
    /// Count later observations whose storage facts differ from the initial layout.
    std::uint64_t layout_changes{};
    /// Keep the latest nonempty explanation of dispatch qualification in this interval.
    std::array<char, 256> reason{};
    /// Append matching provider identities and decision durations independently of the forward
    /// writer.
    AnalysisMeasurement::Window::Inventory<Decision> decisions;
    /// Report average resize nanoseconds for nearest then bilinear sampling, combined then
    /// separate, leaving skipped trials zero.
    std::array<std::uint64_t, 4> resize_times{};
    /// Record the byte size of the pipeline control block for this configuration.
    std::uint64_t control_bytes{};
  };

  /// Pair each primary interval with the corresponding GPU observation group.
  std::array<Window, std::tuple_size_v<decltype(LiveMeasurement::windows)>> windows{};
  /// Borrow verified GPU evidence storage or return null when collection is unavailable.
  static GpuMeasurement* configured() noexcept;
  /// Select GPU evidence for a primary window or return null without a mapped counterpart.
  static Window* at(const LiveMeasurement::Window*) noexcept;
};

/// Resolve a ranking field's report key to owned crop storage and reject missing or incompatible
/// fields at compile time.
template <std::meta::info Field>
[[nodiscard]] consteval std::meta::info ranking_crop_member() {
  return frameworks::reflection::materialize<AnalysisMeasurement::Crop>(
      []<class, class Fields>() consteval {
        template for (constexpr auto member : Fields::members) {
          if constexpr (std::meta::identifier_of(member) ==
                        ml::runtime::analysis_ranking_key(Field)) {
            /// Derive the unqualified native report value type including projected score extents.
            using Value = std::remove_cvref_t<decltype(ml::runtime::ranking_report_value<Field>(
                std::declval<const ml::runtime::AnalysisRankingWork&>()))>;
            /// Inspect the actual member type retained in the shared crop record.
            using Mapped = typename[:std::meta::type_of(member):];
            /// Require owned 32-byte arrays for names and exact report types for other fields.
            using Expected = std::conditional_t<std::is_same_v<Value, std::string_view>,
                                                std::array<char, 32>, Value>;
            static_assert(std::is_same_v<Mapped, Expected>,
                          "incompatible mapped analysis ranking field");
            return member;
          }
        }
        throw "missing mapped analysis ranking field";
      });
}

/// Borrow a bounded name view or the original mapped value for as long as the crop remains alive.
template <std::meta::info Field>
[[nodiscard]] constexpr decltype(auto) ranking_report_value(
    const AnalysisMeasurement::Crop& crop) noexcept {
  constexpr auto member = ranking_crop_member<Field>();
  const auto& value = crop.[:member:];
  if constexpr (std::is_same_v<typename[:std::meta::type_of(Field):], std::string_view>)
    return std::string_view(value.begin(), std::ranges::find(value, '\0'));
  else
    return (value);
}
}  // namespace mmltk::backend::media::live::performance
