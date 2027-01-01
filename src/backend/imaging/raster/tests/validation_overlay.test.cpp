#include <catch2/catch_test_macros.hpp>
#include <array>
#include <algorithm>
#include <string_view>
#include <string>
#include <vector>
#include <cstdint>
#include <cstddef>
#include <memory>
#include "test_support/gpu/cuda_test_utils.hpp"
#include "backend/imaging/raster/image_containment.h"
#include "backend/imaging/raster/mask_logits.h"
#include "backend/imaging/raster/skeleton_projection.h"
#include <limits>
import mmltk.backend.imaging.raster;
namespace raster = mmltk::backend::imaging::raster;

namespace {
namespace test = mmltk::testsupport;
namespace catalog = mmltk::backend::data::catalog;

template <class T>
std::uint8_t* upload_overlay_input(T* device, const T& input, cudaStream_t stream) {
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(device, &input, sizeof(T), cudaMemcpyHostToDevice, stream));
  return reinterpret_cast<std::uint8_t*>(device);
}
}  // namespace

TEST_CASE("rectangular atlas containment preserves aspect and square containment",
          "[raster][atlas]") {
  CHECK(raster::contain_image(400U, 200U, 256U, 192U) ==
        raster::ImageContainRect{0U, 32U, 256U, 128U});
  CHECK(raster::contain_image(200U, 400U, 256U, 192U) ==
        raster::ImageContainRect{80U, 0U, 96U, 192U});
  CHECK(raster::contain_image(400U, 200U, 256U, 256U) ==
        raster::ImageContainRect{0U, 64U, 256U, 128U});
  CHECK(raster::contain_image(0U, 200U, 256U, 192U) == raster::ImageContainRect{});
}

TEST_CASE("mask stacking follows projected pixels across model and authored overlays",
          "[raster][cuda][occlusion]") {
  MMLTK_SKIP_IF_NO_CUDA();
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  test::ScopedTestStream stream;

  struct Input {
    std::array<std::uint8_t, 12> output{};
    float boxes[8]{};
    std::uint8_t colors[6]{255, 0, 0, 0, 0, 255};
    int labels[2]{0, 1};
    bool masks[6]{true, false, false, true, true, true};
    float transforms[8]{1, 1, -1, 0, 1, 1, 0, 0};
    std::uint32_t orders[2]{1, 0}, owners[3]{}, source_indices[1]{1};
    std::uint8_t authored[3]{0, 255, 0};
  } input;

  auto storage = test::allocate_cuda_test_object<Input>();
  auto* d = storage.get();
  MMLTK_REQUIRE_CUDA(
      cudaMemcpyAsync(d, &input, sizeof(input), cudaMemcpyHostToDevice, stream.get()));
  REQUIRE(raster::raster_instance_overlay_rgba(
              {.overlay = {reinterpret_cast<std::uint8_t*>(d), 12, 3, 1},
               .instances = {d->boxes, d->colors, d->labels, 2},
               .masks = d->masks,
               .mask_alpha = 115,
               .box_thickness = 0,
               .stream = stream.get(),
               .labels = false,
               .blend = raster::OverlayBlend::MaximumAlpha,
               .mask_projection = {d->transforms, 3, 1},
               .mask_stack = {d->owners, 3, d->orders}}) == cudaSuccess);
  const auto read = [&] {
    std::array<std::uint8_t, 12> pixels;
    MMLTK_REQUIRE_CUDA(
        cudaMemcpyAsync(pixels.data(), d, pixels.size(), cudaMemcpyDeviceToHost, stream.get()));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    return pixels;
  };
  const std::array<std::uint8_t, 12> expected{0, 0, 255, 115, 255, 0, 0, 115, 0, 0, 255, 115};
  CHECK(read() == expected);
  for (const auto order : {0U, 2U}) {
    REQUIRE(raster::raster_mask_rgba({{reinterpret_cast<std::uint8_t*>(d), 12, 3, 1},
                                      d->authored,
                                      {0, 255, 0, 115},
                                      stream.get(),
                                      {d->owners, 3, nullptr, order}}) == cudaSuccess);
    auto colored = expected;
    if (order) {
      colored[4] = 0;
      colored[5] = 255;
    }
    CHECK(read() == colored);
  }
  // A compact geometry row retains its original model mask and color.
  MMLTK_REQUIRE_CUDA(
      cudaMemcpyAsync(d, &input, sizeof(input), cudaMemcpyHostToDevice, stream.get()));
  REQUIRE(raster::raster_instance_overlay_rgba(
              {.overlay = {reinterpret_cast<std::uint8_t*>(d), 12, 3, 1},
               .instances = {d->boxes, d->colors, d->labels, 1},
               .masks = d->masks,
               .mask_alpha = 115,
               .box_thickness = 0,
               .stream = stream.get(),
               .labels = false,
               .mask_projection = {d->transforms, 3, 1},
               .source_indices = d->source_indices,
               .source_count = 2}) == cudaSuccess);
  CHECK(read() == std::array<std::uint8_t, 12>{0, 0, 0, 0, 0, 0, 255, 115, 0, 0, 255, 115});
}

