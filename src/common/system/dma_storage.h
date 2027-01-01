#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::common::system {
/// One validated tensor storage destination and the capacity observed during inspection.
struct DmaVolume {
  /// Application-visible compile directory below the mounted host root.
  MMLTK_MAX_PATH_BYTES std::string directory;
  /// Canonical lowercase filesystem UUID with hyphen separators.
  MMLTK_MAX_BYTES(36U) std::string uuid;
  /// Bytes available to the caller at inspection time before deducting the working margin.
  std::uint64_t available{};
  /// Filesystem device number used to identify the backing NVMe block device.
  std::uint64_t device{};
  /// Compare the projected path, filesystem identity, available bytes and device number.
  bool operator==(const DmaVolume&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaVolume)
/// Maximum number of distinct drives admitted in a storage profile.
inline constexpr std::size_t dma_profile_drive_limit = 4;

/// Validated set of independent writable tensor volumes and the configured testing allowance.
struct DmaStorage {
  /// Require more than 8 MiB available on each volume during inspection.
  static constexpr std::uint64_t working_margin = 8ULL << 20;
  /// Storage destinations in profile order, each on a distinct filesystem and controller.
  std::vector<DmaVolume> volumes{};
  /// Byte allowance supplied by the profile for tests, independent of observed free space.
  std::uint64_t test_budget_bytes{};
};

/// Raw 16-byte filesystem identifier in kernel byte order.
using FilesystemUuid = std::array<std::uint8_t, 16>;
/// Read the filesystem UUID from a borrowed descriptor and return no value for ioctl failure,
/// incorrect length or an all-zero identifier.
[[nodiscard]] std::optional<FilesystemUuid> filesystem_uuid(int descriptor) noexcept;
/// Format the UUID as 36 lowercase hexadecimal and separator characters.
[[nodiscard]] std::string uuid_text(const FilesystemUuid& id);

/// Physical NVMe and PCI identities resolved for a filesystem's backing device.
struct NvmeBlock final {
  /// Canonical sysfs path to the partition or whole block device.
  std::filesystem::path node;
  /// Parent NVMe controller path used for serial lookup and uniqueness checks.
  std::filesystem::path controller;
  /// PCI address of the controller's verified bus function.
  std::string pci;
};

/// Resolve a filesystem device number through sysfs or throw if no direct physical NVMe controller
/// can be identified.
[[nodiscard]] NvmeBlock nvme_block(std::uint64_t device);
/// Validate the profile, writable ext4 volumes, capacity, UUIDs and controller serials. Application
/// callers inspect directories through the mounted host root.
[[nodiscard]] DmaStorage inspect_dma_storage(const std::filesystem::path& profile,
                                             bool application);
/// Require MMLTK_DMA_STORAGE_LAYOUT and inspect its profile from the application's filesystem view.
[[nodiscard]] DmaStorage projected_dma_storage();
}  // namespace mmltk::common::system
