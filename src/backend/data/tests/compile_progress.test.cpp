#include <set>
#include <cmath>
#include "compile_trace_selection.h"
#include "acquisition/detail/benchmark_download.h"
#include "pipeline/detail/benchmark_trace.h"
#include "compile_workspace.h"
#include "sample_geometry.h"
#include "directory_writer.h"
#include "compiler/directory_assets.h"
#include "detail/compiled_label_workspace.h"
#include "compile_execution.h"
#include "common/system/numa_memory.h"
#include "common/system/numa_topology.h"
#include <algorithm>
#include <nlohmann/json.hpp>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <sys/stat.h>
#include <utility>
#include <vector>
#include "test_support/async/async_test_assertions.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include "compiled_file.h"
#include "pipeline/detail/benchmark_progress.h"
#include "pipeline/detail/benchmark_cancellation.h"
#include "compiled/compiled_dataset.h"
#include "compiler/dataset_compiler.h"
#include "compiler/detail/dataset_compiler_internal.h"
#include "loading/dataset_loader.h"
#include "common/concurrency/event_cancellation.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include "benchmark/benchmark_fixture.h"
#include "test_fixture.h"
#include "detail/mask_rle_utils.h"
#include "storage/compiled_slot_storage.h"
#include "storage/staged_artifact.h"
using namespace mmltk::backend::data;
using mmltk::common::io::FileHandle;
using namespace mmltk::backend::data::testsupport;
namespace fs = std::filesystem;

namespace {
namespace test = mmltk::testsupport;
namespace resize = mmltk::backend::imaging::resample;
using resize::ImageResizeMode;
using std::chrono_literals::operator""s;
using test::await_test_future;
using test::await_test_promise;
using test::release_test_promise;
using test::ScopedTempDir;
using test::ScopedTestCleanup;
using test::TestGate;
constexpr char compiler_tags[] = "[backend][data][compiler]";

void write_first_label(std::fstream& file, const ImageEntry& entry, const PackedInstance& label) {
  file.seekp(static_cast<std::streamoff>(entry.label_offset));
  file.write(reinterpret_cast<const char*>(&label), sizeof(label));
}

CompiledDataset create_open_fixture(const FixtureSpec& fixture) {
  create_synthetic_dataset(fixture);
  compile_existing_fixture(fixture);
  return CompiledDataset::open(compiled_bin_path(fixture));
}

struct HeldDirectoryTask {
  TestGate gate;
  std::promise<void> entry, peer;
  std::shared_future<void> entered = entry.get_future().share();
  std::atomic<bool> holding{false}, observed{false};

  explicit HeldDirectoryTask(std::string name) : gate(std::move(name)) {}

  void hold() {
    holding.store(true);
    release_test_promise(entry);
    gate.ArriveAndWait();
    holding.store(false);
  }

  void observe_peer() {
    if (holding.load()) {
      observed.store(true);
      release_test_promise(peer);
    }
  }

  void await_and_observe_peer() {
    entered.wait();
    observe_peer();
  }

  void require_overlap(std::string_view peer_name) {
    REQUIRE(gate.WaitEntered(30s));
    await_test_promise(peer, peer_name, 30s);
    CHECK(observed.load());
  }

  void unblock() noexcept {
    release_test_promise(entry);
    gate.Release();
  }
};

template <class Release>
class DirectoryCompileRun final {
  struct CancellationTag {};

  using Source = mmltk::common::concurrency::EventCancellationSource<CancellationTag, false>;
  decltype(Source::Mint()) cancellation_ = Source::Mint();
  Release release_;

public:
  std::future<void> completion;

  DirectoryCompileRun(const DatasetCompilePlan& plan, Release release)
      : release_(std::move(release)) {
    try {
      completion = test::launch_async([this, &plan] {
        DatasetCompiler::compile(
            plan, 0, nullptr,
            mmltk::common::concurrency::CancellationObservation::Borrow(cancellation_.second));
      });
    } catch (...) {
      settle();
      throw;
    }
  }

  ~DirectoryCompileRun() { settle(); }

  DirectoryCompileRun(const DirectoryCompileRun&) = delete;
  DirectoryCompileRun& operator=(const DirectoryCompileRun&) = delete;

  [[nodiscard]] bool RequestCancel() { return cancellation_.first.RequestCancel(); }

  void finish_held(HeldDirectoryTask& task, bool cancel, std::string_view cancelled,
                   std::string_view completed) {
    if (cancel)
      REQUIRE(RequestCancel());
    CHECK(completion.wait_for(0s) != std::future_status::ready);
    task.gate.Release();
    if (cancel)
      MMLTK_EXPECT_FUTURE_FAILURE(CHECK_THROWS, completion, cancelled, 30s);
    else
      await_test_future(completion, completed, 30s);
  }

private:
  void settle() {
    (void)RequestCancel();
    release_();
    if (completion.valid())
      completion.wait();
  }
};

std::atomic<std::uint64_t> g_compile_elapsed_seconds{0U};
std::atomic<std::size_t> g_overlap_clock_calls{0U};
std::atomic<std::shared_ptr<const TestGate::Receipt>> g_overlap_reset;

CompileTelemetry::Clock::time_point compile_test_now() noexcept {
  return CompileTelemetry::Clock::time_point{
    std::chrono::seconds{g_compile_elapsed_seconds.load(std::memory_order_relaxed)}};
}

CompileTelemetry::Clock::time_point overlap_compile_test_now() noexcept {
  const std::uint64_t captured_seconds = g_compile_elapsed_seconds.load(std::memory_order_relaxed);
  if (g_overlap_clock_calls.fetch_add(1U, std::memory_order_relaxed) == 1U) {
    if (const auto receipt = g_overlap_reset.load())
      receipt->ArriveAndWait();
  }
  return CompileTelemetry::Clock::time_point{std::chrono::seconds{captured_seconds}};
}

[[nodiscard]] FixtureSpec create_train_input(const fs::path& root, int width, int height,
                                             int images) {
  FixtureSpec fixture{root.string(), "train", width, height, images};
  create_synthetic_dataset(fixture);
  return fixture;
}

auto directory_worker_config(const FixtureSpec& fixture, int workers, const char* reason) {
  auto config = DatasetCompiler::prepare(compiler_config(fixture), {"train"}).config;
  if (std::cmp_less(config.worker_cpus.size(), workers))
    SKIP(reason);
  config.num_workers = workers;
  return config;
}

auto compile_baseline(const FixtureSpec& fixture, const CompilerConfig& config) {
  DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
  return test::read_binary_file(compiled_bin_path(fixture));
}

void overwrite_annotation(const fs::path& annotation_path, const std::string& record) {
  std::ofstream file(annotation_path, std::ios::trunc);
  REQUIRE(file.is_open());
  file << record << "\n";
}

void expect_compile_failure(const fs::path& root, const std::string& record,
                            std::string_view expected_error) {
  const auto fixture = create_train_input(root, 65, 65, 20);
  overwrite_annotation(fs::path(dataset_dir(fixture)) / fixture.split / "000011.jsonl", record);
  auto config = compiler_config(fixture);
  config.target_width = static_cast<std::uint32_t>(fixture.width);
  config.target_height = static_cast<std::uint32_t>(fixture.height);
  config.num_workers = 2;
  bool threw = false;
  try {
    const DatasetCompilePlan plan = DatasetCompiler::prepare(config, {config.split});
    DatasetCompiler::compile(plan, 0U);
  } catch (const std::runtime_error& error) {
    threw = true;
    REQUIRE(std::string(error.what()).contains(expected_error));
  }
  REQUIRE(threw);
}

[[nodiscard]] std::fstream mutable_compiled_copy(const FixtureSpec& fixture, const fs::path& path) {
  fs::copy_file(compiled_bin_path(fixture), path, fs::copy_options::overwrite_existing);
  std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
  REQUIRE(file.is_open());
  return file;
}

[[nodiscard]] CompilerConfig resized_fixture_config(const FixtureSpec& fixture,
                                                    ImageResizeMode mode, int workers) {
  auto config = compiler_config(fixture);
  config.resize_mode = mode;
  config.target_width = 8;
  config.target_height = 8;
  config.num_workers = workers;
  return config;
}

void compile_resized_fixture(const FixtureSpec& fixture,
                             ImageResizeMode mode = ImageResizeMode::Stretch) {
  const auto config = resized_fixture_config(fixture, mode, 2);
  const DatasetCompilePlan plan = DatasetCompiler::prepare(config, {config.split});
  DatasetCompiler::compile(plan, 0U);
}

[[nodiscard]] DatasetLoader::Config resized_fixture_loader_config(const FixtureSpec& fixture) {
  DatasetLoader::Config config;
  config.loading.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
  config.compiled_path = compiled_bin_path(fixture);
  config.batch_size = 1;
  config.shuffle = false;
  return config;
}

[[nodiscard]] DatasetCompilePlan prepare_cancellation_compile(const FixtureSpec& fixture) {
  create_synthetic_dataset(fixture);
  auto config = compiler_config(fixture);
  config.target_width = 32U;
  config.target_height = 32U;
  return DatasetCompiler::prepare(config, {config.split});
}

class ResizedAnnotationFixture final {
  ScopedTempDir root_;
  FixtureSpec fixture_;
  DatasetLoader loader_;

  static DatasetLoader::Config Prepare(const FixtureSpec& fixture, const std::string& record) {
    create_synthetic_dataset(fixture);
    overwrite_annotation(fs::path(dataset_dir(fixture)) / fixture.split / "000011.jsonl", record);
    compile_resized_fixture(fixture);
    return resized_fixture_loader_config(fixture);
  }

public:
  ResizedAnnotationFixture(const char* name, const std::string& record)
      : root_(name),
        fixture_{root_.path().string(), "train", 16, 16, 20},
        loader_(Prepare(fixture_, record)) {
    REQUIRE(loader_.num_label_instances() == 10);
  }

  PackedInstance Annotation() {
    const auto entry = loader_.annotations(10);
    REQUIRE(entry.labels.size() == 1);
    return entry.labels[0];
  }
};

void test_vanished_masks_retain_detection_annotations() {
  ResizedAnnotationFixture fixture{
    "mmltk_compile_drop_vanished_mask",
    R"({"class":"person","bbox_xyxy":[0,0,1,1],"mask_rle_encoding":"row_major_start_length","mask_rle":"0:1","image_size_wh":[16,16]})"};
  const auto annotation = fixture.Annotation();
  CHECK(annotation.has_mask());
  CHECK(annotation.mask_rle_pairs == 0U);
  CHECK(annotation.bbox_x2 == 0.5F);
  CHECK(annotation.original_area == 1.0);
}

void test_partial_mask_vanish_keeps_instance() {
  ResizedAnnotationFixture fixture{
    "mmltk_compile_keep_partial_mask",
    R"({"class":"person","bbox_xyxy":[0,0,6,6],"mask_rle_encoding":"row_major_start_length","mask_rle":"0:1 17:1 85:1","image_size_wh":[16,16]})"};
  const auto instance = fixture.Annotation();
  REQUIRE(instance.mask_rle_pairs == 2);
  REQUIRE(instance.bbox_x1 == 0.0F);
  REQUIRE(instance.bbox_y1 == 0.0F);
  REQUIRE(instance.bbox_x2 == 3.0F);
  REQUIRE(instance.bbox_y2 == 3.0F);
}

void test_native_compile_letterboxes_pixels_boxes_and_masks() {
  const ScopedTempDir root("mmltk_compile_letterbox");
  const auto fixture = create_train_input(root.path(), 16, 8, 11);
  overwrite_annotation(
      fs::path(dataset_dir(fixture)) / fixture.split / "000011.jsonl",
      R"({"class":"person","bbox_xyxy":[4,2,12,6],"mask_rle_encoding":"row_major_start_length","mask_rle":"36:8 52:8 68:8 84:8","image_size_wh":[16,8]})");
  compile_resized_fixture(fixture, ImageResizeMode::Letterbox);
  DatasetLoader loader(resized_fixture_loader_config(fixture));
  REQUIRE(loader.image_width() == 8U);
  REQUIRE(loader.image_height() == 8U);
  const FileHandle compiled_file = FileHandle::open_readonly(compiled_bin_path(fixture));
  const FileHeader compiled_header = read_compiled_header(compiled_file);
  std::vector<ImageEntry> compiled_index(compiled_header.num_images);
  compiled_file.pread_all(compiled_index.data(), compiled_index.size() * sizeof(ImageEntry),
                          compiled_header.index_offset);
  REQUIRE(compiled_index[0].original_width == 16U);
  REQUIRE(compiled_index[0].original_height == 8U);
  constexpr size_t row = 8U;
  constexpr size_t plane = row * row;
  const float* first_image = loader.image_pixels(0);
  for (size_t channel = 0U; channel < 3U; ++channel) {
    REQUIRE(first_image[channel * plane] == 0.0F);
    REQUIRE(first_image[channel * plane + 7U * row] == 0.0F);
  }
  REQUIRE((first_image[2U * row] != 0.0F || first_image[plane + 2U * row] != 0.0F ||
           first_image[plane * 2U + 2U * row] != 0.0F));
  const auto entry = loader.annotations(10);
  REQUIRE(entry.labels.size() == 1U);
  const PackedInstance& instance = entry.labels[0];
  REQUIRE(instance.bbox_x1 == 2.0F);
  REQUIRE(instance.bbox_y1 == 3.0F);
  REQUIRE(instance.bbox_x2 == 6.0F);
  REQUIRE(instance.bbox_y2 == 5.0F);
  REQUIRE(instance.mask_rle_pairs != 0U);
  std::vector<uint8_t> dense_mask(plane, uint8_t{0});
  const size_t first_pair = static_cast<size_t>(instance.mask_rle_offset) / sizeof(RLEPair);
  for (size_t pair_index = 0U; pair_index < instance.mask_rle_pairs; ++pair_index) {
    const RLEPair& pair = entry.runs[first_pair + pair_index];
    REQUIRE(static_cast<size_t>(pair.start) + pair.length <= plane);
    std::fill(dense_mask.begin() + pair.start, dense_mask.begin() + pair.start + pair.length,
              uint8_t{1});
  }
  REQUIRE(std::ranges::count(dense_mask, uint8_t{1}) == 8);
  using MaskDifference = std::vector<uint8_t>::difference_type;
  constexpr MaskDifference row_offset = 8;
  REQUIRE(std::ranges::all_of(dense_mask.begin(), dense_mask.begin() + 3 * row_offset,
                              [](const uint8_t value) { return value == 0U; }));
  REQUIRE(std::ranges::all_of(dense_mask.begin() + 5 * row_offset, dense_mask.end(),
                              [](const uint8_t value) { return value == 0U; }));
}

void test_compiled_tiny_masks_keep_outer_pixel_edges() {
  const ScopedTempDir root("mmltk_compile_tiny_masks");
  const auto fixture = create_train_input(root.path(), 8, 4, 11);
  const std::array source_runs{RLEPair{0, 1},  RLEPair{7, 1},  RLEPair{24, 1}, RLEPair{31, 1},
                               RLEPair{11, 1}, RLEPair{11, 2}, RLEPair{10, 4}};
  std::ostringstream annotations;
  for (const auto run : source_runs) {
    annotations << R"({"class":"person","mask_rle_encoding":"row_major_start_length","mask_rle":")"
                << run.start << ':' << run.length << R"(","image_size_wh":[8,4]})" << '\n';
  }
  overwrite_annotation(fs::path(dataset_dir(fixture)) / fixture.split / "000011.jsonl",
                       annotations.str());
  compile_resized_fixture(fixture, ImageResizeMode::Letterbox);
  DatasetLoader loader(resized_fixture_loader_config(fixture));
  const auto entry = loader.annotations(10);
  REQUIRE(entry.labels.size() == source_runs.size());
  for (std::size_t index = 0; index < source_runs.size(); ++index) {
    const auto& instance = entry.labels[index];
    const auto source = source_runs[index];
    CHECK(instance.bbox_x1 == static_cast<PackedCoordinate>(source.start % 8));
    CHECK(instance.bbox_y1 == static_cast<PackedCoordinate>(source.start / 8 + 2));
    CHECK(instance.bbox_x2 == static_cast<PackedCoordinate>(source.start % 8 + source.length));
    CHECK(instance.bbox_y2 == static_cast<PackedCoordinate>(source.start / 8 + 3));
    REQUIRE(instance.mask_rle_pairs == 1);
    const auto& compiled = entry.instance_rle(instance).front();
    CHECK(compiled.start == source.start + 16);
    CHECK(compiled.length == source.length);
  }
}

void test_invalid_annotations_fail_loud() {
  const ScopedTempDir invalid_json("mmltk_compile_invalid_json");
  const ScopedTempDir unknown_class("mmltk_compile_unknown_class");
  expect_compile_failure(invalid_json.path(), "{invalid json}", "invalid JSON annotation record");
  expect_compile_failure(
      unknown_class.path(),
      R"({"class":"unknown","bbox_xyxy":[10,10,20,20],"mask_rle_encoding":"row_major_start_length","mask_rle":"660:10","image_size_wh":[65,65]})",
      "is not declared in categories.json");
}