TEST_CASE(
    "validation adds completed layers once with unchanged alpha and ordinary overlay defaults",
    "[raster][cuda][validation]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  test::ScopedTestStream stream;

  // Two predictions overlap. The second wins within the prediction layer.
  // Four pixels exercise complement, saturating arbitrary sum, GT only, Det only.
  struct Input {
    std::array<std::uint8_t, 16> pixels{245, 235, 225, 96, 250, 40, 10, 177,
                                        3,   4,   5,   81, 0,   0,  0,  0};
    std::array<float, 8> boxes{};
    std::array<std::uint8_t, 6> colors{70, 80, 90, 10, 20, 30};
    std::array<int, 2> labels{0, 1};
    std::array<bool, 8> masks{true, true, false, true, true, true, false, true};
    std::array<float, 2> confidences{0.437F, 0.4F};
    std::int64_t count = 2;
    std::uint32_t selected[2]{0, 1};
  } input;

  auto storage = test::allocate_cuda_test_object<Input>();
  auto* device = storage.get();
  const auto draw = [&](bool add, bool device_count = false, const float* threshold = nullptr,
                        int selected = -1) {
    MMLTK_REQUIRE_CUDA(
        cudaMemcpyAsync(device, &input, sizeof(input), cudaMemcpyHostToDevice, stream.get()));
    REQUIRE(
        raster::raster_instance_overlay_rgba(
            {.overlay = {reinterpret_cast<std::uint8_t*>(device), 16U, 4, 1},
             .instances = {reinterpret_cast<const float*>(reinterpret_cast<std::uint8_t*>(device) +
                                                          offsetof(Input, boxes)),
                           reinterpret_cast<const std::uint8_t*>(device) + offsetof(Input, colors),
                           reinterpret_cast<const int*>(reinterpret_cast<std::uint8_t*>(device) +
                                                        offsetof(Input, labels)),
                           2,
                           device_count ? reinterpret_cast<const std::int64_t*>(
                                              reinterpret_cast<std::uint8_t*>(device) +
                                              offsetof(Input, count))
                                        : nullptr},
             .masks = reinterpret_cast<const bool*>(reinterpret_cast<std::uint8_t*>(device) +
                                                    offsetof(Input, masks)),
             .mask_alpha = 96U,
             .box_thickness = 0,
             .stream = {stream.get()},
             .labels = false,
             .blend = add ? raster::OverlayBlend::AddRgb : raster::OverlayBlend::Replace,
             .confidences = threshold ? reinterpret_cast<const float*>(
                                            reinterpret_cast<std::uint8_t*>(device) +
                                            offsetof(Input, confidences))
                                      : nullptr,
             .confidence_threshold = threshold ? *threshold : 0.0F,
             .indices = selected < 0 ? nullptr : device->selected,
             .index_count = std::max(0, selected)}) == cudaSuccess);
    std::array<std::uint8_t, 16> output{};
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(output.data(), device, output.size(), cudaMemcpyDeviceToHost,
                                       stream.get()));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    return output;
  };
  CHECK(raster::raster_instance_overlay_rgba({}) ==
        cudaSuccess);  // Empty static count preserves its no-op contract.
  CHECK(draw(true) == std::array<std::uint8_t, 16>{255, 255, 255, 96, 255, 60, 40, 177, 3, 4, 5, 81,
                                                   10, 20, 30, 96});
  CHECK(draw(false) ==
        std::array<std::uint8_t, 16>{10, 20, 30, 96, 10, 20, 30, 96, 0, 0, 0, 0, 10, 20, 30, 96});
  for (const float threshold : {0.0F, 0.4F, 0.437F, 1.0F, 0.0F}) {
    const auto output = draw(false, false, &threshold);
    const auto expected = threshold <= 0.4F     ? std::array<std::uint8_t, 4>{10, 20, 30, 96}
                          : threshold <= 0.437F ? std::array<std::uint8_t, 4>{70, 80, 90, 96}
                                                : std::array<std::uint8_t, 4>{};
    CHECK(std::equal(expected.begin(), expected.end(), output.begin()));
  }
  CHECK(draw(false, false, nullptr, 2) == draw(false));
  CHECK(draw(false, false, nullptr, 0) == std::array<std::uint8_t, 16>{});
  input.selected[0] = 1;
  CHECK(draw(false, false, nullptr, 1) == draw(false));
  input.selected[0] = 0;
  const float tie = input.confidences[0];
  CHECK(draw(false, false, nullptr, 1) == draw(false, false, &tie));
  input.count = 1;
  CHECK(draw(false, true) ==
        std::array<std::uint8_t, 16>{70, 80, 90, 96, 70, 80, 90, 96, 0, 0, 0, 0, 70, 80, 90, 96});
  input.count = 0;
  CHECK(draw(false, true) == std::array<std::uint8_t, 16>{});
  SECTION(
      "Sparse original indices preserve tied boxes, raw numeric labels and mask support outside "
      "boxes") {
    constexpr int width = 47, height = 31;

    struct Layers {
      std::uint8_t rgba[width * height * 4]{};
      float boxes[12]{3, 18, 26, 27, 1, 10, 25, 26, 3, 18, 26, 27};
      int labels[3]{23, 7, 42};
      std::uint8_t colors[9]{130, 20, 15, 0, 255, 0, 10, 40, 210};
      bool masks[3 * width * height]{};
      float scores[3]{1, std::numeric_limits<float>::quiet_NaN(), 1};
      std::uint32_t indices[2]{0, 2};
    } layers;

    std::fill_n(layers.masks, std::size(layers.masks), true);
    auto planes = test::allocate_cuda_test_object<Layers>();
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(planes.get(), &layers, sizeof(layers),
                                       cudaMemcpyHostToDevice, stream.get()));
    const auto draw_layers = [&](bool sparse, bool labels, bool boxes, bool masks) {
      REQUIRE(raster::raster_instance_overlay_rgba(
                  {.overlay = {planes->rgba, width * 4, width, height},
                   .instances = {planes->boxes, planes->colors, planes->labels, 3},
                   .masks = masks ? planes->masks : nullptr,
                   .mask_alpha = 115,
                   .box_thickness = boxes ? 2 : 0,
                   .stream = {stream.get()},
                   .labels = labels,
                   .confidences = sparse ? nullptr : planes->scores,
                   .confidence_threshold = 1,
                   .indices = sparse ? planes->indices : nullptr,
                   .index_count = sparse ? 2 : 0}) == cudaSuccess);
      std::array<std::uint8_t, sizeof(layers.rgba)> pixels;
      MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(pixels.data(), planes->rgba, pixels.size(),
                                         cudaMemcpyDeviceToHost, stream.get()));
      // CLEANUP-IGNORE: Synchronize-and-return tails expose different pixel arrays after independent render operations.
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
      return pixels;
    };
    for (bool labels : {false, true})
      for (bool boxes : {false, true})
        for (bool masks : {false, true}) {
          const auto sparse = draw_layers(true, labels, boxes, masks);
          CHECK(sparse == draw_layers(false, labels, boxes, masks));
          if (masks)
            CHECK(sparse.back() == 115);
        }
  }
  SECTION("Crossing skeleton strokes and joint discs preserve excluded pixels") {
    struct Drawing {
      std::array<std::uint8_t, 16 * 8 * 4> pixels{};
      int points[4]{4, 4, 12, 4};
      std::uint32_t edge[2]{0, 1}, area[4]{3, 0, 5, 8};
    } drawing;

    auto drawing_device = test::allocate_cuda_test_object<Drawing>();
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(drawing_device.get(), &drawing, sizeof(drawing),
                                       cudaMemcpyHostToDevice, stream.get()));
    const raster::MutableBytes target{reinterpret_cast<std::uint8_t*>(drawing_device.get()), 64, 16,
                                      8};
    const raster::PointBuffer points{drawing_device->points, 2};
    const raster::ExcludedRects excluded{drawing_device->area, 1};
    REQUIRE(raster::raster_points_rgba({.overlay = target,
                                        .points = points,
                                        .radius = 3,
                                        .color = {1, 2, 3, 255},
                                        .stream = {stream.get()},
                                        .excluded = excluded}) == cudaSuccess);
    REQUIRE(raster::raster_skeleton_rgba({.overlay = target,
                                          .points = points,
                                          .edges = {drawing_device->edge, 1},
                                          .color = {1, 2, 3},
                                          .thickness = 2,
                                          .stream = {stream.get()},
                                          .excluded = excluded}) == cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(&drawing, drawing_device.get(), sizeof(drawing),
                                       cudaMemcpyDeviceToHost, stream.get()));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    for (int y = 0; y < 8; ++y)
      for (int x = 3; x < 8; ++x)
        CHECK(drawing.pixels[(y * 16 + x) * 4 + 3] == 0);
    CHECK(drawing.pixels[(4 * 16 + 10) * 4 + 3] == 255);
  }
  SECTION(
      "4K boxes and compact masks admit the static capacity with an empty drawing_device count") {
    constexpr int width = 3840, height = 2160, candidates = 259;
    using Pixels = std::array<std::uint8_t, std::size_t(width) * height * 4>;

    struct Candidates {
      float boxes[candidates * 4]{}, masks[candidates * 2]{};
      std::uint8_t colors[candidates * 3]{};
      int labels[candidates]{};
      std::int64_t count{};
    };

    auto image = test::allocate_cuda_test_object<Pixels>();
    auto planes = test::allocate_cuda_test_object<Candidates>();
    MMLTK_REQUIRE_CUDA(cudaMemsetAsync(planes.get(), 0, sizeof(Candidates), stream.get()));
    raster::InstanceOverlayRgbaWork work{
      .overlay = {reinterpret_cast<std::uint8_t*>(image.get()), width * 4, width, height},
      .instances = {planes->boxes, planes->colors, planes->labels, candidates, &planes->count},
      .box_thickness = 1,
      .stream = {stream.get()}};
    REQUIRE(raster::raster_instance_overlay_rgba(work) == cudaSuccess);
    work.mask_logits = {planes->masks, 2, 1, false};
    REQUIRE(raster::raster_instance_overlay_rgba(work) == cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    work.overlay.pitch_bytes = std::numeric_limits<std::size_t>::max();
    CHECK(raster::raster_instance_overlay_rgba(work) == cudaErrorInvalidValue);
    work.overlay.pitch_bytes = width * 4;
    work.mask_logits.width = 0;
    CHECK(raster::raster_instance_overlay_rgba(work) == cudaErrorInvalidValue);
    work.mask_logits.width = work.mask_logits.height = std::numeric_limits<std::uint32_t>::max();
    CHECK(raster::raster_instance_overlay_rgba(work) == cudaErrorInvalidValue);
  }
  SECTION("dense bytes and model-resolution FP16 and FP32 agree at pixel centers and edges") {
    constexpr int width = 5, height = 3, pitch = width * 4 + 3;
    constexpr std::array<bool, width * height> membership{false, false, false, true,  true,
                                                          false, false, false, false, false,
                                                          true,  true,  false, false, false};

    struct Samples {
      std::uint8_t pixels[pitch * height]{};
      float boxes[8]{}, logits[8]{-1, -1, -1, -1, -1, 1, 1, -1};
      __half half[8]{};
      bool dense[2 * width * height]{};
      std::uint8_t colors[6]{0, 0, 0, 11, 23, 35};
      int labels[2]{};
      std::uint32_t selected = 1;
    } samples;

    std::copy(membership.begin(), membership.end(), samples.dense + membership.size());
    for (std::size_t i = 0; i < 8; ++i)
      samples.half[i] = __float2half_rn(samples.logits[i]);
    std::fill_n(samples.pixels, sizeof(samples.pixels), 0xAD);
    auto planes = test::allocate_cuda_test_object<Samples>();
    for (const bool sparse : {false, true})
      for (const auto representation : {0, 1, 2}) {
        CAPTURE(representation);
        MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(planes.get(), &samples, sizeof(samples),
                                           cudaMemcpyHostToDevice, stream.get()));
        const bool fp16 = representation == 1;
        const void* logits = fp16 ? static_cast<const void*>(planes->half) : planes->logits;
        const raster::MaskLogits host{
          fp16 ? static_cast<const void*>(samples.half) : samples.logits, 2, 2, fp16};
        REQUIRE(raster::raster_instance_overlay_rgba(
                    {.overlay = {planes->pixels, pitch, width, height},
                     .instances = {planes->boxes, planes->colors, planes->labels, 2},
                     .masks = representation == 0 ? planes->dense : nullptr,
                     .mask_alpha = 61,
                     .box_thickness = 0,
                     .stream = {stream.get()},
                     .labels = false,
                     .mask_logits = {representation == 0 ? nullptr : logits, 2, 2, fp16},
                     .indices = sparse ? &planes->selected : nullptr,
                     .index_count = sparse ? 1 : 0}) == cudaSuccess);
        std::array<std::uint8_t, pitch * height> actual{};
        MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(actual.data(), planes->pixels, actual.size(),
                                           cudaMemcpyDeviceToHost, stream.get()));
        MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
        for (int y = 0; y < height; ++y) {
          CHECK(actual[(y + 1) * pitch - 1] == 0xAD);
          for (int x = 0; x < width; ++x) {
            const bool inside = membership[y * width + x];
            if (representation)
              CHECK(host.contains(1, x, y, width, height) == inside);
            const auto expected = inside ? std::array<std::uint8_t, 4>{11, 23, 35, 61}
                                         : std::array<std::uint8_t, 4>{};
            CHECK(std::equal(expected.begin(), expected.end(), actual.begin() + y * pitch + x * 4));
          }
        }
      }
  }
}

