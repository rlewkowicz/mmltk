#pragma once
#include <array>
#include <cstddef>
#include <meta>
#include <type_traits>
#include <tuple>
#include <vector>
#include "backend/imaging/explore/explore_render_storage.h"
#include "mmltk/frameworks/reflection/materializer.h"

namespace mmltk::controller::explore_detail {
/// Traverses reflected gallery buffer members for consistent binding and checked retirement.
template <class Family>
class GalleryBufferFamily final {
  /// Identifies the reusable allocation type supported by family traversal.
  using Buffer = mmltk::backend::imaging::explore::ExploreHighWaterBuffer;

  /// Visits the compile-time sequence of reflected buffer member pointers.
  template <auto... Members>
  struct Traversal final {
    /// Expands one buffer or fixed array into individual visitor calls.
    template <class Leaf, class Visitor>
    static void VisitLeaf(Leaf& leaf, Visitor& visitor) {
      if constexpr (std::is_same_v<std::remove_cvref_t<Leaf>, Buffer>)
        visitor(leaf);
      else {
        /// Constrains array members to fixed collections of supported buffers.
        using Array = std::remove_cvref_t<Leaf>;
        static_assert(std::is_same_v<Array, std::array<Buffer, std::tuple_size_v<Array>>>);
        for (auto& buffer : leaf)
          visitor(buffer);
      }
    }

    /// Applies the visitor to reflected members in declaration order.
    template <class Owner, class Visitor>
    static void Visit(Owner& owner, Visitor&& visitor) {
      (VisitLeaf(owner.*Members, visitor), ...);
    }
  };

  /// Converts reflected family fields into a reusable traversal specialization.
  struct Materializer final {
    /// Builds the ordered member-pointer traversal entirely at compile time.
    template <class Owner, class Reflection>
    [[nodiscard]] consteval auto operator()() const {
      constexpr auto traversal = [] consteval {
        std::vector<std::meta::info> members;
        template for (constexpr auto member : Reflection::members)
            members.push_back(std::meta::reflect_constant(&[:member:]));
        return std::meta::substitute(^^Traversal, members);
      }();
      typename[:traversal:] result{};
      return result;
    }
  };

  /// Returns the materialized visitor for this concrete buffer family.
  [[nodiscard]] static consteval auto traversal() {
    return mmltk::frameworks::reflection::materialize<Family>(Materializer{});
  }

public:
  /// Owns the typed allocations visited as a group.
  Family buffers_;

  /// Reports allocation ownership independently of the first failed release operation.
  struct Release final {
    /// Indicates that every visited buffer has relinquished its allocations.
    bool all_released = true;
    /// Preserves the first nonzero storage status encountered during reset.
    mmltk::backend::imaging::explore::ExploreStorageStatus failure = 0;
  };

  /// Provides mutable access to each individual buffer through the supplied visitor.
  template <class Visitor>
  void Visit(Visitor&& visitor) {
    traversal().Visit(buffers_, visitor);
  }

  /// Visits all family buffers with read-only access for accounting and inspection.
  template <class Visitor>
  void Visit(Visitor&& visitor) const {
    traversal().Visit(buffers_, visitor);
  }

  /// Installs allocation and release callbacks across the entire reflected family.
  void Bind(mmltk::backend::imaging::explore::ExploreCudaAllocationApi api) noexcept {
    Visit([api](auto& buffer) { buffer.bind(api); });
  }

  /// Attempts every release and checks residual ownership even after errors.
  [[nodiscard]] Release ResetChecked() noexcept {
    Release result;
    Visit([&result](auto& buffer) {
      const auto status = buffer.reset();
      if (result.failure == 0)
        result.failure = status;
    });
    result.all_released = !OwnsAllocation();
    return result;
  }

  /// Reports whether any family member still owns storage.
  [[nodiscard]] bool OwnsAllocation() const noexcept {
    bool owned = false;
    Visit([&owned](const auto& buffer) { owned |= buffer.owns_allocation(); });
    return owned;
  }
};
}  // namespace mmltk::controller::explore_detail