void test_checked_progress_estimates() {
  CHECK(estimate_progress(0U, 100U, 10U) == ProgressEstimate{});
  CHECK(estimate_progress(10U, 100U, 0U) == ProgressEstimate{});
  CHECK(estimate_progress(25U, 100U, 5U) ==
        (ProgressEstimate{.remaining_seconds = 15U, .throughput_per_second = 5U}));
  CHECK(estimate_progress(100U, 100U, 20U) ==
        (ProgressEstimate{.remaining_seconds = 0U, .throughput_per_second = 5U}));
  CHECK(estimate_progress(1U, 10U, 7U) ==
        (ProgressEstimate{.remaining_seconds = 63U, .throughput_per_second = 0U}));
  constexpr std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
  CHECK(estimate_progress(1U, maximum, maximum) ==
        (ProgressEstimate{.remaining_seconds = maximum, .throughput_per_second = 0U}));
  CHECK(estimate_progress(maximum - 1U, maximum, maximum) ==
        (ProgressEstimate{.remaining_seconds = 1U, .throughput_per_second = 0U}));
}
}  // namespace

void test_compile_progress_reports_monotonic_updates() {
  const ScopedTempDir root("mmltk_compile_progress");
  const auto fixture = create_train_input(root.path(), 257, 193, 96);
  auto config = compiler_config(fixture);
  config.target_width = 97;
  config.target_height = 73;
  config.num_workers = 4;
  const std::thread::id main_thread_id = std::this_thread::get_id();

  struct ProgressRecorder final {
    struct Entry {
      CompileProgress progress;
      std::thread::id thread;
    };

    std::array<Entry, 1024U> entries{};
    std::size_t size = 0U;
    std::mutex mutex;
    std::atomic<unsigned> active{0U};
    std::atomic<bool> overlap{false};
    bool overflow = false;

    void Record(const CompileProgress& progress) noexcept {
      if (active.fetch_add(1U, std::memory_order_acq_rel) != 0U)
        overlap.store(true, std::memory_order_relaxed);
      {
        std::scoped_lock lock(mutex);
        if (size == entries.size())
          overflow = true;
        else
          entries[size++] = {progress, std::this_thread::get_id()};
        g_compile_elapsed_seconds.fetch_add(1U, std::memory_order_relaxed);
      }
      active.fetch_sub(1U, std::memory_order_release);
    }
  } state;

  const DatasetCompilePlan plan = DatasetCompiler::prepare(config, {config.split});
  const size_t expected_images = static_cast<size_t>(fixture.num_images);
  const size_t expected_total = expected_images * 2 + 1;
  REQUIRE(plan.splits.size() == 1U);
  REQUIRE(plan.splits.front().image_count == static_cast<uint32_t>(fixture.num_images));
  REQUIRE(plan.total_steps() == expected_total);
  g_compile_elapsed_seconds.store(0U, std::memory_order_relaxed);
  CompileTelemetry telemetry{plan.splits[0].image_count,
                             {.context = &state,
                              .report =
                                  [](void* context, const CompileProgress& progress) noexcept {
                                    static_cast<ProgressRecorder*>(context)->Record(progress);
                                  }},
                             &compile_test_now};
  DatasetCompiler::compile(plan, 0U, &telemetry);
  REQUIRE_FALSE(state.overflow);
  REQUIRE_FALSE(state.overlap.load(std::memory_order_relaxed));
  REQUIRE(state.size != 0U);
  const std::span observed{state.entries.data(), state.size};
  std::vector<DatasetCompilePhase> semantic_transitions;
  bool main_thread_observed = false;
  for (std::size_t index = 0; index < observed.size(); ++index) {
    const auto& progress = observed[index].progress;
    CHECK(progress.total == expected_total);
    CHECK(progress.done <= expected_total);
    CHECK(progress.tracks.valid());
    CHECK(progress.tracks.acquisition.total_known);
    CHECK(progress.tracks.acquisition.total == 0);
    CHECK(progress.tracks.acquisition.complete);
    CHECK(progress.tracks.acquisition.activity == DatasetCompileActivity::Unnecessary);
    main_thread_observed |= observed[index].thread == main_thread_id;
    if (semantic_transitions.empty() || semantic_transitions.back() != progress.phase)
      semantic_transitions.push_back(progress.phase);
    if (index != 0U) {
      const auto& previous = observed[index - 1U].progress;
      CHECK(progress.done >= previous.done);
      CHECK(progress.tracks.labels.completed >= previous.tracks.labels.completed);
      CHECK(progress.tracks.pixels.completed >= previous.tracks.pixels.completed);
      CHECK(progress.elapsed_seconds >= previous.elapsed_seconds);
    }
    const auto estimate =
        estimate_progress(progress.done, progress.total, progress.elapsed_seconds);
    // CLEANUP-IGNORE: Ordinary and overlapping telemetry independently compare their estimates with the shared calculation before different phase checks.
    CHECK(progress.remaining_seconds == estimate.remaining_seconds);
    CHECK(progress.throughput_per_second == estimate.throughput_per_second);
  }
  REQUIRE(semantic_transitions ==
          std::vector{DatasetCompilePhase::Planning, DatasetCompilePhase::Labels,
                      DatasetCompilePhase::Pixels, DatasetCompilePhase::Finalizing,
                      DatasetCompilePhase::Syncing, DatasetCompilePhase::Publishing});
  const auto& completed = observed.back().progress;
  CHECK(completed.done == expected_total);
  CHECK(completed.phase == DatasetCompilePhase::Publishing);
  CHECK(completed.tracks.labels.completed == expected_images);
  CHECK(completed.tracks.pixels.completed == expected_images);
  CHECK(completed.active_workers == 0U);
  CHECK(completed.tracks.labels.complete);
  CHECK(completed.tracks.pixels.complete);
  CHECK(completed.dropped_instances == 0U);
  CHECK(completed.remaining_seconds == 0U);
  CHECK(observed.front().progress.elapsed_seconds == 0U);
  CHECK_FALSE(main_thread_observed);
  test_vanished_masks_retain_detection_annotations();
  test_partial_mask_vanish_keeps_instance();
  test_native_compile_letterboxes_pixels_boxes_and_masks();
  test_compiled_tiny_masks_keep_outer_pixel_edges();
  test_invalid_annotations_fail_loud();
}

void test_snapshot_overlaps_compile_reset() {
  const ScopedTempDir root("mmltk_compile_progress_reset_overlap");
  const auto fixture = create_train_input(root.path(), 16, 16, 1);
  auto config = compiler_config(fixture);
  config.target_width = 16U;
  config.target_height = 16U;
  config.num_workers = 1;
  const DatasetCompilePlan plan = DatasetCompiler::prepare(config, {config.split});
  g_compile_elapsed_seconds.store(5U, std::memory_order_relaxed);
  g_overlap_clock_calls.store(0U, std::memory_order_relaxed);
  TestGate reset("compile reset clock sample");
  g_overlap_reset.store(std::make_shared<const TestGate::Receipt>(reset.receipt()));
  CompileTelemetry telemetry{plan.splits.front().image_count, {}, &overlap_compile_test_now};
  g_compile_elapsed_seconds.store(20U, std::memory_order_relaxed);
  struct CancellationTag;
  using CancellationSource =
      mmltk::common::concurrency::EventCancellationSource<CancellationTag, false>;
  auto [stop, token] = CancellationSource::Mint();
  std::future<void> compiler;
  const ScopedTestCleanup cleanup([&] {
    static_cast<void>(stop.RequestCancel());
    reset.Release();
    if (compiler.valid())
      compiler.wait();
    g_overlap_reset.store(nullptr);
  });
  compiler = test::launch_async([&] {
    DatasetCompiler::compile(plan, 0U, &telemetry,
                             mmltk::common::concurrency::CancellationObservation::Borrow(token));
  });
  REQUIRE(reset.WaitEntered(2s));
  g_compile_elapsed_seconds.store(30U, std::memory_order_relaxed);
  const CompileProgress overlapping = telemetry.snapshot();
  reset.Release();
  await_test_future(compiler, "compile reset settlement", 30s);
  CHECK(overlapping.elapsed_seconds == 25U);
  const ProgressEstimate overlapping_estimate =
      estimate_progress(overlapping.done, overlapping.total, overlapping.elapsed_seconds);
  // CLEANUP-IGNORE: Ordinary and overlapping telemetry independently compare their estimates with the shared calculation before different phase checks.
  CHECK(overlapping.remaining_seconds == overlapping_estimate.remaining_seconds);
  CHECK(overlapping.throughput_per_second == overlapping_estimate.throughput_per_second);
  const CompileProgress completed = telemetry.snapshot();
  CHECK(completed.phase == DatasetCompilePhase::Publishing);
  CHECK(completed.elapsed_seconds == 10U);
  CHECK(completed.remaining_seconds == 0U);
}

void test_compile_event_cancellation(bool publishing) {
  const ScopedTempDir root(publishing ? "mmltk_compile_publish_cancellation"
                                      : "mmltk_compile_event_cancellation");
  const FixtureSpec fixture{root.path().string(), "train", 32, 32, 4};
  struct CancellationTag;
  using CancellationSource =
      mmltk::common::concurrency::EventCancellationSource<CancellationTag, false>;
  auto [source, token] = CancellationSource::Mint();
  const DatasetCompilePlan plan = prepare_cancellation_compile(fixture);
  if (publishing) {
    CompileTelemetry telemetry{
      plan.splits.front().image_count,
      {.context = &source, .report = [](void* context, const CompileProgress& progress) noexcept {
         if (progress.phase == DatasetCompilePhase::Publishing)
           static_cast<void>(static_cast<CancellationSource*>(context)->RequestCancel());
       }}};
    REQUIRE_THROWS_AS(DatasetCompiler::compile(
                          plan, 0U, &telemetry,
                          mmltk::common::concurrency::CancellationObservation::Borrow(token)),
                      std::runtime_error);
    REQUIRE_FALSE(
        std::filesystem::exists(std::filesystem::path(plan.config.output_dir) / "train.bin"));
  } else {
    REQUIRE(source.RequestCancel());
    REQUIRE_THROWS_AS(
        DatasetCompiler::compile(
            plan, 0U, nullptr, mmltk::common::concurrency::CancellationObservation::Borrow(token)),
        std::runtime_error);
  }
}

TEST_CASE("Directory plans count one finalization per published output",
          "[backend][data][compile_progress]") {
  DatasetCompilePlan plan;
  plan.splits = {{"train", 7}, {"val", 3}};
  REQUIRE(plan.total_steps() == 22);
  plan.config.layout.format = CompileFormat::Tensor13;
  REQUIRE(plan.total_steps() == 31);
}

TEST_CASE("compiler progress remains monotonic", "[backend][data][compile_progress]") {
  test_checked_progress_estimates();
  test_compile_progress_reports_monotonic_updates();
  test_snapshot_overlaps_compile_reset();
  for (bool publishing : {false, true})
    test_compile_event_cancellation(publishing);
}

TEST_CASE("Compiler source IDs preserve catalog meaning through reordered dense tables",
          "[data][catalog]") {
  const auto root = test::make_temp_root("compiler-class-catalog");
  const ScopedTestCleanup cleanup{[&] { fs::remove_all(root); }};
  for (const int base : {0, 1}) {
    FixtureSpec fixture{
      .root_dir = (root / std::to_string(base)).string(), .num_images = 12, .first_class_id = base};
    create_synthetic_dataset(fixture);
    const auto path = fs::path(dataset_dir(fixture)) / "categories.json";
    std::ifstream input(path);
    auto categories = nlohmann::json::parse(input);
    input.close();
    auto& classes = categories.at("classes");
    std::reverse(classes.begin(), classes.end());
    const auto write = [&] {
      std::ofstream output(path);
      output << categories;
    };
    write();
    auto config = compiler_config(fixture);
    config.num_workers = 1;
    fs::copy(fs::path(dataset_dir(fixture)) / fixture.split, fs::path(dataset_dir(fixture)) / "val",
             fs::copy_options::recursive);
    auto prepared = DatasetCompiler::prepare(config, {fixture.split, "val"});
    const auto plan = std::move(prepared);
    CHECK(plan.class_catalog.resolve("person") == 0);
    CHECK(plan.class_catalog.resolve("ret") == 1);
    CHECK(plan.class_catalog.resolve("glint") == 5);
    CHECK(plan.source_category_base == base);
    for (std::size_t split = 0; split < plan.splits.size(); ++split) {
      overwrite_annotation(
          fs::path(dataset_dir(fixture)) / plan.splits[split].split / "000001.jsonl",
          R"({"class":"ret","bbox_xyxy":[1,1,3,3]})"
          "\n"
          R"({"class":"person","bbox_xyxy":[1,1,3,3],"category_id":0})"
          "\n"
          R"({"class":"person","bbox_xyxy":[1,1,3,3]})");
      DatasetCompiler::compile(plan, split);
      const auto store = CompiledDataset::open(fs::path(compiled_dir(fixture)) /
                                               (plan.splits[split].split + ".bin"));
      REQUIRE(store.image_labels(0).size() == 3U);
      CHECK(store.image_labels(0)[0].source_category_id == static_cast<std::uint64_t>(base + 1));
      CHECK(store.image_labels(0)[1].source_category_id == 0U);
      CHECK(store.image_labels(0)[2].source_category_id == static_cast<std::uint64_t>(base));
      CHECK(std::ranges::equal(store.class_names(), plan.class_catalog.names()));
    }
    const auto original = classes;
    classes.push_back({{"id", base + 6}, {"name", std::string(31, 'x')}});
    write();
    CHECK(DatasetCompiler::prepare(config, {fixture.split})
              .class_catalog.resolve(std::string(31, 'x')) == 6);
    classes.back()["name"] = std::string(32, 'x');
    write();
    CHECK_THROWS(DatasetCompiler::prepare(config, {fixture.split}));
    for (int invalid = 0; invalid < 3; ++invalid) {
      classes = original;
      if (invalid == 0)
        classes[0]["id"] = classes[1]["id"];
      if (invalid == 1)
        classes[0]["id"] = base + 8;
      if (invalid == 2)
        classes[0]["name"] = classes[1]["name"];
      write();
      CHECK_THROWS(DatasetCompiler::prepare(config, {fixture.split}));
    }
    classes = original;
    classes[0]["name"] = std::string("bad\0name", 8);
    write();
    CHECK_THROWS(DatasetCompiler::prepare(config, {fixture.split}));
    classes = nlohmann::json::array();
    for (std::uint32_t index = 0; index < MAX_CLASSES; ++index)
      classes.push_back({{"id", index + base}, {"name", "class-" + std::to_string(index)}});
    write();
    const auto full = DatasetCompiler::prepare(config, {fixture.split});
    CHECK(full.class_catalog.size() == MAX_CLASSES);
    CHECK(full.class_catalog.resolve("class-255") == 255U);
    classes = original;
    write();
    overwrite_annotation(fs::path(dataset_dir(fixture)) / "train/000001.jsonl",
                         R"({"class":"unknown","bbox_xyxy":[1,1,3,3]})");
    CHECK_THROWS(DatasetCompiler::compile(plan, 0U));
    const auto retained = CompiledDataset::open(compiled_bin_path(fixture));
    CHECK(retained.image_labels(0)[0].source_category_id == static_cast<std::uint64_t>(base + 1));
  }
}

TEST_CASE("Projected training labels retain absent and empty masks and ordered joints",
          "[data][compiler][collection]") {
  SampleGeometry::Shape projected{{.25, 1, 4.5, 6}, 11.25, {}};
  nlohmann::json expected{{"class", "marker"},
                          {"bbox_xyxy", {.25, 1, 4.5, 6}},
                          {"area", 11.25},
                          {"iscrowd", false},
                          {"ignore", false}};
  CHECK(directory::object("marker", projected, std::nullopt) == expected);
  expected["mask_rle_encoding"] = "row_major_start_length";
  expected["mask_rle"] = "";
  CHECK(directory::object("marker", projected, std::span<const RLEPair>{}) == expected);
  const std::array<RLEPair, 2> runs{{{7, 3}, {101, 42}}};
  projected.joints = {{2, 3, catalog::KeypointVisibility::Occluded},
                      {},
                      {4, 4.25, catalog::KeypointVisibility::Visible}};
  expected["mask_rle"] = "7:3 101:42";
  expected["keypoints"] = {2, 3, 1, 0, 0, 0, 4, 4.25, 2};
  CHECK(directory::object("marker", projected, runs) == expected);
}