TEST_CASE("Projected crop masks retain one opacity and follow fractional display geometry",
          "[raster][cuda][projection]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  test::ScopedTestStream stream;

  struct Storage {
    std::uint8_t pixels[10 * 4 * 4]{};
    float boxes[8]{};
    std::uint8_t colors[6]{20, 70, 110, 20, 70, 110};
    int labels[2]{};
    bool masks[2 * 4 * 4];
    float logits[2 * 4 * 4];
    __half half_logits[2 * 4 * 4];
    float transforms[8]{1, 1, -2, 0, 1, 1, -4, 0};
    std::uint32_t indices[2]{0, 1};
  } source;

  std::fill_n(source.masks, std::size(source.masks), true);
  std::fill_n(source.logits, std::size(source.logits), 1.F);
  std::fill_n(source.half_logits, std::size(source.half_logits), __float2half(1.F));
  auto storage = test::allocate_cuda_test_object<Storage>();
  auto* device = storage.get();
  for (const auto format : {0, 1, 2}) {
    MMLTK_REQUIRE_CUDA(
        cudaMemcpyAsync(device, &source, sizeof(source), cudaMemcpyHostToDevice, stream.get()));
    for (std::size_t crop = 0; crop < 2; ++crop) {
      REQUIRE(raster::raster_instance_overlay_rgba(
                  {.overlay = {device->pixels, 40, 10, 4},
                   .instances = {device->boxes, device->colors, device->labels, 2},
                   .masks = format == 0 ? device->masks : nullptr,
                   .mask_alpha = 115,
                   .box_thickness = 0,
                   .stream = stream.get(),
                   .labels = false,
                   .blend = raster::OverlayBlend::MaximumAlpha,
                   .mask_logits = {format == 0   ? nullptr
                                   : format == 1 ? static_cast<void*>(device->logits)
                                                 : static_cast<void*>(device->half_logits),
                                   4, 4, format == 2},
                   .indices = device->indices + crop,
                   .index_count = 1,
                   .mask_projection = {device->transforms, 4, 4},
                   .region = {1, 0, 9, 4}}) == cudaSuccess);
    }
    std::array<std::uint8_t, sizeof(source.pixels)> pixels;
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(pixels.data(), device->pixels, pixels.size(),
                                       cudaMemcpyDeviceToHost, stream.get()));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    for (std::size_t y = 0; y < 4; ++y)
      for (std::size_t x = 0; x < 10; ++x) {
        const std::array<std::uint8_t, 4> expected =
            x >= 2 && x < 8 ? std::array<std::uint8_t, 4>{20, 70, 110, 115}
                            : std::array<std::uint8_t, 4>{};
        CHECK(std::equal(expected.begin(), expected.end(),
                         pixels.begin() + static_cast<std::ptrdiff_t>((y * 10 + x) * 4)));
      }
  }
  const raster::MaskLogits logits{source.logits, 4, 4, false};
  CHECK(logits.contains_at(0, -.25F, 1.25F, 4, 4));
  CHECK_FALSE(logits.contains_at(0, -.75F, 1.25F, 4, 4));
  CHECK_FALSE(logits.contains_at(0, 3.75F, 1.25F, 4, 4));
}

