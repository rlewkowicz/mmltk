#pragma once
#include "element_width.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "detector_execution.h"
#include "common/io/file_digest.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <meta>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace mmltk::backend::ml::runtime {
/// Carries native execution and retirement status across the runtime boundary.
using RuntimeStatus = std::int32_t;
/// Identifies successful physical execution or cleanup with a zero status.
inline constexpr RuntimeStatus kRuntimeSuccess = 0;
/// Bounds the tensor descriptor to eight logical dimensions.
inline constexpr std::size_t kMaximumRuntimeRank = 8U;
/// Limits the number of named model outputs to sixteen.
inline constexpr std::size_t kMaximumRuntimeOutputs = 16U;
/// Selects the execution implementation used to load a model.
enum class RuntimeBackendKind : std::uint8_t {
  /// Runs an ONNX model through the ONNX Runtime backend.
  Onnx,
  /// Executes a compiled or newly prepared TensorRT engine.
  TensorRt,
};
/// Identifies scalar storage in runtime model descriptors and bound tensors.
enum class RuntimeElementType : std::uint8_t {
  /// Specifies half-precision float storage occupying two bytes per element.
  Float16,
  /// Specifies single-precision float storage occupying four bytes per element.
  Float32,
  /// Specifies four-byte signed integer tensor values.
  Int32,
  /// Specifies eight-byte signed integer tensor values.
  Int64,
  /// Specifies single-byte boolean tensor storage.
  Bool,
};
MMLTK_REFLECT_ENUM(RuntimeElementType)

/// Pairs a reporting name with the scalar's storage width.
struct RuntimeElement final {
  /// Borrows the lowercase spelling derived from the element type.
  std::string_view name;
  /// Gives the number of bytes required for one scalar.
  std::size_t bytes;
};

/// Builds lowercase scalar metadata at compile time and rejects repeated type ordinals or a missing
/// byte width.
inline constexpr auto kRuntimeElements = [] consteval {
  constexpr auto types = frameworks::reflection::enum_entries<RuntimeElementType>();
  std::array<RuntimeElement, types.size()> elements{};
  for (auto [name, type] : types) {
    auto& element = elements.at(std::to_underlying(type));
    if (element.bytes || !element_width(type))
      throw "missing or duplicate runtime element width";
    std::string spelling(name);
    for (auto& c : spelling)
      if (c >= 'A' && c <= 'Z')
        c += 'a' - 'A';
    element = {std::define_static_string(spelling), element_width(type)};
  }
  return elements;
}();

/// Look up scalar metadata or return empty metadata for an unknown ordinal.
[[nodiscard]] constexpr RuntimeElement runtime_element(RuntimeElementType type) noexcept {
  const auto index = std::to_underlying(type);
  return index < kRuntimeElements.size() ? kRuntimeElements[index] : RuntimeElement{};
}

/// Describes a caller-owned CUDA stream with availability separate from handle value.
struct BorrowedCommandStream final {
  /// Holds the raw stream address, including zero for the default stream.
  std::uintptr_t native_handle = 0U;
  /// Marks an explicitly supplied stream even when its numeric handle is zero.
  bool valid = false;

  /// Check whether the caller supplied a stream to borrow.
  [[nodiscard]] explicit operator bool() const noexcept { return valid; }

  /// Compare both the native handle and the presence flag.
  bool operator==(const BorrowedCommandStream&) const noexcept = default;
};

/// Preserves a CUDA failure code alongside the operation that reported it.
class CudaOperationError final : public std::runtime_error {
public:
  /// Construct a diagnostic with the named operation and CUDA error text.
  CudaOperationError(RuntimeStatus status, std::string_view operation);
  /// Throw a typed operation error for any nonzero runtime status.
  static void Check(RuntimeStatus status, const char* operation);

  /// Return the original CUDA status without parsing the diagnostic.
  [[nodiscard]] RuntimeStatus status() const noexcept { return status_; }

private:
  /// Stores the physical error value used by failure classification.
  RuntimeStatus status_ = kRuntimeSuccess;
};

