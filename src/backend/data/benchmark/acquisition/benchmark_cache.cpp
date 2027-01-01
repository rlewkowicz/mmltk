#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "detail/benchmark_cache.h"
#include "pch_linux.h"
#include "pch_std.h"
#include "common/io/file_memory.h"

namespace mmltk::backend::data::benchmark_internal {
/// Coordinates lease admission with the compiler's physical limits.
using detail::CompileExecution;
/// Keeps granted descriptor capacity attached to its physical lock.
using mmltk::backend::data::detail::CompileAllowance;
/// Expresses capacity required by an artifact lock attempt.
using mmltk::backend::data::detail::CompileResources;
/// Names scheduler work categories available to cache operations.
using mmltk::backend::data::detail::CompileTaskKind;
/// Captures system error details for failed lock operations.
using mmltk::common::io::errno_error;
/// Supplies scoped descriptors and parent directory creation.
namespace common_io = mmltk::common::io;

namespace {
/// Returns an absolute normalized path, rejecting empty input and the filesystem root.
[[nodiscard]] std::filesystem::path require_cache_root(const std::filesystem::path& root) {
  if (root.empty()) {
    throw std::runtime_error("benchmark cache root must not be empty");
  }
  const std::filesystem::path normalized = std::filesystem::absolute(root).lexically_normal();
  if (normalized == normalized.root_path()) {
    throw std::runtime_error("benchmark cache root must not be the filesystem root");
  }
  return normalized;
}
}  // namespace

ArtifactLease::ArtifactLease(const int descriptor) noexcept : descriptor_(descriptor) {
}

BenchmarkCacheLayout BenchmarkCacheLayout::create(const std::filesystem::path& root_path) {
  BenchmarkCacheLayout layout;
  layout.root = require_cache_root(root_path);
  layout.downloads = layout.root / "downloads";
  layout.images = layout.root / "images";
  layout.indexes = layout.root / "indexes";
  layout.locks = layout.root / "locks";
  std::filesystem::create_directories(layout.downloads);
  std::filesystem::create_directories(layout.images);
  std::filesystem::create_directories(layout.indexes);
  std::filesystem::create_directories(layout.locks);
  return layout;
}

namespace {
/// Creates the named source directory after validating its single path component.
[[nodiscard]] std::filesystem::path ensured_source_subdirectory(const std::filesystem::path& base,
                                                                const std::string_view source) {
  if (!is_safe_cache_component(source)) {
    throw std::runtime_error("invalid benchmark source cache name");
  }
  const std::filesystem::path path = base / std::string(source);
  std::filesystem::create_directories(path);
  return path;
}
}  // namespace

std::filesystem::path BenchmarkCacheLayout::source_downloads(const std::string_view source) const {
  return ensured_source_subdirectory(downloads, source);
}

std::filesystem::path BenchmarkCacheLayout::source_images(const std::string_view source) const {
  return ensured_source_subdirectory(images, source);
}

std::filesystem::path BenchmarkCacheLayout::source_indexes(const std::string_view source) const {
  return ensured_source_subdirectory(indexes, source);
}

ArtifactLease::ArtifactLease(ArtifactLease&& other) noexcept
    : allowance_(std::move(other.allowance_)), descriptor_(std::move(other.descriptor_)) {
}

ArtifactLease& ArtifactLease::operator=(ArtifactLease&& other) noexcept {
  if (this != &other) {
    release();
    allowance_ = std::move(other.allowance_);
    descriptor_ = std::move(other.descriptor_);
  }
  return *this;
}

ArtifactLease::~ArtifactLease() {
  release();
}

namespace {
/// Rejects requests with no descriptor budget for the lock file.
void require_lease_descriptor(CompileResources demand) {
  if (!demand.descriptors)
    throw std::invalid_argument("benchmark lease requires a descriptor allowance");
}
/// Chooses immediate refusal or cancellable waiting under contention.
enum class LeaseWait {
  /// Closes the attempted descriptor immediately when another owner holds the lock.
  Once,
  /// Retains the descriptor between cancellable attempts spaced 100 milliseconds apart.
  UntilAcquired
};

/// Opens the lock without following a final symlink and acquires exclusive ownership or reports
/// contention.
[[nodiscard]] common_io::ScopedFd acquire_physical_lease(
    const std::filesystem::path& path,
    mmltk::common::concurrency::CancellationObservation cancellation, LeaseWait wait) {
  throw_if_benchmark_cancelled(cancellation);
  (void)common_io::ensure_parent_directory(path);
  common_io::ScopedFd descriptor(
      ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644));
  if (descriptor.get() < 0)
    throw errno_error("cannot open benchmark cache lock", path.string());
  while (::flock(descriptor.get(), LOCK_EX | LOCK_NB) != 0) {
    if (errno != EWOULDBLOCK && errno != EAGAIN)
      throw errno_error("cannot acquire benchmark cache lock", path.string());
    if (wait == LeaseWait::Once)
      return {};
    throw_if_benchmark_cancelled(cancellation);
    // flock has no readiness fd. Only ordinary blocking callers retain this fd.
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  throw_if_benchmark_cancelled(cancellation);
  return descriptor;
}
}  // namespace

ArtifactLease ArtifactLease::acquire(
    const std::filesystem::path& path,
    mmltk::common::concurrency::CancellationObservation cancellation) {
  return ArtifactLease(
      acquire_physical_lease(path, cancellation, LeaseWait::UntilAcquired).release());
}

std::shared_ptr<ArtifactLease> ArtifactLease::acquire_charged(
    const std::filesystem::path& path,
    mmltk::common::concurrency::CancellationObservation cancellation, CompileExecution* execution,
    CompileResources demand, const CompileAllowance& parent) {
  require_lease_descriptor(demand);
  for (;;) {
    auto allowance = execution ? execution->reserve(demand, parent) : CompileAllowance{};
    if (auto lease = acquire_admitted(path, cancellation, std::move(allowance)))
      return lease;
    throw_if_benchmark_cancelled(cancellation);
    // Contended flock owns no admitted descriptor while its controller waits.
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
}

std::shared_ptr<ArtifactLease> ArtifactLease::acquire_charged(
    const std::filesystem::path& path,
    mmltk::common::concurrency::CancellationObservation cancellation, CompileAllowance admitted) {
  return acquire_admitted(path, cancellation, std::move(admitted), true);
}

std::shared_ptr<ArtifactLease> ArtifactLease::try_acquire_charged(
    const std::filesystem::path& path,
    mmltk::common::concurrency::CancellationObservation cancellation, CompileAllowance admitted) {
  return acquire_admitted(path, cancellation, std::move(admitted));
}

std::shared_ptr<ArtifactLease> ArtifactLease::try_acquire_charged(
    const std::filesystem::path& path,
    mmltk::common::concurrency::CancellationObservation cancellation, CompileExecution* execution,
    CompileResources demand, const CompileAllowance& parent) {
  require_lease_descriptor(demand);
  throw_if_benchmark_cancelled(cancellation);
  CompileAllowance allowance;
  if (execution) {
    execution->require_feasible(demand);
    auto admitted = execution->try_reserve(demand, parent);
    if (!admitted)
      return {};
    allowance = std::move(*admitted);
  }
  return acquire_admitted(path, cancellation, std::move(allowance));
}

std::shared_ptr<ArtifactLease> ArtifactLease::acquire_admitted(
    const std::filesystem::path& path,
    mmltk::common::concurrency::CancellationObservation cancellation, CompileAllowance allowance,
    bool wait) {
  if (allowance && !allowance.descriptors())
    throw std::invalid_argument(wait ? "benchmark lease envelope has no descriptor"
                                     : "benchmark lease allowance has no descriptor");
  // Pregranted custody spans a blocking open. A contended probe only drops its
  // attempted grant, without retiring any shared pregranted envelope.
  ArtifactLease lease;
  if (wait)
    lease.allowance_ = std::move(allowance);
  lease.descriptor_ =
      acquire_physical_lease(path, cancellation, wait ? LeaseWait::UntilAcquired : LeaseWait::Once);
  if (lease.descriptor_.get() < 0)
    return {};
  if (!wait)
    lease.allowance_ = std::move(allowance);
  return std::make_shared<ArtifactLease>(std::move(lease));
}

void ArtifactLease::release() noexcept {
  if (descriptor_.get() >= 0) {
    (void)::flock(descriptor_.get(), LOCK_UN);
    descriptor_.reset();
  }
  allowance_.retire_descriptors();
  allowance_.retire_workspace();
  allowance_ = {};
}

void throw_if_benchmark_cancelled(
    mmltk::common::concurrency::CancellationObservation cancel_requested) {
  if (cancel_requested.requested()) {
    throw std::runtime_error("benchmark dataset compilation cancelled");
  }
}

bool is_benchmark_capacity_failure(const std::exception& error) noexcept {
  return dynamic_cast<const std::bad_alloc*>(&error) != nullptr ||
         dynamic_cast<const std::length_error*>(&error) != nullptr ||
         dynamic_cast<const std::overflow_error*>(&error) != nullptr;
}

bool is_benchmark_cache_failure(const std::exception& error) noexcept {
  return is_benchmark_capacity_failure(error) || dynamic_cast<const std::system_error*>(&error);
}

std::chrono::milliseconds benchmark_retry_delay(std::uint32_t attempt, std::uint32_t first_ms,
                                                std::uint32_t cap_ms) {
  if (!attempt)
    throw std::invalid_argument("benchmark retry attempts start at one");
  const auto delay = std::uint64_t{first_ms} << std::min(attempt - 1U, 4U);
  return std::chrono::milliseconds{std::min<std::uint64_t>(cap_ms, delay)};
}

std::uint64_t write_json_atomically(
    const std::filesystem::path& path, const nlohmann::json& value,
    const mmltk::common::concurrency::CancellationObservation cancellation,
    detail::StorageReservationPool* storage, int directory) {
  if (directory < 0)
    (void)common_io::ensure_parent_directory(path);
  const std::string serialized = value.dump(2);
  detail::StorageReservationPool destination(path, {}, storage);
  auto staging =
      detail::StagedArtifact::create(destination, path, serialized.size(),
                                     "benchmark metadata staging", ".next.XXXXXX", 0644, directory);
  staging.preallocate(serialized.size());
  staging.file().pwrite_all(serialized.data(), serialized.size(), 0U);
  staging.file().sync_data();
  staging.publish(path, cancellation, detail::StagedArtifact::Publication::RenameAndSync);
  return serialized.size();
}

nlohmann::json read_json_file(const std::filesystem::path& path, std::uint64_t* extent) {
  std::ifstream input(path, extent ? std::ios::in | std::ios::ate : std::ios::in);
  if (!input.is_open()) {
    throw std::system_error(errno ? errno : EIO, std::generic_category(),
                            "cannot open benchmark cache metadata: " + path.string());
  }
  if (extent) {
    const auto end = input.tellg();
    if (end < 0)
      throw std::system_error(errno ? errno : EIO, std::generic_category(),
                              "cannot inspect opened benchmark cache metadata: " + path.string());
    *extent = static_cast<std::uint64_t>(end);
    input.seekg(0);
    if (!input)
      throw std::system_error(errno ? errno : EIO, std::generic_category(),
                              "cannot rewind benchmark cache metadata: " + path.string());
  }
  try {
    auto result = nlohmann::json::parse(input);
    if (input.bad())
      throw std::system_error(EIO, std::generic_category(),
                              "cannot read benchmark cache metadata: " + path.string());
    return result;
  } catch (const nlohmann::json::exception& error) {
    if (input.bad())
      throw std::system_error(EIO, std::generic_category(),
                              "cannot read benchmark cache metadata: " + path.string());
    throw std::runtime_error("invalid benchmark cache metadata " + path.string() + ": " +
                             error.what());
  }
}

bool is_safe_cache_component(const std::string_view value) noexcept {
  if (value.empty() || value == "." || value == "..") {
    return false;
  }
  for (const char character : value) {
    const bool valid = (character >= 'a' && character <= 'z') ||
                       (character >= 'A' && character <= 'Z') ||
                       (character >= '0' && character <= '9') || character == '-' ||
                       character == '_' || character == '.';
    if (!valid) {
      return false;
    }
  }
  return true;
}

void remove_cache_path(const std::filesystem::path& path) {
  std::error_code error;
  (void)std::filesystem::remove(path, error);
  if (error) {
    throw std::filesystem::filesystem_error("cannot invalidate cached benchmark image", path,
                                            error);
  }
}
}  // namespace mmltk::backend::data::benchmark_internal
