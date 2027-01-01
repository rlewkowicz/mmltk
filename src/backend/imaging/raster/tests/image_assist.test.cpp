#include "backend/imaging/raster/image_assist.h"
#include "backend/imaging/raster/training_sample_image.h"
#include "backend/data/sample_geometry.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_product_pool.h"
#include "frameworks/gpu/image/image_product_retirement.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/gpu/cuda_test_gate.h"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cuda_fp16.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <vector>

namespace {
namespace test = mmltk::testsupport;
namespace img = mmltk::backend::imaging;
namespace raster = img::raster;
namespace gpu = mmltk::frameworks::gpu;
using Rgb = std::array<std::uint8_t, 3>;
constexpr Rgb red{255, 0, 0}, blue{0, 0, 255}, black{};

struct Upload {
  std::uint8_t* pixels{};
  cudaEvent_t ready{};
  test::ScopedTestStream producer;
  std::vector<std::uint8_t> bytes;

  explicit Upload(std::size_t size = 0, std::uint8_t fill = 0) : bytes(size, fill) {}

  void upload() {
    MMLTK_REQUIRE_CUDA(cudaMalloc(reinterpret_cast<void**>(&pixels), bytes.size()));
    MMLTK_REQUIRE_CUDA(cudaMemcpy(pixels, bytes.data(), bytes.size(), cudaMemcpyHostToDevice));
  }

  raster::AssistInstance instance(unsigned width, unsigned height, std::array<float, 4> box) const {
    return {box,
            pixels,
            width * height,
            raster::AssistMaskFormat::Binary8,
            {width, height},
            {0, 0, width, height}};
  }

  raster::AssistRefinement target(unsigned width, unsigned height) const {
    const auto count = width * height;
    return {pixels + count, count, {0, 0, width, height}};
  }

  std::vector<std::uint8_t> read_preserving_source(std::size_t source_size) const {
    std::vector<std::uint8_t> result(bytes.size());
    MMLTK_REQUIRE_CUDA(cudaMemcpy(result.data(), pixels, result.size(), cudaMemcpyDeviceToHost));
    CHECK(std::equal(result.begin(), result.begin() + source_size, bytes.begin()));
    return result;
  }

  ~Upload() {
    if (ready)
      CUDA_ASSERT_OK(cudaEventDestroy(ready));
    if (pixels)
      CUDA_ASSERT_OK(cudaFree(pixels));
  }
};

struct Output {
  std::vector<std::uint8_t> rgba, mask;
  std::vector<float> evidence;
  std::shared_ptr<const void> masks;
};

struct Fixture {
  explicit Fixture(int device = 0)
      : gpu(gpu::test_support::selected_test_device(
            device, mmltk::common::system::NumaTopology::Capture())) {}

  gpu::test_support::IsolatedTestDevice gpu;
  raster::ImageAssistWorkspace workspace{gpu.context, 32ULL << 20U};
  raster::AssistFrame frame;
  raster::AssistImage source;
  std::weak_ptr<const void> source_allocation;

  void bind(unsigned width, unsigned height, const std::function<Rgb(unsigned, unsigned)>& color,
            raster::AssistPixelFormat format = raster::AssistPixelFormat::Bgr8,
            std::optional<img::VisualRegion> crop = {}) {
    gpu.context.Bind();
    const auto channels = format == raster::AssistPixelFormat::Rgba8 ? 4U : 3U;
    const auto pitch = width * channels + (channels == 3 ? 13 : 23);
    auto input = std::make_shared<Upload>();
    input->bytes.resize(pitch * height, 207);
    for (unsigned y = 0; y < height; ++y)
      for (unsigned x = 0; x < width; ++x) {
        const auto pixel = color(x, y);
        auto* target = input->bytes.data() + y * pitch + x * channels;
        target[0] = pixel[format == raster::AssistPixelFormat::Bgr8 ? 2 : 0];
        target[1] = pixel[1];
        target[2] = pixel[format == raster::AssistPixelFormat::Bgr8 ? 0 : 2];
      }
    MMLTK_REQUIRE_CUDA(cudaMalloc(reinterpret_cast<void**>(&input->pixels), input->bytes.size()));
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(input->pixels, input->bytes.data(), input->bytes.size(),
                                       cudaMemcpyHostToDevice, input->producer.get()));
    MMLTK_REQUIRE_CUDA(cudaEventCreateWithFlags(&input->ready, cudaEventDisableTiming));
    MMLTK_REQUIRE_CUDA(cudaEventRecord(input->ready, input->producer.get()));
    source_allocation = input;
    source = {input->pixels,
              pitch,
              input->bytes.size(),
              {width, height},
              crop.value_or(img::VisualRegion{0, 0, width, height}),
              format,
              gpu.context.device(),
              reinterpret_cast<std::uintptr_t>(input->ready),
              raster::AssistLease::Allocation(input)};
    frame = workspace.Bind(source);
  }

  template <class Result, class Run>
  void check_reuse(const Result& actual, Run&& run) {
    const auto capacity = workspace.device_capacity_bytes();
    const auto first = actual;
    run();
    CHECK(actual == first);
    CHECK(workspace.device_capacity_bytes() == capacity);
  }

  bool eligible(std::span<const raster::AssistLayer> layers, std::size_t layer, unsigned x,
                unsigned y) {
    raster::AssistSeedQuery click{layer, x, y};
    REQUIRE(workspace.Evaluate(frame, layers, {}, {}, {}, {.seed = &click}));
    return click.eligible;
  }

  Output evaluate(std::span<const raster::AssistLayer> layers, raster::AssistPreview preview,
                  std::span<const raster::AssistInstance> candidates = {},
                  std::shared_ptr<const void> masks = {}, raster::AssistSeedQuery* click = nullptr,
                  raster::AssistCompactSelection* compact = nullptr,
                  std::span<raster::AssistRefinement> refinements = {}) {
    auto out = std::make_shared<Output>();
    const auto n = source.crop.width * source.crop.height;
    if (preview.heatmap || preview.black_white)
      out->rgba.resize(n * 4U);
    if (preview.selection)
      out->mask.resize(n);
    out->evidence.resize(candidates.size(), 42);
    out->masks = std::move(masks);
    const auto receive = [&](raster::AssistDeviceResult result, std::uintptr_t stream) {
      REQUIRE(result.extent == img::VisualExtent{source.crop.width, source.crop.height});
      const auto copy = [&](auto source_bytes, auto& destination) {
        if (!destination.empty())
          MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(destination.data(), source_bytes, destination.size(),
                                             cudaMemcpyDeviceToHost,
                                             reinterpret_cast<cudaStream_t>(stream)));
      };
      copy(result.heatmap_rgba, out->rgba);
      copy(result.selection, out->mask);
    };
    REQUIRE(workspace.Evaluate(frame, layers, candidates, out->evidence, preview,
                               {.custody = raster::AssistLease::Allocation(out),
                                .seed = click,
                                .compact_selection = compact,
                                .refinements = refinements},
                               receive));
    workspace.Wait();
    return std::move(*out);
  }
};

struct MaskRefinement {
  std::shared_ptr<Upload> storage;
  std::array<raster::AssistInstance, 1> instances;
  std::array<raster::AssistRefinement, 1> targets;

  MaskRefinement(unsigned width, unsigned height, std::array<float, 4> bounds,
                 const auto& foreground)
      : storage(std::make_shared<Upload>(2 * width * height)) {
    for (unsigned y = 0; y < height; ++y)
      for (unsigned x = 0; x < width; ++x)
        storage->bytes[y * width + x] = foreground(x, y) ? 255 : 0;
    upload(width, height, bounds);
  }

  MaskRefinement(unsigned width, unsigned height, std::shared_ptr<Upload> seed)
      : storage(std::move(seed)) {
    upload(width, height, {0, 0, float(width), float(height)});
  }

  void upload(unsigned width, unsigned height, std::array<float, 4> bounds) {
    REQUIRE(storage->bytes.size() == 2 * width * height);
    storage->upload();
    instances = {storage->instance(width, height, bounds)};
    targets = {storage->target(width, height)};
  }

  static MaskRefinement square() {
    return {8, 8, {2, 2, 6, 6}, [](auto x, auto y) {
              return x >= 2 && x < 6 && y >= 2 && y < 6 && !(x == 3 && y == 3);
            }};
  }

  float evaluate(Fixture& fixture, std::span<const raster::AssistLayer> layers,
                 raster::AssistPreview preview = {},
                 const raster::ImageAssistWorkspace::Consumer& receive = {}) {
    std::array<float, 1> evidence{42.F};
    REQUIRE(fixture.workspace.Evaluate(
        fixture.frame, layers, instances, evidence, preview,
        {.custody = raster::AssistLease::Allocation(storage), .refinements = targets}, receive));
    return evidence.front();
  }

  std::vector<std::uint8_t> run(Fixture& fixture, std::span<const raster::AssistLayer> layers) {
    evaluate(fixture, layers);
    return storage->read_preserving_source(storage->bytes.size() / 2);
  }

  void refine_only(Fixture& fixture, std::span<const raster::AssistLayer> layers,
                   std::span<std::uint8_t> actual, raster::AssistPreview preview = {},
                   const raster::ImageAssistWorkspace::Consumer& receive = {}) {
    const auto evidence = evaluate(fixture, layers, preview, receive);
    fixture.workspace.Wait();
    CHECK(evidence == 0.F);
    REQUIRE(actual.size() == targets[0].mask_bytes);
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(actual.data(), targets[0].mask, actual.size(), cudaMemcpyDeviceToHost));
  }

  void check_cleanup(Fixture& fixture, img::ImageAssistRecipe recipe,
                     std::span<const std::uint8_t> expected,
                     std::optional<img::VisualRegion> domain = {}) {
    recipe.color.enabled = false;
    const std::array refine{raster::AssistLayer{
      .recipe = &recipe, .domain = domain, .mask_operation = img::AssistMaskOperation::Add}};
    const auto result = run(fixture, refine);
    REQUIRE(result.size() == expected.size() * 2);
    CHECK(std::equal(expected.begin(), expected.end(), result.begin() + expected.size()));
  }
};

img::ImageAssistRecipe red_recipe() {
  img::ImageAssistRecipe recipe;
  recipe.color.enabled = true;
  recipe.color.swatch = {0, 1, 1};
  return recipe;
}

raster::AssistInstance pixel(unsigned x, unsigned y) {
  return {{float(x), float(y), float(x + 1), float(y + 1)}};
}

constexpr raster::AssistPreview selected{.layer = 0, .selection = true};
}  // namespace

// CLEANUP-IGNORE: Independent test admission and frame binding use the existing fixture; each scenario exercises a different mask contract.
TEST_CASE("assist layer visibility and detection scopes preserve independent model influence",
          "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  f.bind(8, 8, [](auto, auto) { return red; });
  auto recipe = red_recipe();
  std::array instances{raster::AssistInstance{{2, 2, 6, 6}}};
  std::array layers{raster::AssistLayer{&recipe}};
  layers[0].detections = instances;
  auto visible = f.evaluate(layers, {.heatmap = true}, instances);
  CHECK(visible.evidence[0] == 1.F);
  CHECK(visible.rgba[(3 * 8 + 3) * 4 + 3] == 255);
  CHECK(visible.rgba[3] == 0);
  layers[0].visible = false;
  const auto hidden = f.evaluate(layers, {.heatmap = true}, instances);
  CHECK(hidden.evidence == visible.evidence);
  for (std::size_t i = 3; i < hidden.rgba.size(); i += 4)
    CHECK(hidden.rgba[i] == 0);
  layers[0].visible = true;
  layers[0].inverted = true;
  layers[0].detections = std::span<const raster::AssistInstance>{};
  const auto empty = f.evaluate(layers, selected, instances);
  CHECK(std::ranges::all_of(empty.mask, [](auto v) { return v == 0; }));
  CHECK(empty.evidence[0] == 0.F);
  layers[0].inverted = false;
  layers[0].detections = instances;
  recipe.connected = true;
  recipe.seeds = {{img::AssistSeedOperation::Add, 3, 3}};
  CHECK(f.evaluate(layers, selected).mask[3 * 8 + 3] == 255);
  instances[0].box = {4, 4, 8, 8};
  CHECK(f.evaluate(layers, selected).mask[3 * 8 + 3] == 0);
  layers[0].detections.reset();
  CHECK(f.evaluate(layers, selected).mask[3 * 8 + 3] == 255);
}

