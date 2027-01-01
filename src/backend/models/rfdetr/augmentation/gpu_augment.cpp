#include "backend/data/loading/compiled_slice.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/compiled_transfer.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <exception>
#include <memory>
#include <span>
#include "sampling.h"
#include "gpu_augment.h"
#include "backend/models/rfdetr/contract/augmentation_config.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <algorithm>
#include <cuda.h>
#include <functional>
#include "backend/imaging/resample/image_resize_cuda.h"
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <meta>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "detail/affine_inverse.h"
#include "detail/gpu_augment_cuda_launch.h"
#include "detail/gpu_augment_plan_math.h"
#include "gpu_augmentation_donor_index.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::models::rfdetr {
/// Reports CUDA failures with the augmentation operation that triggered them.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
/// Throws a runtime error with the supplied diagnostic when an executor precondition fails.
void require(const bool condition, const std::string_view message) {
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

/// Serializes numeric configuration and plans to JSON, preserving counts and shapes while omitting
/// borrowed addresses.
template <class T>
void append_prepared_diagnostic(std::ostream& output, const T& value) {
  if constexpr (std::is_same_v<T, bool>) {
    output << (value ? "true" : "false");
  } else if constexpr (std::is_floating_point_v<T>) {
    if (std::isfinite(value))
      output << value;
    else
      output << '"' << value << '"';
  } else if constexpr (std::is_integral_v<T>) {
    output << +value;
  } else if constexpr (std::ranges::range<T>) {
    output << '[';
    bool first = true;
    for (const auto& element : value) {
      if (!std::exchange(first, false))
        output << ',';
      append_prepared_diagnostic(output, element);
    }
    output << ']';
  } else {
    static constexpr auto members = mmltk::frameworks::reflection::materialize<T>(
        []<class Owner, class Reflection>() consteval {
          static_assert(Reflection::bases.empty());
          return Reflection::members;
        });
    output << '{';
    bool first = true;
    template for (constexpr auto member : members) {
      if constexpr (!std::is_pointer_v<typename[:std::meta::type_of(member):]>) {
        if (!std::exchange(first, false))
          output << ',';
        output << '"' << std::meta::identifier_of(member) << "\":";
        append_prepared_diagnostic(output, value.[:member:]);
      }
    }
    output << '}';
  }
}

/// Owns reusable device elements on the CUDA device where they were allocated.
template <typename T>
class DeviceAllocation final {
public:
  /// Starts empty so optional workspaces incur no initial device allocation.
  DeviceAllocation() = default;

  /// Allocates space for the requested number of elements on the current device.
  explicit DeviceAllocation(const std::size_t count) { ensure(count); }

  /// Attempts to free storage on its owning device and restore the previous device.
  ~DeviceAllocation() {
    if (data_ != nullptr) {
      int previous_device = -1;
      const bool restore = cudaGetDevice(&previous_device) == cudaSuccess &&
                           previous_device != device_id_ &&
                           cudaSetDevice(device_id_) == cudaSuccess;
      (void)cudaFree(data_);
      if (restore) {
        (void)cudaSetDevice(previous_device);
      }
    }
  }

  /// Prevents two owners from freeing the same CUDA allocation.
  DeviceAllocation(const DeviceAllocation&) = delete;
  /// Disallows replacing a device buffer by copying its pointer.
  DeviceAllocation& operator=(const DeviceAllocation&) = delete;
  /// Keeps the allocation owner fixed within the executor.
  DeviceAllocation(DeviceAllocation&&) = delete;
  /// Prevents ownership transfer over potentially active device storage.
  DeviceAllocation& operator=(DeviceAllocation&&) = delete;

  /// Grows without preserving contents, checking byte overflow and CUDA errors. Settle outstanding
  /// users before growth.
  void ensure(const std::size_t count) {
    if (count <= count_) {
      return;
    }
    require(count <= std::numeric_limits<std::size_t>::max() / sizeof(T),
            "augmentation device allocation size overflows");
    int active_device = -1;
    ensure_cuda_ok(cudaGetDevice(&active_device), "cudaGetDevice for augmentation allocation");
    T* replacement = nullptr;
    ensure_cuda_ok(cudaMalloc(reinterpret_cast<void**>(&replacement), count * sizeof(T)),
                   "cudaMalloc for augmentation workspace");
    if (data_ != nullptr) {
      const cudaError_t release_status = cudaFree(data_);
      if (release_status != cudaSuccess) {
        (void)cudaFree(replacement);
        ensure_cuda_ok(release_status, "cudaFree while growing augmentation workspace");
      }
    }
    data_ = replacement;
    count_ = count;
    device_id_ = active_device;
  }

  /// Borrows the writable device address until growth or destruction.
  [[nodiscard]] T* data() noexcept { return data_; }

  /// Borrows the read-only device address until growth or destruction.
  [[nodiscard]] const T* data() const noexcept { return data_; }

  /// Number of elements that fit without reallocating.
  [[nodiscard]] std::size_t capacity() const noexcept { return count_; }

  /// Reserved CUDA storage measured in bytes.
  [[nodiscard]] std::size_t bytes() const noexcept { return count_ * sizeof(T); }

private:
  /// Owned allocation base, null before initial growth.
  T* data_ = nullptr;
  /// Current element capacity across repeated launches.
  std::size_t count_ = 0U;
  /// CUDA ordinal recorded at allocation for cleanup.
  int device_id_ = -1;
};

/// Owns typed page-locked host storage for asynchronous staging.
template <typename T>
class PinnedAllocation final {
public:
  /// Starts without reserving pinned memory.
  PinnedAllocation() = default;

  /// Reserves a fixed element count with checked byte sizing, skipping allocation for zero.
  explicit PinnedAllocation(const std::size_t count) : count_(count) {
    if (count_ != 0U) {
      require(count_ <= std::numeric_limits<std::size_t>::max() / sizeof(T),
              "augmentation pinned allocation size overflows");
      storage_ = mmltk::frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
      storage_->ensure_bytes(count_ * sizeof(T));
      data_ = static_cast<T*>(storage_->data());
    }
  }

  /// Releases the pinned host buffer after its owner finishes outstanding transfers.
  ~PinnedAllocation() = default;
  /// Forbids copying ownership of page-locked storage.
  PinnedAllocation(const PinnedAllocation&) = delete;
  /// Disallows aliasing a second owner's staging pointer by assignment.
  PinnedAllocation& operator=(const PinnedAllocation&) = delete;

  /// Borrows the typed host address for writes after the slot's prior reads finish.
  [[nodiscard]] T* data() noexcept { return data_; }

  /// Reserved page-locked capacity in bytes.
  [[nodiscard]] std::size_t bytes() const noexcept { return count_ * sizeof(T); }

private:
  /// GPU framework owner of the page-locked allocation.
  std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> storage_;
  /// Typed view into the owned pinned buffer.
  T* data_ = nullptr;
  /// Fixed number of typed elements available for staging.
  std::size_t count_ = 0U;
};

/// Number of independently fenced host staging slots.
constexpr std::size_t kStagingSlots = 2U;
}  // namespace

