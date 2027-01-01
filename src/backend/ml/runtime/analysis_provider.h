#pragma once
#include "frameworks/gpu/image/image_geometry.h"
#include "common/math/checked_arithmetic.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <utility>
#include "analysis_capture.h"
#include "analysis_catalog.h"
#include "analysis_storage.h"
#include "analysis_terminal.h"
#include "backend_factory.h"
#include "detector_execution.h"

namespace mmltk::backend::ml::runtime {
/// Pairs a logical analysis operation with the frame it consumes.
struct AnalysisIdentity final {
  /// Distinguishes the requested analysis from other work on the same source.
  std::uint64_t operation = 0U;
  /// Identifies the source presented for this operation.
  std::uint64_t source = 0U;

  /// Require nonzero identifiers for both the operation and its source.
  [[nodiscard]] constexpr bool valid() const noexcept { return operation != 0U && source != 0U; }

  /// Match the operation and source together when associating a result.
  bool operator==(const AnalysisIdentity&) const noexcept = default;
};

/// Describes a borrowed pitched device image and the channel order needed by analysis.
struct AnalysisImageView final {
  /// Supplies the device address and extent covering every accessed image row.
  AnalysisDeviceBuffer pixels{};
  /// Row stride in bytes, large enough for all pixel channels in a row.
  std::size_t pitch_bytes = 0U;
  /// Counts source pixels per row before pitch padding.
  std::uint32_t width = 0U;
  /// Bounds the number of source rows available for region selection.
  std::uint32_t height = 0U;
  /// Requires three color components or four components including the extra channel.
  std::uint8_t channels = 0U;
  /// Identifies the CUDA device owning the source pixels.
  std::int32_t device = -1;
  /// Declares the physical RGB or BGR arrangement in storage.
  frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr;
  /// Selects the logical color order expected by the consumer.
  frameworks::gpu::SourceChannels requested_order = frameworks::gpu::SourceChannels::Bgr;

  /// Map a requested component to storage, swapping red and blue when necessary and preserving
  /// extra channels.
  [[nodiscard]] constexpr unsigned component(unsigned channel) const noexcept {
    return channel < 3 && order != requested_order ? 2U - channel : channel;
  }
};

/// Describes a recorded device dependency and the stream that produced it.
struct AnalysisCompletion final {
  /// Identifies the device on which the event was recorded.
  std::int32_t device = -1;
  /// Carries a nonzero native event handle for ordering consumers.
  std::uintptr_t event = 0U;
  /// Identifies the producing CUDA stream, allowing zero for the default stream.
  std::uintptr_t producer_stream = 0U;

  /// Require a nonnegative device and recorded event independently of the stream handle.
  [[nodiscard]] constexpr bool valid() const noexcept { return device >= 0 && event != 0U; }
};

/// Borrows one image and corresponding region outputs through provider settlement.
struct AnalysisRequest final {
  /// Binds this request to a particular operation and source.
  AnalysisIdentity identity{};
  /// Records the source capture time in nanoseconds.
  std::uint64_t captured_ns = 0U;
  /// Describes the device image containing all requested regions.
  AnalysisImageView source{};
  /// Provides a same-device dependency for completion of source writes.
  AnalysisCompletion source_ready{};
  /// One to sixteen nonempty rectangles contained in the source, listed in output order.
  std::span<const AnalysisRegion> regions{};
  /// Provide one matching, initially empty descriptor per region and retain descriptors and
  /// allocations until explicit result release.
  std::span<AnalysisAnnotationStorage> annotations{};
  /// Allows withdrawal before issue or during submission.
  std::stop_token cancellation{};
  /// Requests detector timing observation for this operation.
  bool measure_detector{};
  /// Optionally identifies the final model input already written on the consumer's ordered stream,
  /// excluding intermediate crops.
  const void* prepared_input{};
};
class AnalysisProvider;

/// Carries an analysis outcome and exclusive responsibility for settling any published device work.
class AnalysisResult final {
public:
  /// Create a result with no live provider generation.
  AnalysisResult() noexcept = default;
  /// Prevent copying the obligation to settle outstanding analysis.
  AnalysisResult(const AnalysisResult&) = delete;
  /// Disallow overwriting another result through copy assignment.
  AnalysisResult& operator=(const AnalysisResult&) = delete;