// CLEANUP-IGNORE: Independent test admission and frame binding use the existing fixture; each scenario exercises a different mask contract.
TEST_CASE("mask stacking cuts lower masks at covered pixels and retains equal-order overlap",
          "[raster][assist][cuda][occlusion]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  f.bind(8, 8, [](auto, auto) { return red; });
  const auto count = GENERATE(3U, 17U, 33U);
  auto storage = std::make_shared<Upload>(count * 64, 255);
  for (unsigned i = 0; i < count; ++i)
    for (unsigned y = 0; y < 8; ++y)
      for (unsigned x = 0; x < 8; ++x) {
        if (i % 3 == 1)
          storage->bytes[i * 64 + y * 8 + x] =
              x >= 2 && x < 6 && y >= 2 && y < 6 && !(x == 3 && y == 3) ? 255 : 0;
        if (i % 3 == 2)
          storage->bytes[i * 64 + y * 8 + x] = x >= 4 && y >= 4 ? 255 : 0;
      }
  storage->upload();
  std::vector<raster::AssistMaskOcclusion> masks(count);
  for (unsigned i = 0; i < masks.size(); ++i)
    masks[i] = {{storage->pixels + i * 64, 64, {0, 0, 8, 8}}, i % 3, true};
  bool cancelled{};
  SECTION("front shapes cut holes through every lower class") {
  }
  SECTION("the back level preserves overlap") {
    for (auto& m : masks)
      m.order = 0;
  }
  SECTION("equal front levels preserve each other") {
    masks[1].order = 2;
  }
  SECTION("a rejected detection does not cut lower masks") {
    masks[1].occludes = false;
  }
  SECTION("an unallocated target leaves neighboring bounds intact") {
    masks.back().mask.mask = nullptr;
    masks.back().occludes = false;
  }
  SECTION("cancellation leaves every mask untouched") {
    cancelled = true;
  }
  std::stop_source stop;
  if (cancelled)
    stop.request_stop();
  REQUIRE(f.workspace.Occlude(f.frame, masks, raster::AssistLease::Allocation(storage),
                              stop.get_token()) == !cancelled);
  std::vector<std::uint8_t> result(count * 64);
  MMLTK_REQUIRE_CUDA(
      cudaMemcpy(result.data(), storage->pixels, result.size(), cudaMemcpyDeviceToHost));
  for (std::size_t m = 0; m < masks.size(); ++m) {
    unsigned left = 8, top = 8, right = 0, bottom = 0;
    for (unsigned p = 0; p < 64; ++p) {
      bool expected = storage->bytes[m * 64 + p] != 0;
      if (!cancelled && masks[m].mask.mask)
        for (std::size_t front = 0; front < masks.size(); ++front)
          if (masks[front].occludes && masks[front].order > masks[m].order &&
              storage->bytes[front * 64 + p])
            expected = false;
      CHECK((result[m * 64 + p] != 0) == expected);
      if (expected) {
        left = std::min(left, p % 8);
        top = std::min(top, p / 8);
        right = std::max(right, p % 8 + 1);
        bottom = std::max(bottom, p / 8 + 1);
      }
    }
    if (!cancelled && masks[m].mask.mask)
      CHECK(
          masks[m].mask.bounds ==
          (right ? img::VisualRegion{left, top, right - left, bottom - top} : img::VisualRegion{}));
  }
  if (!cancelled) {
    const auto capacity = f.workspace.device_capacity_bytes();
    REQUIRE(f.workspace.Occlude(f.frame, masks, raster::AssistLease::Allocation(storage)));
    CHECK(f.workspace.device_capacity_bytes() == capacity);
  }
}

TEST_CASE(
    "ordered mask refinement starts from retained detection support and returns fitted bounds",
    "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  f.bind(8, 8, [](auto x, auto) { return x < 4 ? red : blue; });
  auto mask = MaskRefinement::square();
  auto& [storage, instances, targets] = mask;
  img::ImageAssistRecipe close;
  close.morphology = img::AssistMorphology::Close;
  close.radius = 1;
  auto color = red_recipe();
  std::array layers{raster::AssistLayer{&close, {}, 0}, raster::AssistLayer{&color, {}, 1}};
  layers[0].mask_operation = img::AssistMaskOperation::Replace;
  layers[1].mask_operation = img::AssistMaskOperation::Intersect;
  SECTION("gap fill then keep color fits the box") {
  }
  SECTION("subtraction preserves the other half") {
    layers[1].mask_operation = img::AssistMaskOperation::Subtract;
  }
  SECTION("hidden layers still refine") {
    layers[1].visible = false;
  }
  SECTION("full subtraction removes the detection") {
    color.color.outer_minus = color.color.core_minus = {360, 1, 1};
    color.color.outer_plus = color.color.core_plus = {360, 1, 1};
    layers[1].mask_operation = img::AssistMaskOperation::Subtract;
  }
  SECTION("addition extends a mask without changing the source") {
    layers[1].mask_operation = img::AssistMaskOperation::Add;
  }
  const auto result = mask.run(f, layers);
  const bool subtract = layers[1].mask_operation == img::AssistMaskOperation::Subtract;
  const bool add = layers[1].mask_operation == img::AssistMaskOperation::Add;
  const bool all = color.color.core_minus.hue == 360;
  for (unsigned y = 0; y < 8; ++y)
    for (unsigned x = 0; x < 8; ++x) {
      const bool original = x >= 2 && x < 6 && y >= 2 && y < 6;
      const bool selection = all || x < 4;
      const bool expected = add        ? original || selection
                            : subtract ? original && !selection
                                       : original && selection;
      CHECK((result[64 + y * 8 + x] != 0) == expected);
    }
  CHECK(targets[0].bounds == (add        ? img::VisualRegion{0, 0, 6, 8}
                              : subtract ? all ? img::VisualRegion{} : img::VisualRegion{4, 2, 2, 4}
                                         : img::VisualRegion{2, 2, 2, 4}));
}

// CLEANUP-IGNORE: Independent test admission and frame binding use the existing fixture; each scenario exercises a different mask contract.
TEST_CASE("mask cutoff retains only region pixels and fits the surviving box",
          "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  f.bind(8, 8, [](auto, auto) { return red; });
  auto mask = MaskRefinement::square();
  auto& [storage, instances, targets] = mask;
  img::ImageAssistRecipe recipe;
  std::vector<img::VisualRegion> regions{{4, 1, 3, 6}};
  std::vector<raster::AssistLayer> layers;
  bool disjoint = false;
  SECTION("layer cutoff alone clips without adding region pixels") {
    layers.push_back({.recipe = &recipe,
                      .domain = regions.front(),
                      .mask_operation = img::AssistMaskOperation::Add,
                      .clip_to_domain = true});
  }
  SECTION("disjoint layer preserves unrelated masks") {
    disjoint = true;
    layers.push_back({.recipe = &recipe,
                      .domain = img::VisualRegion{0, 0, 1, 1},
                      .mask_operation = img::AssistMaskOperation::Add,
                      .clip_to_domain = true});
  }
  SECTION("allowed region union retains gaps") {
    regions = {{2, 2, 1, 4}, {5, 2, 1, 4}};
  }
  SECTION("no remaining pixels has no fitted box") {
    regions = {{6, 6, 2, 2}};
  }
  if (layers.empty())
    instances[0].clip_regions = regions;
  const auto result = mask.run(f, layers);
  unsigned left = 8, top = 8, right = 0, bottom = 0;
  for (unsigned y = 0; y < 8; ++y)
    for (unsigned x = 0; x < 8; ++x) {
      const bool inside = disjoint || std::ranges::any_of(regions, [&](auto r) {
                            return x >= r.x && y >= r.y && x - r.x < r.width && y - r.y < r.height;
                          });
      const bool kept = storage->bytes[y * 8 + x] && inside;
      CHECK((result[64 + y * 8 + x] != 0) == kept);
      if (kept) {
        left = std::min(left, x);
        top = std::min(top, y);
        right = std::max(right, x + 1);
        bottom = std::max(bottom, y + 1);
      }
    }
  CHECK(targets[0].bounds ==
        (right ? img::VisualRegion{left, top, right - left, bottom - top} : img::VisualRegion{}));
  CHECK(targets[0].clipped == !disjoint);
}

TEST_CASE("full resolution mask cleanup preserves source pixels and scoped geometry",
          "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  constexpr unsigned side = 24, count = side * side;
  const auto foreground = [](unsigned x, unsigned y) {
    return (x >= 5 && x <= 15 && y >= 5 && y <= 15 && !(x == 10 && y == 10)) ||
           (x == 20 && y == 20);
  };
  f.bind(side, side, [&](auto x, auto y) { return foreground(x, y) ? red : black; });
  MaskRefinement mask{side, side, {5, 5, 21, 21}, foreground};
  img::ImageAssistRecipe recipe;
  raster::AssistLayer layer{.recipe = &recipe, .mask_operation = img::AssistMaskOperation::Add};
  bool scoped = false;
  SECTION("largest component removes isolated pixels") {
    recipe.remove_islands = true;
  }
  SECTION("island count retains two components") {
    recipe.remove_islands = true;
    recipe.maximum_islands = 2;
  }
  SECTION("minimum island area rejects a small component below the count limit") {
    recipe.remove_islands = true;
    recipe.maximum_islands = 2;
    recipe.minimum_island_area = 2;
  }
  SECTION("enclosed holes are filled without filling the exterior") {
    recipe.fill_holes = true;
  }
  SECTION("Gaussian contour smoothing keeps the original resolution") {
    recipe.smooth_mask = true;
    recipe.contour_radius = 2;
  }
  SECTION("lower density retains more of the smoothed contour") {
    recipe.smooth_mask = true;
    recipe.contour_radius = 2;
    recipe.density_threshold = .25F;
  }
  SECTION("cleanup outside the selected domain is preserved") {
    recipe.remove_islands = true;
    layer.domain = img::VisualRegion{3, 3, 14, 14};
    scoped = true;
  }
  SECTION("combined cleanup leaves one solid component") {
    recipe.remove_islands = recipe.fill_holes = true;
  }
  const auto run = [&] {
    const auto pixels = mask.run(f, std::span(&layer, 1));
    CHECK(pixels[count + 8 * side + 8] == 255);
    CHECK(pixels[count] == 0);
    const bool keep_island =
        !recipe.smooth_mask &&
        (!recipe.remove_islands || (recipe.maximum_islands > 1 && recipe.minimum_island_area == 1));
    CHECK((pixels[count + 20 * side + 20] != 0) == (scoped || keep_island));
    CHECK((pixels[count + 10 * side + 10] != 0) == (recipe.fill_holes || recipe.smooth_mask));
    if (recipe.smooth_mask)
      CHECK((pixels[count + 5 * side + 5] != 0) == (recipe.density_threshold < .5F));
    return pixels;
  };
  const auto first = run();
  const auto capacity = f.workspace.device_capacity_bytes();
  CHECK(run() == first);
  CHECK(f.workspace.device_capacity_bytes() == capacity);
  recipe.color = red_recipe().color;
  layer.mask_operation = img::AssistMaskOperation::None;
  raster::AssistCompactSelection compact{count, {}};
  const auto selection = f.evaluate(std::span(&layer, 1), selected, {}, {}, nullptr, &compact);
  CHECK(selection.mask[8 * side + 8] == 255);
  CHECK(selection.mask[0] == 0);
  std::vector<std::uint8_t> restored(count);
  for (const auto span : compact.runs)
    std::fill_n(restored.begin() + span.start, span.length, 255);
  CHECK(restored == selection.mask);
}

