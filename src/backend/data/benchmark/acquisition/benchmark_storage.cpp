#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "detail/benchmark_storage.h"
#include "pch_linux.h"
#include "pch_std.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"

namespace mmltk::backend::data::benchmark_internal {
/// Reports errors inspecting retained download storage.
namespace common_io = mmltk::common::io;
/// Checks block-to-byte conversion for overflow.
namespace common_math = mmltk::common::math;

namespace {
/// Returns regular-file allocation in bytes from 512-byte blocks, rejecting invalid counts.
std::uint64_t allocated_bytes(const struct stat& status) {
  if (!S_ISREG(status.st_mode))
    throw std::runtime_error("benchmark staging allocation is not a regular file");
  return common_math::checked_multiply(
      common_math::checked_cast<std::uint64_t>(status.st_blocks, "benchmark allocation overflow"),
      512U, "benchmark allocation overflow");
}

/// Returns the larger allocation of complete and partial regular files, ignoring missing entries.
std::uint64_t download_allocation(const std::filesystem::path& destination) {
  std::uint64_t allocated = 0;
  for (const auto& path : {destination, std::filesystem::path(destination.string() + ".part")}) {
    struct stat status{};
    if (::lstat(path.c_str(), &status) != 0) {
      if (errno == ENOENT)
        continue;
      throw common_io::errno_error("cannot inspect retained download storage", path.string());
    }
    if (S_ISREG(status.st_mode))
      allocated = std::max(allocated, allocated_bytes(status));
  }
  return allocated;
}
}  // namespace

std::uint64_t additional_download_bytes(const std::filesystem::path& destination,
                                        std::uint64_t expected) {
  const auto allocated = download_allocation(destination);
  return expected > allocated ? expected - allocated : 0;
}

namespace {
/// Captures trace settings for storage observations or returns empty when disabled.
detail::StorageReservationPool::Observer observe_storage(const BenchmarkTraceSink& trace,
                                                         bool preflight) {
  if (preflight ? !trace.accepts("benchmark.storage.preflight")
                : !trace.accepts("benchmark.storage.capacity_failed") &&
                      !trace.accepts("benchmark.storage.reserved"))
    return {};
  return [trace, preflight](const detail::StorageReservationPool::Observation& value) {
    MMLTK_BENCHMARK_TRACE(trace,
                          preflight      ? "benchmark.storage.preflight"
                          : value.failed ? "benchmark.storage.capacity_failed"
                                         : "benchmark.storage.reserved",
                          {"target", value.description}, {"path", value.path.string()},
                          {"required_bytes", value.required}, {"reserved_bytes", value.outstanding},
                          {"available_bytes", value.available},
                          {"capacity_samples", value.capacity_samples}, {"retries", value.retries},
                          {"duration_ns", value.duration_ns}, {"failed", value.failed});
  };
}
}  // namespace

void require_storage(const std::filesystem::path& path, std::uint64_t required,
                     const char* description, const BenchmarkTraceSink& trace) {
  detail::StorageReservationPool::require_capacity(path, required, description,
                                                   observe_storage(trace, true));
}

detail::StorageReservationPool::Observer storage_observer(const BenchmarkTraceSink& trace) {
  return observe_storage(trace, false);
}

detail::StorageReservationPool::Reservation reserve_download(
    detail::StorageReservationPool& storage, const std::filesystem::path& path,
    std::uint64_t expected, std::string_view description) {
  return storage.reserve(expected, description, download_allocation(path));
}

void reconcile_download(detail::StorageReservationPool::Reservation& reservation,
                        const std::filesystem::path& path) {
  reservation.reconcile_allocated(download_allocation(path));
}
}  // namespace mmltk::backend::data::benchmark_internal