/// Holds reusable launch state, resource owners and synchronization for one fixed image shape.
struct GpuAugmentationExecutor::Impl final {
  /// Keeps perceptually reduced pixels and layout descriptors alive together on the retained
  /// context.
  struct PreparedStorage final {
    /// Reserves source and donor view pairs per batch row and staging slot.
    explicit PreparedStorage(mmltk::frameworks::gpu::DeviceContext owner, std::size_t capacity)
        : context(std::move(owner)), views(capacity * 2U), staged(kStagingSlots * capacity * 2U) {}

    /// Retains the device context until all reduction buffers are released.
    mmltk::frameworks::gpu::DeviceContext context;
    /// Shared planar device workspace grown for unique reduced images.
    DeviceAllocation<float> pixels;
    /// Device descriptors for paired source and donor sampling.
    DeviceAllocation<GpuAugmentationPreparedView> views;
    /// Pinned view pairs separated by host staging slot.
    PinnedAllocation<GpuAugmentationPreparedView> staged;
  };

  /// Describes one unique reduction shared by matching source or donor views.
  struct Reduction final {
    /// Original planar device address or first fragment identifying the source.
    const float* source = nullptr;
    /// Requested reduced width in pixels.
    int width = 0;
    /// Requested reduced height in pixels.
    int height = 0;
    /// Starting float offset in the common reduction buffer.
    std::size_t offset = 0;
    /// Keeps the source aggregate alive during downscaling.
    std::shared_ptr<const void> custody;
    /// Optional borrowed fragment list for a noncontiguous reader range.
    const frameworks::gpu::SourceFragments* fragments{};
  };

  /// Identifies a reusable reduction by physical input and requested output shape.
  struct ReductionKey final {
    /// Device base address distinguishing source allocations.
    const float* source;
    /// Target column count after rounding up the scaled width.
    int width;
    /// Target row count after rounding up the scaled height.
    int height;
    /// Requires identical address and dimensions to share a reduction.
    bool operator==(const ReductionKey&) const = default;
  };

  /// Distributes reduction identities across the reusable lookup table.
  struct ReductionHash final {
    /// Mixes the source address with both target dimensions into a bucket hash.
    std::size_t operator()(ReductionKey value) const noexcept {
      return static_cast<std::size_t>(mmltk::common::math::deterministic_mix64(
          reinterpret_cast<std::uintptr_t>(value.source) ^ (std::uint64_t(value.width) << 32U) ^
          std::uint64_t(value.height)));
    }
  };

  /// Reserves fixed launch buffers and creates staging, consumer and execution events, unwinding
  /// created events on failure.
  Impl(const GpuAugmentationConfig& input_config, const std::size_t input_capacity,
       const int input_height, const int input_width,
       mmltk::frameworks::gpu::DeviceContext input_context,
       mmltk::frameworks::gpu::TerminalCudaRetirementAuthority& authority)
      : context(std::move(input_context)),
        retirement(authority),
        config(input_config),
        capacity(input_capacity),
        height(input_height),
        width(input_width),
        device_id(context.device()),
        converted_input(),
        parameters(capacity * static_cast<std::size_t>(kGpuAugmentationParameterCount)),
        keys(capacity),
        input_slots(capacity),
        donor_slots(capacity),
        staged_slots(kStagingSlots * capacity * 2U),
        paste_parameters(capacity * static_cast<std::size_t>(kGpuCopyPasteParameterCount)),
        staged_keys(kStagingSlots * capacity),
        staged_parameters(kStagingSlots * capacity *
                          static_cast<std::size_t>(kGpuAugmentationParameterCount)),
        staged_paste(kStagingSlots * capacity *
                     static_cast<std::size_t>(kGpuCopyPasteParameterCount)) {
    ensure_cuda_ok(static_cast<cudaError_t>(cuCtxGetCurrent(&native_context)),
                   "augmentation current context");
    plan.images.resize(capacity);
    training_keys.resize(capacity);
    planned_images.reserve(capacity);
    donor_images.reserve(capacity);
    std::size_t created = 0U;
    try {
      for (cudaEvent_t& event : staging_complete) {
        ensure_cuda_ok(cudaEventCreateWithFlags(&event, cudaEventDisableTiming),
                       "cudaEventCreateWithFlags for augmentation staging");
        ++created;
      }
      for (auto& event : consumer_complete)
        ensure_cuda_ok(cudaEventCreateWithFlags(&event, cudaEventDisableTiming),
                       "augmentation consumer event");
      ensure_cuda_ok(cudaEventCreateWithFlags(&execution_complete, cudaEventDisableTiming),
                     "cudaEventCreateWithFlags for augmentation execution");
    } catch (...) {
      for (auto event : consumer_complete)
        if (event)
          (void)cudaEventDestroy(event);
      for (std::size_t slot = 0U; slot < created; ++slot) {
        (void)cudaEventDestroy(staging_complete[slot]);
        staging_complete[slot] = nullptr;
      }
      throw;
    }
    update_flags();
  }

  /// Settles pending work and destroys events on the owning device on a best-effort basis.
  ~Impl() {
    int previous_device = -1;
    const bool restore = cudaGetDevice(&previous_device) == cudaSuccess &&
                         previous_device != device_id && cudaSetDevice(device_id) == cudaSuccess;
    if (execution_complete != nullptr) {
      if (execution_pending) {
        (void)cudaEventSynchronize(execution_complete);
      }
      (void)cudaEventDestroy(execution_complete);
    }
    for (auto event : consumer_complete)
      if (event)
        (void)cudaEventDestroy(event);
    for (std::size_t slot = 0U; slot < kStagingSlots; ++slot) {
      if (staging_complete[slot] == nullptr) {
        continue;
      }
      if (staging_pending[slot]) {
        (void)cudaEventSynchronize(staging_complete[slot]);
      }
      (void)cudaEventDestroy(staging_complete[slot]);
    }
    if (restore) {
      (void)cudaSetDevice(previous_device);
    }
  }

  /// Derives geometry, copy-paste and resampling paths from enabled probabilities and strengths.
  void update_flags() noexcept {
    transforms_geometry =
        config.enabled && (config.geometry.probability > 0.0F || config.resize.probability > 0.0F);
    copy_paste = config.copy_paste_enabled();
    remap = config.enabled &&
            ((config.geometry.probability > 0.0F && config.geometry.max_strength > 0.0F) ||
             (config.resize.probability > 0.0F && config.resize.max_strength > 0.0F) ||
             (config.blur.probability > 0.0F && config.blur.max_strength > 0.0F) || copy_paste);
  }

