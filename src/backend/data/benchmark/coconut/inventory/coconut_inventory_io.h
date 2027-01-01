#pragma once  // backend.data private implementation boundary
#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "coconut/detail/coconut_input.h"
#include "coconut_inventory.h"
#include "acquisition/detail/benchmark_cache.h"
#include "common/types/cancellation_observation.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <type_traits>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Retains immutable mapped inventory content and the file identity needed to publish it safely.
class CoconutInventorySeal final {
public:
  /// Maps the opened file read-only, requiring at least a digest and preserving any previously
  /// established extent.
  void capture(const mmltk::common::io::FileHandle& file);

  /// Borrows all mapped bytes including the checksum until the mapping changes or custody ends.
  [[nodiscard]] std::span<const std::uint8_t> data() const {
    return {static_cast<const std::uint8_t*>(mapping.address()), bytes};
  }

  /// Publishes under the caller-held mutex by retaining, moving or copying sealed bytes and pinning
  /// the resulting inode.
  void publish(const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
               detail::StorageReservationPool*);
  /// Serializes custody changes through both inventory and completion publication.
  mutable std::mutex mutex;
  /// Owns the unpublished inventory artifact when available for a direct move.
  detail::StagedArtifact staged;
  /// Keeps the sealed inode and its bytes accessible independently of the original descriptor.
  mmltk::common::io::MappedByteRegion mapping;
  /// Records the hexadecimal digest of the encoded inventory content.
  std::string identity;
  /// Counts mapped bytes including the 32-byte digest.
  std::size_t bytes = 0;
  /// Selects the working directory for related inventory seals.
  std::filesystem::path directory;
  /// Records the path last bound to this physical inventory.
  std::filesystem::path published_path;
  /// Identifies the mapped filesystem for checking publication or same-device transfer.
  dev_t device = 0;
  /// Identifies the pinned file within its filesystem across pathname checks.
  ino_t inode = 0;
};
/// Restricts reflected inventory serialization to the supported record declarations.
template <class T>
concept InventoryRecord =
    std::same_as<T, CoconutPhysicalImage> || std::same_as<T, CoconutInventoryImage> ||
    std::same_as<T, InventoryHeader> || std::same_as<T, CoconutRecoveryImage> ||
    std::same_as<T, CoconutRecoveredObject>;

/// Hashes and optionally writes one declaration-ordered little-endian encoding with fixed-size
/// buffering. Strings use checked 32-bit lengths. Only the current row and buffer require temporary
/// storage.
class InventoryOutput final {
public:
  /// Borrows optional staged output and observes cancellation, computing only the digest when no
  /// file is supplied.
  InventoryOutput(detail::StagedArtifact* file,
                  mmltk::common::concurrency::CancellationObservation cancellation)
      : file_(file), cancellation_(cancellation) {}

  /// Encodes supported fields recursively with unsigned little-endian lengths and rejects strings
  /// longer than 4096 bytes.
  template <class T>
  void value(const T& item) {
    if constexpr (InventoryRecord<T>) {
      mmltk::frameworks::reflection::visit_materialized_members<T>(
          [&]<class Declaration>(const auto&) { value(item.*Declaration::pointer); });
    } else if constexpr (std::same_as<T, std::vector<CoconutRecoveredObject>>) {
      value(static_cast<std::uint32_t>(item.size()));
      for (const auto& object : item)
        value(object);
    } else if constexpr (std::is_enum_v<T>) {
      value(static_cast<std::underlying_type_t<T>>(item));
    } else if constexpr (std::same_as<T, std::string>) {
      if (item.size() > 4096)
        throw CoconutInputError("COCONut: inventory text exceeds admission");
      value(static_cast<std::uint32_t>(item.size()));
      append({reinterpret_cast<const std::uint8_t*>(item.data()), item.size()});
    } else {
      static_assert(std::is_unsigned_v<T> || std::same_as<T, bool>);
      std::array<std::uint8_t, sizeof(T)> bytes{};
      auto number = static_cast<std::uint64_t>(item);
      for (auto& byte : bytes) {
        byte = static_cast<std::uint8_t>(number & 255U);
        number >>= 8U;
      }
      append(bytes);
    }
  }

  /// Returns flushed content bytes plus checksum space, including all data after finalization.
  [[nodiscard]] std::uint64_t byte_size() const;
  /// Flushes content, appends the binary digest when writing and returns its hexadecimal value.
  std::string finish();

private:
  /// Buffers a borrowed byte sequence and flushes complete chunks as necessary.
  void append(std::span<const std::uint8_t> bytes);
  /// Checks cancellation and offset overflow before hashing and optionally writing buffered bytes.
  void flush();
  /// Borrows the optional destination through finalization.
  detail::StagedArtifact* file_;
  /// Observes cancellation before flushing and after finishing the digest.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Accumulates SHA-256 over encoded content excluding its trailer.
  mmltk::common::io::Sha256Hasher hash_;
  /// Holds up to 64 KiB of encoded fields before a flush.
  std::array<std::uint8_t, 65536> buffer_{};
  /// Counts pending bytes in the current buffer.
  std::size_t used_ = 0;
  /// Counts content bytes already hashed and flushed.
  std::size_t offset_ = 0;
};

/// Decodes a mapped inventory with bounded reads and verifies its trailing digest at completion.
class InventoryInput final {
public:
  /// Opens and retains a read-only mapping with at least 32 bytes for the checksum.
  InventoryInput(const std::filesystem::path& path,
                 mmltk::common::concurrency::CancellationObservation cancellation);

