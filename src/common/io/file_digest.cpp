#include "file_digest.h"
#include "file_memory.h"
#include "common/types/byte_encoding.h"
#include <openssl/evp.h>
#include <sys/stat.h>
#include <algorithm>
#include <charconv>
#include <cerrno>
#include <system_error>
#include <utility>
#include <memory>
#include <stdexcept>

namespace mmltk::common::io {
namespace {
/// Cap each digest read and its reusable buffer at 16 MiB.
constexpr std::size_t kHashReadBytes = std::size_t{16U} * 1024U * 1024U;

/// Bind the OpenSSL context's lifetime to its owning smart pointer.
struct DigestContextDestroy {
  /// Release the context whether or not the digest was finalized.
  void operator()(EVP_MD_CTX* context) const noexcept { EVP_MD_CTX_free(context); }
};

/// Own one in-progress digest and free it on cancellation or failure.
using DigestContext = std::unique_ptr<EVP_MD_CTX, DigestContextDestroy>;

/// Allocate and initialize the selected digest algorithm or throw before accepting input.
[[nodiscard]] DigestContext make_digest_context(const EVP_MD* algorithm) {
  DigestContext context(EVP_MD_CTX_new());
  if (!context || EVP_DigestInit_ex(context.get(), algorithm, nullptr) != 1) {
    throw std::runtime_error("cannot initialize SHA-256 digest");
  }
  return context;
}

/// Append the supplied bytes, skipping empty input and throwing if OpenSSL rejects an update.
void update_digest(EVP_MD_CTX* context, const void* data, const std::size_t size) {
  if (size != 0U && EVP_DigestUpdate(context, data, size) != 1) {
    throw std::runtime_error("cannot update SHA-256 digest");
  }
}

/// Finalize the context and require exactly 32 output bytes.
[[nodiscard]] Sha256Digest finish_digest(EVP_MD_CTX* context) {
  Sha256Digest digest{};
  unsigned int digest_size = 0U;
  if (EVP_DigestFinal_ex(context, digest.data(), &digest_size) != 1 ||
      digest_size != digest.size()) {
    throw std::runtime_error("cannot finalize SHA-256 digest");
  }
  return digest;
}

/// Preserve file identity, extent and nanosecond timestamps from one metadata query.
FileSnapshot snapshot(const struct stat& value) {
  return {static_cast<std::uint64_t>(value.st_dev),
          static_cast<std::uint64_t>(value.st_ino),
          static_cast<std::uint64_t>(value.st_size),
          value.st_mtim.tv_sec,
          value.st_mtim.tv_nsec,
          value.st_ctim.tv_sec,
          value.st_ctim.tv_nsec};
}

/// Inspect an open descriptor and reject nonregular inputs or negative file sizes.
FileSnapshot snapshot(int fd) {
  struct stat value{};
  if (::fstat(fd, &value) != 0 || !S_ISREG(value.st_mode) || value.st_size < 0)
    throw std::runtime_error("cannot inspect digest input file");
  return snapshot(value);
}
}  // namespace

/// Keep the incremental SHA-256 state independent of OpenSSL declarations in the public header.
struct Sha256Hasher::Impl {
  /// Own the active digest context until successful finalization clears it.
  DigestContext context = make_digest_context(EVP_sha256());
};

Sha256Hasher::Sha256Hasher() : impl_(std::make_unique<Impl>()) {
}

Sha256Hasher::~Sha256Hasher() = default;

void Sha256Hasher::Update(std::span<const std::uint8_t> bytes) {
  if (!impl_->context)
    throw std::logic_error("SHA-256 digest already finalized");
  update_digest(impl_->context.get(), bytes.data(), bytes.size());
}

Sha256Digest Sha256Hasher::Finish() {
  if (!impl_->context)
    throw std::logic_error("SHA-256 digest already finalized");
  auto result = finish_digest(impl_->context.get());
  impl_->context.reset();
  return result;
}

FileSnapshot FileSnapshot::Read(int file_descriptor) {
  return snapshot(file_descriptor);
}

FileSnapshot FileSnapshot::Read(int fd, const std::filesystem::path& path) {
  try {
    const auto result = Read(fd);
    result.RequireUnchanged(path);
    return result;
  } catch (const std::runtime_error& error) {
    throw std::runtime_error(path.string() + ": " + error.what());
  }
}

void FileSnapshot::RequireUnchanged(int fd, const std::filesystem::path& path) const {
  if (Read(fd, path) != *this)
    throw std::runtime_error("opened file changed: " + path.string());
}

void FileSnapshot::ReadContents(const FileHandle& file, const std::filesystem::path& path,
                                std::span<char> output) const {
  if (output.size() != bytes)
    throw std::invalid_argument("snapshot read requires its complete byte extent: " +
                                path.string());
  file.pread_all(output.data(), output.size(), 0);
  RequireUnchanged(file.get(), path);
}

FileSnapshot FileSnapshot::Read(const std::filesystem::path& path) {
  const auto file = FileHandle::open_nonblocking(path);
  return Read(file.get(), path);
}

std::optional<FileSnapshot> FileSnapshot::ReadSymbolicLink(const std::filesystem::path& path) {
  struct stat entry{};
  if (::lstat(path.c_str(), &entry) < 0) {
    if (errno == ENOENT || errno == ENOTDIR)
      return {};
    throw std::system_error(errno, std::generic_category(), "inspect link " + path.string());
  }
  if (!S_ISLNK(entry.st_mode))
    return {};
  return snapshot(entry);
}

std::optional<FileSnapshot> FileSnapshot::ReadIfRegular(const std::filesystem::path& path) {
  struct stat value{};
  if (::stat(path.c_str(), &value) != 0) {
    if (errno == ENOENT || errno == ENOTDIR)
      return std::nullopt;
    throw std::system_error(errno, std::generic_category(), "inspect " + path.string());
  }
  if (!S_ISREG(value.st_mode) || value.st_size < 0)
    return std::nullopt;
  return snapshot(value);
}

FileSnapshot FileSnapshot::ReadContents(const std::filesystem::path& path, std::string& output,
                                        std::size_t maximum_bytes, const FileSnapshot* admitted) {
  const auto file = FileHandle::open_nonblocking(path);
  const auto observed = Read(file.get(), path);
  if (admitted && observed != *admitted)
    throw std::runtime_error("opened file differs from its admitted snapshot: " + path.string());
  std::string bytes;
  if (observed.bytes > std::min(maximum_bytes, bytes.max_size()))
    throw std::invalid_argument("file exceeds its byte budget: " + path.string());
  bytes.resize(static_cast<std::size_t>(observed.bytes));
  file.pread_all(bytes.data(), bytes.size(), 0);
  if (Read(file.get()) != observed)
    throw std::runtime_error("file changed while reading: " + path.string());
  observed.RequireUnchanged(path);
  output = std::move(bytes);
  return observed;
}

DigestedFileContents DigestedFileContents::Read(const std::filesystem::path& path,
                                                std::size_t maximum_bytes) {
  DigestedFileContents result;
  result.file.snapshot = FileSnapshot::ReadContents(path, result.bytes, maximum_bytes);
  result.file.sha256 = sha256_bytes(
      {reinterpret_cast<const std::uint8_t*>(result.bytes.data()), result.bytes.size()});
  return result;
}

void FileSnapshot::RequireUnchanged(const std::filesystem::path& path) const {
  if (ReadIfRegular(path) != *this)
    throw std::runtime_error("artifact changed during admission: " + path.string());
}

std::optional<FileDigests> try_file_digests(const std::filesystem::path& path, bool include_md5,
                                            std::function_ref<bool()> cancelled) {
  if (cancelled())
    return std::nullopt;
  const auto file = FileHandle::open_nonblocking(path);
  FileDigests result;
  result.snapshot = FileSnapshot::Read(file.get(), path);
  Sha256Hasher sha;
  auto md5 = include_md5 ? make_digest_context(EVP_md5()) : DigestContext{};
  const auto capacity =
      std::min<std::uint64_t>(kHashReadBytes, std::max<std::uint64_t>(result.snapshot.bytes, 1U));
  auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(capacity);
  for (std::uint64_t offset = 0; offset < result.snapshot.bytes;) {
    if (cancelled())
      return std::nullopt;
    const auto count = std::min<std::uint64_t>(capacity, result.snapshot.bytes - offset);
    file.pread_all(buffer.get(), count, offset);
    sha.Update(std::span(buffer.get(), count));
    if (md5)
      update_digest(md5.get(), buffer.get(), count);
    offset += count;
  }
  if (cancelled())
    return std::nullopt;
  if (snapshot(file.get()) != result.snapshot)
    throw std::runtime_error("artifact changed while computing digest");
  result.snapshot.RequireUnchanged(path);
  result.sha256 = sha.Finish();
  if (md5) {
    std::array<std::uint8_t, 16> bytes{};
    unsigned int size = 0;
    if (EVP_DigestFinal_ex(md5.get(), bytes.data(), &size) != 1 || size != bytes.size())
      throw std::runtime_error("cannot finalize MD5 digest");
    result.md5 = mmltk::common::types::hex_encode(bytes);
  }
  return result;
}

std::optional<Sha256Digest> try_sha256_file(const std::filesystem::path& path,
                                            std::function_ref<bool()> cancelled) {
  const auto digest = try_file_digests(path, false, cancelled);
  if (!digest)
    return std::nullopt;
  return digest->sha256;
}

Sha256Digest sha256_file(const std::filesystem::path& path, std::function_ref<bool()> cancelled) {
  const auto digest = try_sha256_file(path, cancelled);
  if (!digest)
    throw std::runtime_error("file digest cancelled");
  return *digest;
}

Sha256Digest sha256_bytes(const std::span<const std::uint8_t> bytes) {
  Sha256Hasher hash;
  hash.Update(bytes);
  return hash.Finish();
}

std::string sha256_hex(const Sha256Digest& digest) {
  return mmltk::common::types::hex_encode(digest);
}

std::string sha256_text_hex(std::string_view text) {
  return sha256_hex(
      sha256_bytes({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}));
}

Sha256Digest parse_sha256_hex(const std::string& value) {
  Sha256Digest digest{};
  if (value.size() != digest.size() * 2U) {
    throw std::runtime_error("SHA-256 digest must contain 64 hexadecimal characters");
  }
  for (std::size_t index = 0U; index < digest.size(); ++index) {
    const char* begin = value.data() + index * 2U;
    unsigned int byte = 0U;
    const auto parsed = std::from_chars(begin, begin + 2, byte, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != begin + 2 || byte > 0xFFU) {
      throw std::runtime_error("SHA-256 digest contains invalid hexadecimal data");
    }
    digest[index] = static_cast<std::uint8_t>(byte);
  }
  return digest;
}
}  // namespace mmltk::common::io
