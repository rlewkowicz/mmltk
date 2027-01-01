#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "benchmark_image_input.h"
#include "acquisition/detail/benchmark_cache.h"
#include "acquisition/detail/benchmark_storage.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include "pch_std.h"
#include "pch_linux.h"

namespace mmltk::backend::data::benchmark_internal {
/// Schedules header validation and admits mapped byte capacity.
using detail::CompileExecution;
/// Carries descriptor and byte custody from inspection through image consumption.
using mmltk::backend::data::detail::CompileAllowance;
/// Describes mapped input and publication descriptor demands.
using mmltk::backend::data::detail::CompileResources;
/// Routes header checks to their scheduler class.
using mmltk::backend::data::detail::CompileTaskKind;

namespace {
/// Provides descriptor ownership, read-only mappings and operating system diagnostics.
namespace io = mmltk::common::io;
/// Observes cancellation during opening, bounded preload and publication.
using Cancellation = mmltk::common::concurrency::CancellationObservation;

/// Captures device, inode, size and modification time while excluding status changes caused by
/// rename or unlink.
std::array<std::uint64_t, 5> identity(const struct stat& value) {
  // Rename/unlink can change ctime; neither changes the immutable payload.
  return {static_cast<std::uint64_t>(value.st_dev), static_cast<std::uint64_t>(value.st_ino),
          static_cast<std::uint64_t>(value.st_size),
          static_cast<std::uint64_t>(value.st_mtim.tv_sec),
          static_cast<std::uint64_t>(value.st_mtim.tv_nsec)};
}

/// Shares a private read-only mapping of the supplied descriptor's byte extent.
std::shared_ptr<io::MappedByteRegion> map_image(int descriptor, std::size_t bytes) {
  auto mapping = std::make_shared<io::MappedByteRegion>();
  mapping->map_private_readonly(descriptor, bytes, "cannot map cached benchmark image");
  return mapping;
}
}  // namespace

std::filesystem::path cached_image_path(const std::filesystem::path& root,
                                        const std::uint64_t image_id) {
  std::array<char, 24> relative{};
  const std::size_t length = format_cached_image_relative_path(image_id, relative);
  return root / std::string(relative.data(), length);
}

std::size_t format_cached_image_relative_path(const std::uint64_t image_id,
                                              const std::span<char> output) {
  constexpr std::size_t kPathCharacters = 23U;
  constexpr std::size_t kRequiredBytes = kPathCharacters + 1U;
  if (output.size() < kRequiredBytes) {
    throw std::runtime_error("cached benchmark image path buffer is too small");
  }
  const int length = std::snprintf(output.data(), output.size(), "%02llx/%016llx.jpg",
                                   static_cast<unsigned long long>(image_id & 0xFFU),
                                   static_cast<unsigned long long>(image_id));
  if (length != static_cast<int>(kPathCharacters)) {
    throw std::runtime_error("cannot format cached benchmark image ID");
  }
  return static_cast<std::size_t>(length);
}

BenchmarkImageReadError::BenchmarkImageReadError(std::uint16_t source, std::uint64_t id,
                                                 std::string detail)
    : std::runtime_error("benchmark cached image " + std::to_string(id) +
                         " cannot be read: " + std::move(detail)),
      source_index_(source),
      source_image_id_(id) {
}

std::uint16_t BenchmarkImageReadError::source_index() const noexcept {
  return source_index_;
}

std::uint64_t BenchmarkImageReadError::source_image_id() const noexcept {
  return source_image_id_;
}

BenchmarkEncodedImage::BenchmarkEncodedImage(CompileAllowance allowance,
                                             std::shared_ptr<const void> backing,
                                             std::span<const std::uint8_t> encoded,
                                             BenchmarkImageHeader header, Identity stamp,
                                             Storage storage, bool charged, Ptr file)
    : allowance_(std::move(allowance)),
      backing_(std::move(backing)),
      encoded_(encoded),
      header_(header),
      identity_(stamp),
      storage_(storage),
      charged_bytes_(charged),
      file_backing_(std::move(file)) {
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::pooled(CompileAllowance allowance,
                                                         std::shared_ptr<const void> backing,
                                                         std::span<const std::uint8_t> encoded,
                                                         Ptr file) {
  if (!backing || !file || encoded.empty() || encoded.size() != file->size())
    throw std::invalid_argument("invalid pooled benchmark image custody");
  const auto header = file->header_;
  const auto stamp = file->identity_;
  return Ptr(new BenchmarkEncodedImage(std::move(allowance), std::move(backing), encoded, header,
                                       stamp, Storage::Pooled, true, std::move(file)));
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::header_only() const {
  return Ptr(new BenchmarkEncodedImage({}, {}, {}, header_, identity_, Storage::HeaderOnly, false));
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::file_input() const {
  // A charged mapping cannot outlive its byte allowance. Under record or pixel
  // pressure retain only its identity; prepare_pixel checks that identity when
  // it reopens the path, and rejects a replacement inode.
  if (storage_ == Storage::Mapped) {
    if (charged_bytes_)
      return header_only();
    return Ptr(new BenchmarkEncodedImage({}, backing_, encoded_, header_, identity_,
                                         Storage::Mapped, false));
  }
  return file_backing_ ? file_backing_->file_input() : header_only();
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::preload(CompileAllowance allowance,
                                                          Cancellation cancellation) const {
  auto storage = allowance.workspace();
  if (encoded_.empty() || storage.size() < encoded_.size())
    throw std::logic_error("benchmark preload requires admitted input storage");
  // Bounded copies fault the mapping here, on the persistent file service. The
  // mapping owns the already-opened inode through rename/unlink and repair.
  constexpr std::size_t chunk = 1U << 20;
  for (std::size_t offset = 0; offset < encoded_.size();) {
    throw_if_benchmark_cancelled(cancellation);
    const auto count = std::min(chunk, encoded_.size() - offset);
    std::memcpy(storage.data() + offset, encoded_.data() + offset, count);
    offset += count;
  }
  throw_if_benchmark_cancelled(cancellation);
  const auto bytes =
      std::span(reinterpret_cast<const std::uint8_t*>(storage.data()), encoded_.size());
  auto backing = std::make_shared<const CompileAllowance>(allowance);
  return pooled(std::move(allowance), std::move(backing), bytes, header_only());
}

BenchmarkEncodedImage::Opened::Opened(io::FileHandle file, std::uint64_t id, Identity stamp,
                                      CompileAllowance controls, Ptr admitted)
    : controls_(std::move(controls)),
      file_(std::move(file)),
      image_id_(id),
      identity_(stamp),
      admitted_(std::move(admitted)) {
}

BenchmarkEncodedImage::Opened::~Opened() = default;

std::unique_ptr<BenchmarkEncodedImage::Opened> BenchmarkEncodedImage::inspect(
    io::FileHandle file, std::uint64_t id, CompileAllowance allowance, Ptr admitted,
    std::uint64_t maximum_bytes) {
  struct stat status{};
  if (::fstat(file.get(), &status) != 0)
    throw io::errno_error("cannot inspect cached benchmark image");
  if (!S_ISREG(status.st_mode) || status.st_size <= 0)
    return {};
  const auto bytes = mmltk::common::math::checked_cast<std::size_t>(status.st_size,
                                                                    "cached image extent overflow");
  if (bytes > maximum_bytes)
    throw InvalidImageError("cached benchmark image has an invalid size");
  return std::unique_ptr<Opened>(
      new Opened(std::move(file), id, identity(status), std::move(allowance), std::move(admitted)));
}

std::unique_ptr<BenchmarkEncodedImage::Opened> BenchmarkEncodedImage::open_deferred(
    int directory, std::uint64_t id, Cancellation cancellation, CompileAllowance controls,
    Ptr admitted, std::uint64_t maximum_bytes) {
  throw_if_benchmark_cancelled(cancellation);
  std::array<char, 24> relative{};
  (void)format_cached_image_relative_path(id, relative);
  const int descriptor = ::openat(directory, relative.data(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP)
      return {};
    throw io::errno_error("cannot open cached benchmark image", relative.data());
  }
  return inspect(io::FileHandle(descriptor), id, std::move(controls), std::move(admitted),
                 maximum_bytes);
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::open(int directory, std::uint64_t id,
                                                       const CachedImageValidator& validator,
                                                       Cancellation cancellation,
                                                       CompileExecution* execution,
                                                       CompileAllowance allowance, Ptr admitted,
                                                       std::uint64_t maximum_bytes) {
  auto opened =
      open_deferred(directory, id, cancellation, allowance, std::move(admitted), maximum_bytes);
  return opened
             ? read_opened(*opened, validator, cancellation, execution, std::move(allowance), false)
             : Ptr{};
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::open(io::FileHandle file, std::uint64_t id,
                                                       const CachedImageValidator& validator,
                                                       Cancellation cancellation,
                                                       CompileExecution* execution,
                                                       CompileAllowance allowance, Ptr admitted,
                                                       std::uint64_t maximum_bytes) {
  auto opened = inspect(std::move(file), id, allowance, std::move(admitted), maximum_bytes);
  return opened
             ? read_opened(*opened, validator, cancellation, execution, std::move(allowance), false)
             : Ptr{};
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::Opened::try_read(CompileExecution* execution,
                                                                   Cancellation cancellation) {
  try {
    throw_if_benchmark_cancelled(cancellation);
    if (file_.get() < 0)
      throw std::logic_error("cached benchmark image was already consumed");
    CompileAllowance workspace, mapping;
    if (execution) {
      const std::uint64_t header_bytes =
          admitted_ && admitted_->identity_ == identity_ ? 0 : 64U << 10;
      const auto bytes = mmltk::common::math::checked_add(identity_[2], header_bytes,
                                                          "cached image workspace overflow");
      auto complete = execution->try_reserve({bytes, 0}, controls_);
      if (!complete) {
        if (!wait_)
          wait_ = execution->defer_resources({bytes, 0}, controls_);
        return {};
      }
      wait_.reset();
      workspace = std::move(*complete);
      mapping = workspace.split_storage(identity_[2]);
    }
    auto result =
        read_opened(*this, {}, cancellation, execution, std::move(mapping), execution != nullptr);
    // The decoder lives only inside read_opened's CPU callback. Neither its
    // scratch nor this file descriptor is retained by the completed mapping.
    file_ = {};
    workspace.retire_workspace();
    return result;
  } catch (...) {
    file_ = {};
    wait_.reset();
    throw;
  }
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::read_opened(
    const Opened& opened, const CachedImageValidator& validator, Cancellation cancellation,
    CompileExecution* execution, CompileAllowance allowance, bool charged) {
  const auto bytes = static_cast<std::size_t>(opened.identity_[2]);
  auto mapping = map_image(opened.file_.get(), bytes);
  const std::span<const std::uint8_t> encoded{static_cast<const std::uint8_t*>(mapping->address()),
                                              bytes};
  BenchmarkImageHeader header;
  if (opened.admitted_ && opened.admitted_->identity_ == opened.identity_)
    header = opened.admitted_->header_;
  else {
    try {
      const auto read = [&](std::size_t) {
        header = validator ? validator(opened.image_id_, encoded)
                           : BenchmarkImageDecoder{}.read_header(encoded);
      };
      if (execution)
        execution->run(CompileTaskKind::Header, {}, read, allowance);
      else
        read(0);
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception& error) {
      throw_if_benchmark_cancelled(cancellation);
      if (is_benchmark_capacity_failure(error))
        throw;
      throw InvalidImageError(error.what());
    }
  }
  throw_if_benchmark_cancelled(cancellation);
  return Ptr(new BenchmarkEncodedImage(std::move(allowance), mapping, encoded, header,
                                       opened.identity_, Storage::Mapped, charged));
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::publish(
    const std::filesystem::path& path, std::span<const std::uint8_t> encoded,
    Cancellation cancellation, detail::StorageReservationPool& destination,
    std::optional<BenchmarkImageHeader> header, CompileAllowance allowance, bool retain_mapping,
    int directory, std::string_view relative) {
  if (encoded.empty())
    throw std::runtime_error("cannot cache an empty benchmark image");
  const auto target = directory >= 0 ? std::filesystem::path(relative) : path;
  auto staging = detail::StagedArtifact::create(
      destination, target, encoded.size(), "cached image staging", ".tmp.XXXXXX", 0600, directory);
  staging.file().pwrite_all(encoded.data(), encoded.size(), 0);
  Ptr result;
  if (header) {
    struct stat status{};
    if (::fstat(staging.file().get(), &status) != 0)
      throw io::errno_error("cannot inspect published benchmark image");
    auto mapping = retain_mapping ? map_image(staging.file().get(), encoded.size()) : nullptr;
    const auto view =
        mapping ? std::span<const std::uint8_t>(
                      static_cast<const std::uint8_t*>(mapping->address()), encoded.size())
                : std::span<const std::uint8_t>{};
    result = Ptr(new BenchmarkEncodedImage(std::move(allowance), mapping, view, *header,
                                           identity(status),
                                           mapping ? Storage::Mapped : Storage::HeaderOnly, false));
  }
  staging.publish(target, cancellation, detail::StagedArtifact::Publication::Rename);
  return result;
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::publish(
    int directory, std::uint64_t id, std::span<const std::uint8_t> encoded,
    BenchmarkImageHeader header, Cancellation cancellation, detail::StorageReservationPool& storage,
    CompileExecution* execution, CompileAllowance input, bool retain_mapping) {
  // The descriptor grant protects publication only. The returned mapping owns
  // its inode without retaining the source arena that an exceptional pixel must drain.
  auto mapping = execution && retain_mapping
                     ? execution->try_reserve(CompileResources::handles(1), input)
                     : std::optional<CompileAllowance>{};
  std::array<char, 24> relative{};
  const auto length = format_cached_image_relative_path(id, relative);
  return publish({}, encoded, cancellation, storage, header, {},
                 retain_mapping && (!execution || mapping.has_value()), directory,
                 std::string_view(relative.data(), length));
}

BenchmarkEncodedImage::Ptr BenchmarkEncodedImage::publish(
    const std::filesystem::path& path, std::span<const std::uint8_t> encoded,
    Cancellation cancellation, detail::StorageReservationPool* storage,
    std::optional<BenchmarkImageHeader> header, CompileAllowance allowance, bool retain_mapping,
    int directory, std::string_view relative) {
  detail::StorageReservationPool destination(path, {}, storage);
  return BenchmarkEncodedImage::publish(path, encoded, cancellation, destination, header,
                                        std::move(allowance), retain_mapping, directory, relative);
}
}  // namespace mmltk::backend::data::benchmark_internal
