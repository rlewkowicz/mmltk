#pragma once
#include <cstddef>
#include <array>
#include "mmltk/frameworks/reflection/materializer.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/mask_run.h"
#include "backend/imaging/explore/detail/explore_render_cuda_abi.h"
#include "backend/imaging/explore/explore_render_storage.h"
#include <cstdint>
#include <memory>
#include <meta>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>
#include <cuda_runtime_api.h>
#include "backend/models/rfdetr/augmentation/gpu_augment.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "gallery_buffer_family.h"
#include "gallery_host_allocations.h"
#include "gallery_payload.h"

namespace mmltk::backend::data {
class CompiledSourceReader;
}

namespace mmltk::controller {
class ExploreDemandCheck;
}

namespace mmltk::controller::explore_detail {
class GalleryStream;
class GalleryStreamProbe;

/// Owns aligned host descriptor staging, device arrays and augmentation scratch.
class GalleryDescriptorStorage final {
  friend class GalleryStream;
  friend struct NativeExploreStorageTestAccess;
  friend class GalleryStreamProbe;

public:
  /// Binds each descriptor buffer to the storage owner's allocation callbacks.
  GalleryDescriptorStorage();
  /// Drops staging and device buffer owners after the gallery has settled transfers and explicitly
  /// released allocations.
  ~GalleryDescriptorStorage();
  /// Disallows copying callback-bound staging and device allocations.
  GalleryDescriptorStorage(const GalleryDescriptorStorage&) = delete;
  /// Prevents assignment from redirecting storage away from its allocation owner.
  GalleryDescriptorStorage& operator=(const GalleryDescriptorStorage&) = delete;

private:
  /// Represents reusable byte capacity for descriptor and transformation storage.
  using Buffer = mmltk::backend::imaging::explore::ExploreHighWaterBuffer;
  /// Selects pinned host placement for asynchronous descriptor staging.
  using Memory = mmltk::backend::imaging::explore::ExploreBufferMemory;

  /// Groups physical staging, device descriptor and donor allocations.
  struct Family final {
    /// Stores per-image rendering descriptors on the GPU.
    Buffer cards_device_;
    /// Holds projected instance records consumed by drawing kernels.
    Buffer annotations_device_;
    /// Supplies packed mask intervals to device rendering.
    Buffer rle_device_;
    /// Contains packed keypoints for projected image annotations.
    Buffer joints_device_;
    /// Stores compiled skeletal connections grouped by category.
    Buffer edges_device_;
    /// Provides class visibility, color and schema offsets to rendering.
    Buffer classes_device_;
    /// Describes individual atlas transfer and drawing operations.
    Buffer tiles_device_;
    /// Combines aligned descriptor ranges in one pinned upload allocation.
    Buffer descriptors_{Memory::PinnedHost};
    /// Retains transformed batch pixels for preview rendering.
    Buffer augmented_batch_;
    /// Holds GPU box data used by donor-based augmentation.
    Buffer donor_boxes_device_;
    /// Holds donor support masks prepared for GPU augmentation.
    Buffer donor_masks_device_;
  };

  /// Maintains pinned allocation ownership for the lifetime of descriptor buffers.
  ExploreHostAllocations host_allocations_;
  /// Binds and retires all physical descriptor buffers through reflected traversal.
  GalleryBufferFamily<Family> storage_;

  /// Pairs an aligned staging range with its device destination and byte-compatible retained type.
  template <class Element, Buffer Family::* Destination, class Retained = Element>
  struct Descriptor final {
    // Retained masks use the renderer's packed run ABI. Only byte copies
    // cross that boundary, never a typed alias of the other representation.
    static_assert(std::is_layout_compatible_v<Element, Retained> &&
                  sizeof(Element) == sizeof(Retained) && alignof(Element) == alignof(Retained));
    /// Locates the start of this range in host staging bytes.
    std::size_t offset{};
    /// Bounds the number of live elements exposed to rendering.
    std::size_t count{};

    /// Computes the occupied byte size from logical element count.
    [[nodiscard]] std::size_t bytes() const noexcept { return count * sizeof(Element); }

    /// Aligns the range and advances the shared byte cursor past its contents.
    void Place(std::size_t& end) noexcept {
      offset = align_up(end, alignof(Element));
      end = offset + bytes();
    }

    /// Computes an unchecked byte offset from the element index and the staged range start.
    [[nodiscard]] std::size_t ByteOffset(std::size_t index) const noexcept {
      return offset + index * sizeof(Element);
    }

