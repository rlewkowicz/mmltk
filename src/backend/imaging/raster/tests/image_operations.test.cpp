#include "common/system/execution_policy.h"
#include "backend/data/sample_geometry.h"
#include <sys/syscall.h>
#include <unistd.h>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cmath>
#include <array>
#include <limits>
#include <cstdint>
#include <vector>
#include <cuda_fp16.h>
#include "test_support/gpu/cuda_test_utils.hpp"
#include <cstddef>
#include "backend/imaging/raster/image_operations.h"
#include "backend/imaging/raster/skeleton_projection.h"
#include "backend/imaging/raster/training_sample_image.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "backend/imaging/raster/chw_image.h"
import mmltk.backend.imaging.raster;
namespace raster = mmltk::backend::imaging::raster;

namespace {
using mmltk::backend::imaging::raster::launch_bgr_split_to_planar_float;
using mmltk::backend::imaging::raster::launch_bgr_vertical_flip_in_place_pitched;

bool nearly_equal(float a, float b, float epsilon = 1.0e-6f) {
  return std::fabs(a - b) <= epsilon;
}

template <class Check = std::nullptr_t>
mmltk::testsupport::ScopedTestStream admitted_raster_stream(const char* reason = "CUDA unavailable",
                                                            Check check = nullptr) {
  MMLTK_SKIP_IF_NO_CUDA(reason);
  return mmltk::testsupport::ScopedTestStream{0, check};
}

struct PitchedDeviceImage {
  std::uint8_t* device = nullptr;
  std::size_t pitch_bytes = 0;
};

// Allocates a pitched BGR image on the device and uploads `host` (width * 3 bytes per row) into it.
PitchedDeviceImage upload_pitched_bgr(const std::vector<std::uint8_t>& host,
                                      const std::uint32_t width, const std::uint32_t height,
                                      const cudaStream_t stream) {
  PitchedDeviceImage image;
  CUDA_ASSERT_OK(cudaMallocPitch(reinterpret_cast<void**>(&image.device), &image.pitch_bytes,
                                 static_cast<std::size_t>(width) * 3U, height));
  CUDA_ASSERT_OK(cudaMemcpy2DAsync(
      image.device, image.pitch_bytes, host.data(), static_cast<std::size_t>(width) * 3U,
      static_cast<std::size_t>(width) * 3U, height, cudaMemcpyHostToDevice, stream));
  return image;
}

void test_vertical_flip_in_place_reverses_rows() {
  constexpr std::uint32_t width = 2;
  constexpr std::uint32_t height = 3;
  const std::vector<std::uint8_t> input = {
    1, 2, 3, 4, 5, 6, 11, 12, 13, 14, 15, 16, 21, 22, 23, 24, 25, 26,
  };
  const std::vector<std::uint8_t> expected = {
    21, 22, 23, 24, 25, 26, 11, 12, 13, 14, 15, 16, 1, 2, 3, 4, 5, 6,
  };
  mmltk::testsupport::ScopedTestStream stream{0, mmltk::testsupport::cuda_require};
  const PitchedDeviceImage image = upload_pitched_bgr(input, width, height, stream.get());
  CUDA_ASSERT_OK(static_cast<cudaError_t>(
      launch_bgr_vertical_flip_in_place_pitched(image.device, image.pitch_bytes, width, height,
                                                reinterpret_cast<std::uintptr_t>(stream.get()))));
  CUDA_ASSERT_OK(cudaStreamSynchronize(stream.get()));
  std::vector<std::uint8_t> output(expected.size(), 0U);
  CUDA_ASSERT_OK(cudaMemcpy2D(output.data(), static_cast<std::size_t>(width) * 3U, image.device,
                              image.pitch_bytes, static_cast<std::size_t>(width) * 3U, height,
                              cudaMemcpyDeviceToHost));
  CHECK(output == expected);
  CUDA_ASSERT_OK(cudaFree(image.device));
  CUDA_ASSERT_OK(stream.close());
}

void test_split_to_planar_preserves_pixels_and_orientation() {
  constexpr std::uint32_t width = 1;
  constexpr std::uint32_t height = 2;
  const std::vector<std::uint8_t> input = {
    10, 20, 30, 200, 150, 100,
  };
  mmltk::testsupport::ScopedTestStream stream{0, mmltk::testsupport::cuda_require};
  const PitchedDeviceImage source = upload_pitched_bgr(input, width, height, stream.get());
  float* dst_device = nullptr;
  CUDA_ASSERT_OK(cudaMalloc(reinterpret_cast<void**>(&dst_device),
                            static_cast<std::size_t>(3U * width * height) * sizeof(float)));
  CUDA_ASSERT_OK(static_cast<cudaError_t>(launch_bgr_split_to_planar_float(
      source.device, source.pitch_bytes, width, height, dst_device, width, height,
      reinterpret_cast<std::uintptr_t>(stream.get()))));
  CUDA_ASSERT_OK(cudaStreamSynchronize(stream.get()));
  std::vector<float> output(static_cast<std::size_t>(3U) * width * height, 0.0f);
  CUDA_ASSERT_OK(
      cudaMemcpy(output.data(), dst_device, output.size() * sizeof(float), cudaMemcpyDeviceToHost));
  constexpr float kInv255 = 1.0f / 255.0f;
  CHECK(nearly_equal(output[0], 30.0f * kInv255));
  CHECK(nearly_equal(output[1], 100.0f * kInv255));
  CHECK(nearly_equal(output[2], 20.0f * kInv255));
  CHECK(nearly_equal(output[3], 150.0f * kInv255));
  CHECK(nearly_equal(output[4], 10.0f * kInv255));
  CHECK(nearly_equal(output[5], 200.0f * kInv255));
  constexpr float mean[]{0.1F, 0.2F, 0.3F};
  constexpr float stddev[]{0.4F, 0.5F, 0.6F};
  for (const auto type : {raster::PlanarRgbType::Float32, raster::PlanarRgbType::Float16}) {
    const auto normalized = [&](std::size_t pitch, raster::PlanarRgbNormalization parameters) {
      return raster::launch_bgr_to_normalized_planar_rgb(
          source.device, pitch, width, height, dst_device, width, height, type, parameters,
          reinterpret_cast<std::uintptr_t>(stream.get()));
    };
    CHECK(normalized(2, {mean, stddev}) == cudaErrorInvalidValue);
    constexpr float zero_std[]{1.F, 0.F, 1.F};
    CHECK(normalized(source.pitch_bytes, {mean, zero_std}) == cudaErrorInvalidValue);
    CUDA_ASSERT_OK(static_cast<cudaError_t>(normalized(source.pitch_bytes, {mean, stddev})));
    CUDA_ASSERT_OK(cudaStreamSynchronize(stream.get()));
    std::array<float, 6> values;
    if (type == raster::PlanarRgbType::Float16) {
      std::array<__half, 6> half;
      CUDA_ASSERT_OK(cudaMemcpy(half.data(), dst_device, sizeof(half), cudaMemcpyDeviceToHost));
      for (unsigned i = 0; i < values.size(); ++i)
        values[i] = __half2float(half[i]);
    } else {
      CUDA_ASSERT_OK(cudaMemcpy(values.data(), dst_device, sizeof(values), cudaMemcpyDeviceToHost));
    }
    for (unsigned i = 0; i < values.size(); ++i) {
      const auto channel = i / (width * height);
      const float expected = (output[i] - mean[channel]) / stddev[channel];
      CHECK(nearly_equal(values[i], type == raster::PlanarRgbType::Float16
                                        ? __half2float(__float2half_rn(expected))
                                        : expected));
    }
    using Order = mmltk::frameworks::gpu::SourceChannels;
    CHECK(raster::launch_bgr_to_normalized_planar_rgb(
              source.device, source.pitch_bytes, width, height, dst_device, width, height, type,
              {mean, stddev}, reinterpret_cast<std::uintptr_t>(stream.get()),
              Order::Yuv) == cudaErrorInvalidValue);
    CUDA_ASSERT_OK(static_cast<cudaError_t>(raster::launch_bgr_to_normalized_planar_rgb(
        source.device, source.pitch_bytes, width, height, dst_device, width, height, type,
        {mean, stddev}, reinterpret_cast<std::uintptr_t>(stream.get()), Order::Rgb)));
    CUDA_ASSERT_OK(cudaStreamSynchronize(stream.get()));
    if (type == raster::PlanarRgbType::Float32) {
      CUDA_ASSERT_OK(cudaMemcpy(values.data(), dst_device, sizeof(values), cudaMemcpyDeviceToHost));
      CHECK(nearly_equal(values.front(), (10.F * kInv255 - mean[0]) / stddev[0]));
      CHECK(nearly_equal(values.back(), (100.F * kInv255 - mean[2]) / stddev[2]));
    }
  }
  CUDA_ASSERT_OK(cudaFree(dst_device));
  CUDA_ASSERT_OK(cudaFree(source.device));
  CUDA_ASSERT_OK(stream.close());
}
}  // namespace