TEST_CASE(
    "Directory sample publication preserves old and new compiler prefixes and complete annotation "
    "meaning",
    "[data][compiler][collection]") {
  using Visibility = catalog::KeypointVisibility;
  const ScopedTempDir temp("training-directory");
  const SampleGeometry narrow({2, 4}, {100, 4}, ImageResizeMode::Letterbox);
  const std::array<double, 4> thin{1, 0, std::nextafter(1.F, 2.F), 1};
  CHECK_FALSE(narrow.Project(thin, std::nullopt, {}, 0));
  const std::array<RLEPair, 1> support{{{50, 1}}};
  const auto from_mask = narrow.Project(thin, support, {}, 0);
  REQUIRE(from_mask);
  CHECK(from_mask->box == std::array<double, 4>{50, 0, 51, 1});
  CHECK(from_mask->area == 1);
  const catalog::ClassCatalog thin_catalog(std::vector<std::string>{"thin"});
  directory::DirectoryWriter thin_writer(temp.path(), thin_catalog, {});
  const std::vector<std::uint8_t> thin_pixels(100 * 4 * 3);
  const std::array thin_label{directory::object(
      {.name = "thin", .box = from_mask->box, .area = from_mask->area, .mask = support})};
  thin_writer.Write(1, 100, 4, thin_pixels, thin_label, {}, 1,
                    [] { return nlohmann::json::object(); });
  CompilerConfig thin_config{.source_dir = thin_writer.root().string(),
                             .output_dir = (temp / "thin-compiled").string(),
                             .split = "train",
                             .target_width = 100,
                             .target_height = 4,
                             .num_workers = 1};
  // CLEANUP-IGNORE: Thin-mask and complete-prefix cases independently compile and reopen their own artifacts through the existing shared compiler and reader APIs.
  DatasetCompiler::compile(DatasetCompiler::prepare(thin_config, {"train"}), 0);
  const auto compiled_thin = CompiledDataset::open(fs::path(thin_config.output_dir) / "train.bin");
  REQUIRE(compiled_thin.annotations(0).labels.size() == 1);
  CHECK(compiled_thin.annotations(0).labels[0].original_area == 1);
  const SampleGeometry geometry({4, 2}, {8, 8}, ImageResizeMode::Letterbox);
  const std::array<RLEPair, 1> mask{{{0, 2}}};
  const auto resized = geometry.ProjectMask(mask);
  const std::array<catalog::KeypointAnnotation, 2> joints{
    {{1, .5F, Visibility::Occluded}, {4, 1, Visibility::Visible}}};
  const auto shape = geometry.Project({-1, 0, 2, 1.5}, resized, joints, 2);
  REQUIRE(shape);
  CHECK(shape->box == std::array<double, 4>{0, 2, 4, 5});
  CHECK(shape->area == 8);
  CHECK(shape->joints[0] == catalog::KeypointAnnotation{2, 3, Visibility::Occluded});
  CHECK(shape->joints[1] == catalog::KeypointAnnotation{});
  const auto empty = geometry.Project({-1, 0, 2, 1.5}, std::span<const RLEPair>{}, {}, 2);
  REQUIRE(empty);
  CHECK(empty->area == 0);
  CHECK(empty->joints.size() == 2);
  const auto bounds = geometry.Project({-2, -2, -1, -1}, resized, {}, 0);
  REQUIRE(bounds);
  CHECK(bounds->box == std::array<double, 4>{0, 2, 4, 4});
  catalog::ClassCatalog catalog(catalog::OrderedClassCatalog{
    {{"marker"}},
    std::vector<catalog::ClassKeypointSchema>{{.names = {"left", "right"},
                                               .skeleton = {{0, 1}},
                                               .horizontal_flip = {1, 0},
                                               .oks_sigmas = {.1, .2}}}});
  directory::DirectoryWriter writer(temp.path(), catalog, {{"session", 1}});
  const auto path = writer.root();
  CHECK_FALSE(fs::exists(path));
  const std::vector<std::uint8_t> rgb(8 * 8 * 3, 63);
  const std::array positives{directory::object({.name = "marker",
                                                .box = shape->box,
                                                .area = shape->area,
                                                .mask = resized,
                                                .joints = shape->joints})};
  auto policy = []() {
    return nlohmann::json{{"default_confidence", .25}};
  };
  writer.Write(1, 8, 8, rgb, {}, {{"frame", 3}}, 1, policy);
  REQUIRE(writer.published() == 1);
  CHECK(fs::file_size(path / "train/000001.jsonl") == 0);
  CompilerConfig config{.source_dir = path.string(),
                        .output_dir = (temp / "compiled").string(),
                        .split = "train",
                        .target_width = 8,
                        .target_height = 8,
                        .num_workers = 1};
  const auto previous = DatasetCompiler::prepare(config, {"train"});
  writer.Write(3, 8, 8, rgb, positives, {{"frame", 7}}, 1, policy);
  CHECK(writer.published() == 1);
  CHECK(DatasetCompiler::prepare(config, {"train"}).splits.front().image_count == 1);
  writer.Write(2, 8, 8, rgb, positives, {{"frame", 5}}, 1, policy);
  REQUIRE(writer.published() == 3);
  for (const auto& item : fs::directory_iterator(path))
    if (item.is_directory())
      CHECK(item.path().filename() == "train");
  CHECK(directory::asset_path(path / "train", 999999, directory::Asset::Image).filename() ==
        "1000000.png");
  DatasetCompiler::compile(previous, 0);
  CHECK(CompiledDataset::open(fs::path(config.output_dir) / "train.bin").eligible_count() == 1);
  config.output_dir = (temp / "updated").string();
  DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
  const auto restored = CompiledDataset::open(fs::path(config.output_dir) / "train.bin");
  REQUIRE(restored.eligible_count() == 3);
  CHECK(restored.image_labels(0).empty());
  REQUIRE(restored.class_catalog()->ordered_equal(catalog));
  const auto ann = restored.annotations(1);
  REQUIRE(ann.labels.size() == 1);
  CHECK(ann.instance_joints(0)[0].visibility == Visibility::Occluded);
  CHECK(ann.instance_joints(0)[1].visibility == Visibility::Unannotated);
  CHECK(ann.instance_rle(ann.labels[0]).size() == resized.size());
  CHECK(ann.labels[0].original_area == 8);
  CHECK_THROWS(writer.Write(1, 8, 8, rgb, {}, {{"frame", 3}}, 1, policy));
  CHECK_THROWS_AS(directory::DirectoryWriter(path, catalog, {}), std::invalid_argument);
  CHECK_THROWS_AS(directory::DirectoryWriter(path / "uncreated", catalog, {}),
                  std::invalid_argument);
  for (const auto& entry : fs::directory_iterator(path))
    if (entry.is_directory())
      CHECK(entry.path().filename() == "train");
  SECTION("sequential split discovery protects existing roots and descendants") {
    auto sequential = nlohmann::json::parse(std::ifstream(path / "categories.json"));
    sequential.erase("splits");
    test::write_text_file(path / "categories.json", sequential.dump());
    const auto before = DatasetCompiler::prepare(config, {"train"});
    REQUIRE(before.splits.front().image_count == 3);
    const auto children = [&] {
      std::set<fs::path> result;
      for (const auto& item : fs::directory_iterator(path))
        result.insert(item.path().filename());
      return result;
    };
    const auto original_children = children();
    CHECK_THROWS_AS(directory::DirectoryWriter(path, catalog, {}), std::invalid_argument);
    CHECK_THROWS_AS(directory::DirectoryWriter(path / "train" / "new-segment", catalog, {}),
                    std::invalid_argument);
    CHECK(children() == original_children);
    CHECK_FALSE(fs::exists(path / "train" / "new-segment"));
    config.output_dir = (temp / "compiled-sequence").string();
    const auto after = DatasetCompiler::prepare(config, {"train"});
    REQUIRE(after.splits.front().image_count == before.splits.front().image_count);
    DatasetCompiler::compile(after, 0);
    CHECK(CompiledDataset::open(fs::path(config.output_dir) / "train.bin").eligible_count() == 3);
  }
  SECTION("stale metadata rejects a definite precommit ordinal") {
    fs::rename(path / "categories.json", path / "original.json");
    fs::copy_file(path / "original.json", path / "categories.json");
    CHECK_THROWS_AS(writer.Write(4, 8, 8, rgb, {}, {{"frame", 8}}, 1, policy),
                    directory::DirectoryOutputStale);
    CHECK_FALSE(fs::exists(path / "train/000004.png"));
  }
  SECTION("replaced train cannot inherit a previously confirmed count") {
    fs::rename(path / "train", temp / "original-train");
    fs::create_directory(path / "train");
    CHECK_THROWS_AS(writer.Write(4, 8, 8, rgb, {}, {{"frame", 8}}, 1, policy),
                    directory::DirectoryOutputStale);
    CHECK(fs::is_empty(path / "train"));
    CHECK(nlohmann::json::parse(
              std::ifstream(path / "categories.json"))["splits"]["train"]["total"] == 3);
  }
  SECTION("verification after metadata installation carries the actual uncertain range") {
    writer.Write(5, 8, 8, rgb, {}, {{"frame", 9}}, 1, policy);
    test::ScopedLstatRefusal refuse(path, 2);
    try {
      writer.Write(4, 8, 8, rgb, {}, {{"frame", 8}}, 1, policy);
      FAIL("postcommit verification was not exercised");
    } catch (const directory::DirectoryPublicationUncertain& e) {
      CHECK(e.first == 4);
      CHECK(e.last == 5);
    }
    CHECK(nlohmann::json::parse(
              std::ifstream(path / "categories.json"))["splits"]["train"]["total"] == 5);
    CHECK(writer.ConfirmPublication(4, 5));
    CHECK_FALSE(writer.ConfirmPublication(4, 4));
    SECTION("a replacement root cannot confirm even with identical contents") {
      fs::rename(path, temp / "original-root");
      fs::copy(temp / "original-root", path, fs::copy_options::recursive);
      CHECK_FALSE(writer.ConfirmPublication(4, 5));
    }
    SECTION("a replacement metadata inode cannot confirm") {
      fs::copy_file(path / "categories.json", path / "copy.json");
      fs::rename(path / "copy.json", path / "categories.json");
      CHECK_FALSE(writer.ConfirmPublication(4, 5));
    }
  }
  CHECK(writer.published() == 3);
}

TEST_CASE("compiled annotations preserve continuous source meaning in both resize modes",
          compiler_tags) {
  const ScopedTempDir root("faithful-annotations");
  const FixtureSpec fixture{.root_dir = root.path().string(),
                            .width = 16,
                            .height = 8,
                            .num_images = 1,
                            .pixel_evidence = true};
  create_synthetic_dataset(fixture);
  overwrite_annotation(
      fs::path(dataset_dir(fixture)) / "train/000001.jsonl",
      R"({"class":"person","bbox_xyxy":[-0.5,1.25,12.5,6.75],"id":0,"image_id":0,"category_id":0,"area":7.25,"iscrowd":1,"ignore":1,"mask_rle_encoding":"row_major_start_length","mask_rle":""})"
      "\n"
      R"({"class":"person","bbox_xyxy":[-0.5,1.25,12.5,6.75],"id":8,"image_id":0,"category_id":42})"
      "\n"
      R"({"class":"person","mask_rle_encoding":"row_major_start_length","mask_rle":"36:8 52:8 68:8 84:8"})");
  for (const auto mode : {ImageResizeMode::Stretch, ImageResizeMode::Letterbox}) {
    const auto config = resized_fixture_config(fixture, mode, 1);
    DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0U);
    const auto store = CompiledDataset::open(compiled_bin_path(fixture));
    CHECK(store.header().version == FORMAT_VERSION);
    CHECK(store.header().resize_mode == mode);
    const auto geometry = store.geometry(0);
    CHECK(geometry.resized_width == 8U);
    const float* pixels = store.image_pixels(0);
    // Reciprocal multiplication may differ from scalar division by one float32 step; padding stays exact.
    const auto max_ulps = mode == ImageResizeMode::Stretch ? 1U : 0U;
    CHECK_THAT(pixels[0], Catch::Matchers::WithinULP(
                              mode == ImageResizeMode::Stretch ? 48.0F / 255.0F : 0.0F, max_ulps));
    CHECK_THAT(pixels[64], Catch::Matchers::WithinULP(
                               mode == ImageResizeMode::Stretch ? 80.0F / 255.0F : 0.0F, max_ulps));
    CHECK_THAT(pixels[128],
               Catch::Matchers::WithinULP(mode == ImageResizeMode::Stretch ? 112.0F / 255.0F : 0.0F,
                                          max_ulps));
    CHECK(geometry.resized_height == (mode == ImageResizeMode::Stretch ? 8U : 4U));
    const auto labels = store.image_labels(0);
    REQUIRE(labels.size() == 3U);
    CHECK(labels[0].bbox_x1 == -0.25F);
    CHECK(labels[0].bbox_y1 == (mode == ImageResizeMode::Stretch ? 1.25F : 2.625F));
    CHECK(labels[0].bbox_x2 == labels[1].bbox_x2);
    CHECK(labels[0].original_area == 7.25);
    CHECK(labels[0].is_crowd());
    CHECK(labels[0].raw_ignore());
    CHECK(labels[0].has_mask());
    CHECK(labels[0].has_annotation_id());
    CHECK(labels[0].annotation_id == 0U);
    CHECK(labels[0].has_source_category());
    CHECK(labels[0].source_category_id == 0U);
    CHECK(labels[1].source_category_id == 42U);
    CHECK_FALSE(labels[1].has_mask());
    CHECK(store.instance_rle(0, labels[0]).empty());
    CHECK(store.masks_available());
    CHECK(labels[0].source_ordinal < labels[1].source_ordinal);
    CHECK(labels[1].source_ordinal < labels[2].source_ordinal);
    CHECK(labels[2].bbox_x1 == 2.0F);
    CHECK(labels[2].bbox_x2 == 6.0F);
    CHECK(labels[2].original_area == 32.0);
    CHECK(store.image_entry(0).has_source_image_id == 1U);
    CHECK(store.image_entry(0).source_image_id == 0U);
  }
}

TEST_CASE("compiled opening checks the file format and trusts annotation metadata", compiler_tags) {
  const ScopedTempDir root("compiled-format-admission");
  // CLEANUP-IGNORE: The format and provenance tests explicitly use the same tiny geometry through the shared compiled-fixture factory, then mutate different persisted records.
  const FixtureSpec fixture{.root_dir = root.path().string(),
                            .width = 16,
                            .height = 16,
                            .num_images = 1,
                            .background_images = 0};
  const auto original = create_open_fixture(fixture);
  const auto mutate = [&](auto change, bool invalid_format = true) {
    const auto path = root / "invalid.bin";
    auto file = mutable_compiled_copy(fixture, path);
    auto header = original.header();
    auto label = original.image_labels(0).front();
    change(header, label);
    // CLEANUP-IGNORE: These fixtures rewrite the common file header before different index/label mutations; failure policy and persisted edits remain local.
    file.seekp(0);
    file.write(reinterpret_cast<const char*>(&header), sizeof(header));
    write_first_label(file, original.image_entry(0), label);
    file.close();
    if (invalid_format)
      CHECK_THROWS(CompiledDataset::open(path));
    else
      CHECK_NOTHROW(CompiledDataset::open(path));
  };
  mutate([](auto& header, auto&) { header.version = 7U; });
  mutate([](auto& header, auto&) { header.version = 8U; });
  mutate([](auto& header, auto&) { header.version = 9U; });
  mutate([](auto& header, auto&) { header.version = 10U; });
  mutate([](auto& header, auto&) { header.version = 11U; });
  mutate([](auto& header, auto&) { header.resize_mode = static_cast<ImageResizeMode>(255U); });
  mutate([](auto& header, auto&) { header.index_offset = header.total_file_size + 1U; });
  mutate([](auto&, auto& label) { label.original_area = std::numeric_limits<double>::infinity(); },
         false);
  mutate([](auto&, auto& label) { label.bbox_x1 = std::numeric_limits<float>::quiet_NaN(); },
         false);
  mutate([](auto&, auto& label) { label.flags = 128U; }, false);
  mutate([](auto&, auto& label) { label.flags &= ~kAnnotationMask; }, false);
  mutate(
      [](auto&, auto& label) {
        label.mask_rle_offset = std::numeric_limits<decltype(label.mask_rle_offset)>::max();
      },
      false);
}

TEST_CASE("compiled payload reads validate selected locators without scanning unrelated slots",
          compiler_tags) {
  const ScopedTempDir root("compiled-data-locators");
  const FixtureSpec fixture{.root_dir = root.path().string(),
                            .width = 32,
                            .height = 32,
                            .num_images = 2,
                            .background_images = 0};
  const auto original = create_open_fixture(fixture);
  const bool labels = GENERATE(false, true);
  const auto defect = GENERATE(0, 1, 2, 3);
  CAPTURE(labels, defect);
  auto entry = original.image_entry(1);
  const auto& header = original.header();
  const auto bytes = labels ? entry.label_bytes : header.image_stride;
  const auto alignment = labels ? sizeof(RLEPair) : alignof(float);
  const std::array<std::uint64_t, 4> offsets{header.data_offset - alignment, header.data_offset + 1,
                                             header.index_offset - bytes + alignment,
                                             UINT64_MAX - alignment + 1};
  if (labels)
    entry.label_offset = offsets[defect];
  else
    entry.pixel_offset = offsets[defect];
  const auto path = root / "locators.bin";
  auto file = mutable_compiled_copy(fixture, path);
  file.seekp(static_cast<std::streamoff>(header.index_offset + sizeof(entry)));
  file.write(reinterpret_cast<const char*>(&entry), sizeof(entry));
  file.close();
  const auto source = CompiledDataset::open(path);
  CHECK(source.image_labels(0).size() == original.image_labels(0).size());
  CHECK(source.image_pixels(0)[0] == original.image_pixels(0)[0]);
  const std::array reads{CompiledImageRead{1, 0}};
  if (labels) {
    CHECK_THROWS(source.annotations(1));
    CHECK_THROWS(source.used_ranges(reads, header.max_label_bytes).next());
  } else {
    CHECK_THROWS(source.image_pixels(1));
    CHECK_THROWS(source.used_ranges(reads).next());
  }
}