    /// Copies one staged element into a value without typed aliasing.
    [[nodiscard]] Element Load(const Family& buffers, std::size_t index) const noexcept {
      return load_payload<Element>(buffers.descriptors_.data(), ByteOffset(index));
    }

    /// Copies a single descriptor into its reserved host position.
    void Store(Family& buffers, std::size_t index, const Element& value) const noexcept {
      store_payload(buffers.descriptors_.data(), ByteOffset(index), value);
    }

    /// Copies compatible native or retained records as bytes into the staged range.
    template <class Value, std::size_t Extent>
      requires(std::is_same_v<std::remove_const_t<Value>, Element> ||
               std::is_same_v<std::remove_const_t<Value>, Retained>)
    void CopyFrom(Family& buffers, std::size_t index,
                  std::span<Value, Extent> values) const noexcept {
      store_payload(buffers.descriptors_.data(), ByteOffset(index), values);
    }
    /// Propagates the buffer owner's const qualification to returned storage views.
    template <class Buffers, class T>
    using Access = std::conditional_t<std::is_const_v<Buffers>, const T, T>;

    /// Borrows pinned staging bytes starting at the requested element.
    template <class Buffers>
    [[nodiscard]] auto* Pinned(Buffers& buffers, std::size_t index = 0U) const noexcept {
      auto* base = static_cast<Access<Buffers, std::byte>*>(buffers.descriptors_.data());
      return base + ByteOffset(index);
    }

    /// Copies staged bytes into retained records with a statically compatible layout.
    void CopyTo(const Family& buffers, std::size_t index,
                std::span<Retained> values) const noexcept {
      static_assert(std::is_trivially_copyable_v<Retained>);
      if (!values.empty())
        store_payload(values.data(), 0U, std::span{Pinned(buffers, index), values.size_bytes()});
    }

    /// Borrows the typed host range limited to current descriptor count.
    template <class Buffers>
    [[nodiscard]] auto Host(Buffers& buffers) const noexcept {
      return std::span{reinterpret_cast<Access<Buffers, Element>*>(Pinned(buffers)), count};
    }

    /// Selects the device allocation designated by this descriptor field.
    [[nodiscard]] static auto& buffer(auto& buffers) noexcept { return buffers.*Destination; }

    /// Returns the typed device pointer preserving buffer constness.
    template <class Buffers>
    [[nodiscard]] static auto* data(Buffers& buffers) noexcept {
      return static_cast<Access<Buffers, Element>*>(buffer(buffers).data());
    }
  };

  /// Defines the ordered descriptor ranges shared by host placement and renderer projection.
  struct DescriptorLayout final {
    /// Maps card geometry and image transforms to device descriptor storage.
    Descriptor<backend::imaging::explore::detail::ExploreRenderCardDescriptorAbi,
               &Family::cards_device_>
        cards;
    /// Describes per-instance geometry and references to packed auxiliary data.
    Descriptor<backend::imaging::explore::detail::ExploreRenderAnnotationDescriptorAbi,
               &Family::annotations_device_>
        annotations;
    /// Bridges compiled mask runs and renderer-compatible pairs by byte copy.
    Descriptor<backend::data::RLEPair, &Family::rle_device_,
               backend::imaging::explore::detail::ExploreRenderRlePairAbi>
        rle;
    /// Locates the packed joint array for all current cards.
    Descriptor<backend::data::PackedKeypoint, &Family::joints_device_> joints;
    /// Supplies per-class skeleton connectivity ranges.
    Descriptor<backend::imaging::explore::detail::ExploreRenderEdgeAbi, &Family::edges_device_>
        edges;
    /// Binds class-specific drawing settings to their upload buffer.
    Descriptor<backend::imaging::explore::detail::ExploreRenderClassDescriptorAbi,
               &Family::classes_device_>
        classes;
    /// Provides placement descriptors for atlas card drawing.
    Descriptor<backend::imaging::explore::detail::ExploreRenderTileDescriptorAbi,
               &Family::tiles_device_>
        tiles;

    /// Invokes a visitor once per materialized descriptor field in declaration order.
    void Visit(this auto& self, auto visitor) noexcept {
      [&]<std::size_t... I>(std::index_sequence<I...>) {
        (visitor(self.[:kDescriptorFields[I]:]), ...);
      }(std::make_index_sequence<kDescriptorFields.size()>{});
    }