TEST_CASE("minimum segment width removes thin branches before island ranking and band selection",
          "[raster][assist][width][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  constexpr unsigned width = 29, height = 19, count = width * height;
  // Known thicknesses for a solid body, spurs, a bridged island and a corner fragment.
  const auto thickness = [](unsigned x, unsigned y) {
    if (x >= 4 && x <= 13 && y >= 5 && y <= 14)
      return 10U;
    if (x == 7 && y < 5)
      return 1U;
    if (x < 4 && y >= 7 && y <= 8)
      return 2U;
    if (x >= 9 && x <= 10 && y > 14)
      return 2U;
    if (x >= 14 && x <= 21 && y >= 9 && y <= 11)
      return 3U;
    if (x >= 14 && x < 26 && y == 14)
      return 1U;
    if (x >= 26 && y >= 13 && y <= 15)
      return 3U;
    if (x >= 27 && y >= 17)
      return 2U;
    return 0U;
  };
  f.bind(width, height, [&](auto x, auto y) { return thickness(x, y) ? red : black; });
  MaskRefinement mask{width, height, {0, 0, width, height}, thickness};
  auto recipe = red_recipe();
  std::array layers{raster::AssistLayer{&recipe}};
  for (const auto minimum : {0U, 1U, 2U, 3U, 4U, 10U, 11U, 128U}) {
    CAPTURE(minimum);
    recipe.minimum_segment_width = static_cast<std::uint16_t>(minimum);
    std::vector<std::uint8_t> expected(count);
    for (unsigned i = 0; i < count; ++i)
      expected[i] = thickness(i % width, i / width) >= std::max(1U, minimum) ? 255 : 0;
    CHECK(f.evaluate(layers, selected).mask == expected);
    mask.check_cleanup(f, recipe, expected);
    if (minimum == 4)
      CHECK(mask.targets[0].bounds == img::VisualRegion{4, 5, 10, 10});
    if (minimum > 10)
      CHECK(mask.targets[0].bounds == img::VisualRegion{});
  }
  // The two columns in scope have no three-pixel support of their own.
  recipe.minimum_segment_width = 3;
  auto scoped =
      std::vector<std::uint8_t>(mask.storage->bytes.begin(), mask.storage->bytes.begin() + count);
  for (unsigned y = 5; y < 15; ++y)
    std::fill_n(scoped.begin() + y * width + 4, 2, 0);
  mask.check_cleanup(f, recipe, scoped, img::VisualRegion{4, 5, 2, 10});
  recipe.remove_islands = true;
  const auto ranked = f.evaluate(layers, selected);
  CHECK(ranked.mask[14 * width + 27] == 0);
  CHECK(ranked.mask[10 * width + 21] == 255);
  recipe.minimum_segment_width = 4;
  recipe.maximum_segment_width = 1;
  const auto band = f.evaluate(layers, selected);
  for (unsigned i = 0; i < count; ++i) {
    const unsigned x = i % width, y = i / width;
    const bool perimeter = thickness(x, y) == 10 && (x == 4 || x == 13 || y == 5 || y == 14);
    CHECK((band.mask[i] != 0) == perimeter);
  }
  mask.check_cleanup(f, recipe, band.mask);
}

TEST_CASE("segment width keeps the chosen side of closed and open contours",
          "[raster][assist][width][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  constexpr unsigned side = 27, count = side * side;
  for (const bool open : {false, true}) {
    const auto foreground = [open](unsigned x, unsigned y) {
      return x >= 4 && x <= 22 && y >= 4 && y <= 22 &&
             (x < 9 || x > 17 || y < 9 || (!open && y > 17));
    };
    f.bind(side, side, [&](auto x, auto y) { return foreground(x, y) ? red : black; });
    MaskRefinement mask{side, side, {4, 4, 23, 23}, foreground};
    auto recipe = red_recipe();
    std::array layers{raster::AssistLayer{&recipe}};
    for (const bool inside : {true, false}) {
      recipe.width_from_inside = inside;
      recipe.remove_islands = open;
      for (const auto width : {0U, 1U, 2U, 5U, 128U}) {
        CAPTURE(open, inside, width);
        recipe.maximum_segment_width = static_cast<std::uint16_t>(width);
        auto expected = std::vector<std::uint8_t>(mask.storage->bytes.begin(),
                                                  mask.storage->bytes.begin() + count);
        if (width && width < 5) {
          for (unsigned i = 0; i < count; ++i) {
            const auto x = i % side, y = i / side;
            const bool inner =
                x >= 9 - width && x <= 17 + width && y >= 9 - width && (open || y <= 17 + width);
            const bool outer = x < 4 + width || x > 22 - width || y < 4 + width || y > 22 - width;
            if (!(inside ? inner : outer))
              expected[i] = 0;
          }
        }
        CHECK(f.evaluate(layers, selected).mask == expected);
        if (width != 2)
          continue;
        mask.check_cleanup(f, recipe, expected);
        const auto bounds = inside ? img::VisualRegion{7, 7, 13, open ? 16U : 13U}
                                   : img::VisualRegion{4, 4, 19, 19};
        CHECK(mask.targets[0].bounds == bounds);
      }
    }
  }
  // A round ring and a sideways opening also exercise the column scan.
  for (const bool open : {false, true}) {
    CAPTURE(open);
    f.bind(side, side, [open](int x, int y) {
      const int dx = x - 13, dy = y - 13, r2 = dx * dx + dy * dy;
      return r2 >= 16 && r2 <= 100 && !(open && dx >= 0 && dy * dy < 16) ? red : black;
    });
    auto recipe = red_recipe();
    recipe.maximum_segment_width = 2;
    recipe.width_from_inside = true;
    const std::array layers{raster::AssistLayer{&recipe}};
    const auto band = f.evaluate(layers, selected);
    for (unsigned x = 0; x < side; ++x) {
      const bool keep = x == 8 || x == 9 || (!open && (x == 17 || x == 18));
      CHECK(band.mask[13 * side + x] == (keep ? 255 : 0));
    }
    if (open) {
      CHECK(band.mask[9 * side + 20] == 255);
      CHECK(band.mask[8 * side + 20] == 255);
      CHECK(band.mask[7 * side + 20] == 0);
    } else {
      recipe.fill_holes = true;
      const auto filled = f.evaluate(layers, selected);
      CHECK(filled.mask[13 * side + 9] == 0);
      CHECK(filled.mask[13 * side + 3] == 255);
    }
  }
  // Unconnected bars are separate islands. Neither is the other's inner edge.
  f.bind(side, side, [](auto x, auto y) {
    return y > 3 && y < 23 && (x == 1 || (x >= 9 && x < 18)) ? red : black;
  });
  auto recipe = red_recipe();
  recipe.width_from_inside = true;
  recipe.maximum_segment_width = 1;
  const std::array layers{raster::AssistLayer{&recipe}};
  const auto result = f.evaluate(layers, selected);
  CHECK(result.mask[13 * side + 1] == 255);
  CHECK(result.mask[13 * side + 9] == 255);
  CHECK(result.mask[13 * side + 13] == 0);
  CHECK(result.mask[13 * side + 17] == 255);
}

TEST_CASE(
    "a width-filtered layer preview stays consistent when model masks enter and leave its region",
    "[raster][assist][width][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  constexpr unsigned side = 29;
  const auto foreground = [](unsigned x, unsigned y) {
    return x >= 4 && x < 25 && y >= 4 && y < 25 && (x < 10 || x >= 19 || y < 10 || y >= 19);
  };
  f.bind(side, side, [&](auto x, auto y) { return foreground(x, y) ? red : black; });
  auto recipe = red_recipe();
  recipe.maximum_segment_width = 2;
  recipe.width_from_inside = GENERATE(false, true);
  recipe.connected = GENERATE(false, true);
  if (recipe.connected)
    recipe.seeds.push_back({img::AssistSeedOperation::Add, 6, 14});
  const auto inverted = GENERATE(false, true);
  const std::array layers{raster::AssistLayer{
    .recipe = &recipe, .inverted = inverted, .mask_operation = img::AssistMaskOperation::Replace}};
  MaskRefinement detection{side, side, {4, 4, 25, 25}, foreground};
  const auto preview = f.evaluate(layers, selected).mask;
  REQUIRE(std::ranges::count(preview, 255) > 0);
  const auto with_detection = f.evaluate(layers, selected, detection.instances, detection.storage,
                                         nullptr, nullptr, detection.targets);
  CHECK(std::ranges::equal(with_detection.mask, preview));
  auto missing = detection.targets;
  missing.front().mask = nullptr;
  CHECK(std::ranges::equal(f.evaluate(layers, selected, detection.instances, detection.storage,
                                      nullptr, nullptr, missing)
                               .mask,
                           preview));
  CHECK(std::ranges::equal(f.evaluate(layers, selected).mask, preview));
  const auto result = detection.storage->read_preserving_source(side * side);
  CHECK(std::equal(preview.begin(), preview.end(), result.begin() + side * side));
  // A cleanup-only layer has no independent color or edge field. Its selected
  // preview should show the resulting detection mask that the cleanup produced.
  recipe.color.enabled = false;
  recipe.connected = false;
  recipe.seeds.clear();
  CHECK_FALSE(recipe.has_criteria());
  const auto cleanup = f.evaluate(layers, selected, detection.instances, detection.storage, nullptr,
                                  nullptr, detection.targets);
  const auto cleaned = detection.storage->read_preserving_source(side * side);
  REQUIRE(std::count(cleaned.begin() + side * side, cleaned.end(), 255) > 0);
  CHECK(std::equal(cleanup.mask.begin(), cleanup.mask.end(), cleaned.begin() + side * side));
}

TEST_CASE("closed wand boundaries and black white edges expose actual pixel support",
          "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  f.bind(24, 24, [](unsigned x, unsigned y) {
    return ((x >= 6 && x < 18 && y >= 6 && y < 18) || x < 3) ? red : black;
  });
  auto recipe = red_recipe();
  recipe.connected = recipe.closed_only = true;
  recipe.seeds = {{img::AssistSeedOperation::Add, 10, 10}, {img::AssistSeedOperation::Add, 1, 10}};
  std::array layers{raster::AssistLayer{&recipe}};
  CHECK(f.eligible(layers, 0, 10, 10));
  CHECK_FALSE(f.eligible(layers, 0, 1, 10));
  auto mask = f.evaluate(layers, selected).mask;
  CHECK(mask[10 * 24 + 10] == 255);
  CHECK(mask[10 * 24 + 1] == 0);
  recipe.closed_only = false;
  CHECK(f.eligible(layers, 0, 1, 10));
  CHECK(f.evaluate(layers, selected).mask[10 * 24 + 1] == 255);
  recipe.edge.algorithm = img::AssistEdgeAlgorithm::Canny;
  const auto edges =
      f.evaluate(layers, {.layer = 0, .selection = true, .edges = true, .black_white = true});
  REQUIRE(std::ranges::count(edges.mask, 255) > 0);
  for (std::size_t i = 0; i < edges.mask.size(); ++i) {
    CHECK(edges.rgba[i * 4] == edges.mask[i]);
    CHECK(edges.rgba[i * 4 + 1] == edges.mask[i]);
    CHECK(edges.rgba[i * 4 + 2] == edges.mask[i]);
    CHECK(edges.rgba[i * 4 + 3] == 255);
  }
  const auto capacity = f.workspace.device_capacity_bytes();
  recipe.remove_islands = recipe.fill_holes = recipe.smooth_mask = true;
  recipe.maximum_islands = 17;
  CHECK(f.evaluate(layers, {.layer = 0, .selection = true, .edges = true, .black_white = true})
            .rgba == edges.rgba);
  CHECK(f.workspace.device_capacity_bytes() == capacity);
}