TEST_CASE("CUDA image utilities preserve orientation and planar layout", "[backend][ml][cuda]") {
  namespace launch = mmltk::frameworks::gpu::launch;
  static_assert(launch::linear_blocks_for(-1, 256U) == 0);
  static_assert(launch::linear_blocks_for(0U) == 0);
  static_assert(launch::linear_blocks_for(17U, 0) == 17);
  static_assert(launch::linear_blocks_for(257U) == 2);
  static_assert(launch::linear_blocks_for(32U, 8U) == 4);
  static_assert(launch::ceil_div(UINT64_MAX, 2) == (std::uint64_t{1} << 63));
  static_assert(launch::linear_item_count(3, 0U, 9) == 0);
  static_assert(launch::linear_item_count(3, 5U, 9) == 135);
  static_assert(launch::linear_item_count(INT64_MAX, 2U) == 0);
  static_assert(launch::linear_blocks_for(std::uint64_t{INT32_MAX} * 256U) == INT32_MAX);
  static_assert(launch::linear_blocks_for(std::uint64_t{INT32_MAX} * 256U + 1U) == 0);
  static_assert(launch::linear_blocks_for<unsigned>(std::uint64_t{UINT32_MAX} * 256U) ==
                UINT32_MAX);
  static_assert(launch::linear_blocks_for<unsigned>(std::uint64_t{UINT32_MAX} * 256U + 1U) == 0);
  const auto grid = launch::make_2d_grid(UINT32_MAX, 17, dim3{32, 8}, 7);
  CHECK(grid.x == 134217728U);
  CHECK(grid.y == 3U);
  CHECK(grid.z == 7U);
  const auto invalid = launch::make_2d_grid(UINT64_MAX, -1, dim3{16, 16}, -1);
  CHECK(invalid.x == 0U);
  CHECK(invalid.y == 0U);
  CHECK(invalid.z == 0U);
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  test_vertical_flip_in_place_reverses_rows();
  test_split_to_planar_preserves_pixels_and_orientation();
}