/// Defines the nonthrowing callback that extracts a physical status from an exception.
using RuntimeFailureClassifier = RuntimeStatus(const std::exception_ptr&) noexcept;
/// Exclude memory allocation refusal from physical execution failures and preserve other statuses.
[[nodiscard]] RuntimeStatus runtime_physical_failure(RuntimeStatus) noexcept;
/// Inspect CUDA and nested image exceptions for a physical failure, returning success when none is
/// identified.
[[nodiscard]] RuntimeStatus runtime_physical_failure(const std::exception_ptr&) noexcept;
/// After ending capture once, rethrow the issuing failure and preserve independent cleanup failures
/// separately, ignoring invalidation caused by unsupported capture.
void finish_capture(std::exception_ptr issue, std::exception_ptr cleanup,
                    RuntimeFailureClassifier&);

/// Stores a bounded tensor shape suitable for model metadata and resolved bindings.
struct RuntimeShape final {
  /// Counts the leading extents that describe actual tensor axes.
  std::uint8_t rank = 0U;
  /// Holds signed dimensions including dynamic declarations in model metadata.
  std::array<std::int64_t, kMaximumRuntimeRank> extents{};

  /// Copy dimensions into bounded storage and throw with the supplied diagnostic on excessive rank.
  [[nodiscard]] static RuntimeShape From(
      std::span<const std::int64_t> axes,
      const char* diagnostic = "runtime tensor rank exceeds the public bound") {
    if (axes.size() > kMaximumRuntimeRank)
      throw std::runtime_error(diagnostic);
    RuntimeShape shape{.rank = static_cast<std::uint8_t>(axes.size())};
    std::ranges::copy(axes, shape.extents.begin());
    return shape;
  }

  /// Borrow only the declared dimensions and reject a rank exceeding storage.
  [[nodiscard]] std::span<const std::int64_t> active(
      const char* diagnostic = "runtime tensor rank exceeds the public bound") const {
    if (rank > extents.size())
      throw std::invalid_argument(diagnostic);
    return {extents.data(), rank};
  }

  /// Inspect each visited axis before multiplication and return zero for nonpositive extents or a
  /// count above the limit.
  template <class Inspect>
  [[nodiscard]] std::size_t elements(std::size_t limit, Inspect inspect) const {
    std::size_t count = 1, axis = 0;
    for (const auto extent : active()) {
      inspect(axis++, extent);
      if (extent <= 0 || static_cast<std::size_t>(extent) > limit / count)
        return 0;
      count *= static_cast<std::size_t>(extent);
    }
    return count <= limit ? count : 0;
  }

  /// Compare rank and active dimensions without considering unused storage.
  [[nodiscard]] constexpr bool operator==(const RuntimeShape& other) const noexcept {
    return rank == other.rank &&
           std::equal(extents.begin(),
                      extents.begin() + std::min<std::size_t>(rank, extents.size()),
                      other.extents.begin());
  }
};

/// Describes a named model input or output independently of its allocation.
struct RuntimeTensorDescriptor final {
  /// Identifies the binding in the loaded model.
  std::string name;
  /// Declares fixed dimensions and any axes resolved at execution.
  RuntimeShape shape{};
  /// Specifies the scalar representation required for a compatible binding.
  RuntimeElementType element_type = RuntimeElementType::Float32;
};

/// Bounds the supported input shapes for a model with dynamic dimensions.
struct RuntimeInputProfile final {
  /// Sets the smallest admitted dimensions for this input profile.
  RuntimeShape minimum;
  /// Sets the largest admitted dimensions for this input profile.
  RuntimeShape maximum;
};

/// Describes the model and the ordered tensor set expected by a runtime lane.
struct RuntimeModelInfo final {
  /// Records the source model location associated with these descriptors.
  std::filesystem::path model_path;
  /// Defines the single required input binding.
  RuntimeTensorDescriptor input;
  /// Stores output descriptors in the order expected by submission.
  std::array<RuntimeTensorDescriptor, kMaximumRuntimeOutputs> outputs{};
  /// Bounds the initialized prefix of output descriptors.
  std::size_t output_count = 0U;
  /// Supplies dynamic input limits when the backend exposes them.
  std::optional<RuntimeInputProfile> input_profile{};
};
/// Distinguishes a product inference from work preparing a lane for reuse.
enum class RuntimeExecutionPurpose : std::uint8_t {
  /// Submit a model run for consumption by the requesting operation.
  Inference,
  /// Warm the execution path before regular inference begins.
  Prime
};

/// Borrows typed device memory whose capacity must cover its resolved dimensions.
struct RuntimeTensorBuffer final {
  /// Points to the device allocation retained through physical completion.
  void* device_data = nullptr;
  /// Gives the number of accessible bytes beginning at the device pointer.
  std::size_t capacity_bytes = 0U;
  /// Specifies the supplied tensor's logical dimensions.
  RuntimeShape shape{};
  /// Declares the scalar type actually represented by device memory.
  RuntimeElementType element_type = RuntimeElementType::Float32;
  /// Compare pointer identity, capacity, shape and scalar representation.
  constexpr bool operator==(const RuntimeTensorBuffer&) const noexcept = default;
};