TEST_CASE(
    "overwrite raster agrees with forward host painting for overlaps labels and hidden layers",
    "[raster][cuda][validation]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA drawing_device available");
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  test::ScopedTestStream stream;
  constexpr int width = 31, height = 29;
  constexpr std::size_t pitch = width * 4U + 7U, guard = 11U;

  struct Input {
    std::array<std::uint8_t, guard * 2U + pitch * height> pixels;
    std::array<float, 12U> boxes{2, 17, 18, 25, 4, 18, 20, 27, -2, 16, 15, 23};
    std::array<std::uint8_t, 9U> colors{17, 61, 137, 231, 83, 42, 3, 199, 211};
    std::array<int, 3U> labels{0, 1, 10};
    std::array<bool, width * height * 3U> masks{};
    std::int64_t count = 0;
  } input;

  input.pixels.fill(0xA7U);
  for (int instance = 0; instance < 3; ++instance)
    for (int pixel = 0; pixel < width * height; ++pixel)
      input.masks[instance * width * height + pixel] = (pixel + instance) % 5 != 0;
  auto storage = test::allocate_cuda_test_object<Input>();
  auto* drawing_device = storage.get();
  // These literal glyphs are host-owned expected shapes, stamped forwards like
  // an ordinary painter; neither CUDA hit helpers nor reverse search are used.
  constexpr std::array<std::array<std::string_view, 7U>, 2U> glyphs{
    {{".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###."},
     {"..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###."}}};
  for (const std::int64_t count : {-3LL, 0LL, 1LL, 2LL, 3LL, 99LL})
    for (bool boxes : {false, true})
      for (bool labels : {false, true})
        for (bool masks : {false, true})
          for (bool add : {false, true}) {
            CAPTURE(count, boxes, labels, masks, add);
            input.count = count;
            auto expected = input.pixels;
            std::array<std::array<std::uint8_t, 4U>, width * height> layer{};
            const int admitted = static_cast<int>(std::clamp<std::int64_t>(count, 0, 3));
            const auto paint = [&](int x, int y, int instance, std::uint8_t alpha) {
              if (x < 0 || x >= width || y < 0 || y >= height)
                return;
              auto& pixel = layer[y * width + x];
              for (int channel = 0; channel < 3; ++channel)
                pixel[channel] = input.colors[instance * 3 + channel];
              pixel[3] = alpha;
            };
            if (masks)
              for (int instance = 0; instance < admitted; ++instance)
                for (int pixel = 0; pixel < width * height; ++pixel)
                  if (input.masks[instance * width * height + pixel])
                    paint(pixel % width, pixel / width, instance, 96U);
            for (int instance = 0; instance < admitted; ++instance) {
              const int left = static_cast<int>(input.boxes[instance * 4]),
                        top = static_cast<int>(input.boxes[instance * 4 + 1]);
              const int right = static_cast<int>(input.boxes[instance * 4 + 2]),
                        bottom = static_cast<int>(input.boxes[instance * 4 + 3]);
              if (boxes)
                for (int y = top - 2; y <= bottom + 2; ++y)
                  for (int x = left - 2; x <= right + 2; ++x)
                    if (!(x >= left && x <= right && y >= top && y <= bottom))
                      paint(x, y, instance, 255U);
              if (labels) {
                const auto text = instance == 0   ? std::string_view{"0"}
                                  : instance == 1 ? std::string_view{"1"}
                                                  : std::string_view{"10"};
                for (std::size_t digit = 0U; digit < text.size(); ++digit)
                  for (int row = 0; row < 7; ++row)
                    for (int column = 0; column < 5; ++column)
                      if (glyphs[text[digit] - '0'][row][column] == '#')
                        for (int dy = 0; dy < 2; ++dy)
                          for (int dx = 0; dx < 2; ++dx)
                            paint(left + static_cast<int>(digit) * 12 + column * 2 + dx,
                                  top - 16 + row * 2 + dy, instance, 255U);
              }
            }
            for (int y = 0; y < height; ++y)
              for (int x = 0; x < width; ++x) {
                const auto offset = guard + y * pitch + x * 4U;
                const auto pixel = layer[y * width + x];
                for (std::size_t channel = 0U; channel < 4U; ++channel)
                  expected[offset + channel] =
                      add ? (channel == 3U
                                 ? input.pixels[offset + channel]
                                 : static_cast<std::uint8_t>(std::min(
                                       255, input.pixels[offset + channel] + pixel[channel])))
                          : pixel[channel];
              }
            auto* base = upload_overlay_input(drawing_device, input, stream.get());
            REQUIRE(
                raster::raster_instance_overlay_rgba(
                    {.overlay = {base + guard, pitch, width, height},
                     .instances = {reinterpret_cast<const float*>(base + offsetof(Input, boxes)),
                                   base + offsetof(Input, colors),
                                   reinterpret_cast<const int*>(base + offsetof(Input, labels)), 3,
                                   reinterpret_cast<const std::int64_t*>(base +
                                                                         offsetof(Input, count))},
                     .masks = masks ? reinterpret_cast<const bool*>(base + offsetof(Input, masks))
                                    : nullptr,
                     .mask_alpha = 96U,
                     .box_thickness = boxes ? 2 : 0,
                     .stream = {stream.get()},
                     .labels = labels,
                     .blend = add ? raster::OverlayBlend::AddRgb
                                  : raster::OverlayBlend::Replace}) == cudaSuccess);
            decltype(input.pixels) actual{};
            MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(actual.data(), drawing_device, actual.size(),
                                               cudaMemcpyDeviceToHost, stream.get()));
            MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
            CHECK(actual == expected);
          }
}