  /// Populates the active plan and staged effect rows using aligned or indexed cached donors.
  void prepare_plan(const GpuAugmentationBatchView& batch,
                    const std::span<const std::uint64_t> image_keys,
                    const std::span<const GpuAugmentationDonor> donors,
                    const GpuAugmentationDonorSelection donor_selection, float* paste,
                    float* image_parameters) {
    plan.active_size = batch.image_indices.size();
    plan.transforms_geometry = transforms_geometry;
    plan.erases_spatial_support = false;
    plan.copy_paste_enabled = copy_paste;
    if (copy_paste && donor_selection == GpuAugmentationDonorSelection::Cached)
      donor_index.rebuild(donors);
    for (std::size_t image = 0U; image < plan.active_size; ++image) {
      const auto key = image_keys[image];
      std::int64_t donor_slot = -1;
      if (copy_paste) {
        if (donor_selection == GpuAugmentationDonorSelection::Aligned)
          donor_slot = static_cast<std::int64_t>(image);
        else
          donor_slot = donor_index.select_for_image(key, batch.image_indices[image]);
      }
      std::array<float, kGpuCopyPasteParameterCount> unused{};
      detail::prepare_augmentation_image(
          plan.images[image], config, key, batch.image_indices[image],
          donor_slot >= 0 ? &donors[donor_slot] : nullptr, donor_slot,
          image_parameters + image * kGpuAugmentationParameterCount,
          copy_paste ? paste + image * kGpuCopyPasteParameterCount : unused.data());
      plan.erases_spatial_support |= plan.images[image].erasure.dropout_probability > 0 ||
                                     plan.images[image].erasure.rectangular != 0;
    }
  }

  /// Retains the owning CUDA context beyond every physical allocation.
  mmltk::frameworks::gpu::DeviceContext context;
  /// Borrowed authority for closing admission and retaining unsettled work after terminal CUDA
  /// failures.
  mmltk::frameworks::gpu::TerminalCudaRetirementAuthority& retirement;
  /// Exact current driver context captured for executor teardown.
  CUcontext native_context = nullptr;
  /// Lazily allocated shared storage for reduced images and view tables.
  std::shared_ptr<PreparedStorage> prepared;
  /// Reusable perceptual resampler created with the first reduction workspace.
  std::unique_ptr<mmltk::backend::imaging::resample::GpuPerceptualDownscaler> downscaler;
  /// Unique reductions requested by the active batch or bounded pair.
  std::vector<Reduction> reductions;
  /// Open-addressed table keyed by source and reduced dimensions.
  std::vector<ReductionKey> reduction_keys;
  /// Maps occupied hash buckets to unique reduction records.
  std::vector<std::size_t> reduction_indices;
  /// Tracks buckets to clear before indexing another batch.
  std::vector<std::size_t> occupied_reductions;
  /// Maps each source or donor view to its reduction, with a maximum index for direct sampling.
  std::vector<std::size_t> view_reductions;
  /// Keeps each slot's source, donor and output aggregates through the final pixel read.
  std::array<std::array<std::shared_ptr<const void>, 3>, kStagingSlots> custody;

  /// Prepares shared reductions for minified views after checking retained owners and minimum
  /// input, donor and output capacities.
  bool prepare_reductions(const GpuAugmentationBatchView& batch,
                          const GpuAugmentationDonorBatchView& donors, const float* input,
                          std::shared_ptr<const void> input_owner, cudaStream_t stream,
                          std::size_t slot, GpuAugmentationExecutor& owner,
                          GpuAugmentationPair* pair = nullptr) {
    if (!config.perceptual_downscale || !remap)
      return false;
    const auto image_width = static_cast<float>(width);
    const auto image_height = static_cast<float>(height);
    const auto minifies = [&](float scale) {
      return scale < 1.0F && (std::ceil(image_width * scale) < image_width ||
                              std::ceil(image_height * scale) < image_height);
    };
    const auto begin = pair ? static_cast<std::size_t>(pair->row) : 0;
    const auto end = pair ? begin + 1 : plan.active_size;
    bool selected = false;
    for (std::size_t image = begin; image != end; ++image) {
      const auto& planned = plan.images[image];
      selected |= minifies(std::sqrt(planned.area_scale));
      if (planned.paste_donor_slot >= 0)
        selected |= minifies(augment_math::donor_scale(planned.paste_inverse));
    }
    if (!selected)
      return false;
    const auto count = batch.image_indices.size();
    const auto image_values = std::size_t(width) * std::size_t(height) * 3U;
    require(
        image_values <= std::numeric_limits<std::size_t>::max() / (2U * sizeof(float)) &&
            count <= std::numeric_limits<std::size_t>::max() / (2U * image_values * sizeof(float)),
        "perceptual augmentation batch storage overflows");
    const auto image_bytes = image_values * sizeof(float);
    require(batch.input_custody && batch.output_custody,
            "perceptual augmentation requires exact batch custody");
    const auto input_bytes = batch.input_format == GpuAugmentationInputFormat::Rgba8
                                 ? std::size_t(width) * std::size_t(height) * 4U
                                 : image_bytes;
    require(batch.input_capacity_bytes >= input_bytes * (batch.input_slots.empty() ? count : 1U),
            "augmentation input logical extent is too small");
    require(batch.output_capacity_bytes >= image_bytes * count,
            "augmentation output logical extent is too small");
    if (!prepared) {
      require(capacity <= std::numeric_limits<std::size_t>::max() / 4U,
              "augmentation reduction index overflows");
      auto candidate_storage = std::make_shared<PreparedStorage>(context, capacity);
      auto candidate_downscaler =
          std::make_unique<mmltk::backend::imaging::resample::GpuPerceptualDownscaler>(context,
                                                                                       retirement);
      reductions.reserve(capacity * 2U);
      reduction_keys.resize(capacity * 4U);
      reduction_indices.resize(capacity * 4U);
      occupied_reductions.reserve(capacity * 2U);
      view_reductions.resize(capacity * 2U);
      // No candidate storage has been submitted. A failed allocation may
      // retain harmless CPU capacity, but readiness stays unpublished.
      // Both ownership transfers are nonthrowing; publish readiness last.
      downscaler = std::move(candidate_downscaler);
      prepared = std::move(candidate_storage);
    }
    reductions.clear();
    for (const auto occupied_slot : occupied_reductions)
      reduction_keys[occupied_slot].source = nullptr;
    occupied_reductions.clear();
    auto* views = prepared->staged.data() + slot * capacity * 2U;
    std::size_t total = 0U;
    const auto add = [&](std::size_t index, const float* pixels, float scale,
                         const std::shared_ptr<const void>& source_owner) {
      auto& view = views[index];
      view = {pixels, width, height, width, std::int64_t(width) * height};
      view_reductions[index] = std::numeric_limits<std::size_t>::max();
      if (!(scale < 1.0F))
        return;
      const int reduced_width =
          std::clamp(static_cast<int>(std::ceil(image_width * scale)), 1, width);
      const int reduced_height =
          std::clamp(static_cast<int>(std::ceil(image_height * scale)), 1, height);
      if (reduced_width == width && reduced_height == height)
        return;
      const frameworks::gpu::SourceFragments* fragments = nullptr;
      if (!pixels) {
        require(pair != nullptr, "missing perceptual image");
        const auto& slice = index % 2 ? pair->donor : pair->source;
        require(slice.bytes == image_bytes && slice.bytes > frameworks::gpu::kDmaSlotBytes,
                "invalid perceptual source extent");
        fragments = &slice.fragments;
        pixels = reinterpret_cast<const float*>((*fragments)[0]);
      }
      const ReductionKey key{pixels, reduced_width, reduced_height};
      auto bucket = ReductionHash{}(key) % reduction_keys.size();
      while (reduction_keys[bucket].source && !(reduction_keys[bucket] == key))
        bucket = (bucket + 1U) % reduction_keys.size();
      if (!reduction_keys[bucket].source) {
        reduction_keys[bucket] = key;
        reduction_indices[bucket] = reductions.size();
        occupied_reductions.push_back(bucket);
        reductions.push_back(
            {pixels, reduced_width, reduced_height, total, source_owner, fragments});
        total += std::size_t(reduced_width) * std::size_t(reduced_height) * 3U;
      }
      view_reductions[index] = reduction_indices[bucket];
    };
    for (std::size_t image = begin; image != end; ++image) {
      const auto& image_plan = plan.images[image];
      add(image * 2U,
          pair                        ? pair->source.contiguous()
          : batch.input_slots.empty() ? input + image * image_values
                                      : batch.input_slots[image],
          std::sqrt(image_plan.area_scale), input_owner);
      views[image * 2U + 1U] = {};
      view_reductions[image * 2U + 1U] = std::numeric_limits<std::size_t>::max();
      if (image_plan.paste_donor_slot < 0)
        continue;
      require(donors.image_custody != nullptr,
              "perceptual augmentation requires exact donor custody");
      const auto donor = std::size_t(image_plan.paste_donor_slot);
      require(donors.image_capacity_bytes >=
                  image_bytes * (donors.image_slots.empty() ? donor + 1U : 1U),
              "augmentation donor logical extent is too small");
      add(image * 2U + 1U,
          pair                         ? pair->donor.contiguous()
          : donors.image_slots.empty() ? donors.images + donor * image_values
                                       : donors.image_slots[donor],
          augment_math::donor_scale(image_plan.paste_inverse), donors.image_custody);
    }
    // Growth is rare and bounded by two active-batch image families. Settle
    // once before replacing their common allocation, never once per image.
    if (total > prepared->pixels.capacity()) {
      owner.CompletePending(execution_pending, execution_complete,
                            "augmentation prepared storage growth");
      downscaler->finish();
      // A later bounded row cannot grow over an outstanding reduction.
      prepared->pixels.ensure(pair ? 2U * image_values : total);
    }
    const mmltk::backend::imaging::resample::RgbImageLayout source_layout{
      std::uint32_t(width),
      std::uint32_t(height),
      std::size_t(width) * sizeof(float),
      std::size_t(width) * std::size_t(height) * sizeof(float),
      image_bytes,
      mmltk::backend::imaging::resample::RgbPixelFormat::PlanarUnitSrgbF32};
    for (const auto& reduction : reductions) {
      const auto values = std::size_t(reduction.width) * std::size_t(reduction.height);
      const mmltk::backend::imaging::resample::RgbImageLayout destination_layout{
        std::uint32_t(reduction.width),
        std::uint32_t(reduction.height),
        std::size_t(reduction.width) * sizeof(float),
        values * sizeof(float),
        values * 3U * sizeof(float),
        mmltk::backend::imaging::resample::RgbPixelFormat::PlanarUnitSrgbF32};
      downscaler->downscale({reduction.source, source_layout},
                            {prepared->pixels.data() + reduction.offset, destination_layout},
                            stream, reduction.custody, prepared, reduction.fragments);
    }
    for (std::size_t image = begin * 2; image != end * 2; ++image) {
      if (view_reductions[image] == std::numeric_limits<std::size_t>::max())
        continue;
      const auto& reduction = reductions[view_reductions[image]];
      views[image] = {prepared->pixels.data() + reduction.offset, reduction.width, reduction.height,
                      reduction.width, std::int64_t(reduction.width) * reduction.height};
    }
    if (pair) {
      pair->views[0] = views[begin * 2];
      pair->views[1] = views[begin * 2 + 1];
      return true;
    }
    ensure_cuda_ok(cudaMemcpyAsync(prepared->views.data(), views, count * 2U * sizeof(*views),
                                   cudaMemcpyHostToDevice, stream),
                   "augmentation prepared view upload");
    return true;
  }