/// Borrows synchronous submission callbacks while their stream-ordered effects can outlive the
/// call.
struct RuntimeContinuation final {
  /// Optionally queue work on the lane's device and stream before recording completion.
  std::optional<std::function_ref<void(std::int32_t, std::uintptr_t)>> enqueue{};
  /// Points to detector timestamps that must remain writable through physical settlement.
  DetectorExecution* timing{};
};

/// Provides synchronous hooks for preparing outputs and withdrawing a failed submission.
struct RuntimeOutputBinding final {
  /// Optionally bind outputs on the selected device and stream before tensor validation.
  std::optional<
      std::function_ref<void(std::int32_t, std::uintptr_t, std::span<RuntimeTensorBuffer>)>>
      bind{};
  /// Withdraw failed logical products without throwing after settlement or retention of their
  /// physical storage.
  std::optional<std::function_ref<void() noexcept>> discard{};
};
class RuntimeBackend;

/// Represents the exclusive receipt for work issued on a runtime lane.
class RuntimeSubmission final {
public:
  /// Create an empty receipt without an owning backend.
  RuntimeSubmission() noexcept = default;
  /// Require exclusive ownership of the lane's completion obligation.
  RuntimeSubmission(const RuntimeSubmission&) = delete;
  /// Prohibit copying a receipt over an existing submission.
  RuntimeSubmission& operator=(const RuntimeSubmission&) = delete;

  /// Transfer the active lane claim and invalidate the source receipt.
  RuntimeSubmission(RuntimeSubmission&& other) noexcept
      : owner_(std::move(other.owner_)),
        generation_(std::exchange(other.generation_, 0U)),
        device_(std::exchange(other.device_, -1)),
        stream_(std::exchange(other.stream_, {})),
        completion_event_(std::exchange(other.completion_event_, 0U)),
        output_count_(std::exchange(other.output_count_, 0U)) {}

  /// Disallow overwriting an unsettled receipt through move assignment.
  RuntimeSubmission& operator=(RuntimeSubmission&&) = delete;
  /// Retire any outstanding generation on destruction without throwing.
  ~RuntimeSubmission() noexcept;
  /// Ask the owner to retire this generation and clear its receipt.
  void Abandon() noexcept;

  /// Check whether the receipt still holds an owning backend reference.
  [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(owner_); }

  /// Return the lane generation identifying this particular submission.
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

  /// Return the execution device ordinal or the invalid sentinel after disarming.
  [[nodiscard]] std::int32_t device() const noexcept { return device_; }

  /// Borrow the command stream used to submit this work.
  [[nodiscard]] BorrowedCommandStream stream() const noexcept { return stream_; }

  /// Return the native event marking the end of the submitted work.
  [[nodiscard]] std::uintptr_t completion_event() const noexcept { return completion_event_; }

  /// Return the number of output tensor bindings covered by the receipt.
  [[nodiscard]] std::size_t output_count() const noexcept { return output_count_; }

private:
  /// Attach a verified native submission to the backend and generation that must settle it.
  RuntimeSubmission(std::shared_ptr<RuntimeBackend> owner, std::uint64_t generation,
                    std::int32_t device, BorrowedCommandStream stream,
                    std::uintptr_t completion_event, std::size_t output_count) noexcept
      : owner_(std::move(owner)),
        generation_(generation),
        device_(device),
        stream_(stream),
        completion_event_(completion_event),
        output_count_(output_count) {}

  /// Keeps the lane alive while responsibility for completion remains outstanding.
  std::shared_ptr<RuntimeBackend> owner_;
  /// Distinguishes this receipt from earlier uses of the same lane.
  std::uint64_t generation_ = 0U;
  /// Remembers the device associated with the recorded completion event.
  std::int32_t device_ = -1;
  /// Preserves stream identity for consumers ordering work against the submission.
  BorrowedCommandStream stream_{};
  /// Names the completion event borrowed from the active lane.
  std::uintptr_t completion_event_ = 0U;
  /// Records the number of validated output bindings.
  std::size_t output_count_ = 0U;