TEST_CASE("known empty masks declare availability without RLE storage", compiler_tags) {
  const ScopedTempDir root("empty-mask-presence");
  const auto fixture = create_train_input(root.path(), 16, 16, 1);
  overwrite_annotation(
      fs::path(dataset_dir(fixture)) / "train/000001.jsonl",
      R"({"class":"person","bbox_xyxy":[1.25,2.5,7.75,9.5],"mask_rle_encoding":"row_major_start_length","mask_rle":""})");
  compile_existing_fixture(fixture);
  const auto store = CompiledDataset::open(compiled_bin_path(fixture));
  REQUIRE(store.image_labels(0).size() == 1U);
  CHECK(store.annotations(0).runs.empty());
  CHECK(store.masks_available());
  CHECK(store.image_labels(0)[0].has_mask());
  CHECK(store.image_labels(0)[0].original_area == 0.0);
  CHECK(store.image_labels(0)[0].bbox_x1 == 1.25F);
}

TEST_CASE("generic bbox narrowing rejects overflow and collapsed corners", compiler_tags) {
  const ScopedTempDir root("bbox-narrowing");
  const auto fixture = create_train_input(root.path(), 16, 16, 1);
  for (const auto& [bbox, expected] : std::array{
         std::pair{"[1e100,0,2e100,1]", "transformed bbox overflow"},
         std::pair{"[1,0,1.000000000001,1]", "transformed bbox loses strict corner ordering"}}) {
    overwrite_annotation(fs::path(dataset_dir(fixture)) / "train/000001.jsonl",
                         std::string(R"({"class":"person","bbox_xyxy":)") + bbox + "}");
    try {
      compile_existing_fixture(fixture);
      FAIL("invalid transformed bbox was accepted");
    } catch (const std::runtime_error& error) {
      CHECK(std::string(error.what()).contains(expected));
      CHECK(std::string(error.what()).contains("at line 1"));
    }
  }
}

TEST_CASE("generic annotation flags admit only exact boolean or integer zero and one",
          compiler_tags) {
  const ScopedTempDir root("exact-annotation-flags");
  const auto fixture = create_train_input(root.path(), 16, 8, 1);
  const auto annotation_path = fs::path(dataset_dir(fixture)) / "train/000001.jsonl";
  const auto record = [](const char* field, const char* value) {
    return std::string(
               R"({"class":"person","bbox_xyxy":[1,1,7,5],"id":0,"image_id":0,"category_id":0,"area":7.25,")") +
           field + "\":" + value + "}";
  };
  const auto read_artifact = [&] {
    std::ifstream file(compiled_bin_path(fixture), std::ios::binary);
    REQUIRE(file.is_open());
    std::ostringstream bytes;
    bytes << file.rdbuf();
    return bytes.str();
  };
  for (const auto mode : {ImageResizeMode::Stretch, ImageResizeMode::Letterbox}) {
    const auto config = resized_fixture_config(fixture, mode, 1);
    const auto compile = [&] {
      DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0U);
    };
    for (const char* field : {"iscrowd", "ignore"}) {
      for (const auto& [value, enabled] :
           std::array{std::pair{"false", false}, std::pair{"true", true}, std::pair{"0", false},
                      std::pair{"1", true}}) {
        overwrite_annotation(annotation_path, record(field, value));
        compile();
        const auto store = CompiledDataset::open(compiled_bin_path(fixture));
        REQUIRE(store.image_labels(0).size() == 1U);
        const auto& label = store.image_labels(0).front();
        CHECK(label.is_crowd() == (std::string_view(field) == "iscrowd" && enabled));
        CHECK(label.raw_ignore() == (std::string_view(field) == "ignore" && enabled));
        CHECK_FALSE(label.has_mask());
        CHECK(label.has_annotation_id());
        CHECK(label.annotation_id == 0U);
        CHECK(label.has_source_category());
        CHECK(label.source_category_id == 0U);
        CHECK(label.source_ordinal == 1U);
        CHECK(label.original_area == 7.25);
        CHECK(store.image_entry(0).has_source_image_id == 1U);
        CHECK(store.image_entry(0).source_image_id == 0U);
      }
      const auto accepted_artifact = read_artifact();
      for (const char* value : {"-1", "2", "4294967296", "4294967297", "-4294967296",
                                "18446744073709551615", "1.0", "\"1\""}) {
        overwrite_annotation(annotation_path, record(field, value));
        try {
          compile();
          FAIL("invalid annotation flag was accepted");
        } catch (const std::runtime_error& error) {
          CHECK(std::string(error.what()).contains("annotation flag must be"));
          CHECK(std::string(error.what()).contains("at line 1"));
        }
        CHECK(read_artifact() == accepted_artifact);
      }
    }
  }
}

TEST_CASE("compiler resize modes use canonical reflected admission", compiler_tags) {
  constexpr auto entries = mmltk::frameworks::reflection::enum_entries<ImageResizeMode>();
  STATIC_REQUIRE(entries.size() == 2U);
  STATIC_REQUIRE(entries[0].value == ImageResizeMode::Stretch);
  STATIC_REQUIRE(entries[1].value == ImageResizeMode::Letterbox);
  STATIC_REQUIRE(entries[0].name == "Stretch");
  STATIC_REQUIRE(entries[1].name == "Letterbox");
  CompilerConfig config;
  config.source_dir = "source";
  config.output_dir = "output";
  for (const auto entry : entries) {
    config.resize_mode = entry.value;
    CHECK(validate_compiler_config(config).has_value());
  }
  config.resize_mode = static_cast<ImageResizeMode>(255U);
  const auto invalid = validate_compiler_config(config);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error() == CompilerConfigViolation::InvalidStorage);
}

TEST_CASE("compiled readers trust recorded benchmark and Generic provenance", compiler_tags) {
  const ScopedTempDir root("compiled-provenance");
  // CLEANUP-IGNORE: The format and provenance tests explicitly use the same tiny geometry through the shared compiled-fixture factory, then mutate different persisted records.
  const FixtureSpec fixture{.root_dir = root.path().string(),
                            .width = 16,
                            .height = 16,
                            .num_images = 1,
                            .background_images = 0};
  const auto original = create_open_fixture(fixture);
  const auto path = root / "provenance.bin";
  const auto write = [&](const ImageEntry& image, const PackedInstance& label) {
    auto file = mutable_compiled_copy(fixture, path);
    file.seekp(static_cast<std::streamoff>(original.header().index_offset));
    file.write(reinterpret_cast<const char*>(&image), sizeof(image));
    write_first_label(file, original.image_entry(0), label);
  };
  for (const auto source :
       {AnnotationSource::Coco, AnnotationSource::Objects365, AnnotationSource::OpenImages,
        AnnotationSource::CoconutCoco, AnnotationSource::CoconutObjects365V1,
        AnnotationSource::CoconutObjects365V2}) {
    auto image = original.image_entry(0);
    auto label = original.image_labels(0)[0];
    image.source = source;
    image.has_source_image_id = 1U;
    image.source_image_id = 0U;
    label.flags |= kAnnotationCategory;
    label.source_category_id =
        source == AnnotationSource::OpenImages ? encode_open_images_category("/m/person") : 0U;
    write(image, label);
    REQUIRE_NOTHROW(CompiledDataset::open(path));
    image.has_source_image_id = 0U;
    write(image, label);
    CHECK(CompiledDataset::open(path).image_entry(0).has_source_image_id == 0U);
    image.has_source_image_id = 1U;
    label.flags &= ~kAnnotationCategory;
    label.source_category_id = 0U;
    write(image, label);
    CHECK_FALSE(CompiledDataset::open(path).image_labels(0).front().has_source_category());
    image.source = AnnotationSource::Generic;
    image.has_source_image_id = 0U;
    write(image, label);
    CHECK_NOTHROW(CompiledDataset::open(path));
  }
  auto unknown = original.image_entry(0);
  unknown.source = static_cast<AnnotationSource>(255U);
  write(unknown, original.image_labels(0)[0]);
  CHECK(CompiledDataset::open(path).image_entry(0).source == unknown.source);
}

