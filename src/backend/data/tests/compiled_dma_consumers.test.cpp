#include "frameworks/gpu/tests/dma_test_fixture.h"
#include <optional>
#include "compiled/compiled_file_utils.h"
#include "compiled/compiled_migration.h"
#include "compiled/compiled_object_manifest.h"
#include "compiled/compiled_projection.h"
#include "loading/dataset_index_schedule.h"
#include "loading/dataset_loader.h"
#include "compiled/compiled_dataset.h"
#include "compiled/compiled_file_layout.h"
#include "compiled/compiled_format.h"
#include "compiler/compile_output_options.h"
#include "loading/compiled_slice.h"
#include "loading/compiled_slice_integrity.h"
#include "loading/compiled_source_reader.h"
#include "loading/compiled_transfer.h"
#include "loading/data_loading_options.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include <chrono>
#include <cstddef>
#include <span>
#include "test_fixture.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include "test_support/gpu/cuda_test_utils.hpp"
#include <cuda_runtime.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mmltk::backend::data {
namespace {
namespace gpu = frameworks::gpu;

auto occupy_all_slots(gpu::DeviceDmaPool& pool) {
  std::array<gpu::DeviceDmaPool::Lease, gpu::kDmaSlots> leases;
  for (auto& lease : leases) {
    lease = pool.Reserve(CompiledSourceReader::legacy_request(gpu::kDmaSlotBytes));
    REQUIRE(lease);
  }
  return leases;
}

TEST_CASE("Compiled slice integrity follows logical rows across partial SHA blocks",
          "[data][dma_consumers]") {
  const mmltk::testsupport::ScopedTempDir root("compiled-slice-integrity");
  const auto path = root / "samples.bin";
  const std::array pixels{std::array{.25F, std::numeric_limits<float>::infinity(), .5F},
                          std::array{.5F, .75F, 1.F}};
  const auto layout = compute_file_layout(pixels.size(), sizeof(pixels.front()));
  const std::array<std::string, 1> names{"background"};
  const auto header = make_file_header({2, 1, 1, 3, 0, layout.image_stride}, names, layout);
  {
    const auto file = testsupport::create_compiled_fixture_file(path, header);
    std::array<ImageEntry, 2> entries{};
    for (unsigned i = 0; i < entries.size(); ++i) {
      entries[i] = {.status = ImageStatus::Eligible,
                    .original_width = 1,
                    .original_height = 1,
                    .pixel_offset = layout.dense_pixel_offset(i)};
      file.pwrite_all(pixels[i].data(), layout.image_stride, entries[i].pixel_offset);
    }
    file.pwrite_all(entries.data(), layout.index_size, layout.index_offset);
  }
  const auto source = CompiledDataset::open(path);
  auto* pool = &gpu::test_support::bound_dma_pool(gpu::DeviceDmaSession::Application());
  gpu::ImageStream stream(pool->context());
  const auto native = reinterpret_cast<cudaStream_t>(stream.native_handle());
  std::optional<CompiledTransferWindow> initial(std::in_place);
  CompiledSourceReader reader(source, *pool, data_loading_options(SourceTransfer::H2d));
  const auto& retained = initial->counts();
  initial.reset();  // The reader retains this counter storage through its last use.
  CompiledTransferWindow independent;

  struct Result {
    CalibrationHash hash;
    unsigned first_bad;
  };

  Result* device = nullptr;
  MMLTK_REQUIRE_CUDA(cudaMalloc(&device, sizeof(Result)));
  const std::unique_ptr<Result, decltype(&cudaFree)> storage(device, &cudaFree);
  MMLTK_REQUIRE_CUDA(cudaMemsetAsync(&device->first_bad, 0xff, sizeof(unsigned), native));
  const std::array draws{TensorDraw{1}, TensorDraw{0}, TensorDraw{0}};
  common::io::Sha256Hasher expected;
  reader.together(draws, native, [&](std::span<const CompiledSlice> slices) {
    REQUIRE(slices.size() == draws.size());
    CHECK(slices[1].fragments[0] == slices[2].fragments[0]);
    // The last partial block has 60 bytes and needs a second padding block.
    constexpr auto capacity = static_cast<unsigned>(sizeof(CalibrationPrefix::bytes));
    constexpr std::array lengths{capacity, 19U, 5U};
    REQUIRE(append_calibration(&device->hash, {.count = capacity + 1}, slices[0], true, false,
                               native) == cudaErrorInvalidValue);
    for (unsigned i = 0; i < draws.size(); ++i) {
      CalibrationPrefix prefix{.count = lengths[i]};
      prefix.bytes[prefix.count - 1] = static_cast<std::uint8_t>(i + 1);
      expected.Update({prefix.bytes, prefix.count});
      expected.Update({reinterpret_cast<const std::uint8_t*>(pixels[draws[i].sample].data()),
                       layout.image_stride});
      REQUIRE(append_calibration(&device->hash, prefix, slices[i], i == 0, i + 1 == draws.size(),
                                 native) == cudaSuccess);
      REQUIRE(check_calibration(slices[i], i, &device->first_bad, native) == cudaSuccess);
    }
  });
  stream.Synchronize();
  Result result{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(&result, device, sizeof(result), cudaMemcpyDeviceToHost));
  CHECK(std::ranges::equal(result.hash.digest, expected.Finish()));
  CHECK(result.first_bad == 1);
  CHECK(retained.host.load() == 2 * layout.image_stride);
  CHECK(retained.aliases.load() == 1);
  CHECK(independent.counts().host.load() == 0);
  CHECK(independent.counts().aliases.load() == 0);
  // A throwing default-stream consumer must return both exclusive grants
  // before the next simultaneous group is admitted.
  const auto callbacks = pool->available_callbacks();
  REQUIRE_THROWS_AS(reader.together(draws, nullptr,
                                    [](std::span<const CompiledSlice>) {
                                      throw std::domain_error("default stream consumer");
                                    }),
                    std::domain_error);
  CHECK(pool->available_callbacks() == callbacks);
  reader.together(draws, nullptr, [&](std::span<const CompiledSlice> slices) {
    REQUIRE(slices.size() == draws.size());
    CHECK(slices.front().complete());
    CHECK(slices[1].contiguous() == slices[2].contiguous());
    CHECK(slices.front().bytes == sizeof(pixels.front()));
  });
  CHECK(pool->available_callbacks() == callbacks);
}

TEST_CASE("Projected training batches and grouped transfers consume the same resized color planes",
          "[data][compiled_consumers]") {
  const mmltk::testsupport::ScopedTempDir root("compiled-project-loader");
  const auto input = testsupport::projection_source(root.path());
  const auto output = root / "projected";
  constexpr std::string_view names[]{"person", "reserved"};
  (void)project_compiled_dataset(input, output, 32, names);
  auto& pool = gpu::test_support::bound_dma_pool(gpu::DeviceDmaSession::Application());
  DatasetLoader loader({.compiled_path = (output / "train.bin").string(),
                        .batch_size = 2,
                        .shuffle = false,
                        .device_id = pool.context().device()});
  const auto& source = *loader.compiled_source();
  REQUIRE_THROWS(
      CompiledSourceReader(source, pool, data_loading_options(SourceTransfer::DmaRequired)));
  REQUIRE(loader.reader().actual() == SourceTransfer::H2d);
  auto schedule = std::make_shared<DatasetIndexSchedule>();
  schedule->image_indices = {1, 0};
  loader.begin_epoch(schedule);
  Batch batch;
  REQUIRE(loader.next_batch(batch));
  loader.wait_batch(batch);
  const auto host = loader.host_images(batch);
  std::vector<float> device(host.size());
  const auto stride = loader.image_stride();
  CHECK(batch.annotation_views != nullptr);
  CHECK(batch.annotations(0).labels.size() == 1);
  CHECK(batch.annotations(1).labels.size() == 2);
  CHECK(batch.annotations(0).labels.front().bbox_x1 == 5.F);
  CHECK(batch.annotations(0).runs.size() == 10);
  CHECK(cudaMemcpy(device.data(), batch.device_images, host.size_bytes(), cudaMemcpyDeviceToHost) ==
        cudaSuccess);
  CHECK(std::ranges::equal(device, host));
  loader.release_batch(batch);
  loader.synchronize();
  std::vector<float> scratch;
  for (std::size_t i = 0; i < schedule->image_indices.size(); ++i) {
    const auto expected = source.cpu_pixels(schedule->image_indices[i], scratch);
    CHECK(std::memcmp(device.data() + i * stride / sizeof(float), expected.data(), stride) == 0);
  }
  std::vector<float> grouped(device.size());
  const std::array draws{TensorDraw{1}, TensorDraw{0}};
  loader.reader().together(draws, nullptr, [&](std::span<const CompiledSlice> slices) {
    REQUIRE(slices.size() == 2);
    for (std::size_t i = 0; i < slices.size(); ++i) {
      CHECK(slices[i].row_stride == 32 * sizeof(float));
      MMLTK_REQUIRE_CUDA(cudaMemcpy(grouped.data() + i * stride / sizeof(float),
                                    slices[i].contiguous(), stride, cudaMemcpyDeviceToHost));
    }
  });
  CHECK(grouped == device);
}

TEST_CASE("Explicit physical shares retain unequal draw boundaries and Resume across empty ranks",
          "[data][dma_consumers]") {
  const mmltk::testsupport::ScopedTempDir root("unequal-physical-draws");
  const testsupport::FixtureSpec spec{.root_dir = (root / "input").string(),
                                      .width = 11,
                                      .height = 7,
                                      .num_images = 6,
                                      .background_images = 2,
                                      .pixel_evidence = true};
  testsupport::create_compiled_fixture(spec, false);
  DatasetLoader loader({.compiled_path = testsupport::compiled_bin_path(spec),
                        .batch_size = 3,
                        .shuffle = false,
                        .prefetch_factor = 3,
                        .loading = data_loading_options(SourceTransfer::H2d)});
  auto schedule = std::make_shared<DatasetIndexSchedule>();
  schedule->image_indices = {2, 0, 5, 5, 3, 1};
  schedule->draw_keys = {21, 22, 23, 24, 25, 26};
  schedule->microbatch_keys = {101, 102, 103, 104, 105};
  schedule->batch_offsets = {0, 2, 2, 5, 6, 6};
  const auto check = [&](std::size_t resume) {
    loader.begin_epoch(schedule, resume);
    CHECK(loader.admitted_images() == schedule->image_indices.size() - resume);
    Batch batch;
    std::size_t delivered{};
    for (std::size_t draw = 0; draw + 1 < schedule->batch_offsets.size(); ++draw) {
      const auto begin = schedule->batch_offsets[draw], end = schedule->batch_offsets[draw + 1];
      const auto view = schedule->draw_range(draw, 3, 0, end - begin);
      REQUIRE(view);
      if (begin < resume || begin == end)
        continue;
      REQUIRE(loader.next_batch(batch));
      REQUIRE(batch.num_images == end - begin);
      CHECK(batch.microbatch_key == schedule->microbatch_keys[draw]);
      CHECK(std::ranges::equal(batch.draw_keys, view->local.draw_keys));
      CHECK(std::ranges::equal(std::span(batch.image_indices, batch.num_images),
                               view->local.image_indices));
      loader.wait_batch(batch);
      const auto bytes = batch.image_capacity_bytes;
      std::vector<float> actual(bytes / sizeof(float));
      MMLTK_REQUIRE_CUDA(
          cudaMemcpy(actual.data(), batch.device_images, bytes, cudaMemcpyDeviceToHost));
      const auto stride = loader.image_stride();
      for (std::size_t i = 0; i < batch.num_images; ++i)
        CHECK(std::memcmp(reinterpret_cast<const std::byte*>(actual.data()) + i * stride,
                          loader.image_pixels(batch.image_indices[i]), stride) == 0);
      delivered += batch.num_images;
      loader.release_batch(batch);
    }
    CHECK(delivered == loader.admitted_images());
    CHECK_FALSE(loader.next_batch(batch));
    loader.synchronize();
  };
  check(0);
  check(2);
  check(6);
  REQUIRE_THROWS_AS(loader.begin_epoch(schedule, 1), std::invalid_argument);
  auto invalid = std::make_shared<DatasetIndexSchedule>(*schedule);
  invalid->batch_offsets[1] = 4;
  REQUIRE_THROWS_AS(loader.begin_epoch(invalid), std::invalid_argument);
  invalid->batch_offsets = {0, 6};
  REQUIRE_THROWS_AS(loader.begin_epoch(invalid), std::invalid_argument);
  auto empty = std::make_shared<DatasetIndexSchedule>();
  empty->batch_offsets = {0, 0, 0};
  empty->microbatch_keys = {1001, 1002};
  loader.begin_epoch(empty);
  CHECK(loader.num_batches() == 0);
  Batch batch;
  CHECK_FALSE(loader.next_batch(batch));
}

TEST_CASE("Discarded compact epochs return every unused writer and align following rows",
          "[data][dma_consumers]") {
  const mmltk::testsupport::ScopedTempDir root("compact-epochs");
  const testsupport::FixtureSpec spec{.root_dir = (root / "input").string(),
                                      .width = 11,
                                      .height = 7,
                                      .num_images = 4,
                                      .background_images = 2,
                                      .pixel_evidence = true};
  testsupport::create_compiled_fixture(spec, false);
  auto* pool = &gpu::test_support::bound_dma_pool(gpu::DeviceDmaSession::Application());
  const auto odd = CompiledSourceReader::legacy_request(11 * 7 * 12);
  REQUIRE(odd.valid());
  REQUIRE(odd.key.useful_bytes == 924);
  {
    auto preceding = pool->Reserve(odd);
    REQUIRE(preceding);
    auto following = pool->Reserve(CompiledSourceReader::legacy_request(12 * 7 * 12));
    REQUIRE(following);
    REQUIRE(following.grant().arena_offset() % 16 == 0);
  }
  DatasetLoader loader({.compiled_path = testsupport::compiled_bin_path(spec),
                        .batch_size = 1,
                        .shuffle = false,
                        .prefetch_factor = 4,
                        .loading = data_loading_options(SourceTransfer::H2d)});
  loader.begin_epoch();
  loader.synchronize();
  auto schedule = std::make_shared<DatasetIndexSchedule>();
  schedule->image_indices = {0};
  loader.begin_epoch(schedule);
  loader.synchronize();
  loader.begin_epoch(schedule, 1);
  loader.synchronize();
  Batch empty;
  REQUIRE_FALSE(loader.next_batch(empty));
  auto all = occupy_all_slots(*pool);
}

TEST_CASE("Physical 2016-square donor pairs replan a displaced clean tail",
          "[data][dma_consumers][dma_slots]") {
  const mmltk::testsupport::ScopedTempDir root("physical-split-tail");
  const auto run = [&](bool raw) {
    testsupport::PhysicalTargets targets(raw, root.path());
    const testsupport::FixtureSpec spec{.root_dir = (root / "input").string(),
                                        .width = 2016,
                                        .height = 2016,
                                        .num_images = 4,
                                        .background_images = 2};
    testsupport::create_compiled_fixture(spec, false);
    const auto source = CompiledDataset::open(
        targets.publish(testsupport::compiled_bin_path(spec), root / "physical"));
    auto* pool = &testsupport::qualified_dma_pool(source);
    CompiledSourceReader reader(source, *pool, data_loading_options(SourceTransfer::DmaRequired));
    auto reservation = pool->ReserveCapture(1);
    gpu::ImageStream stream(pool->context());
    const auto native = reinterpret_cast<cudaStream_t>(stream.native_handle());
    const std::array draws{TensorDraw{2}, TensorDraw{3}};
    {
      std::array<gpu::DeviceDmaPool::Lease, 9> clear;
      for (auto& lease : clear) {
        lease = pool->Reserve(CompiledSourceReader::legacy_request(gpu::kDmaSlotBytes));
        REQUIRE(lease);
      }
    }
    auto prefix = pool->Reserve(CompiledSourceReader::legacy_request(3145728U));
    REQUIRE(prefix);
    reader.prefetch(std::span(draws).first(1));
    prefix = {};
    reader.together(draws, native, [](std::span<const CompiledSlice> rows) {
      REQUIRE(rows.size() == 2);
      REQUIRE(rows[0].fragments[4]);
      REQUIRE(rows[1].fragments[4]);
      for (const auto& row : rows) {
        CHECK(row.complete());
        CHECK(row.bytes == 2016U * 2016U * 3U * sizeof(float));
        CHECK_FALSE(row.fragments[5]);
      }
      CHECK(rows[0].fragments[4] != rows[1].fragments[4]);
    });
    stream.Synchronize();
  };
  SECTION("authorized file") {
    run(false);
  }
  SECTION("enrolled raw") {
    run(true);
  }
}

TEST_CASE("Independent 2048-square lanes shrink before a capture reservation",
          "[data][dma_consumers][dma_slots]") {
  const mmltk::testsupport::ScopedTempDir root("independent-source-prefix");
  const testsupport::FixtureSpec spec{.root_dir = (root / "input").string(),
                                      .width = 2048,
                                      .height = 2048,
                                      .num_images = 2,
                                      .background_images = 1};
  testsupport::create_compiled_fixture(spec, false);
  const auto source = CompiledDataset::open(testsupport::compiled_bin_path(spec));
  auto* pool = &gpu::test_support::bound_dma_pool(gpu::DeviceDmaSession::Application());
  auto reservation = pool->ReserveCapture(1);
  CompiledSourceReader reader(source, *pool, data_loading_options(SourceTransfer::H2d));
  gpu::ImageStream stream(pool->context());
  auto native = reinterpret_cast<cudaStream_t>(stream.native_handle());
  const std::array rows{TensorDraw{1}, TensorDraw{0}};
  unsigned visited{};
  const auto consume = [&](std::span<const CompiledSlice> slices) {
    REQUIRE(slices.size() == 1);
    CHECK(slices.front().sample == rows[visited].sample);
    ++visited;
  };
  REQUIRE(reader.prefix(rows, native, consume) == 1);
  REQUIRE(reader.prefix(std::span(rows).last(1), native, consume) == 1);
  REQUIRE(visited == 2);
  REQUIRE_THROWS_AS(reader.together(rows, native, consume), std::invalid_argument);
  stream.Synchronize();
}

static void check_ranged_epochs(std::optional<bool> backend) {
  const mmltk::testsupport::ScopedTempDir root("compiled-range-consumers");
  const testsupport::FixtureSpec spec{.root_dir = (root / "input").string(),
                                      .width = 1024,
                                      .height = 1024,
                                      .num_images = 4,
                                      .background_images = 2};
  testsupport::create_compiled_fixture(spec, false);
  const auto original = testsupport::compiled_bin_path(spec);
  const auto volume = root / "objects";
  REQUIRE(std::filesystem::create_directory(volume));
  const auto output = root / "dataset";
  const std::array splits{CompiledSplitSource{"train", original}};
  std::optional<testsupport::PhysicalTargets> targets;
  if (backend) {
    targets.emplace(*backend, root.path());
    REQUIRE(targets->publish(original, output) == output / "train.bin");
  } else {
    const auto publication = migrate_compiled_dataset(
        splits, output,
        {.format = CompileFormat::Tensor13, .shards = 1, .destinations = {volume.string()}});
    REQUIRE(publication.images == 4);
  }
  CompiledSources sources;
  REQUIRE(sources.enumerate(output).size() == 1);
  auto source = std::make_shared<CompiledDataset>(
      CompiledDataset::open(sources.select(output / "train.bin")));
  sources.require_unchanged();
  REQUIRE(source->header().image_stride > gpu::kDmaSlotBytes);
  auto* parent = backend ? &testsupport::qualified_dma_pool(*source)
                         : &gpu::test_support::bound_dma_pool(gpu::DeviceDmaSession::Application());
  const auto backing = parent->backing();
  const auto stride = source->header().image_stride;
  const auto elements = stride / sizeof(float);
  const auto old = CompiledDataset::open(original);
  REQUIRE_THROWS(
      CompiledSourceReader(old, *parent, data_loading_options(SourceTransfer::DmaRequired)));
  const CompiledSourceReader compatible(old, *parent, {});
  CHECK(compatible.actual() == SourceTransfer::H2d);
  CHECK_FALSE(compatible.reason().empty());
  if (backing.kind == gpu::SourceBacking::CudaAllocation)
    REQUIRE_THROWS(
        CompiledSourceReader(*source, *parent, data_loading_options(SourceTransfer::DmaRequired)));
  DatasetLoader::Config config{.source = source,
                               .batch_size = 2,
                               .shuffle = false,
                               .prefetch_factor = 2,
                               .loading = data_loading_options(SourceTransfer::H2d)};
  config.device_id = parent->context().device();
  if (backend) {
    CompiledSourceReader automatic(*source, *parent, {});
    REQUIRE(automatic.actual() == SourceTransfer::DmaRequired);
    std::stop_source pressure;
    DiskQueue queue{};
    queue.observation.context = &pressure;
    queue.observation.issued = [](void* state, const TensorRead& issued,
                                  std::chrono::nanoseconds) noexcept {
      if (!issued.draws)
        static_cast<std::stop_source*>(state)->request_stop();
    };
    CompiledSourceReader strict(*source, *parent, data_loading_options(SourceTransfer::DmaRequired),
                                queue);
    // CLEANUP-IGNORE: This local stream and native-handle view own the strict cancellation attempt, independently of the donor stream.
    gpu::ImageStream trial(parent->context());
    const auto command = reinterpret_cast<cudaStream_t>(trial.native_handle());
    const std::array demand{TensorDraw{3}, TensorDraw{1}, TensorDraw{3}};
    {
      auto blocked = occupy_all_slots(*parent);
      const auto unadmitted_image = [](auto) {
        FAIL("unadmitted source exposed");
      };
      REQUIRE_THROWS_AS(strict.together(demand, command, unadmitted_image, pressure.get_token()),
                        ReadCancelled);
      pressure = std::stop_source{};
      const auto unadmitted_annotations = [](const AnnotationSlices&) {
        FAIL("unadmitted annotations exposed");
      };
      REQUIRE_THROWS_AS(
          strict.annotations(3, 3, true, command, unadmitted_annotations, pressure.get_token()),
          ReadCancelled);
    }
    const auto generation = source->object()->manifest().control.generation;
    strict.annotations(3, 3, true, command, [&](const AnnotationSlices& inputs) {
      REQUIRE(inputs.source.valid());
      REQUIRE(inputs.donor.valid());
      REQUIRE(inputs.semantics.valid());
      CHECK(inputs.source.data.fragments[0] == inputs.donor.data.fragments[0]);
      CHECK(inputs.source.data.fragments[0] != inputs.semantics.data.fragments[0]);
      CHECK(inputs.source.data.generation == generation);
      CHECK(inputs.semantics.data.generation == generation);
      CHECK(inputs.semantics.classes == source->header().num_classes);
      CHECK_FALSE(inputs.semantics.valid_edges(inputs.semantics.classes, 1));
      CHECK_FALSE(inputs.semantics.valid_edges(0, UINT32_MAX));
      CHECK(inputs.semantics.data.sample == 3);
    });
    const auto callback_failure = [](const AnnotationSlices& inputs) {
      REQUIRE(inputs.source.instances == 0);
      REQUIRE(inputs.source.joint_count == 0);
      REQUIRE(inputs.donor.instances > 0);
      REQUIRE(inputs.donor.data.sample == 3);
      REQUIRE(inputs.source.data.fragments[0] != inputs.donor.data.fragments[0]);
      REQUIRE_FALSE(inputs.semantics.valid());
      throw std::domain_error("annotation callback failure");
    };
    REQUIRE_THROWS_AS(strict.annotations(1, 3, false, command, callback_failure),
                      std::domain_error);
    strict.annotations(3, {}, false, command, [](const AnnotationSlices& inputs) {
      CHECK(inputs.source.data.sample == 3);
      CHECK_FALSE(inputs.donor.valid());
      CHECK_FALSE(inputs.semantics.valid());
    });
    strict.prefetch(std::span(demand).first(1));
    strict.together(demand, command, [&](std::span<const CompiledSlice> slices) {
      REQUIRE(slices.size() == 3);
      REQUIRE(slices.front().fragments[0] == slices.back().fragments[0]);
      REQUIRE(slices.front().fragments[1] == slices.back().fragments[1]);
      CHECK(slices[1].fragments[0] != slices.front().fragments[0]);
    });
    trial.Synchronize();
    config.loading = data_loading_options(SourceTransfer::DmaRequired);
  }
  DatasetLoader loader(config);
  REQUIRE(loader.reader().actual() == config.loading.source_transfer);
  auto schedule = std::make_shared<DatasetIndexSchedule>();
  schedule->image_indices = {3, 1, 3};
  gpu::ImageStream stream(parent->context());
  auto native = reinterpret_cast<cudaStream_t>(stream.native_handle());
  float* target = nullptr;
  MMLTK_REQUIRE_CUDA(cudaMalloc(&target, 3 * stride));
  std::unique_ptr<float, decltype(&cudaFree)> retained(target, &cudaFree);
  std::vector<float> result(3 * elements);
  for (unsigned epoch = 0; epoch < 2; ++epoch) {
    loader.begin_epoch(schedule);
    Batch first, tail;
    REQUIRE(loader.next_batch(first));
    REQUIRE(loader.next_batch(tail));
    REQUIRE(first.ranges == &loader.reader());
    REQUIRE(first.device_images == nullptr);
    REQUIRE(first.has_images());
    REQUIRE(first.num_images == 2);
    REQUIRE(tail.num_images == 1);
    REQUIRE(first.annotations(0).labels.size() == source->annotations(3).labels.size());
    REQUIRE(first.annotations(1).labels.empty());
    REQUIRE(loader.reader().backing() == backing);
    if (epoch)
      loader.stop_workers();
    const auto read = [&](Batch& batch, std::size_t first_row) {
      loader.handoff_batch(batch, native);
      batch.ranges->images({batch.image_indices, batch.num_images}, native,
                           [&](std::size_t row, const CompiledSlice& slice) {
                             REQUIRE(slice.sample == schedule->image_indices[first_row + row]);
                             CHECK(slice.row_stride == spec.width * sizeof(float));
                             CHECK(slice.plane_stride == slice.row_stride * spec.height);
                             CHECK(slice.contiguous() == nullptr);
                             CHECK(slice.complete());
                             CHECK(slice.bytes == stride);
                             CHECK(slice.fragments[0] != slice.fragments[1]);
                             CompiledSourceReader::copy_output(
                                 slice, {target + (first_row + row) * elements, elements}, native);
                           });
      loader.release_batch(batch, native);
    };
    read(tail, 2);
    read(first, 0);
    stream.Synchronize();
    loader.synchronize();
    MMLTK_REQUIRE_CUDA(cudaMemcpy(result.data(), target, 3 * stride, cudaMemcpyDeviceToHost));
    for (std::size_t i = 0; i < schedule->image_indices.size(); ++i)
      CHECK(std::memcmp(result.data() + i * elements, old.image_pixels(schedule->image_indices[i]),
                        stride) == 0);
  }
  std::stop_source stopped;
  stopped.request_stop();
  auto& reader = loader.reader();
  bool entered = false;
  REQUIRE_THROWS(reader.images(
      schedule->image_indices, native, [&](std::size_t, const CompiledSlice&) { entered = true; },
      stopped.get_token()));
  REQUIRE_THROWS_AS(reader.annotations(
                        3, 1, true, native, [&](const AnnotationSlices&) { entered = true; },
                        stopped.get_token()),
                    ReadCancelled);
  CHECK_FALSE(entered);
  if (backend && !*backend) {
    const auto member = source->object()->manifest().paths.front();
    std::filesystem::rename(member, member.string() + ".removed");
    REQUIRE_NOTHROW(reader.require_available());
    reader.images(schedule->image_indices, native, [&](std::size_t, const CompiledSlice& slice) {
      entered = true;
      CompiledSourceReader::copy_output(slice, {target, elements}, native);
    });
    stream.Synchronize();
    CHECK(entered);
    MMLTK_REQUIRE_CUDA(cudaMemcpy(result.data(), target, stride, cudaMemcpyDeviceToHost));
    CHECK(std::memcmp(result.data(), old.image_pixels(schedule->image_indices.back()), stride) ==
          0);
    REQUIRE_THROWS(source->object()->require_unchanged());
  }
  CHECK(parent->backing() == backing);
}

TEST_CASE("Ranged image leases retain order across held tails, repeated draws and stop",
          "[data][compiled_consumers]") {
  check_ranged_epochs(std::nullopt);
}

TEST_CASE("Ranged image leases preserve held tails and recover from pressure on physical storage",
          "[data][dma_consumers]") {
  SECTION("authorized file") {
    check_ranged_epochs(false);
  }
  SECTION("enrolled raw") {
    check_ranged_epochs(true);
  }
}
}  // namespace
}  // namespace mmltk::backend::data
