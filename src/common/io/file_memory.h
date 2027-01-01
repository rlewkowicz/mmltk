#pragma once
#include "scoped_fd.h"
#include "common/types/cancellation_observation.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <sys/types.h>
#include <system_error>
#include <vector>

namespace mmltk::common::io {
/// Construct a runtime error from the current errno, operation and optional path.
[[nodiscard]] std::runtime_error errno_error(const char* action, const std::string& path = {});
/// Attempt recursive removal without throwing, leaving dangling symbolic links untouched and
/// allowing mounted subdirectories.
void remove_path_recursively_best_effort(const std::filesystem::path& path) noexcept;
/// Create missing parent directories and return the parent, using the current directory for a bare
/// filename.
[[nodiscard]] std::filesystem::path ensure_parent_directory(const std::filesystem::path& path);
/// Flush directory entry changes to storage or throw if the parent cannot be opened or
/// synchronized.
void sync_parent_directory(const std::filesystem::path& path);
/// Remove the named entry and descendants without following child links or crossing devices.
/// Missing paths succeed and other failures set the error.
[[nodiscard]] bool remove_tree_no_follow(const std::filesystem::path& path,
                                         std::error_code& error) noexcept;
/// Resolve the absolute parent while preserving the final directory entry, including a symbolic
/// link at the leaf.
[[nodiscard]] std::filesystem::path resolved_file_entry(const std::filesystem::path& path);

/// Pin a publication lock's identity across separate opens so callers can acquire independent
/// advisory locks.
class FilePublicationLock final {
public:
  /// Specify which filesystem aliases are admissible for a publication lock.
  enum class Links {
    /// Permit an existing symlink to a regular file and retain both identities for revalidation.
    ExistingRegularTarget,
    /// Require a regular lock file with exactly one hard link and reject a symbolic link at the
    /// leaf.
    SingleEntry
  };
  /// Observe the existing path under the chosen link policy without creating the lock or missing
  /// parents.
  FilePublicationLock(const std::filesystem::path& path, Links links);
  /// Borrow the selected absolute entry path for the lifetime of the shared lock state.
  [[nodiscard]] const std::filesystem::path& path() const noexcept;
  /// Return the parent through retained descriptors, which must remain open while using the
  /// returned path.
  [[nodiscard]] std::filesystem::path anchored_directory() const;
  /// Open a fresh descriptor for locking. Creation also makes missing parents, while a read of an
  /// unobserved absent lock returns an empty descriptor.
  [[nodiscard]] ScopedFd Open(bool create) const;
  /// Throw if the selected directory, admitted link or pinned regular file has been replaced or
  /// removed.
  void RequireUnchanged() const;

private:
  struct State;
  /// Share the retained filesystem objects and validation mutex between copies.
  std::shared_ptr<State> state_;
};

/// Own an exclusively created temporary name and roll it back unless the caller completes the
/// handoff. Rollback closes before unlinking. Failed acquisition leaves existing files untouched.
class ExclusiveOutput final {
public:
  /// Create a close-on-exec temporary file from a template ending in six X characters and retain
  /// any creation error.
  explicit ExclusiveOutput(std::string path_template) noexcept;
  /// Close any retained descriptor before unlinking a successfully created file that was not kept.
  ~ExclusiveOutput();
  /// Keep responsibility for removing the temporary name with a single object.
  ExclusiveOutput(const ExclusiveOutput&) = delete;
  /// Prevent assignment from losing an existing cleanup obligation.
  ExclusiveOutput& operator=(const ExclusiveOutput&) = delete;

  /// Return the creation errno or zero on successful acquisition.
  [[nodiscard]] int error() const noexcept { return error_; }

  /// Borrow the generated filename after successful creation and before keeping it.
  [[nodiscard]] const std::string& path() const noexcept { return path_; }

  /// Transfer descriptor ownership while retaining responsibility for removing the file.
  [[nodiscard]] int release_descriptor() noexcept { return descriptor_.release(); }

