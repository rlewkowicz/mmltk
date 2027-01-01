#pragma once  // backend.data private implementation boundary
#include "storage/storage_reservation.h"
#include "compile_resources.h"
#include "coconut_catalog.h"
#include "compiled/compiled_format.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mmltk::backend::data::detail {
class FileWorkQueue;
}

namespace mmltk::backend::data::benchmark_internal {
class CoconutStaging;

/// Reports malformed release metadata or payloads to the importer's source rejection policy.
class CoconutInputError final : public std::runtime_error {
public:
  /// Carries the specific input validation diagnostic.
  using std::runtime_error::runtime_error;
};

/// Holds one offered panoptic segment and the metadata needed to interpret its pixels.
struct CoconutSegment {
  /// Identifies the segment by a nonzero 24-bit RGB value.
  std::uint32_t id = 0;
  /// Preserves the source category number for mapping to a target class.
  std::uint64_t category_id = 0;
  /// Distinguishes instance-bearing objects from background region classes.
  bool isthing = false;
  /// Carries the source crowd designation into normalized object flags and recovery grouping.
  bool crowd = false;
  /// Carries the source ignore designation into normalized object flags and recovery grouping.
  bool ignore = false;
  /// Supplies an optional finite nonnegative area in square pixels.
  std::optional<double> area = std::nullopt;
  /// Supplies an authoritative COCO box as left, top, width and height in pixels.
  std::optional<std::array<double, 4>> bbox = std::nullopt;
  /// Marks source fields that passed admission so malformed objects can be reported separately.
  bool valid = true;
};

/// Builds segments in parser-local storage and shares immutable mapped custody after staging.
class CoconutSegments final {
public:
  /// Starts with no segments or retained mapping.
  CoconutSegments() = default;

  /// Copies the supplied segment literals into mutable local storage.
  CoconutSegments(std::initializer_list<CoconutSegment> values) : values_(values) {}

  /// Takes ownership of a parsed vector for subsequent staging.
  CoconutSegments(std::vector<CoconutSegment> values) : values_(std::move(values)) {}

  /// Borrows the active segment sequence until mutation or destruction.
  [[nodiscard]] std::span<const CoconutSegment> view() const noexcept {
    return mapped_.data() ? mapped_ : std::span<const CoconutSegment>(values_);
  }

  /// Counts parsed segments including retained invalid entries.
  [[nodiscard]] std::size_t size() const noexcept { return view().size(); }

  /// Returns true when the row declares no segments.
  [[nodiscard]] bool empty() const noexcept { return view().empty(); }

  /// Borrows the first element of the active contiguous segment storage.
  [[nodiscard]] const CoconutSegment* data() const noexcept { return view().data(); }

  /// Starts immutable iteration over the current segments.
  [[nodiscard]] auto begin() const noexcept { return view().begin(); }

  /// Marks the exclusive end of the current segment range.
  [[nodiscard]] auto end() const noexcept { return view().end(); }

  /// Borrows an immutable segment at an in-range position.
  [[nodiscard]] const CoconutSegment& operator[](std::size_t i) const { return view()[i]; }

  /// Copies mapped values into local storage before returning a mutable in-range segment.
  CoconutSegment& operator[](std::size_t i) {
    writable();
    return values_[i];
  }

  /// Ensures local capacity for the requested segment count, detaching from any mapping.
  void reserve(std::size_t n) {
    writable();
    values_.reserve(n);
  }

  /// Appends a parsed segment to writable local storage.
  void push_back(CoconutSegment value) {
    writable();
    values_.push_back(std::move(value));
  }

  /// Copies nonempty local segments into an immutable mapped range and releases vector capacity.
  void stage(CoconutStaging&, detail::CompileExecution* = nullptr, detail::FileWorkQueue* = nullptr,
             const detail::CompileAllowance& = {});

private:
  /// Materializes a private mutable vector from any shared mapped input.
  void writable();
  /// Keeps mapped segment bytes alive across copies and parser retirement.
  std::shared_ptr<const void> backing_;
  /// Borrows the staged segment range retained by the backing owner.
  std::span<const CoconutSegment> mapped_;
  /// Owns mutable parser-local elements before staging or after detachment.
  std::vector<CoconutSegment> values_;
};

/// Carries one source annotation's image join, segment ordering and declared dimensions.
struct CoconutRecord {
  /// Identifies the image in the annotation release's own ID space.
  std::uint64_t image_id = 0;
  /// Preserves the declared image or mask filename used for joining.
  std::string file_name;
  /// Identifies an Objects365 member by its full versioned stem without the extension.
  std::string physical_stem;
  /// Narrows physical resolution to the source indicated by the input when available.
  std::optional<CoconutImageNamespace> namespace_hint;
  /// Gives declared width in pixels or zero for an unresolved dimension.
  std::uint32_t width = 0;
  /// Gives declared height in pixels or zero for an unresolved dimension.
  std::uint32_t height = 0;
  /// Locates the row within its source ordering.
  std::uint64_t source_ordinal = 0;
  /// Locates the initial segment in the local annotation sequence before group or part rebasing.
  std::uint64_t first_segment_ordinal = 0;
  /// Retains ordered segment metadata including individually rejected entries.
  CoconutSegments segments;
};

/// Bounds work and storage accepted from each panoptic input.
struct CoconutImportLimits {
  /// Limits encoded PNG length in bytes, defaulting to 64 MiB.
  std::uint64_t max_png_bytes = 64U * 1024U * 1024U;
  /// Caps each decoded mask at 67,108,864 pixels by default and always requires the count to fit 32
  /// bits.
  std::uint64_t max_pixels = 64U * 1024U * 1024U;
  /// Caps declared segments per image at 65535 by default.
  std::uint32_t max_segments = 65535U;
  /// Bounds each positive source dimension in pixels.
  std::uint32_t max_dimension = MAX_IMAGE_EXTENT;
};

/// Represents the physical identity extracted from a versioned Objects365 member.
struct CoconutPhysicalName {
  /// Distinguishes version-one and version-two image collections.
  CoconutImageNamespace source;
  /// Stores the eight-digit stem suffix as a numeric image ID.
  std::uint64_t id;
  /// Preserves the complete versioned basename without its extension.
  std::string stem;
};

/// Requires a versioned Objects365 stem with eight decimal digits and an optional lowercase PNG,
/// JPG or JSON extension.
[[nodiscard]] CoconutPhysicalName parse_coconut_objects_member(std::string_view);
/// Requires a twelve-digit decimal COCO basename with a lowercase JPG or PNG extension.
[[nodiscard]] std::uint64_t parse_coconut_coco_member(std::string_view);
}  // namespace mmltk::backend::data::benchmark_internal
