module;
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include "frameworks/gpu/image/image_failure.h"
#include "upscale_execution.h"
/// Expose device-bound upscaler services, generation-checked clients and invocation-scoped
/// operation claims.
export module mmltk.backend.imaging.upscale.image_upscaler;

export namespace mmltk::backend::imaging::upscale {
/// Select an immediate image filter or one of two neural enlargement methods.
enum class ImageUpscalerMode : std::uint8_t {
  /// Use the device scaling and sharpening path without model inference.
  Basic,
  /// Run the lookup-table model through the ONNX CUDA operator.
  ShiftLUT,
  /// Run the RealPLKSR restoration model with a TensorRT engine.
  RealPLKSR,
  /// Bound the mode-indexed handle array and exclude this sentinel from selection.
  Count,
};

/// Identify a particular model version and the device generation on which it is usable.
struct ImageUpscalerModelHandle {
  /// One-based mode position in a valid aggregate configuration.
  std::uint64_t id = 0U;
  /// Nonzero model revision compared during neural request validation.
  std::uint64_t version = 0U;
  /// Nonzero generation of the backing device required for execution.
  std::uint64_t backend_generation = 0U;
  /// Nonnegative CUDA ordinal where this model may run.
  std::int32_t device_id = -1;

  /// Require all three identity values to be nonzero and the device ordinal nonnegative.
  [[nodiscard]] bool valid() const noexcept {
    return id != 0U && version != 0U && backend_generation != 0U && device_id >= 0;
  }

  /// Compare model identity, version, backend generation and device in declaration order.
  auto operator<=>(const ImageUpscalerModelHandle&) const = default;
};

/// Represent a shutdown result as a signed CUDA-compatible status code.
using ImageUpscalerStatus = std::int32_t;
/// Zero indicates successful retirement or an already absent core.
inline constexpr ImageUpscalerStatus kImageUpscalerSuccess = 0;

/// Provide a handle per mode and optional execution instrumentation for one service.
struct ImageUpscalerAggregateConfig final {
  /// Handles ordered by mode with IDs starting at one.
  std::array<ImageUpscalerModelHandle, static_cast<std::size_t>(ImageUpscalerMode::Count)> models{};
  /// Optional observer invoked with a physical owner installed, routing thrown errors through the
  /// checked failure boundary.
  ImageUpscalerExecutionCheckpoint checkpoint{};

  /// Check each handle and its positional ID before device-generation validation.
  [[nodiscard]] bool valid() const noexcept {
    for (std::size_t index = 0U; index != models.size(); ++index)
      if (!models[index].valid() || models[index].id != index + 1U)
        return false;
    return true;
  }
};
/// Identify which part of creating or registering an upscaler failed.
enum class ImageUpscalerStartError : std::uint8_t {
  /// Reject invalid device coordinates or malformed aggregate configuration.
  InvalidCoordinate,
  /// Report a device-generation mismatch in the basic model entry.
  DefaultNis,
  /// Report a device-generation mismatch in the lookup model entry.
  ShiftLut,
  /// Report a device-generation mismatch in the RealPLKSR entry.
  RealPlksr,
  /// Report failure to acquire or publish a service registration.
  Registration,
  /// Number of concrete startup error categories.
  Count,
};
class ImageUpscalerProcessOwner;
class ImageUpscaler;

/// Carry nonowning service and device coordinates for acquiring process-local work.
class ImageUpscalerClient final {
public:
  /// Construct an invalid token with no registered service.
  ImageUpscalerClient() noexcept = default;
  /// Check that service, core and device generations resolve to an accepting service. A valid
  /// client can still encounter a full claim limit.
  [[nodiscard]] bool valid() const noexcept;
  /// Acquire one operation claim or return an empty owner if stale, closed or at capacity.
  [[nodiscard]] ImageUpscalerProcessOwner ClaimOperation() const noexcept;

  /// Read the captured CUDA ordinal without resolving the service.
  [[nodiscard]] std::int32_t device_id() const noexcept { return device_id_; }

  /// Read the device generation captured at registration.
  [[nodiscard]] std::uint64_t device_generation() const noexcept { return device_generation_; }

  /// Compare all captured service, core and device coordinates.
  [[nodiscard]] bool operator==(const ImageUpscalerClient&) const noexcept = default;

private:
  /// Reserve the largest byte value to mark an unregistered token.
  static constexpr std::uint8_t kInvalidService = std::numeric_limits<std::uint8_t>::max();

  /// Capture the registration, physical core and device identities after activation.
  ImageUpscalerClient(std::uint8_t service_slot, std::uint64_t service_generation,
                      std::uint64_t core_generation, std::int32_t device_id,
                      std::uint64_t device_generation) noexcept
      : service_slot_(service_slot),
        service_generation_(service_generation),
        core_generation_(core_generation),
        device_id_(device_id),
        device_generation_(device_generation) {}