TEST_CASE("Semantic compositing preserves transparent alpha while opaque callers keep their pixels",
          "[raster][cuda][composite]") {
  REQUIRE(test::checked_cuda_device_count() > 0);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  test::ScopedTestStream stream;

  struct Planes {
    std::array<std::uint8_t, 20> base{9, 8,   7, 0, 100, 0,   0, 128, 100, 0,
                                      0, 255, 9, 8, 7,   128, 9, 8,   7,   128};
    std::array<std::uint8_t, 20> over{0, 100, 0, 128, 0, 100, 0, 128, 0, 100,
                                      0, 128, 2, 3,   4, 0,   2, 3,   4, 255};
  } input;

  auto drawing_device = test::allocate_cuda_test_object<Planes>();
  const auto draw = [&](bool preserve) {
    auto* bytes = upload_overlay_input(drawing_device.get(), input, stream.get());
    REQUIRE(raster::composite_rgba({.base_rgba = {bytes, 20, 5, 1},
                                    .overlay_rgba = {bytes + offsetof(Planes, over), 20, 5, 1},
                                    .stream = {stream.get()},
                                    .preserve_alpha = preserve}) == cudaSuccess);
    Planes result;
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(&result, drawing_device.get(), sizeof(result),
                                       cudaMemcpyDeviceToHost, stream.get()));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    return result.base;
  };
  CHECK(draw(true) == std::array<std::uint8_t, 20>{0, 100, 0, 128, 33, 66,  0, 191, 49, 50,
                                                   0, 255, 9, 8,   7,  128, 2, 3,   4,  255});
  CHECK(draw(false) == std::array<std::uint8_t, 20>{4, 54,  3, 255, 49, 50,  0, 255, 49, 50,
                                                    0, 255, 9, 8,   7,  128, 2, 3,   4,  255});
}