TEST_CASE("category IDs reject arithmetic identity loss before publication",
          "[backend][data][catalog]") {
  const ScopedTempDir root("exact-category-ids");
  const auto fixture = create_train_input(root.path(), 8, 8, 1);
  const auto config = compiler_config(fixture);
  compile_existing_fixture(fixture);
  const auto destination = compiled_bin_path(fixture);
  const auto read_bytes = [&] {
    std::ifstream file(destination, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  };
  const auto original = read_bytes();
  const std::vector<nlohmann::json> invalid_ids{0.5,
                                                1.5,
                                                -1,
                                                -4294967295LL,
                                                4294967296ULL,
                                                4294967297ULL,
                                                std::numeric_limits<std::uint64_t>::max(),
                                                "1",
                                                true};
  for (const auto& id : invalid_ids) {
    CAPTURE(id);
    const nlohmann::json categories{{"classes", {{{"id", id}, {"name", "person"}}}}};
    {
      std::ofstream file(fs::path(dataset_dir(fixture)) / "categories.json");
      file << categories;
    }
    CHECK_THROWS(DatasetCompiler::prepare(config, {fixture.split}));
    CHECK(read_bytes() == original);
  }
}

TEST_CASE("compiled layout checks alignment and arithmetic without storage", compiler_tags) {
  auto layout = compute_file_layout(65U, 12U);
  CHECK(layout.data_offset == HUGE_PAGE_SIZE);
  CHECK(layout.dense_pixel_offset(63) == layout.data_offset + 63U * 12U);
  CHECK(layout.dense_pixel_offset(64) == layout.data_offset + 64U * 12U);
  ImageEntry entry{.label_bytes = 64};
  layout.assign_labels(entry);
  CHECK(entry.label_offset == compiled_align_up(layout.data_offset + 65U * 12U, sizeof(RLEPair)));
  CHECK(layout.index_offset == entry.label_offset + entry.label_bytes);
  CHECK(layout.max_label_bytes == 64);
  CHECK_THROWS(layout.dense_pixel_offset(65));
  constexpr auto maximum = std::numeric_limits<std::size_t>::max();
  CHECK_THROWS(compute_file_layout(2U, maximum));
  CHECK_THROWS(compute_file_layout(1U, maximum - 3U));
  CHECK_THROWS(compute_file_layout(
      static_cast<std::uint32_t>(COMPILED_METADATA_CAPACITY / sizeof(ImageEntry) + 1U), 12U));
  CHECK_THROWS(annotation_layout(maximum, 0U));
  CHECK_THROWS(annotation_layout(0U, maximum));
  constexpr auto maximum_record = std::numeric_limits<std::uint32_t>::max() & ~std::uint32_t{7};
  CHECK(annotation_layout(0U, maximum_record / sizeof(RLEPair)).used_bytes == maximum_record);
  CHECK_THROWS(annotation_layout(0U, maximum_record / sizeof(RLEPair) + 1U));
  CHECK(annotation_layout(1U, 62500U).used_bytes == 500064U);
  const std::vector<std::string> names{"person"};
  for (const auto mode : {ImageResizeMode::Stretch, ImageResizeMode::Letterbox}) {
    const auto header = make_file_header({1U, 1U, 1U, 3U, 1U, 12U, mode}, names, layout);
    CHECK(header.num_slots == 65U);
    CHECK(header.num_images == 1U);
    CHECK(validate_compiled_file_sections(header, layout.total_size).index_offset ==
          layout.index_offset);
    auto invalid = header;
    invalid.data_offset += HUGE_PAGE_SIZE;
    CHECK_THROWS(validate_compiled_file_sections(invalid, layout.total_size));
    invalid = header;
    invalid.image_stride = maximum;
    CHECK_THROWS(validate_compiled_file_sections(invalid, layout.total_size));
    invalid = header;
    ++invalid.total_file_size;
    CHECK_THROWS(validate_compiled_file_sections(invalid, invalid.total_file_size));
  }
  CHECK_THROWS(make_file_header({1U, 1U, 1U, 3U, 65536U, 12U}, names, layout));
}

TEST_CASE("pixel mappings retain borrowed addresses across sparse run growth", compiler_tags) {
  const ScopedTempDir root("stable-compiled-blocks");
  detail::StorageReservationPool reservations(root.path());
  auto artifact =
      detail::StagedArtifact::create(reservations, root / "slots.bin", 0, "stable slots");
  auto peer_artifact =
      detail::StagedArtifact::create(reservations, root / "peer.bin", 0, "peer slots");
  const auto layout = compute_file_layout(1, 12);
  detail::CompiledSlotStorage storage(artifact, layout);
  detail::CompiledSlotStorage peer(peer_artifact, layout);
  std::promise<void> storage_started, peer_started;
  std::future<void> storage_sealed, peer_sealed;
  storage.prepare_pixels(0);
  auto first = storage.pixels(0);
  auto* const address = first.data();
  address[0] = 0.25F;
  for (std::size_t i = 1; i <= COMPILED_PIXEL_RUN_SLOTS; ++i)
    CHECK(storage.reserve_slot() == i);
  storage.prepare_pixels(COMPILED_PIXEL_RUN_SLOTS);
  auto last = storage.pixels(COMPILED_PIXEL_RUN_SLOTS);
  last.data()[0] = 0.75F;
  CHECK(first.data() == address);
  CHECK(address[0] == 0.25F);
  CHECK_THROWS(storage.pixels(0));
  CHECK_THROWS(storage.pixels(1));
  CHECK_THROWS(storage.prepare_pixels(COMPILED_PIXEL_RUN_SLOTS + 1));
  float persisted = 0;
  ImageEntry record{.status = ImageStatus::Eligible, .original_width = 1, .original_height = 1};
  storage.assign_record(COMPILED_PIXEL_RUN_SLOTS, record);
  artifact.file().pread_all(&persisted, sizeof(persisted), record.pixel_offset);
  CHECK(persisted == 0.75F);
  first = {};
  {
    auto labels = peer.labels(0);
    auto incoming = storage.labels(COMPILED_PIXEL_RUN_SLOTS);
    const auto start_seal = [](detail::CompiledSlotStorage& owner, std::promise<void>& started) {
      return test::launch_async([&] {
        started.set_value();
        owner.quiesce();
      });
    };
    storage_sealed = start_seal(storage, storage_started);
    peer_sealed = start_seal(peer, peer_started);
    await_test_promise(storage_started, "sparse storage sealer started");
    await_test_promise(peer_started, "peer storage sealer started");
    MMLTK_EXPECT_PENDING(REQUIRE, peer_sealed);
    labels = std::move(incoming);
    await_test_future(peer_sealed, "last label lease releases its original run");
    CHECK_THROWS(peer.labels(0));
    PackedInstance label{};
    label.bbox_x2 = label.bbox_y2 = 1;
    label.source_ordinal = 19;
    detail::CompiledLabelWorkspace::OutputLease output;
    output.labels = {&label, 1};
    set_annotation_extent(record, 1, 0, "transferred label");
    labels.append(record, std::move(output));
  }
  MMLTK_EXPECT_PENDING(REQUIRE, storage_sealed);
  CHECK(last.data()[0] == persisted);
  last = {};
  await_test_future(storage_sealed, "last pixel lease releases the sparse run");
  storage.quiesce();
  CHECK_THROWS(storage.reserve_slot());
  CHECK_THROWS(storage.pixels(0));
  CHECK_THROWS(storage.prepare_pixels(0));
  CHECK_THROWS(storage.assign_record(0, record));
  CHECK_THROWS(storage.labels(0));
  const auto settled = storage.layout();
  const std::array<std::string, 1> names{"person"};
  const auto header = make_file_header({1, 1, 1, 3, 1, settled.image_stride}, names, settled);
  std::vector<ImageEntry> index(settled.num_slots);
  index.at(COMPILED_PIXEL_RUN_SLOTS) = record;
  storage.write_metadata(header, {}, index, {});
  const auto source = CompiledDataset::open(artifact.path());
  CHECK(source.slot_count() == COMPILED_PIXEL_RUN_SLOTS + 1);
  CHECK_FALSE(source.eligible(0));
  REQUIRE(source.eligible(COMPILED_PIXEL_RUN_SLOTS));
  CHECK(source.image_pixels(COMPILED_PIXEL_RUN_SLOTS)[0] == persisted);
  const auto labels = source.image_labels(COMPILED_PIXEL_RUN_SLOTS);
  REQUIRE(labels.size() == 1);
  CHECK(labels[0].source_ordinal == 19);
}

TEST_CASE("unavailable indexed pixel backing preserves the prior published file",
          "[backend][data][compiler][storage]") {
  const ScopedTempDir root("indexed-storage-capacity");
  const auto published = root / "train.bin";
  std::ofstream(published) << "previous";
  detail::StorageReservationPool reservations(published);
  fs::path temporary;
  {
    auto artifact = detail::StagedArtifact::create(reservations, published, 0, "indexed staging");
    temporary = artifact.path();
    const auto unavailable =
        compiled_align_up(fs::space(root.path()).capacity + PAGE_SIZE, PAGE_SIZE);
    detail::CompiledSlotStorage storage(artifact, compute_file_layout(1, unavailable));
    CHECK_THROWS_AS(storage.prepare_pixels(0), detail::InsufficientStorage);
    CHECK_THROWS(storage.pixels(0));
  }
  CHECK_FALSE(fs::exists(temporary));
  CHECK(reservations.outstanding() == 0);
  std::string contents;
  std::ifstream(published) >> contents;
  CHECK(contents == "previous");
}

TEST_CASE("categorical resize agrees exactly with dense nearest-center sampling",
          "[backend][data][compiler][mask]") {
  using namespace dataset;
  using namespace resize;
  const MaskDimensions source_size{11U, 7U};
  const std::vector<std::vector<RLEPair>> masks{{},
                                                {{0U, 77U}},
                                                {{0U, 1U}, {76U, 1U}},
                                                {{8U, 21U}, {31U, 9U}},
                                                {{0U, 4U}, {4U, 7U}, {14U, 11U}, {25U, 3U}},
                                                {{38U, 1U}}};
  MaskResizeScratch scratch;
  const auto check_bounds = [](const RowMajorMaskBounds& actual,
                               const RowMajorMaskBounds& expected) {
    CHECK(actual.has_foreground == expected.has_foreground);
    CHECK(actual.min_x == expected.min_x);
    CHECK(actual.min_y == expected.min_y);
    CHECK(actual.max_x == expected.max_x);
    CHECK(actual.max_y == expected.max_y);
  };
  for (const auto target_size :
       {MaskDimensions{1U, 1U}, MaskDimensions{3U, 2U}, MaskDimensions{11U, 7U},
        MaskDimensions{23U, 19U}, MaskDimensions{19U, 3U}})
    for (const auto mode : {ImageResizeMode::Stretch, ImageResizeMode::Letterbox})
      for (const auto& pairs : masks) {
        INFO("target " << target_size.width << "x" << target_size.height << " mode "
                       << static_cast<int>(mode) << " runs " << pairs.size());
        const auto geometry = compute_image_resize_geometry(
            source_size.width, source_size.height, target_size.width, target_size.height, mode);
        std::vector<std::uint8_t> source,
            target(std::size_t(target_size.width) * target_size.height, 0U);
        RowMajorMaskBounds expected_source, actual_source;
        materialize_row_major_mask(pairs, source_size, &source, &expected_source);
        for (std::uint32_t y = 0U; y < geometry.resized_height; ++y) {
          const auto sy = std::min<std::uint64_t>(
              source_size.height - 1U,
              ((2ULL * y + 1U) * source_size.height) / (2ULL * geometry.resized_height));
          for (std::uint32_t x = 0U; x < geometry.resized_width; ++x) {
            const auto sx = std::min<std::uint64_t>(
                source_size.width - 1U,
                ((2ULL * x + 1U) * source_size.width) / (2ULL * geometry.resized_width));
            target[std::size_t(y + geometry.offset_y) * target_size.width + x + geometry.offset_x] =
                source[sy * source_size.width + sx];
          }
        }
        const auto expected = encode_dense_row_major_mask(target, target_size);
        EncodedRowMajorMask actual;
        actual.bounds = append_resized_row_major_mask(pairs, source_size, target_size, geometry,
                                                      &scratch, actual.pairs, &actual_source);
        REQUIRE(actual.pairs.size() == expected.pairs.size());
        for (std::size_t i = 0; i < actual.pairs.size(); ++i) {
          CHECK(actual.pairs[i].start == expected.pairs[i].start);
          CHECK(actual.pairs[i].length == expected.pairs[i].length);
        }
        check_bounds(actual.bounds, expected.bounds);
        check_bounds(actual_source, expected_source);
      }
  const auto geometry = compute_image_resize_geometry(11U, 7U, 1U, 1U, ImageResizeMode::Stretch);
  std::vector<RLEPair> output;
  for (const auto& invalid :
       std::vector<std::vector<RLEPair>>{{{0U, 1U}, {77U, 1U}},
                                         {{0U, 1U}, {76U, 0U}},
                                         {{0U, 5U}, {4U, 2U}},
                                         {{70U, 8U}},
                                         {{std::numeric_limits<std::uint32_t>::max(), 2U}}})
    CHECK_THROWS_AS(
        append_resized_row_major_mask(invalid, source_size, {1U, 1U}, geometry, &scratch, output),
        std::runtime_error);
  const std::array<RLEPair, 1> valid{{{0U, 1U}}};
  CHECK_THROWS_AS(append_resized_row_major_mask(
                      valid, source_size, {1U, 1U},
                      {1U, 1U, std::numeric_limits<std::uint32_t>::max(), 0U}, &scratch, output),
                  std::invalid_argument);
  RowMajorMaskBounds sentinel{1U, 2U, 3U, 4U, true};
  CHECK_FALSE(append_resized_row_major_mask({}, {}, {1U, 1U}, geometry, &scratch, output, &sentinel)
                  .has_foreground);
  CHECK(output.empty());
  CHECK(sentinel.min_x == 1U);
  CHECK(sentinel.has_foreground);
}

TEST_CASE("interval mask projection appends atomically and handles full slabs",
          "[backend][data][compiler][mask]") {
  using namespace dataset;
  using namespace resize;
  MaskResizeScratch scratch;
  const std::array<RLEPair, 3> adjacent{{{0, 2}, {2, 3}, {7, 1}}};
  std::vector<RLEPair> output{{11, 2}};
  const auto identity = compute_image_resize_geometry(4, 2, 4, 2, ImageResizeMode::Stretch);
  const auto bounds =
      append_resized_row_major_mask(adjacent, {4, 2}, {4, 2}, identity, &scratch, output);
  REQUIRE(output.size() == 3);
  CHECK(output[0].start == 11);
  CHECK(output[0].length == 2);
  CHECK(output[1].start == 0);
  CHECK(output[1].length == 5);
  CHECK(output[2].start == 7);
  CHECK(output[2].length == 1);
  CHECK(bounds.min_x == 0);
  CHECK(bounds.max_x == 4);
  CHECK(bounds.min_y == 0);
  CHECK(bounds.max_y == 2);
  const auto unchanged = output;
  RowMajorMaskBounds sentinel{1, 2, 3, 4, true};
  const std::array<RLEPair, 2> invalid{{{0, 1}, {7, 2}}};
  const auto one = compute_image_resize_geometry(4, 2, 1, 1, ImageResizeMode::Stretch);
  CHECK_THROWS(
      append_resized_row_major_mask(invalid, {4, 2}, {1, 1}, one, &scratch, output, &sentinel));
  CHECK(std::ranges::equal(output, unchanged, [](auto a, auto b) {
    return a.start == b.start && a.length == b.length;
  }));
  CHECK(sentinel.min_x == 1);
  CHECK(sentinel.min_y == 2);
  CHECK(sentinel.has_foreground);
  const auto empty =
      append_resized_row_major_mask({}, {}, {1, 1}, one, &scratch, output, &sentinel);
  CHECK_FALSE(empty.has_foreground);
  CHECK(output.size() == unchanged.size());
  CHECK(sentinel.min_x == 1);
  // Source-work coverage: neither the full source nor target canvas is visited.
  const std::array<RLEPair, 1> full{{{0, 1000000000}}};
  const auto large =
      compute_image_resize_geometry(1000000, 1000, 2000000, 2000, ImageResizeMode::Stretch);
  output.clear();
  scratch = {};
  const auto complete = append_resized_row_major_mask(full, {1000000, 1000}, {2000000, 2000}, large,
                                                      &scratch, output);
  REQUIRE(output.size() == 1);
  CHECK(output[0].length == 4000000000U);
  CHECK(complete.max_x == 2000000);
  CHECK(complete.max_y == 2000);
  CHECK(scratch.intervals.capacity() == 0);
}

TEST_CASE("independent mask slabs never merge across their append boundary",
          "[backend][data][compiler][mask]") {
  using namespace dataset;
  using namespace resize;
  std::vector<RLEPair> output;
  const std::pair<std::uint32_t, std::uint32_t> full{0, 4};
  RowMajorMaskBounds first_bounds, second_bounds;
  MaskRunEmitter first(output, output.size(), 4, &first_bounds);
  first.slab(0, 2, std::span(&full, 1));
  MaskRunEmitter second(output, output.size(), 4, &second_bounds);
  second.slab(2, 4, std::span(&full, 1));
  REQUIRE(output.size() == 2);
  CHECK(output[0].length == 8);
  CHECK(output[1].start == 8);
  CHECK(output[1].length == 8);
  CHECK(first_bounds.max_y == 2);
  CHECK(second_bounds.min_y == 2);
  CHECK(second_bounds.max_y == 4);
  MaskResizeScratch scratch;
  const auto identity = compute_image_resize_geometry(4, 4, 4, 4, ImageResizeMode::Stretch);
  const std::array<RLEPair, 1> a{{{0, 8}}}, b{{{8, 8}}};
  output.clear();
  (void)append_resized_row_major_mask(a, {4, 4}, {4, 4}, identity, &scratch, output);
  (void)append_resized_row_major_mask(b, {4, 4}, {4, 4}, identity, &scratch, output);
  REQUIRE(output.size() == 2);
  CHECK(output[0].length == 8);
  CHECK(output[1].start == 8);
  const auto before = output;
  MaskRunEmitter overflow(output, output.size(), 4, nullptr, "source start overflow",
                          "source length overflow");
  CHECK_THROWS_WITH(overflow.run(std::uint64_t{UINT32_MAX} + 1, std::uint64_t{UINT32_MAX} + 2),
                    "source start overflow");
  CHECK_THROWS_WITH(overflow.run(0, std::uint64_t{UINT32_MAX} + 1), "source length overflow");
  CHECK(std::ranges::equal(before, output, [](auto left, auto right) {
    return left.start == right.start && left.length == right.length;
  }));
}

TEST_CASE("bounded mask projection counts its complete coalesced extent without retaining overflow",
          "[backend][data][compiler][mask]") {
  namespace masks = dataset;
  using mmltk::backend::data::RLEPair;
  const std::array source{RLEPair{0, 1}, RLEPair{1, 1}, RLEPair{4, 1}, RLEPair{6, 1},
                          RLEPair{9, 1}};
  const auto geometry = resize::compute_image_resize_geometry(5, 2, 5, 2, ImageResizeMode::Stretch);
  masks::MaskResizeScratch scratch;
  std::vector<RLEPair> output{{13, 2}};
  masks::RowMajorMaskBounds bounds{99, 98, 97, 96, true};
  try {
    (void)masks::append_resized_row_major_mask(source, {5, 2}, {5, 2}, geometry, &scratch, output,
                                               &bounds, 3);
    FAIL("bounded mask output must reject the complete required extent");
  } catch (const masks::MaskRunCapacityError& error) {
    CHECK(error.required_runs() == 5);  // Four coalesced runs plus the preceding independent mask.
  }
  REQUIRE(output.size() == 1);
  CHECK(output[0].start == 13);
  CHECK(output[0].length == 2);
  CHECK(output.capacity() <= 3);
  CHECK(bounds.min_x == 99);
  CHECK(bounds.max_y == 96);
  (void)masks::append_resized_row_major_mask(source, {5, 2}, {5, 2}, geometry, &scratch, output,
                                             &bounds, 5);
  REQUIRE(output.size() == 5);
  CHECK(output[1].start == 0);
  CHECK(output[1].length == 2);
  CHECK(output.back().start == 9);
  CHECK(bounds.min_x == 0);
  CHECK(bounds.max_y == 2);
  std::vector<RLEPair> empty;
  CHECK_THROWS_AS(masks::append_resized_row_major_mask(source, {5, 2}, {5, 2}, geometry, &scratch,
                                                       empty, nullptr, 0),
                  masks::MaskRunCapacityError);
  CHECK(empty.empty());
  CHECK(empty.capacity() == 0);
}

TEST_CASE("benchmark progress drains outside producers and preserves withdrawal boundaries",
          "[backend][data][benchmark][progress]") {
  using namespace benchmark_internal;
  const BenchmarkTraceSink quiet;
  TestGate held("first callback while producers advance");
  std::vector<BenchmarkCompileProgress> updates;
  ProgressReporter reporter(
      [&](const auto& value) {
        updates.push_back(value);
        if (updates.size() == 1)
          held.ArriveAndWait();
      },
      quiet);
  reporter.phase(DatasetCompilePhase::Planning);
  std::future<void> producing;
  const auto release = release_on_exit(held);
  REQUIRE(held.WaitEntered(5s));
  producing = test::launch_async([&] {
    reporter.pixels(0, 10000);
    for (std::uint64_t i = 1; i <= 4095; ++i) {
      reporter.pixel_completed();
      reporter.source_activity(BenchmarkDatasetSource::kCoco2017, "artifact " + std::to_string(i));
      reporter.transfers().update(
          DownloadProgress{.artifact_id = "one",
                           .transfer = {.completed_bytes = i, .total_bytes = 10000}},
          reporter);
    }
    for (unsigned i = 0; i < 100; ++i)
      reporter.warning("best effort source warning");
    for (unsigned i = 0; i < 1000; ++i)
      reporter.transfers().update(DownloadProgress{.artifact_id = "repair-" + std::to_string(i),
                                                   .transfer = {.total_bytes = 1, .attempt = 2}},
                                  reporter);
    reporter.invalidate_pixels(95);  // Every completed image is already accounted.
    reporter.transfers().update(
        DownloadProgress{.artifact_id = "one",
                         .transfer = {.completed_bytes = 7, .total_bytes = 10000, .attempt = 2}},
        reporter);
  });
  // The blocked callback cannot retain producer/reporter/source locks. Thousands
  // of intermediate updates fit the bounded coalescing queue while it is held.
  await_test_future(producing, "progress producers with a held callback", 5s);
  held.Release();
  reporter.flush();
  REQUIRE(updates.size() < 128);
  CHECK(updates.front().phase == DatasetCompilePhase::Planning);
  CHECK(updates.back().tracks.pixels.completed == 4000);
  CHECK(updates.back().tracks.pixels.invalidated == 95);
  CHECK(updates.back().tracks.acquisition.completed == 7);
  CHECK(updates.back().tracks.acquisition.invalidated == 4088);
  CHECK(updates.back().sources.front().retry_count == 1001);
  CHECK(std::ranges::any_of(
      updates, [](const auto& value) { return value.tracks.pixels.invalidated == 95; }));
}

TEST_CASE("benchmark throughput consumers retain captured facts without blocking producers",
          "[backend][data][benchmark][progress]") {
  using namespace benchmark_internal;
  const bool with_progress = GENERATE(false, true);
  TestGate held("throughput consumer while producers advance");
  std::vector<nlohmann::json> throughputs;
  const BenchmarkTraceSink trace = [&](std::string_view event, const nlohmann::json& fields) {
    if (event != "benchmark.pixel_compile.throughput")
      return;
    throughputs.push_back(fields);
    if (throughputs.size() == 1)
      held.ArriveAndWait();
  };
  BenchmarkCompileProgress observed;
  BenchmarkProgressCallback callback;
  if (with_progress)
    callback = [&](const auto& value) {
      observed = value;
    };
  ProgressReporter reporter(std::move(callback), trace);
  std::future<void> producing;
  const auto release = release_on_exit(held);
  reporter.phase(DatasetCompilePhase::Planning);
  REQUIRE(held.WaitEntered(5s));
  producing = test::launch_async([&] {
    reporter.pixels(0, 10);
    reporter.source_activity(BenchmarkDatasetSource::kCoco2017, "ready source");
    for (unsigned i = 0; i < 4; ++i)
      reporter.pixel_completed();
    reporter.invalidate_pixels(1);
  });
  await_test_future(producing, "progress producers with a held throughput consumer");
  held.Release();
  reporter.flush();
  REQUIRE(throughputs.size() >= 2);
  const auto& last = throughputs.back();
  CHECK(last.at("completed_images") == 3);
  CHECK(last.at("total_images") == 10);
  CHECK(last.at("split") == "train and val");
  for (const auto* field : {"elapsed_seconds", "images_per_second", "eta_seconds"})
    CHECK(last.at(field).is_number_float());
  if (with_progress) {
    CHECK(observed.tracks.pixels.completed == 3);
    CHECK(observed.tracks.pixels.invalidated == 1);
  }
}

TEST_CASE(
    "benchmark selected activity traces preserve phase order without retaining producer locks",
    "[backend][data][benchmark][progress]") {
  using namespace benchmark_internal;
  TestGate held("selected pixel activity while producers advance");
  std::vector<DatasetCompilePhase> traced;
  bool phase_mismatch = false;
  bool entered = false;
  BenchmarkCompileProgress observed;
  const BenchmarkTraceSink trace = [&](std::string_view event, const nlohmann::json& fields) {
    if (event != "benchmark.progress.activity" || fields.contains("source"))
      return;
    const auto phase = static_cast<DatasetCompilePhase>(fields.at("phase").get<unsigned>());
    traced.push_back(phase);
    if (!entered && phase == DatasetCompilePhase::Pixels) {
      entered = true;
      held.ArriveAndWait();
    }
  };
  ProgressReporter reporter(
      [&](const auto& value) {
        phase_mismatch = phase_mismatch || traced.empty() || traced.back() != value.phase;
        observed = value;
      },
      trace);
  std::future<void> producing;
  const auto release = release_on_exit(held);
  reporter.phase(DatasetCompilePhase::Indexing, 0, 10);
  reporter.pixels(0, 10);
  reporter.phase(DatasetCompilePhase::Indexing, 10, 10);
  REQUIRE(held.WaitEntered(5s));
  producing = test::launch_async([&] {
    reporter.pixel_completed();
    reporter.invalidate_indexing(3);
    reporter.phase(DatasetCompilePhase::Indexing, 10, 10);
  });
  await_test_future(producing, "progress producers with a held selected-activity consumer");
  held.Release();
  reporter.flush();
  CHECK(traced == (std::vector{DatasetCompilePhase::Indexing, DatasetCompilePhase::Pixels,
                               DatasetCompilePhase::Indexing, DatasetCompilePhase::Pixels}));
  CHECK_FALSE(phase_mismatch);
  CHECK(observed.phase == DatasetCompilePhase::Pixels);
  CHECK(observed.tracks.pixels.completed == 1);
  CHECK(observed.tracks.labels.invalidated == 3);
}

TEST_CASE("compile observer deadlines expose a lone completion without a later producer",
          "[backend][data][compile_progress]") {
  using namespace benchmark_internal;
  std::promise<void> observed;
  auto ready = observed.get_future();
  bool reported = false;
  const BenchmarkTraceSink quiet;
  ProgressReporter reporter(
      [&](const auto& value) {
        if (!reported && value.tracks.pixels.completed == 1) {
          reported = true;
          observed.set_value();
        }
      },
      quiet);
  reporter.phase(DatasetCompilePhase::Indexing, 10, 10);
  reporter.pixels(0, 1000);
  reporter.pixel_completed();
  await_test_future(ready, "dirty pixel deadline without a count quantum");
  reporter.flush();
}

TEST_CASE("Directory counters remain exact while their observer is held",
          "[backend][data][compile_progress]") {
  struct Observer {
    TestGate gate{"Directory observer"};
    std::vector<CompileProgress> values;
  } observer;

  CompileTelemetry telemetry{
    10000,
    {.context = &observer, .report = [](void* context, const CompileProgress& value) noexcept {
       auto& owner = *static_cast<Observer*>(context);
       owner.values.push_back(value);
       if (owner.values.size() == 1)
         owner.gate.ArriveAndWait();
     }}};
  compiler_internal::ProgressCounter counter{&telemetry,
                                             compiler_internal::ProgressCounter::Stage::kPixels};
  std::future<void> producing;
  const auto release = release_on_exit(observer.gate);
  counter.add_completed(1);
  REQUIRE(observer.gate.WaitEntered(5s));
  producing = test::launch_async([&] {
    for (unsigned i = 1; i < 4095; ++i)
      counter.add_completed(1);
  });
  await_test_future(producing, "Directory producers independent of observer capacity");
  CHECK(telemetry.snapshot().tracks.pixels.completed == 4095);
  observer.gate.Release();
  telemetry.flush();
  CHECK(observer.values.back().tracks.pixels.completed == 4095);
}

TEST_CASE("benchmark work follows unfinished tracks after indexing and across repair",
          "[backend][data][benchmark][progress]") {
  using namespace benchmark_internal;
  const BenchmarkTraceSink quiet;
  BenchmarkCompileProgress last;
  ProgressReporter reporter([&](const auto& value) { last = value; }, quiet);
  reporter.phase(DatasetCompilePhase::Indexing, 4, 10);
  reporter.pixels(0, 0, false);
  reporter.phase(DatasetCompilePhase::Indexing, 10, 10);
  reporter.pixel_completed();
  reporter.flush();
  CHECK(last.phase == DatasetCompilePhase::Pixels);
  CHECK(last.completed == 1);
  CHECK_FALSE(last.tracks.pixels.total_known);
  reporter.invalidate_indexing(3);
  reporter.flush();
  CHECK(last.phase == DatasetCompilePhase::Indexing);
  CHECK(last.completed == 7);
  CHECK(last.tracks.labels.invalidated == 3);
  reporter.phase(DatasetCompilePhase::Indexing, 10, 10);
  reporter.phase(DatasetCompilePhase::Syncing, 0, 3);
  reporter.flush();
  CHECK(last.phase == DatasetCompilePhase::Syncing);
  CHECK(last.completed == 0);
}

namespace {
struct BenchmarkCancellationFixture {
  struct Tag;
  using Source = mmltk::common::concurrency::EventCancellationSource<Tag, false>;
  using Observation = mmltk::common::concurrency::CancellationObservation;
  std::pair<Source, Source::Token> external = Source::Mint();
  benchmark_internal::BenchmarkCompileCancellation cancellation{
    Observation::Borrow(external.second)};
  const Observation observation = Observation::Borrow(cancellation);
  const detail::CompileExecutionLimits limits{
    .transient_bytes = mmltk::common::system::host_page_size(),
    .descriptors = 8,
    .task_records = 4};
};
}  // namespace

TEST_CASE(
    "benchmark callback failures survive execution attachment and warning failures stay nonfatal",
    "[backend][data][benchmark][progress]") {
  using namespace benchmark_internal;
  BenchmarkCancellationFixture fixture;
  const BenchmarkTraceSink quiet;
  const auto failed = [&](std::exception_ptr value) {
    fixture.cancellation.fail(std::move(value));
  };
  ProgressReporter warning([](const auto&) { throw std::runtime_error("warning callback"); }, quiet,
                           {}, failed);
  warning.warning("best effort warning");
  CHECK_NOTHROW(warning.flush());
  CHECK_FALSE(fixture.observation.requested());
  CHECK_NOTHROW(fixture.cancellation.rethrow_failure());
  ProgressReporter reporter([](const auto&) { throw std::runtime_error("progress callback"); },
                            quiet, {}, failed);
  reporter.phase(DatasetCompilePhase::Planning);
  CHECK_THROWS_WITH(reporter.flush(), "progress callback");
  CHECK(fixture.observation.requested());
  CHECK(fixture.observation.descriptor() == fixture.external.second.descriptor());
  CHECK_FALSE(fixture.external.second.cancelled());
  CHECK_THROWS_WITH(fixture.cancellation.rethrow_failure(), "progress callback");
  CHECK_THROWS_WITH(reporter.phase(DatasetCompilePhase::Publishing, 0, 1), "progress callback");
  detail::CompileExecution execution(1, {}, fixture.limits, fixture.observation);
  const auto generation = execution.admission_generation();
  {
    const auto binding = fixture.cancellation.bind_execution(execution);
    CHECK(execution.admission_generation() > generation);
    CHECK(execution.interruption());
    CHECK_THROWS_AS(fixture.cancellation.bind_execution(execution), std::logic_error);
    fixture.cancellation.cancel();
    fixture.cancellation.cancel();
    fixture.cancellation.fail(std::make_exception_ptr(std::runtime_error("later source failure")));
  }
  CHECK_THROWS_WITH(fixture.cancellation.rethrow_failure(), "progress callback");
  CHECK(fixture.external.first
            .RequestCancel());  // The borrowed descriptor is still owned by the caller.
  CHECK(fixture.external.second.cancelled());
}

TEST_CASE("benchmark cancellation observes an external stop without inventing a failure",
          "[backend][data][benchmark][progress]") {
  BenchmarkCancellationFixture fixture;
  CHECK_FALSE(fixture.cancellation.cancelled());
  CHECK(fixture.external.first.RequestCancel());
  CHECK(fixture.cancellation.cancelled());
  CHECK(fixture.observation.requested());
  CHECK(fixture.cancellation.descriptor() == fixture.external.second.descriptor());
  CHECK_NOTHROW(fixture.cancellation.rethrow_failure());
  fixture.cancellation.cancel();
  fixture.cancellation.cancel();
  CHECK_NOTHROW(fixture.cancellation.rethrow_failure());
}

TEST_CASE("benchmark progress failure wakes admission and drains physical borrowers",
          "[backend][data][benchmark][progress][concurrency]") {
  using namespace benchmark_internal;
  using namespace detail;
  BenchmarkCancellationFixture fixture;
  TestGate physical("active benchmark workspace borrower");
  CompileNotice resource_waiting;
  std::atomic<bool> observed_cancellation{false}, parked_ran{false};
  const BenchmarkTraceSink quiet;
  ProgressReporter reporter(
      [](const auto&) { throw std::runtime_error("live progress failure"); }, quiet, {},
      [&](std::exception_ptr error) { fixture.cancellation.fail(std::move(error)); });
  CompileExecution execution(1, {}, fixture.limits, fixture.observation,
                             [&](std::string_view event, const CompileExecutionSnapshot&) {
                               if (event == "compile.resource.wait")
                                 resource_waiting.notify();
                             });
  const auto binding = fixture.cancellation.bind_execution(execution);
  CompileExecution::Dependency dependency(execution);
  auto parked = execution.try_subscribe(
      dependency, dependency.generation(),
      {.kind = CompileTaskKind::Normalize,
       .work = [&](std::size_t, const CompileAllowance&) { parked_ran.store(true); }});
  REQUIRE(parked);
  CHECK(execution.snapshot().parked[static_cast<std::size_t>(CompileParkReason::Dependency)] == 1);
  std::future<CompileAllowance> admission;
  const ScopedTestCleanup release([&] {
    fixture.cancellation.cancel();
    physical.Release();
    if (admission.valid())
      admission.wait();
  });
  auto active = execution.submit(
      {.kind = CompileTaskKind::Pixels,
       .resources = {.bytes = fixture.limits.transient_bytes, .supplied_workspace = true},
       .work = [&](std::size_t, const CompileAllowance& allowance) {
         const auto workspace = allowance.workspace();
         workspace.front() = std::byte{17};
         physical.ArriveAndWait();
         observed_cancellation.store(fixture.observation.requested());
         workspace.back() =
             std::byte{23};  // Cancellation cannot shorten physical workspace custody.
       }});
  REQUIRE(physical.WaitEntered(5s));
  admission = test::launch_async([&] {
    return execution.reserve({.bytes = fixture.limits.transient_bytes, .supplied_workspace = true});
  });
  resource_waiting.wait("benchmark admission waiting for the held workspace");
  reporter.phase(DatasetCompilePhase::Planning);
  CHECK_THROWS_WITH(reporter.flush(), "live progress failure");
  MMLTK_EXPECT_FUTURE_FAILURE(CHECK_THROWS_WITH, admission,
                              "benchmark failure wakes descriptor-backed admission", 2s,
                              "dataset compilation cancelled");
  CHECK(fixture.observation.requested());
  CHECK_FALSE(fixture.external.second.cancelled());
  CHECK_FALSE(active.ready());
  CHECK_THROWS_WITH(parked->wait(), "dataset compilation cancelled");
  CHECK_FALSE(active.ready());
  physical.Release();
  CHECK_NOTHROW(active.wait());
  CHECK_THROWS_WITH(execution.join(), "dataset compilation cancelled");
  CHECK(observed_cancellation.load());
  CHECK_FALSE(parked_ran.load());
  const auto drained = execution.snapshot();
  CHECK(drained.active == 0);
  CHECK(drained.records == 0);
  CHECK(drained.leased == 0);
  fixture.cancellation.cancel();
  fixture.cancellation.fail(std::make_exception_ptr(std::runtime_error("drain failure")));
  CHECK_THROWS_WITH(fixture.cancellation.rethrow_failure(), "live progress failure");
}

TEST_CASE("benchmark held progress failure survives execution retirement during unwinding",
          "[backend][data][benchmark][progress][concurrency]") {
  using namespace benchmark_internal;
  BenchmarkCancellationFixture fixture;
  TestGate observer("progress observer held across execution retirement");
  std::promise<void> execution_retired;
  auto compiling = test::launch_async([&] {
    try {
      const BenchmarkTraceSink quiet;
      ProgressReporter reporter(
          [&](const auto&) {
            observer.ArriveAndWait();
            throw std::runtime_error("late progress failure");
          },
          quiet, {},
          [&](std::exception_ptr error) { fixture.cancellation.fail(std::move(error)); });
      struct Retired {
        std::promise<void>& event;
        ~Retired() { release_test_promise(event); }
      } retired{execution_retired};
      detail::CompileExecution execution(1, {}, fixture.limits, fixture.observation);
      const auto binding = fixture.cancellation.bind_execution(execution);
      reporter.phase(DatasetCompilePhase::Planning);
      if (!observer.WaitEntered(5s))
        throw std::runtime_error("progress observer did not enter");
      throw std::runtime_error("later source setup failure");
    } catch (...) {
      // The reporter has drained its callback before the outer session catch.
      fixture.cancellation.rethrow_failure();
      throw;
    }
  });
  const ScopedTestCleanup release([&] {
    observer.Release();
    if (compiling.valid())
      compiling.wait();
  });
  await_test_promise(execution_retired, "execution retired while the observer remains held", 5s);
  CHECK_FALSE(fixture.cancellation.cancelled());
  observer.Release();
  MMLTK_EXPECT_FUTURE_FAILURE(CHECK_THROWS_WITH, compiling,
                              "late observer failure drained during unwinding", 2s,
                              "late progress failure");
  CHECK(fixture.cancellation.cancelled());
  fixture.cancellation.cancel();
  fixture.cancellation.fail(
      std::make_exception_ptr(std::runtime_error("failure after reporter retirement")));
  CHECK_THROWS_WITH(fixture.cancellation.rethrow_failure(), "late progress failure");
}

TEST_CASE("benchmark binding transitions serialize concurrent progress failure",
          "[backend][data][benchmark][progress][concurrency]") {
  using namespace benchmark_internal;
  const bool attaching = GENERATE(false, true);
  CAPTURE(attaching);
  BenchmarkCancellationFixture fixture;
  TestGate transition("execution binding transition and observer failure");
  std::promise<void> failure_delivered;
  auto failure_ready = failure_delivered.get_future();
  const BenchmarkTraceSink quiet;
  ProgressReporter reporter(
      [&](const auto&) {
        transition.ArriveAndWait();
        throw std::runtime_error("concurrent progress failure");
      },
      quiet, {},
      [&](std::exception_ptr error) {
        fixture.cancellation.fail(std::move(error));
        release_test_promise(failure_delivered);
      });
  auto execution_scope = test::launch_async([&] {
    detail::CompileExecution execution(1, {}, fixture.limits, fixture.observation);
    const auto generation = execution.admission_generation();
    if (attaching)
      transition.ArriveAndWait();
    {
      const auto binding = fixture.cancellation.bind_execution(execution);
      if (!attaching)
        transition.ArriveAndWait();
      else {
        failure_ready.wait();
        return execution.interruption() && execution.admission_generation() > generation;
      }
    }
    // Destruction races the released failure callback after scoped detachment.
    return true;
  });
  const ScopedTestCleanup release([&] {
    transition.Release();
    release_test_promise(failure_delivered);
    if (execution_scope.valid())
      execution_scope.wait();
  });
  reporter.phase(DatasetCompilePhase::Planning);
  REQUIRE(transition.WaitEntered(5s, 2));
  transition.Release();
  CHECK_THROWS_WITH(reporter.flush(), "concurrent progress failure");
  CHECK(await_test_future(execution_scope, "concurrent benchmark binding transition"));
  fixture.cancellation.cancel();
  fixture.cancellation.fail(
      std::make_exception_ptr(std::runtime_error("subsequent progress failure")));
  CHECK_THROWS_WITH(fixture.cancellation.rethrow_failure(), "concurrent progress failure");
}

TEST_CASE(
    "compile preparation uses owner capacities protected reserves and the fixed budget formula",
    "[backend][data][compile][resources]") {
  using namespace detail;
  const auto page = mmltk::common::system::host_page_size();
  std::array<CompileWorkspaceProfile, 6> profiles{};
  profiles[0] = {page * 3, page};
  profiles[3] = {32ULL << 20, page * 2};
  const auto small = CompileWorkspacePlan::prepare(2, profiles, page);
  CHECK(small.protected_bytes == page * 4);
  CHECK(small.budget == (256ULL << 20));
  CHECK(small.contexts == 2);
  CHECK(small.context_bytes == (32ULL << 20));
  const auto large = CompileWorkspacePlan::prepare(12, profiles, page);
  CHECK(large.budget == large.protected_bytes + 12 * (32ULL << 20));
  profiles[3].normal_bytes = 1ULL << 30;
  const auto capped = CompileWorkspacePlan::prepare(12, profiles, page);
  CHECK(capped.budget == CompileWorkspacePlan::ceiling);
  CHECK(capped.contexts <= 12);
  std::uint64_t materialized = capped.protected_bytes;
  for (auto bytes : capped.context_capacities)
    materialized += bytes;
  CHECK(materialized <= capped.budget);
  profiles[3].normal_bytes = CompileWorkspacePlan::ceiling + page;
  const auto oversized = CompileWorkspacePlan::prepare(2, profiles, page);
  CHECK(oversized.context_bytes ==
        page * 3);  // Legal large image is an exceptional request, not a preparation rejection.
  CHECK_THROWS_AS(CompileWorkspacePlan::prepare(2, profiles, CompileWorkspacePlan::ceiling),
                  InsufficientCompileResources);
  for (const std::size_t workers : {1, 6, 24}) {
    std::array<CompileWorkspaceProfile, 6> enabled;
    enabled.fill({1ULL << 30, page});
    const auto bounded = CompileWorkspacePlan::prepare(workers, enabled, page);
    CHECK(bounded.contexts <= workers);
    CHECK(bounded.protected_bytes == page * 7);
    CHECK(bounded.budget <= CompileWorkspacePlan::ceiling);
    if (workers >= enabled.size())
      CHECK(bounded.budget == CompileWorkspacePlan::ceiling);
    auto ordinary = bounded.budget - bounded.protected_bytes;
    for (const auto bytes : bounded.context_capacities) {
      REQUIRE(bytes <= ordinary);
      ordinary -= bytes;
    }
    // Remaining ordinary bytes form a usable tail; the plan does not multiply
    // protected windows or increase its ceiling to fit all class maxima.
    CHECK(ordinary % page == 0);
  }
}

TEST_CASE("compile arena windows share ordinary node capacity and retain physical borrowers",
          "[backend][data][compile][resources]") {
  using namespace detail;
  const auto window = GENERATE(CompileWorkspaceWindow::Task, CompileWorkspaceWindow::SharedSource);
  CAPTURE(window);
  const auto page = mmltk::common::system::host_page_size();
  const std::array<CompileWorkspaceProfile, 3> profiles{
    {{page * 2, page}, {page * 8, page}, {page * 4, page}}};
  const auto plan = CompileWorkspacePlan::prepare(3, profiles, page, page * 18);
  REQUIRE(plan.context_capacities == std::vector<std::size_t>{page * 8, page * 4, page * 2});
  const auto node = mmltk::common::system::NumaTopology::Capture().permitted_nodes.front();
  const std::array nodes{node, node, node};
  std::size_t releases = 0;
  CompileArenaBank bank(plan, nodes, [&] { ++releases; }, true);
  // Even an eligible smaller reserve must remain free while ordinary backing fits.
  auto small = bank.acquire(page, false, true, CompileWorkClass::Extraction, window);
  auto fragment = bank.acquire(page, false);
  auto middle =
      bank.acquire(page * 4, false, false, CompileWorkClass::Count, CompileWorkspaceWindow::Task);
  auto large = bank.acquire(page * 8, false, false, CompileWorkClass::Count,
                            CompileWorkspaceWindow::SharedSource);
  auto* const base = small.bytes().data();
  small.bytes()[0] = std::byte{37};
  CHECK(base != middle.bytes().data());
  CHECK(base != large.bytes().data());
  CHECK(middle.bytes().data() != large.bytes().data());
  CHECK_FALSE(small.exceptional());
  CHECK_FALSE(middle.exceptional());
  CHECK_FALSE(large.exceptional());
  for (const auto request : {CompileWorkspaceWindow::Task, CompileWorkspaceWindow::SharedSource}) {
    CHECK(bank.normal_fit(page * 8, false, CompileWorkClass::Count, request));
    CHECK_FALSE(bank.fits(page * 8, false, CompileWorkClass::Count, request));
    CHECK_THROWS_AS(bank.acquire(page * 8, true, false, CompileWorkClass::Count, request),
                    InsufficientCompileResources);
  }
  CHECK_FALSE(bank.fits(page));  // No unmarked Task request may use a reserve.
  CHECK_FALSE(bank.fits(page, false, CompileWorkClass::Extraction));
  CHECK_FALSE(bank.fits(page, true, CompileWorkClass::Output));
  auto completion = bank.acquire(page, false, true, CompileWorkClass::Extraction);
  CHECK_FALSE(bank.fits(page, true, CompileWorkClass::Extraction));
  auto source = bank.acquire(page, false, false, CompileWorkClass::Count,
                             CompileWorkspaceWindow::SharedSource);
  CHECK_FALSE(
      bank.fits(page, false, CompileWorkClass::Count, CompileWorkspaceWindow::SharedSource));
  CHECK(source.bytes().data() != completion.bytes().data());
  CHECK(bank.snapshot().locked == plan.budget);
  CHECK(bank.snapshot().exceptional_reserved == 0);
  auto borrower = small.slice(0, page);
  small = {};
  CHECK(releases == 0);
  CHECK_FALSE(bank.fits(page * 2, false, CompileWorkClass::Count, window));
  CHECK(borrower.bytes()[0] == std::byte{37});
  borrower = {};
  CHECK(releases == 1);
  CHECK_FALSE(bank.fits(page * 2, false, CompileWorkClass::Count, window));
  fragment = {};
  CHECK(releases == 2);
  auto reused = bank.acquire(page * 2, false, false, CompileWorkClass::Count, window);
  CHECK(reused.bytes().data() == base);
  CHECK(reused.bytes()[0] == std::byte{37});
  CHECK(bank.snapshot().reused == 1);
  CHECK(bank.snapshot().resident == plan.budget);
  CHECK(bank.snapshot().physical_retirements == 0);
  reused = {};
  middle = {};
  large = {};
  // One larger image can use several planning contexts while protected
  // completion and source borrowers remain physically live.
  const auto ordinary = plan.budget - plan.protected_bytes;
  REQUIRE(ordinary > plan.context_bytes);
  REQUIRE(bank.normal_fit(ordinary));
  auto combined = bank.acquire(ordinary, false);
  CHECK_FALSE(combined.exceptional());
  CHECK(combined.bytes().data() == base);
  CHECK(bank.snapshot().observation.backing_regions == 1);
  CHECK(bank.snapshot().observation.largest_ordinary_capacity == ordinary);
  CHECK(bank.snapshot().exceptional_reserved == 0);
  CHECK(bank.snapshot().resident == plan.budget);
}

TEST_CASE("Directory annotations preserve external JSON presence and last-key interpretation",
          compiler_tags) {
  const ScopedTempDir root("directory-json-presence");
  const auto fixture = create_train_input(root.path(), 16, 8, 1);
  const auto path = fs::path(dataset_dir(fixture)) / "train/000001.jsonl";
  auto config = compiler_config(fixture);
  config.num_workers = 1;
  config.target_width = 8;
  config.target_height = 4;
  const auto compile = [&] {
    DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
  };
  overwrite_annotation(
      path,
      "\n"
      R"({"class":false,"class":"person","bbox_xyxy":null,"bbox_xyxy":[-0.5,1.25,12.5,6.75],"image_id":9,"image_id":0,"id":null,"id":0,"category_id":0,"iscrowd":2,"iscrowd":1,"ignore":false,"ignore":true,"area":null,"area":7.25,"mask_rle_encoding":"wrong","mask_rle_encoding":"row_major_start_length","mask_rle":3,"mask_rle":"","image_size_wh":[16.75,8.25],"unknown":{"nested":[null,false,"ignored",18446744073709551616]}})"
      "\n\n"
      R"({"class":"person","bbox_xyxy":[1,1,2,2],"id":18446744073709551615,"image_id":0})"
      "\n" +
          std::string(
              R"({"class":"person","bbox_xyxy":[0,0,18446744073709551616,18446744073709551616],"area":18446744073709551616,"unknown":)") +
          std::string(2048, '[') + "18446744073709551616" + std::string(2048, ']') + "}");
  compile();
  const auto store = CompiledDataset::open(compiled_bin_path(fixture));
  REQUIRE(store.image_labels(0).size() == 3);
  const auto& first = store.image_labels(0)[0];
  CHECK(first.source_ordinal == 2);
  CHECK(first.annotation_id == 0);
  CHECK(first.has_annotation_id());
  CHECK(first.has_source_category());
  CHECK(first.source_category_id == 0);
  CHECK(first.is_crowd());
  CHECK(first.raw_ignore());
  CHECK(first.has_mask());
  CHECK(first.mask_rle_pairs == 0);
  CHECK(first.original_area == 7.25);
  CHECK(first.bbox_x1 == -0.25F);
  CHECK(first.bbox_y1 == 0.625F);
  CHECK(first.bbox_x2 == 6.25F);
  CHECK(first.bbox_y2 == 3.375F);
  CHECK(store.image_labels(0)[1].source_ordinal == 4);
  CHECK(store.image_labels(0)[1].annotation_id == UINT64_MAX);
  CHECK_FALSE(store.image_labels(0)[1].has_mask());
  CHECK(store.image_entry(0).has_source_image_id);
  CHECK(store.image_entry(0).source_image_id == 0);
  CHECK(store.image_labels(0)[2].source_ordinal == 5);
  CHECK(store.image_labels(0)[2].original_area == 18446744073709551616.0);
  CHECK(store.image_labels(0)[2].bbox_x2 == 9223372036854775808.0F);
  for (const auto field : {"id", "image_id", "category_id"})
    for (const auto value : {"-1", "1.0", "true", "null", "18446744073709551616"}) {
      overwrite_annotation(path, std::string(R"({"class":"person","bbox_xyxy":[0,0,1,1],")") +
                                     field + "\":" + value + "}");
      CHECK_THROWS(compile());
      const auto retained = CompiledDataset::open(compiled_bin_path(fixture));
      CHECK(retained.image_labels(0)[0].source_ordinal == 2);
    }
  for (const auto record : {R"({"class":"person","bbox_xyxy":[0,0,1,1]} {})",
                            R"({"class":"person","bbox_xyxy":[0,0,1,1],"unknown":[1e999]})",
                            R"({"class":"person","bbox_xyxy":[0,0,true,1]})",
                            R"({"class":"person","bbox_xyxy":[0,0,1,1],"area":true})"}) {
    overwrite_annotation(path, record);
    CHECK_THROWS(compile());
  }
  fs::remove(path);
  CHECK_THROWS(compile());
  CHECK(CompiledDataset::open(compiled_bin_path(fixture)).image_labels(0).size() == 3);
}

TEST_CASE("Directory grows admitted annotation storage and preserves ordered publication",
          compiler_tags) {
  const ScopedTempDir root("directory-complete-label-extent");
  const auto fixture = create_train_input(root.path(), 8, 8, 3);
  const auto path = fs::path(dataset_dir(fixture)) / "train/000001.jsonl";
  constexpr auto count = 9000U;
  {
    std::ofstream file(path, std::ios::trunc);
    for (std::size_t i = 0; i < count; ++i)
      file
          << R"({"class":"person","bbox_xyxy":[0,0,1,1],"mask_rle_encoding":"row_major_start_length","mask_rle":"0:1"})"
          << '\n';
    std::ofstream sibling(fs::path(dataset_dir(fixture)) / "train/000002.jsonl", std::ios::trunc);
    sibling << R"({"class":"person","bbox_xyxy":[0,0,1,1]})" << '\n';
  }
  auto config = compiler_config(fixture);
  config.num_workers = GENERATE(1, 3);
  DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
  const auto source = CompiledDataset::open(compiled_bin_path(fixture));
  const auto expected = annotation_layout(count, count).used_bytes;
  REQUIRE(source.image_labels(0).size() == count);
  CHECK(source.image_entry(0).label_bytes == expected);
  CHECK(source.header().max_label_bytes == expected);
  CHECK(expected > 500000U);
  CHECK(source.image_labels(1).size() == 1);
  CHECK(source.image_entry(1).label_offset == source.image_entry(0).label_offset + expected);
  CHECK(source.image_entry(2).label_offset == 0);
  for (const auto& label : source.image_labels(0))
    CHECK(source.instance_rle(0, label).size() == 1);
}

TEST_CASE("Directory large source masks may compile to a small bounded payload",
          "[backend][data][compiler][mask]") {
  const ScopedTempDir root("directory-source-mask-workspace");
  const auto fixture = create_train_input(root.path(), 512, 512, 1);
  const auto path = fs::path(dataset_dir(fixture)) / "train/000001.jsonl";
  constexpr auto source_runs = 512U * 512U / 2U;
  static_assert(source_runs * sizeof(RLEPair) > detail::CompiledLabelWorkspace::initial_capacity);
  {
    std::ofstream file(path, std::ios::trunc);
    file
        << R"({"class":"person","bbox_xyxy":[0,0,512,512],"mask_rle_encoding":"row_major_start_length","mask_rle":")";
    for (std::size_t i = 0; i < source_runs; ++i)
      file << i * 2 << ":1 ";
    file << "\"}\n";
  }
  auto config = compiler_config(fixture);
  config.num_workers = 1;
  config.target_width = 2;
  config.target_height = 2;
  DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
  // CLEANUP-IGNORE: Distinct mask projection and cancellation scenarios independently open their output and guard the label before different payload checks.
  const auto store = CompiledDataset::open(compiled_bin_path(fixture));
  REQUIRE(store.image_labels(0).size() == 1);
  const auto& label = store.image_labels(0)[0];
  CHECK(label.has_mask());
  CHECK(label.original_area == source_runs);
  CHECK(label.mask_rle_pairs <= 2);
  CHECK(store.image_entry(0).label_bytes <= sizeof(PackedInstance) + 2 * sizeof(RLEPair));
  const auto baseline = test::read_binary_file(compiled_bin_path(fixture));
  // Identity projection preserves each separated source run. Its bounded
  // continuation must still count the whole mask after storage is exhausted.
  config.target_width = fixture.width;
  config.target_height = fixture.height;
  try {
    DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
    FAIL("oversized projected mask was accepted");
  } catch (const std::runtime_error& error) {
    const std::string message = error.what();
    CHECK(message.contains("too many RLE pairs for one instance"));
  }
  CHECK(test::read_binary_file(compiled_bin_path(fixture)) == baseline);
}