    /// Assigns aligned offsets and returns total required staging bytes.
    [[nodiscard]] std::size_t Place() noexcept {
      std::size_t end = 0U;
      Visit([&](auto& descriptor) { descriptor.Place(end); });
      return end;
    }
  };

  /// Materializes the canonical layout field order used for renderer projection.
  static constexpr auto kDescriptorFields = frameworks::reflection::materialize<DescriptorLayout>(
      []<class, class Fields>() consteval { return Fields::members; });

  /// Sums pinned staging capacity and all device descriptor capacities in bytes.
  [[nodiscard]] std::size_t DescriptorBytes() const noexcept {
    const auto& buffers = storage_.buffers_;
    auto bytes = buffers.descriptors_.capacity_bytes();
    descriptor_layout_.Visit(
        [&](const auto& descriptor) { bytes += descriptor.buffer(buffers).capacity_bytes(); });
    return bytes;
  }

  /// Projects a checked device pointer or logical count into an interleaved renderer view.
  template <std::size_t Index, std::meta::info Member>
  [[nodiscard]] auto ScratchValue() const noexcept {
    constexpr auto field = kDescriptorFields[Index / 2U];
    const auto& range = descriptor_layout_.[:field:];
    /// Checks the expected renderer member type before aggregate construction.
    using Target = typename[:std::meta::type_of(Member):];
    if constexpr (Index % 2U == 0U) {
      static_assert(std::is_same_v<Target, decltype(range.data(storage_.buffers_))>);
      return range.data(storage_.buffers_);
    } else {
      static_assert(std::is_same_v<Target, std::uint32_t>);
      return static_cast<std::uint32_t>(range.count);
    }
  }

  /// Builds a renderer view requiring exactly one pointer-count pair per range.
  template <class View>
  [[nodiscard]] View Scratch() const noexcept {
    static constexpr auto members =
        frameworks::reflection::materialize<View>([]<class, class Fields>() consteval {
          static_assert(std::is_aggregate_v<View> && Fields::bases.empty() &&
                        Fields::members.size() == 2U * kDescriptorFields.size());
          return Fields::members;
        });
    return [this]<std::size_t... I>(std::index_sequence<I...>) {
      return View{ScratchValue<I, members[I]>()...};
    }(std::make_index_sequence<members.size()>{});
  }

  /// Tracks physical compiled image indices in augmentation batch order.
  std::vector<std::uint32_t> batch_indices_;
  /// Reuses slot scratch for semantic refresh and placeholder passes.
  std::vector<std::uint32_t> semantic_slots_;
  /// Preserves deterministic per-image transformation keys in batch order.
  std::vector<std::uint64_t> batch_keys_;
  /// Holds donor selection and annotation data aligned with prepared images.
  std::vector<mmltk::backend::models::rfdetr::GpuAugmentationDonor> batch_donors_;
  /// Reuses the GPU transformation executor across compatible batch dimensions.
  std::unique_ptr<mmltk::backend::models::rfdetr::GpuAugmentationExecutor> augmenter_;
  /// Records the preview executor's configured input width in pixels.
  std::uint32_t augmentation_width_ = 0U;
  /// Records the preview executor's configured input height in pixels.
  std::uint32_t augmentation_height_ = 0U;
  /// Stores current range positions and logical counts for upload and drawing.
  DescriptorLayout descriptor_layout_{};
  /// Blocks host staging reuse until outstanding descriptor work settles.
  bool descriptors_pending_ = false;
  /// Maps each class to its edge offset and count in the packed array.
  std::array<StorageSpan, mmltk::backend::data::catalog::kClassCatalogCapacity> class_edges_{};
  /// Checks staging availability and catalog limits before allocating aligned ranges and packing
  /// edges.
  void PrepareDescriptors(std::size_t, std::size_t, std::size_t, std::size_t, std::size_t,
                          VisualDiagnosticSink, int, std::uint64_t, std::size_t,
                          const mmltk::backend::data::catalog::ClassCatalog&);
  /// Projects compiled annotations on the device while their demand generation remains current.
  void ProjectNumeric(mmltk::backend::data::CompiledSourceReader&, cudaStream_t,
                      const ExploreDemandCheck&, std::uint64_t);
  /// Queues current descriptor ranges, omitting directly projected numeric data when requested.
  void UploadDescriptors(cudaStream_t, bool, const ExploreDemandCheck&, std::uint64_t, bool);
};
}  // namespace mmltk::controller::explore_detail