TEST_CASE(
    "Padded capture views retain coordinates and planar spacing through three overlapping crops",
    "[dma_edits]") {
  namespace gpu = mmltk::frameworks::gpu;
  constexpr unsigned width = 1920, height = 1080, pitch = 5888, plane = 2048 * height;
  for (auto layout :
       {gpu::SourceLayout::Packed, gpu::SourceLayout::Planar, gpu::SourceLayout::Nv12}) {
    const bool planar = layout == gpu::SourceLayout::Planar,
               yuv = layout == gpu::SourceLayout::Nv12;
    const auto stride = layout == gpu::SourceLayout::Packed ? pitch : 2048U;
    const auto bytes = planar ? 3 * plane : yuv ? 3 * plane / 2 : pitch * height;
    const gpu::SourceImageView full{
      {layout,
       yuv      ? gpu::SourceChannels::Yuv
       : planar ? gpu::SourceChannels::Rgb
                : gpu::SourceChannels::Bgr,
       gpu::SourceElement::U8, width, height, stride, yuv || planar ? plane : 0U},
      0,
      bytes};
    REQUIRE(full.fits(gpu::kDmaSlotBytes));
    for (unsigned x : {320U, 400U, 480U}) {
      const auto crop = full.crop({x, 200, 432, 432}, bytes);
      REQUIRE(crop);
      const auto nested = crop->crop({16, 24, 320, 320}, bytes);
      REQUIRE(nested);
      CHECK(nested->shape.origin_x == x + 16);
      CHECK(nested->shape.origin_y == 224);
      CHECK(nested->offset == 224 * stride + (x + 16) * (planar || yuv ? 1 : 3));
      CHECK(nested->shape.row_bytes == stride);
      CHECK(nested->shape.plane_bytes == (yuv ? plane - 112 * stride : full.shape.plane_bytes));
      CHECK_FALSE(crop->crop({400, 0, 34, 4}, bytes));
    }
    auto invalid = full;
    invalid.shape.row_bytes = width - 1;
    CHECK_FALSE(invalid.fits(bytes));
    if (yuv)
      CHECK_FALSE(full.crop({1, 0, 432, 432}, bytes));
  }
}

TEST_CASE("Fused pointwise overlays preserve BGR channel order and exact output alpha",
          "[dma_edits][cuda]") {
  auto owner = admitted_raster_stream();
  const auto stream = reinterpret_cast<std::uintptr_t>(owner.get());
  auto clean = mmltk::testsupport::allocate_cuda_test_object<std::array<std::uint8_t, 16>>();
  auto layer = mmltk::testsupport::allocate_cuda_test_object<std::array<std::uint8_t, 16>>();
  auto output = mmltk::testsupport::allocate_cuda_test_object<std::array<std::uint8_t, 16>>();
  const std::array<std::uint8_t, 16> before{10, 20, 30, 10, 20, 30, 91, 92,
                                            10, 20, 30, 10, 20, 30, 93, 94};
  const std::array<std::uint8_t, 16> semantic{255, 0,  0,  0,   250, 150, 50, 255,
                                              90,  80, 70, 128, 90,  80,  70, 128};
  auto* pixels = reinterpret_cast<std::uint8_t*>(clean.get());
  auto* rgba = reinterpret_cast<std::uint8_t*>(output.get());
  MMLTK_REQUIRE_CUDA(cudaMemcpy(pixels, before.data(), 16, cudaMemcpyHostToDevice));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(layer.get(), semantic.data(), 16, cudaMemcpyHostToDevice));
  raster::BgrComposition work{pixels, 8, reinterpret_cast<std::uint8_t*>(layer.get()), 8, rgba, 8,
                              2,      2};
  REQUIRE(raster::compose_bgr(work, stream) == cudaSuccess);
  work.destination = pixels + 1;
  CHECK(raster::compose_bgr(work, stream) == cudaErrorInvalidValue);
  work.destination = pixels;
  REQUIRE(raster::compose_bgr(work, stream) == cudaSuccess);
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(owner.get()));
  std::array<std::uint8_t, 16> result{}, edited{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(result.data(), rgba, 16, cudaMemcpyDeviceToHost));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(edited.data(), pixels, 16, cudaMemcpyDeviceToHost));
  CHECK((result == std::array<std::uint8_t, 16>{30, 20, 10, 255, 250, 150, 50, 255, 60, 50, 40, 255,
                                                60, 50, 40, 255}));
  CHECK((edited == std::array<std::uint8_t, 16>{10, 20, 30, 50, 150, 250, 91, 92, 40, 50, 60, 40,
                                                50, 60, 93, 94}));
  REQUIRE(raster::scale_bgr_to_rgba(pixels, 8, 2, 2, rgba, 4, 1, 2, stream) == cudaSuccess);
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(owner.get()));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(result.data(), rgba, 8, cudaMemcpyDeviceToHost));
  CHECK(result[0] == 30);
  CHECK(result[4] == 60);
  using Format = mmltk::frameworks::gpu::ImageFormat;
  for (const auto format : {Format::Rgb8, Format::Bgr8}) {
    for (const bool overlay : {false, true}) {
      CAPTURE(format, overlay);
      MMLTK_REQUIRE_CUDA(cudaMemcpy(pixels, before.data(), 16, cudaMemcpyHostToDevice));
      MMLTK_REQUIRE_CUDA(cudaMemcpy(rgba, before.data(), 16, cudaMemcpyHostToDevice));
      work.destination = rgba;
      work.output = format;
      work.semantic = overlay ? reinterpret_cast<std::uint8_t*>(layer.get()) : nullptr;
      work.semantic_pitch = overlay ? 8 : 0;
      REQUIRE(raster::compose_bgr(work, stream) == cudaSuccess);
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(owner.get()));
      MMLTK_REQUIRE_CUDA(cudaMemcpy(result.data(), rgba, 16, cudaMemcpyDeviceToHost));
      auto expected = overlay ? edited : before;
      if (format == Format::Rgb8)
        for (const auto offset : {0, 3, 8, 11})
          std::swap(expected[offset], expected[offset + 2]);
      CHECK(result == expected);
      std::array<std::uint8_t, 16> retained{};
      MMLTK_REQUIRE_CUDA(cudaMemcpy(retained.data(), pixels, 16, cudaMemcpyDeviceToHost));
      CHECK(retained == before);
    }
  }
}