  /// Release the backend claim and restore the invalid receipt sentinels.
  void Disarm() noexcept {
    owner_.reset();
    generation_ = 0U;
    device_ = -1;
    stream_ = {};
    completion_event_ = 0U;
    output_count_ = 0U;
  }
  friend class RuntimeBackend;
};
class TensorRtEngine;

/// Collects backend selection, artifact sources, device placement and precision policy.
struct RuntimeBackendOptions final {
  /// Chooses ONNX Runtime or TensorRT for model construction.
  RuntimeBackendKind kind = RuntimeBackendKind::Onnx;
  /// Names the model or engine to load when constructing the runtime.
  std::filesystem::path model_path;
  /// Supplies an optional destination for a compiled model.
  std::filesystem::path save_compiled_model_path{};
  /// Selects the nonnegative CUDA device for the execution lane.
  std::int32_t device = 0;
  /// Uses the caller's stream when supplied and otherwise requests an owned stream.
  BorrowedCommandStream command_stream{};
  /// Permits half-precision execution when the selected implementation supports it.
  bool allow_fp16 = true;
  /// Controls whether the backend may use TensorFloat-32 operations.
  bool allow_tf32 = true;
  /// Shares an uncancelled TensorRT engine matching the requested device and model path across
  /// independent contexts.
  std::shared_ptr<const TensorRtEngine> prepared_engine{};
  /// Supplies nonempty self-contained ONNX bytes shared across independently constructed ONNX
  /// sessions.
  std::shared_ptr<const std::string> onnx_bytes{};
  /// Binds a TensorRT file load to an admitted snapshot and SHA-256 digest, excluding prepared
  /// engines.
  std::shared_ptr<const common::io::FileDigests> serialized_engine_file{};
};

/// Owns a serialized execution lane with one outstanding submission and explicit physical
/// settlement.
class RuntimeBackend : public std::enable_shared_from_this<RuntimeBackend> {
public:
  /// Destroy the backend after the shared owner has closed its resources.
  virtual ~RuntimeBackend();
  /// Disallow copying a backend with live device state.
  RuntimeBackend(const RuntimeBackend&) = delete;
  /// Keep active receipts bound to their original backend identity.
  RuntimeBackend& operator=(const RuntimeBackend&) = delete;
  /// Borrow immutable tensor descriptors and profile information for this model.
  [[nodiscard]] virtual const RuntimeModelInfo& model_info() const noexcept = 0;
  /// Return the CUDA ordinal assigned to the lane.
  [[nodiscard]] std::int32_t device() const noexcept;
  /// Expose the lane stream without transferring its ownership.
  [[nodiscard]] BorrowedCommandStream command_stream() const noexcept;
  /// Require an idle shared lane, bind and validate tensors, retain storage through settlement and
  /// invoke any discard hook if the claimed submission fails.
  [[nodiscard]] RuntimeSubmission Run(
      const RuntimeTensorBuffer& input, std::span<RuntimeTensorBuffer> outputs,
      const RuntimeOutputBinding output_binding, const RuntimeContinuation continuation,
      std::shared_ptr<void> retained_storage,
      RuntimeFailureClassifier& classify_failure = runtime_physical_failure,
      RuntimeExecutionPurpose purpose = RuntimeExecutionPurpose::Inference);
  /// Require this lane's active receipt, observe completion and report physical failure before
  /// reuse.
  void ReleaseAfterCompletion(RuntimeSubmission&& submission);
  /// Retire outstanding work and release resources in order, returning a status if closure cannot
  /// be proved.
  [[nodiscard]] RuntimeStatus Close() noexcept;
  /// Construct an independent execution lane for the same model using the supplied stream.
  [[nodiscard]] virtual std::shared_ptr<RuntimeBackend> MakeLane(
      BorrowedCommandStream command_stream) const = 0;

  /// Borrow captured inference only while physical bindings stay installed, returning zero when
  /// unsupported.
  [[nodiscard]] virtual std::uintptr_t CapturedInference(
      const RuntimeTensorBuffer&) const noexcept {
    return 0;
  }

  /// Save retained TensorRT build bytes or throw when the backend has no compiled artifact to
  /// export.
  virtual void SaveCompiledModel(const std::filesystem::path& path) const = 0;

protected:
  /// Reserve terminal custody and initialize the CUDA lane for the requested device and stream.
  RuntimeBackend(std::int32_t device, BorrowedCommandStream command_stream);
  /// Adopt unique ownership and install a final release that retains a backend whose close fails.
  [[nodiscard]] static std::shared_ptr<RuntimeBackend> Own(std::unique_ptr<RuntimeBackend> native);