  /// Transfer the provider claim and clear the source's generation and completion metadata.
  AnalysisResult(AnalysisResult&& other) noexcept
      : owner_(std::move(other.owner_)),
        generation_(std::exchange(other.generation_, 0U)),
        identity_(std::exchange(other.identity_, {})),
        terminal_(other.terminal_),
        completed_ns_(std::exchange(other.completed_ns_, 0U)),
        output_count_(std::exchange(other.output_count_, 0U)),
        completion_(std::exchange(other.completion_, {})) {}

  /// Prevent replacing a pending claim through move assignment.
  AnalysisResult& operator=(AnalysisResult&&) = delete;
  /// Abandon a still-owned generation when the result leaves scope.
  ~AnalysisResult() noexcept;
  /// Retire outstanding work without exposing its outputs as successfully observed.
  void Abandon() noexcept;

  /// Borrow the operation and source pair associated with this outcome.
  [[nodiscard]] const AnalysisIdentity& identity() const noexcept { return identity_; }

  /// Read the current logical outcome, which may change on failed physical settlement.
  [[nodiscard]] AnalysisTerminal terminal() const noexcept { return terminal_; }

  /// Return the provider's completion timestamp in nanoseconds or zero when unavailable.
  [[nodiscard]] std::uint64_t completed_ns() const noexcept { return completed_ns_; }

  /// Return the number of region outputs associated with this result.
  [[nodiscard]] std::size_t output_count() const noexcept { return output_count_; }

  /// Borrow the event and stream dependency reported for the work.
  [[nodiscard]] const AnalysisCompletion& completion() const noexcept { return completion_; }

private:
  /// Bind validated outcome metadata to the provider generation responsible for settlement.
  AnalysisResult(std::shared_ptr<AnalysisProvider> owner, std::uint64_t generation,
                 AnalysisIdentity identity, AnalysisTerminal terminal, std::uint64_t completed_ns,
                 std::size_t output_count, AnalysisCompletion completion) noexcept
      : owner_(std::move(owner)),
        generation_(generation),
        identity_(identity),
        terminal_(terminal),
        completed_ns_(completed_ns),
        output_count_(output_count),
        completion_(completion) {}

  /// Keeps the provider alive until completion or abandonment.
  std::shared_ptr<AnalysisProvider> owner_;
  /// Restricts release to the particular lane admission that produced this receipt.
  std::uint64_t generation_ = 0U;
  /// Preserves the input operation and source for correlation.
  AnalysisIdentity identity_{};
  /// Records the logical status and any subsequent settlement failure.
  AnalysisTerminal terminal_ = AnalysisTerminal::InvalidInput;
  /// Stores the reported time of completion in nanoseconds.
  std::uint64_t completed_ns_ = 0U;
  /// Counts published region results independently of each region's detection count.
  std::size_t output_count_ = 0U;
  /// Retains the device dependency associated with the published work.
  AnalysisCompletion completion_{};

  /// Clear settlement ownership after releasing the generation.
  void Disarm() noexcept {
    owner_.reset();
    generation_ = 0U;
    completion_ = {};
  }
  friend class AnalysisProvider;
};

/// Serializes analysis on a shared lane and validates borrowed storage before and after issue.
class AnalysisProvider : public std::enable_shared_from_this<AnalysisProvider> {
public:
  /// Initialize an idle provider ready for admission under shared ownership.
  AnalysisProvider() = default;

  /// Mark the base state closed under the state lock during destruction.
  virtual ~AnalysisProvider() {
    std::lock_guard lock(state_mutex_);
    state_ = ProviderState::Closed;
  }

  /// Keep generations and active work bound to a single provider instance.
  AnalysisProvider(const AnalysisProvider&) = delete;
  /// Prevent reassignment of state retained by outstanding results.
  AnalysisProvider& operator=(const AnalysisProvider&) = delete;