TEST_CASE("432 square source crops normalize directly into exact 320 model planes",
          "[dma_edits][cuda]") {
  auto owner = admitted_raster_stream();
  constexpr unsigned width = 432, edge = 320, stride = 1344;
  auto source =
      mmltk::testsupport::allocate_cuda_test_object<std::array<std::uint8_t, stride * width>>();
  auto output = mmltk::testsupport::allocate_cuda_test_object<std::array<float, edge * edge * 3>>();
  std::vector<std::uint8_t> bytes(stride * width, 0xff);
  for (unsigned y = 0; y < width; ++y)
    for (unsigned x = 0; x < width; ++x)
      for (unsigned c = 0; c < 3; ++c)
        bytes[y * stride + 3 * x + c] = static_cast<std::uint8_t>((x + 2 * y + c * 29) / 8);
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(source.get(), bytes.data(), bytes.size(),
                                     cudaMemcpyHostToDevice, owner.get()));
  constexpr float mean[]{.1F, .2F, .3F}, scale[]{.7F, .6F, .5F};
  REQUIRE(raster::launch_bgr_to_normalized_planar_rgb(
              reinterpret_cast<const std::uint8_t*>(source.get()), stride, width, width,
              output.get(), edge, edge, raster::PlanarRgbType::Float32, {mean, scale},
              reinterpret_cast<std::uintptr_t>(owner.get())) == cudaSuccess);
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(owner.get()));
  std::vector<float> result(edge * edge * 3);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(result.data(), output.get(), result.size() * sizeof(float),
                                cudaMemcpyDeviceToHost));
  double worst{};
  std::array<unsigned, 3> worst_location{};
  double worst_expected{}, worst_actual{};
  for (unsigned y = 0; y < edge; ++y)
    for (unsigned x = 0; x < edge; ++x)
      for (unsigned c = 0; c < 3; ++c) {
        const double u = (x + .5) * width / edge - .5, v = (y + .5) * width / edge - .5;
        const auto left = static_cast<unsigned>(u), top = static_cast<unsigned>(v);
        const auto row = [&](unsigned r) {
          const auto i = r * stride + 3 * left + 2 - c;
          return std::lerp(double(bytes[i]), double(bytes[i + 3]), u - left);
        };
        const auto expected =
            (std::lerp(row(top), row(top + 1), v - top) / 255. - mean[c]) / scale[c];
        const auto actual = result[(c * edge + y) * edge + x];
        const auto error = std::abs(actual - expected);
        if (error > worst) {
          worst = error;
          worst_location = {x, y, c};
          worst_expected = expected;
          worst_actual = actual;
        }
      }
  CAPTURE(worst_location, worst_expected, worst_actual);
  CHECK(worst < 1e-6);
}

TEST_CASE(
    "Three adjacent 500-square Live crops write exact nearest RGB directly to guarded final "
    "tensors",
    "[dma_edits][cuda][raster]") {
  namespace test = mmltk::testsupport;
  using Order = mmltk::frameworks::gpu::SourceChannels;
  auto stream = admitted_raster_stream();
  constexpr unsigned pitch = 1920 * 3 + 64, edge = 384, area = edge * edge, rows = 1080, guard = 32;
  auto source = test::allocate_cuda_test_object<std::array<std::uint8_t, pitch * rows>>();
  auto pointer = test::allocate_cuda_test_object<const std::uint8_t*>();
  auto device_crops = test::allocate_cuda_test_object<std::array<raster::PlanarCrop, 3>>();
  auto* crops = reinterpret_cast<raster::PlanarCrop*>(device_crops.get());
  auto* pixels = reinterpret_cast<const std::uint8_t*>(source.get());
  std::vector<std::uint8_t> bytes(pitch * rows, 0xa5);
  for (unsigned y = 0; y < rows; ++y)
    for (unsigned x = 0; x < 1920; ++x)
      for (unsigned c = 0; c < 3; ++c)
        bytes[y * pitch + 3 * x + c] = static_cast<std::uint8_t>(7 * x + 13 * y + 77 * c);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(source.get(), bytes.data(), bytes.size(), cudaMemcpyHostToDevice));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(pointer.get(), &pixels, sizeof(pixels), cudaMemcpyHostToDevice));
  const auto check = [&]<class Scalar>(raster::PlanarRgbType type, Order order) {
    constexpr std::size_t elements = area * 3, span = elements + 2 * guard;
    auto memory = test::allocate_cuda_test_object<std::array<Scalar, span * 3>>();
    auto* base = reinterpret_cast<Scalar*>(memory.get());
    raster::PlanarTransform transform{
      pitch, 1920, rows, edge, 3, type, order, {.45F, .2F, .3F}, {.5F, .25F, .125F}};
    std::array<raster::PlanarCrop, 3> views{};
    for (unsigned i = 0; i < 3; ++i)
      views[i] = {210 + 500 * i, 290, 500, 500, base + span * i + guard, elements * sizeof(Scalar)};
    REQUIRE(raster::valid_planar_crops(transform, views));
    auto short_buffer = views;
    --short_buffer.back().bytes;
    CHECK_FALSE(raster::valid_planar_crops(transform, short_buffer));
    auto overlap = views;
    overlap[2].output = base + span + guard + 1;
    CHECK_FALSE(raster::valid_planar_crops(transform, overlap));
    auto bad_pitch = transform;
    bad_pitch.pitch = 1920 * 3 - 1;
    CHECK_FALSE(raster::valid_planar_crops(bad_pitch, views));
    MMLTK_REQUIRE_CUDA(cudaMemcpy(crops, views.data(), sizeof(views), cudaMemcpyHostToDevice));
    const auto queue = reinterpret_cast<std::uintptr_t>(stream.get());
    for (bool combined : {true, false}) {
      MMLTK_REQUIRE_CUDA(cudaMemsetAsync(base, 0x5a, span * 3 * sizeof(Scalar), stream.get()));
      transform.count = combined ? 3U : 1U;
      for (unsigned i = 0; i < 3; i += transform.count)
        REQUIRE(raster::launch_planar_crops(pointer.get(), transform, crops + i, queue,
                                            raster::PlanarSampling::Nearest) == cudaSuccess);
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
      std::vector<Scalar> result(span * 3);
      MMLTK_REQUIRE_CUDA(
          cudaMemcpy(result.data(), base, result.size() * sizeof(Scalar), cudaMemcpyDeviceToHost));
      for (unsigned i = 0; i < 3; ++i) {
        CAPTURE(type, order, combined, i);
        const auto* slot = result.data() + span * i;
        for (const auto* border : {slot, slot + guard + elements}) {
          const auto* first = reinterpret_cast<const unsigned char*>(border);
          CHECK(std::all_of(first, first + guard * sizeof(Scalar),
                            [](auto byte) { return byte == 0x5a; }));
        }
        unsigned errors{};
        for (unsigned y = 0; y < edge; ++y)
          for (unsigned x = 0; x < edge; ++x)
            for (unsigned c = 0; c < 3; ++c) {
              const auto u = views[i].x + static_cast<unsigned>((x + .5) * 500 / edge);
              const auto v = views[i].y + static_cast<unsigned>((y + .5) * 500 / edge);
              const float channel = bytes[pitch * v + 3 * u + (order == Order::Rgb ? c : 2 - c)];
              const float value = (channel / 255.F - transform.mean[c]) / transform.stddev[c];
              const auto expected =
                  sizeof(Scalar) == 2 ? __half2float(__float2half_rn(value)) : value;
              errors += static_cast<float>(slot[guard + c * area + y * edge + x]) != expected;
            }
        CHECK(errors == 0);
      }
    }
  };
  for (auto order : {Order::Rgb, Order::Bgr}) {
    check.template operator()<float>(raster::PlanarRgbType::Float32, order);
    check.template operator()<__half>(raster::PlanarRgbType::Float16, order);
  }
  std::vector<std::uint8_t> original(bytes.size());
  MMLTK_REQUIRE_CUDA(cudaMemcpy(original.data(), pixels, original.size(), cudaMemcpyDeviceToHost));
  CHECK(original == bytes);
}