  /// Transfer the descriptor to a C stream on success, retaining it when conversion returns null.
  [[nodiscard]] std::FILE* open_stream(const char* mode) noexcept;

  /// Cancel automatic unlinking and clear the recorded path without transferring the descriptor.
  void keep() noexcept { path_.clear(); }

private:
  /// Mutable creation template replaced by the generated name and cleared on successful handoff.
  std::string path_;
  /// Close the temporary descriptor unless a caller or stream takes it.
  ScopedFd descriptor_;
  /// Saved creation error that also prevents unlinking a path never acquired.
  int error_{};
};

/// Move-only descriptor owner for positional I/O, storage allocation and synchronization. Optional
/// syscall counters include interrupted attempts.
class FileHandle {
public:
  /// Start without an open descriptor.
  FileHandle() = default;
  /// Take responsibility for closing the supplied descriptor.
  explicit FileHandle(int fd) noexcept;
  /// Forbid duplicate ownership of a single descriptor.
  FileHandle(const FileHandle&) = delete;
  /// Prevent two handles from closing the same descriptor through assignment.
  FileHandle& operator=(const FileHandle&) = delete;
  /// Transfer the descriptor and leave the source empty.
  FileHandle(FileHandle&&) noexcept = default;
  /// Close the previous descriptor and take ownership from the source.
  FileHandle& operator=(FileHandle&&) noexcept = default;
  /// Open for reading with nonblocking and close-on-exec flags, throwing a system error on failure.
  [[nodiscard]] static FileHandle open_nonblocking(const std::filesystem::path& path);
  /// Open an existing path for reading or throw a runtime error with the path.
  [[nodiscard]] static FileHandle open_readonly(const std::string& path);
  /// Create or truncate a read/write file before attempting allocation for the requested size in
  /// bytes.
  [[nodiscard]] static FileHandle create_output(const std::string& path, std::size_t bytes);
  /// Replace the template with an exclusive temporary filename and size the file. The default mode
  /// is 0644 and mode 0600 preserves the creation mask.
  [[nodiscard]] static FileHandle create_unique_output(std::string& path_template,
                                                       std::size_t bytes, mode_t mode = 0644);
  /// Borrow the descriptor, returning a negative number when empty.
  [[nodiscard]] int get() const noexcept;
  /// Return the current file length in bytes, rejecting inspection failure or an unrepresentable
  /// size.
  [[nodiscard]] std::size_t size() const;
  /// Attempt allocation from byte zero and fall back to setting the logical file length if
  /// allocation fails.
  void preallocate(std::size_t bytes) const;

  /// A half-open byte interval whose end must fit a native file offset. Validate each range before
  /// issuing any batch operation.
  struct Range {
    /// Zero-based position of the first byte in the file.
    std::size_t offset = 0;
    /// Number of bytes in the interval, with zero denoting an empty range.
    std::size_t bytes = 0;
    /// Return the exclusive byte offset or throw if addition or native offset conversion would
    /// overflow.
    [[nodiscard]] std::size_t end() const;
  };
  /// Select the extent included around each input interval during normalization.
  enum class RangeCoverage {
    /// Retain the requested byte boundaries when merging ranges.
    Exact,
    /// Expand each nonempty interval outward to 4096-byte boundaries before merging.
    CoverPages
  };
  /// Validate all extents, drop empty ranges, sort by offset and merge touching or overlapping
  /// intervals with optional page expansion.
  [[nodiscard]] static std::vector<Range> normalize_ranges(std::span<const Range>,
                                                           RangeCoverage = RangeCoverage::Exact);
  /// Set the logical byte length without forcing allocation, checking cancellation before each
  /// truncate attempt. Optional counters include retries after interruption.
  void resize_sparse(std::size_t bytes, std::uint64_t* syscalls = nullptr,
                     concurrency::CancellationObservation = {}) const;
  /// Allocate storage for one checked byte interval or throw on allocation failure.
  void allocate_range(std::size_t offset, std::size_t bytes) const;
  /// Validate every range before allocating nonempty intervals in order. Cancellation or failure
  /// may leave earlier allocations in place.
  void allocate_ranges(std::span<const Range>, concurrency::CancellationObservation = {},
                       std::uint64_t* syscalls = nullptr) const;
  /// Reclaim storage without changing file length. Return false for unsupported hole punching,
  /// throw on other errors or cancellation and optionally count completed ranges. Earlier
  /// completions remain counted on failure.
  [[nodiscard]] bool punch_holes(std::span<const Range>, concurrency::CancellationObservation = {},
                                 std::uint64_t* syscalls = nullptr,
                                 std::size_t* completed = nullptr) const;