  /// Verify worker admission or reactivation before frame submission, with no extra checks by
  /// default.
  virtual void VerifyAdmission(std::stop_token) const {}

  /// Report whether provider-specific priming is complete, defaulting to false.
  [[nodiscard]] virtual bool primed() const noexcept { return false; }

  /// Request independent execution sharing immutable model state or return null for ordinary
  /// factory construction.
  [[nodiscard]] virtual std::shared_ptr<AnalysisProvider> MakeLane(BorrowedCommandStream,
                                                                   std::stop_token) const {
    return {};
  }

  /// Describe the class mapping and artifact used by this provider when available.
  [[nodiscard]] virtual AnalysisCatalog catalog() const noexcept { return {}; }

  /// Report storage requirements for one admitted region and the model's actual output heads.
  [[nodiscard]] virtual AnalysisOutputCapacity capacity(AnalysisRegion) const noexcept {
    return {};
  }

  /// Request retained input bindings for a stream, returning empty storage when unsupported.
  [[nodiscard]] virtual AnalysisInput AcquireInput(std::uintptr_t) { return {}; }

  /// Request reusable inference and selection work or a diagnostic explaining why capture is
  /// unavailable.
  [[nodiscard]] virtual CapturedAnalysis Capture(const AnalysisInput&, AnalysisAnnotationStorage) {
    return {.refusal = "Provider does not supply retained TensorRT bindings"};
  }

  /// Issue one validated request through an idle shared provider, returning refusal while busy and
  /// a claim requiring settlement on success.
  [[nodiscard]] AnalysisResult Analyze(const AnalysisRequest& request) noexcept {
    std::shared_ptr<AnalysisProvider> owner = weak_from_this().lock();
    const std::uint64_t generation = ClaimIssuing(bool(owner), request.annotations);
    if (!owner) {
      return Terminal(request.identity, AnalysisTerminal::DependencyFailure);
    }
    if (generation == 0U) {
      return Terminal(request.identity, AnalysisTerminal::Refused);
    }
    if (request.cancellation.stop_requested()) {
      FinishIssue(generation, kRuntimeSuccess);
      return Terminal(request.identity, AnalysisTerminal::Cancelled);
    }
    if (request.regions.empty() && request.annotations.empty()) {
      FinishIssue(generation, kRuntimeSuccess);
      return Terminal(request.identity, AnalysisTerminal::Refused);
    }
    if (!ValidateRequest(request)) {
      FinishIssue(generation, kRuntimeSuccess);
      return Terminal(request.identity, AnalysisTerminal::InvalidInput);
    }
    const ProviderWorkResult work = DoAnalyze(request);
    const bool cancelled = request.cancellation.stop_requested();
    const bool valid = !cancelled && ValidateResult(request, work);
    if (work.physical_status != kRuntimeSuccess || !valid ||
        work.terminal != AnalysisTerminal::Completed ||
        !PublishActive(generation, work, request.annotations)) {
      const auto status =
          work.physical_status != kRuntimeSuccess ? work.physical_status : RetireIssuedWork(work);
      ClearRanking(request.annotations);
      FinishIssue(generation, status);
      return Terminal(request.identity,
                      status != kRuntimeSuccess ? AnalysisTerminal::ExecutionFailure
                      : cancelled               ? AnalysisTerminal::Cancelled
                      : valid && work.terminal != AnalysisTerminal::Completed
                          ? work.terminal
                          : AnalysisTerminal::ExecutionFailure,
                      work.completed_ns);
    }
    return AnalysisResult{std::move(owner),  generation,        work.identity,  work.terminal,
                          work.completed_ns, work.output_count, work.completion};
  }

  /// Consume a matching result and settle its counts and optional timing, returning false for a
  /// foreign result, failed completion or invalid counts.
  [[nodiscard]] bool ReleaseAfterCompletion(AnalysisResult&& result,
                                            DetectorExecution* detector = nullptr) noexcept {
    if (result.owner_.get() != this) {
      return false;
    }
    const std::shared_ptr<AnalysisProvider> keep_alive = result.owner_;
    const auto terminal = SettleAnalysis(result.generation_, true, detector);
    result.Disarm();
    static_cast<void>(keep_alive);
    if (terminal != AnalysisTerminal::Completed) {
      result.terminal_ = terminal;
      result.completed_ns_ = 0U;
      result.output_count_ = 0U;
      result.completion_ = {};
    }
    return terminal == AnalysisTerminal::Completed;
  }