  /// Validated effect settings used for subsequent preparations.
  GpuAugmentationConfig config;
  /// Maximum active image count and cached donor catalog length.
  std::size_t capacity;
  /// Fixed source and output height in pixels.
  int height;
  /// Fixed source and output width in pixels.
  int width;
  /// CUDA ordinal owning allocations and completion events.
  int device_id;
  /// Enables inverse sampling when configured effects exceed the pointwise path.
  bool remap = false;
  /// Signals possible source geometry changes including flips.
  bool transforms_geometry = false;
  /// Enables donor choice and paste parameter upload.
  bool copy_paste = false;
  /// Reusable host geometry and erasure records indexed by active image.
  AugmentationBatchPlan plan;
  /// Scratch for deterministic training keys reconstructed from batch coordinates.
  std::vector<std::uint64_t> training_keys;
  /// Original sample indices retained to check prepared launches.
  std::vector<std::uint32_t> planned_images;
  /// Sample indices addressing donor image ranges by selected metadata slot.
  std::vector<std::uint32_t> donor_images;
  /// Donor addressing policy required when consuming the current plan.
  GpuAugmentationDonorSelection planned_selection = GpuAugmentationDonorSelection::Aligned;
  /// Circular lookup rebuilt from cached candidates before sampling.
  CachedAugmentationDonorIndex donor_index;
  /// Optional planar float workspace for interleaved RGBA input.
  DeviceAllocation<float> converted_input;
  /// Device rows of geometry and effect coefficients.
  DeviceAllocation<float> parameters;
  /// Device storage for explicitly supplied per-image random keys.
  DeviceAllocation<std::uint64_t> keys;
  /// Device pointer list for noncontiguous planar source images.
  DeviceAllocation<const float*> input_slots;
  /// Device pointer list indexed by donor slot.
  DeviceAllocation<const float*> donor_slots;
  /// Pinned source and donor pointer tables for both staging slots.
  PinnedAllocation<const float*> staged_slots;
  /// Device records for paste mode, selected donor and sampling transform.
  DeviceAllocation<float> paste_parameters;
  /// Pinned explicit keys awaiting asynchronous device upload.
  PinnedAllocation<std::uint64_t> staged_keys;
  /// Pinned per-image effect rows organized by staging slot.
  PinnedAllocation<float> staged_parameters;
  /// Pinned donor placement records organized by staging slot.
  PinnedAllocation<float> staged_paste;
  /// Events guarding reuse of each slot's host staging memory.
  std::array<cudaEvent_t, kStagingSlots> staging_complete{};
  /// Per-slot events guarding replacement of retained GPU buffer owners.
  std::array<cudaEvent_t, kStagingSlots> consumer_complete{};
  /// Marks slots whose previous device consumers still require settlement.
  std::array<bool, kStagingSlots> consumer_pending{};
  /// Staging slot holding the next prepared launch.
  std::size_t planned_slot = 0;
  /// Metadata count used to validate donor image pointer lists.
  std::size_t planned_donors = 0;
  /// Permits one execution of the currently prepared plan.
  bool plan_prepared = false;
  /// Selects uploaded per-image keys over reconstruction in the kernel.
  bool explicit_keys = false;
  /// Prepared training seed shared with device key derivation.
  std::uint64_t seed = 0;
  /// Prepared training batch sequence distinguishing repeated image positions.
  std::uint64_t sequence = 0;
  /// Prepared epoch included in deterministic training draws.
  int epoch = 0;
  /// Prepared worker rank included in deterministic training draws.
  int rank = 0;
  /// Marks slots requiring a staging event wait before host writes.
  std::array<bool, kStagingSlots> staging_pending{};
  /// Final event ordering reuse of the shared executor workspace across streams.
  cudaEvent_t execution_complete = nullptr;
  /// Tracks whether the last recorded execution still requires settlement.
  bool execution_pending = false;
};

