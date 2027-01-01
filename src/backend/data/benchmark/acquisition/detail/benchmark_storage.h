#pragma once
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace mmltk::backend::data::benchmark_internal {
/// Returns expected bytes exceeding the larger retained download allocation, floored at zero.
[[nodiscard]] std::uint64_t additional_download_bytes(const std::filesystem::path&,
                                                      std::uint64_t expected);
/// Checks required free bytes before acquisition and reports enabled preflight evidence.
void require_storage(const std::filesystem::path&, std::uint64_t, const char*,
                     const BenchmarkTraceSink&);
/// Returns a trace callback for reservations and capacity failures or empty when disabled.
[[nodiscard]] detail::StorageReservationPool::Observer storage_observer(const BenchmarkTraceSink&);
/// Reserves expected storage while crediting physical allocation already present.
[[nodiscard]] detail::StorageReservationPool::Reservation reserve_download(
    detail::StorageReservationPool&, const std::filesystem::path&, std::uint64_t, std::string_view);
/// Updates a live reservation against current complete and partial file allocation.
void reconcile_download(detail::StorageReservationPool::Reservation&, const std::filesystem::path&);
/// Budgets 24 GiB for archive scratch storage.
inline constexpr std::uint64_t kArchiveScratchBytes = 24ULL * 1024U * 1024U * 1024U;
/// Estimates 256 KiB of storage per JPEG.
inline constexpr std::uint64_t kEstimatedJpegBytes = std::uint64_t{256U} * 1024U;
}  // namespace mmltk::backend::data::benchmark_internal