  /// Read the physical failure status under the state mutex.
  [[nodiscard]] RuntimeStatus physical_status() const noexcept {
    std::lock_guard lock(state_mutex_);
    return failure_;
  }

  /// Close an idle provider or accept an already closed one, returning false on pending work or
  /// shutdown failure.
  [[nodiscard]] bool Shutdown() noexcept {
    {
      std::lock_guard lock(state_mutex_);
      if (state_ == ProviderState::Closed) {
        return true;
      }
      if (state_ != ProviderState::Idle) {
        return false;
      }
      state_ = ProviderState::Settling;
    }
    const auto status = DoShutdown();
    {
      std::lock_guard lock(state_mutex_);
      if (status != kRuntimeSuccess) {
        failure_ = status;
        return false;
      }
      state_ = ProviderState::Closed;
    }
    return true;
  }

protected:
  /// Block admission and record initialization failure when physical work cannot be proved settled.
  void FailInitialization(RuntimeStatus status) noexcept {
    std::lock_guard lock(state_mutex_);
    if (status != kRuntimeSuccess && state_ == ProviderState::Idle) {
      failure_ = status;
      state_ = ProviderState::Settling;
    }
  }

  /// Collects provider output metadata for validation before publishing a generation.
  struct ProviderWorkResult final {
    /// Must match the identity of the analysis request.
    AnalysisIdentity identity{};
    /// Reports the provider's logical disposition independently of physical status.
    AnalysisTerminal terminal = AnalysisTerminal::ExecutionFailure;
    /// Supplies a nonzero completion timestamp in nanoseconds for successful work.
    std::uint64_t completed_ns = 0U;
    /// Must match the submitted region count on success and be zero on failure.
    std::size_t output_count = 0U;
    /// Supplies the source-device completion dependency only for successfully issued work.
    AnalysisCompletion completion{};
    /// Reports physical execution failure independently of logical refusal or cancellation.
    RuntimeStatus physical_status = kRuntimeSuccess;
    /// Borrows stream-written detector timestamps retained by the lane until successful settlement.
    const DetectorExecution* detector{};
  };

  /// Issue provider-specific work on a validated request and report the outcome without throwing.
  [[nodiscard]] virtual ProviderWorkResult DoAnalyze(const AnalysisRequest& request) noexcept = 0;
  /// Confirm physical completion before any pending count or detector timing is consumed.
  [[nodiscard]] virtual RuntimeStatus ObserveCompletion(
      const AnalysisCompletion& completion) noexcept = 0;
  /// Settle issued work whose product will be abandoned or refused.
  virtual RuntimeStatus RetireIssuedWork(const ProviderWorkResult& work) noexcept = 0;
  /// Release the idle provider's resources and return the physical outcome.
  virtual RuntimeStatus DoShutdown() noexcept = 0;

private:
  /// Clear ranking observations from every borrowed annotation descriptor.
  static void ClearRanking(std::span<AnalysisAnnotationStorage> annotations) noexcept {
    for (auto& output : annotations)
      if (output.ranking)
        output.ranking.emplace();
  }
  /// Orders provider admission, outstanding work and final shutdown.
  enum class ProviderState : std::uint8_t {
    /// Allows one shared caller to claim the next generation.
    Idle,
    /// Protects request validation and provider submission from concurrent admission.
    Issuing,
    /// Reserves the lane until the published result is settled.
    Active,
    /// Blocks reuse during physical retirement and after unproved completion.
    Settling,
    /// Permanently prevents new analysis after shutdown.
    Closed,
  };