TEST_CASE("Flat mask runs match independent pixel membership through clipped rows and guards",
          "[backend][cuda][raster]") {
  auto stream =
      admitted_raster_stream("no CUDA device available", mmltk::testsupport::cuda_require);
  cudaDeviceProp properties{};
  CUDA_ASSERT_OK(cudaGetDeviceProperties(&properties, 0));
  INFO(properties.name << " CC " << properties.major << '.' << properties.minor);
  constexpr std::size_t guard = 19U;
  constexpr std::uint8_t untouched = 0xA7;
  const std::array<std::uint8_t, 4U> color{17U, 103U, 211U, 92U};
  std::uint32_t* pairs = nullptr;
  CUDA_ASSERT_OK(cudaMalloc(reinterpret_cast<void**>(&pairs), 12U * sizeof(std::uint32_t)));
  const std::array<std::array<int, 2U>, 7U> extents{
    {{13, 9}, {1, 1}, {1, 1024}, {3, 1024}, {255, 9}, {256, 9}, {257, 9}}};
  for (const auto [width, height] : extents) {
    CAPTURE(width, height);
    const std::size_t pitch = static_cast<std::size_t>(width) * 4U + 7U;
    std::uint8_t* storage = nullptr;
    CUDA_ASSERT_OK(cudaMalloc(reinterpret_cast<void**>(&storage), guard * 2U + pitch * height));
    const auto row_width = static_cast<std::uint32_t>(width);
    const auto pixel_count = row_width * static_cast<std::uint32_t>(height);
    const std::array<std::vector<std::uint32_t>, 14U> cases{
      {{},
       {0U, 0U},
       {11U, 32U},
       {0U, std::numeric_limits<std::uint32_t>::max()},
       {116U, 6U, 117U, 9U, std::numeric_limits<std::uint32_t>::max(),
        std::numeric_limits<std::uint32_t>::max()},
       {2U, 4U, 12U, 29U, 63U, 21U, 101U, 2U},
       {0U, pixel_count},
       {row_width / 2U, 2U * row_width},
       {row_width - 1U, row_width + 2U},
       {row_width - 1U, 1U},
       {row_width, 1U},
       {row_width, 2U * row_width},
       {pixel_count - 1U, std::numeric_limits<std::uint32_t>::max()},
       {0U, row_width, row_width + 1U, row_width, 3U * row_width, 2U * row_width, pixel_count,
        1U}}};
    const std::array<raster::IntRect, 14U> clips{{{0, 0, width, height},
                                                  {5, 3, 6, 4},
                                                  {4, 1, 9, 5},
                                                  {2, 2, 2, 7},
                                                  {1, 5, 8, 5},
                                                  {-7, -9, 4, 2},
                                                  {width, height, 20, 20},
                                                  {width / 2, 0, width / 2 + 1, height},
                                                  {1, 0, width - 1, height},
                                                  {0, 1, width, height - 1},
                                                  {0, 0, 0, height},
                                                  {-4, -3, -1, height},
                                                  {0, height + 1, width, height + 3},
                                                  {0, -4, width, -1}}};
    for (const auto& runs : cases)
      for (const auto clip : clips) {
        CAPTURE(runs, clip.x1, clip.y1, clip.x2, clip.y2);
        std::vector<std::uint8_t> expected(guard * 2U + pitch * height, untouched);
        // Evaluate each destination pixel independently: no row-span clipping,
        // shared helper, or output from the device contributes to this oracle.
        for (int y = 0; y < height; ++y)
          for (int x = 0; x < width; ++x) {
            if (x < clip.x1 || x >= clip.x2 || y < clip.y1 || y >= clip.y2)
              continue;
            const auto pixel = static_cast<std::uint64_t>(y * width + x);
            bool covered = false;
            for (std::size_t run = 0; run < runs.size(); run += 2U)
              covered |= pixel >= runs[run] && pixel - runs[run] < runs[run + 1U];
            if (covered)
              for (std::size_t channel = 0; channel != color.size(); ++channel)
                expected[guard + y * pitch + x * 4U + channel] = color[channel];
          }
        CUDA_ASSERT_OK(cudaMemsetAsync(storage, untouched, expected.size(), stream.get()));
        if (!runs.empty())
          CUDA_ASSERT_OK(cudaMemcpyAsync(pairs, runs.data(), runs.size() * sizeof(std::uint32_t),
                                         cudaMemcpyHostToDevice, stream.get()));
        CHECK(raster::raster_mask_runs_rgba(
                  {.overlay = {storage + guard, pitch, width, height},
                   .run_pairs = runs.empty() ? nullptr : pairs,
                   .run_count = static_cast<std::uint32_t>(runs.size() / 2U),
                   .color = {color[0], color[1], color[2], color[3]},
                   .stream = {reinterpret_cast<void*>(stream.get())},
                   .clip = clip}) == (runs.empty() ? cudaErrorInvalidValue : cudaSuccess));
        CUDA_ASSERT_OK(cudaStreamSynchronize(stream.get()));
        std::vector<std::uint8_t> actual(expected.size());
        CUDA_ASSERT_OK(cudaMemcpy(actual.data(), storage, actual.size(), cudaMemcpyDeviceToHost));
        CHECK(actual == expected);
      }
    CUDA_ASSERT_OK(cudaFree(storage));
  }
  CUDA_ASSERT_OK(cudaFree(pairs));
  CUDA_ASSERT_OK(stream.close());
}

