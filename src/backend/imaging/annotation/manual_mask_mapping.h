#pragma once
#include <cstddef>
#include <cstdint>
#include "detail/manual_mask_mapping_abi.h"

namespace mmltk::backend::imaging::annotation {
/// Reuse the persisted crop and view transform across host and CUDA boundaries.
using ManualMaskMapping = detail::ManualMaskMappingAbi;
/// Integer representation of the CUDA launch result, zero on success.
using AnnotationLaunchStatus = std::int32_t;
/// Queue projected foreground writes on a non-null stream. Keep pitched RGBA storage and ordered
/// device run pairs alive until completion.
[[nodiscard]] AnnotationLaunchStatus draw_deferred_manual_mask_runs_rgba_pitched(
    const ManualMaskMapping& mapping, std::uint8_t* overlay_region, std::size_t pitch_bytes,
    int width, int height, const std::uint32_t* run_pairs, std::uint32_t run_count,
    std::uint32_t region_capture_x, std::uint32_t region_capture_y, std::uint8_t red,
    std::uint8_t green, std::uint8_t blue, std::uint8_t alpha, std::uintptr_t stream) noexcept;
}  // namespace mmltk::backend::imaging::annotation