TEST_CASE("hint fill follows source color and earlier mask layers within its domain",
          "[raster][assist][hint][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  constexpr unsigned width = 64, height = 48, count = width * height;
  const auto object = [](unsigned x, unsigned y) {
    return x >= 8 && x < 32 && y >= 8 && y < 32;
  };
  const auto second = [](unsigned x, unsigned y) {
    return x >= 40 && x < 56 && y >= 8 && y < 32;
  };
  f.bind(width, height, [&](auto x, auto y) { return object(x, y) || second(x, y) ? red : blue; });
  auto storage = std::make_shared<Upload>(count * 2, 0);
  for (unsigned y = 16; y < 24; ++y)
    for (unsigned x = 16; x < 24; ++x)
      storage->bytes[y * width + x] = 255;
  storage->bytes[5 * width + 5] = 255;  // A small color outlier must not move the fill reference.
  storage->bytes[18 * width + 44] = 255;
  img::ImageAssistRecipe recipe;
  recipe.hint.enabled = true;
  recipe.hint.growth = 32;
  raster::AssistLayer fill{.recipe = &recipe,
                           .mask_operation = img::AssistMaskOperation::Add,
                           .contributes_evidence = false};
  bool earlier = false, empty = false, limited = false;
  SECTION("dominant connected component rejects detached hints and color outliers") {
  }
  SECTION("all hint-connected shapes can be kept") {
    recipe.hint.dominant_component = false;
  }
  SECTION("a smaller domain bounds the fill") {
    fill.domain = img::VisualRegion{12, 12, 16, 16};
    fill.clip_to_domain = true;
  }
  SECTION("maximum growth remains a hard limit") {
    recipe.hint.growth = 2;
    limited = true;
  }
  SECTION("cleanup cannot cross the color boundary") {
    recipe.smooth_mask = recipe.fill_holes = true;
    recipe.density_threshold = .2F;
  }
  SECTION("no hint produces no invented mask") {
    empty = true;
  }
  SECTION("a preceding color layer supplies the hint without a model") {
    earlier = true;
  }
  if (empty || earlier)
    std::fill(storage->bytes.begin(), storage->bytes.end(), 0);
  MaskRefinement mask(width, height, std::move(storage));
  if (earlier)
    mask.instances[0] = {};
  auto base = red_recipe();
  std::array layers{raster::AssistLayer{.recipe = earlier ? &base : nullptr,
                                        .domain = img::VisualRegion{16, 16, 8, 8},
                                        .mask_operation = img::AssistMaskOperation::Add,
                                        .contributes_evidence = false},
                    fill};
  std::vector<std::uint8_t> preview(count), actual(count);
  const auto run = [&] {
    mask.refine_only(
        f, layers, actual, {.layer = 1, .selection = true}, [&](auto result, auto stream) {
          test::require_condition(
              cudaMemcpyAsync(preview.data(), result.selection, count, cudaMemcpyDeviceToHost,
                              reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess,
              "hint preview copy failed");
        });
  };
  run();
  CHECK(preview == actual);
  for (unsigned y = 0; y < height; ++y)
    for (unsigned x = 0; x < width; ++x) {
      bool expected = !empty && (object(x, y) || (!recipe.hint.dominant_component && second(x, y)));
      if (fill.domain)
        expected &= x >= 12 && x < 28 && y >= 12 && y < 28;
      if (limited)
        expected &= x >= 14 && x < 26 && y >= 14 && y < 26;
      CHECK((actual[y * width + x] != 0) == expected);
    }
  f.check_reuse(actual, run);
}

TEST_CASE("ordered pixel islands connect to prior masks and independent suppression groups",
          "[raster][assist][touching][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  constexpr unsigned width = 32, height = 24, count = width * height;
  const auto island = [](unsigned x, unsigned y) {
    return y >= 8 && y < 16 && ((x >= 8 && x < 16) || (x >= 24 && x < 28));
  };
  f.bind(width, height, [&](auto x, auto y) { return island(x, y) ? red : blue; });
  auto recipe = red_recipe();
  auto anchor_recipe = red_recipe();
  anchor_recipe.color.swatch = {240, 1, 1};
  bool suppress = false, earlier = false, seed = true, touching = true, diagonal = false,
       eight = false;
  SECTION("addition retains a whole island touching the model") {
  }
  SECTION("a preceding layer supplies the positive mask") {
    earlier = true;
  }
  SECTION("suppression extends only prior suppression") {
    suppress = true;
  }
  SECTION("a detection alone cannot seed a suppression group") {
    suppress = true;
    seed = false;
  }
  SECTION("no mask cannot seed an addition") {
    seed = false;
  }
  SECTION("the option can be disabled") {
    touching = false;
    seed = false;
  }
  SECTION("four neighbors reject diagonal contact") {
    diagonal = true;
  }
  SECTION("eight neighbors admit diagonal contact") {
    diagonal = eight = true;
  }
  recipe.connectivity = eight ? img::AssistConnectivity::Eight : img::AssistConnectivity::Four;
  auto storage = std::make_shared<Upload>(count * 2, 0);
  const unsigned anchor_x = 7, anchor_y = diagonal ? 7 : 10;
  if (suppress)
    std::fill_n(storage->bytes.begin(), count, 255);
  else if (seed && !earlier)
    storage->bytes[anchor_y * width + anchor_x] = 255;
  MaskRefinement mask(width, height, std::move(storage));
  const auto operation =
      suppress ? img::AssistMaskOperation::Subtract : img::AssistMaskOperation::Add;
  std::array layers{
    raster::AssistLayer{.recipe = seed && (earlier || suppress) ? &anchor_recipe : nullptr,
                        .domain = img::VisualRegion{anchor_x, anchor_y, 1, 1},
                        .signed_weight = suppress ? -1.F : 1.F,
                        .mask_operation = operation,
                        .contributes_evidence = false},
    raster::AssistLayer{.recipe = &recipe,
                        .domain = img::VisualRegion{4, 4, 26, 16},
                        .signed_weight = suppress ? -1.F : 1.F,
                        .mask_operation = operation,
                        .contributes_evidence = false,
                        .touching_mask_only = touching}};
  std::vector<std::uint8_t> preview(count), actual(count), rgba(count * 4);
  const auto run = [&] {
    mask.refine_only(f, layers, actual,
                     {.layer = 1, .heatmap = true, .selection = true, .suppression = suppress},
                     [&](auto result, auto stream) {
                       const auto cuda_stream = reinterpret_cast<cudaStream_t>(stream);
                       CUDA_ASSERT_OK(cudaMemcpyAsync(preview.data(), result.selection, count,
                                                      cudaMemcpyDeviceToHost, cuda_stream));
                       CUDA_ASSERT_OK(cudaMemcpyAsync(rgba.data(), result.heatmap_rgba, count * 4,
                                                      cudaMemcpyDeviceToHost, cuda_stream));
                     });
  };
  run();
  for (unsigned y = 0; y < height; ++y)
    for (unsigned x = 0; x < width; ++x) {
      const auto at = y * width + x;
      const bool selected = island(x, y) && (!touching || (seed && (!diagonal || eight) && x < 16));
      const bool anchor = seed && x == anchor_x && y == anchor_y;
      CHECK((preview[at] != 0) == selected);
      CHECK((actual[at] != 0) == (suppress ? !(selected || anchor) : selected || anchor));
      if (suppress)
        CHECK((rgba[at * 4 + 3] != 0) == (selected || anchor));
    }
  f.check_reuse(actual, run);
}

TEST_CASE("edge gaps close and region previews retain source coordinates with smaller scratch",
          "[raster][assist][edges][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto run = [](bool scoped, unsigned gap, bool fill_white = false) {
    Fixture f;
    f.bind(64, 64,
           [](unsigned x, unsigned y) { return y == 30 && (x < 28 || x > 32) ? red : black; });
    img::ImageAssistRecipe recipe;
    recipe.edge.algorithm = img::AssistEdgeAlgorithm::Sobel;
    recipe.edge.high = .02F;
    recipe.edge.gap_radius = static_cast<std::uint8_t>(gap);
    recipe.edge.fill_white = fill_white;
    raster::AssistLayer layer{&recipe};
    if (scoped)
      layer.domain = img::VisualRegion{20, 24, 24, 16};
    const auto result = f.evaluate(
        std::span{&layer, 1}, {.layer = 0, .selection = true, .edges = true, .black_white = true});
    return std::pair{result.mask, f.workspace.device_capacity_bytes()};
  };
  const auto [raw, full_bytes] = run(false, 0);
  const auto [scope, scope_bytes] = run(true, 0);
  CHECK(run(true, 0, true).first == scope);
  CHECK(scope_bytes < full_bytes);
  for (unsigned y = 0; y < 64; ++y)
    for (unsigned x = 0; x < 64; ++x)
      CHECK(scope[y * 64 + x] == (x >= 20 && x < 44 && y >= 24 && y < 40 ? raw[y * 64 + x] : 0));
  const auto [closed, closed_bytes] = run(true, 3);
  CHECK(raw[29 * 64 + 30] == 0);
  CHECK(closed[29 * 64 + 30] == 255);
  CHECK(closed_bytes >= scope_bytes);
}

// CLEANUP-IGNORE: This edge-boundary case shares dimensions with color-fill coverage but binds a different source and tests distinct selection semantics.
TEST_CASE("hint growth stops at edges and can require a closed boundary",
          "[raster][assist][hint][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  constexpr unsigned width = 64, height = 48, count = width * height;
  f.bind(width, height, [](unsigned x, unsigned) { return x < 32 ? red : blue; });
  auto storage = std::make_shared<Upload>(count * 2, 0);
  for (unsigned y = 20; y < 28; ++y)
    for (unsigned x = 16; x < 24; ++x)
      storage->bytes[y * width + x] = 255;
  img::ImageAssistRecipe recipe;
  recipe.hint = {.enabled = true, .color_tolerance = 1.F, .growth = 32};
  recipe.edge.algorithm = img::AssistEdgeAlgorithm::Sobel;
  recipe.edge.high = .02F;
  SECTION("edge barriers stop a permissive color fill") {
  }
  SECTION("the adjacent edge can be retained") {
    recipe.include_edges = true;
  }
  SECTION("an open component is rejected") {
    recipe.closed_only = true;
  }
  SECTION("white fill reverses the stopping boundary") {
    recipe.edge.fill_white = true;
    std::fill(storage->bytes.begin(), storage->bytes.end(), 0);
    storage->bytes[24 * width + 31] = 255;
  }
  MaskRefinement mask(width, height, std::move(storage));
  const std::array layers{raster::AssistLayer{.recipe = &recipe,
                                              .mask_operation = img::AssistMaskOperation::Replace,
                                              .contributes_evidence = false}};
  std::vector<std::uint8_t> actual(count);
  mask.refine_only(f, layers, actual);
  for (unsigned y = 0; y < height; ++y)
    for (unsigned x = 0; x < width; ++x) {
      const bool expected = recipe.edge.fill_white
                                ? (x == 31 || x == 32)
                                : !recipe.closed_only && x < (recipe.include_edges ? 32U : 31U);
      CHECK((actual[y * width + x] != 0) == expected);
    }
}