TEST_CASE("Directory one-core continuations keep ready labels running behind held physical output",
          "[backend][data][compiler][concurrency]") {
  using namespace detail;
  const bool cancel = GENERATE(false, true);
  const ScopedTempDir root("directory-one-core-ready");
  CAPTURE(cancel);
  const auto fixture = create_train_input(root.path(), 16, 8, 2);
  auto config = compiler_config(fixture);
  config.num_workers = 1;
  // More than one bounded quantum verifies that a continuation retains its own
  // parser/output storage and that completing another stage does not release it.
  {
    std::ofstream file(fs::path(dataset_dir(fixture)) / "train/000002.jsonl", std::ios::trunc);
    for (std::size_t i = 0; i < 96; ++i)
      file << R"({"class":"person","bbox_xyxy":[1,1,2,2],"id":0})" << '\n';
  }
  const auto baseline_plan = DatasetCompiler::prepare(config, {"train"});
  DatasetCompiler::compile(baseline_plan, 0);
  const auto old_bytes = test::read_binary_file(compiled_bin_path(fixture));

  struct Observations {
    HeldDirectoryTask output{"Directory prepared extent physical completion"};
    std::promise<void> opened;
    std::shared_future<void> source_ready = opened.get_future().share();
    std::atomic<bool> invalid_budget{false};
    std::atomic<std::uint64_t> locked{0};
    std::atomic<std::size_t> continuations{0};
    benchmark_internal::BenchmarkTraceSink trace =
        mmltk::backend::data::testsupport::benchmark_trace();
  } observations;

  const DirectoryCompileObservation observer{
    &observations,
    [](void* context, CompileTaskKind kind, std::uint32_t image, bool complete) {
      auto& state = *static_cast<Observations*>(context);
      if (state.trace)
        state.trace(
            "directory.task",
            {{"kind", static_cast<unsigned>(kind)}, {"image", image}, {"complete", complete}});
      if (kind == CompileTaskKind::Archive && image == 1 && complete)
        release_test_promise(state.opened);
      // Open the peer before prepared Output 0 can hold the sole file service.
      // This completion has returned its CPU grant, so the service can open that
      // source on the same one-CPU budget while this physical callback waits.
      if (kind == CompileTaskKind::Header && image == 0 && complete)
        state.source_ready.wait();
      if (kind == CompileTaskKind::Output && image == 0 && complete)
        state.output.hold();
      if (kind == CompileTaskKind::Labels && image == 1 && complete) {
        const auto quantum = ++state.continuations;
        // Image 0 has no records, and both headers are already complete. At this
        // first yield no other CPU task can precede the prepared-output service.
        // Its returned CPU grant lets that service enter even on one CPU.
        if (quantum == 1)
          state.output.entered.wait();
        else
          state.output.observe_peer();
      }
    },
    [](void* context, std::string_view, const CompileExecutionSnapshot& snapshot) {
      auto& state = *static_cast<Observations*>(context);
      if (snapshot.active + snapshot.external > 1 ||
          snapshot.live[static_cast<std::size_t>(CompileWorkClass::Acquisition)] ||
          snapshot.live[static_cast<std::size_t>(CompileWorkClass::Gather)])
        state.invalid_budget.store(true);
      if (state.output.holding.load() &&
          (!snapshot.live[static_cast<std::size_t>(CompileWorkClass::Annotations)] ||
           !snapshot.live[static_cast<std::size_t>(CompileWorkClass::Pixels)] ||
           !snapshot.live[static_cast<std::size_t>(CompileWorkClass::Output)]))
        state.invalid_budget.store(true);
      const auto previous = state.locked.exchange(snapshot.normal_locked);
      if (previous && previous != snapshot.normal_locked)
        state.invalid_budget.store(true);
    }};
  config.observation = &observer;
  const auto plan = DatasetCompiler::prepare(config, {"train"});
  DirectoryCompileRun run(plan, [&] {
    release_test_promise(observations.opened);
    observations.output.unblock();
  });
  auto& compile = run.completion;
  observations.output.require_overlap("ready Directory label continuation");
  CHECK_FALSE(observations.invalid_budget.load());
  CHECK(observations.locked.load() > 0);
  if (cancel)
    REQUIRE(run.RequestCancel());
  observations.output.gate.Release();
  if (cancel)
    MMLTK_EXPECT_FUTURE_FAILURE(CHECK_THROWS, compile, "cancelled Directory drain", 30s);
  else {
    await_test_future(compile, "Directory completion", 30s);
    CHECK(observations.continuations.load() >= 3);
  }
  CHECK_FALSE(observations.invalid_budget.load());
  const auto new_bytes = test::read_binary_file(compiled_bin_path(fixture));
  CHECK(new_bytes == old_bytes);
}