TEST_CASE(
    "Accumulated semantic alpha keeps clean bytes and bounds two-stage composite quantization",
    "[raster][cuda][alpha]") {
  REQUIRE(test::checked_cuda_device_count() > 0);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  test::ScopedTestStream stream;
  constexpr std::array<std::uint8_t, 9> alphas{0, 1, 2, 64, 115, 127, 128, 254, 255};
  constexpr std::array<std::array<std::uint8_t, 3>, 4> colors{
    {{255, 0, 0}, {0, 255, 255}, {255, 255, 255}, {1, 2, 3}}};
  constexpr std::size_t count = alphas.size() * alphas.size() * colors.size();
  using Pixels = std::array<std::uint8_t, count * 4>;

  struct Planes {
    Pixels clean{}, first{}, second{}, prior{}, semantic{}, accumulated{};
  } input;

  for (std::size_t color = 0; color < colors.size(); ++color)
    for (std::size_t first = 0; first < alphas.size(); ++first)
      for (std::size_t second = 0; second < alphas.size(); ++second) {
        const auto offset = ((color * alphas.size() + first) * alphas.size() + second) * 4;
        for (std::size_t channel = 0; channel < 3; ++channel) {
          input.clean[offset + channel] = std::array<std::uint8_t, 3>{16, 24, 96}[channel];
          input.first[offset + channel] = colors[color][channel];
          input.second[offset + channel] = std::array<std::uint8_t, 3>{0, 100, 0}[channel];
        }
        input.clean[offset + 3] = 255;
        input.first[offset + 3] = alphas[first];
        input.second[offset + 3] = alphas[second];
      }
  input.prior = input.clean;
  input.semantic = input.first;
  auto storage = test::allocate_cuda_test_object<Planes>();
  auto* base = upload_overlay_input(storage.get(), input, stream.get());
  const auto layer = [&](std::size_t destination, std::size_t overlay, bool preserve = false) {
    REQUIRE(raster::composite_rgba({.base_rgba = {base + destination, count * 4, count, 1},
                                    .overlay_rgba = {base + overlay, count * 4, count, 1},
                                    .stream = {stream.get()},
                                    .preserve_alpha = preserve}) == cudaSuccess);
  };
  // The original opaque API performs the two successive byte-rounding steps.
  layer(offsetof(Planes, prior), offsetof(Planes, first));
  layer(offsetof(Planes, prior), offsetof(Planes, second));
  layer(offsetof(Planes, semantic), offsetof(Planes, second), true);
  REQUIRE(raster::finalize_rgba(
              {.clean = {base + offsetof(Planes, clean), count * 4, count, 1},
               .semantic = {base + offsetof(Planes, semantic), count * 4, count, 1},
               .destination = {base + offsetof(Planes, accumulated), count * 4, count, 1},
               .stream = {stream.get()}}) == cudaSuccess);
  Planes result;
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(&result, storage.get(), sizeof(result), cudaMemcpyDeviceToHost,
                                     stream.get()));
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
  CHECK(result.clean == input.clean);
  unsigned maximum = 0;
  for (std::size_t pixel = 0; pixel < count; ++pixel) {
    const auto first = input.first[pixel * 4 + 3], second = input.second[pixel * 4 + 3];
    CHECK(result.accumulated[pixel * 4 + 3] == 255);
    for (std::size_t channel = 0; channel < 3; ++channel) {
      const auto before = static_cast<int>(result.prior[pixel * 4 + channel]),
                 after = static_cast<int>(result.accumulated[pixel * 4 + channel]);
      const auto delta = static_cast<unsigned>(before > after ? before - after : after - before);
      maximum = std::max(maximum, delta);
      if (first == 0 || second == 0 || first == 255 || second == 255)
        CHECK(delta == 0);
    }
  }
  CAPTURE(maximum);
  CHECK(maximum <= 3);  // Includes accumulated RGB/alpha and final RGBA8 truncation.
  constexpr auto overlap =
      (4U * alphas.size() + 6U) * 4U;  // Live's 115-alpha mask, then 128-alpha manual overlay.
  CHECK(result.prior[overlap] == 61);
  CHECK(result.prior[overlap + 2] == 25);
  CHECK(result.accumulated[overlap] == 60);
  CHECK(result.accumulated[overlap + 2] == 26);
}