TEST_CASE("Assist updates enqueue independently of busy graphics",
          "[raster][assist][cuda][resources]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture f;
  f.bind(432, 432, [](auto, auto) { return red; });
  auto recipe = red_recipe();
  const std::array layers{raster::AssistLayer{&recipe}};
  (void)f.evaluate(layers, selected);
  const auto capacity = f.workspace.device_capacity_bytes();
  recipe.edge.algorithm =
      GENERATE(img::AssistEdgeAlgorithm::Bypass, img::AssistEdgeAlgorithm::Canny,
               img::AssistEdgeAlgorithm::Sobel, img::AssistEdgeAlgorithm::Scharr);
  CAPTURE(recipe.edge.algorithm);
  SECTION("edge algorithm changes") {
  }
  SECTION("hint fill and edge gap closing") {
    recipe.hint.enabled = true;
    recipe.edge.gap_radius = 3;
  }
  SECTION("edges with contour cleanup and feathering") {
    recipe.edge.smoothing = 2;
    recipe.remove_islands = recipe.fill_holes = recipe.smooth_mask = true;
    recipe.maximum_islands = 3;
    recipe.feather = 2;
    recipe.morphology = img::AssistMorphology::Close;
    recipe.radius = 2;
  }
  test::ScopedTestStream graphics;
  test::CudaTestGate gate;
  gate.hold(graphics.get());
  REQUIRE(cudaStreamQuery(graphics.get()) == cudaErrorNotReady);
  auto pending = test::launch_async([&] {
    return f.workspace.Evaluate(
        f.frame, layers, {}, {}, {.layer = 0, .heatmap = true, .selection = true},
        {.custody = f.source.custody}, [](auto result, auto) {
          test::require_condition(result.heatmap_rgba && result.selection,
                                  "assist outputs missing after scratch growth");
        });
  });
  const test::ScopedTestCleanup release([&] { gate.release(); });
  // Submission must not synchronize other streams. CUDA does not guarantee
  // simultaneous kernel residency, so completion follows release of the gate.
  CHECK(pending.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  CHECK(cudaStreamQuery(graphics.get()) == cudaErrorNotReady);
  gate.release();
  REQUIRE(pending.get());
  f.workspace.Wait();
  CHECK(f.workspace.device_capacity_bytes() > capacity);
}

TEST_CASE("compact Apply and training preserve the displayed layer's linear support",
          "[raster][assist][collection][cuda]") {
  namespace data = mmltk::backend::data;
  const int devices = test::checked_cuda_device_count();
  if (!devices)
    SKIP("no CUDA device available");
  Fixture f(devices - 1);
  constexpr unsigned width = 37, height = 3, pixels = width * height;
  const std::vector<data::RLEPair> sparse{{29, 12}, {72, 3}, {110, 1}};
  auto red_runs = sparse, expected = sparse;
  bool inverted = false;
  SECTION("disconnected selection crosses words and rows") {
  }
  SECTION("inverted support includes the gaps between components") {
    inverted = true;
    expected = {{0, 29}, {41, 31}, {75, 35}};
  }
  SECTION("full selection coalesces across the final partial word") {
    expected = red_runs = {{0, pixels}};
  }
  SECTION("empty selection fits a zero run limit") {
    expected.clear();
    red_runs.clear();
  }
  f.bind(width, height, [&](unsigned x, unsigned y) {
    const auto i = y * width + x;
    return std::ranges::any_of(
               red_runs, [=](auto run) { return i >= run.start && i - run.start < run.length; })
               ? red
               : blue;
  });
  const auto recipe = red_recipe();
  const std::array layers{raster::AssistLayer{&recipe, {}, 1, inverted}};
  const auto preview = f.evaluate(layers, selected);
  CHECK(f.workspace.device_capacity_bytes() == pixels);
  std::vector<std::uint8_t> dense(pixels);
  for (auto run : expected)
    std::fill_n(dense.begin() + run.start, run.length, 255);
  REQUIRE(preview.mask == dense);
  const auto same_runs = [](const auto& a, const auto& b) {
    return std::ranges::equal(std::as_bytes(std::span(a)), std::as_bytes(std::span(b)));
  };
  const std::vector<data::RLEPair> previous{{5, 1}};
  raster::AssistCompactSelection compact{expected.size(), previous};
  const raster::AssistPreview layer{.layer = 0};
  raster::ImageAssistWorkspace limited(f.gpu.context, pixels);
  const auto binding = limited.Bind(f.source);
  CHECK_THROWS_AS(limited.Evaluate(binding, layers, {}, {}, layer, {.compact_selection = &compact}),
                  std::length_error);
  CHECK(same_runs(compact.runs, previous));
  CHECK(limited.device_capacity_bytes() == 0);
  if (!expected.empty()) {
    --compact.maximum_runs;
    CHECK_THROWS_AS(
        f.workspace.Evaluate(f.frame, layers, {}, {}, layer, {.compact_selection = &compact}),
        std::length_error);
    CHECK(same_runs(compact.runs, previous));
    ++compact.maximum_runs;
  }
  REQUIRE(f.workspace.Evaluate(f.frame, layers, {}, {}, layer, {.compact_selection = &compact}));
  REQUIRE(same_runs(compact.runs, expected));
  using Plane = std::array<std::uint8_t, pixels>;
  auto plane = std::shared_ptr<Plane>(test::allocate_cuda_test_object<Plane>());
  auto custody = raster::AssistLease::Allocation(plane);
  const auto copy = [&](raster::AssistDeviceResult result, std::uintptr_t stream) {
    cudaPointerAttributes attributes{};
    MMLTK_REQUIRE_CUDA(cudaPointerGetAttributes(&attributes, result.selection));
    CHECK(attributes.device == f.gpu.context.device());
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(plane.get(), result.selection, pixels,
                                       cudaMemcpyDeviceToDevice,
                                       reinterpret_cast<cudaStream_t>(stream)));
  };
  REQUIRE(f.workspace.Evaluate(f.frame, layers, {}, {}, selected,
                               {.custody = custody, .compact_selection = &compact}, copy));
  const std::array masks{raster::AssistInstance{.mask = plane.get(),
                                                .mask_bytes = pixels,
                                                .mask_extent = {width, height},
                                                .placement = {0, 0, width, height}}};
  raster::TrainingSampleImage training(f.gpu.context);
  data::SampleGeometry geometry({width, height}, {width, height},
                                img::resample::ImageResizeMode::Stretch);
  const auto prepared = training.Prepare(f.source, geometry, masks, custody);
  REQUIRE(prepared.masks.size() == 1);
  REQUIRE(prepared.masks.front().has_value());
  CHECK(same_runs(*prepared.masks.front(), compact.runs));
  const auto detached =
      training.PrepareMasks(f.source, geometry, masks, custody, compact.runs.size());
  REQUIRE(detached.size() == 1);
  REQUIRE(detached.front());
  CHECK(same_runs(*detached.front(), compact.runs));
  if (!compact.runs.empty())
    CHECK_THROWS_AS(
        training.PrepareMasks(f.source, geometry, masks, custody, compact.runs.size() - 1),
        std::length_error);
  compact.runs = previous;
  std::stop_source cancel;
  const auto cancel_after_copy = [&](auto result, auto stream) {
    copy(result, stream);
    cancel.request_stop();
  };
  CHECK_FALSE(f.workspace.Evaluate(f.frame, layers, {}, {}, selected,
                                   {.custody = custody, .compact_selection = &compact},
                                   cancel_after_copy, cancel.get_token()));
  CHECK(same_runs(compact.runs, previous));
}

TEST_CASE("training mask preparation admits the last representable instance and frame runs",
          "[raster][collection][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  Fixture f;
  constexpr unsigned width = 512, height = 256, pixels = width * height;
  static_assert(pixels / 2 == UINT16_MAX + 1U);
  f.bind(width, height, [](unsigned, unsigned) { return black; });
  raster::TrainingSampleImage training(f.gpu.context);
  mmltk::backend::data::SampleGeometry geometry({width, height}, {width, height},
                                                img::resample::ImageResizeMode::Stretch);
  using Plane = std::array<std::uint8_t, pixels>;
  auto device = std::shared_ptr<Plane>(test::allocate_cuda_test_object<Plane>());
  const auto custody = raster::AssistLease::Allocation(device);
  std::vector<std::uint8_t> binary(pixels);
  for (unsigned i = 0; i < pixels; i += 2)
    binary[i] = 255;
  MMLTK_REQUIRE_CUDA(cudaMemcpy(device.get(), binary.data(), pixels, cudaMemcpyHostToDevice));
  const raster::AssistInstance mask{.mask = device.get(),
                                    .mask_bytes = pixels,
                                    .mask_extent = {width, height},
                                    .placement = {0, 0, width, height}};
  CHECK_THROWS_AS(training.Prepare(f.source, geometry, std::span(&mask, 1), custody),
                  std::length_error);
  MMLTK_REQUIRE_CUDA(cudaMemset(reinterpret_cast<std::uint8_t*>(device.get()) + pixels - 2, 0, 1));
  const auto frame_limit = raster::TrainingSampleImage::maximum_mask_runs;
  const auto remainder = static_cast<unsigned>(frame_limit % UINT16_MAX);
  REQUIRE(2 * (remainder + 1) <= width);
  std::vector<raster::AssistInstance> group(frame_limit / UINT16_MAX, mask);
  auto& tail = group.emplace_back(mask);
  tail.mask_extent = {2 * remainder, 1};
  tail.placement = {0, 0, 2 * remainder, 1};
  {
    const auto exact = training.Prepare(f.source, geometry, group, custody);
    REQUIRE(exact.masks.size() == group.size());
    REQUIRE(exact.masks.front().has_value());
    REQUIRE(exact.masks.back().has_value());
    CHECK(exact.masks.front()->size() == UINT16_MAX);
    CHECK(exact.masks.back()->size() == remainder);
  }
  tail.mask_extent.width += 2;
  tail.placement.width += 2;
  CHECK_THROWS_AS(training.Prepare(f.source, geometry, group, custody), std::length_error);
}

TEST_CASE(
    "clean pitch crop and asymmetric HSV support drive independent signed evidence and previews",
    "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  Fixture f;
  for (auto format : {raster::AssistPixelFormat::Bgr8, raster::AssistPixelFormat::Rgb8,
                      raster::AssistPixelFormat::Rgba8}) {
    const std::array colors{red, Rgb{255, 0, 51}, Rgb{255, 51, 0}, Rgb{120, 120, 120},
                            Rgb{0, 255, 255}};
    f.bind(
        9, 5,
        [&](unsigned x, unsigned y) { return y == 2 && x >= 2 && x < 7 ? colors[x - 2] : black; },
        format, img::VisualRegion{2, 2, 5, 2});
    const auto picked = f.workspace.Pick(f.frame, 1, 0);
    CHECK(picked.hue == Catch::Approx(348));
    auto recipe = red_recipe();
    recipe.color.core_minus.hue = 2;
    recipe.color.outer_minus.hue = 22;
    recipe.color.core_plus.hue = 8;
    recipe.color.outer_plus.hue = 20;
    const std::array instances{pixel(0, 0), pixel(1, 0), pixel(2, 0), pixel(3, 0), pixel(4, 0)};
    std::array layers{raster::AssistLayer{&recipe}};
    auto products = f.evaluate(layers, {.heatmap = true}, instances);
    CHECK(products.evidence[0] == 1.F);
    CHECK(products.evidence[1] == Catch::Approx(.5));
    CHECK(products.evidence[2] == Catch::Approx(2. / 3));
    CHECK(products.evidence[3] == 0.F);
    CHECK(products.evidence[4] == 0.F);
    CHECK(products.rgba[3] == 255);
    layers[0].signed_weight = -1;
    layers[0].inverted = true;
    layers[0].domain = img::VisualRegion{1, 0, 3, 1};
    raster::AssistCompactSelection compact{1, {}};
    products = f.evaluate(layers, {.layer = 0, .opacity = .5F, .heatmap = true, .selection = true},
                          instances, {}, nullptr, &compact);
    REQUIRE(compact.runs.size() == 1);
    CHECK(compact.runs.front().start == 1);
    CHECK(compact.runs.front().length == 3);
    CHECK(products.evidence[0] == 0.F);
    CHECK(products.evidence[1] == Catch::Approx(-.5));
    CHECK(products.evidence[2] == Catch::Approx(-1. / 3));
    CHECK(products.evidence[3] == -1.F);
    CHECK(products.evidence[4] == 0.F);
    CHECK(products.rgba[3 * 4 + 2] == 255);
    CHECK(products.rgba[3 * 4 + 3] == 128);
    CHECK(products.mask[0] == 0);
    CHECK(products.mask[3] == 255);
    CHECK(f.workspace.Pick(f.frame, 1, 0) == picked);
    auto neutral = red_recipe();
    neutral.color.swatch = f.workspace.Pick(f.frame, 3, 0);
    CHECK(neutral.color.swatch.saturation == 0.F);
    const auto gray = f.evaluate(std::array{raster::AssistLayer{&neutral}}, selected, instances);
    CHECK(gray.evidence[3] == 1.F);
    CHECK(gray.evidence[0] == 0.F);
    // Cyan is 180 degrees from both authored red endpoints. Only the
    // positive hue direction is eligible, including for the connected seed.
    auto antipodal = red_recipe();
    antipodal.color.core_plus.hue = antipodal.color.outer_plus.hue = 180.F;
    antipodal.seeds = {{img::AssistSeedOperation::Add, 4, 0}};
    for (const float red_hue : {0.F, 360.F}) {
      antipodal.color.swatch.hue = red_hue;
      for (bool connected : {false, true}) {
        antipodal.connected = connected;
        const auto opposite =
            f.evaluate(std::array{raster::AssistLayer{&antipodal}}, selected, instances);
        CHECK(opposite.evidence[4] == 1.F);
        CHECK(opposite.mask[4] == 255);
      }
    }
    const std::array opposing{raster::AssistLayer{&recipe}, raster::AssistLayer{&recipe, {}, 1},
                              raster::AssistLayer{&recipe, {}, -1}};
    CHECK(f.evaluate(opposing, {}, instances).evidence[0] == 1.F);  // Clamp after the sum.
    CHECK(f.evaluate(std::span(opposing).last(2), {}, instances).evidence ==
          std::vector<float>(5, 0));
  }
}