TEST_CASE("Directory independent pixels enter shared lanes while an input completion is held",
          "[backend][data][compiler][concurrency]") {
  using namespace detail;
  const ScopedTempDir root("directory-independent-pixels");
  const auto fixture = create_train_input(root.path(), 32, 16, 2);
  auto config = directory_worker_config(
      fixture, 3, "requires three admitted CPUs for held input completion and independent output");
  config.target_width = 16;
  config.target_height = 8;
  HeldDirectoryTask header("first Directory input completion");
  const DirectoryCompileObservation observer{
    &header, [](void* context, CompileTaskKind kind, std::uint32_t image, bool complete) {
      auto& state = *static_cast<HeldDirectoryTask*>(context);
      if (kind == CompileTaskKind::Header && complete && !image)
        state.hold();
      if (kind == CompileTaskKind::Pixels && !complete && image == 1)
        state.await_and_observe_peer();
    }};
  config.observation = &observer;
  const auto plan = DatasetCompiler::prepare(config, {"train"});
  DirectoryCompileRun run(plan, [&] { header.unblock(); });
  auto& compile = run.completion;
  header.require_overlap("independent Directory resize");
  header.gate.Release();
  await_test_future(compile, "Directory peer settlement", 30s);
  CHECK(CompiledDataset::open(compiled_bin_path(fixture)).image_entries().size() == 2);
}