TEST_CASE("RGB byte and CHW conversion preserve every byte with odd extents and padded pitch",
          "[backend][cuda][raster]") {
  auto stream =
      admitted_raster_stream("no CUDA device available", mmltk::testsupport::cuda_require);
  constexpr std::uint32_t width = 257U, height = 3U;
  constexpr std::size_t count = width * height, pitch = width * 4U + 13U, guard = 7U;
  std::vector<std::uint8_t> rgb(count * 3U), expected(guard * 2U + pitch * height, 0xA7U);
  std::vector<float> chw(count * 3U);
  for (std::size_t pixel = 0U; pixel < count; ++pixel) {
    const auto output = guard + pixel / width * pitch + pixel % width * 4U;
    for (std::size_t channel = 0U; channel < 3U; ++channel) {
      const auto value = static_cast<std::uint8_t>(pixel + channel * 79U);
      rgb[pixel * 3U + channel] = value;
      chw[channel * count + pixel] = static_cast<float>(value) * (1.0F / 255.0F);
      expected[output + channel] = value;
    }
    expected[output + 3U] = 255U;
  }
  void* source = nullptr;
  std::uint8_t* destination = nullptr;
  CUDA_ASSERT_OK(cudaMalloc(&source, chw.size() * sizeof(float)));
  CUDA_ASSERT_OK(cudaMalloc(reinterpret_cast<void**>(&destination), expected.size()));
  for (bool bytes : {false, true}) {
    CUDA_ASSERT_OK(cudaMemcpyAsync(
        source, bytes ? static_cast<const void*>(rgb.data()) : chw.data(),
        bytes ? rgb.size() : chw.size() * sizeof(float), cudaMemcpyHostToDevice, stream.get()));
    CUDA_ASSERT_OK(cudaMemsetAsync(destination, 0xA7, expected.size(), stream.get()));
    const auto convert = [&](std::uint32_t w, std::uint32_t h, std::size_t row) {
      return bytes ? raster::rgb8_to_rgba(static_cast<const std::uint8_t*>(source), w, h,
                                          destination + guard, row, stream.get())
                   : raster::chw_float_to_rgba(static_cast<const float*>(source), w, h,
                                               destination + guard, row, stream.get());
    };
    CHECK(convert(0U, height, pitch) == cudaErrorInvalidValue);
    CHECK(convert(width, 0U, pitch) == cudaErrorInvalidValue);
    CHECK(convert(width, height, width * 4U - 1U) == cudaErrorInvalidValue);
    CUDA_ASSERT_OK(static_cast<cudaError_t>(convert(width, height, pitch)));
    CUDA_ASSERT_OK(cudaStreamSynchronize(stream.get()));
    std::vector<std::uint8_t> actual(expected.size());
    CUDA_ASSERT_OK(cudaMemcpy(actual.data(), destination, actual.size(), cudaMemcpyDeviceToHost));
    CHECK(actual == expected);
  }
  CHECK(raster::rgb8_to_rgba(nullptr, width, height, destination, pitch, stream.get()) ==
        cudaErrorInvalidValue);
  CHECK(raster::rgb8_to_rgba(static_cast<const std::uint8_t*>(source), width, height, nullptr,
                             pitch, stream.get()) == cudaErrorInvalidValue);
  CUDA_ASSERT_OK(cudaFree(destination));
  CUDA_ASSERT_OK(cudaFree(source));
  CUDA_ASSERT_OK(stream.close());
}