TEST_CASE("connected operations respect eligible components domains polarity and pixel radius",
          "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  Fixture f;
  f.bind(25, 17, [](unsigned x, unsigned y) {
    return ((x == 6 && y >= 3 && y <= 9) || (y == 6 && x >= 3 && x <= 9) || (x == 10 && y == 7) ||
            (x == 19 && y == 7))
               ? red
               : black;
  });
  auto recipe = red_recipe();
  recipe.connected = true;
  const auto seed = [](unsigned x, unsigned y,
                       img::AssistSeedOperation mode = img::AssistSeedOperation::Add) {
    return img::AssistSeed{mode, x, y};
  };
  recipe.seeds = {seed(6, 6)};
  raster::AssistLayer layer{&recipe};
  const auto run = [&] {
    return f.evaluate(std::span(&layer, 1), selected).mask;
  };
  const auto eligible = [&](unsigned x, unsigned y) {
    return f.eligible(std::span(&layer, 1), 0, x, y);
  };
  const auto at = [](unsigned x, unsigned y) {
    return y * 25 + x;
  };
  CHECK(eligible(6, 6));
  CHECK_FALSE(eligible(8, 8));
  {
    auto sample = recipe;
    raster::AssistLayer target{&sample};
    const auto brush = [&](unsigned x, unsigned y) {
      return f.workspace.EligibleSeed(f.frame, target, x, y, img::AssistSeedShape::Brush);
    };
    CHECK(f.workspace.EligibleSeed(f.frame, target, 6, 6, img::AssistSeedShape::Connected));
    CHECK_FALSE(f.workspace.EligibleSeed(f.frame, target, 8, 8, img::AssistSeedShape::Connected));
    std::stop_source cancel;
    cancel.request_stop();
    CHECK_FALSE(f.workspace.EligibleSeed(f.frame, target, 6, 6, img::AssistSeedShape::Connected,
                                         cancel.get_token()));
    CHECK(brush(8, 8));  // A brush can mark pixels outside the color support.
    CHECK_FALSE(brush(25, 0));
    CHECK_FALSE(brush(0, 17));
    sample.connected = false;
    CHECK_FALSE(brush(6, 6));
    sample.connected = true;
    target.domain = img::VisualRegion{5, 5, 2, 2};
    CHECK(brush(6, 6));
    CHECK_FALSE(brush(7, 7));
    target.outside_domain = true;
    CHECK_FALSE(brush(6, 6));
    CHECK(brush(7, 7));
    target.outside_domain = false;
    target.domain.reset();
    target.detections = std::span<const raster::AssistInstance>{};
    CHECK_FALSE(brush(6, 6));
    const std::array boxes{raster::AssistInstance{{6.5F, 6.5F, 7.5F, 7.5F}}};
    target.detections = std::span{boxes};
    CHECK(brush(6, 6));
    CHECK_FALSE(brush(7, 6));
    CHECK_FALSE(brush(6, 7));
    target.recipe = nullptr;
    CHECK_FALSE(brush(6, 6));
  }
  auto mask = run();
  CHECK(std::ranges::count(mask, 255) == 13);
  CHECK(mask[at(10, 7)] == 0);
  const auto bytes = f.workspace.device_capacity_bytes();
  const auto check_island = [&] {
    CHECK(std::ranges::count(mask, 255) == 1);
    CHECK(mask[at(19, 7)] == 255);
  };
  recipe.seeds.push_back(seed(6, 6));
  CHECK(eligible(6, 6));
  CHECK(run() == mask);
  recipe.seeds.pop_back();
  recipe.seeds.push_back(seed(19, 7));
  recipe.seeds.push_back(seed(6, 6, img::AssistSeedOperation::Subtract));
  mask = run();
  check_island();
  recipe.seeds.push_back(seed(6, 6, img::AssistSeedOperation::Subtract));
  CHECK(eligible(6, 6));
  CHECK(run() == mask);
  recipe.seeds.pop_back();
  recipe.seeds.pop_back();
  mask = run();
  CHECK(std::ranges::count(mask, 255) == 14);
  CHECK(f.workspace.device_capacity_bytes() == bytes);
  raster::AssistCompactSelection connected{mask.size(), {}};
  REQUIRE(f.workspace.Evaluate(f.frame, std::span(&layer, 1), {}, {}, {.layer = 0},
                               {.compact_selection = &connected}));
  std::vector<std::uint8_t> restored(mask.size());
  for (auto span : connected.runs) {
    REQUIRE(std::size_t(span.start) + span.length <= restored.size());
    std::fill_n(restored.begin() + span.start, span.length, 255);
  }
  CHECK(restored == mask);
  // A later packet can reverse the cross while preserving an earlier island.
  recipe.seeds.assign(img::kAssistSeedCapacity, seed(6, 6));
  recipe.seeds.front() = seed(19, 7);
  recipe.seeds.back() = seed(6, 6, img::AssistSeedOperation::Subtract);
  mask = run();
  check_island();
  recipe.connectivity = img::AssistConnectivity::Eight;
  recipe.seeds = {seed(6, 6)};
  mask = run();
  CHECK(mask[at(10, 7)] == 255);
  CHECK(mask[at(19, 7)] == 0);
  recipe.seeds = {seed(8, 8)};
  mask = run();
  CHECK(std::ranges::count(mask, 255) == 0);
  recipe.seeds = {seed(19, 7)};
  recipe.morphology = img::AssistMorphology::Grow;
  recipe.radius = 2;
  layer.domain = img::VisualRegion{19, 0, 6, 17};
  mask = run();
  CHECK(std::ranges::count(mask, 255) == 15);
  CHECK(mask[at(18, 7)] == 0);
  CHECK(mask[at(20, 7)] == 255);
  CHECK_FALSE(eligible(20, 7));  // Growth covers a color miss.
  CHECK_FALSE(eligible(6, 6));   // Red, outside the connected domain.
  // Exterior domains change both eligibility and morphology without growing storage.
  layer.outside_domain = true;
  recipe.seeds = {seed(6, 6)};
  CHECK(eligible(6, 6));
  CHECK_FALSE(eligible(19, 7));
  mask = run();
  CHECK(mask[at(6, 6)] == 255);
  CHECK(mask[at(19, 7)] == 0);
  recipe.morphology = img::AssistMorphology::Close;
  CHECK(run()[at(19, 7)] == 0);
  layer.inverted = true;
  mask = run();
  CHECK(mask[at(0, 0)] == 255);
  CHECK(mask[at(19, 7)] == 0);
  layer.inverted = false;
  layer.outside_domain = false;
  recipe.seeds = {seed(19, 7)};
  recipe.morphology = img::AssistMorphology::Shrink;
  CHECK(std::ranges::count(run(), 255) == 0);
  recipe.morphology = img::AssistMorphology::Close;
  CHECK(run()[at(19, 7)] == 255);
  recipe.morphology = img::AssistMorphology::None;
  layer.inverted = true;
  layer.signed_weight = 0;
  raster::AssistSeedQuery inverted{0, 20, 7, true};
  const auto transparent =
      f.evaluate(std::span(&layer, 1),
                 {.layer = 0, .opacity = 0, .heatmap = true, .selection = true}, {}, {}, &inverted);
  CHECK(transparent.mask[at(20, 7)] == 255);
  CHECK(transparent.rgba[4 * at(20, 7) + 3] == 0);
  CHECK_FALSE(inverted.eligible);
  CHECK(eligible(19, 7));  // Zero strength, inverted away in the preview.
  layer.signed_weight = 1;
  recipe.morphology = img::AssistMorphology::Close;
  recipe.color.enabled = false;
  CHECK(std::ranges::count(run(), 255) == 0);
  CHECK_FALSE(eligible(19, 7));
  layer.domain.reset();
  layer.inverted = false;
  recipe = red_recipe();
  recipe.connected = true;
  recipe.seeds = {seed(3, 3)};
  f.bind(25, 17, [](unsigned x, unsigned y) {
    return x >= 3 && x < 12 && y >= 3 && y < 12 && !(x == 7 && y == 7) ? red : black;
  });
  CHECK(run()[at(7, 7)] == 0);
  recipe.morphology = img::AssistMorphology::Close;
  recipe.radius = 1;
  CHECK(run()[at(7, 7)] == 255);
  // A soft brush uses the same ordered history and fixed field as the wand.
  recipe = {};
  recipe.connected = true;
  recipe.brush_radius = 4;
  recipe.brush_hardness = .5F;
  recipe.seeds = {{img::AssistSeedOperation::Add, 6, 6, img::AssistSeedShape::Brush}};
  const std::array support{pixel(6, 6), pixel(9, 6), pixel(12, 6)};
  const auto soft = f.evaluate(std::span(&layer, 1), {.layer = 0, .heatmap = true}, support);
  CHECK(soft.evidence[0] == 1.F);
  CHECK(soft.evidence[1] == Catch::Approx(.5F));
  CHECK(soft.evidence[2] == 0.F);
  recipe.seeds.push_back({img::AssistSeedOperation::Subtract, 6, 6, img::AssistSeedShape::Brush});
  CHECK(f.evaluate(std::span(&layer, 1), selected, support).evidence[0] == 0.F);
  recipe.seeds.pop_back();
  recipe.feather = 2;
  const auto feathered =
      f.evaluate(std::span(&layer, 1), {.layer = 0, .heatmap = true, .monochrome = true}, support);
  CHECK(feathered.evidence[0] < 1.F);
  CHECK(feathered.evidence[0] > 0.F);
  CHECK(feathered.rgba[4 * at(6, 6)] == 255);
  recipe = red_recipe();
  recipe.connected = true;
  recipe.spread = 0;
  recipe.color.outer_minus.value = recipe.color.outer_plus.value = 1;
  recipe.seeds = {seed(6, 6)};
  f.bind(25, 17, [](unsigned x, unsigned) { return x < 10 ? red : Rgb{128, 0, 0}; });
  const auto fuzzy = f.evaluate(std::span(&layer, 1), selected, support);
  CHECK(fuzzy.evidence[0] == 1.F);
  CHECK(fuzzy.evidence[2] == Catch::Approx(128.F / 255.F));
  recipe.spread = 1;
  CHECK(f.evaluate(std::span(&layer, 1), selected, support).evidence[2] == 1.F);
}