TEST_CASE(
    "Shared skeleton projection keeps confidence visibility and covariance in source coordinates",
    "[raster][keypoints]") {
  const catalog::ClassKeypointSchema schema{
    {"left", "right", "missing"}, {{0, 1}, {1, 2}}, {1, 0, 2}, {.1, .1, .1}};
  const std::array samples{raster::SkeletonSample{2.25F, 3.75F, .5F, {4, 0, 9}},
                           raster::SkeletonSample{8, 5, .49F, {1, 0, 1}},
                           raster::SkeletonSample{20, 20, 1, {}}};
  std::vector<std::uint32_t> words;
  const auto predicted = raster::append_skeleton_projection(
      words, schema, [&](std::size_t joint) { return samples[joint]; }, {}, {2, 3, 1, -1});
  CHECK(words[predicted.points] == 6);
  CHECK(words[predicted.points + 1] == 10);
  CHECK(predicted.edge_count == 0);
  CHECK(predicted.uncertainty_point_count == 16);
  CHECK(words[predicted.uncertainty_points] == 10);
  const std::array visibility{catalog::KeypointVisibility::Visible,
                              catalog::KeypointVisibility::Occluded,
                              catalog::KeypointVisibility::Unannotated};
  const auto truth = raster::append_skeleton_projection(
      words, schema, [&](std::size_t joint) { return samples[joint]; }, visibility);
  CHECK(truth.edge_count == 1);
  CHECK(words[truth.edges] == 0);
  CHECK(words[truth.edges + 1] == 1);
  CHECK(truth.uncertainty_point_count == 32);
  CHECK(static_cast<std::int32_t>(words[truth.points + 4]) < 0);
}

