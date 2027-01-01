#pragma once
#include <cstddef>
#include <cstdint>
#include "common/io/file_digest.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <filesystem>
#include <memory>
#include "common/io/staging_directory.h"
#include <span>
#include <string>
#include <vector>
#include "backend/data/compiler/compile_output_options.h"
#include "compiled_tensor_format.h"
#include "common/io/file_memory.h"
#include "common/system/dma_storage.h"
#include "common/types/cancellation_observation.h"

/// Defines compiled tensor object storage across file shards and enrolled raw regions.
namespace mmltk::backend::data::tensor {
/// Describes the identity and physical extent of one published object shard.
struct Member final {
  /// Uniquely identifies the shard within the tensor object.
  Uuid shard{};
  /// Records the digest used to verify this generation’s member header.
  Digest header{};
  /// Measures the entire aligned member extent in bytes.
  std::uint64_t bytes{};
  /// Offsets this member within its admitted storage endpoint.
  std::uint64_t base{};
  /// Captures the committed file identity for replacement detection.
  common::io::FileSnapshot file{};
  /// Identifies the volume or enrolled raw target containing this member.
  Uuid filesystem{};
  /// Records the exact byte length of the absolute member pathname.
  std::uint32_t path_bytes{};
  /// Constrains member size and placement to the destination block boundary.
  std::uint32_t alignment{};
};
MMLTK_REFLECT_FIELDS(Member)
static_assert(width<Member>() == 144);

/// Pins the identity and capacity of a candidate storage destination during compilation.
struct Destination final {
  /// Holds the canonical directory or enrolled raw endpoint.
  std::filesystem::path path;
  /// Binds the destination to the admitted storage identity.
  Uuid filesystem{};
  /// Records usable bytes after reserving the working margin.
  std::uint64_t available{};
  /// Identifies the mounted device or raw endpoint checked against the named path.
  std::uint64_t device{};
  /// Marks the starting byte for the next member on this target.
  std::uint64_t base{};
  /// Specifies the required block alignment in bytes.
  std::uint32_t alignment{};
  /// Selects immutable file creation or raw generation handling.
  CompileBackend backend{};
  /// Holds the pinned directory or raw descriptor until an admitted writer takes custody.
  common::io::FileHandle directory;
  /// Retains the original named node for detecting substitution.
  common::io::StagedNode node;
  /// Reject a replaced path, changed device or different mounted filesystem.
  void check_identity() const;
  /// Check that the member's volume, offset, alignment and any recorded device match this target.
  void check_member(const Member&) const;
  /// Revalidate target identity and require unchanged raw append position and capacity.
  void check() const;
  /// Reserves storage headroom that compilation must leave available.
  static constexpr std::uint64_t working_margin = common::system::DmaStorage::working_margin;

  /// Subtract the working margin from the byte budget without unsigned underflow.
  [[nodiscard]] static constexpr std::uint64_t usable(std::uint64_t bytes) noexcept {
    return bytes > working_margin ? bytes - working_margin : 0;
  }
};
class BlockTarget;

/// Opens and validates storage once, exposing facts to readers and transferring raw descriptors
/// only when beginning a member.
class Destinations final {
public:
  /// Keeps output options together with the ordered set of verified destinations.
  struct Admission final {
    /// Retains the requested format, backend, shard count and storage limits.
    CompileOutputOptions options;
    /// Owns the admitted destinations and their pinned handles.
    std::vector<Destination> targets;
  };

  /// Admit distinct qualified targets and reject incompatible layout, identity or available
  /// capacity.
  explicit Destinations(const CompileOutputOptions&);
  /// Transfer access to the admitted target collection without reopening destinations.
  Destinations(Destinations&&) noexcept = default;
  /// Prevent competing copies from taking the same enrolled raw descriptor.
  Destinations(const Destinations&) = delete;

  /// Share read-only access to the complete admission for dependent owners.
  [[nodiscard]] std::shared_ptr<const Admission> admission() const noexcept { return admission_; }

  /// Borrow the output configuration associated with these destinations.
  [[nodiscard]] const CompileOutputOptions& options() const noexcept { return admission_->options; }

  /// Inspect the ordered destinations without transferring their descriptors.
  [[nodiscard]] std::span<const Destination> targets() const noexcept {
    return admission_->targets;
  }

  /// Pairs a journal location with the directory descriptor used for publication.
  struct Journal final {
    /// Gives the selected journal pathname when the layout requires one.
    std::filesystem::path path;
    /// Borrows the destination or staging directory used for relative file operations.
    int directory = -1;
  };