TEST_CASE("luminance derivatives expose thin Canny hysteresis and connected barriers",
          "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  Fixture f;
  bool transpose = false, inverted = false;
  SECTION("vertical rising edges") {
  }
  SECTION("horizontal rising edges") {
    transpose = true;
  }
  SECTION("vertical falling edges") {
    inverted = true;
  }
  SECTION("horizontal falling edges") {
    transpose = inverted = true;
  }
  constexpr unsigned w = 64, h = 49;
  f.bind(transpose ? h : w, transpose ? w : h, [&](unsigned x, unsigned y) {
    if (transpose)
      std::swap(x, y);
    std::uint8_t v =
        (x >= 14 && x < 32) ? (y < 21 || y > 26 ? 240 : 90) : (x >= 47 && x < 54 ? 70 : 0);
    if (inverted)
      v = 255 - v;
    return Rgb{v, v, v};
  });
  img::ImageAssistRecipe recipe;
  recipe.edge = {.algorithm = img::AssistEdgeAlgorithm::Canny, .low = .12F, .high = .65F};
  const std::array layers{raster::AssistLayer{&recipe}};
  const auto mask = [&] {
    return f.evaluate(layers, selected).mask;
  };
  const auto at = [&](unsigned x, unsigned y) {
    return transpose ? x * h + y : y * w + x;
  };
  const auto count = [&](const auto& pixels, unsigned y, unsigned a, unsigned b) {
    unsigned n = 0;
    for (auto x = a; x < b; ++x)
      n += pixels[at(x, y)] == 255;
    return n;
  };
  const auto eligible = [&](unsigned x, unsigned y) {
    return f.eligible(layers, 0, transpose ? y : x, transpose ? x : y);
  };
  const auto thin = mask();
  CHECK(count(thin, 10, 8, 22) == 1);
  CHECK(count(thin, 23, 10, 18) > 0);
  CHECK(count(thin, 23, 44, 51) == 0);
  CHECK(count(thin, 10, 0, 7) == 0);
  for (auto algorithm : {img::AssistEdgeAlgorithm::Sobel, img::AssistEdgeAlgorithm::Scharr}) {
    recipe.edge.algorithm = algorithm;
    for (auto radius : img::AssistEdgeSelection::kernels(algorithm)) {
      recipe.edge.kernel = radius;
      recipe.edge.high = .25F;
      recipe.edge.smoothing = 0;
      auto thick = mask();
      CHECK(count(thick, 10, 8, 22) > count(thin, 10, 8, 22));
      CHECK(count(thick, 10, 0, 7) == 0);
      recipe.edge.smoothing = 2;
      CHECK(count(mask(), 10, 8, 22) > 0);
    }
  }
  recipe.edge = {.algorithm = img::AssistEdgeAlgorithm::Sobel, .high = .2F};
  recipe.connected = true;
  recipe.seeds = {{img::AssistSeedOperation::Add, transpose ? 10U : 4U, transpose ? 4U : 10U}};
  auto side = mask();
  const auto edges = f.evaluate(layers, {.layer = 0, .selection = true, .edges = true}).mask;
  CHECK(edges[at(3, 10)] == 0);
  CHECK(count(edges, 10, 10, 18) > 0);
  CHECK(mask() == side);  // Viewing barriers leaves connected selection unchanged.
  recipe.include_edges = true;
  CHECK(std::ranges::count(mask(), 255) > std::ranges::count(side, 255));
  recipe.include_edges = false;
  CHECK(side[at(3, 10)] == 255);
  CHECK(side[at(25, 10)] == 0);
  (transpose ? recipe.seeds[0].y : recipe.seeds[0].x) = 14;
  CHECK(std::ranges::count(mask(), 255) == 0);
  CHECK_FALSE(eligible(14, 10));
  CHECK(eligible(4, 10));
  recipe.color.enabled = true;
  recipe.color.swatch = {0, 0, inverted ? 1.F : 0.F};
  (transpose ? recipe.seeds[0].y : recipe.seeds[0].x) = 4;
  side = mask();
  CHECK(side[at(3, 10)] == 255);
  CHECK(side[at(35, 10)] == 0);
  CHECK_FALSE(eligible(25, 10));  // Off the barrier, outside the color tolerance.
}

TEST_CASE("binary and model mask support take precedence over continuous clipped boxes",
          "[raster][assist][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  Fixture f;
  f.bind(8, 3, [](unsigned x, unsigned y) { return y == 1 && x == 2 ? red : blue; });
  auto recipe = red_recipe();
  const std::array layer{raster::AssistLayer{&recipe}};
  // The mask placement covers x = 2..5. Positive logits at its first two
  // centres select one red and one blue regardless of the candidate's box.
  std::array<raster::AssistInstance, 21> candidates{};
  const auto test_mask = [&]<class T, std::size_t N>(const std::array<T, N>& values,
                                                     raster::AssistMaskFormat format) {
    auto owner = test::allocate_cuda_test_object<std::array<T, N>>();
    auto device = std::shared_ptr<std::array<T, N>>(std::move(owner));
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(device.get(), values.data(), sizeof(values), cudaMemcpyHostToDevice));
    auto& first = candidates[0];
    first = {.box = {7, 0, 8, 1},
             .mask = device.get(),
             .mask_bytes = sizeof(values),
             .format = format,
             .mask_extent = {N, 1},
             .placement = {2, 1, 4, 1}};
    candidates.fill(first);
    candidates[2] = {
      {-4, .5F, 2.5F, 1.5F}};  // excludes x = 2 and the next row on their right/bottom boundaries
    candidates[3] = {{2.5F, 1.5F, 3.5F, 2.5F}};
    candidates[4] = {{-8, -8, -4, -4}};
    auto e = f.evaluate(layer, {}, candidates, device).evidence;
    CHECK(e.front() == .5F);
    CHECK(e.back() == .5F);
    CHECK(e[2] == 0.F);
    CHECK(e[3] == 1.F);
    CHECK(e[4] == 0.F);
    MMLTK_REQUIRE_CUDA(cudaMemset(device.get(), 0, sizeof(values)));
    candidates[0].box = {2, 1, 3, 2};
    CHECK(f.evaluate(layer, {}, std::span(candidates).first(1), device).evidence[0] == 1.F);
  };
  test_mask(std::array<std::uint8_t, 4>{255, 255, 0, 0}, raster::AssistMaskFormat::Binary8);
  test_mask(std::array<float, 2>{1, -1}, raster::AssistMaskFormat::Logits32);
  test_mask(std::array<__half, 2>{__float2half(1), __float2half(-1)},
            raster::AssistMaskFormat::Logits16);
  // Cross the small launch packet boundary with only empty support left at
  // the tail. Both the all-empty and the mixed request must replace all sentinels.
  std::array<raster::AssistInstance, 33> boxes;
  boxes.fill(raster::AssistInstance{{-9, -4, -1, -1}});
  const std::array suppressed{raster::AssistLayer{&recipe, {}, -1}};
  auto neutral = f.evaluate(suppressed, {}, boxes).evidence;
  CHECK(neutral == std::vector<float>(boxes.size(), 0.F));
  boxes[0] = pixel(2, 1);
  auto mixed = f.evaluate(suppressed, {}, boxes).evidence;
  neutral[0] = -1.F;
  CHECK(mixed == neutral);
  // Keep the last pixel as the sole nonzero contribution on each side of a
  // reduction block boundary. The queried layer is independent of preview order.
  constexpr unsigned rows = 4, block_width = gpu::launch::kDefaultLinearThreads / rows;
  recipe.connected = true;
  auto other = recipe;
  other.color.swatch.hue = 240;
  const std::array layers{raster::AssistLayer{&other}, raster::AssistLayer{&recipe}};
  for (unsigned width : {block_width - 1, block_width + 1}) {
    f.bind(width, rows,
           [=](unsigned x, unsigned y) { return x == width - 1 && y == rows - 1 ? red : blue; });
    recipe.seeds = {{img::AssistSeedOperation::Add, width - 1, rows - 1}};
    const std::array support{raster::AssistInstance{},
                             raster::AssistInstance{{0, 0, float(width), float(rows)}},
                             pixel(width - 1, rows - 1)};
    // Query the blue layer without a fold while the red layer uses labels.
    const std::array mixed_layers{raster::AssistLayer{&other, {}, 0}, layers[1]};
    raster::AssistSeedQuery click{0, 0, 0};
    const auto mixed_support = f.evaluate(mixed_layers, {}, support, {}, &click).evidence;
    CHECK(click.eligible);
    CHECK(mixed_support[2] == 1.F);
    click = {1, width - 1, rows - 1};
    const auto combined = f.evaluate(layers, selected, support, {}, &click);
    CHECK(click.eligible);
    CHECK(combined.evidence == mixed_support);
    CHECK(std::ranges::count(combined.mask, 255) == 0);
    CHECK(combined.evidence[0] == 0.F);
    CHECK(combined.evidence[1] == Catch::Approx(1.F / static_cast<float>(width * rows)));
    CHECK(combined.evidence[2] == 1.F);
    click.layer = 0;
    CHECK(f.evaluate(mixed_layers, {}, std::span(support).first(1), {}, &click).evidence.front() ==
          0.F);
    CHECK_FALSE(click.eligible);
  }
}

TEST_CASE("frame bindings, cancellation and failed consumers retain CUDA custody to completion",
          "[raster][assist][cuda][resources]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  Fixture f;
  f.bind(37, 23, [](unsigned, unsigned) { return red; });
  const std::array instances{pixel(3, 3)};
  std::array<float, 1> values{7};
  std::stop_source stop;
  stop.request_stop();
  auto recipe = red_recipe();
  recipe.connected = true;
  recipe.seeds = {{img::AssistSeedOperation::Add, 3, 3}};
  const std::array layer{raster::AssistLayer{&recipe}};
  raster::AssistSeedQuery click{0, 3, 3};
  CHECK_FALSE(f.workspace.Evaluate(f.frame, layer, instances, values, {}, {.seed = &click}, {},
                                   stop.get_token()));
  CHECK_FALSE(click.eligible);
  CHECK(values[0] == 7.F);
  CHECK(f.workspace.device_capacity_bytes() == 0);
  const std::array disabled{raster::AssistLayer{}};
  click.eligible = true;
  REQUIRE(f.workspace.Evaluate(f.frame, disabled, {}, {}, {}, {.seed = &click}));
  CHECK_FALSE(click.eligible);
  recipe.connected = false;
  CHECK_FALSE(f.eligible(layer, 0, 3, 3));
  recipe.connected = true;
  raster::AssistSeedQuery invalid_click{1, 0, 0};
  CHECK_THROWS_AS(f.workspace.Evaluate(f.frame, layer, {}, {}, {}, {.seed = &invalid_click}),
                  std::invalid_argument);
  invalid_click = {0, 37, 0};
  CHECK_THROWS_AS(f.workspace.Evaluate(f.frame, layer, {}, {}, {}, {.seed = &invalid_click}),
                  std::invalid_argument);
  const std::array bypass{raster::AssistLayer{&recipe, {}, 0}};
  REQUIRE(f.workspace.Evaluate(f.frame, bypass, instances, values));
  CHECK(values[0] == 0.F);
  CHECK(f.workspace.device_capacity_bytes() == 0);
  CHECK(f.eligible(bypass, 0, 3, 3));
  const auto first = f.frame;
  std::weak_ptr<const void> old_source = f.source_allocation;
  auto invalid = f.source;
  --invalid.allocation_bytes;
  invalid.pitch_bytes += 64;
  CHECK_THROWS(f.workspace.Bind(invalid));
  CHECK(f.workspace.Pick(first, 0, 0).value == 1.F);
  invalid = {};
  f.bind(37, 23, [](unsigned, unsigned) { return blue; });
  CHECK(old_source.expired());
  CHECK_THROWS(f.workspace.Pick(first, 0, 0));
  CHECK_THROWS(f.workspace.Evaluate(first, layer, instances, values));
  click.eligible = true;
  CHECK_THROWS(f.workspace.Evaluate(first, layer, instances, values, {}, {.seed = &click}));
  CHECK(click.eligible);
  CHECK_FALSE(f.eligible(layer, 0, 3, 3));  // Same coordinates, new immutable blue frame.
  CHECK(f.workspace.Pick(f.frame, 0, 0).hue == Catch::Approx(240));
  test::ScopedTestEvent after;
  auto receiver = std::make_shared<int>(0);
  std::weak_ptr<int> retained = receiver;
  const auto record = [&](raster::AssistDeviceResult image, std::uintptr_t stream) {
    REQUIRE(image.heatmap_rgba != nullptr);
    MMLTK_REQUIRE_CUDA(cudaEventRecord(after.get(), reinterpret_cast<cudaStream_t>(stream)));
  };
  // Even if a consumer throws after enqueuing its last command, the exception
  // must not release its destination or a candidate mask before that command.
  values[0] = 7;
  CHECK_THROWS_AS(
      f.workspace.Evaluate(f.frame, layer, instances, values, {.heatmap = true},
                           {.custody = raster::AssistLease::Allocation(receiver), .seed = &click},
                           [&](auto image, auto stream) {
                             record(image, stream);
                             throw std::runtime_error("consumer refused after enqueue");
                           }),
      std::runtime_error);
  CHECK(values[0] == 7.F);
  CHECK(click.eligible);
  CHECK(cudaEventQuery(after.get()) == cudaSuccess);
  recipe.connected = false;
  REQUIRE(f.workspace.Evaluate(f.frame, layer, {}, {}, {.heatmap = true},
                               {raster::AssistLease::Allocation(receiver)}, record));
  receiver.reset();
  CHECK_FALSE(retained.expired());
  f.workspace.Wait();
  CHECK(cudaEventQuery(after.get()) == cudaSuccess);
  CHECK(retained.expired());
  {
    raster::ImageAssistWorkspace temporary(f.gpu.context, 1U << 20);
    const auto binding = temporary.Bind(f.source);
    REQUIRE(
        temporary.Evaluate(binding, layer, {}, {}, {.heatmap = true}, {f.source.custody}, record));
  }
  CHECK(cudaEventQuery(after.get()) == cudaSuccess);
  MMLTK_REQUIRE_CUDA(after.close());
  raster::ImageAssistWorkspace limited(f.gpu.context, 64);
  const auto binding = limited.Bind(f.source);
  CHECK_THROWS_AS(limited.Evaluate(binding, layer, instances, values), std::length_error);
  CHECK(limited.device_capacity_bytes() == 0);
  CHECK(limited.Pick(binding, 0, 0).hue == Catch::Approx(240));
  const auto retained_capacity = limited.device_capacity_bytes();
  limited.ReleaseFrame(binding);
  CHECK_THROWS(limited.Pick(binding, 0, 0));
  CHECK(limited.device_capacity_bytes() == retained_capacity);
  constexpr unsigned width = 32, height = 16;
  constexpr std::size_t plane_bytes = width * height;
  f.bind(width, height, [](unsigned x, unsigned) { return x == 0 ? red : blue; });
  const auto first_image = f.source;
  f.bind(width, height, [](unsigned x, unsigned) { return x == 0 ? blue : red; });
  recipe.connected = true;
  for (const auto budget : {2 * plane_bytes, plane_bytes}) {
    raster::ImageAssistWorkspace small(f.gpu.context, budget);
    auto frame = small.Bind(first_image);
    const auto query_pixel = [&](unsigned x) {
      raster::AssistSeedQuery query{0, x, 0};
      REQUIRE(small.Evaluate(frame, layer, {}, {}, {}, {.seed = &query}));
      return query.eligible;
    };
    CHECK(query_pixel(0));
    CHECK_FALSE(query_pixel(1));
    CHECK(small.device_capacity_bytes() == plane_bytes);
    const img::AnnotationColor blue_swatch{240, 1, 1};
    CHECK(small.Pick(frame, 1, 0) == blue_swatch);
    CHECK(small.device_capacity_bytes() <= budget);
    if (budget > plane_bytes)
      CHECK(small.device_capacity_bytes() > plane_bytes);
    CHECK(query_pixel(0));
    frame = small.Bind(f.source);
    CHECK(small.Pick(frame, 0, 0) == blue_swatch);
    CHECK_FALSE(query_pixel(0));
    CHECK(query_pixel(1));
    CHECK(small.device_capacity_bytes() <= budget);
  }
}