GpuAugmentationExecutor::GpuAugmentationExecutor(
    const GpuAugmentationConfig& config, const std::size_t batch_capacity, const int height,
    const int width, mmltk::frameworks::gpu::DeviceContext context,
    mmltk::frameworks::gpu::TerminalCudaRetirementAuthority& retirement)
    : impl_(nullptr) {
  require(gpu_augmentation_config_valid(config), "invalid GPU augmentation configuration");
  require(batch_capacity > 0U && height > 0 && width > 0, "invalid GPU augmentation batch shape");
  const auto unsigned_height = static_cast<std::size_t>(height);
  const auto unsigned_width = static_cast<std::size_t>(width);
  require(unsigned_height <= std::numeric_limits<std::size_t>::max() / unsigned_width,
          "GPU augmentation image size overflows");
  const std::size_t pixels = unsigned_height * unsigned_width;
  require(pixels <= std::numeric_limits<std::size_t>::max() / 3U &&
              batch_capacity <= std::numeric_limits<std::size_t>::max() / (pixels * 3U) &&
              batch_capacity <= std::numeric_limits<std::size_t>::max() /
                                    static_cast<std::size_t>(kGpuAugmentationParameterCount) &&
              batch_capacity <=
                  std::numeric_limits<std::size_t>::max() /
                      (kStagingSlots * static_cast<std::size_t>(kGpuAugmentationParameterCount)) &&
              batch_capacity <=
                  std::numeric_limits<std::size_t>::max() /
                      (kStagingSlots * static_cast<std::size_t>(kGpuCopyPasteParameterCount)),
          "GPU augmentation workspace size overflows");
  int active_device = -1;
  ensure_cuda_ok(cudaGetDevice(&active_device), "cudaGetDevice for augmentation executor");
  require(active_device == context.device(),
          "augmentation executor requires its owning CUDA device to be current");
  CUcontext original = nullptr, retained = nullptr;
  ensure_cuda_ok(static_cast<cudaError_t>(cuCtxGetCurrent(&original)),
                 "augmentation caller context");
  context.Bind();
  const auto captured = cuCtxGetCurrent(&retained);
  const auto restored = cuCtxSetCurrent(original);
  ensure_cuda_ok(static_cast<cudaError_t>(restored), "augmentation caller context restoration");
  ensure_cuda_ok(static_cast<cudaError_t>(captured), "augmentation retained context");
  require(original == retained,
          "augmentation executor requires its exact retained context to be current");
  retirement_ = mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement);
  impl_ =
      std::make_shared<Impl>(config, batch_capacity, height, width, std::move(context), retirement);
}

void GpuAugmentationExecutor::RequireActive() const {
  require(impl_ && impl_->retirement.admission_open(),
          "augmentation executor has terminal custody");
}

void GpuAugmentationExecutor::Retire(const cudaError_t status) noexcept {
  if (impl_)
    std::move(retirement_)
        .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), status);
}

void GpuAugmentationExecutor::CompletePending(bool& pending, cudaEvent_t event, const char* label) {
  if (!pending)
    return;
  const auto status = event_wait_(event);
  if (status != cudaSuccess) {
    Retire(status);
    ensure_cuda_ok(status, label);
  }
  pending = false;
}

GpuAugmentationExecutor::~GpuAugmentationExecutor() {
  if (!impl_)
    return;
  const auto retained_context = impl_->native_context;
  if (cuCtxPushCurrent(retained_context) != CUDA_SUCCESS) {
    Retire(cudaErrorContextIsDestroyed);
    return;
  }
  try {
    Finish();
    impl_.reset();
  } catch (...) {
    if (impl_)
      Retire(impl_->retirement.fact().first_failure != cudaSuccess
                 ? impl_->retirement.fact().first_failure
                 : cudaErrorUnknown);
  }
  CUcontext popped = nullptr;
  (void)cuCtxPopCurrent(&popped);
}

void GpuAugmentationExecutor::Finish() {
  RequireActive();
  CompletePending(impl_->execution_pending, impl_->execution_complete,
                  "augmentation final settlement");
  try {
    if (impl_->downscaler)
      impl_->downscaler->finish();
  } catch (...) {
    Retire(impl_->retirement.fact().first_failure != cudaSuccess
               ? impl_->retirement.fact().first_failure
               : cudaErrorUnknown);
    throw;
  }
  impl_->consumer_pending.fill(false);
  impl_->staging_pending.fill(
      false);  // Final execution follows every staging read on the ordered streams.
  for (auto& slot : impl_->custody)
    slot = {};
  impl_->reductions.clear();
}

void GpuAugmentationExecutor::Reconfigure(const GpuAugmentationConfig& config) {
  RequireActive();
  impl_->plan_prepared = false;
  if (impl_->config == config)
    return;
  require(gpu_augmentation_config_valid(config), "invalid GPU augmentation configuration");
  Finish();
  impl_->config = config;
  impl_->update_flags();
}

const AugmentationBatchPlan& GpuAugmentationExecutor::Run(
    const GpuAugmentationBatchView& batch, const std::span<const std::uint64_t> image_keys,
    const std::span<const GpuAugmentationDonor> donors,
    const GpuAugmentationDonorBatchView& donor_batch, cudaStream_t stream,
    const std::size_t staging_slot) {
  (void)Prepare(batch, image_keys, donors, donor_batch.selection, staging_slot);
  // CLEANUP-IGNORE: Both entrypoints invoke the shared prepared executor and expose its plan; preparation and training admission remain distinct.
  RunPrepared(batch, donor_batch, stream);
  return plan();
}

const AugmentationBatchPlan& GpuAugmentationExecutor::RunTraining(
    const GpuAugmentationBatchView& batch, const std::uint64_t seed, const int epoch,
    const int rank, const std::uint64_t sequence,
    const std::span<const GpuAugmentationDonor> donors,
    const GpuAugmentationDonorBatchView& donor_batch, cudaStream_t stream,
    const std::size_t staging_slot) {
  (void)PrepareTraining(batch, seed, epoch, rank, sequence, donors, donor_batch.selection,
                        staging_slot);
  // CLEANUP-IGNORE: Both entrypoints invoke the shared prepared executor and expose its plan; preparation and training admission remain distinct.
  RunPrepared(batch, donor_batch, stream);
  return plan();
}

