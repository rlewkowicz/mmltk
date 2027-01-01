#pragma once
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace mmltk::common::io {
class FileHandle;
/// The 32 raw digest bytes in SHA-256 output order.
using Sha256Digest = std::array<std::uint8_t, 32>;

/// Accumulate ordered byte spans into one SHA-256 digest that can be finalized once.
class Sha256Hasher final {
public:
  /// Start an empty digest or throw if the backend cannot initialize it.
  Sha256Hasher();
  /// Release unfinished digest state without producing a result.
  ~Sha256Hasher();
  /// Prevent two hashers from sharing a partially accumulated byte sequence.
  Sha256Hasher(const Sha256Hasher&) = delete;
  /// Disallow overwriting the active digest with another hasher's state.
  Sha256Hasher& operator=(const Sha256Hasher&) = delete;
  /// Consume the span before returning and reject updates after successful finalization.
  void Update(std::span<const std::uint8_t> bytes);
  /// Return the accumulated digest, release the context and reject subsequent attempts to finalize.
  [[nodiscard]] Sha256Digest Finish();

private:
  struct Impl;
  /// Exclusively own the backend state throughout the hasher's lifetime.
  std::unique_ptr<Impl> impl_;
};

/// File identity and metadata used to detect changes between admission and consumption.
struct FileSnapshot final {
  /// Filesystem device number that scopes the inode number.
  std::uint64_t device{};
  /// File serial number within the recorded filesystem.
  std::uint64_t inode{};
  /// Observed length in bytes, including the target text length for a symbolic link.
  std::uint64_t bytes{};
  /// Whole seconds since the Unix epoch for the last content modification.
  std::int64_t modified_seconds{};
  /// Subsecond nanosecond component of the modification timestamp.
  std::int64_t modified_nanoseconds{};
  /// Whole seconds since the Unix epoch for the last inode status change.
  std::int64_t changed_seconds{};
  /// Subsecond nanosecond component of the status change timestamp.
  std::int64_t changed_nanoseconds{};
  /// Compare every identity, size and timestamp component in declaration order.
  auto operator<=>(const FileSnapshot&) const = default;
  /// Open the named file without blocking on special files and verify that the path still names the
  /// observed regular file.
  [[nodiscard]] static FileSnapshot Read(const std::filesystem::path& path);
  /// Replace output only after a complete read within the byte budget and verification of the
  /// descriptor, path and optional admitted snapshot.
  [[nodiscard]] static FileSnapshot ReadContents(const std::filesystem::path&, std::string& output,
                                                 std::size_t maximum_bytes,
                                                 const FileSnapshot* admitted = nullptr);
  /// Snapshot a borrowed descriptor or throw if it does not refer to a regular file with a valid
  /// length.
  [[nodiscard]] static FileSnapshot Read(int file_descriptor);
  /// Inspect the descriptor and require matching metadata at the path, including the path in
  /// failure diagnostics.
  [[nodiscard]] static FileSnapshot Read(int file_descriptor, const std::filesystem::path&);
  /// Require a span exactly as large as the snapshot, read from offset zero and recheck the
  /// descriptor and path afterward.
  void ReadContents(const FileHandle&, const std::filesystem::path&, std::span<char>) const;
  /// Throw if the descriptor or the file now reached through the path differs from this snapshot.
  void RequireUnchanged(int file_descriptor, const std::filesystem::path&) const;
  /// Inspect the final link itself, returning no value for an absent or nonlink entry and throwing
  /// on other lookup failures.
  [[nodiscard]] static std::optional<FileSnapshot> ReadSymbolicLink(const std::filesystem::path&);
  /// Follow symbolic links and return no value for missing or nonregular targets, propagating other
  /// inspection errors.
  [[nodiscard]] static std::optional<FileSnapshot> ReadIfRegular(const std::filesystem::path&);
  /// Reject a missing, replaced or modified regular file at the supplied path.
  void RequireUnchanged(const std::filesystem::path& path) const;
};

/// Checksums from a single pass over a file whose metadata was verified before and after reading.
struct FileDigests final {
  /// File generation against which the checksums were computed.
  FileSnapshot snapshot;
  /// Binary SHA-256 value for the complete byte stream.
  Sha256Digest sha256;
  /// Lowercase hexadecimal MD5 when requested, otherwise an empty string.
  std::string md5;
};

/// Keep a parser's exact input together with the snapshot and checksum of those bytes.
struct DigestedFileContents final {
  /// Metadata and SHA-256 of the stored contents, with MD5 omitted.
  FileDigests file;
  /// Owned file bytes, preserving embedded zeros.
  std::string bytes;
  /// Read at most the admitted byte limit, verify the file remained stable and hash the returned
  /// buffer.
  [[nodiscard]] static DigestedFileContents Read(const std::filesystem::path&,
                                                 std::size_t maximum_bytes);
};

/// Compute SHA-256 and optional MD5 together. Return no value on cancellation and throw on file
/// changes, I/O or digest errors.
[[nodiscard]] std::optional<FileDigests> try_file_digests(
    const std::filesystem::path& path, bool include_md5,
    std::function_ref<bool()> cancelled = +[]() noexcept { return false; });
/// Hash the complete span, including the valid empty input.
[[nodiscard]] Sha256Digest sha256_bytes(std::span<const std::uint8_t> bytes);
/// Hash one stable regular file and throw on cancellation as well as read or validation failure.
[[nodiscard]] Sha256Digest sha256_file(
    const std::filesystem::path& path,
    std::function_ref<bool()> cancelled = +[]() noexcept { return false; });
/// Return no digest on cancellation, propagating errors if hashing fails or the file changes.
[[nodiscard]] std::optional<Sha256Digest> try_sha256_file(
    const std::filesystem::path& path,
    std::function_ref<bool()> cancelled = +[]() noexcept { return false; });
/// Encode the digest as 64 lowercase hexadecimal characters in byte order.
[[nodiscard]] std::string sha256_hex(const Sha256Digest& digest);
/// Hash the exact bytes of the view and return lowercase hexadecimal text.
[[nodiscard]] std::string sha256_text_hex(std::string_view text);
/// Decode exactly 64 hexadecimal digits in either case, rejecting prefixes, separators and invalid
/// digits.
[[nodiscard]] Sha256Digest parse_sha256_hex(const std::string& value);
}  // namespace mmltk::common::io
