#include "src/backend/imaging/raster/image_assist.h"
#include "src/backend/imaging/raster/training_sample_image.h"
#include "src/backend/data/sample_geometry.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_launch.cuh"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/tests/device_execution_fixture.h"
#include "src/test_support/async_test_utils.hpp"
#include "src/test_support/cuda_test_utils.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cuda_fp16.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>
namespace {
namespace img = mmltk::backend::imaging;
namespace raster = img::raster;
namespace gpu = mmltk::frameworks::gpu;
using Rgb = std::array<std::uint8_t, 3>;
constexpr Rgb red{255, 0, 0}, blue{0, 0, 255}, black{};
struct Upload {
 std::uint8_t* pixels{};
 cudaEvent_t ready{};
 mmltk::testsupport::ScopedTestStream producer;
 std::vector<std::uint8_t> bytes;
 ~Upload() {
  if (ready) CUDA_ASSERT_OK(cudaEventDestroy(ready));
  if (pixels) CUDA_ASSERT_OK(cudaFree(pixels));
 }
};
struct Output {
 std::vector<std::uint8_t> rgba, mask;
 std::vector<float> evidence;
 std::shared_ptr<const void> masks;
};
struct Fixture {
 explicit Fixture(int device = 0) : gpu(gpu::test_support::selected_test_device(device, mmltk::common::system::NumaTopology::Capture())) {}
 gpu::test_support::IsolatedTestDevice gpu;
 raster::ImageAssistWorkspace workspace{gpu.context, 32ULL << 20U};
 raster::AssistFrame frame;
 raster::AssistImage source;
 std::weak_ptr<const void> source_allocation;
 void bind(unsigned width, unsigned height, const std::function<Rgb(unsigned, unsigned)>& color, raster::AssistPixelFormat format = raster::AssistPixelFormat::Bgr8,
  std::optional<img::VisualRegion> crop = {}) {
  gpu.context.Bind();
  const auto channels = format == raster::AssistPixelFormat::Bgr8 ? 3U : 4U;
  const auto pitch = width * channels + (channels == 3 ? 13 : 23);
  auto input = std::make_shared<Upload>();
  input->bytes.resize(pitch * height, 207);
  for (unsigned y = 0; y < height; ++y)
   for (unsigned x = 0; x < width; ++x) {
    const auto pixel = color(x, y);
    auto* target = input->bytes.data() + y * pitch + x * channels;
    target[0] = pixel[channels == 3 ? 2 : 0];
    target[1] = pixel[1];
    target[2] = pixel[channels == 3 ? 0 : 2];
   }
  REQUIRE(cudaMalloc(reinterpret_cast<void**>(&input->pixels), input->bytes.size()) == cudaSuccess);
  REQUIRE(cudaMemcpyAsync(input->pixels, input->bytes.data(), input->bytes.size(), cudaMemcpyHostToDevice, input->producer.get()) == cudaSuccess);
  REQUIRE(cudaEventCreateWithFlags(&input->ready, cudaEventDisableTiming) == cudaSuccess);
  REQUIRE(cudaEventRecord(input->ready, input->producer.get()) == cudaSuccess);
  source_allocation = input;
  source = {
   input->pixels, pitch, input->bytes.size(), {width, height}, crop.value_or(img::VisualRegion{0, 0, width, height}), format, gpu.context.device(), reinterpret_cast<std::uintptr_t>(input->ready),
   raster::AssistLease::Allocation(input)
  };
  frame = workspace.Bind(source);
 }
 bool eligible(std::span<const raster::AssistLayer> layers, std::size_t layer, unsigned x, unsigned y) {
  raster::AssistSeedQuery click{layer, x, y};
  REQUIRE(workspace.Evaluate(frame, layers, {}, {}, {}, {.seed = &click}));
  return click.eligible;
 }
 Output evaluate(std::span<const raster::AssistLayer> layers, raster::AssistPreview preview, std::span<const raster::AssistInstance> candidates = {}, std::shared_ptr<const void> masks = {},
  raster::AssistSeedQuery* click = nullptr, raster::AssistCompactSelection* compact = nullptr) {
  auto out = std::make_shared<Output>();
  const auto n = source.crop.width * source.crop.height;
  if (preview.heatmap) out->rgba.resize(n * 4U);
  if (preview.selection) out->mask.resize(n);
  out->evidence.resize(candidates.size(), 42);
  out->masks = std::move(masks);
  const auto receive = [&](raster::AssistDeviceResult result, std::uintptr_t stream) {
   REQUIRE(result.extent == img::VisualExtent{source.crop.width, source.crop.height});
   const auto copy = [&](auto source_bytes, auto& destination) {
    if (!destination.empty()) REQUIRE(cudaMemcpyAsync(destination.data(), source_bytes, destination.size(), cudaMemcpyDeviceToHost, reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess);
   };
   copy(result.heatmap_rgba, out->rgba);
   copy(result.selection, out->mask);
  };
  REQUIRE(workspace.Evaluate(frame, layers, candidates, out->evidence, preview, {.custody = raster::AssistLease::Allocation(out), .seed = click, .compact_selection = compact}, receive));
  workspace.Wait();
  return std::move(*out);
 }
};
img::ImageAssistRecipe red_recipe() {
 img::ImageAssistRecipe recipe;
 recipe.color.enabled = true;
 recipe.color.swatch = {0, 1, 1};
 return recipe;
}
raster::AssistInstance pixel(unsigned x, unsigned y) { return {{float(x), float(y), float(x + 1), float(y + 1)}}; }
constexpr raster::AssistPreview selected{.layer = 0, .selection = true};
}  // namespace
TEST_CASE("compact Apply and training preserve the displayed layer's linear support", "[raster][assist][collection][cuda]") {
 namespace data = mmltk::backend::data;
 const int devices = mmltk::testsupport::checked_cuda_device_count();
 if (!devices) SKIP("no CUDA device available");
 Fixture f(devices - 1);
 constexpr unsigned width = 37, height = 3, pixels = width * height;
 const std::vector<data::RLEPair> sparse{{29, 12}, {72, 3}, {110, 1}};
 auto red_runs = sparse, expected = sparse;
 bool inverted = false;
 SECTION("disconnected selection crosses words and rows") {}
 SECTION("inverted support includes the gaps between components") {
  inverted = true;
  expected = {{0, 29}, {41, 31}, {75, 35}};
 }
 SECTION("full selection coalesces across the final partial word") { expected = red_runs = {{0, pixels}}; }
 SECTION("empty selection fits a zero run limit") {
  expected.clear();
  red_runs.clear();
 }
 f.bind(width, height, [&](unsigned x, unsigned y) {
  const auto i = y * width + x;
  return std::ranges::any_of(red_runs, [=](auto run) { return i >= run.start && i - run.start < run.length; }) ? red : blue;
 });
 const auto recipe = red_recipe();
 const std::array layers{raster::AssistLayer{&recipe, {}, 1, inverted}};
 const auto preview = f.evaluate(layers, selected);
 CHECK(f.workspace.device_capacity_bytes() == pixels);
 std::vector<std::uint8_t> dense(pixels);
 for (auto run : expected) std::fill_n(dense.begin() + run.start, run.length, 255);
 REQUIRE(preview.mask == dense);
 const auto same_runs = [](const auto& a, const auto& b) { return std::ranges::equal(std::as_bytes(std::span(a)), std::as_bytes(std::span(b))); };
 const std::vector<data::RLEPair> previous{{5, 1}};
 raster::AssistCompactSelection compact{expected.size(), previous};
 const raster::AssistPreview layer{.layer = 0};
 raster::ImageAssistWorkspace limited(f.gpu.context, pixels);
 const auto binding = limited.Bind(f.source);
 CHECK_THROWS_AS(limited.Evaluate(binding, layers, {}, {}, layer, {.compact_selection = &compact}), std::length_error);
 CHECK(same_runs(compact.runs, previous));
 CHECK(limited.device_capacity_bytes() == 0);
 if (!expected.empty()) {
  --compact.maximum_runs;
  CHECK_THROWS_AS(f.workspace.Evaluate(f.frame, layers, {}, {}, layer, {.compact_selection = &compact}), std::length_error);
  CHECK(same_runs(compact.runs, previous));
  ++compact.maximum_runs;
 }
 REQUIRE(f.workspace.Evaluate(f.frame, layers, {}, {}, layer, {.compact_selection = &compact}));
 REQUIRE(same_runs(compact.runs, expected));
 using Plane = std::array<std::uint8_t, pixels>;
 auto plane = std::shared_ptr<Plane>(mmltk::testsupport::allocate_cuda_test_object<Plane>());
 auto custody = raster::AssistLease::Allocation(plane);
 const auto copy = [&](raster::AssistDeviceResult result, std::uintptr_t stream) {
  cudaPointerAttributes attributes{};
  REQUIRE(cudaPointerGetAttributes(&attributes, result.selection) == cudaSuccess);
  CHECK(attributes.device == f.gpu.context.device());
  REQUIRE(cudaMemcpyAsync(plane.get(), result.selection, pixels, cudaMemcpyDeviceToDevice, reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess);
 };
 REQUIRE(f.workspace.Evaluate(f.frame, layers, {}, {}, selected, {.custody = custody, .compact_selection = &compact}, copy));
 const std::array masks{raster::AssistInstance{.mask = plane.get(), .mask_bytes = pixels, .mask_extent = {width, height}, .placement = {0, 0, width, height}}};
 raster::TrainingSampleImage training(f.gpu.context);
 data::SampleGeometry geometry({width, height}, {width, height}, img::resample::ImageResizeMode::Stretch);
 const auto prepared = training.Prepare(f.source, geometry, masks, custody);
 REQUIRE(prepared.masks.size() == 1);
 REQUIRE(prepared.masks.front().has_value());
 CHECK(same_runs(*prepared.masks.front(), compact.runs));
 const auto detached = training.PrepareMasks(f.source, geometry, masks, custody, compact.runs.size());
 REQUIRE(detached.size() == 1);
 REQUIRE(detached.front());
 CHECK(same_runs(*detached.front(), compact.runs));
 if (!compact.runs.empty()) CHECK_THROWS_AS(training.PrepareMasks(f.source, geometry, masks, custody, compact.runs.size() - 1), std::length_error);
 compact.runs = previous;
 std::stop_source cancel;
 const auto cancel_after_copy = [&](auto result, auto stream) {
  copy(result, stream);
  cancel.request_stop();
 };
 CHECK_FALSE(f.workspace.Evaluate(f.frame, layers, {}, {}, selected, {.custody = custody, .compact_selection = &compact}, cancel_after_copy, cancel.get_token()));
 CHECK(same_runs(compact.runs, previous));
}
TEST_CASE("training mask preparation admits the last representable instance and frame runs", "[raster][collection][cuda]") {
 if (!mmltk::testsupport::checked_cuda_device_count()) SKIP("no CUDA device available");
 Fixture f;
 constexpr unsigned width = 512, height = 256, pixels = width * height;
 static_assert(pixels / 2 == UINT16_MAX + 1U);
 f.bind(width, height, [](unsigned, unsigned) { return black; });
 raster::TrainingSampleImage training(f.gpu.context);
 mmltk::backend::data::SampleGeometry geometry({width, height}, {width, height}, img::resample::ImageResizeMode::Stretch);
 using Plane = std::array<std::uint8_t, pixels>;
 auto device = std::shared_ptr<Plane>(mmltk::testsupport::allocate_cuda_test_object<Plane>());
 const auto custody = raster::AssistLease::Allocation(device);
 std::vector<std::uint8_t> binary(pixels);
 for (unsigned i = 0; i < pixels; i += 2) binary[i] = 255;
 REQUIRE(cudaMemcpy(device.get(), binary.data(), pixels, cudaMemcpyHostToDevice) == cudaSuccess);
 const raster::AssistInstance mask{.mask = device.get(), .mask_bytes = pixels, .mask_extent = {width, height}, .placement = {0, 0, width, height}};
 CHECK_THROWS_AS(training.Prepare(f.source, geometry, std::span(&mask, 1), custody), std::length_error);
 REQUIRE(cudaMemset(reinterpret_cast<std::uint8_t*>(device.get()) + pixels - 2, 0, 1) == cudaSuccess);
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
TEST_CASE("clean pitch crop and asymmetric HSV support drive independent signed evidence and previews", "[raster][assist][cuda]") {
 if (!mmltk::testsupport::checked_cuda_device_count()) SKIP("no CUDA device available");
 Fixture f;
 for (auto format : {raster::AssistPixelFormat::Bgr8, raster::AssistPixelFormat::Rgba8}) {
  const std::array colors{red, Rgb{255, 0, 51}, Rgb{255, 51, 0}, Rgb{120, 120, 120}, Rgb{0, 255, 255}};
  f.bind(9, 5, [&](unsigned x, unsigned y) { return y == 2 && x >= 2 && x < 7 ? colors[x - 2] : black; }, format, img::VisualRegion{2, 2, 5, 2});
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
  products = f.evaluate(layers, {.layer = 0, .opacity = .5F, .heatmap = true, .selection = true}, instances, {}, nullptr, &compact);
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
    const auto opposite = f.evaluate(std::array{raster::AssistLayer{&antipodal}}, selected, instances);
    CHECK(opposite.evidence[4] == 1.F);
    CHECK(opposite.mask[4] == 255);
   }
  }
  const std::array opposing{raster::AssistLayer{&recipe}, raster::AssistLayer{&recipe, {}, 1}, raster::AssistLayer{&recipe, {}, -1}};
  CHECK(f.evaluate(opposing, {}, instances).evidence[0] == 1.F);  // Clamp after the sum.
  CHECK(f.evaluate(std::span(opposing).last(2), {}, instances).evidence == std::vector<float>(5, 0));
 }
}
TEST_CASE("connected operations respect eligible components domains polarity and pixel radius", "[raster][assist][cuda]") {
 if (!mmltk::testsupport::checked_cuda_device_count()) SKIP("no CUDA device available");
 Fixture f;
 f.bind(25, 17, [](unsigned x, unsigned y) { return ((x == 6 && y >= 3 && y <= 9) || (y == 6 && x >= 3 && x <= 9) || (x == 10 && y == 7) || (x == 19 && y == 7)) ? red : black; });
 auto recipe = red_recipe();
 recipe.connected = true;
 const auto seed = [](unsigned x, unsigned y, img::AssistSeedOperation mode = img::AssistSeedOperation::Add) { return img::AssistSeed{mode, x, y}; };
 recipe.seeds = {seed(6, 6)};
 raster::AssistLayer layer{&recipe};
 const auto run = [&] { return f.evaluate(std::span(&layer, 1), selected).mask; };
 const auto eligible = [&](unsigned x, unsigned y) { return f.eligible(std::span(&layer, 1), 0, x, y); };
 const auto at = [](unsigned x, unsigned y) { return y * 25 + x; };
 CHECK(eligible(6, 6));
 CHECK_FALSE(eligible(8, 8));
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
 REQUIRE(f.workspace.Evaluate(f.frame, std::span(&layer, 1), {}, {}, {.layer = 0}, {.compact_selection = &connected}));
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
 const auto transparent = f.evaluate(std::span(&layer, 1), {.layer = 0, .opacity = 0, .heatmap = true, .selection = true}, {}, {}, &inverted);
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
 f.bind(25, 17, [](unsigned x, unsigned y) { return x >= 3 && x < 12 && y >= 3 && y < 12 && !(x == 7 && y == 7) ? red : black; });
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
 const auto feathered = f.evaluate(std::span(&layer, 1), {.layer = 0, .heatmap = true, .monochrome = true}, support);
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
TEST_CASE("luminance derivatives expose thin Canny hysteresis and connected barriers", "[raster][assist][cuda]") {
 if (!mmltk::testsupport::checked_cuda_device_count()) SKIP("no CUDA device available");
 Fixture f;
 bool transpose = false, inverted = false;
 SECTION("vertical rising edges") {}
 SECTION("horizontal rising edges") { transpose = true; }
 SECTION("vertical falling edges") { inverted = true; }
 SECTION("horizontal falling edges") { transpose = inverted = true; }
 constexpr unsigned w = 64, h = 49;
 f.bind(transpose ? h : w, transpose ? w : h, [&](unsigned x, unsigned y) {
  if (transpose) std::swap(x, y);
  std::uint8_t v = (x >= 14 && x < 32) ? (y < 21 || y > 26 ? 240 : 90) : (x >= 47 && x < 54 ? 70 : 0);
  if (inverted) v = 255 - v;
  return Rgb{v, v, v};
 });
 img::ImageAssistRecipe recipe;
 recipe.edge = {.algorithm = img::AssistEdgeAlgorithm::Canny, .low = .12F, .high = .65F};
 const std::array layers{raster::AssistLayer{&recipe}};
 const auto mask = [&] { return f.evaluate(layers, selected).mask; };
 const auto at = [&](unsigned x, unsigned y) { return transpose ? x * h + y : y * w + x; };
 const auto count = [&](const auto& pixels, unsigned y, unsigned a, unsigned b) {
  unsigned n = 0;
  for (auto x = a; x < b; ++x) n += pixels[at(x, y)] == 255;
  return n;
 };
 const auto eligible = [&](unsigned x, unsigned y) { return f.eligible(layers, 0, transpose ? y : x, transpose ? x : y); };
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
TEST_CASE("binary and model mask support take precedence over continuous clipped boxes", "[raster][assist][cuda]") {
 if (!mmltk::testsupport::checked_cuda_device_count()) SKIP("no CUDA device available");
 Fixture f;
 f.bind(8, 3, [](unsigned x, unsigned y) { return y == 1 && x == 2 ? red : blue; });
 auto recipe = red_recipe();
 const std::array layer{raster::AssistLayer{&recipe}};
 // The mask placement covers x = 2..5. Positive logits at its first two
 // centres select one red and one blue regardless of the candidate's box.
 std::array<raster::AssistInstance, 21> candidates{};
 const auto test_mask = [&]<class T, std::size_t N>(const std::array<T, N>& values, raster::AssistMaskFormat format) {
  auto owner = mmltk::testsupport::allocate_cuda_test_object<std::array<T, N>>();
  auto device = std::shared_ptr<std::array<T, N>>(std::move(owner));
  REQUIRE(cudaMemcpy(device.get(), values.data(), sizeof(values), cudaMemcpyHostToDevice) == cudaSuccess);
  auto& first = candidates[0];
  first = {.box = {7, 0, 8, 1}, .mask = device.get(), .mask_bytes = sizeof(values), .format = format, .mask_extent = {N, 1}, .placement = {2, 1, 4, 1}};
  candidates.fill(first);
  candidates[2] = {{-4, .5F, 2.5F, 1.5F}};  // excludes x = 2 and the next row on their right/bottom boundaries
  candidates[3] = {{2.5F, 1.5F, 3.5F, 2.5F}};
  candidates[4] = {{-8, -8, -4, -4}};
  auto e = f.evaluate(layer, {}, candidates, device).evidence;
  CHECK(e.front() == .5F);
  CHECK(e.back() == .5F);
  CHECK(e[2] == 0.F);
  CHECK(e[3] == 1.F);
  CHECK(e[4] == 0.F);
  REQUIRE(cudaMemset(device.get(), 0, sizeof(values)) == cudaSuccess);
  candidates[0].box = {2, 1, 3, 2};
  CHECK(f.evaluate(layer, {}, std::span(candidates).first(1), device).evidence[0] == 1.F);
 };
 test_mask(std::array<std::uint8_t, 4>{255, 255, 0, 0}, raster::AssistMaskFormat::Binary8);
 test_mask(std::array<float, 2>{1, -1}, raster::AssistMaskFormat::Logits32);
 test_mask(std::array<__half, 2>{__float2half(1), __float2half(-1)}, raster::AssistMaskFormat::Logits16);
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
  f.bind(width, rows, [=](unsigned x, unsigned y) { return x == width - 1 && y == rows - 1 ? red : blue; });
  recipe.seeds = {{img::AssistSeedOperation::Add, width - 1, rows - 1}};
  const std::array support{raster::AssistInstance{}, raster::AssistInstance{{0, 0, float(width), float(rows)}}, pixel(width - 1, rows - 1)};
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
  CHECK(f.evaluate(mixed_layers, {}, std::span(support).first(1), {}, &click).evidence.front() == 0.F);
  CHECK_FALSE(click.eligible);
 }
}
TEST_CASE("frame bindings, cancellation and failed consumers retain CUDA custody to completion", "[raster][assist][cuda][resources]") {
 if (!mmltk::testsupport::checked_cuda_device_count()) SKIP("no CUDA device available");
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
 CHECK_FALSE(f.workspace.Evaluate(f.frame, layer, instances, values, {}, {.seed = &click}, {}, stop.get_token()));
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
 CHECK_THROWS_AS(f.workspace.Evaluate(f.frame, layer, {}, {}, {}, {.seed = &invalid_click}), std::invalid_argument);
 invalid_click = {0, 37, 0};
 CHECK_THROWS_AS(f.workspace.Evaluate(f.frame, layer, {}, {}, {}, {.seed = &invalid_click}), std::invalid_argument);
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
 cudaEvent_t after{};
 REQUIRE(cudaEventCreateWithFlags(&after, cudaEventDisableTiming) == cudaSuccess);
 auto receiver = std::make_shared<int>(0);
 std::weak_ptr<int> retained = receiver;
 const auto record = [&](raster::AssistDeviceResult image, std::uintptr_t stream) {
  REQUIRE(image.heatmap_rgba != nullptr);
  REQUIRE(cudaEventRecord(after, reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess);
 };
 // Even if a consumer throws after enqueuing its last command, the exception
 // must not release its destination or a candidate mask before that command.
 values[0] = 7;
 CHECK_THROWS_AS(f.workspace.Evaluate(f.frame, layer, instances, values, {.heatmap = true}, {.custody = raster::AssistLease::Allocation(receiver), .seed = &click},
                  [&](auto image, auto stream) {
  record(image, stream);
  throw std::runtime_error("consumer refused after enqueue");
 }),
  std::runtime_error);
 CHECK(values[0] == 7.F);
 CHECK(click.eligible);
 CHECK(cudaEventQuery(after) == cudaSuccess);
 recipe.connected = false;
 REQUIRE(f.workspace.Evaluate(f.frame, layer, {}, {}, {.heatmap = true}, {raster::AssistLease::Allocation(receiver)}, record));
 receiver.reset();
 CHECK_FALSE(retained.expired());
 f.workspace.Wait();
 CHECK(cudaEventQuery(after) == cudaSuccess);
 CHECK(retained.expired());
 {
  raster::ImageAssistWorkspace temporary(f.gpu.context, 1U << 20);
  const auto binding = temporary.Bind(f.source);
  REQUIRE(temporary.Evaluate(binding, layer, {}, {}, {.heatmap = true}, {f.source.custody}, record));
 }
 CHECK(cudaEventQuery(after) == cudaSuccess);
 REQUIRE(cudaEventDestroy(after) == cudaSuccess);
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
  if (budget > plane_bytes) CHECK(small.device_capacity_bytes() > plane_bytes);
  CHECK(query_pixel(0));
  frame = small.Bind(f.source);
  CHECK(small.Pick(frame, 0, 0) == blue_swatch);
  CHECK_FALSE(query_pixel(0));
  CHECK(query_pixel(1));
  CHECK(small.device_capacity_bytes() <= budget);
 }
}
namespace {
struct ReadFacts {
 gpu::ImageProductReadCompletion* access{};
 unsigned completed{}, quarantined{};
};
struct ObservedProductRead {
 ObservedProductRead(gpu::BorrowedImageProductReadView view, std::shared_ptr<ReadFacts> observed) : read(std::move(view)), facts(std::move(observed)) { facts->access = &read; }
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
TEST_CASE("assist retires counted image access and retains unproved physical reads", "[raster][assist][cuda][resources]") {
 if (!mmltk::testsupport::checked_cuda_device_count()) SKIP("no CUDA device available");
 bool terminal = false, shared_read = false, query = false, read_selection = false, completed_rgba = false;
 SECTION("completed RGBA product releases its clean plane after consumer settlement") { completed_rgba = true; }
 SECTION("completed RGBA product quarantines its clean plane after terminal failure") { completed_rgba = terminal = true; }
 SECTION("completed consumer failure releases the borrow normally") {}
 SECTION("terminal source and submission release independent reader counts") { terminal = true; }
 SECTION("one read shared by source and submission detaches once") { terminal = shared_read = true; }
 SECTION("terminal consumer quarantines the submission after the seed copy settles") { terminal = query = true; }
 SECTION("terminal consumer quarantines the submission after occupied selection words settle") { terminal = read_selection = true; }
 gpu::test_support::IsolatedTestDevice device{gpu::test_support::selected_test_device(0, mmltk::common::system::NumaTopology::Capture())};
 device.context.Bind();
 gpu::ImageStream producer_stream(device.context);
 auto retirement = std::make_shared<gpu::ImageProductRetirement>();
 auto producer = std::make_unique<gpu::ImageProductBuffer>(device.context, gpu::ImageProductLayout::Clean, retirement);
 producer->Publish(producer_stream, 8, 8, [](auto plane, auto, auto stream) {
  REQUIRE(cudaMemset2DAsync(reinterpret_cast<void*>(plane.data), plane.descriptor.pitch_bytes, 255, plane.descriptor.row_bytes(), plane.descriptor.height, reinterpret_cast<cudaStream_t>(stream)) ==
          cudaSuccess);
 });
 producer_stream.Synchronize();
 const auto source_read = std::make_shared<ReadFacts>();
 const auto submission_read = shared_read ? source_read : std::make_shared<ReadFacts>();
 // This fixture reports a terminal outcome on a healthy CUDA stream. If a
 // check fails, settle the real work and unblock the producer before unwinding.
 mmltk::testsupport::ScopedTestCleanup finish{[&] {
  for (const auto& facts : {source_read, submission_read}) {
   if (facts->access && facts->access->pending()) {
    CUDA_ASSERT_OK(cudaDeviceSynchronize());
    facts->access->Complete();
   }
  }
 }};
 cudaEvent_t marker{};
 REQUIRE(cudaEventCreateWithFlags(&marker, cudaEventDisableTiming) == cudaSuccess);
 mmltk::testsupport::ScopedTestCleanup release_marker{[&] { CUDA_ASSERT_OK(cudaEventDestroy(marker)); }};
 {
  raster::ImageAssistWorkspace workspace(device.context, 1U << 20);
  auto view = producer->Borrow();
  const auto plane = view.plane(0).plane();
  const auto pitch = plane.descriptor.pitch_bytes;
  const auto extent = img::VisualExtent{8, 8};
  const auto crop = img::VisualRegion{0, 0, 8, 8};
  const auto device_id = view.plane(0).device();
  auto image = completed_rgba ? raster::AssistImage::FromCompletedRgba(std::move(view))
                              : raster::AssistImage{
                                 reinterpret_cast<const std::uint8_t*>(plane.data), pitch, pitch * 8, extent, crop, raster::AssistPixelFormat::Rgba8, device_id, 0,
                                 raster::AssistLease::Read<ObservedProductRead>(std::move(view), source_read)
                                };
  CHECK(image.pixels == reinterpret_cast<const std::uint8_t*>(plane.data));
  CHECK(image.pitch_bytes == pitch);
  CHECK(image.allocation_bytes == pitch * 8);
  CHECK(image.extent == extent);
  CHECK(image.crop == crop);
  CHECK(image.device == device_id);
  CHECK(image.ready_event == 0);
  CHECK(image.format == raster::AssistPixelFormat::Rgba8);
  raster::AssistSubmission submission{shared_read ? image.custody : raster::AssistLease::Read<ObservedProductRead>(producer->Borrow(), submission_read)};
  const auto binding = workspace.Bind(std::move(image));
  auto recipe = red_recipe();
  recipe.connected = query;
  raster::AssistSeedQuery click{0, 1, 1, true};
  if (query) submission.seed = &click;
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
   REQUIRE(cudaEventRecord(marker, reinterpret_cast<cudaStream_t>(stream)) == cudaSuccess);
   if (terminal) throw gpu::CudaContextFailure(true);
   throw std::runtime_error("consumer declined after submitting work");
  };
  const auto submit = [&] { return workspace.Evaluate(binding, layers, {}, {}, preview, std::move(submission), consumer); };
  if (terminal) {
   CHECK_THROWS_AS(submit(), gpu::CudaContextFailure);
   CHECK_THROWS_AS(workspace.Wait(), gpu::CudaContextFailure);
  } else {
   CHECK_THROWS_AS(submit(), std::runtime_error);
   CHECK(cudaEventQuery(marker) == cudaSuccess);
   workspace.ReleaseFrame(binding);
  }
  if (query) CHECK(click.eligible);
  if (read_selection) {
   REQUIRE(compact.runs.size() == 1);
   CHECK(compact.runs.front().start == 9);
   CHECK(compact.runs.front().length == 2);
  }
 }
 REQUIRE(cudaEventSynchronize(marker) == cudaSuccess);
 for (const auto& facts : {source_read, submission_read}) {
  if (completed_rgba && facts == source_read) continue;
  CHECK(facts->completed == unsigned(!terminal));
  CHECK(facts->quarantined == unsigned(terminal));
  REQUIRE((!facts->access || !facts->access->pending()));
 }
 CHECK(producer->Borrow().valid() == !terminal);
 producer.reset();  // Joins counted reads even when terminal storage stays alive.
 CHECK(retirement->Retire().completion_reached == !terminal);
}