  /// Choose a journal by ordinal and backend, keeping staging ownership for raw or legacy layouts.
  [[nodiscard]] Journal journal(std::size_t ordinal, const std::filesystem::path& output,
                                int staging) const;
  /// Require an intact admission with the expected number of still-valid targets.
  void check() const;
  /// Check the aligned pixel and identity footprint against budget and available shards and return
  /// its minimum bytes.
  [[nodiscard]] std::uint64_t require_population(std::uint64_t images, std::uint64_t stride) const;
  /// Recheck capacity and identity, then create a new exclusive file or transfer the raw descriptor
  /// to the writer.
  [[nodiscard]] BlockTarget begin(std::size_t, const Uuid& object, std::uint64_t generation,
                                  const Member&);

private:
  /// Shares the verified target collection while retaining authority to begin writes.
  std::shared_ptr<Admission> admission_;
};

/// Resolve the shard's immutable filename or reuse the raw endpoint pathname.
[[nodiscard]] std::filesystem::path member_path(const Destination&, const Uuid&);

/// Owns an open member descriptor tied to a particular object and generation.
class BlockTarget final {
public:
  /// Identifies the storage controller and namespace for a verified raw member.
  struct RawController final {
    /// Names the controller by PCI domain, bus, device and function.
    std::string pci;
    /// Identifies the NVMe namespace reported by the enrolled endpoint.
    std::uint32_t nsid{};
  };

  /// Read controller identity from an enrolled raw member after rechecking its target.
  [[nodiscard]] RawController raw_controller() const;
  /// Open a canonical member read-only, validate identity and pin the requested generation when
  /// raw.
  static BlockTarget open(const std::filesystem::path&, CompileBackend, const Uuid&,
                          std::uint64_t generation, const Member&);
  /// Transfer descriptor ownership and its associated generation metadata.
  BlockTarget(BlockTarget&&) noexcept = default;
  /// Replace this target with a moved member and its owned file handle.
  BlockTarget& operator=(BlockTarget&&) noexcept = default;

  /// Borrow the admitted member identity including any committed file snapshot.
  [[nodiscard]] const Member& identity() const noexcept { return member_; }

  /// Borrow the absolute pathname identifying the opened member.
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  /// Check whether this target uses the raw region backend.
  [[nodiscard]] bool raw() const noexcept { return backend_ == CompileBackend::RawRegion; }

  /// Borrow the open descriptor without changing ownership.
  [[nodiscard]] int descriptor() const noexcept { return file_.get(); }

  /// Read a checked member-relative byte range while observing cancellation.
  void read(std::uint64_t offset, std::span<std::uint8_t>,
            common::concurrency::CancellationObservation = {}) const;
  /// Write a bounded byte span at a member-relative offset and honor cancellation.
  void write(std::uint64_t offset, std::span<const std::uint8_t>,
             common::concurrency::CancellationObservation);
  /// Synchronize pending member writes and report storage failures.
  void flush();
  /// Publish header identity and commit the raw generation or sync a read-only file and its
  /// directory.
  void commit(const Destination&, Member&);
  /// Reject a changed generation or a file no longer matching its admitted identity.
  void require_unchanged() const;
  /// Pin an admitted raw generation or reopen a verified ext4 or XFS member after checking
  /// direct-I/O alignment.
  [[nodiscard]] common::io::FileHandle open_direct() const;
  /// Map a file-backed member for CPU access and reject raw tensor input.
  [[nodiscard]] common::io::MappedByteRegion map_cpu() const;

private:
  friend class Destinations;
  /// Validate object, shard, generation, aligned extent and absolute path before attaching a
  /// handle.
  BlockTarget(std::filesystem::path, CompileBackend, const Uuid&, std::uint64_t, const Member&);
  /// Bind an enrolled raw generation operation to the admitted object and member identity.
  void raw_generation(unsigned long operation) const;
  /// Retains the member's absolute name for revalidation.
  std::filesystem::path path_;
  /// Determines which read, write and durability operations are available.
  CompileBackend backend_;
  /// Identifies the tensor object to which the member belongs.
  Uuid object_;
  /// Binds accesses to the selected publication generation.
  std::uint64_t generation_;
  /// Caches member bounds and identity evidence across transfers.
  Member member_;
  /// Keeps the open storage descriptor alive for this target.
  common::io::FileHandle file_;
};
}  // namespace mmltk::backend::data::tensor