TEST_CASE("Directory file services preserve Extraction floors and peer pixels through held Output",
          "[backend][data][compiler][concurrency]") {
  using namespace detail;
  const bool hold_completion = GENERATE(false, true);
  const bool cancel = GENERATE(false, true);
  const ScopedTempDir root("directory-file-service-floors");
  const auto fixture = create_train_input(root.path(), 32, 16, 4);
  auto config = directory_worker_config(
      fixture, 4, "requires four admitted CPUs for the four live class floors");
  const auto baseline = compile_baseline(fixture, config);

  struct State {
    bool completion;
    TestGate input{"Directory Extraction service"};
    HeldDirectoryTask output{"Directory occupied Output service"};
    std::promise<void> extraction{};
    std::atomic<bool> invalid_budget{false};
    std::atomic<unsigned> opened{0}, pixels{0};
  } state{hold_completion};

  const DirectoryCompileObservation observer{
    &state,
    [](void* context, CompileTaskKind kind, std::uint32_t image, bool complete) {
      auto& observed = *static_cast<State*>(context);
      if (kind == CompileTaskKind::Archive && complete)
        ++observed.opened;
      if (kind == CompileTaskKind::Pixels && complete)
        ++observed.pixels;
      if (kind == CompileTaskKind::Archive && !image && !complete)
        observed.input.ArriveAndWait();
      if (kind == CompileTaskKind::Output && !image && complete == observed.completion)
        observed.output.hold();
      if (kind == CompileTaskKind::Pixels && image == 1 && !complete)
        observed.output.await_and_observe_peer();
    },
    [](void* context, std::string_view, const CompileExecutionSnapshot& snapshot) {
      auto& observed = *static_cast<State*>(context);
      if (snapshot.active + snapshot.external > 4)
        observed.invalid_budget.store(true);
      if (snapshot.services &&
          snapshot.running[static_cast<std::size_t>(CompileWorkClass::Extraction)])
        release_test_promise(observed.extraction);
    }};
  config.observation = &observer;
  const auto plan = DatasetCompiler::prepare(config, {"train"});
  DirectoryCompileRun run(plan, [&] {
    state.input.Release();
    state.output.unblock();
  });
  REQUIRE(state.input.WaitEntered(30s));
  await_test_promise(state.extraction, "Directory Extraction service grant", 30s);
  state.input.Release();
  state.output.require_overlap("Directory peer pixel through occupied Output");
  CHECK_FALSE(state.invalid_budget.load());
  run.finish_held(state.output, cancel, "Directory file service cancellation drain",
                  "Directory file service completion");
  if (!cancel) {
    CHECK(state.opened == static_cast<unsigned>(fixture.num_images));
    CHECK(state.pixels == static_cast<unsigned>(fixture.num_images));
  }
  CHECK_FALSE(state.invalid_budget.load());
  CHECK(test::read_binary_file(compiled_bin_path(fixture)) == baseline);
}

TEST_CASE("mask continuations bound long slabs and preserve rollback and complete capacity counts",
          "[backend][data][compiler][mask]") {
  using namespace dataset;
  using namespace resize;
  const std::array source{RLEPair{0, 4096}};
  const auto geometry = compute_image_resize_geometry(2, 2048, 5, 4096, ImageResizeMode::Letterbox);
  const std::vector<RLEPair> prefix{{17, 2}};
  MaskResizeScratch scratch;
  std::vector<RLEPair> expected = prefix;
  RowMajorMaskBounds expected_source;
  const auto expected_target = append_resized_row_major_mask(source, {2, 2048}, {5, 4096}, geometry,
                                                             &scratch, expected, &expected_source);
  REQUIRE(expected.size() == 4097);
  const auto same_runs = [](const auto& left, const auto& right) {
    return std::ranges::equal(left, right, [](const auto& a, const auto& b) {
      return a.start == b.start && a.length == b.length;
    });
  };
  const auto same_bounds = [](const auto& left, const auto& right) {
    return left.has_foreground == right.has_foreground && left.min_x == right.min_x &&
           left.min_y == right.min_y && left.max_x == right.max_x && left.max_y == right.max_y;
  };
  std::vector<RLEPair> output = prefix;
  {
    RowMajorMaskProjection projection(source, {2, 2048}, {5, 4096}, geometry, &scratch, output);
    bool complete = false;
    while (!complete) {
      const auto before = output.size();
      complete = projection.step(1);
      CHECK(output.size() - before <= 1);
    }
    CHECK(same_runs(output, expected));
    CHECK(same_bounds(projection.source_bounds(), expected_source));
    CHECK(same_bounds(projection.target_bounds(), expected_target));
  }
  output = prefix;
  {
    RowMajorMaskProjection abandoned(source, {2, 2048}, {5, 4096}, geometry, &scratch, output);
    CHECK_FALSE(abandoned.step(32));
    REQUIRE(output.size() > prefix.size());
  }
  CHECK(same_runs(output, prefix));
  {
    RowMajorMaskProjection bounded(source, {2, 2048}, {5, 4096}, geometry, &scratch, output, 17);
    try {
      while (!bounded.step(7))
        CHECK(output.size() <= 17);
      FAIL("bounded projection must report its complete extent");
    } catch (const MaskRunCapacityError& error) {
      CHECK(error.required_runs() == expected.size());
      CHECK(same_bounds(bounded.source_bounds(), expected_source));
    }
  }
  CHECK(same_runs(output, prefix));
  RowMajorMaskBounds sentinel{9, 8, 7, 6, true};
  try {
    (void)append_resized_row_major_mask(source, {2, 2048}, {5, 4096}, geometry, &scratch, output,
                                        &sentinel, 17);
    FAIL("one-shot projection must report the same complete extent");
  } catch (const MaskRunCapacityError& error) {
    CHECK(error.required_runs() == expected.size());
  }
  CHECK(same_runs(output, prefix));
  CHECK(sentinel.min_x == 9);
  CHECK(sentinel.max_y == 6);
  const std::array invalid{RLEPair{0, 2048}, RLEPair{4096, 1}};
  {
    RowMajorMaskProjection failed(invalid, {2, 2048}, {5, 4096}, geometry, &scratch, output);
    CHECK_THROWS([&] {
      while (!failed.step(13)) {
      }
    }());
  }
  CHECK(same_runs(output, prefix));
}

TEST_CASE("Directory yields inside one long mask projection for peer pixels and cancellation",
          "[backend][data][compiler][mask][concurrency]") {
  using namespace detail;
  using namespace dataset;
  const bool cancel = GENERATE(false, true);
  const ScopedTempDir root("directory-mask-projection-yield");
  const auto fixture = create_train_input(root.path(), 32, 4096, 2);
  overwrite_annotation(
      fs::path(dataset_dir(fixture)) / "train/000001.jsonl",
      R"({"class":"person","id":0,"mask_rle_encoding":"row_major_start_length","mask_rle":"0:131072"})");
  auto config = directory_worker_config(
      fixture, 3,
      "requires three admitted CPUs for a held projection continuation and peer pixels");
  config.target_width = 64;
  config.target_height = 4096;
  config.resize_mode = ImageResizeMode::Letterbox;
  const auto baseline = compile_baseline(fixture, config);

  struct State {
    HeldDirectoryTask projection{"unfinished Directory mask projection"};
    std::atomic<unsigned> quanta{0};
    std::atomic<bool> published{false};
    benchmark_internal::BenchmarkTraceSink trace =
        mmltk::backend::data::testsupport::benchmark_trace();
  } state;

  DirectoryCompileObservation observer{
    &state,
    [](void* context, CompileTaskKind kind, std::uint32_t image, bool complete) {
      auto& observed = *static_cast<State*>(context);
      if (observed.trace)
        observed.trace("directory.task",
                       {{"kind", static_cast<unsigned>(kind)},
                        {"image", image},
                        {"complete", complete},
                        {"thread", std::hash<std::thread::id>{}(std::this_thread::get_id())}});
      // One short RLE token expands to 4096 padded target rows. The first Labels
      // return must be a projection yield, before a packed record can be published.
      if (kind == CompileTaskKind::Labels && !image && complete && ++observed.quanta == 1)
        observed.projection.hold();
      if (kind == CompileTaskKind::CacheWrite && !image && !complete)
        observed.published.store(true);
      if (kind == CompileTaskKind::Pixels && image == 1 && !complete)
        observed.projection.await_and_observe_peer();
    },
    [](void* context, std::string_view event, const CompileExecutionSnapshot& snapshot) {
      auto& observed = *static_cast<State*>(context);
      if (observed.trace)
        observed.trace(event, {{"active", snapshot.active},
                               {"external", snapshot.external},
                               {"running", snapshot.running},
                               {"live", snapshot.live},
                               {"ready", snapshot.ready},
                               {"parked", snapshot.parked},
                               {"leased", snapshot.leased},
                               {"exceptional", snapshot.exceptional},
                               {"baseline", snapshot.baseline}});
    }};
  if (!state.trace)
    observer.execution = nullptr;
  config.observation = &observer;
  const auto plan = DatasetCompiler::prepare(config, {"train"});
  DirectoryCompileRun run(plan, [&] { state.projection.unblock(); });
  state.projection.require_overlap("peer pixels during unfinished mask projection");
  CHECK_FALSE(state.published.load());
  run.finish_held(state.projection, cancel, "cancelled mask continuation drain",
                  "resumed mask projection");
  if (!cancel)
    CHECK(state.quanta.load() > 1);
  CHECK(test::read_binary_file(compiled_bin_path(fixture)) == baseline);
  // CLEANUP-IGNORE: Distinct mask projection and cancellation scenarios independently open their output and guard the label before different payload checks.
  const auto result = CompiledDataset::open(compiled_bin_path(fixture));
  REQUIRE(result.image_labels(0).size() == 1);
  const auto& label = result.image_labels(0).front();
  CHECK(label.original_area == 131072);
  CHECK(label.bbox_x1 == 16.0F);
  CHECK(label.bbox_x2 == 48.0F);
  CHECK(label.bbox_y1 == 0.0F);
  CHECK(label.bbox_y2 == 4096.0F);
  CHECK(label.mask_rle_offset == 0);
  CHECK(label.source_ordinal == 1);
  CHECK(label.annotation_id == 0);
  CHECK(label.has_annotation_id());
  const std::array source{RLEPair{0, 131072}};
  const auto geometry =
      resize::compute_image_resize_geometry(32, 4096, 64, 4096, ImageResizeMode::Letterbox);
  MaskResizeScratch scratch;
  std::vector<RLEPair> expected;
  RowMajorMaskBounds bounds;
  (void)append_resized_row_major_mask(source, {32, 4096}, {64, 4096}, geometry, &scratch, expected,
                                      &bounds);
  CHECK(bounds.min_x == 0);
  CHECK(bounds.max_x == 32);
  CHECK(bounds.min_y == 0);
  CHECK(bounds.max_y == 4096);
  CHECK(std::ranges::equal(
      result.instance_rle(0, label), expected,
      [](const auto& a, const auto& b) { return a.start == b.start && a.length == b.length; }));
}

TEST_CASE("progress tracing requires its own selected demand",
          "[backend][data][benchmark][progress][trace]") {
  using namespace benchmark_internal;
  std::size_t delivered = 0;
  const BenchmarkTraceSink unrelated{CompileTraceSelection({"compile.execution.retired"}),
                                     [&](std::string_view, const nlohmann::json&) { ++delivered; }};
  {
    ProgressReporter quiet({}, unrelated);
    CHECK_FALSE(quiet.pixel_observer_enabled());
    CHECK_FALSE(quiet.transfer_observer_enabled());
    CHECK_FALSE(quiet.normalization_observer_enabled());
    quiet.pixels(0, 10, true);
    quiet.pixel_completed();
    quiet.flush();
  }
  CHECK(delivered == 0);
  for (bool counters : {false, true}) {
    const auto event =
        counters ? "benchmark.progress.delivery" : "benchmark.pixel_compile.throughput";
    std::vector<std::pair<std::string, nlohmann::json>> records;
    const BenchmarkTraceSink selected{CompileTraceSelection({event}),
                                      [&](std::string_view name, const nlohmann::json& fields) {
                                        records.emplace_back(name, fields);
                                      }};
    {
      ProgressReporter observed({}, selected);
      CHECK(observed.pixel_observer_enabled());
      observed.pixels(0, 1, true);
      if (counters)
        observed.flush();
      observed.pixel_completed();
      observed.flush();
    }
    REQUIRE(records.size() == 2);
    for (std::size_t i = 0; i < records.size(); ++i) {
      const auto& [name, fields] = records[i];
      CHECK(name == event);
      REQUIRE(fields.is_object());
      if (counters) {
        const nlohmann::json expected{{"produced", i + 1}, {"materialized", i + 1},
                                      {"coalesced", 0},    {"delivered", i + 1},
                                      {"pending", 0},      {"high_water", 1}};
        CHECK(fields == expected);
      } else {
        CHECK(fields.at("completed_images") == i);
      }
    }
  }
}

TEST_CASE("Directory forwards retired-only execution demand without live observation",
          "[backend][data][progress][trace]") {
  ScopedTempDir root("directory-selected-execution");
  const auto fixture = create_train_input(root.path(), 33, 33, 2);
  auto config = compiler_config(fixture);
  config.num_workers = 1;

  struct Observation {
    std::size_t deliveries = 0;
    detail::CompileExecutionSnapshot retired;
  } result;

  DirectoryCompileObservation observation;
  observation.context = &result;
  observation.execution_demand = {.aggregates = true, .retired = true};
  observation.execution =
      +[](void* context, std::string_view event, const detail::CompileExecutionSnapshot& snapshot) {
        auto& received = *static_cast<Observation*>(context);
        CHECK(event == "compile.execution.retired");
        received.retired = snapshot;
        ++received.deliveries;
      };
  config.observation = &observation;
  DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
  CHECK(result.deliveries == 1);
  CHECK(result.retired.costs.snapshots_built == 1);
  CHECK(result.retired.completed > 0);
  CHECK(result.retired.completed == result.retired.admitted);
  CHECK(result.retired.costs.workers_created == result.retired.costs.workers_retired);
}
