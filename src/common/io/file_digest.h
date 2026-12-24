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
namespace mmltk::common::io {
class FileHandle;
using Sha256Digest = std::array<std::uint8_t, 32>;
class Sha256Hasher final {
public:
 Sha256Hasher();
 ~Sha256Hasher();
 Sha256Hasher(const Sha256Hasher&) = delete;
 Sha256Hasher& operator=(const Sha256Hasher&) = delete;
 void Update(std::span<const std::uint8_t> bytes);
 [[nodiscard]] Sha256Digest Finish();

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
struct FileSnapshot final {
 std::uint64_t device{}, inode{}, bytes{};
 std::int64_t modified_seconds{}, modified_nanoseconds{}, changed_seconds{}, changed_nanoseconds{};
 auto operator<=>(const FileSnapshot&) const = default;
 [[nodiscard]] static FileSnapshot Read(const std::filesystem::path& path);
 // Read the exact bytes of one regular descriptor and verify its named generation.
 [[nodiscard]] static FileSnapshot ReadContents(const std::filesystem::path&, std::string& output, std::size_t maximum_bytes, const FileSnapshot* admitted = nullptr);
 [[nodiscard]] static FileSnapshot Read(int file_descriptor);
 [[nodiscard]] static FileSnapshot Read(int file_descriptor, const std::filesystem::path&);
 void ReadContents(const FileHandle&, const std::filesystem::path&, std::span<char>) const;
 void RequireUnchanged(int file_descriptor, const std::filesystem::path&) const;
 [[nodiscard]] static std::optional<FileSnapshot> ReadSymbolicLink(const std::filesystem::path&);
 [[nodiscard]] static std::optional<FileSnapshot> ReadIfRegular(const std::filesystem::path&);
 void RequireUnchanged(const std::filesystem::path& path) const;
};
struct FileDigests final {
 FileSnapshot snapshot;
 Sha256Digest sha256;
 std::string md5;
};
// Small files whose exact verified bytes are also consumed by a parser.
struct DigestedFileContents final {
 FileDigests file;
 std::string bytes;
 [[nodiscard]] static DigestedFileContents Read(const std::filesystem::path&, std::size_t maximum_bytes);
};
[[nodiscard]] std::optional<FileDigests> try_file_digests(const std::filesystem::path& path, bool include_md5, std::function_ref<bool()> cancelled = +[]() noexcept { return false; });
[[nodiscard]] Sha256Digest sha256_bytes(std::span<const std::uint8_t> bytes);
[[nodiscard]] Sha256Digest sha256_file(const std::filesystem::path& path, std::function_ref<bool()> cancelled = +[]() noexcept { return false; });
[[nodiscard]] std::optional<Sha256Digest> try_sha256_file(const std::filesystem::path& path, std::function_ref<bool()> cancelled = +[]() noexcept { return false; });
[[nodiscard]] std::string sha256_hex(const Sha256Digest& digest);
[[nodiscard]] Sha256Digest parse_sha256_hex(const std::string& value);
}  // namespace mmltk::common::io