  /// Reports native submission details before a backend generation is attached.
  struct RawSubmission final {
    /// Must identify the same device as the executing lane.
    std::int32_t device = -1;
    /// Must match the installed command stream including its validity.
    BorrowedCommandStream stream{};
    /// Carries the recorded end event required for an accepted submission.
    std::uintptr_t completion_event = 0U;
    /// Must agree with the number of supplied output buffers.
    std::size_t output_count = 0U;
  };

  /// Pairs one CUDA stream with a reusable completion event and explicit ownership policy.
  class CudaLane final {
  public:
    /// Select a nonnegative device and create an untimed event on a borrowed or newly allocated
    /// stream.
    CudaLane(std::int32_t device, BorrowedCommandStream command_stream);
    /// Attempt to release the event and any owned stream without throwing.
    ~CudaLane() noexcept;
    /// Prevent duplicate ownership of CUDA resources.
    CudaLane(const CudaLane&) = delete;
    /// Prohibit assignment that could invalidate an outstanding completion event.
    CudaLane& operator=(const CudaLane&) = delete;
    /// Select this lane's CUDA device and throw on failure.
    void Activate() const;
    /// Activate the device and wait for all work on the command stream.
    void Synchronize() const;
    /// Schedule detector end timing and continuation work before recording the completion event.
    void Record(RuntimeContinuation continuation) const;
    /// Make the lane's device current and return the native status.
    [[nodiscard]] RuntimeStatus Select() const noexcept;
    /// Select the device and synchronize the lane's completion event.
    [[nodiscard]] RuntimeStatus Observe() const noexcept;
    /// Wait on the submitted event or fall back to its valid stream for partial submissions.
    [[nodiscard]] RuntimeStatus Retire(const RawSubmission& submission) const noexcept;
    /// Destroy the completion event and any owned stream, stopping on the first failure.
    [[nodiscard]] RuntimeStatus Close() noexcept;
    /// Read the device ordinal this lane activates for operations.
    [[nodiscard]] std::int32_t device() const noexcept;
    /// Return the stream handle with a validity flag reflecting whether the lane is open.
    [[nodiscard]] BorrowedCommandStream command_stream() const noexcept;
    /// Read the underlying CUDA stream handle as an integer.
    [[nodiscard]] std::uintptr_t native_stream() const noexcept;
    /// Build a native receipt for the supplied number of outputs from the current lane resources.
    [[nodiscard]] RawSubmission Receipt(std::size_t output_count) const noexcept;

  private:
    /// Pins resource operations to the configured CUDA device.
    std::int32_t device_ = -1;
    /// Stores the native stream handle independently of its ownership.
    std::uintptr_t stream_ = 0U;
    /// Holds the reusable untimed event recorded after each accepted operation.
    std::uintptr_t completion_ = 0U;
    /// Requires stream destruction only when the lane allocated it.
    bool owns_stream_ = false;
    /// Controls whether callers can borrow this stream as an active binding.
    bool open_ = false;
  };

  /// Borrow mutable lane resources for backend-specific execution and teardown.
  [[nodiscard]] CudaLane& cuda_lane() noexcept { return lane_; }

  /// Inspect lane resources through a const backend reference.
  [[nodiscard]] const CudaLane& cuda_lane() const noexcept { return lane_; }

  /// Implement model execution on validated buffers and return the physical completion receipt.
  [[nodiscard]] virtual RawSubmission Submit(const RuntimeTensorBuffer& input,
                                             std::span<RuntimeTensorBuffer> outputs,
                                             RuntimeContinuation continuation,
                                             RuntimeExecutionPurpose purpose) = 0;
  /// Release implementation-specific resources on the selected device before lane closure.
  [[nodiscard]] virtual RuntimeStatus ReleaseBackendResources() noexcept = 0;

private:
  /// Controls the allowed transitions from admission through execution and teardown.
  enum class LaneState : std::uint8_t {
    /// Allows submission after all prior work has been settled.
    Idle,
    /// Protects binding and execution until a native receipt is installed.
    Issuing,
    /// Holds a single accepted submission awaiting observation or retirement.
    Active,
    /// Prevents overlapping operations during physical synchronization.
    Settling,
    /// Blocks new work while resources or an outstanding receipt require retirement.
    Closing,
    /// Retains a failed issue whose physical work could not be settled.
    Terminal,
    /// Indicates that backend resources and the CUDA lane have been released.
    Closed,
  };