  /// Shares mapping custody independently of the reader's remaining lifetime.
  std::shared_ptr<CoconutInventorySeal> seal() const { return seal_; }

  /// Decodes declaration-ordered values, checking binary flags, 4096-byte strings and recovery
  /// arrays of at most 65535 objects.
  template <class T>
  void value(T& item) {
    if constexpr (InventoryRecord<T>) {
      mmltk::frameworks::reflection::visit_materialized_members<T>(
          [&]<class Declaration>(const auto&) { value(item.*Declaration::pointer); });
    } else if constexpr (std::same_as<T, std::vector<CoconutRecoveredObject>>) {
      std::uint32_t count = 0;
      value(count);
      if (count > 65535U || count > maximum_records())
        throw CoconutInputError("COCONut: invalid recovery object count");
      item.resize(count);
      for (auto& object : item)
        value(object);
    } else if constexpr (std::is_enum_v<T>) {
      std::underlying_type_t<T> number{};
      value(number);
      item = static_cast<T>(number);
    } else if constexpr (std::same_as<T, std::string>) {
      std::uint32_t count = 0;
      value(count);
      if (count > 4096)
        throw CoconutInputError("COCONut: inventory text exceeds admission");
      item.resize(count);
      read({reinterpret_cast<std::uint8_t*>(item.data()), count});
    } else {
      static_assert(std::is_unsigned_v<T> || std::same_as<T, bool>);
      std::array<std::uint8_t, sizeof(T)> bytes{};
      read(bytes);
      std::uint64_t number = 0;
      for (std::size_t i = 0; i < bytes.size(); ++i)
        number |= static_cast<std::uint64_t>(bytes[i]) << (8U * i);
      if constexpr (std::same_as<T, bool>) {
        if (number > 1)
          throw CoconutInputError("COCONut: invalid inventory flag");
      }
      item = static_cast<T>(number);
    }
  }

  /// Bounds record counts conservatively by dividing content bytes by sixteen.
  std::uint64_t maximum_records() const { return content_size_ / 16U; }

  /// Reports complete mapped bytes including the checksum.
  std::uint64_t byte_size() const { return content_size_ + 32U; }

  /// Requires exact content consumption and a matching checksum and returns the verified
  /// hexadecimal digest.
  std::string finish();

private:
  /// Fills the supplied range from bounded mapped windows and rejects truncated records.
  void read(std::span<std::uint8_t> output);
  /// Shares the original inode mapping with all consumers of admitted inventory evidence.
  std::shared_ptr<CoconutInventorySeal> seal_;
  /// Observes cancellation at each input window and on final validation.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Accumulates the mapped content digest for comparison with its trailer.
  mmltk::common::io::Sha256Hasher hash_;
  /// Counts mapped content bytes excluding the checksum.
  std::size_t content_size_ = 0;
  /// Marks the exclusive content byte offset already included in the hash.
  std::size_t loaded_ = 0;
  /// Locates the next unread byte within the current window.
  std::size_t cursor_ = 0;
  /// Counts content bytes in the current window of at most 64 KiB.
  std::size_t available_ = 0;
};

/// Checks format, schema and source identity against expectations, leaving record counts to the
/// consuming reader.
void validate_inventory_header(const InventoryHeader&, const InventoryHeader&);

/// Writes the header and ordered records plus any enabled recovery trailer and returns the final
/// content digest.
template <class Records, class Recovery = std::span<const CoconutRecoveryImage>>
std::string encode_inventory(InventoryOutput& output, const InventoryHeader& header,
                             const Records& records,
                             mmltk::common::concurrency::CancellationObservation cancellation,
                             std::uint32_t policy = 0, std::string_view original = {},
                             const Recovery& recovery = {}) {
  output.value(header);
  for (const auto& record : records) {
    throw_if_benchmark_cancelled(cancellation);
    output.value(record);
  }
  if (policy) {
    output.value(policy);
    output.value(std::string(original));
    output.value(static_cast<std::uint64_t>(recovery.size()));
    for (const auto& image : recovery) {
      throw_if_benchmark_cancelled(cancellation);
      output.value(image);
    }
  }
  return output.finish();
}

/// Requires a canonical JPEG member with matching namespace, numeric ID, COCO subset where
/// applicable and nonempty archive identity.
void validate_coconut_physical_image(const CoconutPhysicalImage&);
/// Checks a complete identity-bound archive inventory, lending ordered rows before final checksum
/// verification or returning them when no callback is supplied.
[[nodiscard]] std::vector<CoconutPhysicalImage> load_coconut_physical_inventory(
    const std::filesystem::path&, CoconutImageNamespace, std::uint16_t, std::string_view,
    mmltk::common::concurrency::CancellationObservation,
    const std::function<void(const CoconutPhysicalImage&)>&);
/// Publishes a checksum and generation header for rows the caller supplies in strictly increasing
/// image ID order.
void store_coconut_physical_inventory(const std::filesystem::path&,
                                      std::span<const CoconutPhysicalImage>, CoconutImageNamespace,
                                      std::uint16_t, std::string_view,
                                      mmltk::common::concurrency::CancellationObservation,
                                      detail::StorageReservationPool*);
}  // namespace mmltk::backend::data::benchmark_internal