  /// One borrowed segment of a positional scatter/gather write.
  struct WriteSpan {
    /// Address of readable storage that must remain valid throughout the write.
    const void* data;
    /// Number of source bytes to append, skipping empty segments.
    std::size_t bytes;
  };

  /// Write all segments consecutively at the requested byte offset, retrying partial writes and
  /// throwing on cancellation, error or zero progress. Keep the input spans alive through return.
  void pwritev_all(std::span<const WriteSpan>, std::size_t offset,
                   std::uint64_t* syscalls = nullptr,
                   concurrency::CancellationObservation = {}) const;
  /// Write the exact byte count at the given offset without advancing the file position. Failure
  /// can leave a partial write.
  void pwrite_all(const void* source, std::size_t bytes, std::size_t offset,
                  std::uint64_t* syscalls = nullptr,
                  concurrency::CancellationObservation = {}) const;
  /// Fill the destination from the specified byte offset, throwing on cancellation, unexpected EOF
  /// or I/O failure.
  void pread_all(void* destination, std::size_t bytes, std::size_t offset,
                 std::uint64_t* syscalls = nullptr,
                 concurrency::CancellationObservation = {}) const;
  /// Submit file access advice for the byte interval, rejecting invalid native offsets and reported
  /// advice errors.
  void advise(std::size_t offset, std::size_t bytes, int advice) const;
  /// Wait for file data and required retrieval metadata to reach storage or throw on failure.
  void sync_data() const;

private:
  /// Own the underlying descriptor until destruction or transfer to another handle.
  ScopedFd fd_;
};

/// Report where creation of a sized anonymous file failed and retain the system error.
struct MemfdFailure final {
  /// Identify the failing operation before the descriptor was returned.
  enum class Stage {
    /// The kernel could not create a sealable memory file.
    Create,
    /// The requested length was unrepresentable or the kernel rejected resizing.
    Resize
  };
  /// Operation responsible for the failure.
  Stage stage;
  /// Errno value from the failing call, or EOVERFLOW for an unrepresentable length.
  int error;
};

/// Create a close-on-exec, sealable memory file of the requested byte size or return the failing
/// stage and errno.
[[nodiscard]] std::expected<ScopedFd, MemfdFailure> create_sized_memfd(const char* name,
                                                                       std::size_t bytes) noexcept;
/// Permanently fix the file length while permitting writes, returning zero on success or the errno
/// value.
[[nodiscard]] int seal_memfd_size(int descriptor) noexcept;
/// Require exactly the size and seal-set restrictions, returning false for additional seals or
/// failed inspection.
[[nodiscard]] bool has_fixed_memfd_seals(int descriptor) noexcept;

/// Own one memory mapping and release it automatically when replaced or destroyed.
class MappedByteRegion {
public:
  /// Start with a null address and zero mapped bytes.
  MappedByteRegion() = default;
  /// Unmap any retained region without propagating cleanup errors.
  ~MappedByteRegion();
  /// Require an explicit move to transfer responsibility for unmapping.
  MappedByteRegion(const MappedByteRegion&) = delete;
  /// Prevent a copied address from acquiring a second unmapping owner.
  MappedByteRegion& operator=(const MappedByteRegion&) = delete;
  /// Take the mapping without copying its contents and clear the source.
  MappedByteRegion(MappedByteRegion&& other) noexcept;
  /// Unmap the current region before taking a different owner's address and length.
  MappedByteRegion& operator=(MappedByteRegion&& other) noexcept;
  /// Map the requested bytes from offset zero for shared reading and writing or return errno.
  [[nodiscard]] static std::expected<MappedByteRegion, int> map_shared(int descriptor,
                                                                       std::size_t bytes) noexcept;
  /// Allocate private writable anonymous memory, returning an empty region for zero bytes and
  /// throwing on mapping failure.
  [[nodiscard]] static MappedByteRegion allocate_anonymous(std::size_t bytes);
  /// Replace the current region with a private read-only mapping from offset zero, preserving the
  /// old mapping if the new request fails.
  void map_private_readonly(int descriptor, std::size_t bytes, const char* action,
                            const std::string& path = {});
  /// Unmap the previous region and take ownership of the supplied mapping and byte extent.
  void adopt(void* address, std::size_t bytes) noexcept;
  /// Release the current mapping and clear its address and length without throwing.
  void unmap() noexcept;
  /// Borrow the mapped base address until replacement or release, or obtain null for an empty
  /// region.
  [[nodiscard]] void* address() const noexcept;
  /// Return the owned mapping length in bytes, zero when empty.
  [[nodiscard]] std::size_t mapped_bytes() const noexcept;

private:
  /// Base address passed to unmap, with null denoting an empty owner.
  void* address_ = nullptr;
  /// Extent in bytes paired with the base address for release.
  std::size_t bytes_ = 0;
};

/// Retain an open descriptor alongside a shared read-only view of the complete file.
class MappedFile {
public:
  /// Start without an open file or a mapped view.
  MappedFile() = default;
  /// Keep the file and its mapping under one owner.
  MappedFile(const MappedFile&) = delete;
  /// Forbid copying another mapping over the current descriptor and view.
  MappedFile& operator=(const MappedFile&) = delete;
  /// Transfer descriptor and mapping together without copying file bytes.
  MappedFile(MappedFile&&) noexcept = default;
  /// Release the old file and view while taking both resources from the source.
  MappedFile& operator=(MappedFile&&) noexcept = default;
  /// Open and map the file, returning a system error code on open, inspection or mapping failure.
  [[nodiscard]] static std::expected<MappedFile, std::error_code> try_open_readonly(
      const std::string& path);
  /// Consume an open handle and map its current length, preserving an empty file as an open handle
  /// without a mapping.
  [[nodiscard]] static std::expected<MappedFile, std::error_code> try_map_readonly(FileHandle file);

  /// Borrow the retained file handle for descriptor operations while the mapped file remains alive.
  [[nodiscard]] const FileHandle& file() const noexcept { return file_; }

  /// Open a complete read-only view or throw a system error identifying the requested path.
  [[nodiscard]] static MappedFile open_readonly(const std::string& path);
  /// Compare device and inode with the named path, throwing if either object cannot be inspected.
  [[nodiscard]] bool matches_file(const std::filesystem::path&) const;
  /// Borrow the mapped bytes until the view is released, with null returned for an empty file.
  [[nodiscard]] const std::uint8_t* data() const noexcept;
  /// Return the byte length captured when the mapping was created.
  [[nodiscard]] std::size_t size() const noexcept;
  /// Validate the byte interval and apply memory advice across its covering pages, clipping
  /// expansion at the mapping end.
  void advise_aligned_range(std::size_t offset, std::size_t bytes, int advice) const;

private:
  /// Keep the original descriptor available for identity checks and file advice.
  FileHandle file_;
  /// Own the read-only view independently of subsequent changes to the filename.
  MappedByteRegion region_;
};
}  // namespace mmltk::common::io