const AugmentationBatchPlan& GpuAugmentationExecutor::Prepare(
    const GpuAugmentationBatchView& batch, std::span<const std::uint64_t> keys,
    std::span<const GpuAugmentationDonor> donors, GpuAugmentationDonorSelection selection,
    std::size_t staging_slot) {
  return PrepareImpl(batch, keys, donors, selection, staging_slot, true, 0, 0, 0, 0);
}

const AugmentationBatchPlan& GpuAugmentationExecutor::PrepareTraining(
    const GpuAugmentationBatchView& batch, std::uint64_t seed, int epoch, int rank,
    std::uint64_t sequence, std::span<const GpuAugmentationDonor> donors,
    GpuAugmentationDonorSelection selection, std::size_t staging_slot) {
  RequireActive();
  require(batch.image_indices.size() <= impl_->capacity,
          "GPU augmentation batch exceeds preallocated capacity");
  for (std::size_t image = 0; image < batch.image_indices.size(); ++image)
    impl_->training_keys[image] =
        training_augmentation_image_key(seed, epoch, rank, sequence, image);
  return PrepareImpl(batch, std::span{impl_->training_keys}.first(batch.image_indices.size()),
                     donors, selection, staging_slot, false, seed, epoch, rank, sequence);
}

const AugmentationBatchPlan& GpuAugmentationExecutor::PrepareImpl(
    const GpuAugmentationBatchView& batch, const std::span<const std::uint64_t> image_keys,
    const std::span<const GpuAugmentationDonor> donors, GpuAugmentationDonorSelection selection,
    const std::size_t staging_slot, const bool explicit_keys, const std::uint64_t seed,
    const int epoch, const int rank, const std::uint64_t sequence) {
  RequireActive();
  impl_->plan_prepared = false;
  require(batch.height == impl_->height && batch.width == impl_->width,
          "GPU augmentation batch dimensions do not match the executor");
  require(batch.image_indices.size() <= impl_->capacity,
          "GPU augmentation batch exceeds preallocated capacity");
  require(image_keys.size() == batch.image_indices.size(),
          "GPU augmentation key count does not match the batch");
  require(staging_slot < kStagingSlots, "GPU augmentation staging slot is out of range");
  require(selection == GpuAugmentationDonorSelection::Aligned ||
              selection == GpuAugmentationDonorSelection::Cached,
          "GPU augmentation donor selection is invalid");
  if (impl_->copy_paste) {
    const std::size_t expected_donors = selection == GpuAugmentationDonorSelection::Aligned
                                            ? batch.image_indices.size()
                                            : impl_->capacity;
    require(donors.size() == expected_donors,
            "GPU augmentation donor metadata does not match its selection policy");
  }
  CompletePending(impl_->staging_pending[staging_slot], impl_->staging_complete[staging_slot],
                  "cudaEventSynchronize for augmentation staging reuse");
  std::uint64_t* staged_keys = impl_->staged_keys.data() + staging_slot * impl_->capacity;
  if (explicit_keys) {
    std::memcpy(staged_keys, image_keys.data(), image_keys.size_bytes());
  }
  float* staged_paste =
      impl_->staged_paste.data() +
      staging_slot * impl_->capacity * static_cast<std::size_t>(kGpuCopyPasteParameterCount);
  float* staged_parameters =
      impl_->staged_parameters.data() +
      staging_slot * impl_->capacity * static_cast<std::size_t>(kGpuAugmentationParameterCount);
  impl_->prepare_plan(batch, image_keys, donors, selection, staged_paste, staged_parameters);
  impl_->planned_images.assign(batch.image_indices.begin(), batch.image_indices.end());
  impl_->planned_selection = selection;
  impl_->planned_slot = staging_slot;
  impl_->planned_donors = donors.size();
  impl_->donor_images.clear();
  for (const auto& donor : donors)
    impl_->donor_images.push_back(donor.dataset_index);
  impl_->explicit_keys = explicit_keys;
  impl_->seed = seed;
  impl_->epoch = epoch;
  impl_->rank = rank;
  impl_->sequence = sequence;
  impl_->plan_prepared = true;
  return impl_->plan;
}