TEST_CASE("Training preparation accounts for both perceptual planes and retained copy storage",
          "[raster][collection]") {
  using namespace mmltk::backend;
  data::SampleGeometry transform({4096, 4096}, {2048, 2048},
                                 imaging::resample::ImageResizeMode::Stretch);
  const auto bytes = imaging::raster::TrainingSampleImage::WorkspaceBytes(transform);
  CHECK(bytes > 256U * 1024 * 1024);
  CHECK(bytes < 320U * 1024 * 1024);
  const auto identity_bytes = [](unsigned width) {
    return imaging::raster::TrainingSampleImage::WorkspaceBytes(
        {{width, 1}, {width, 1}, imaging::resample::ImageResizeMode::Stretch});
  };
  CHECK(identity_bytes(32) - identity_bytes(31) == 2 * 3);
  // The device and pinned buffers each gain one RGB pixel and an offset/bit word.
  CHECK(identity_bytes(33) - identity_bytes(32) == 2 * (3 + 2 * sizeof(unsigned)));
}

TEST_CASE(
    "Training RGB uses the whole pitched crop for identity, shrink, mixed-axis stretch and "
    "letterbox",
    "[raster][cuda][collection]") {
  namespace image = mmltk::backend::imaging;
  namespace gpu = mmltk::frameworks::gpu;
  namespace system = mmltk::common::system;
  const int devices = mmltk::testsupport::checked_cuda_device_count();
  if (!devices)
    SKIP("CUDA unavailable");
  const auto topology = system::NumaTopology::Capture();
  for (int device = 0; device < devices; ++device) {
    const gpu::DeviceContext context(device, gpu::cuda_image_copy_backend(),
                                     gpu::DeviceContextMode::PrimaryInterop);
    const auto& local = context.execution()->placement;
    std::optional<system::ScopedExecutionPolicy> remote;
    for (const auto& cpu : topology.cpus) {
      if (cpu.node != local.numa_node &&
          std::ranges::find(topology.permitted_cpus, cpu.cpu) != topology.permitted_cpus.end() &&
          std::ranges::find(topology.permitted_nodes, cpu.node) != topology.permitted_nodes.end()) {
        remote.emplace(
            system::ExecutionPolicyRequest{{cpu.cpu}, "sample-test-io", 0, cpu.node, -10, false});
        break;
      }
    }
    const auto original_node = system::bound_memory_node(system::capture_memory_policy());
    context.Bind();
    raster::TrainingSampleImage slot(context);

    struct MaskInputs {
      float logits[4]{1, -1, -1, 1};
      __half half[4]{__float2half(1), __float2half(-1), __float2half(-1), __float2half(1)};
      std::uint8_t binary[8]{255, 1, 0, 0, 0, 0, 1, 255};
      std::uint8_t empty[8]{};
    };

    const MaskInputs values;
    auto supports =
        std::shared_ptr<MaskInputs>(mmltk::testsupport::allocate_cuda_test_object<MaskInputs>());
    CUDA_ASSERT_OK(cudaMemcpy(supports.get(), &values, sizeof(values), cudaMemcpyHostToDevice));
    // Candidate placements are in the source image. The training crop starts at (1, 1).
    const image::VisualRegion placement{2, 1, 4, 2};
    const std::array masks{raster::AssistInstance{.mask = supports->binary,
                                                  .mask_bytes = sizeof(values.binary),
                                                  .mask_extent = {4, 2},
                                                  .placement = placement},
                           raster::AssistInstance{.mask = supports->half,
                                                  .mask_bytes = sizeof(values.half),
                                                  .format = raster::AssistMaskFormat::Logits16,
                                                  .mask_extent = {2, 2},
                                                  .placement = placement},
                           raster::AssistInstance{.mask = supports->logits,
                                                  .mask_bytes = sizeof(values.logits),
                                                  .format = raster::AssistMaskFormat::Logits32,
                                                  .mask_extent = {2, 2},
                                                  .placement = placement},
                           raster::AssistInstance{.mask = supports->empty,
                                                  .mask_bytes = sizeof(values.empty),
                                                  .mask_extent = {4, 2},
                                                  .placement = placement},
                           raster::AssistInstance{},
                           raster::AssistInstance{.mask = supports->binary,
                                                  .mask_bytes = sizeof(values.binary),
                                                  .mask_extent = {4, 2},
                                                  .placement = {1, 0, 4, 2}}};
    const std::array<mmltk::backend::data::RLEPair, 2> crop_runs{{{1, 2}, {9, 2}}};
    for (auto format : {raster::AssistPixelFormat::Bgr8, raster::AssistPixelFormat::Rgb8,
                        raster::AssistPixelFormat::Rgba8}) {
      const unsigned channels = format == raster::AssistPixelFormat::Rgba8 ? 4 : 3;
      const std::size_t pitch = 8 * channels + 11;
      std::vector<std::uint8_t> host(pitch * 4, 255);
      for (unsigned y = 0; y < 4; ++y)
        for (unsigned x = 0; x < 8; ++x) {
          auto* pixel = host.data() + y * pitch + x * channels;
          pixel[format == raster::AssistPixelFormat::Bgr8 ? 2 : 0] =
              static_cast<std::uint8_t>(10 + 17 * x + 3 * y);
          pixel[1] = static_cast<std::uint8_t>(30 + 5 * x + 21 * y);
          pixel[format == raster::AssistPixelFormat::Bgr8 ? 0 : 2] =
              static_cast<std::uint8_t>(180 - 9 * x - 12 * y);
        }
      std::uint8_t* bytes{};
      CUDA_ASSERT_OK(cudaMalloc(reinterpret_cast<void**>(&bytes), host.size()));
      std::shared_ptr<void> custody(bytes, [](void* p) { cudaFree(p); });
      CUDA_ASSERT_OK(cudaMemcpy(bytes, host.data(), host.size(), cudaMemcpyHostToDevice));
      raster::AssistImage input{bytes,
                                pitch,
                                host.size(),
                                {8, 4},
                                {1, 1, 6, 2},
                                format,
                                device,
                                0,
                                raster::AssistLease::Allocation(custody)};
      for (auto mode : {image::resample::ImageResizeMode::Stretch,
                        image::resample::ImageResizeMode::Letterbox}) {
        for (auto target : {image::VisualExtent{6, 2}, image::VisualExtent{3, 1},
                            image::VisualExtent{3, 5}, image::VisualExtent{5, 3}}) {
          mmltk::backend::data::SampleGeometry transform({6, 2}, target, mode);
          const auto result =
              slot.Prepare(input, transform, masks, raster::AssistLease::Allocation(supports));
          REQUIRE(result.masks.size() == masks.size());
          const auto expected = transform.ProjectMask(crop_runs);
          for (std::size_t i = 0; i < 3; ++i) {
            REQUIRE(result.masks[i].has_value());
            CHECK(std::ranges::equal(std::as_bytes(std::span(*result.masks[i])),
                                     std::as_bytes(std::span(expected))));
          }
          REQUIRE(result.masks[3].has_value());
          CHECK(result.masks[3]->empty());
          CHECK_FALSE(result.masks[4].has_value());
          REQUIRE(result.masks[5].has_value());
          const auto clipped =
              transform.ProjectMask(std::array<mmltk::backend::data::RLEPair, 1>{{{2, 2}}});
          CHECK(std::ranges::equal(std::as_bytes(std::span(*result.masks[5])),
                                   std::as_bytes(std::span(clipped))));
          CHECK(system::bound_memory_node(system::capture_memory_policy()) == original_node);
          void* page = const_cast<std::uint8_t*>(result.rgb.data());
          int actual_node = -1;
          REQUIRE(::syscall(SYS_move_pages, 0, 1, &page, nullptr, &actual_node, 0) == 0);
          CHECK(actual_node == local.numa_node);
          const auto g = transform.content;
          for (unsigned y = 0; y < target.height; ++y)
            for (unsigned x = 0; x < target.width; ++x) {
              const auto offset = 3 * (y * target.width + x);
              const bool content = x >= g.offset_x && y >= g.offset_y &&
                                   x - g.offset_x < g.resized_width &&
                                   y - g.offset_y < g.resized_height;
              if (!content) {
                CHECK(result.rgb[offset] == 0);
                CHECK(result.rgb[offset + 1] == 0);
                CHECK(result.rgb[offset + 2] == 0);
              } else if (g.resized_width > 6 || g.resized_height > 2 ||
                         (g.resized_width == 6 && g.resized_height == 2)) {
                const auto sx =
                    1 +
                    std::clamp((double(x - g.offset_x) + .5) * 6 / g.resized_width - .5, 0., 5.);
                const auto sy =
                    1 +
                    std::clamp((double(y - g.offset_y) + .5) * 2 / g.resized_height - .5, 0., 1.);
                CHECK(std::abs(result.rgb[offset] - (10 + 17 * sx + 3 * sy)) <= 1);
                CHECK(std::abs(result.rgb[offset + 1] - (30 + 5 * sx + 21 * sy)) <= 1);
                CHECK(std::abs(result.rgb[offset + 2] - (180 - 9 * sx - 12 * sy)) <= 1);
              } else if (x > g.offset_x) {
                CHECK(result.rgb[offset] > result.rgb[offset - 3]);
                CHECK(result.rgb[offset + 2] < result.rgb[offset - 1]);
              }
            }
        }
      }
    }
  }
}