  /// Retains both the physical completion record and ownership of its borrowed storage.
  struct ActiveSubmission final {
    /// Provides the event or fallback stream used to settle this work.
    RawSubmission receipt{};
    /// Keeps externally owned tensors and associated resources alive until retirement.
    std::shared_ptr<void> retained_storage;
  };

  /// Select the device, release backend resources and then close the CUDA lane.
  [[nodiscard]] RuntimeStatus CloseResources() noexcept;
  /// Check the model binding count and validate every input and output buffer before dispatch.
  static void ValidateRuntimeTensorSet(const RuntimeModelInfo& model,
                                       const RuntimeTensorBuffer& input,
                                       std::span<RuntimeTensorBuffer> outputs);
  /// Reserve a nonzero generation on an idle lane and reject prior physical failure.
  [[nodiscard]] std::uint64_t ClaimIssuing();
  /// Observe or retire pending work and transfer storage for release only after successful
  /// synchronization.
  [[nodiscard]] RuntimeStatus SettleActive(bool observe, LaneState succeeded,
                                           std::shared_ptr<void>& released) noexcept;
  /// Preserve and return the earliest nonzero status during settlement.
  [[nodiscard]] RuntimeStatus RememberFailure(RuntimeStatus status) noexcept;
  /// Retire only the generation corresponding to the abandoned receipt.
  void AbandonSubmission(std::uint64_t generation) noexcept;
  struct TerminalCustody;
  /// Holds reserved custody for retaining the backend on failed final release.
  std::shared_ptr<TerminalCustody> terminal_;
  class LaneAccess;
  /// Serializes concurrent operations and distinguishes owner-thread reentry.
  std::atomic<std::thread::id> operation_thread_{};
  /// Preserves the unresolved physical error to prevent unsafe lane reuse.
  RuntimeStatus first_failure_ = kRuntimeSuccess;
  /// Manages the device, stream and completion event used by backend implementations.
  CudaLane lane_;
  /// Determines whether submission, completion or shutdown may proceed.
  LaneState state_ = LaneState::Idle;
  /// Identifies the current use of the reusable execution lane.
  std::uint64_t generation_ = 0U;
  /// Keeps physical evidence and resources together until a successful settlement.
  std::optional<ActiveSubmission> active_submission_;
  friend class RuntimeSubmission;
  friend std::shared_ptr<RuntimeBackend> make_runtime_backend(const RuntimeBackendOptions&);
};

inline RuntimeSubmission::~RuntimeSubmission() noexcept {
  Abandon();
}

inline void RuntimeSubmission::Abandon() noexcept {
  if (owner_) {
    owner_->AbandonSubmission(generation_);
    Disarm();
  }
}

/// Create a shared runtime lane and reject mismatched artifact kinds, empty ONNX payloads and
/// incompatible prepared engines.
[[nodiscard]] std::shared_ptr<RuntimeBackend> make_runtime_backend(
    const RuntimeBackendOptions& options);
}  // namespace mmltk::backend::ml::runtime

namespace mmltk::backend::ml::runtime {
/// Return required bytes after checking rank, dimensions, type and capacity, throwing on mismatch
/// or overflow.
[[nodiscard]] std::size_t validate_runtime_tensor_buffer(
    const RuntimeTensorDescriptor& descriptor, const RuntimeTensorBuffer& buffer,
    const RuntimeShape* resolved_shape = nullptr);
/// Create a shared ONNX Runtime lane using the supplied artifact and CUDA policy.
[[nodiscard]] std::shared_ptr<RuntimeBackend> make_onnx_runtime_backend(
    const RuntimeBackendOptions& options);

inline void RuntimeBackend::ValidateRuntimeTensorSet(const RuntimeModelInfo& model,
                                                     const RuntimeTensorBuffer& input,
                                                     const std::span<RuntimeTensorBuffer> outputs) {
  if (model.input.name.empty() || model.output_count > kMaximumRuntimeOutputs ||
      outputs.size() != model.output_count) {
    throw std::invalid_argument("runtime tensor-set contract mismatch");
  }
  static_cast<void>(validate_runtime_tensor_buffer(model.input, input));
  for (std::size_t index = 0U; index < outputs.size(); ++index) {
    static_cast<void>(validate_runtime_tensor_buffer(model.outputs[index], outputs[index]));
  }
}
}  // namespace mmltk::backend::ml::runtime