  /// Check identity, source layout, readiness and a matching empty destination for each bounded
  /// region.
  [[nodiscard]] static bool ValidateRequest(const AnalysisRequest& request) noexcept {
    if ((request.source.requested_order != frameworks::gpu::SourceChannels::Bgr &&
         request.source.requested_order != frameworks::gpu::SourceChannels::Rgb) ||
        (request.source.order != frameworks::gpu::SourceChannels::Bgr &&
         request.source.order != frameworks::gpu::SourceChannels::Rgb) ||
        !request.identity.valid() || request.source.device < 0 || request.source.width == 0U ||
        request.source.height == 0U ||
        (request.source.channels != 3U && request.source.channels != 4U) ||
        !request.source_ready.valid() || request.source_ready.device != request.source.device ||
        request.regions.empty() || request.regions.size() > kMaximumAnalysisRegions ||
        request.annotations.size() != request.regions.size()) {
      return false;
    }
    const AnalysisShape image{
      3, {request.source.height, request.source.width, request.source.channels}};
    auto accessed = AnalysisDeviceBuffer::describe(image, AnalysisElementType::Uint8);
    if (!accessed.capacity_bytes)
      return false;
    const std::size_t row_bytes =
        static_cast<std::size_t>(request.source.width) * request.source.channels;
    accessed.capacity_bytes = common::math::pitched_span_bytes(
        request.source.height, request.source.pitch_bytes, row_bytes);
    if (!request.source.pixels.covers(accessed))
      return false;
    for (std::size_t index = 0U; index < request.regions.size(); ++index) {
      const AnalysisRegion& region = request.regions[index];
      const AnalysisAnnotationStorage& output = request.annotations[index];
      if (!region.valid() || output.source_region != region || !output.count.empty() ||
          region.width > request.source.width || region.height > request.source.height ||
          region.x > request.source.width - region.width ||
          region.y > request.source.height - region.height || !ValidateAnnotationStorage(output)) {
        return false;
      }
    }
    return true;
  }

  /// Require valid supplied planes and catalog support for any available keypoint output.
  [[nodiscard]] static bool ValidateAnnotationStorage(
      const AnalysisAnnotationStorage& output) noexcept {
    return output.valid_planes(AnalysisPlaneUse::Supplied) &&
           (output.value_capacity || output.count.empty()) &&
           (!output.keypoints_available ||
            (output.class_catalog && output.class_catalog->has_keypoints()));
  }

  /// Verify response identity and require either a consistent completed product or empty failure
  /// outputs.
  [[nodiscard]] static bool ValidateResult(const AnalysisRequest& request,
                                           const ProviderWorkResult& result) noexcept {
    if (result.identity != request.identity) {
      return false;
    }
    if (result.terminal != AnalysisTerminal::Completed) {
      if (result.output_count != 0U || result.completion.valid()) {
        return false;
      }
      for (const AnalysisAnnotationStorage& output : request.annotations) {
        if (!output.count.empty()) {
          return false;
        }
      }
      return true;
    }
    if (request.cancellation.stop_requested() || result.completed_ns == 0U ||
        result.output_count != request.annotations.size() || !result.completion.valid() ||
        result.completion.device != request.source.device) {
      return false;
    }
    for (const AnalysisAnnotationStorage& output : request.annotations) {
      if (!output.count.valid(output.value_capacity) || !ValidateAnnotationStorage(output)) {
        return false;
      }
    }
    return true;
  }

  /// Return a result without a provider claim, output rows or completion dependency.
  [[nodiscard]] static AnalysisResult Terminal(const AnalysisIdentity identity,
                                               const AnalysisTerminal terminal,
                                               const std::uint64_t completed_ns = 0U) noexcept {
    return AnalysisResult{{}, 0U, identity, terminal, completed_ns, 0U, {}};
  }

  /// Reserve a nonzero generation only for an idle shared owner and clear ranking when safe.
  [[nodiscard]] std::uint64_t ClaimIssuing(
      bool managed, std::span<AnalysisAnnotationStorage> annotations) noexcept {
    std::lock_guard lock(state_mutex_);
    // Only idle or permanently closed providers have no issuing/settling reader.
    if (state_ != ProviderState::Idle && state_ != ProviderState::Closed)
      return 0U;
    ClearRanking(annotations);
    if (!managed || state_ == ProviderState::Closed)
      return 0U;
    state_ = ProviderState::Issuing;
    if (++generation_ == 0U) {
      ++generation_;
    }
    return generation_;
  }