TEST_CASE(
    "Projected skeleton bounds preserve clipped joints, crossing edges and offscreen uncertainty",
    "[backend][raster][cuda]") {
  auto stream = admitted_raster_stream();
  constexpr int width = 23, height = 17;

  struct Image {
    std::array<std::uint8_t, width * height * 4> pixels;
    std::uint32_t words[512];
    std::uint32_t excluded[4]{9, 0, 3, height};
  } host{};

  auto device = mmltk::testsupport::allocate_cuda_test_object<Image>();
  const mmltk::backend::data::catalog::ClassKeypointSchema schema{
    .names = {"left", "right", "ignored"}, .skeleton = {{0, 1}, {0, 2}}};
  const std::array<raster::SkeletonSample, 3> points{
    {{-3, 8, .5F, {36, 2, 16}}, {25, 8, 1, {16, -4, 16}}, {5, 1, .1F, {25, 0, 25}}}};
  std::vector<std::uint32_t> words;
  auto projection =
      raster::append_skeleton_projection(words, schema, [&](std::size_t i) { return points[i]; });
  REQUIRE(words.size() <= std::size(host.words));
  std::copy(words.begin(), words.end(), host.words);
  projection.color = {1, 2, 3};
  CHECK(projection.joint_bounds.top == 5);
  CHECK(projection.joint_bounds.bottom == 11);
  REQUIRE(projection.uncertainty_bounds.top < projection.joint_bounds.top);
  const auto draw = [&](auto projected, bool joints, bool uncertainty) {
    MMLTK_REQUIRE_CUDA(
        cudaMemcpyAsync(device.get(), &host, sizeof(host), cudaMemcpyHostToDevice, stream.get()));
    REQUIRE(raster::raster_projected_skeleton(
                {reinterpret_cast<std::uint8_t*>(device.get()), width * 4, width, height},
                device->words, projected, {stream.get()}, joints, uncertainty, true,
                {device->excluded, 1}) == cudaSuccess);
    decltype(host.pixels) pixels{};
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(pixels.data(), device.get(), pixels.size(),
                                       cudaMemcpyDeviceToHost, stream.get()));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    return pixels;
  };
  auto full = projection;
  full.joint_bounds = full.uncertainty_bounds = {0, 0, width, height};
  for (const bool joints : {false, true}) {
    for (const bool uncertainty : {false, true}) {
      const auto actual = draw(projection, joints, uncertainty);
      CHECK(actual == draw(full, joints, uncertainty));
      CHECK(actual[(8 * width + 10) * 4 + 3] == 0);
      if (joints)
        CHECK(actual[(8 * width + 14) * 4] == 254);
    }
  }
}