void GpuAugmentationExecutor::RunPrepared(const GpuAugmentationBatchView& batch,
                                          const GpuAugmentationDonorBatchView& donor_batch,
                                          cudaStream_t stream) {
  RequireActive();
  require(impl_->plan_prepared, "augmentation execution requires a prepared plan");
  require(batch.height == impl_->height && batch.width == impl_->width &&
              batch.image_indices.size() == impl_->plan.active_size,
          "prepared augmentation batch shape differs");
  require(std::ranges::equal(batch.image_indices, impl_->planned_images),
          "prepared augmentation image identities differ");
  require(donor_batch.selection == impl_->planned_selection,
          "prepared augmentation donor selection differs");
  require(batch.input_slots.empty() ||
              (batch.input_format == GpuAugmentationInputFormat::PlanarFloat32 &&
               batch.input_slots.size() == batch.image_indices.size()),
          "augmentation input slots have invalid shape");
  for (const auto* input : batch.input_slots)
    require(input != nullptr, "augmentation input slot is null");
  require(batch.input_format == GpuAugmentationInputFormat::PlanarFloat32 ||
              batch.input_format == GpuAugmentationInputFormat::Rgba8,
          "GPU augmentation input format is invalid");
  require(batch.output_domain == GpuAugmentationOutputDomain::ModelNormalized ||
              batch.output_domain == GpuAugmentationOutputDomain::UnitRgb,
          "GPU augmentation output domain is invalid");
  // A null handle is CUDA's valid default stream, including Torch's current default stream.
  require(
      batch.image_indices.empty() || ((batch.ranges || batch.input != nullptr ||
                                       batch.input_slots.size() == batch.image_indices.size()) &&
                                      batch.output != nullptr),
      "GPU augmentation requires input and output storage");
  require(
      donor_batch.image_slots.empty() || (donor_batch.image_slots.size() == impl_->planned_donors &&
                                          donor_batch.image_slots.size() <= impl_->capacity),
      "augmentation donor slots have invalid shape");
  for (const auto* input : donor_batch.image_slots)
    require(input != nullptr, "augmentation donor slot is null");
  impl_->plan_prepared = false;
  if (batch.image_indices.empty())
    return;
  const auto staging_slot = impl_->planned_slot;
  const auto explicit_keys = impl_->explicit_keys;
  const auto seed = impl_->seed, sequence = impl_->sequence;
  const auto epoch = impl_->epoch, rank = impl_->rank;
  const auto key_bytes = batch.image_indices.size() * sizeof(std::uint64_t);
  auto* staged_keys = impl_->staged_keys.data() + staging_slot * impl_->capacity;
  auto* staged_paste =
      impl_->staged_paste.data() + staging_slot * impl_->capacity * kGpuCopyPasteParameterCount;
  auto* staged_parameters = impl_->staged_parameters.data() +
                            staging_slot * impl_->capacity * kGpuAugmentationParameterCount;
  bool has_paste = false;
  bool needs_donor_masks = false;
  bool needs_donor_boxes = false;
  if (impl_->copy_paste) {
    for (std::size_t image = 0U; image < batch.image_indices.size(); ++image) {
      const std::int64_t donor_slot = impl_->plan.images[image].paste_donor_slot;
      if (donor_slot < 0) {
        continue;
      }
      has_paste = true;
      if (impl_->plan.images[image].paste_masked) {
        needs_donor_masks = true;
      } else {
        needs_donor_boxes = true;
      }
    }
    require(!has_paste || donor_batch.ranges || donor_batch.images != nullptr ||
                !donor_batch.image_slots.empty(),
            "copy-paste augmentation requires donor images");
    require(!needs_donor_boxes || donor_batch.boxes != nullptr,
            "box copy-paste augmentation requires donor boxes");
    require(!needs_donor_masks || (donor_batch.masks != nullptr && donor_batch.mask_words > 0),
            "mask copy-paste augmentation requires donor masks");
  }
  const std::size_t converted_count = batch.image_indices.size() * 3U *
                                      static_cast<std::size_t>(impl_->height) *
                                      static_cast<std::size_t>(impl_->width);
  if (batch.input_format == GpuAugmentationInputFormat::Rgba8 &&
      converted_count > impl_->converted_input.capacity()) {
    CompletePending(impl_->execution_pending, impl_->execution_complete,
                    "cudaEventSynchronize before growing augmentation conversion workspace");
    impl_->converted_input.ensure(converted_count);
  }
  // From the first stream operation onward, every failure path must settle the stream before
  // executor-owned staging or device storage can be reused or destroyed. The final execution
  // event becomes the normal lifetime fence only after cudaEventRecord succeeds.
  const std::array<std::shared_ptr<const void>, 3> custody{
    batch.input_custody, batch.output_custody, donor_batch.image_custody};
  // DMA completion permits host writes only. Changing GPU owners must still
  // settle the preceding final pixel read; stable owners need no host wait.
  if (impl_->custody[staging_slot] != custody)
    CompletePending(impl_->consumer_pending[staging_slot], impl_->consumer_complete[staging_slot],
                    "augmentation prior GPU custody");
  impl_->custody[staging_slot] = custody;
  try {
    if (impl_->execution_pending) {
      ensure_cuda_ok(cudaStreamWaitEvent(stream, impl_->execution_complete, 0),
                     "cudaStreamWaitEvent for augmentation workspace reuse");
    }
    if (explicit_keys) {
      ensure_cuda_ok(cudaMemcpyAsync(impl_->keys.data(), staged_keys, key_bytes,
                                     cudaMemcpyHostToDevice, stream),
                     "cudaMemcpyAsync for augmentation keys");
    }
    if (impl_->copy_paste) {
      ensure_cuda_ok(
          cudaMemcpyAsync(impl_->paste_parameters.data(), staged_paste,
                          batch.image_indices.size() *
                              static_cast<std::size_t>(kGpuCopyPasteParameterCount) * sizeof(float),
                          cudaMemcpyHostToDevice, stream),
          "cudaMemcpyAsync for augmentation copy-paste parameters");
    }
    ensure_cuda_ok(cudaMemcpyAsync(impl_->parameters.data(), staged_parameters,
                                   batch.image_indices.size() *
                                       static_cast<std::size_t>(kGpuAugmentationParameterCount) *
                                       sizeof(float),
                                   cudaMemcpyHostToDevice, stream),
                   "cudaMemcpyAsync for augmentation parameters");
    auto* slots = impl_->staged_slots.data() + staging_slot * impl_->capacity * 2U;
    const auto upload_slots = [&](std::span<const float* const> source, auto& destination,
                                  std::size_t offset) {
      if (source.empty())
        return;
      std::copy(source.begin(), source.end(), slots + offset);
      ensure_cuda_ok(cudaMemcpyAsync(destination.data(), slots + offset, source.size_bytes(),
                                     cudaMemcpyHostToDevice, stream),
                     "augmentation input slot upload");
    };
    upload_slots(batch.input_slots, impl_->input_slots, 0U);
    upload_slots(donor_batch.image_slots, impl_->donor_slots, impl_->capacity);
    const auto* input_slots = batch.input_slots.empty() ? nullptr : impl_->input_slots.data();
    const auto* donor_slots = donor_batch.image_slots.empty() ? nullptr : impl_->donor_slots.data();
    const float* augmentation_input = static_cast<const float*>(batch.input);
    if (batch.input_format == GpuAugmentationInputFormat::Rgba8) {
      launch_gpu_rgba8_to_planar_float(static_cast<const std::uint8_t*>(batch.input),
                                       impl_->converted_input.data(),
                                       static_cast<std::int64_t>(batch.image_indices.size()),
                                       impl_->height, impl_->width, stream);
      augmentation_input = impl_->converted_input.data();
    }
    const auto execute = [&](GpuAugmentationPair* range) {
      const bool has_prepared =
          impl_->prepare_reductions(batch, donor_batch, augmentation_input,
                                    batch.input_format == GpuAugmentationInputFormat::Rgba8
                                        ? std::shared_ptr<const void>(impl_)
                                        : batch.input_custody,
                                    stream, staging_slot, *this, range);
      launch_gpu_augmentation_images(
          {.input = augmentation_input,
           .output = batch.output,
           .parameters = impl_->parameters.data(),
           .copy_paste_parameters = impl_->copy_paste ? impl_->paste_parameters.data() : nullptr,
           .donor_images = has_paste ? donor_batch.images : nullptr,
           .donor_masks = needs_donor_masks ? donor_batch.masks : nullptr,
           .donor_boxes = needs_donor_boxes ? donor_batch.boxes : nullptr,
           .donor_mask_words = needs_donor_masks ? donor_batch.mask_words : 0,
           .batch_size = range ? 1 : static_cast<std::int64_t>(batch.image_indices.size()),
           .height = impl_->height,
           .width = impl_->width,
           .keys = explicit_keys ? AugmentationKeys::PerImage : AugmentationKeys::Training,
           .image_keys = explicit_keys ? impl_->keys.data() : nullptr,
           .seed = seed,
           .epoch = epoch,
           .rank = rank,
           .sequence = sequence,
           .remap = impl_->remap,
           .output_domain = batch.output_domain,
           .stream = stream,
           .input_slots = input_slots,
           .donor_slots = donor_slots,
           .prepared = has_prepared && !range ? impl_->prepared->views.data() : nullptr,
           .pair = range ? *range : GpuAugmentationPair{}});
    };
    if (batch.ranges || (has_paste && donor_batch.ranges)) {
      auto& source = *(batch.ranges ? batch.ranges : donor_batch.ranges);
      const auto plane = static_cast<std::int64_t>(batch.width) * batch.height;
      const auto row = [&](std::size_t image, const data::CompiledSlice& pixels,
                           const data::CompiledSlice& donor) {
        GpuAugmentationPair pair{static_cast<std::int64_t>(image), pixels, donor};
        pair.views[0] = {pixels.contiguous(), batch.width, batch.height, batch.width, plane};
        pair.views[1] = {donor.contiguous(), batch.width, batch.height, batch.width, plane};
        execute(&pair);
      };
      if (!has_paste)
        source.images(
            batch.image_indices, stream,
            [&](std::size_t i, const auto& pixels) { row(i, pixels, {}); }, batch.stop);
      else
        for (std::size_t i = 0; i < batch.image_indices.size(); ++i) {
          const auto donor = impl_->plan.images[i].paste_donor_slot;
          std::array<data::TensorDraw, 2> requests{};
          unsigned count{};
          if (batch.ranges)
            requests[count++] = {batch.image_indices[i], data::tensor::Payload::Image};
          if (donor >= 0)
            requests[count++] = {impl_->donor_images.at(donor), data::tensor::Payload::Image};
          const auto consume = [&](std::span<const data::CompiledSlice> slices) {
            data::CompiledSlice pixels{};
            if (batch.ranges)
              pixels = slices.front();
            else {
              pixels.fragments[0] =
                  reinterpret_cast<const std::uint8_t*>(augmentation_input + i * plane * 3);
              pixels.bytes = static_cast<unsigned>(plane * 3 * sizeof(float));
            }
            row(i, pixels, donor < 0 ? data::CompiledSlice{} : slices.back());
          };
          if (count)
            source.together(std::span(requests).first(count), stream, consume, batch.stop);
          else
            consume({});
        }
    } else
      execute(nullptr);
    ensure_cuda_ok(staging_record_(impl_->staging_complete[staging_slot], stream),
                   "cudaEventRecord for augmentation staging consumption");
    impl_->staging_pending[staging_slot] = true;
    ensure_cuda_ok(cudaEventRecord(impl_->consumer_complete[staging_slot], stream),
                   "augmentation GPU consumer completion");
    impl_->consumer_pending[staging_slot] = true;
    ensure_cuda_ok(cudaEventRecord(impl_->execution_complete, stream),
                   "cudaEventRecord for augmentation execution");
    impl_->execution_pending = true;
  } catch (...) {
    const auto failure = std::current_exception();
    if (!impl_)
      std::rethrow_exception(failure);
    if (!impl_->retirement.admission_open()) {
      Retire(impl_->retirement.fact().first_failure);
      std::rethrow_exception(failure);
    }
    const auto settled = stream_wait_(stream);
    if (settled != cudaSuccess) {
      Retire(settled);
    } else {
      impl_->custody[staging_slot] = {};
      impl_->reductions.clear();
    }
    std::rethrow_exception(failure);
  }
}

