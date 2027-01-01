#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "keypoint_schema.h"
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"

/// Defines ordered foreground labels, joint schemas and translation from external category
/// identifiers.
namespace mmltk::backend::data::catalog {
/// Bounds one ordered catalog to 256 foreground classes.
inline constexpr std::size_t kClassCatalogCapacity = 256U;
/// Limits a serialized class name to 256 bytes.
inline constexpr std::size_t kClassNameCapacity = 256U;
/// Stores the zero-based foreground position independently of external IDs.
using ForegroundIndex = std::uint8_t;
/// Reject positions beyond the supported foreground capacity before narrowing the index.
[[nodiscard]] ForegroundIndex checked_foreground_index(std::size_t index);

/// Represents one bounded foreground name in the persisted catalog.
struct ClassName final {
  /// Owns the label bytes used for exact class matching.
  MMLTK_MAX_BYTES(kClassNameCapacity) std::string value;

  /// Require nonempty bounded text without embedded NUL bytes.
  [[nodiscard]] bool valid() const noexcept {
    return !value.empty() && value.size() <= kClassNameCapacity &&
           value.find('\0') == std::string::npos;
  }

  /// Order and compare class names by their stored spelling.
  auto operator<=>(const ClassName&) const = default;
};
MMLTK_REFLECT_FIELDS(ClassName)

/// Preserves foreground order and optional per-class joint metadata across serialization.
struct OrderedClassCatalog final {
  /// Lists class names in the order used for foreground indices.
  MMLTK_MAX_ITEMS(kClassCatalogCapacity) std::vector<ClassName> names;
  /// Omit schemas when none are supplied or store one per class, including classes without joints.
  MMLTK_MAX_ITEMS(kClassCatalogCapacity)
  std::optional<std::vector<ClassKeypointSchema>> keypoints{};
  /// Compare the ordered names and the optional schema collection together.
  auto operator<=>(const OrderedClassCatalog&) const = default;
};
MMLTK_REFLECT_FIELDS(OrderedClassCatalog)
/// Identifies the numbering system used by a class reference.
enum class ClassReferenceDomain : std::uint8_t {
  /// Treat zero as the first admitted foreground position.
  Foreground,
  /// Interpret the reference as a physical model output slot requiring adapter mapping.
  RawOutputSlot
};
MMLTK_REFLECT_ENUM(ClassReferenceDomain)

/// Owns validated names and schemas with zero-based lookup, leaving source IDs and physical slots
/// to their adapters.
class ClassCatalog final {
public:
  /// Take ownership of distinct nonempty names under the requested byte limit, rejecting embedded
  /// NULs or limits above catalog capacity.
  explicit ClassCatalog(std::vector<std::string> names = {},
                        std::size_t name_capacity = kClassNameCapacity);
  /// Reconstruct a catalog and validate any supplied schema for each foreground class.
  explicit ClassCatalog(const OrderedClassCatalog& record);
  /// Avoid copying the name views that refer into this catalog's owned strings.
  ClassCatalog(const ClassCatalog&) = delete;
  /// Prevent assignment that would detach lookup keys from their backing names.
  ClassCatalog& operator=(const ClassCatalog&) = delete;
  /// Transfer ordered names, schemas and their associated lookup together.
  ClassCatalog(ClassCatalog&&) noexcept = default;
  /// Replace the current inventory with a moved catalog and its name index.
  ClassCatalog& operator=(ClassCatalog&&) noexcept = default;

  /// Borrow foreground names in their admitted order.
  [[nodiscard]] std::span<const std::string> names() const noexcept { return names_; }

  /// Count the foreground classes in the current inventory.
  [[nodiscard]] std::size_t size() const noexcept { return names_.size(); }

  /// Return true when the catalog has no foreground entries.
  [[nodiscard]] bool empty() const noexcept { return names_.empty(); }

  /// Find the zero-based index for an exact name or return no match.
  [[nodiscard]] std::optional<std::uint32_t> resolve(std::string_view name) const;
  /// Require equal ordered names and equivalent joint schemas at every position.
  [[nodiscard]] bool ordered_equal(const ClassCatalog& other) const noexcept;
  /// Borrow a class's schema or an empty schema when absent, rejecting out-of-range indices.
  [[nodiscard]] const ClassKeypointSchema& keypoints(std::size_t foreground_index) const;
  /// Check whether at least one class has named joints.
  [[nodiscard]] bool has_keypoints() const noexcept;
  /// Return the destination index for each source class. Reject different class sets or joint
  /// meanings. The optional joint map is indexed by source class and source joint.
  [[nodiscard]] std::vector<std::uint32_t> permutation_to(
      const ClassCatalog& destination,
      std::vector<std::vector<JointIndex>>* joints = nullptr) const;
  /// Copy ordered names and any stored keypoint schemas into the persisted representation.
  [[nodiscard]] OrderedClassCatalog record() const;

private:
  /// Hashes class spellings without requiring construction of an owning lookup string.
  struct NameHash {
    /// Enables heterogeneous lookup through string views.
    using is_transparent = void;

    /// Hash the borrowed name using the standard string-view hash.
    std::size_t operator()(std::string_view value) const noexcept {
      return std::hash<std::string_view>{}(value);
    }
  };

  /// Owns the label bytes referenced by the lookup keys.
  std::vector<std::string> names_;
  /// Keeps joint schemas aligned to the ordered foreground names when supplied.
  std::vector<ClassKeypointSchema> keypoints_;
  /// Maps views of owned names to their stable foreground positions.
  std::unordered_map<std::string_view, std::uint32_t, NameHash, std::equal_to<>> lookup_;
};
}  // namespace mmltk::backend::data::catalog