  /// Resolver index used to locate the service in this process.
  std::uint8_t service_slot_ = kInvalidService;
  /// Expected slot reuse counter for rejecting stale registrations.
  std::uint64_t service_generation_ = 0U;
  /// Expected identity of the physical core behind the service.
  std::uint64_t core_generation_ = 0U;
  /// CUDA ordinal required to match the resolved owner.
  std::int32_t device_id_ = -1;
  /// Generation of the device backend expected by this token.
  std::uint64_t device_generation_ = 0U;
  friend class ImageUpscaler;
};

/// Hold one claim and its physical core for a single operation or graph readiness query. Release
/// both before leaving the invocation.
class ImageUpscalerProcessOwner final {
public:
  /// Start empty without consuming any admission capacity.
  ImageUpscalerProcessOwner() noexcept = default;
  /// Forbid duplicating the invocation's operation claim.
  ImageUpscalerProcessOwner(const ImageUpscalerProcessOwner&) = delete;
  /// Prevent copying a claim over another invocation's ownership.
  ImageUpscalerProcessOwner& operator=(const ImageUpscalerProcessOwner&) = delete;
  /// Transfer the claim and leave the source empty.
  ImageUpscalerProcessOwner(ImageUpscalerProcessOwner&&) noexcept;
  /// Release any prior claim before taking the incoming one.
  ImageUpscalerProcessOwner& operator=(ImageUpscalerProcessOwner&&) noexcept;
  /// Return the held operation claim when the invocation scope ends.
  ~ImageUpscalerProcessOwner();
  /// Test whether this object currently owns an admitted operation.
  [[nodiscard]] explicit operator bool() const noexcept;
  /// Queue fourfold enlargement into pitched RGBA on the operation stream. Keep both buffers alive
  /// through completion, including work queued before cancellation. Invalid geometry and backend
  /// failures throw.
  [[nodiscard]] ImageUpscalerOutcome run_clean(
      ImageUpscalerModelHandle handle, ImageUpscalerMode mode,
      frameworks::gpu::ImagePlaneView pixels, std::uint8_t* target, std::size_t target_pitch,
      std::uintptr_t stream, ImageUpscalerCurrent current = image_upscaler_current,
      ImageUpscalerPurpose purpose = ImageUpscalerPurpose::Normal);
  /// Borrow the mode's device stream for this invocation, returning zero for stale or invalid
  /// requests and throwing on CUDA creation failure.
  [[nodiscard]] std::uintptr_t operation_stream(
      ImageUpscalerMode mode, int device_id, ImageUpscalerCurrent current = image_upscaler_current);
  /// Report graph replay for a resident neural provider, returning false for basic or missing
  /// runtimes.
  [[nodiscard]] bool graph_replay(ImageUpscalerMode mode) const;

private:
  /// Adopt an already acquired claim and a shared reference to its physical core.
  explicit ImageUpscalerProcessOwner(std::shared_ptr<void> owner) noexcept;
  /// Return the claim once and drop the core reference.
  void release() noexcept;
  /// Type-erased strong reference protecting the core while this claim is held.
  std::shared_ptr<void> owner_{};
  friend class ImageUpscalerClient;
};

/// Manage one explicitly activated device service and retire it after operation claims drain.
class ImageUpscaler final {
public:
  /// Require successful explicit shutdown before releasing the last core reference. Destruction
  /// with unresolved resources can terminate the process.
  ~ImageUpscaler();
  /// Validate handles and construct a device-bound core, returning a startup error on failure.
  [[nodiscard]] static std::expected<std::unique_ptr<ImageUpscaler>, ImageUpscalerStartError>
  Create(std::int32_t device_id, std::uint64_t device_generation,
         ImageUpscalerAggregateConfig config) noexcept;
  /// Publish a client and open operation admission, reporting registration failure for an absent
  /// core or full registry.
  [[nodiscard]] std::expected<void, ImageUpscalerStartError> Activate() noexcept;
  /// Keep the registered core under a single service owner.
  ImageUpscaler(const ImageUpscaler&) = delete;
  /// Prevent replacement of a service by a copied registration.
  ImageUpscaler& operator=(const ImageUpscaler&) = delete;
  /// Preserve a stable service owner for the lifetime of its registration.
  ImageUpscaler(ImageUpscaler&&) = delete;
  /// Disallow moving a service over existing device ownership.
  ImageUpscaler& operator=(ImageUpscaler&&) = delete;
  /// Return the registered nonowning token or an invalid client when no current core is available.
  [[nodiscard]] ImageUpscalerClient client() const noexcept;
  /// Seal and unregister the service. Retry a not-ready result after claims drain. A fatal cleanup
  /// error retains the core and persists on later attempts.
  [[nodiscard]] ImageUpscalerStatus Stop() noexcept;
  /// Return the combined typed cleanup errors while the failed core is retained.
  [[nodiscard]] std::exception_ptr cleanup_failure() const noexcept;
  /// Read the physical core identity or zero after successful retirement.
  [[nodiscard]] std::uint64_t core_generation() const noexcept;

private:
  /// Begin unregistered for private construction by the checked factory.
  ImageUpscaler() noexcept = default;
  struct Impl;
  struct Resolver;
  /// Retain the physical resources through shutdown and any outstanding operation claims.
  std::shared_ptr<Impl> owner_{};
  /// Captured service token invalidated when the registration is removed.
  ImageUpscalerClient client_{};
  /// Identity compared against the live owner before activation, lookup and shutdown.
  std::uint64_t generation_ = 0U;
  friend class ImageUpscalerClient;
  friend class ImageUpscalerProcessOwner;
};

static_assert(static_cast<std::size_t>(ImageUpscalerMode::Count) ==
              static_cast<std::size_t>(ImageUpscalerKind::Count) + 1U);
static_assert(static_cast<std::size_t>(ImageUpscalerBackend::Count) == 3U);
static_assert(static_cast<std::size_t>(ImageUpscalerStartError::Count) == 5U);
}  // namespace mmltk::backend::imaging::upscale