const AugmentationBatchPlan& GpuAugmentationExecutor::plan() const {
  RequireActive();
  return impl_->plan;
}

std::string GpuAugmentationExecutor::prepared_image_diagnostic(
    const std::size_t image, const std::size_t staging_slot) const {
  RequireActive();
  require(image < impl_->plan.active_size && staging_slot < kStagingSlots,
          "augmentation prepared diagnostic image or staging slot is unavailable");
  const auto offset = staging_slot * impl_->capacity + image;
  constexpr auto parameter_count = static_cast<std::size_t>(kGpuAugmentationParameterCount);
  constexpr auto paste_parameter_count = static_cast<std::size_t>(kGpuCopyPasteParameterCount);
  std::ostringstream output;
  output.imbue(std::locale::classic());
  output << std::setprecision(std::numeric_limits<float>::max_digits10);
  output << "{\"image_key\":" << impl_->plan.images[image].erasure.key
         << ",\"image_slot\":" << image << ",\"staging_slot\":" << staging_slot
         << ",\"source_width\":" << impl_->width << ",\"source_height\":" << impl_->height
         << ",\"config\":";
  append_prepared_diagnostic(output, impl_->config);
  output << ",\"plan\":";
  append_prepared_diagnostic(output, impl_->plan.images[image]);
  output << ",\"parameters\":";
  append_prepared_diagnostic(
      output,
      std::span{impl_->staged_parameters.data() + offset * parameter_count, parameter_count});
  output << ",\"parameter_indices\":{";
  bool first = true;
  for (const auto entry :
       mmltk::frameworks::reflection::kReflectedEnumEntries<augment_math::ParameterIndex>) {
    if (!std::exchange(first, false))
      output << ',';
    output << '"' << entry.name << "\":" << static_cast<unsigned int>(entry.value);
  }
  output << "},\"paste_parameters\":";
  if (impl_->copy_paste)
    append_prepared_diagnostic(
        output, std::span{impl_->staged_paste.data() + offset * paste_parameter_count,
                          paste_parameter_count});
  else
    output << "null";
  output << '}';
  return std::move(output).str();
}

bool GpuAugmentationExecutor::enabled() const {
  RequireActive();
  return impl_->config.enabled;
}

bool GpuAugmentationExecutor::transforms_geometry() const {
  RequireActive();
  return impl_->transforms_geometry;
}

bool GpuAugmentationExecutor::copy_paste_enabled() const {
  RequireActive();
  return impl_->copy_paste;
}

bool GpuAugmentationExecutor::remaps_pixels() const {
  RequireActive();
  return impl_->remap;
}

std::size_t GpuAugmentationExecutor::batch_capacity() const {
  RequireActive();
  return impl_->capacity;
}

std::size_t GpuAugmentationExecutor::workspace_capacity_bytes() const {
  RequireActive();
  return device_capacity_bytes() + pinned_capacity_bytes();
}

std::size_t GpuAugmentationExecutor::device_capacity_bytes() const {
  RequireActive();
  return impl_->converted_input.bytes() + impl_->parameters.bytes() + impl_->keys.bytes() +
         impl_->input_slots.bytes() + impl_->donor_slots.bytes() + impl_->paste_parameters.bytes() +
         (impl_->prepared ? impl_->prepared->pixels.bytes() + impl_->prepared->views.bytes() : 0U);
}

std::size_t GpuAugmentationExecutor::pinned_capacity_bytes() const {
  RequireActive();
  return impl_->staged_slots.bytes() + impl_->staged_keys.bytes() + impl_->staged_paste.bytes() +
         impl_->staged_parameters.bytes() +
         (impl_->prepared ? impl_->prepared->staged.bytes() : 0U);
}

void normalize_gpu_batch(const float* input, void* output, const std::int64_t active_batch_size,
                         const std::int64_t output_batch_size, const int height, const int width,
                         const GpuPreprocessOutputType output_type, cudaStream_t stream,
                         data::CompiledSlice slice) {
  if (slice.bytes &&
      (input || active_batch_size != 1 || slice.row_stride != width * sizeof(float) ||
       slice.plane_stride != slice.row_stride * height || slice.bytes != slice.plane_stride * 3U))
    throw std::invalid_argument("normalization source range differs from the model geometry");
  launch_gpu_batch_normalization(input, output, active_batch_size, output_batch_size, height, width,
                                 output_type, stream, slice);
}
}  // namespace mmltk::backend::models::rfdetr
