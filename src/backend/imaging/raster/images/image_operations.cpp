#include <cmath>
#include <limits>
#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include "image_operations_cuda.h"
#include "image_operations.h"
#include "detail/raster_cuda_abi.h"

namespace mmltk::backend::imaging::raster {
std::int32_t scale_bgr_to_rgba(const std::uint8_t* input, std::size_t input_pitch, int width,
                               int height, std::uint8_t* output, std::size_t output_pitch,
                               int target_width, int target_height, std::uintptr_t stream,
                               frameworks::gpu::ImagePlaneDescriptor descriptor, bool bilinear) {
  if (!stream || !input || !output || input == output || width <= 0 || height <= 0 ||
      target_width <= 0 || target_height <= 0 || input_pitch > SIZE_MAX / height ||
      output_pitch > SIZE_MAX / target_height)
    return cudaErrorInvalidValue;
  descriptor.width = width;
  descriptor.height = height;
  descriptor.pitch_bytes = input_pitch;
  if (!descriptor.valid() || descriptor.kind != frameworks::gpu::ImagePlaneKind::Clean)
    return cudaErrorInvalidValue;
  const auto span =
      (height - 1) * input_pitch + descriptor.row_bytes() + 2 * descriptor.plane_bytes;
  const auto src = reinterpret_cast<std::uintptr_t>(input),
             dst = reinterpret_cast<std::uintptr_t>(output);
  if (src > UINTPTR_MAX - span || dst > UINTPTR_MAX - output_pitch * target_height ||
      (src < dst + output_pitch * target_height && dst < src + span))
    return cudaErrorInvalidValue;
  return detail::launch_scale_rgba({{input, input_pitch, width, height},
                                    {output, output_pitch, target_width, target_height},
                                    reinterpret_cast<cudaStream_t>(stream),
                                    bilinear,
                                    descriptor});
}

std::int32_t compose_bgr(const BgrComposition& request, std::uintptr_t stream) {
  auto work = request;
  auto& input = work.input;
  input.width = work.width;
  input.height = work.height;
  input.pitch_bytes = work.clean_pitch;
  if (!input.valid() || input.kind != frameworks::gpu::ImagePlaneKind::Clean ||
      input.format == frameworks::gpu::ImageFormat::Rgba8)
    return cudaErrorInvalidValue;
  if (!work.width || !work.height || !stream || !work.clean || !work.destination ||
      work.width > UINT32_MAX / 4U || work.height > INT32_MAX ||
      (!work.semantic && work.semantic_pitch))
    return cudaErrorInvalidValue;
  const bool edit = work.clean == work.destination;
  if (edit && (work.pitch != work.clean_pitch || input.planar()))
    return cudaErrorInvalidValue;
  if (edit)
    work.output = input.format;
  /// Select supported packed formats for pointwise source composition.
  using Format = frameworks::gpu::ImageFormat;
  if (work.output != Format::Rgba8 && work.output != Format::Rgb8 && work.output != Format::Bgr8)
    return cudaErrorInvalidValue;
  const auto end = [&](const std::uint8_t* p, std::size_t pitch,
                       unsigned channels) -> std::uintptr_t {
    const auto row = std::size_t{work.width} * channels;
    if (pitch < row || pitch > SIZE_MAX / work.height)
      return 0;
    const auto size = (work.height - 1) * pitch + row;
    const auto base = reinterpret_cast<std::uintptr_t>(p);
    return base > UINTPTR_MAX - size ? 0 : base + size;
  };
  const auto first = end(work.clean, work.clean_pitch, input.pixel_stride());
  if (!first || input.plane_bytes > (UINTPTR_MAX - first) / 2)
    return cudaErrorInvalidValue;
  const auto src = first + 2 * input.plane_bytes,
             overlay = work.semantic ? end(work.semantic, work.semantic_pitch, 4) : 0,
             dst = end(work.destination, work.pitch, work.output == Format::Rgba8 ? 4 : 3);
  const auto overlaps = [&](const std::uint8_t* pixels, std::uintptr_t limit) {
    return reinterpret_cast<std::uintptr_t>(pixels) < dst &&
           reinterpret_cast<std::uintptr_t>(work.destination) < limit;
  };
  if (!src || !dst || (!edit && overlaps(work.clean, src)) ||
      (work.semantic && (!overlay || overlaps(work.semantic, overlay))))
    return cudaErrorInvalidValue;
  return detail::compose_bgr(work, reinterpret_cast<cudaStream_t>(stream));
}

std::int32_t sample_texture_packed(std::uint64_t texture, TextureSampling sampling,
                                   std::uint8_t* output, std::size_t pitch, unsigned width,
                                   unsigned height, std::uintptr_t stream) {
  if ((sampling.order != frameworks::gpu::SourceChannels::Bgr &&
       sampling.order != frameworks::gpu::SourceChannels::Rgb) ||
      !texture || !output || !stream || !sampling.region_width || !sampling.region_height ||
      sampling.region_width > 32768 || sampling.region_height > 32768 || !width || !height ||
      width > 32768 || height > 32768 || pitch < 3UL * width || pitch > SIZE_MAX / height)
    return cudaErrorInvalidValue;
  return detail::sample_texture_packed(texture, sampling, output, pitch, width, height,
                                       reinterpret_cast<cudaStream_t>(stream));
}

const char* validate_bgr_split_to_planar_float_args(const std::size_t src_pitch_bytes,
                                                    const std::uint32_t src_width,
                                                    const std::uint32_t src_height,
                                                    const std::uint32_t dst_width,
                                                    const std::uint32_t dst_height,
                                                    const std::uintptr_t stream) {
  return detail::validate_bgr_split_to_planar_float_args(src_pitch_bytes, src_width, src_height,
                                                         dst_width, dst_height,
                                                         reinterpret_cast<cudaStream_t>(stream));
}

std::int32_t launch_bgr_split_to_planar_float(
    const std::uint8_t* src, const std::size_t src_pitch_bytes, const std::uint32_t src_width,
    const std::uint32_t src_height, float* dst, const std::uint32_t dst_width,
    const std::uint32_t dst_height, const std::uintptr_t stream) {
  return static_cast<std::int32_t>(detail::launch_bgr_to_planar(
      src, src_pitch_bytes, src_width, src_height, dst, dst_width, dst_height,
      PlanarRgbType::Float32, nullptr, reinterpret_cast<cudaStream_t>(stream)));
}

bool valid_planar_crops(const PlanarTransform& plan, std::span<const PlanarCrop> regions) noexcept {
  /// Identify permitted channel orders during crop-plan validation.
  using Order = frameworks::gpu::SourceChannels;
  if ((plan.order != Order::Rgb && plan.order != Order::Bgr) || regions.empty() ||
      regions.size() != plan.count || regions.size() > 65535U ||
      (plan.type != PlanarRgbType::Float16 && plan.type != PlanarRgbType::Float32) ||
      !plan.target || std::uint64_t{plan.target} * plan.target > UINT32_MAX || !plan.height ||
      !plan.width || plan.pitch < std::size_t{plan.width} * 3 ||
      plan.pitch > SIZE_MAX / plan.height)
    return false;
  for (unsigned i = 0; i < 3; ++i)
    if (!std::isfinite(plan.mean[i]) || !std::isfinite(plan.stddev[i]) || plan.stddev[i] <= 0)
      return false;
  const auto bytes = plan.type == PlanarRgbType::Float16 ? 2U : 4U;
  const auto span = std::size_t{plan.target} * plan.target * bytes * 3;
  for (auto i = regions.begin(); i != regions.end(); ++i) {
    const auto address = reinterpret_cast<std::uintptr_t>(i->output);
    if (!address || address % bytes || i->bytes < span || address > UINTPTR_MAX - span ||
        !i->width || !i->height || std::uint64_t{i->x} + i->width > plan.width ||
        std::uint64_t{i->y} + i->height > plan.height)
      return false;
    for (auto j = regions.begin(); j != i; ++j) {
      const auto previous = reinterpret_cast<std::uintptr_t>(j->output);
      if (address < previous + span && previous < address + span)
        return false;
    }
  }
  return true;
}

std::int32_t launch_bgr_to_normalized_planar_rgb(
    const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width,
    std::uint32_t src_height, void* dst, std::uint32_t dst_width, std::uint32_t dst_height,
    PlanarRgbType type, PlanarRgbNormalization normalization, std::uintptr_t stream,
    frameworks::gpu::SourceChannels order) {
  return static_cast<std::int32_t>(detail::launch_bgr_to_planar(
      src, src_pitch_bytes, src_width, src_height, dst, dst_width, dst_height, type, &normalization,
      reinterpret_cast<cudaStream_t>(stream), order));
}

std::int32_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer,
                                                       const std::size_t pitch_bytes,
                                                       const std::uint32_t width,
                                                       const std::uint32_t height,
                                                       const std::uintptr_t stream) {
  return static_cast<std::int32_t>(detail::launch_bgr_vertical_flip_in_place_pitched(
      buffer, pitch_bytes, width, height, reinterpret_cast<cudaStream_t>(stream)));
}
}  // namespace mmltk::backend::imaging::raster