  /// Return an unpublished generation to idle or block it on physical failure.
  void FinishIssue(const std::uint64_t generation, const RuntimeStatus status) noexcept {
    std::lock_guard lock(state_mutex_);
    if (state_ == ProviderState::Issuing && generation_ == generation) {
      failure_ = status;
      state_ = status == kRuntimeSuccess ? ProviderState::Idle : ProviderState::Settling;
    }
  }

  /// Bind issued work and borrowed descriptors to the matching generation under the state lock.
  [[nodiscard]] bool PublishActive(const std::uint64_t generation, const ProviderWorkResult& work,
                                   std::span<AnalysisAnnotationStorage> annotations) noexcept {
    std::lock_guard lock(state_mutex_);
    if (state_ == ProviderState::Issuing && generation_ == generation) {
      active_work_ = work;
      active_annotations_ = annotations;
      state_ = ProviderState::Active;
      return true;
    }
    return false;
  }

  /// Observe or retire the active generation outside the lock and expose counts only after
  /// successful completion.
  [[nodiscard]] AnalysisTerminal SettleAnalysis(const std::uint64_t generation, const bool observe,
                                                DetectorExecution* detector = nullptr) noexcept {
    ProviderWorkResult work;
    std::span<AnalysisAnnotationStorage> annotations;
    {
      std::lock_guard lock(state_mutex_);
      if (state_ != ProviderState::Active || generation != generation_)
        return AnalysisTerminal::Refused;
      state_ = ProviderState::Settling;
      work = active_work_;
      annotations = active_annotations_;
    }
    const auto status = observe ? ObserveCompletion(work.completion) : RetireIssuedWork(work);
    auto terminal = observe ? AnalysisTerminal::Completed : AnalysisTerminal::Cancelled;
    if (status == kRuntimeSuccess && observe) {
      try {
        for (auto& output : annotations)
          output.count.SettleAfterCompletion(output.value_capacity);
      } catch (...) {
        for (auto& output : annotations)
          output.count.Reset();
        terminal = AnalysisTerminal::InvalidInput;
      }
    }
    if (status != kRuntimeSuccess || terminal != AnalysisTerminal::Completed)
      ClearRanking(annotations);
    std::lock_guard lock(state_mutex_);
    if (status != kRuntimeSuccess) {
      failure_ = status;
      return AnalysisTerminal::ExecutionFailure;
    }
    if (detector)
      *detector = terminal == AnalysisTerminal::Completed && work.detector ? *work.detector
                                                                           : DetectorExecution{};
    active_work_ = {};
    active_annotations_ = {};
    state_ = ProviderState::Idle;
    return terminal;
  }

  /// Carries the physical status that may prevent further lane use.
  RuntimeStatus failure_ = kRuntimeSuccess;
  /// Borrows caller descriptors until the active generation settles.
  std::span<AnalysisAnnotationStorage> active_annotations_;
  /// Protects admission, generation checks and transitions around unlocked device operations.
  mutable std::mutex state_mutex_;
  /// Determines whether analysis, settlement or shutdown may claim the lane.
  ProviderState state_ = ProviderState::Idle;
  /// Rejects stale receipts after lane reuse and skips zero during allocation.
  std::uint64_t generation_ = 0U;
  /// Retains issued completion and timing metadata for the exclusive settling caller.
  ProviderWorkResult active_work_{};
  friend class AnalysisResult;
};

inline AnalysisResult::~AnalysisResult() noexcept {
  Abandon();
}

inline void AnalysisResult::Abandon() noexcept {
  if (owner_) {
    static_cast<void>(owner_->SettleAnalysis(generation_, false));
    Disarm();
    terminal_ = AnalysisTerminal::Cancelled;
    completed_ns_ = 0U;
    output_count_ = 0U;
  }
}
}  // namespace mmltk::backend::ml::runtime