TEST_CASE("Shared skeleton projection retains each producer's half-pixel convention",
          "[raster][keypoints][boundary]") {
  const catalog::ClassKeypointSchema schema{{"a", "b", "c"}, {}, {0, 1, 2}, {.1, .1, .1}};
  const std::array samples{raster::SkeletonSample{.5F, -.5F, 1, {}},
                           raster::SkeletonSample{1.5F, -1.5F, 1, {}},
                           raster::SkeletonSample{2.5F, -2.5F, 1, {}}};
  std::vector<std::uint32_t> words;
  for (const auto rounding :
       {raster::SkeletonRounding::AwayFromZero, raster::SkeletonRounding::ToEven}) {
    words.clear();
    static_cast<void>(raster::append_skeleton_projection(
        words, schema, [&](std::size_t joint) { return samples[joint]; }, {}, {}, rounding));
    const std::array<std::int32_t, 6> expected =
        rounding == raster::SkeletonRounding::ToEven
            ? std::array<std::int32_t, 6>{0, 0, 2, -2, 2, -2}
            : std::array<std::int32_t, 6>{1, -1, 2, -2, 3, -3};
    REQUIRE(words.size() == expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index)
      CHECK(static_cast<std::int32_t>(words[index]) == expected[index]);
  }
}

TEST_CASE("Skeleton batches admit full catalog schemas without maximum-sized scratch",
          "[raster][skeleton][boundary]") {
  catalog::ClassKeypointSchema schema;
  for (std::size_t joint = 0; joint < catalog::kKeypointsPerClassCapacity; ++joint) {
    schema.names.push_back("joint-" + std::to_string(joint));
    schema.horizontal_flip.push_back(static_cast<catalog::JointIndex>(joint));
    schema.oks_sigmas.push_back(.1);
  }
  for (std::size_t edge = 0; edge < catalog::kSkeletonEdgeCapacity; ++edge)
    schema.skeleton.push_back(
        {static_cast<catalog::JointIndex>(edge % 256),
         static_cast<catalog::JointIndex>((edge % 256 + 1 + edge / 256) % 256)});
  std::vector<std::uint32_t> words;
  constexpr std::size_t candidates = 500;
  for (std::size_t index = 0; index < candidates; ++index) {
    const auto projected = raster::append_skeleton_projection(words, schema, [](std::size_t joint) {
      return raster::SkeletonSample{float(joint), 16, 1, {4, 1, 4}};
    });
    CHECK(projected.point_count == 256);
    CHECK(projected.edge_count == 512);
    CHECK(projected.uncertainty_point_count == 256 * 16);
  }
  CHECK(words.size() == candidates * (256U * 66U + 512U * 2U));
  CHECK(words.size() * sizeof(std::uint32_t) > 32U * 1024U * 1024U);
  CHECK(words.capacity() < raster::kSkeletonProjectionWordCapacity);
  const auto capacity = words.capacity();
  words.clear();
  const auto projected = raster::append_skeleton_projection(words, schema, [](std::size_t joint) {
    return raster::SkeletonSample{float(joint), 16, 1, {}};
  });
  CHECK(projected.uncertainty_point_count == 0);
  CHECK(words.capacity() == capacity);
  const auto accepted = words;
  const auto check_rejected_schema = [&] {
    CHECK_THROWS_AS(raster::append_skeleton_projection(
                        words, schema, [](std::size_t) { return raster::SkeletonSample{}; }),
                    std::invalid_argument);
    CHECK(words == accepted);
  };
  schema.skeleton.push_back({0, 256});
  check_rejected_schema();
  schema.skeleton.pop_back();
  schema.skeleton.back().second = 256;
  check_rejected_schema();
}
