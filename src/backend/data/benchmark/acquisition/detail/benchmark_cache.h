#pragma once  // backend.data private implementation boundary
#include "backend/data/storage/storage_reservation.h"
#include "common/io/scoped_fd.h"
#include "backend/data/compiler/execution/detail/compile_resources.h"
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <nlohmann/json.hpp>
#include "common/types/cancellation_observation.h"

/// Provides compiler resource management used by artifact cache owners.
namespace mmltk::backend::data::detail {
class CompileExecution;
}

namespace mmltk::backend::data::benchmark_internal {
/// Retains lock capacity across shared lease ownership.
using mmltk::backend::data::detail::CompileAllowance;
/// Specifies descriptor and workspace demand for cache admission.
using mmltk::backend::data::detail::CompileResources;
/// Identifies version two of persisted benchmark cache metadata.
inline constexpr std::uint32_t kBenchmarkCacheSchemaVersion = 2U;

/// Separates downloaded inputs, decoded assets, indexes and advisory locks.
struct BenchmarkCacheLayout {
  /// Stores the absolute normalized cache location.
  std::filesystem::path root;
  /// Contains downloaded artifacts grouped by source.
  std::filesystem::path downloads;
  /// Contains cached image files grouped by source.
  std::filesystem::path images;
  /// Contains reusable source metadata and lookup tables.
  std::filesystem::path indexes;
  /// Contains advisory lock files coordinating artifact updates.
  std::filesystem::path locks;
  /// Creates all cache directories and rejects empty paths and the filesystem root.
  [[nodiscard]] static BenchmarkCacheLayout create(const std::filesystem::path& root);
  /// Ensures download storage for one safe source component.
  [[nodiscard]] std::filesystem::path source_downloads(std::string_view source) const;
  /// Ensures image storage for one safe source component.
  [[nodiscard]] std::filesystem::path source_images(std::string_view source) const;
  /// Ensures index storage for one safe source component.
  [[nodiscard]] std::filesystem::path source_indexes(std::string_view source) const;
};

/// Admits lock attempts alongside concurrent compile work.
using detail::CompileExecution;

/// Holds an exclusive artifact lock with its optional resource reservation.
class ArtifactLease {
public:
  /// Creates an empty owner without acquiring a lock.
  ArtifactLease() = default;
  /// Prevents duplicating responsibility for descriptor release.
  ArtifactLease(const ArtifactLease&) = delete;
  /// Disallows copying another lease's lock and resource accounting.
  ArtifactLease& operator=(const ArtifactLease&) = delete;
  /// Transfers the descriptor and allowance together.
  ArtifactLease(ArtifactLease&& other) noexcept;
  /// Releases the existing lock before taking the incoming lease.
  ArtifactLease& operator=(ArtifactLease&& other) noexcept;
  /// Unlocks and closes the descriptor before retiring its reservation.
  ~ArtifactLease();
  /// Waits for exclusive file ownership with cancellation checks.
  [[nodiscard]] static ArtifactLease acquire(
      const std::filesystem::path& lock_path,
      mmltk::common::concurrency::CancellationObservation cancellation);
  /// Reserves at least one descriptor and releases attempted capacity between contended retries.
  [[nodiscard]] static std::shared_ptr<ArtifactLease> acquire_charged(
      const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
      CompileExecution*, CompileResources = CompileResources::handles(1),
      const CompileAllowance& parent = {});
  /// Waits using an already admitted envelope that includes the lock descriptor.
  [[nodiscard]] static std::shared_ptr<ArtifactLease> acquire_charged(
      const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
      CompileAllowance admitted);
  /// Tries a pregranted lock once and returns empty on contention without retiring a shared
  /// envelope.
  [[nodiscard]] static std::shared_ptr<ArtifactLease> try_acquire_charged(
      const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
      CompileAllowance admitted);
  /// Returns empty on resource or lock contention but throws for infeasible descriptor demand or
  /// cancellation.
  [[nodiscard]] static std::shared_ptr<ArtifactLease> try_acquire_charged(
      const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
      CompileExecution*, CompileResources = CompileResources::handles(1),
      const CompileAllowance& parent = {});

  /// Borrows the grant held until this lease releases its descriptor.
  [[nodiscard]] const CompileAllowance& allowance() const noexcept { return allowance_; }

private:
  /// Checks pregranted descriptor capacity and conditionally waits for the physical lock.
  [[nodiscard]] static std::shared_ptr<ArtifactLease> acquire_admitted(
      const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
      CompileAllowance, bool wait = false);
  /// Adopts an already locked descriptor.
  explicit ArtifactLease(int descriptor) noexcept;
  /// Unlocks, closes and retires descriptor and workspace credits without throwing.
  void release() noexcept;
  /// Retains resource accounting for the physical lock lifetime.
  CompileAllowance allowance_;
  /// Owns the file descriptor carrying the advisory lock.
  mmltk::common::io::ScopedFd descriptor_;
};

/// Throws a compilation cancellation error on a requested stop.
void throw_if_benchmark_cancelled(mmltk::common::concurrency::CancellationObservation cancellation);
/// Identifies allocation, length and overflow failures that must escape cache fallback and transfer
/// retry.
[[nodiscard]] bool is_benchmark_capacity_failure(const std::exception& error) noexcept;
/// Recognizes capacity and system failures requiring propagation during cache access.
[[nodiscard]] bool is_benchmark_cache_failure(const std::exception& error) noexcept;
/// Returns the capped delay in milliseconds after at most four doublings and rejects attempt zero.
[[nodiscard]] std::chrono::milliseconds benchmark_retry_delay(std::uint32_t attempt,
                                                              std::uint32_t first_ms = 250,
                                                              std::uint32_t cap_ms = 4000);
/// Stages and syncs serialized JSON, publishes by cancellable rename and returns the byte count.
std::uint64_t write_json_atomically(
    const std::filesystem::path& path, const nlohmann::json& value,
    mmltk::common::concurrency::CancellationObservation cancellation,
    detail::StorageReservationPool* storage = nullptr, int directory = -1);
/// Parses metadata, optionally reporting file bytes and distinguishing I/O errors from malformed
/// JSON.
[[nodiscard]] nlohmann::json read_json_file(const std::filesystem::path& path,
                                            std::uint64_t* extent = nullptr);
/// Accepts nonempty ASCII letters, digits, hyphens, underscores and dots except the two special
/// directory names.
[[nodiscard]] bool is_safe_cache_component(std::string_view value) noexcept;
/// Removes one cached entry, tolerating absence and propagating filesystem errors.
void remove_cache_path(const std::filesystem::path& path);
}  // namespace mmltk::backend::data::benchmark_internal