TEST_CASE("Completed typed clean assist retains a nested crop through its last padded BGR pixel",
          "[dma_edits][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  gpu::DeviceDmaSession devices;
  auto* pool = devices.Find(0);
  REQUIRE(pool);
  auto context = pool->context();
  context.Bind();
  const gpu::DmaRequest request{.key = {.generation = 1, .useful_bytes = 124},
                                .view = {{gpu::SourceLayout::Packed, gpu::SourceChannels::Bgr,
                                          gpu::SourceElement::U8, 4, 8, 16},
                                         0,
                                         124},
                                .padded_bytes = 4096,
                                .producer = gpu::DmaProducer::Cuda};
  auto write = pool->Reserve(request);
  REQUIRE(write);
  const auto access = write.Submit();
  std::array<std::uint8_t, 124> bytes{};
  bytes[121] = 255;
  REQUIRE(cuMemcpyHtoD(access.address, bytes.data(), bytes.size()) == CUDA_SUCCESS);
  gpu::ImageSourceBinding source{
    .read = std::make_shared<gpu::DmaImageRead>(
        pool, write.PublishAndRead({.original = true, .visible = true, .valid_payload = true}),
        access.address),
    .view = request.view.crop({1, 1, 3, 7}, 124)->crop({1, 1, 2, 6}, 124).value(),
    .convert = [](gpu::ImagePlaneView, gpu::ImagePlaneView, std::uintptr_t) {
      throw std::logic_error("assist requested a conversion");
    }};
  REQUIRE(source.valid());
  gpu::ImageStream stream(context);
  gpu::ImageProductPool products(context, gpu::ImageProductLayout::CleanAndSemantic, 2);
  auto candidate = products.Acquire();
  candidate.BindSource(std::move(source));
  products.PublishRetained(stream, candidate, 2, 6, 1,
                           [&](auto, auto layer, auto) { stream.ClearPlane(layer); });
  auto product = products.Commit(std::move(candidate));
  gpu::ImageProductBuffer receiver(context, gpu::ImageProductLayout::CleanAndSemantic);
  const auto paths = receiver.CopyFrom(stream, product.Borrow());
  REQUIRE(paths[0] == gpu::ImageCopyPath::Retained);
  REQUIRE(paths[1] != gpu::ImageCopyPath::Retained);
  auto borrowed = receiver.Borrow();
  REQUIRE(borrowed.plane(0).plane().data == access.address + 38);
  auto image = raster::AssistImage::FromCompletedClean(std::move(borrowed));
  CHECK(image.format == raster::AssistPixelFormat::Bgr8);
  CHECK(image.pitch_bytes == 16);
  CHECK(image.allocation_bytes == 86);
  CHECK(image.pixels == reinterpret_cast<const std::uint8_t*>(access.address + 38));
  raster::ImageAssistWorkspace workspace(context, 1U << 20);
  const auto frame = workspace.Bind(std::move(image));
  const img::AnnotationColor expected{240, 1, 1};
  CHECK(workspace.Pick(frame, 1, 5) == expected);
}

namespace {
struct ReadFacts {
  gpu::ImageProductReadCompletion* access{};
  unsigned completed{}, quarantined{};
};

struct ObservedProductRead {
  ObservedProductRead(gpu::BorrowedImageProductReadView view, std::shared_ptr<ReadFacts> observed)
      : read(std::move(view)), facts(std::move(observed)) {
    facts->access = &read;
  }

  ~ObservedProductRead() { facts->access = nullptr; }

  void Complete() noexcept {
    ++facts->completed;
    read.Complete();
  }

  void Quarantine() noexcept {
    ++facts->quarantined;
    read.Quarantine();
  }

  gpu::ImageProductReadCompletion read;
  std::shared_ptr<ReadFacts> facts;
};
}  // namespace

TEST_CASE("assist retires counted image access and retains unproved physical reads",
          "[raster][assist][cuda][resources]") {
  MMLTK_SKIP_IF_NO_CUDA("no CUDA device available");
  bool terminal = false, shared_read = false, query = false, read_selection = false,
       completed_rgba = false;
  SECTION("completed RGBA product releases its clean plane after consumer settlement") {
    completed_rgba = true;
  }
  SECTION("completed RGBA product quarantines its clean plane after terminal failure") {
    completed_rgba = terminal = true;
  }
  SECTION("completed consumer failure releases the borrow normally") {
  }
  SECTION("terminal source and submission release independent reader counts") {
    terminal = true;
  }
  SECTION("one read shared by source and submission detaches once") {
    terminal = shared_read = true;
  }
  SECTION("terminal consumer quarantines the submission after the seed copy settles") {
    terminal = query = true;
  }
  SECTION("terminal consumer quarantines the submission after occupied selection words settle") {
    terminal = read_selection = true;
  }
  gpu::test_support::IsolatedTestDevice device{
    gpu::test_support::selected_test_device(0, mmltk::common::system::NumaTopology::Capture())};
  device.context.Bind();
  gpu::ImageStream producer_stream(device.context);
  auto retirement = std::make_shared<gpu::ImageProductRetirement>();
  auto producer = std::make_unique<gpu::ImageProductBuffer>(
      device.context, gpu::ImageProductLayout::Clean, retirement);
  producer->Publish(producer_stream, 8, 8, [](auto plane, auto, auto stream) {
    REQUIRE(cudaMemset2DAsync(reinterpret_cast<void*>(plane.data), plane.descriptor.pitch_bytes,
                              255, plane.descriptor.row_bytes(), plane.descriptor.height,
                              reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess);
  });
  producer_stream.Synchronize();
  const auto source_read = std::make_shared<ReadFacts>();
  const auto submission_read = shared_read ? source_read : std::make_shared<ReadFacts>();
  // This fixture reports a terminal outcome on a healthy CUDA stream. If a
  // check fails, settle the real work and unblock the producer before unwinding.
  test::ScopedTestCleanup finish{[&] {
    for (const auto& facts : {source_read, submission_read}) {
      if (facts->access && facts->access->pending()) {
        CUDA_ASSERT_OK(cudaDeviceSynchronize());
        facts->access->Complete();
      }
    }
  }};
  test::ScopedTestEvent marker;
  test::ScopedTestCleanup release_marker{[&] { CUDA_ASSERT_OK(marker.close()); }};
  {
    raster::ImageAssistWorkspace workspace(device.context, 1U << 20);
    auto view = producer->Borrow();
    const auto plane = view.plane(0).plane();
    const auto pitch = plane.descriptor.pitch_bytes;
    const auto extent = img::VisualExtent{8, 8};
    const auto crop = img::VisualRegion{0, 0, 8, 8};
    const auto device_id = view.plane(0).device();
    auto image = completed_rgba
                     ? raster::AssistImage::FromCompletedClean(std::move(view))
                     : raster::AssistImage{reinterpret_cast<const std::uint8_t*>(plane.data),
                                           pitch,
                                           pitch * 8,
                                           extent,
                                           crop,
                                           raster::AssistPixelFormat::Rgba8,
                                           device_id,
                                           0,
                                           raster::AssistLease::Read<ObservedProductRead>(
                                               std::move(view), source_read)};
    CHECK(image.pixels == reinterpret_cast<const std::uint8_t*>(plane.data));
    CHECK(image.pitch_bytes == pitch);
    CHECK(image.allocation_bytes == pitch * 8);
    CHECK(image.extent == extent);
    CHECK(image.crop == crop);
    CHECK(image.device == device_id);
    CHECK(image.ready_event == 0);
    CHECK(image.format == raster::AssistPixelFormat::Rgba8);
    raster::AssistSubmission submission{
      shared_read
          ? image.custody
          : raster::AssistLease::Read<ObservedProductRead>(producer->Borrow(), submission_read)};
    const auto binding = workspace.Bind(std::move(image));
    auto recipe = red_recipe();
    recipe.connected = query;
    raster::AssistSeedQuery click{0, 1, 1, true};
    if (query)
      submission.seed = &click;
    raster::AssistPreview preview{.heatmap = true};
    raster::AssistCompactSelection compact{1, {{9, 2}}};
    if (read_selection) {
      recipe.color.swatch = {0, 0, 1};  // The white source occupies two words in one run.
      preview.layer = 0;
      submission.compact_selection = &compact;
    }
    const std::array layers{raster::AssistLayer{&recipe}};
    const auto consumer = [&](auto result, auto stream) {
      REQUIRE(result.heatmap_rgba);
      MMLTK_REQUIRE_CUDA(cudaEventRecord(marker.get(), reinterpret_cast<cudaStream_t>(stream)));
      if (terminal)
        throw gpu::CudaContextFailure(true);
      throw std::runtime_error("consumer declined after submitting work");
    };
    const auto submit = [&] {
      return workspace.Evaluate(binding, layers, {}, {}, preview, std::move(submission), consumer);
    };
    if (terminal) {
      CHECK_THROWS_AS(submit(), gpu::CudaContextFailure);
      CHECK_THROWS_AS(workspace.Wait(), gpu::CudaContextFailure);
    } else {
      CHECK_THROWS_AS(submit(), std::runtime_error);
      CHECK(cudaEventQuery(marker.get()) == cudaSuccess);
      workspace.ReleaseFrame(binding);
    }
    if (query)
      CHECK(click.eligible);
    if (read_selection) {
      REQUIRE(compact.runs.size() == 1);
      CHECK(compact.runs.front().start == 9);
      CHECK(compact.runs.front().length == 2);
    }
  }
  MMLTK_REQUIRE_CUDA(cudaEventSynchronize(marker.get()));
  for (const auto& facts : {source_read, submission_read}) {
    if (completed_rgba && facts == source_read)
      continue;
    CHECK(facts->completed == unsigned(!terminal));
    CHECK(facts->quarantined == unsigned(terminal));
    REQUIRE((!facts->access || !facts->access->pending()));
  }
  CHECK(producer->Borrow().valid() == !terminal);
  producer.reset();  // Joins counted reads even when terminal storage stays alive.
  CHECK(retirement->Retire().completion_reached == !terminal);
}
