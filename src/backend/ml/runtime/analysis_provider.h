#pragma once
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/common/math/checked_arithmetic.h"
#include <array>
#include <meta>
#include "mmltk/frameworks/reflection/materializer.h"
#include <string>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <utility>
#include "src/backend/ml/runtime/analysis_catalog.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/analysis_terminal.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/detector_execution.h"
namespace mmltk::backend::ml::runtime {
// Optional synchronous observation of operations at their owning sites.
// No provider stores the observer or submits it with asynchronous work.
struct AnalysisActivity final {
 std::uint64_t input_allocations{},input_binding_changes{},result_allocations{},output_allocations{},selection_pools{},count_registrations{};
 std::uint64_t control_allocations{},control_registrations{},compact_readback_replacements{},compact_replacement_bytes{};
 std::uint64_t input_reuse_dependencies{},prepared_bindings{},input_writes{};
 std::uint64_t count_readback_bytes{},descriptor_upload_bytes{},receipt_readback_bytes{},graph_copy_bytes{},graph_input_copy_bytes{};
 inline static thread_local AnalysisActivity* current{};
 class Scope final {
  AnalysisActivity* previous_;
 public:
  explicit Scope(AnalysisActivity* observer) noexcept : previous_(std::exchange(current,observer)) {}
  ~Scope() {current=previous_;}
  Scope(const Scope&)=delete;
  Scope& operator=(const Scope&)=delete;
 };
};
inline constexpr auto kAnalysisActivityMembers=frameworks::reflection::materialize<AnalysisActivity>([]<class,class Fields>() consteval {
 return Fields::members;
});
constexpr AnalysisActivity& operator+=(AnalysisActivity& total,const AnalysisActivity& next) noexcept {
 template for (constexpr auto field:kAnalysisActivityMembers) total.[:field:] += next.[:field:];
 return total;
}
template<class Visitor>
constexpr void visit_analysis_activity(const AnalysisActivity& activity,Visitor&& visit) {
 template for (constexpr auto field:kAnalysisActivityMembers) visit(std::meta::identifier_of(field),activity.[:field:]);
}
struct AnalysisIdentity final {
 std::uint64_t operation = 0U;
 std::uint64_t source = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept { return operation != 0U && source != 0U; }
 bool operator==(const AnalysisIdentity&) const noexcept = default;
};
struct AnalysisImageView final {
 AnalysisDeviceBuffer pixels{};
 std::size_t pitch_bytes = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 std::uint8_t channels = 0U;
 std::int32_t device = -1;
 frameworks::gpu::SourceChannels order=frameworks::gpu::SourceChannels::Bgr;
 frameworks::gpu::SourceChannels requested_order=frameworks::gpu::SourceChannels::Bgr;
 // Return the physical index of a component in the requested clean view.
 [[nodiscard]] constexpr unsigned component(unsigned channel) const noexcept {
  return channel<3 && order!=requested_order ? 2U-channel : channel;
 }
};
struct AnalysisCompletion final {
 std::int32_t device = -1;
 std::uintptr_t event = 0U;
 std::uintptr_t producer_stream = 0U;
 // A recorded event on the selected device may come from its default stream (handle zero).
 [[nodiscard]] constexpr bool valid() const noexcept { return device >= 0 && event != 0U; }
};
// A retained model input belongs to one exclusively installed lane. The Live
// worker settles every branch before borrowing any of these destinations again.
struct AnalysisInput final {
 RuntimeTensorBuffer tensor{};
 std::array<float,3> mean{}, stddev{};
};
struct CapturedAnalysis final {
 std::uintptr_t inference{}, selection{};
 std::int64_t* count_readback{};
 std::shared_ptr<void> scratch{};
 AnalysisAnnotationStorage product{};
 std::string refusal{};
};
struct AnalysisRequest final {
 AnalysisIdentity identity{};
 std::uint64_t captured_ns = 0U;
 AnalysisImageView source{};
 AnalysisCompletion source_ready{};
 std::span<const AnalysisRegion> regions{};
 // The caller retains every allocation and descriptor until it explicitly
 // releases the completed AnalysisResult through the provider.
 std::span<AnalysisAnnotationStorage> annotations{};
 std::stop_token cancellation{};
 bool measure_detector{};
 // A nonzero address identifies the final input written on the consumer's
 // ordered stream, never an intermediate crop.
 const void* prepared_input{};
};
class AnalysisProvider;
class AnalysisResult final {
public:
 AnalysisResult() noexcept = default;
 AnalysisResult(const AnalysisResult&) = delete;
 AnalysisResult& operator=(const AnalysisResult&) = delete;
 AnalysisResult(AnalysisResult&& other) noexcept
     : owner_(std::move(other.owner_)),
       generation_(std::exchange(other.generation_, 0U)),
       identity_(std::exchange(other.identity_, {})),
       terminal_(other.terminal_),
       completed_ns_(std::exchange(other.completed_ns_, 0U)),
       output_count_(std::exchange(other.output_count_, 0U)),
       completion_(std::exchange(other.completion_, {})) {}
 AnalysisResult& operator=(AnalysisResult&&) = delete;
 ~AnalysisResult() noexcept;
 void Abandon() noexcept;
 [[nodiscard]] const AnalysisIdentity& identity() const noexcept { return identity_; }
 [[nodiscard]] AnalysisTerminal terminal() const noexcept { return terminal_; }
 [[nodiscard]] std::uint64_t completed_ns() const noexcept { return completed_ns_; }
 [[nodiscard]] std::size_t output_count() const noexcept { return output_count_; }
 [[nodiscard]] const AnalysisCompletion& completion() const noexcept { return completion_; }
 [[nodiscard]] bool owns_in_flight_work() const noexcept { return static_cast<bool>(owner_); }

private:
 AnalysisResult(std::shared_ptr<AnalysisProvider> owner, std::uint64_t generation, AnalysisIdentity identity, AnalysisTerminal terminal, std::uint64_t completed_ns, std::size_t output_count,
  AnalysisCompletion completion) noexcept
     : owner_(std::move(owner)), generation_(generation), identity_(identity), terminal_(terminal), completed_ns_(completed_ns), output_count_(output_count), completion_(completion) {}
 std::shared_ptr<AnalysisProvider> owner_;
 std::uint64_t generation_ = 0U;
 AnalysisIdentity identity_{};
 AnalysisTerminal terminal_ = AnalysisTerminal::InvalidInput;
 std::uint64_t completed_ns_ = 0U;
 std::size_t output_count_ = 0U;
 AnalysisCompletion completion_{};
 void Disarm() noexcept {
  owner_.reset();
  generation_ = 0U;
  completion_ = {};
 }
 friend class AnalysisProvider;
};
class AnalysisProvider : public std::enable_shared_from_this<AnalysisProvider> {
public:
 AnalysisProvider() = default;
 virtual ~AnalysisProvider() {
  std::lock_guard lock(state_mutex_);
  state_ = ProviderState::Closed;
 }
 AnalysisProvider(const AnalysisProvider&) = delete;
 AnalysisProvider& operator=(const AnalysisProvider&) = delete;
 // Worker admission and retained-provider reactivation. Frame submission uses the admitted state.
 virtual void VerifyAdmission(std::stop_token) const {}
 [[nodiscard]] virtual bool primed() const noexcept { return false; }
 [[nodiscard]] virtual AnalysisCatalog catalog() const noexcept { return {}; }
 // Storage for one admitted region, including only the model's actual output heads.
 [[nodiscard]] virtual AnalysisOutputCapacity capacity(AnalysisRegion) const noexcept { return {}; }
 [[nodiscard]] virtual AnalysisInput AcquireInput(std::uintptr_t) { return {}; }
 [[nodiscard]] virtual CapturedAnalysis Capture(const AnalysisInput&, AnalysisAnnotationStorage) {
  return {.refusal = "Provider does not supply retained TensorRT bindings"};
 }
 [[nodiscard]] AnalysisResult Analyze(const AnalysisRequest& request) noexcept {
  std::shared_ptr<AnalysisProvider> owner = weak_from_this().lock();
  const std::uint64_t generation = ClaimIssuing(bool(owner), request.annotations);
  if (!owner) { return Terminal(request.identity, AnalysisTerminal::DependencyFailure); }
  if (generation == 0U) { return Terminal(request.identity, AnalysisTerminal::Refused); }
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
  if (work.physical_status != kRuntimeSuccess || !valid || work.terminal != AnalysisTerminal::Completed || !PublishActive(generation, work, request.annotations)) {
   const auto status = work.physical_status != kRuntimeSuccess ? work.physical_status : RetireIssuedWork(work);
   ClearRanking(request.annotations);
   FinishIssue(generation, status);
   return Terminal(request.identity,
    status != kRuntimeSuccess                                ? AnalysisTerminal::ExecutionFailure
    : cancelled                                              ? AnalysisTerminal::Cancelled
     : valid && work.terminal != AnalysisTerminal::Completed ? work.terminal
                                                             : AnalysisTerminal::ExecutionFailure,
    work.completed_ns);
  }
  return AnalysisResult{std::move(owner), generation, work.identity, work.terminal, work.completed_ns, work.output_count, work.completion};
 }
 [[nodiscard]] bool ReleaseAfterCompletion(AnalysisResult&& result, DetectorExecution* detector = nullptr) noexcept {
  if (result.owner_.get() != this) { return false; }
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
 [[nodiscard]] RuntimeStatus physical_status() const noexcept {
  std::lock_guard lock(state_mutex_);
  return failure_;
 }
 [[nodiscard]] bool Shutdown() noexcept {
  {
   std::lock_guard lock(state_mutex_);
   if (state_ == ProviderState::Closed) { return true; }
   if (state_ != ProviderState::Idle) { return false; }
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
 // Initialization may discover unproved CUDA work before a submission exists.
 // Keep the provider unavailable and carry its first cause to its stream owner.
 void FailInitialization(RuntimeStatus status) noexcept {
  std::lock_guard lock(state_mutex_);
  if (status != kRuntimeSuccess && state_ == ProviderState::Idle) {
   failure_ = status;
   state_ = ProviderState::Settling;
  }
 }
 struct ProviderWorkResult final {
  AnalysisIdentity identity{};
  AnalysisTerminal terminal = AnalysisTerminal::ExecutionFailure;
  std::uint64_t completed_ns = 0U;
  std::size_t output_count = 0U;
  AnalysisCompletion completion{};
  RuntimeStatus physical_status = kRuntimeSuccess;
  // The lane retains these stream-written timestamps until successful physical settlement.
  const DetectorExecution* detector{};
 };
 [[nodiscard]] virtual ProviderWorkResult DoAnalyze(const AnalysisRequest& request) noexcept = 0;
 [[nodiscard]] virtual RuntimeStatus ObserveCompletion(const AnalysisCompletion& completion) noexcept = 0;
 virtual RuntimeStatus RetireIssuedWork(const ProviderWorkResult& work) noexcept = 0;
 virtual RuntimeStatus DoShutdown() noexcept = 0;

private:
 static void ClearRanking(std::span<AnalysisAnnotationStorage> annotations) noexcept {
  for (auto& output : annotations)
   if (output.ranking) output.ranking.emplace();
 }
 enum class ProviderState : std::uint8_t {
  Idle,
  Issuing,
  Active,
  Settling,
  Closed,
 };
 [[nodiscard]] static bool ValidateRequest(const AnalysisRequest& request) noexcept {
  if ((request.source.requested_order!=frameworks::gpu::SourceChannels::Bgr && request.source.requested_order!=frameworks::gpu::SourceChannels::Rgb) ||
      (request.source.order!=frameworks::gpu::SourceChannels::Bgr && request.source.order!=frameworks::gpu::SourceChannels::Rgb) ||
      !request.identity.valid() || request.source.device < 0 || request.source.width == 0U || request.source.height == 0U || (request.source.channels != 3U && request.source.channels != 4U) ||
      !request.source_ready.valid() || request.source_ready.device != request.source.device || request.regions.empty() || request.regions.size() > kMaximumAnalysisRegions ||
      request.annotations.size() != request.regions.size()) {
   return false;
  }
  const AnalysisShape image{3, {request.source.height, request.source.width, request.source.channels}};
  auto accessed = AnalysisDeviceBuffer::describe(image, AnalysisElementType::Uint8);
  if (!accessed.capacity_bytes) return false;
  const std::size_t row_bytes = static_cast<std::size_t>(request.source.width) * request.source.channels;
  accessed.capacity_bytes = common::math::pitched_span_bytes(request.source.height, request.source.pitch_bytes, row_bytes);
  if (!request.source.pixels.covers(accessed)) return false;
  for (std::size_t index = 0U; index < request.regions.size(); ++index) {
   const AnalysisRegion& region = request.regions[index];
   const AnalysisAnnotationStorage& output = request.annotations[index];
   if (!region.valid() || output.source_region != region || !output.count.empty() || region.width > request.source.width || region.height > request.source.height ||
       region.x > request.source.width - region.width || region.y > request.source.height - region.height || !ValidateAnnotationStorage(output)) {
    return false;
   }
  }
  return true;
 }
 [[nodiscard]] static bool ValidateAnnotationStorage(const AnalysisAnnotationStorage& output) noexcept {
  return output.valid_planes(AnalysisPlaneUse::Supplied) && (output.value_capacity || output.count.empty()) &&
         (!output.keypoints_available || (output.class_catalog && output.class_catalog->has_keypoints()));
 }
 [[nodiscard]] static bool ValidateResult(const AnalysisRequest& request, const ProviderWorkResult& result) noexcept {
  if (result.identity != request.identity) { return false; }
  if (result.terminal != AnalysisTerminal::Completed) {
   if (result.output_count != 0U || result.completion.valid()) { return false; }
   for (const AnalysisAnnotationStorage& output : request.annotations) {
    if (!output.count.empty()) { return false; }
   }
   return true;
  }
  if (request.cancellation.stop_requested() || result.completed_ns == 0U || result.output_count != request.annotations.size() || !result.completion.valid() ||
      result.completion.device != request.source.device) {
   return false;
  }
  for (const AnalysisAnnotationStorage& output : request.annotations) {
   if (!output.count.valid(output.value_capacity) || !ValidateAnnotationStorage(output)) { return false; }
  }
  return true;
 }
 [[nodiscard]] static AnalysisResult Terminal(const AnalysisIdentity identity, const AnalysisTerminal terminal, const std::uint64_t completed_ns = 0U) noexcept {
  return AnalysisResult{{}, 0U, identity, terminal, completed_ns, 0U, {}};
 }
 [[nodiscard]] std::uint64_t ClaimIssuing(bool managed, std::span<AnalysisAnnotationStorage> annotations) noexcept {
  std::lock_guard lock(state_mutex_);
  // Only idle or permanently closed providers have no issuing/settling reader.
  if (state_ != ProviderState::Idle && state_ != ProviderState::Closed) return 0U;
  ClearRanking(annotations);
  if (!managed || state_ == ProviderState::Closed) return 0U;
  state_ = ProviderState::Issuing;
  if (++generation_ == 0U) { ++generation_; }
  return generation_;
 }
 void FinishIssue(const std::uint64_t generation, const RuntimeStatus status) noexcept {
  std::lock_guard lock(state_mutex_);
  if (state_ == ProviderState::Issuing && generation_ == generation) {
   failure_ = status;
   state_ = status == kRuntimeSuccess ? ProviderState::Idle : ProviderState::Settling;
  }
 }
 [[nodiscard]] bool PublishActive(const std::uint64_t generation, const ProviderWorkResult& work, std::span<AnalysisAnnotationStorage> annotations) noexcept {
  std::lock_guard lock(state_mutex_);
  if (state_ == ProviderState::Issuing && generation_ == generation) {
   active_work_ = work;
   active_annotations_ = annotations;
   state_ = ProviderState::Active;
   return true;
  }
  return false;
 }
 [[nodiscard]] AnalysisTerminal SettleAnalysis(const std::uint64_t generation, const bool observe, DetectorExecution* detector = nullptr) noexcept {
  ProviderWorkResult work;
  std::span<AnalysisAnnotationStorage> annotations;
  {
   std::lock_guard lock(state_mutex_);
   if (state_ != ProviderState::Active || generation != generation_) return AnalysisTerminal::Refused;
   state_ = ProviderState::Settling;
   work = active_work_;
   annotations = active_annotations_;
  }
  const auto status = observe ? ObserveCompletion(work.completion) : RetireIssuedWork(work);
  auto terminal = observe ? AnalysisTerminal::Completed : AnalysisTerminal::Cancelled;
  if (status == kRuntimeSuccess && observe) {
   try {
    for (auto& output : annotations) output.count.SettleAfterCompletion(output.value_capacity);
   } catch (...) {
    for (auto& output : annotations) output.count.Reset();
    terminal = AnalysisTerminal::InvalidInput;
   }
  }
  if (status != kRuntimeSuccess || terminal != AnalysisTerminal::Completed) ClearRanking(annotations);
  std::lock_guard lock(state_mutex_);
  if (status != kRuntimeSuccess) {
   failure_ = status;
   return AnalysisTerminal::ExecutionFailure;
  }
  if (detector) *detector = terminal == AnalysisTerminal::Completed && work.detector ? *work.detector : DetectorExecution{};
  active_work_ = {};
  active_annotations_ = {};
  state_ = ProviderState::Idle;
  return terminal;
 }
 RuntimeStatus failure_ = kRuntimeSuccess;
 std::span<AnalysisAnnotationStorage> active_annotations_;
 mutable std::mutex state_mutex_;
 ProviderState state_ = ProviderState::Idle;
 std::uint64_t generation_ = 0U;
 ProviderWorkResult active_work_{};
 friend class AnalysisResult;
};
inline AnalysisResult::~AnalysisResult() noexcept { Abandon(); }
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
