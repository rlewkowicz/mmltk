#include "common/io/poll.h"
#include "backend/data/benchmark/acquisition/detail/benchmark_cache.h"
#include "backend/data/compile_trace_selection.h"
#include "backend/data/benchmark/pipeline/detail/benchmark_trace.h"
#include "pch_linux.h"
#include "pch_std.h"
#include <catch2/catch_test_macros.hpp>
#include "test_support/async/async_test_assertions.hpp"
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <latch>
#include "pch_json.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "backend/data/benchmark/benchmark_dataset_compiler.h"
#include "backend/data/benchmark/acquisition/detail/benchmark_download.h"
#include "backend/data/benchmark/pipeline/detail/benchmark_progress.h"
#include "backend/data/benchmark/pipeline/detail/benchmark_compiler.h"
#include "backend/data/tests/benchmark/benchmark_fixture.h"
#include "backend/data/tests/benchmark/benchmark_http_fixture.h"
#include "common/io/file_digest.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "controller/services/artifact_store.h"
#include "controller/services/training/train_process_client.h"
#include "common/types/utf8.h"
#include "frameworks/serialization/reflected_json.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "controller/services/vast/vast_client.h"
#include "controller/services/vast/vast_provider_owner.h"
#include "controller/subsystems/train/training_system.h"
#include "backend/data/tests/test_fixture.h"

namespace mmltk::controller::subsystems::system {
namespace {
namespace test = mmltk::testsupport;
constexpr char tags[] = "[gui][services]";
using std::chrono_literals::operator""s;
using std::chrono_literals::operator""ms;
namespace data = mmltk::backend::data;
namespace domain = mmltk::controller::contracts;
namespace rfdetr = mmltk::backend::models::rfdetr;
using namespace mmltk::controller::contracts;
using namespace mmltk::controller::services;
static_assert(std::is_copy_constructible_v<VastProviderClient>);
static_assert(!std::is_constructible_v<VastProviderClient, std::uint16_t, std::uint64_t>);
static_assert(!std::is_default_constructible_v<VastClient>);
static_assert(std::is_constructible_v<VastClient, VastProviderClient>);
static_assert(!std::is_constructible_v<VastClient, VastBridgeConfig>);

class VastTestOperations final : public VastOperations {
public:
  std::vector<VastOfferSummary> query(const VastQueryConfig&, const std::vector<ProviderGpuFamily>&,
                                      const VastBridgeInvocation&) const override {
    ++queries;
    if (query_observer != nullptr)
      ++*query_observer;
    return offers;
  }

  VastCreateInstanceResult create(const VastBridgeConfig&, int, std::string_view,
                                  const VastLaunchTemplateOptions& options,
                                  const VastBridgeInvocation&) const override {
    ++creates;
    created_label = options.label;
    if (throw_create)
      throw std::runtime_error("create effect failed");
    return create_result;
  }

  void start(const VastBridgeConfig&, int, const VastBridgeInvocation&) const override {
    ++starts;
    if (throw_start)
      throw std::runtime_error("start effect failed");
  }

  void stop(const VastBridgeConfig&, int, const VastBridgeInvocation&) const override {
    ++stops;
    if (throw_stop)
      throw std::runtime_error("stop effect failed");
  }

  VastInstanceInfo show(const VastBridgeConfig&, int id,
                        const VastBridgeInvocation&) const override {
    ++shows;
    auto value = record;
    value.instance_id = returned_instance_id == 0 ? id : returned_instance_id;
    return value;
  }

  std::vector<VastInstanceInfo> inventory(const VastBridgeConfig&,
                                          const VastBridgeInvocation&) const override {
    ++inventories;
    return records;
  }

  std::string logs(const VastBridgeConfig&, int, std::optional<std::size_t>,
                   const VastBridgeInvocation&) const override {
    ++log_reads;
    return output;
  }

  mutable std::size_t queries = 0U, creates = 0U, starts = 0U, stops = 0U, shows = 0U,
                      inventories = 0U, log_reads = 0U;
  mutable std::string created_label;
  std::size_t* query_observer = nullptr;
  std::vector<VastOfferSummary> offers;
  std::vector<VastInstanceInfo> records;
  VastInstanceInfo record;
  std::string output;
  int returned_instance_id = 0;
  VastCreateInstanceResult create_result;
  bool throw_create = false, throw_start = false, throw_stop = false;
};

struct ArtifactCancellationFixture final {
  ArtifactCancellationFixture() : ArtifactCancellationFixture(ArtifactCancellationSource::Mint()) {}

  void cancel() noexcept { static_cast<void>(source.RequestCancel()); }

  ArtifactCancellationSource source;
  ArtifactCancellationToken token;

private:
  explicit ArtifactCancellationFixture(
      std::pair<ArtifactCancellationSource, ArtifactCancellationToken>&& pair) noexcept
      : source(std::move(pair.first)), token(std::move(pair.second)) {}
};

class ArtifactTestOperations final : public ArtifactWeightOperations {
public:
  std::optional<ArtifactWeightAsset> find(std::string_view preset) const override {
    ++finds;
    return preset == "fixture" ? std::optional<ArtifactWeightAsset>{{.filename = filename,
                                                                     .url = url,
                                                                     .digest = md5}}
                               : std::nullopt;
  }

  std::optional<ArtifactWeightAsset> find(const rfdetr::BackboneKind encoder) const override {
    encoder_finds.push_back(encoder);
    if (detector_for_encoder)
      return find("fixture");
    return ArtifactWeightAsset{
      .filename = "model.safetensors",
      .url = encoder_url,
      .digest_kind = encoder_digest_kind,
      .digest = sha256,
      .file_bytes = encoder_bytes,
      .cache_identity =
          std::string(mmltk::frameworks::reflection::enum_name(encoder)) + "-" + encoder_identity,
      .encoder = encoder};
  }

  void download(std::string_view selected_url, const std::filesystem::path& output,
                const ArtifactCancellationToken& cancellation,
                ArtifactWeightProgressObserver progress) const override {
    ++downloads;
    downloaded_urls.emplace_back(selected_url);
    progress({.stage = domain::ModelProgressStage::Downloading,
              .activity = "fixture download",
              .completed = payload.size(),
              .total = payload.size(),
              .total_known = true});
    if (cancel_on_download && cancellation_trigger != nullptr) {
      if (&cancellation_trigger->token != &cancellation) {
        throw std::runtime_error("artifact fixture cancellation identity mismatch");
      }
      cancellation_trigger->cancel();
      return;
    }
    std::ofstream stream(output, std::ios::binary);
    stream << payload;
  }

  mutable std::size_t finds = 0U;
  mutable std::size_t downloads = 0U;
  mutable std::vector<rfdetr::BackboneKind> encoder_finds;
  mutable std::vector<std::string> downloaded_urls;
  bool cancel_on_download = false;
  ArtifactCancellationFixture* cancellation_trigger = nullptr;
  std::string filename = "fixture.bin";
  std::string url = "https://fixture.invalid/weight";
  std::string payload = "abc";
  std::string md5 = "900150983cd24fb0d6963f7d28e17f72";
  std::string encoder_url = "https://fixture.invalid/encoder";
  std::string encoder_identity = "source-revision";
  std::string sha256 = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  std::uint64_t encoder_bytes = 3U;
  ArtifactWeightDigest encoder_digest_kind = ArtifactWeightDigest::Sha256;
  bool detector_for_encoder = false;
};

[[nodiscard]] TrainProcessRunResult finish_train_client(TrainProcessClient& client) {
  auto [source, token] = TrainProcessStopSource::Mint();
  return client.Run(std::move(token));
}

[[nodiscard]] rfdetr::TrainRequest train_request(const std::filesystem::path& output) {
  rfdetr::TrainRequest request;
  request.train_compiled_path = output / "train.bin";
  request.val_compiled_path = output / "val.bin";
  request.output_dir = output;
  request.weights_path = output / "weights.pt";
  request.resolution = 384U;
  request.device_id = 0;
  return request;
}

struct GatedTrainFixture {
  test::ScopedTempDir temp{"mmltk-train-service"};
  const std::filesystem::path output = temp / "output";

  GatedTrainFixture() {
    std::filesystem::create_directories(output);
    REQUIRE(::mkfifo((temp / "gate").c_str(), 0600) == 0);
  }

  void Release() {
    std::ofstream gate(temp / "gate");
    gate << "go\n";
  }
};

[[nodiscard]] std::filesystem::path script(test::ScopedTempDir& temp, std::string_view body) {
  const auto path = temp / "fixture.sh";
  test::write_text_file(path, std::string("#!/bin/sh\n") + std::string(body));
  if (::chmod(path.c_str(), 0700) != 0)
    throw std::runtime_error("cannot make train fixture executable");
  return path;
}

[[nodiscard]] bool ready(const int fd, const int timeout = 2'000) {
  pollfd descriptor{.fd = fd, .events = POLLIN, .revents = 0};
  return mmltk::common::io::poll_descriptors({&descriptor, 1U}, timeout) > 0;
}

auto await_train_exit(TrainProcessClient& client) {
  REQUIRE(ready(client.pid_fd()));
  auto terminal = client.consume_exit();
  REQUIRE(terminal.has_value());
  return terminal;
}

void require_invalid_train_progress(TrainProcessClient& client) {
  REQUIRE(ready(client.progress_fd()));
  CHECK_THROWS(client.consume_progress());
}

[[nodiscard]] TrainProcessRunResult run_train_failure_with_split_output(
    TrainProcessClient& client, std::size_t read_budget = 1U) {
  std::string discarded;
  while (client.stdout_fd() >= 0) {
    REQUIRE(ready(client.stdout_fd()));
    client.consume_output(discarded, read_budget, 0U);
  }
  auto [source, token] = TrainProcessStopSource::Mint();
  auto result = client.Run(std::move(token));
  REQUIRE(result.terminal.outcome == TrainProcessExitOutcome::Failed);
  CHECK(discarded.empty());
  return result;
}

[[nodiscard]] TrainProcessClient launch_train_ignoring_term(test::ScopedTempDir& temp) {
  const auto executable = script(temp, "trap '' TERM\nprintf ready\nexec sleep 30\n");
  auto client = TrainProcessClient::launch(train_request(temp / "output"), executable, {},
                                           {.escalation_delay = 10ms});
  REQUIRE(ready(client.stdout_fd()));
  std::string readiness;
  client.consume_output(readiness, 5U);
  REQUIRE(readiness == "ready");
  return client;
}

std::unique_ptr<VastTestOperations> single_vast_offer() {
  auto operations = std::make_unique<VastTestOperations>();
  operations->offers.resize(1U);
  operations->offers.front().offer_id = 7;
  operations->offers.front().num_gpus = 1;
  return operations;
}

[[nodiscard]] VastBridgeConfig valid_vast_config() {
  VastBridgeConfig config;
  config.api_key = "test-api-key";
  config.python_executable = "/usr/bin/python3";
  config.bridge_script_path = "/tmp/vast-bridge.py";
  config.http_timeout = 1ms;
  return config;
}

class VastClientFixture final {
public:
  VastClientFixture()
      : operations_storage_{std::make_unique<VastTestOperations>()},
        operations_{operations_storage_.get()},
        provider_{valid_vast_config(), std::move(operations_storage_)},
        client_{provider_.client()},
        cancellation_{VastCancellationSource::Mint()} {}

  [[nodiscard]] VastTestOperations& operations() const noexcept { return *operations_; }

  [[nodiscard]] VastClient& client() noexcept { return client_; }

  [[nodiscard]] VastCancellationSource& source() noexcept { return cancellation_.first; }

  [[nodiscard]] const VastCancellationToken& cancellation() const noexcept {
    return cancellation_.second;
  }

private:
  std::unique_ptr<VastTestOperations> operations_storage_;
  VastTestOperations* operations_;
  VastProviderOwner provider_;
  VastClient client_;
  decltype(VastCancellationSource::Mint()) cancellation_;
};

[[nodiscard]] domain::ProviderPreferences valid_provider_preferences() {
  domain::ProviderPreferences preferences;
  preferences.minimum_gpus = 1;
  preferences.result_limit = 1U;
  preferences.families.push_back(ProviderGpuFamily::A100);
  preferences.image = "image";
  return preferences;
}
}  // namespace

TEST_CASE("artifact service refuses invalid and cancelled work without shared lifecycle state",
          tags) {
  ArtifactStore store;
  ArtifactCancellationFixture cancellation;
  cancellation.cancel();
  const std::array<std::filesystem::path, domain::kArtifactSplitCapacity> paths{};
  // CLEANUP-IGNORE: Empty and oversized artifact inputs independently require incompatibility and useful errors before different bounded-detail checks.
  const domain::ArtifactInspection inspection =
      store.inspect(paths, "rf-detr-nano", 384U, cancellation.token);
  CHECK_FALSE(inspection.compatible);
  CHECK_FALSE(inspection.detail.empty());
  const ArtifactCompileResult invalid = store.compile({}, cancellation.token);
  CHECK_FALSE(invalid.cancelled);
  CHECK_FALSE(invalid.inspection.detail.empty());
}

TEST_CASE("artifact service derives bounded inspection contracts from reflected state", tags) {
  ArtifactStore store;
  ArtifactCancellationFixture cancellation;
  const std::array<std::filesystem::path, domain::kArtifactSplitCapacity> no_paths{};
  const domain::ArtifactInspection accepted =
      store.inspect(no_paths, "rf-detr-nano", 384U, cancellation.token);
  CHECK(accepted.detail == "compiled artifact inspection requires at least one path");
  CHECK(accepted.detail.size() <= domain::kArtifactErrorCapacity);
  std::array<std::filesystem::path, domain::kArtifactSplitCapacity> oversized{};
  oversized.front() = std::string(domain::kArtifactPathCapacity + 1U, 'p');
  // CLEANUP-IGNORE: Empty and oversized artifact inputs independently require incompatibility and useful errors before different bounded-detail checks.
  const domain::ArtifactInspection rejected =
      store.inspect(oversized, "rf-detr-nano", 384U, cancellation.token);
  CHECK_FALSE(rejected.compatible);
  CHECK_FALSE(rejected.detail.empty());
  CHECK(rejected.detail.size() <= domain::kArtifactErrorCapacity);
  ArtifactCompileRequest exact{
    .source = std::filesystem::path(std::string(domain::kArtifactPathCapacity, 's')),
    .output = std::filesystem::path(std::string(domain::kArtifactPathCapacity, 'o')),
    .preset = std::string(domain::kArtifactPresetCapacity, 'p'),
    .resolution = 1U};
  CHECK(exact.valid());
  exact.source = std::filesystem::path(std::string(domain::kArtifactPathCapacity + 1U, 's'));
  CHECK_FALSE(exact.valid());
  exact.source = "/source";
  exact.output = std::filesystem::path(std::string(domain::kArtifactPathCapacity + 1U, 'o'));
  CHECK_FALSE(exact.valid());
  exact.output = "/output";
  exact.preset.assign(domain::kArtifactPresetCapacity + 1U, 'p');
  CHECK_FALSE(exact.valid());
  ArtifactTestOperations operations;
  ArtifactStore bounded_store("/tmp/mmltk-artifact-input-contract", operations);
  CHECK_THROWS(
      bounded_store.canonical_weight_path(std::string(domain::kArtifactPresetCapacity + 1U, 'p')));
  CHECK(operations.finds == 0U);
}

TEST_CASE("artifact service preserves canonical RF-DETR validation", tags) {
  ArtifactStore store;
  CHECK_THROWS(store.canonical_weight_path("not-a-rf-detr-preset"));
}

TEST_CASE("artifact compile progress is borrowed for invalid and cancelled calls", tags) {
  ArtifactStore store;
  ArtifactCancellationFixture cancellation;
  std::size_t reports = 0U;
  const ArtifactProgressObserver observer{
    .context = &reports, .report = [](void* context, const domain::ArtifactProgress&) {
      ++*static_cast<std::size_t*>(context);
    }};
  CHECK_FALSE(store.compile({}, cancellation.token, observer).inspection.detail.empty());
  cancellation.cancel();
  ArtifactCompileRequest request{.source = "/unavailable",
                                 .output = "/unavailable-output",
                                 .preset = "fixture",
                                 .resolution = 384U};
  CHECK(store.compile(request, cancellation.token, observer).cancelled);
  CHECK(reports == 0U);
  const auto callback = [&](const auto&) {
    ++reports;
    throw std::runtime_error("observer failure");
  };
  const auto check = [&]<class Observer>() {
    Observer{}({});
    const auto borrowed = Observer::Borrow(callback);
    borrowed({});
  };
  check.template operator()<ArtifactProgressObserver>();
  check.template operator()<ArtifactWeightProgressObserver>();
  check.template operator()<TrainProcessProgressObserver>();
  CHECK(reports == 3U);
}

TEST_CASE("artifact benchmark compilation uses the environment cache and retires staging",
          "[gui][services][benchmark]") {
  namespace fs = std::filesystem;
  test::ScopedTempDir temporary{"artifact-benchmark-cache"};
  const test::ScopedEnvironmentVariable environment{"MMLTK_BENCHMARK_DATASET_CACHE_ROOT"};
  const test::ScopedWorkingDirectory working{temporary / "working"};
  const auto output = temporary / "compiled";
  auto cache = temporary / "source-cache";
  bool overlap = false;
  SECTION("cancellation before annotation acquisition preserves the environment cache") {
  }
  SECTION("overlap rejection preserves cache and published output") {
    cache = temporary.path();
    overlap = true;
  }
  SECTION("cache equals final output while staging is a sibling") {
    cache = output;
    overlap = true;
  }
  SECTION("cache lies below final output while staging is a sibling") {
    cache = output / "cache";
    overlap = true;
  }
  SECTION("relative cache alias equals final output") {
    cache = "../compiled";
    overlap = true;
  }
  SECTION("symlink cache alias equals final output") {
    fs::create_directories(output);
    fs::create_directory_symlink(output, cache);
    overlap = true;
  }
  SECTION("symlink final output lies below cache while staging is a sibling") {
    fs::create_directories(cache / "published");
    fs::create_directory_symlink(cache / "published", output);
    overlap = true;
  }
  REQUIRE(::setenv("MMLTK_BENCHMARK_DATASET_CACHE_ROOT", cache.c_str(), 1) == 0);
  const auto retained = cache / "downloads/coco/retained.fixture";
  test::write_text_file(retained, "existing cached fixture");
  test::write_text_file(output / "train.bin", "existing published fixture");
  struct stat before{};
  REQUIRE(::stat(retained.c_str(), &before) == 0);
  struct stat published_before{};
  REQUIRE(::stat((output / "train.bin").c_str(), &published_before) == 0);
  ArtifactCancellationFixture cancellation;

  struct Observations final {
    mutable std::string paths;
    mutable std::size_t path_reports = 0U;
  };

  Observations observations;
  const ArtifactDiagnosticObserver diagnostics{
    .benchmark = {
      .context = &observations,
      .report =
          [](const void* context, const std::string_view event,
             const std::string_view fields) noexcept {
            if (event == "benchmark.compile.paths") {
              const auto& observed = *static_cast<const Observations*>(context);
              observed.paths = fields;
              ++observed.path_reports;
            }
          },
    }};
  // Cancellation begins inside the real backend, after ArtifactStore's entry
  // check. Even a cache-selection regression cannot reach a public endpoint.
  const ArtifactProgressObserver progress{
    .context = &cancellation,
    .report =
        [](void* context, const domain::ArtifactProgress&) {
          static_cast<ArtifactCancellationFixture*>(context)->cancel();
        },
  };
  ArtifactStore store;
  const ArtifactCompileRequest request{.kind = ArtifactCompileKind::Benchmark,
                                       .source = {},
                                       .output = output,
                                       .preset = "rf-detr-nano",
                                       .resolution = 1U,
                                       .overwrite = true};
  const auto result = store.compile(request, cancellation.token, progress, diagnostics);
  CHECK(result.cancelled);
  CHECK(result.output.empty());
  CHECK(result.inspection.detail == (overlap
                                         ? "benchmark output and cache directories must not overlap"
                                         : "benchmark dataset compilation cancelled"));
  REQUIRE(observations.path_reports == 1U);
  const auto paths = nlohmann::json::parse(observations.paths);
  CHECK(paths.at("cache_root") == fs::weakly_canonical(cache).native());
  const fs::path staging{paths.at("output_root").get<std::string>()};
  CHECK(staging.parent_path() == fs::weakly_canonical(output.parent_path()));
  CHECK(staging.filename().string().starts_with("compiled.tmp."));
  CHECK_FALSE(fs::exists(staging));
  for (const auto& entry : fs::directory_iterator(output.parent_path())) {
    CHECK_FALSE(entry.path().filename().string().starts_with("compiled.tmp."));
  }
  const auto check_retained_file = [](const fs::path& path, const struct stat& initial) {
    struct stat current{};
    REQUIRE(::stat(path.c_str(), &current) == 0);
    CHECK(current.st_ino == initial.st_ino);
    CHECK(current.st_mtim.tv_sec == initial.st_mtim.tv_sec);
    CHECK(current.st_mtim.tv_nsec == initial.st_mtim.tv_nsec);
    return current;
  };
  const auto after = check_retained_file(retained, before);
  CHECK(after.st_size == before.st_size);
  std::ifstream cached{retained};
  CHECK(std::string(std::istreambuf_iterator<char>{cached}, {}) == "existing cached fixture");
  static_cast<void>(check_retained_file(output / "train.bin", published_before));
  std::ifstream published{output / "train.bin"};
  CHECK(std::string(std::istreambuf_iterator<char>{published}, {}) == "existing published fixture");
}

TEST_CASE("artifact compile adapters preserve canonical ordinary and benchmark estimates", tags) {
  const data::CompileProgress ordinary{
    .done = 30U,
    .total = 90U,
    .elapsed_seconds = 6U,
    .remaining_seconds = 12U,
    .throughput_per_second = 5U,
    .phase = data::DatasetCompilePhase::Pixels,
    .dropped_instances = 7U,
  };
  const domain::ArtifactProgress projected_ordinary = project_artifact_progress(ordinary);
  CHECK(projected_ordinary.phase == data::DatasetCompilePhase::Pixels);
  CHECK(projected_ordinary.activity == "pixels");
  CHECK(projected_ordinary.completed == 30U);
  CHECK(projected_ordinary.total == 90U);
  CHECK(projected_ordinary.elapsed_seconds == 6U);
  CHECK(projected_ordinary.remaining_seconds == 12U);
  CHECK(projected_ordinary.throughput_per_second == 5U);
  CHECK(projected_ordinary.dropped_instances == 7U);
  CHECK(projected_ordinary.tracks == ordinary.tracks);
  auto finalizing = ordinary;
  finalizing.phase = data::DatasetCompilePhase::Finalizing;
  finalizing.done = 128;
  finalizing.total = 512;
  const auto metadata = project_artifact_progress(finalizing);
  CHECK(metadata.completed == 128);
  CHECK(metadata.total == 512);
  CHECK(metadata.tracks == ordinary.tracks);
  CHECK(metadata.phase == data::DatasetCompilePhase::Finalizing);
  data::BenchmarkCompileProgress benchmark{
    .phase = data::DatasetCompilePhase::Pixels,
    .activity = "Downloading",
    .activity_elapsed_seconds = 7U,
    .completed = 1U,
    .total = 10U,
    .projected_output_bytes = 4096U,
    .dropped_instances = 11U,
    .quarantined_images = 13U,
    .sources = {},
  };
  benchmark.current_source = data::BenchmarkDatasetSource::kOpenImagesV7;
  benchmark.sources.push_back({
    .source = data::BenchmarkDatasetSource::kOpenImagesV7,
    .activity = "Fetching shard",
    .transfer = data::BenchmarkTransferProgress{.completed_bytes = 128U,
                                                .total_bytes = 1024U,
                                                .retained_bytes = 64U,
                                                .attempt = 2U,
                                                .resumed = true},
    .completed_bytes = 128U,
    .total_bytes = 1024U,
    .resumed = true,
  });
  const domain::ArtifactProgress projected_benchmark = project_artifact_progress(benchmark);
  CHECK(projected_benchmark.activity == "Open Images v7 · Fetching shard");
  CHECK_FALSE(projected_benchmark.activity.contains("128"));
  CHECK_FALSE(projected_benchmark.activity.contains("bytes"));
  CHECK_FALSE(projected_benchmark.activity.contains("attempt"));
  CHECK_FALSE(projected_benchmark.activity.contains("retained"));
  CHECK(projected_benchmark.elapsed_seconds == 7U);
  CHECK(projected_benchmark.remaining_seconds == 63U);
  CHECK(projected_benchmark.throughput_per_second == 0U);
  CHECK(projected_benchmark.projected_output_bytes == 4096U);
  CHECK(projected_benchmark.dropped_instances == 11U);
  CHECK(projected_benchmark.quarantined_images == 13U);
  CHECK(projected_benchmark.sources == benchmark.sources);
  CHECK(projected_benchmark.tracks == benchmark.tracks);
}

TEST_CASE("artifact service owns verified cache publication and cancellation cleanup", tags) {
  test::ScopedTempDir temporary("mmltk-artifact-service-contract");
  const auto root = temporary / "weights";
  ArtifactTestOperations operations;
  ArtifactStore store(root, operations);
  ArtifactCancellationFixture pre_cancelled;
  pre_cancelled.cancel();
  CHECK_THROWS(store.canonical_weight_path("fixture", pre_cancelled.token));
  CHECK(operations.finds == 0U);
  CHECK(operations.downloads == 0U);
  CHECK_FALSE(std::filesystem::exists(root / "fixture.bin"));
  ArtifactCancellationFixture first;
  std::vector<domain::ModelProgress> weight_progress;
  const ArtifactWeightProgressObserver observer{
    .context = &weight_progress,
    .report = [](void* context, const domain::ModelProgress& value) noexcept {
      static_cast<std::vector<domain::ModelProgress>*>(context)->push_back(value);
    }};
  CHECK(store.canonical_weight_path("fixture", first.token, observer) == root / "fixture.bin");
  CHECK(operations.finds == 1U);
  CHECK(operations.downloads == 1U);
  REQUIRE(weight_progress.size() >= 3U);
  CHECK(weight_progress.front().stage == domain::ModelProgressStage::InspectingCache);
  CHECK(std::ranges::any_of(weight_progress, [](const auto& value) {
    return value.stage == domain::ModelProgressStage::Downloading && value.total_known &&
           value.completed == value.total;
  }));
  CHECK(weight_progress.back().stage == domain::ModelProgressStage::Verifying);
  ArtifactCancellationFixture cached;
  weight_progress.clear();
  CHECK(store.canonical_weight_path("fixture", cached.token, observer) == root / "fixture.bin");
  CHECK(operations.downloads == 1U);
  REQUIRE(weight_progress.size() == 2U);
  CHECK(weight_progress.front().stage == domain::ModelProgressStage::InspectingCache);
  CHECK(weight_progress.back().stage == domain::ModelProgressStage::Verifying);
  std::ofstream(root / "fixture.bin", std::ios::binary | std::ios::trunc) << "bad";
  CHECK(store.canonical_weight_path("fixture", cached.token) == root / "fixture.bin");
  CHECK(operations.downloads == 2U);
  operations.md5 = "00000000000000000000000000000000";
  CHECK_THROWS(store.canonical_weight_path("fixture", cached.token));
  CHECK_FALSE(std::filesystem::exists(root / "fixture.bin"));
  operations.md5 = "900150983cd24fb0d6963f7d28e17f72";
  operations.cancel_on_download = true;
  std::filesystem::remove(root / "fixture.bin");
  ArtifactCancellationFixture cancelled;
  operations.cancellation_trigger = &cancelled;
  CHECK_THROWS(store.canonical_weight_path("fixture", cancelled.token));
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.path().filename().string().contains(".weights."));
  }
}

TEST_CASE(
    "independent canonical weight acquisitions preserve one winner across cancellation and repair",
    "[gui][services][model]") {
  const bool damaged = GENERATE(false, true);
  test::ScopedTempDir root("concurrent-canonical-weights");
  ArtifactTestOperations owner_operations, waiting_operations, cancelled_operations;
  ArtifactStore owner(root.path(), owner_operations), waiting(root.path(), waiting_operations),
      cancelled(root.path(), cancelled_operations);
  if (damaged)
    test::write_text_file(root / owner_operations.filename, "invalid");
  test::TestGate transfer("canonical download");
  auto receipt = transfer.receipt();
  ArtifactCancellationFixture owner_token, waiting_token, cancelled_token;
  const ArtifactWeightProgressObserver hold{
    .context = &receipt, .report = [](void* context, const domain::ModelProgress& value) noexcept {
      if (value.stage == domain::ModelProgressStage::Downloading)
        static_cast<test::TestGate::Receipt*>(context)->ArriveAndWait();
    }};
  const auto observe = [](std::promise<void>& entered) {
    return ArtifactWeightProgressObserver{
      .context = &entered,
      .report = [](void* context, const domain::ModelProgress& value) noexcept {
        if (value.stage == domain::ModelProgressStage::InspectingCache)
          test::release_test_promise(*static_cast<std::promise<void>*>(context));
      }};
  };
  std::promise<void> entered_waiting, entered_cancelled;
  std::future<common::io::FileSnapshot> winner, peer;
  std::future<std::filesystem::path> stopped;
  const auto release = release_on_exit(transfer);
  winner = test::launch_async([&] {
    return common::io::FileSnapshot::Read(
        owner.canonical_weight_path("fixture", owner_token.token, hold));
  });
  const test::AwaitedTestGate arrived(transfer, 2s);
  peer = test::launch_async([&] {
    return common::io::FileSnapshot::Read(
        waiting.canonical_weight_path("fixture", waiting_token.token, observe(entered_waiting)));
  });
  stopped = test::launch_async([&] {
    return cancelled.canonical_weight_path("fixture", cancelled_token.token,
                                           observe(entered_cancelled));
  });
  test::await_test_promise(entered_waiting, "independent weight reader");
  test::await_test_promise(entered_cancelled, "cancelled weight reader");
  cancelled_token.cancel();
  REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
  CHECK_THROWS(stopped.get());
  transfer.Release();
  const auto published = winner.get();
  CHECK(peer.get() == published);
  CHECK(common::io::FileSnapshot::Read(root / owner_operations.filename) == published);
  CHECK(owner_operations.downloads == 1U);
  CHECK(waiting_operations.downloads == 0U);
  CHECK(cancelled_operations.downloads == 0U);
}

TEST_CASE("artifact service refuses hostile weight metadata before transfer or cache mutation",
          tags) {
  test::ScopedTempDir temporary("mmltk-artifact-metadata-contract");
  const auto root = temporary / "weights";
  ArtifactTestOperations operations;
  ArtifactStore store(root, operations);
  const std::array<std::string, 8U> hostile_filenames{
    "",
    ".",
    "..",
    "../outside.bin",
    "/outside.bin",
    "nested/weight.bin",
    "nested\\weight.bin",
    std::string(domain::kArtifactPathCapacity + 1U, 'f'),
  };
  for (const std::string& filename : hostile_filenames) {
    operations.filename = filename;
    operations.url = "https://fixture.invalid/weight";
    operations.md5 = "900150983cd24fb0d6963f7d28e17f72";
    const std::size_t downloads_before = operations.downloads;
    CHECK_THROWS(store.canonical_weight_path("fixture"));
    CHECK(operations.downloads == downloads_before);
    CHECK_FALSE(std::filesystem::exists(root / "fixture.bin"));
    CHECK_FALSE(std::filesystem::exists(temporary / "outside.bin"));
  }
  operations.filename = "fixture.bin";
  operations.url = "http://fixture.invalid/weight";
  CHECK_THROWS(store.canonical_weight_path("fixture"));
  operations.url = "https://fixture.invalid/ weight";
  CHECK_THROWS(store.canonical_weight_path("fixture"));
  operations.url = "https://fixture.invalid/weight";
  operations.md5 = "not-a-md5";
  CHECK_THROWS(store.canonical_weight_path("fixture"));
  operations.md5 = "900150983cd24fb0d6963f7d28e17f72";
  operations.url.assign(domain::kArtifactPathCapacity + 1U, 'u');
  CHECK_THROWS(store.canonical_weight_path("fixture"));
  CHECK(operations.downloads == 0U);
  CHECK_FALSE(std::filesystem::exists(root));
}

TEST_CASE(
    "encoder acquisition shares verified files across presets without requesting detector assets",
    "[gui][services][encoder_pretraining]") {
  test::ScopedTempDir temporary("mmltk-encoder-cache");
  ArtifactTestOperations operations;
  ArtifactStore store(temporary.path(), operations);
  ArtifactCancellationFixture active;
  std::array<std::filesystem::path, 3U> paths{};
  for (const auto& preset : rfdetr::kPresetCatalog) {
    const auto path = store.canonical_encoder_weight_path(preset.backbone.kind, active.token);
    const auto kind = static_cast<std::size_t>(preset.backbone.kind);
    REQUIRE(kind < paths.size());
    if (paths[kind].empty())
      paths[kind] = path;
    CHECK(path == paths[kind]);
    CHECK(path.filename() == "model.safetensors");
    CHECK(path.parent_path().parent_path() == temporary / "encoders");
    CHECK(std::filesystem::file_size(path) == operations.encoder_bytes);
  }
  CHECK(operations.finds == 0U);
  CHECK(operations.downloads == 3U);
  CHECK(operations.encoder_finds.size() == rfdetr::kPresetCatalog.size());
  CHECK(std::ranges::all_of(operations.downloaded_urls,
                            [&](const auto& url) { return url == operations.encoder_url; }));
  CHECK(paths[0] != paths[1]);
  CHECK(paths[0] != paths[2]);
  const auto original = paths[0];
  operations.encoder_identity = "new-source-revision";
  CHECK(store.canonical_encoder_weight_path(rfdetr::BackboneKind::DinoV2Small, active.token) !=
        original);
  CHECK(std::filesystem::is_regular_file(original));
  CHECK(operations.downloads == 4U);
}

TEST_CASE("encoder acquisition rejects corrupt state and keeps cancelled work unpublished",
          "[gui][services][encoder_pretraining]") {
  test::ScopedTempDir temporary("mmltk-encoder-integrity");
  const auto root = temporary / "weights";
  ArtifactTestOperations operations;
  ArtifactStore store(root, operations);
  ArtifactCancellationFixture active;
  constexpr auto encoder = rfdetr::BackboneKind::DinoV2Small;
  ArtifactCancellationFixture pre_cancelled;
  pre_cancelled.cancel();
  CHECK_THROWS(store.canonical_encoder_weight_path(encoder, pre_cancelled.token));
  CHECK(operations.encoder_finds.empty());
  CHECK_FALSE(std::filesystem::exists(root));
  CHECK_THROWS(
      store.canonical_encoder_weight_path(static_cast<rfdetr::BackboneKind>(255U), active.token));
  CHECK(operations.encoder_finds.empty());
  const auto path = store.canonical_encoder_weight_path(encoder, active.token);
  REQUIRE(operations.downloads == 1U);
  std::ofstream(path, std::ios::binary | std::ios::trunc) << "corrupt";
  CHECK(store.canonical_encoder_weight_path(encoder, active.token) == path);
  REQUIRE(operations.downloads == 2U);
  SECTION("same-size corrupted download") {
    operations.payload = "bad";
  }
  SECTION("wrong declared byte count") {
    ++operations.encoder_bytes;
  }
  SECTION("wrong declared digest") {
    operations.sha256.assign(64U, '0');
  }
  SECTION("transfer cancellation") {
    operations.cancel_on_download = true;
    operations.cancellation_trigger = &active;
  }
  std::filesystem::remove(path);
  CHECK_THROWS(store.canonical_encoder_weight_path(encoder, active.token));
  CHECK_FALSE(std::filesystem::exists(path));
  CHECK(operations.finds == 0U);
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    CHECK_FALSE(entry.path().filename().string().contains(".weights."));
  }
}

TEST_CASE(
    "encoder repair can stop while another owner holds the damaged inode and retry after release",
    "[gui][services][encoder_pretraining]") {
  test::ScopedTempDir temporary("mmltk-encoder-repair");
  ArtifactTestOperations operations;
  ArtifactStore store(temporary.path(), operations);
  ArtifactCancellationFixture active;
  constexpr auto encoder = rfdetr::BackboneKind::DinoV2Small;
  const auto path = store.canonical_encoder_weight_path(encoder, active.token);
  REQUIRE(operations.downloads == 1U);
  test::write_text_file(path, "corrupt");
  {
    auto held = test::probe_file_lock(path);
    REQUIRE(held.available);
    const auto damaged = common::io::FileSnapshot::Read(held.descriptor.get());
    const test::FileOpenWatch opened(path);
    ArtifactCancellationFixture stop;
    auto pending = test::launch_async(
        [&] { return store.canonical_encoder_weight_path(encoder, stop.token); });
    const test::ScopedTestCleanup release([&] {
      stop.cancel();
      held.descriptor = {};
    });
    opened.Await(2000);
    // Opening the inode precedes verification. Require the repair to remain blocked with the probe held.
    REQUIRE(pending.wait_for(50ms) == std::future_status::timeout);
    stop.cancel();
    MMLTK_EXPECT_FUTURE_FAILURE(REQUIRE_THROWS_AS, pending, "cancel contended encoder repair", 2s,
                                ArtifactPreparationCancelled);
    CHECK(common::io::FileSnapshot::Read(path) == damaged);
    CHECK(test::read_text_file(path) == "corrupt");
    CHECK(operations.downloads == 1U);
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
      CHECK(entry.path() == path);
    }
  }
  CHECK(store.canonical_encoder_weight_path(encoder, active.token) == path);
  CHECK(test::read_text_file(path) == operations.payload);
  CHECK(operations.downloads == 2U);
  CHECK(operations.finds == 0U);
}

TEST_CASE(
    "encoder metadata admission rejects detector assets and malformed identities before transfer",
    "[gui][services][encoder_pretraining]") {
  test::ScopedTempDir temporary("mmltk-encoder-metadata");
  const auto root = temporary / "weights";
  ArtifactTestOperations operations;
  ArtifactStore store(root, operations);
  ArtifactCancellationFixture active;
  SECTION("detector selection") {
    operations.detector_for_encoder = true;
  }
  SECTION("MD5 for an encoder") {
    operations.encoder_digest_kind = ArtifactWeightDigest::Md5;
    operations.sha256 = operations.md5;
  }
  SECTION("invalid digest") {
    operations.sha256 = "not-sha256";
  }
  SECTION("missing size") {
    operations.encoder_bytes = 0U;
  }
  SECTION("unsafe source identity") {
    operations.encoder_identity = "../../escape";
  }
  CHECK_THROWS(
      store.canonical_encoder_weight_path(rfdetr::BackboneKind::DinoV2Small, active.token));
  CHECK(operations.downloads == 0U);
  CHECK_FALSE(std::filesystem::exists(root));
}

TEST_CASE("encoder verification cancellation preserves cache and removes staged downloads",
          "[gui][services][encoder_pretraining]") {
  test::ScopedTempDir temporary("mmltk-encoder-verification-cancel");
  ArtifactTestOperations operations;
  ArtifactStore store(temporary.path(), operations);
  ArtifactCancellationFixture active;
  std::filesystem::path cached;
  SECTION("cached source") {
    cached = store.canonical_encoder_weight_path(rfdetr::BackboneKind::DinoV2Small, active.token);
  }
  SECTION("new download") {
  }
  const ArtifactWeightProgressObserver observer{
    .context = &active,
    .report = [](void* context, const domain::ModelProgress& progress) noexcept {
      if (progress.stage == domain::ModelProgressStage::Verifying)
        static_cast<ArtifactCancellationFixture*>(context)->cancel();
    }};
  CHECK_THROWS(store.canonical_encoder_weight_path(rfdetr::BackboneKind::DinoV2Small, active.token,
                                                   observer));
  CHECK(operations.downloads == 1U);
  if (!cached.empty())
    CHECK(std::filesystem::is_regular_file(cached));
  for (const auto& entry : std::filesystem::recursive_directory_iterator(temporary.path())) {
    CHECK_FALSE(entry.path().filename().string().contains(".weights."));
    if (entry.is_regular_file())
      CHECK(entry.path() == cached);
  }
}

TEST_CASE("compute service domain values retain ordered terminal-safe progress", tags) {
  const domain::ComputeProgress initial{
    .sequence = 1U, .completed = 0U, .total = 8U, .status = "training"};
  const domain::ComputeProgress terminal{
    .sequence = 2U, .completed = 8U, .total = 8U, .status = "complete"};
  CHECK(initial.valid());
  CHECK(terminal.valid());
  CHECK_FALSE(
      domain::ComputeProgress{.sequence = 0U, .completed = 0U, .total = 0U, .status = {}}.valid());
  CHECK_FALSE(
      domain::ComputeProgress{.sequence = 1U, .completed = 9U, .total = 8U, .status = {}}.valid());
  CHECK(
      domain::ComputeProgress{.sequence = 1U, .completed = 1U, .total = 0U, .status = {}}.valid());
  CHECK_FALSE(
      domain::ComputeProgress{.sequence = 1U,
                              .completed = 0U,
                              .total = 1U,
                              .status = std::string(domain::kComputeStatusCapacity + 1U, 's')}
          .valid());
  CHECK(
      domain::bounded_compute_error(std::string(domain::kComputeErrorCapacity + 1U, 'e')).size() ==
      domain::kComputeErrorCapacity);
}

TEST_CASE("Vast client owns bounded public service limits", tags) {
  CHECK(domain::kProviderOfferCapacity == 32U);
  CHECK(VastOffers::capacity() == 32U);
  CHECK(domain::kProviderFamilyCapacity == 5U);
  CHECK(kVastInventoryCapacity == 64U);
  CHECK(kVastLogCapacity == 64U * 1024U);
  CHECK(kVastLogTailLineLimit == 10'000U);
}

TEST_CASE("Vast provider cancellation transfers one system source to one worker token", tags) {
  auto [source, token] = VastCancellationSource::Mint();
  CHECK_FALSE(token.cancelled());
  CHECK(source.RequestCancel());
  CHECK(token.cancelled());
  CHECK_FALSE(source.RequestCancel());
}

TEST_CASE("Vast provider client retains its immutable ordinary dependency", tags) {
  auto operations_storage = single_vast_offer();
  auto* const operations = operations_storage.get();
  std::size_t query_count = 0U;
  operations->query_observer = &query_count;
  VastProviderClient stale;
  {
    VastProviderOwner owner{valid_vast_config(), std::move(operations_storage)};
    stale = owner.client();
    REQUIRE(stale.valid());
    // CLEANUP-IGNORE: The same retained provider is queried before and after its issuer owner dies; both cancellation sources must remain in their own scope.
    auto [source, cancellation] = VastCancellationSource::Mint();
    static_cast<void>(source);
    CHECK(VastClient{stale}.query(valid_provider_preferences(), cancellation).size() == 1U);
  }
  CHECK(stale.valid());
  // CLEANUP-IGNORE: The same retained provider is queried before and after its issuer owner dies; both cancellation sources must remain in their own scope.
  auto [source, cancellation] = VastCancellationSource::Mint();
  static_cast<void>(source);
  CHECK(VastClient{stale}.query(valid_provider_preferences(), cancellation).size() == 1U);
  CHECK(query_count == 2U);
  auto successor_operations = std::make_unique<VastTestOperations>();
  VastProviderOwner successor{valid_vast_config(), std::move(successor_operations)};
  const auto live = successor.client();
  CHECK(live.valid());
  CHECK_FALSE(live == stale);
}

TEST_CASE("Vast provider owner validates configuration before dependency publication", tags) {
  VastProviderOwner absent;
  CHECK_FALSE(absent.client().valid());
  auto missing_key = valid_vast_config();
  missing_key.api_key.clear();
  CHECK_THROWS(VastProviderOwner(std::move(missing_key), std::make_unique<VastTestOperations>()));
  auto missing_path = valid_vast_config();
  missing_path.bridge_script_path.clear();
  CHECK_THROWS(VastProviderOwner(std::move(missing_path), std::make_unique<VastTestOperations>()));
  auto invalid_timeout = valid_vast_config();
  invalid_timeout.http_timeout = std::chrono::milliseconds::zero();
  CHECK_THROWS(
      VastProviderOwner(std::move(invalid_timeout), std::make_unique<VastTestOperations>()));
  CHECK_THROWS(VastProviderOwner(valid_vast_config(), std::unique_ptr<const VastOperations>{}));
}

TEST_CASE("duplicated Vast cancellation signal reaches a running invocation fd", tags) {
  class BlockingOperations final : public VastOperations {
  public:
    std::vector<VastOfferSummary> query(const VastQueryConfig&,
                                        const std::vector<ProviderGpuFamily>&,
                                        const VastBridgeInvocation& invocation) const override {
      started.count_down();
      pollfd event{.fd = invocation.cancellation_fd, .events = POLLIN, .revents = 0};
      const int ready = mmltk::common::io::poll_descriptors({&event, 1U});
      observed = ready > 0 && (event.revents & POLLIN) != 0;
      return {};
    }

    VastCreateInstanceResult create(const VastBridgeConfig&, int, std::string_view,
                                    const VastLaunchTemplateOptions&,
                                    const VastBridgeInvocation&) const override {
      return {};
    }

    void start(const VastBridgeConfig&, int, const VastBridgeInvocation&) const override {}

    void stop(const VastBridgeConfig&, int, const VastBridgeInvocation&) const override {}

    VastInstanceInfo show(const VastBridgeConfig&, int,
                          const VastBridgeInvocation&) const override {
      return {};
    }

    std::vector<VastInstanceInfo> inventory(const VastBridgeConfig&,
                                            const VastBridgeInvocation&) const override {
      return {};
    }

    std::string logs(const VastBridgeConfig&, int, std::optional<std::size_t>,
                     const VastBridgeInvocation&) const override {
      return {};
    }

    mutable std::latch started{1};
    mutable bool observed = false;
  };

  auto operations_storage = std::make_unique<BlockingOperations>();
  auto* const operations = operations_storage.get();
  VastProviderOwner provider{valid_vast_config(), std::move(operations_storage)};
  auto [source, token] = VastCancellationSource::Mint();
  auto signal = source.DuplicateSignal();
  VastClient client{provider.client()};
  const auto preferences = valid_provider_preferences();
  std::thread running{[&] { static_cast<void>(client.query(preferences, token)); }};
  operations->started.wait();
  REQUIRE(signal.RequestCancel());
  running.join();
  CHECK(operations->observed);
  CHECK(token.cancelled());
  CHECK_FALSE(signal.RequestCancel());
}

TEST_CASE("Vast client owns bounded conversion and reconciliation over injected operations", tags) {
  auto operations_storage = single_vast_offer();
  auto* const operations = operations_storage.get();
  operations->record.actual_status = "running";
  operations->output.assign(kVastLogCapacity + 8U, 'x');
  operations->create_result = {
    .success = true, .offer_id = 7, .instance_id = 9, .instance_api_key = {}};
  VastProviderOwner provider{valid_vast_config(), std::move(operations_storage)};
  auto [source, cancellation] = VastCancellationSource::Mint();
  VastClient client{provider.client()};
  const auto preferences = valid_provider_preferences();
  CHECK(client.query(preferences, cancellation).front().offer_id == 7);
  CHECK(operations->queries == 1U);
  VastEffectAttempt create_attempt;
  CHECK_NOTHROW(client.create(7, preferences, "launch-7", create_attempt, cancellation));
  CHECK(create_attempt.started());
  CHECK(operations->created_label == "launch-7");
  VastEffectAttempt start_attempt;
  client.mutate(domain::ProviderMutation::Start, 9, start_attempt, cancellation);
  VastEffectAttempt stop_attempt;
  client.mutate(domain::ProviderMutation::Stop, 9, stop_attempt, cancellation);
  CHECK(start_attempt.started());
  CHECK(stop_attempt.started());
  CHECK(operations->creates == 1U);
  CHECK(operations->starts == 1U);
  CHECK(operations->stops == 1U);
  const auto reconciliation = client.reconcile(
      {.mutation = domain::ProviderMutation::Start, .instance_id = 9, .launch_token = {}},
      cancellation);
  CHECK(reconciliation.disposition == domain::ProviderReconciliationDisposition::Applied);
  CHECK(client.instance(9, cancellation).instance_id == 9);
  CHECK(client.logs(9, 1U, cancellation).size() == kVastLogCapacity);
  CHECK(operations->shows == 2U);
  CHECK(operations->log_reads == 1U);
  operations->offers.resize(domain::kProviderOfferCapacity + 1U);
  CHECK_THROWS(client.query(preferences, cancellation));
  CHECK(source.RequestCancel());
  VastEffectAttempt cancelled_attempt;
  CHECK_THROWS_AS(
      client.mutate(domain::ProviderMutation::Start, 9, cancelled_attempt, cancellation),
      VastBridgeError);
  CHECK_FALSE(cancelled_attempt.started());
  CHECK(operations->starts == 1U);
}

TEST_CASE("Vast client rejects duplicate offer identities at the injected service boundary", tags) {
  auto operations_storage = std::make_unique<VastTestOperations>();
  auto* const operations = operations_storage.get();
  operations->offers.resize(2U);
  operations->offers[0].offer_id = 7;
  operations->offers[0].num_gpus = 1;
  operations->offers[1].offer_id = 8;
  operations->offers[1].num_gpus = 1;
  // CLEANUP-IGNORE: Provider and cancellation factories already own setup; distinct malformed provider records require separate owner lifetimes.
  VastProviderOwner provider{valid_vast_config(), std::move(operations_storage)};
  VastClient client{provider.client()};
  auto [source, cancellation] = VastCancellationSource::Mint();
  static_cast<void>(source);
  auto preferences = valid_provider_preferences();
  preferences.result_limit = 2U;
  const auto unique = client.query(preferences, cancellation);
  REQUIRE(unique.size() == 2U);
  CHECK(unique[0].offer_id == 7);
  CHECK(unique[1].offer_id == 8);
  operations->offers[1].offer_id = 7;
  bool duplicate_rejected = false;
  try {
    static_cast<void>(client.query(preferences, cancellation));
  } catch (const std::runtime_error& error) {
    duplicate_rejected = true;
    CHECK(std::string_view{error.what()} == "Vast provider returned duplicate offer identities");
  }
  CHECK(duplicate_rejected);
  CHECK(operations->queries == 2U);
}

TEST_CASE("Vast client rejects mismatched exact-instance provider records", tags) {
  auto operations_storage = std::make_unique<VastTestOperations>();
  auto* const operations = operations_storage.get();
  operations->record.actual_status = "running";
  operations->returned_instance_id = 18;
  // CLEANUP-IGNORE: Provider and cancellation factories already own setup; distinct malformed provider records require separate owner lifetimes.
  VastProviderOwner provider{valid_vast_config(), std::move(operations_storage)};
  VastClient client{provider.client()};
  auto [source, cancellation] = VastCancellationSource::Mint();
  static_cast<void>(source);
  CHECK_THROWS(client.instance(9, cancellation));
  CHECK_THROWS(client.reconcile(
      {.mutation = domain::ProviderMutation::Start, .instance_id = 9, .launch_token = {}},
      cancellation));
  CHECK(operations->shows == 2U);
}

TEST_CASE("Vast client validates before provider effects and classifies all reconciliation states",
          tags) {
  auto operations_storage = std::make_unique<VastTestOperations>();
  auto* const operations = operations_storage.get();
  VastProviderOwner provider{valid_vast_config(), std::move(operations_storage)};
  VastClient client{provider.client()};
  auto [source, cancellation] = VastCancellationSource::Mint();
  auto preferences = valid_provider_preferences();
  preferences.result_limit = 0U;
  CHECK_THROWS(client.query(preferences, cancellation));
  CHECK(operations->queries == 0U);
  preferences = valid_provider_preferences();
  preferences.families.clear();
  CHECK_THROWS(client.query(preferences, cancellation));
  CHECK(operations->queries == 0U);
  VastEffectAttempt invalid_instance_attempt;
  CHECK_THROWS(
      client.mutate(domain::ProviderMutation::Start, 0, invalid_instance_attempt, cancellation));
  CHECK_FALSE(invalid_instance_attempt.started());
  CHECK(operations->starts == 0U);
  const auto corrupt_mutation = static_cast<domain::ProviderMutation>(255U);
  CHECK_FALSE(mmltk::frameworks::reflection::enum_contains(corrupt_mutation));
  CHECK_FALSE(
      VastReconciliationRequest{.mutation = corrupt_mutation, .instance_id = 3, .launch_token = {}}
          .valid());
  VastEffectAttempt invalid_mutation_attempt;
  CHECK_THROWS(client.mutate(corrupt_mutation, 3, invalid_mutation_attempt, cancellation));
  CHECK_FALSE(invalid_mutation_attempt.started());
  CHECK(operations->starts == 0U);
  CHECK(operations->stops == 0U);
  CHECK_THROWS(client.reconcile(
      {.mutation = corrupt_mutation, .instance_id = 3, .launch_token = {}}, cancellation));
  CHECK(operations->shows == 0U);
  CHECK(operations->inventories == 0U);
  CHECK_THROWS(client.logs(1, 0U, cancellation));
  CHECK(operations->log_reads == 0U);
  operations->record.actual_status = "stopped";
  CHECK(client
            .reconcile(
                {.mutation = domain::ProviderMutation::Start, .instance_id = 3, .launch_token = {}},
                cancellation)
            .disposition == domain::ProviderReconciliationDisposition::NotApplied);
  operations->record.current_state = "running";
  for (const auto mutation : {domain::ProviderMutation::Start, domain::ProviderMutation::Stop}) {
    CHECK(
        client.reconcile({.mutation = mutation, .instance_id = 3, .launch_token = {}}, cancellation)
            .disposition == domain::ProviderReconciliationDisposition::Applied);
  }
  CHECK(operations->starts == 0U);
  CHECK(operations->stops == 0U);
  operations->record.current_state.clear();
  operations->record.actual_status = "pending";
  CHECK(client
            .reconcile(
                {.mutation = domain::ProviderMutation::Start, .instance_id = 3, .launch_token = {}},
                cancellation)
            .disposition == domain::ProviderReconciliationDisposition::Inconclusive);
  VastInstanceInfo created;
  created.instance_id = 17;
  created.label = "launch-17";
  operations->records = {created};
  const auto create_reconciliation = client.reconcile(
      {.mutation = domain::ProviderMutation::Create, .instance_id = 0, .launch_token = "launch-17"},
      cancellation);
  CHECK(create_reconciliation.disposition == domain::ProviderReconciliationDisposition::Applied);
  CHECK(create_reconciliation.instance->instance_id == 17);
  operations->records.clear();
  const auto missing = client.reconcile(
      {.mutation = domain::ProviderMutation::Create, .instance_id = 0, .launch_token = "missing"},
      cancellation);
  CHECK(missing.disposition == domain::ProviderReconciliationDisposition::NotApplied);
  CHECK_FALSE(missing.instance.has_value());
  VastInstanceInfo duplicate_a;
  duplicate_a.instance_id = 18;
  duplicate_a.label = "duplicate";
  VastInstanceInfo duplicate_b;
  duplicate_b.instance_id = 19;
  duplicate_b.label = "duplicate";
  operations->records = {duplicate_a, duplicate_b};
  const auto duplicate = client.reconcile(
      {.mutation = domain::ProviderMutation::Create, .instance_id = 0, .launch_token = "duplicate"},
      cancellation);
  CHECK(duplicate.disposition == domain::ProviderReconciliationDisposition::Inconclusive);
  CHECK_FALSE(duplicate.instance.has_value());
  operations->records = {duplicate_b, duplicate_a};
  const auto reordered_duplicate = client.reconcile(
      {.mutation = domain::ProviderMutation::Create, .instance_id = 0, .launch_token = "duplicate"},
      cancellation);
  CHECK(reordered_duplicate.disposition == domain::ProviderReconciliationDisposition::Inconclusive);
  CHECK_FALSE(reordered_duplicate.instance.has_value());
  operations->records.resize(kVastInventoryCapacity + 1U);
  CHECK_THROWS(client.instances(cancellation));
  CHECK(source.RequestCancel());
  VastEffectAttempt cancelled_create_attempt;
  CHECK_THROWS_AS(client.create(1, valid_provider_preferences(), "launch-1",
                                cancelled_create_attempt, cancellation),
                  VastBridgeError);
  CHECK_FALSE(cancelled_create_attempt.started());
  CHECK(operations->creates == 0U);
}

TEST_CASE("Vast effect attempt records the exact external mutation edge", tags) {
  VastClientFixture fixture;
  auto& operations = fixture.operations();
  auto& client = fixture.client();
  const auto& cancellation = fixture.cancellation();
  const auto preferences = valid_provider_preferences();
  operations.throw_create = true;
  VastEffectAttempt create_attempt;
  CHECK_THROWS(client.create(7, preferences, "launch-7", create_attempt, cancellation));
  CHECK(create_attempt.started());
  CHECK(operations.creates == 1U);
  operations.throw_start = true;
  VastEffectAttempt start_attempt;
  CHECK_THROWS(client.mutate(domain::ProviderMutation::Start, 9, start_attempt, cancellation));
  CHECK(start_attempt.started());
  CHECK(operations.starts == 1U);
}

TEST_CASE(
    "native provider recovery distinguishes cancellation before entry from a lost mutation reply",
    tags) {
  using Mutation = domain::ProviderMutation;
  using Effect = domain::ProviderReconciliationDisposition;
  auto storage = std::make_unique<VastTestOperations>();
  auto& operations = *storage;
  VastProviderOwner owner{valid_vast_config(), std::move(storage)};
  NativeTrainingRuntime runtime({.provider = owner.client(), .training_executable = {}});
  const auto preferences = valid_provider_preferences();
  std::stop_source cancelled;
  cancelled.request_stop();
  const auto before =
      runtime.Mutate(Mutation::Start, preferences, {}, 7, {}, cancelled.get_token());
  CHECK(before.disposition == Effect::NotApplied);
  CHECK(before.cancelled);
  CHECK(operations.starts == 0U);
  operations.throw_start = true;
  const auto lost = runtime.Mutate(Mutation::Start, preferences, {}, 7, {}, {});
  CHECK(lost.disposition == Effect::Inconclusive);
  CHECK(lost.detail == "start effect failed");
  const VastReconciliationRequest request{
    .mutation = Mutation::Start, .instance_id = 7, .launch_token = {}};
  const auto interrupted = runtime.Reconcile(request, cancelled.get_token());
  CHECK(interrupted.disposition == Effect::Inconclusive);
  CHECK(interrupted.cancelled);
  operations.record.actual_status = "stopped";
  const auto refused = runtime.Reconcile(request, {});
  CHECK(refused.disposition == Effect::NotApplied);
  CHECK(refused.instance_id == 0);
  operations.record.intended_status = "running";
  const auto applied = runtime.Reconcile(request, {});
  CHECK(applied.disposition == Effect::Applied);
  CHECK(applied.instance_id == 7);
  CHECK(operations.starts == 1U);
}

TEST_CASE("Vast admission rejects malformed input before provider effects", tags) {
  VastClientFixture fixture;
  auto& operations = fixture.operations();
  auto& client = fixture.client();
  const auto& cancellation = fixture.cancellation();
  auto preferences = valid_provider_preferences();
  preferences.families.clear();
  CHECK_THROWS(client.query(preferences, cancellation));
  preferences = valid_provider_preferences();
  preferences.families.push_back(ProviderGpuFamily::A100);
  CHECK_THROWS(client.query(preferences, cancellation));
  preferences = valid_provider_preferences();
  preferences.minimum_gpus = 0;
  CHECK_THROWS(client.query(preferences, cancellation));
  preferences = valid_provider_preferences();
  preferences.result_limit = domain::kProviderOfferCapacity + 1U;
  CHECK_THROWS(client.query(preferences, cancellation));
  preferences = valid_provider_preferences();
  preferences.template_text =
      R"({"args":["","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","","",""]})";
  VastEffectAttempt malformed_attempt;
  CHECK_THROWS(client.create(1, preferences, "token", malformed_attempt, cancellation));
  CHECK_FALSE(malformed_attempt.started());
  preferences = valid_provider_preferences();
  preferences.image.assign(domain::kProviderTextCapacity + 1U, 'i');
  VastEffectAttempt image_attempt;
  CHECK_THROWS(client.create(1, preferences, "token", image_attempt, cancellation));
  CHECK_FALSE(image_attempt.started());
  VastEffectAttempt token_attempt;
  CHECK_THROWS(client.create(1, valid_provider_preferences(),
                             std::string(kVastLaunchTokenCapacity + 1U, 't'), token_attempt,
                             cancellation));
  CHECK_FALSE(token_attempt.started());
  CHECK(operations.queries == 0U);
  CHECK(operations.creates == 0U);
}

// CLEANUP-IGNORE: These are aliases into the existing Vast fixture; mutation-edge and result-admission assertions remain independent.
TEST_CASE("Vast create accepts only complete provider result records", tags) {
  VastClientFixture fixture;
  auto& operations = fixture.operations();
  auto& client = fixture.client();
  const auto& cancellation = fixture.cancellation();
  const auto preferences = valid_provider_preferences();
  const auto create = [&] {
    VastEffectAttempt attempt;
    return client.create(17, preferences, "launch-17", attempt, cancellation);
  };
  operations.create_result = {
    .success = true, .offer_id = 17, .instance_id = 31, .instance_api_key = {}};
  const auto success_without_credential = create();
  CHECK(success_without_credential.success);
  CHECK(success_without_credential.instance_id == 31);
  CHECK(operations.creates == 1U);
  operations.create_result = {.success = true,
                              .offer_id = 17,
                              .instance_id = 32,
                              .instance_api_key = std::string(kVastApiKeyCapacity, 'k')};
  const auto success_with_credential = create();
  CHECK(success_with_credential.success);
  CHECK(success_with_credential.instance_api_key.size() == kVastApiKeyCapacity);
  CHECK(operations.creates == 2U);
  operations.create_result = {
    .success = false, .offer_id = 17, .instance_id = 0, .instance_api_key = {}};
  const auto failure = create();
  CHECK_FALSE(failure.success);
  CHECK(operations.creates == 3U);
  const std::array<VastCreateInstanceResult, 11U> malformed{{
    {.success = true, .offer_id = 0, .instance_id = 31, .instance_api_key = {}},
    {.success = true, .offer_id = 16, .instance_id = 31, .instance_api_key = {}},
    {.success = true, .offer_id = 17, .instance_id = 0, .instance_api_key = {}},
    {.success = true, .offer_id = 17, .instance_id = -1, .instance_api_key = {}},
    {.success = true,
     .offer_id = 17,
     .instance_id = 31,
     .instance_api_key = std::string(kVastApiKeyCapacity + 1U, 'k')},
    {.success = false, .offer_id = 0, .instance_id = 0, .instance_api_key = {}},
    {.success = false, .offer_id = 16, .instance_id = 0, .instance_api_key = {}},
    {.success = false, .offer_id = 17, .instance_id = 1, .instance_api_key = {}},
    {.success = false, .offer_id = 17, .instance_id = -1, .instance_api_key = {}},
    {.success = false, .offer_id = 17, .instance_id = 0, .instance_api_key = "unexpected-key"},
    {.success = false,
     .offer_id = 17,
     .instance_id = 0,
     .instance_api_key = std::string(kVastApiKeyCapacity + 1U, 'k')},
  }};
  for (const auto& result : malformed) {
    operations.create_result = result;
    const std::size_t effects_before = operations.creates;
    CHECK_THROWS(create());
    CHECK(operations.creates == effects_before + 1U);
  }
  CHECK(operations.creates == malformed.size() + 3U);
}

TEST_CASE("artifact compile reports synchronously through the caller-owned observer", tags) {
  const std::uint32_t resolution = GENERATE(16U, 312U);
  const std::string preset = resolution == 312U ? "rf-detr-seg-nano" : "rf-detr-nano";
  test::ScopedTempDir temporary("mmltk-artifact-progress");
  const mmltk::backend::data::testsupport::FixtureSpec fixture{
    .root_dir = temporary.path().string(),
    .split = "train",
    .width = 16,
    .height = 16,
    .num_images = 1};
  mmltk::backend::data::testsupport::create_synthetic_dataset(fixture);
  const auto categories_path =
      std::filesystem::path(data::testsupport::dataset_dir(fixture)) / "categories.json";
  nlohmann::json categories;
  {
    std::ifstream stream(categories_path);
    REQUIRE(stream);
    stream >> categories;
  }
  categories["classes"][0]["name"] = std::string(data::COMPILED_CLASS_NAME_CAPACITY, 'n');
  {
    std::ofstream stream(categories_path);
    REQUIRE(stream);
    stream << categories;
    REQUIRE(stream.good());
  }
  ArtifactStore store;
  ArtifactCancellationFixture cancellation;

  struct Reports {
    std::size_t count = 0U;
    bool accepting = true;
  } reports;

  const ArtifactProgressObserver observer{
    .context = &reports, .report = [](void* context, const domain::ArtifactProgress&) {
      auto& value = *static_cast<Reports*>(context);
      REQUIRE(value.accepting);
      ++value.count;
    }};
  const ArtifactCompileResult result =
      store.compile({.source = mmltk::backend::data::testsupport::dataset_dir(fixture),
                     .output = temporary / "compiled",
                     .preset = preset,
                     .resolution = resolution},
                    cancellation.token, observer);
  reports.accepting = false;
  CHECK(result.inspection.detail.empty());
  CHECK(std::filesystem::exists(result.output));
  CHECK(reports.count >= 1U);
  const auto compiled = result.output / "train.bin";
  data::FileHeader header{};
  {
    std::ifstream stream(compiled, std::ios::binary);
    REQUIRE(stream);
    stream.read(reinterpret_cast<char*>(&header), sizeof(header));
    REQUIRE(stream);
  }
  std::array<std::filesystem::path, domain::kArtifactSplitCapacity> paths{};
  paths.front() = compiled;
  const domain::ArtifactInspection accepted =
      store.inspect(paths, preset, resolution, cancellation.token);
  REQUIRE(accepted.compatible);
  REQUIRE(accepted.splits.size() == 1U);
  CHECK(accepted.splits.front().class_names.size() == header.num_classes);
  CHECK(accepted.splits.front().class_names.front().value.size() ==
        header.class_names.front().size() - 1U);
  CHECK(accepted.splits.front().width == resolution);
  CHECK(accepted.splits.front().height == resolution);
  CHECK(accepted.splits.front().channels == 3U);
  const auto incompatible = store.inspect(paths, preset, resolution + 16U, cancellation.token);
  CHECK_FALSE(incompatible.compatible);
  CHECK(incompatible.splits.empty());
  CHECK(
      incompatible.detail.contains(std::to_string(resolution) + "x" + std::to_string(resolution)));
  CHECK(incompatible.detail.contains(std::to_string(resolution + 16U) + "x" +
                                     std::to_string(resolution + 16U)));
  CHECK(incompatible.detail.contains("3 channels"));
  CHECK(incompatible.detail.contains(preset));
  CHECK(incompatible.detail.contains(compiled.string()));
  CHECK(incompatible.detail.size() <= domain::kArtifactErrorCapacity);
  {
    std::fstream stream(compiled, std::ios::binary | std::ios::in | std::ios::out);
    REQUIRE(stream);
    header.num_classes = data::MAX_CLASSES + 1U;
    stream.seekp(0);
    stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
    REQUIRE(stream);
  }
  const domain::ArtifactInspection oversized_catalog =
      store.inspect(paths, preset, resolution, cancellation.token);
  CHECK_FALSE(oversized_catalog.compatible);
  CHECK(oversized_catalog.splits.empty());
  CHECK_FALSE(oversized_catalog.detail.empty());
  CHECK(oversized_catalog.detail.size() <= domain::kArtifactErrorCapacity);
}

TEST_CASE("Train process client exposes setup failure and one terminal", tags) {
  test::ScopedTempDir temp("mmltk-train-service");
  auto client = TrainProcessClient::launch(train_request(temp / "output"), temp / "missing");
  const auto terminal = await_train_exit(client);
  CHECK(terminal->setup_failure);
  CHECK(terminal->exit_code != 0);
  CHECK(terminal->error.contains("local training"));
  CHECK_FALSE(client.consume_exit().has_value());
}

TEST_CASE("Train process run owns its stop token, forwards progress, and reaps success", tags) {
  test::ScopedTempDir temp("mmltk-train-run");
  const auto output = temp / "output";
  const auto executable =
      script(temp, "out=$(\"" MMLTK_TRAIN_REQUEST_FIXTURE
                   "\" \"$@\") || exit $?\n"
                   "MMLTK_TRAIN_FIXTURE_PROGRESS=normal \"" MMLTK_TRAIN_REQUEST_FIXTURE
                   "\" \"$@\" > /dev/null\n"
                   "printf complete\n");
  auto client = TrainProcessClient::launch(train_request(output), executable);
  auto [source, token] = TrainProcessStopSource::Mint();
  std::size_t progress_reports = 0U;
  const auto result = client.Run(
      std::move(token), {.context = &progress_reports,
                         .report = [](void* context, const TrainProcessProgress&) noexcept {
                           ++*static_cast<std::size_t*>(context);
                         }});
  CHECK(result.terminal.outcome == services::TrainProcessExitOutcome::Succeeded);
  CHECK_FALSE(result.terminal.setup_failure);
  CHECK(result.terminal.exit_code == 0);
  CHECK(result.terminal.signal_number == 0);
  CHECK(result.terminal.error.empty());
  CHECK_FALSE(client.active());
  CHECK(progress_reports >= 1U);
  CHECK(source.RequestCancel());
}

TEST_CASE(
    "Training process exit reconciles the selected attempt and independent deployment outcome",
    "[gui][services][train]") {
  using namespace mmltk::backend::models::rfdetr;
  enum class Exit {
    Normal,
    OldResult,
    Failure,
    Signal,
    Cancelled,
    DamagedMirror,
    DamagedMirrorSelection,
    ForeignFirstMirror,
    ForeignRecovery,
    ReplacedSelection,
    FailedChildWithForeignResult,
    WrongPrecision,
    Unrequested
  };
  const auto mode =
      GENERATE(Exit::Normal, Exit::OldResult, Exit::Failure, Exit::Signal, Exit::Cancelled,
               Exit::DamagedMirror, Exit::ForeignRecovery, Exit::ReplacedSelection,
               Exit::FailedChildWithForeignResult, Exit::WrongPrecision, Exit::Unrequested,
               Exit::DamagedMirrorSelection, Exit::ForeignFirstMirror);
  GatedTrainFixture fixture;
  std::string body =
      "out=$(MMLTK_TRAIN_FIXTURE_PROGRESS=selected-result \"" MMLTK_TRAIN_REQUEST_FIXTURE
      "\" \"$@\") || exit $?\n";
  body += "read ignored < \"$(dirname \"$out\")/gate\"\n";
  const bool child_failure = mode == Exit::Failure || mode == Exit::FailedChildWithForeignResult;
  if (child_failure)
    body += "exit 23\n";
  if (mode == Exit::Signal)
    body += "kill -USR1 $$\n";
  auto request = train_request(fixture.output);
  if (mode != Exit::Unrequested)
    request.deployment.emplace().precision = DeploymentPrecision::Float32;
  auto client = TrainProcessClient::launch(request, script(fixture.temp, body));
  REQUIRE(ready(client.progress_fd()));
  const bool manifest_only = mode == Exit::DamagedMirror || mode == Exit::ForeignRecovery ||
                             mode == Exit::ForeignFirstMirror;
  std::optional<TrainProcessProgress> first;
  if (!manifest_only) {
    first = client.consume_progress();
    REQUIRE(first);
    REQUIRE(first->sources.selected);
  }
  const auto result_path = fixture.output / "results.json";
  auto document = nlohmann::json::parse(test::read_text_file(result_path));
  std::vector<std::byte> scratch(kMaximumTrainRequestJsonBytes);
  if (manifest_only || mode == Exit::DamagedMirrorSelection) {
    TrainingRun manifest;
    manifest.run_id = document.at("record").at("run_id").get<std::string>();
    manifest.attempt_id = document.at("record").at("attempt_id").get<std::string>();
    manifest.configuration = request;
    manifest.sources = training_source_catalog(request);
    const auto json = mmltk::frameworks::serialization::reflected_json(
        manifest, scratch, {.max_bytes = scratch.size(), .max_items = 65536, .max_depth = 32});
    test::write_text_file(fixture.output / "run.json", json.dump());
  }
  TrainingDeployment deployment{.precision = DeploymentPrecision::Float32,
                                .onnx_path = "selected.onnx"};
  const auto publish = [&](const char* file) {
    document["sources"]["deployment"] = mmltk::frameworks::serialization::reflected_json(
        deployment, scratch, {.max_bytes = scratch.size(), .max_items = 65536, .max_depth = 32});
    test::write_text_file(fixture.output / file, document.dump());
  };
  const auto publish_selection = [&] {
    test::write_text_file(fixture.output / "selected.json",
                          document.at("sources").at("selected").dump());
  };
  publish_selection();
  if (mode == Exit::WrongPrecision)
    deployment.precision = DeploymentPrecision::Float16;
  publish("progress.json");
  if (mode == Exit::WrongPrecision || mode == Exit::Unrequested) {
    std::filesystem::remove(result_path);
    const auto wrong_request =
        Catch::Matchers::ContainsSubstring("deployment differs from the attempt configuration");
    CHECK_THROWS_WITH(client.consume_progress(), wrong_request);
    std::filesystem::remove(fixture.output / "progress.json");
    publish("results.json");
    fixture.Release();
    REQUIRE(ready(client.pid_fd()));
    CHECK_THROWS_WITH(finish_train_client(client), wrong_request);
    return;
  }
  const bool foreign_recovery =
      mode == Exit::ForeignRecovery || mode == Exit::FailedChildWithForeignResult;
  if (mode == Exit::OldResult || foreign_recovery)
    document["record"]["attempt_id"] = "previous";
  if (mode == Exit::ReplacedSelection) {
    auto& selected = document["sources"]["selected"];
    selected["artifact"]["path"] = "replacement.pt";
    document["final"]["selected"] = selected;
    document["record"]["progress"]["artifact"] = selected["artifact"];
    publish_selection();
  }
  deployment.status = TrainingDeploymentStatus::Cancelled;
  const bool decoded_mirror =
      mode == Exit::DamagedMirrorSelection || mode == Exit::ForeignFirstMirror;
  if (mode == Exit::DamagedMirror || decoded_mirror) {
    deployment.status = TrainingDeploymentStatus::Deployed;
    deployment.artifact = DeploymentArtifactFact{.precision = deployment.precision,
                                                 .recipe = std::string(kDeploymentRecipe)};
    deployment.engine_path = "selected.engine";
  }
  publish("results.json");
  const bool damaged =
      mode == Exit::DamagedMirror || mode == Exit::ReplacedSelection || foreign_recovery;
  if (damaged)
    test::write_text_file(fixture.output / "progress.json", "{}");
  if (decoded_mirror) {
    auto advisory = document;
    if (mode == Exit::DamagedMirrorSelection) {
      advisory["sources"]["selected"]["artifact"]["path"] = "";
    } else {
      advisory["record"]["attempt_id"] = "previous";
      for (auto& observation : advisory["sources"]["observations"])
        observation["attempt_id"] = "previous";
    }
    test::write_text_file(fixture.output / "progress.json", advisory.dump());
    const auto recovered = client.consume_progress();
    REQUIRE(recovered);
    REQUIRE(recovered->metrics);
    CHECK(recovered->metrics->attempt_id ==
          document.at("record").at("attempt_id").get<std::string>());
    REQUIRE(recovered->sources.selected);
    CHECK(recovered->sources.selected->artifact.path == "frozen-selected.pt");
    if (first)
      CHECK(recovered->sources.selected == first->sources.selected);
    CHECK(recovered->sources.deployment == deployment);
    CHECK(recovered->persistence.degraded);
  }
  if (mode == Exit::Cancelled) {
    REQUIRE(client.request_stop(false));
    REQUIRE(client.consume_stop_request());
  } else
    fixture.Release();
  const auto missing_record = Catch::Matchers::ContainsSubstring("key 'record' not found");
  if (mode == Exit::ForeignRecovery || mode == Exit::ReplacedSelection) {
    REQUIRE(ready(client.pid_fd()));
    CHECK_THROWS_WITH(finish_train_client(client), missing_record);
    return;
  }
  if (mode == Exit::FailedChildWithForeignResult) {
    REQUIRE(ready(client.pid_fd()));
    const auto failed = finish_train_client(client).terminal;
    CHECK(failed.outcome == TrainProcessExitOutcome::Failed);
    CHECK(failed.exit_code == 23);
    CHECK(failed.error.starts_with("local training exited with status 23"));
    CHECK_THAT(failed.error, missing_record);
    return;
  }
  const auto finished = finish_train_client(client).terminal;
  REQUIRE(finished.final_progress);
  REQUIRE(finished.final_progress->sources.selected);
  if (first)
    CHECK(finished.final_progress->sources.selected == first->sources.selected);
  CHECK(finished.final_progress->sources.selected->artifact.path == "frozen-selected.pt");
  REQUIRE(finished.final_progress->sources.deployment);
  CHECK(finished.final_progress->sources.deployment->onnx_path == "selected.onnx");
  if (mode == Exit::OldResult)
    CHECK(finished.final_progress->sources.deployment->status == TrainingDeploymentStatus::Pending);
  else
    CHECK(finished.final_progress->sources.deployment == deployment);
  if (mode == Exit::DamagedMirror || decoded_mirror) {
    REQUIRE(finished.final_progress->metrics);
    CHECK(finished.final_progress->metrics->attempt_id ==
          document.at("record").at("attempt_id").get<std::string>());
    CHECK(finished.final_progress->persistence.degraded);
  }
  if (mode == Exit::Failure || mode == Exit::Signal) {
    CHECK(finished.outcome == services::TrainProcessExitOutcome::Failed);
    CHECK(finished.exit_code == (mode == Exit::Failure ? 23 : 128 + SIGUSR1));
    CHECK_FALSE(finished.error.empty());
  } else
    CHECK(finished.outcome == (mode == Exit::Cancelled
                                   ? services::TrainProcessExitOutcome::Cancelled
                                   : services::TrainProcessExitOutcome::Succeeded));
}

TEST_CASE("Train Stop retires a borrowed session before reuse and retains real errors",
          "[gui][services][train]") {
  test::ScopedTempDir temp("mmltk-train-borrower");
  mmltk::frameworks::gpu::DeviceDmaSession parent;
  for (std::string_view mode : {"early", "active", "malformed", "failure", "unreleased"}) {
    CAPTURE(mode);
    const auto executable = script(temp, "MMLTK_TRAIN_FIXTURE_STOP=" + std::string(mode) +
                                             " exec \"" MMLTK_TRAIN_REQUEST_FIXTURE "\" \"$@\"\n");
    auto client = TrainProcessClient::launch(train_request(temp / "output"), executable, {},
                                             {.source_memory = &parent});
    auto [source, token] = TrainProcessStopSource::Mint();
    if (mode != "early")
      REQUIRE(ready(client.stdout_fd(), 30'000));
    if (mode == "malformed") {
      CHECK_THROWS_WITH(client.Run(std::move(token)),
                        Catch::Matchers::ContainsSubstring("key 'record' not found"));
      continue;
    }
    REQUIRE(source.RequestCancel());
    const auto result = client.Run(std::move(token));
    REQUIRE(result.output.contains("ready"));
    if (mode == "unreleased") {
      CHECK(result.terminal.outcome == TrainProcessExitOutcome::Failed);
      CHECK(result.terminal.exit_code == 0);
      CHECK(result.terminal.error.contains("physical source release"));
      CHECK(result.terminal.error.contains("DMA shutdown receipt"));
    } else if (mode == "failure") {
      CHECK(result.terminal.outcome == TrainProcessExitOutcome::Failed);
      CHECK(result.terminal.error.contains("checkpoint write failed"));
    } else {
      CHECK(result.terminal.outcome == TrainProcessExitOutcome::Cancelled);
      CHECK(result.terminal.exit_code == 128 + SIGTERM);
      CHECK(result.terminal.signal_number == 0);
    }
  }
}

TEST_CASE("Train process run consumes a separately-owned stop capability and escalates", tags) {
  test::ScopedTempDir temp("mmltk-train-run-stop");
  auto client = launch_train_ignoring_term(temp);
  auto [source, token] = TrainProcessStopSource::Mint();
  REQUIRE(source.RequestCancel());
  const auto result = client.Run(std::move(token));
  CHECK(result.terminal.outcome == services::TrainProcessExitOutcome::Cancelled);
  REQUIRE(WIFSIGNALED(result.terminal.wait_status));
  CHECK(WTERMSIG(result.terminal.wait_status) == SIGKILL);
  CHECK_FALSE(client.active());
  CHECK_FALSE(source.RequestCancel());
}

// CLEANUP-IGNORE: The independently named "Train process client observes bounded output and inotify progress" scenario
// keeps its own setup and oracle adjacent.
TEST_CASE("Train process client observes bounded output and inotify progress", tags) {
  GatedTrainFixture fixture;
  auto& temp = fixture.temp;
  const auto& output = fixture.output;
  const auto executable = script(
      temp, "out=$(\"" MMLTK_TRAIN_REQUEST_FIXTURE
            "\" \"$@\") || exit $?\n"
            "read ignored < \"$(dirname \"$out\")/gate\"\n"
            "printf first; MMLTK_TRAIN_FIXTURE_PROGRESS=normal \"" MMLTK_TRAIN_REQUEST_FIXTURE
            "\" \"$@\" > /dev/null\n"
            "printf second\n");
  auto client = TrainProcessClient::launch(train_request(output), executable);
  fixture.Release();
  REQUIRE(ready(client.stdout_fd()));
  std::string stdout;
  client.consume_output(stdout, 5U);
  CHECK(stdout == "first");
  REQUIRE(ready(client.stdout_fd()));
  client.consume_output(stdout, 64U);
  CHECK(stdout == "firstsecond");
  REQUIRE(ready(client.progress_fd()));
  const auto progress = client.consume_progress();
  REQUIRE(progress.has_value());
  CHECK(progress->progress.completed == 1U);
  CHECK(progress->checkpoint_path == "checkpoint.pt");
  REQUIRE(progress->metrics);
  CHECK(progress->metrics->sequence == 8);
  CHECK(progress->metrics->progress.phase == mmltk::backend::models::rfdetr::TrainingPhase::Train);
  REQUIRE(progress->sources.observations.size() == 1);
  CHECK(progress->sources.observations.front().sequence == 3);
  CHECK(progress->sources.observations.front().progress.artifact->path == "scheduled-ema.pt");
  CHECK(progress->sources.observations.front().progress.val->bbox.ap == .75);
  const auto terminal = await_train_exit(client);
  CHECK(terminal->outcome == services::TrainProcessExitOutcome::Succeeded);
}

// CLEANUP-IGNORE: The independently named "Train process client rejects oversized public progress fields" scenario
// keeps its own setup and oracle adjacent.
TEST_CASE("Train process client rejects oversized public progress fields", tags) {
  GatedTrainFixture fixture;
  auto& temp = fixture.temp;
  const auto& output = fixture.output;
  const auto executable =
      script(temp, "out=$(\"" MMLTK_TRAIN_REQUEST_FIXTURE
                   "\" \"$@\") || exit $?\n"
                   "read ignored < \"$(dirname \"$out\")/gate\"\n"
                   "MMLTK_TRAIN_FIXTURE_PROGRESS=invalid-phase \"" MMLTK_TRAIN_REQUEST_FIXTURE
                   "\" \"$@\" > /dev/null\n");
  auto client = TrainProcessClient::launch(train_request(output), executable);
  fixture.Release();
  require_invalid_train_progress(client);
}

TEST_CASE("Train process client rejects oversized public checkpoint paths", tags) {
  GatedTrainFixture fixture;
  auto& temp = fixture.temp;
  const auto& output = fixture.output;
  const auto executable =
      script(temp, "out=$(\"" MMLTK_TRAIN_REQUEST_FIXTURE
                   "\" \"$@\") || exit $?\n"
                   "read ignored < \"$(dirname \"$out\")/gate\"\n"
                   "MMLTK_TRAIN_FIXTURE_PROGRESS=invalid-path \"" MMLTK_TRAIN_REQUEST_FIXTURE
                   "\" \"$@\" > /dev/null\n");
  auto client = TrainProcessClient::launch(train_request(output), executable);
  fixture.Release();
  require_invalid_train_progress(client);
}

TEST_CASE("Train process client admits only bounded identified retained observations", tags) {
  for (const auto mode :
       {"invalid-observation", "future-observation", "foreign-observation", "duplicate-observation",
        "inconsistent-observation", "foreign-current-session", "premature-selected",
        "missing-selected-validation", "mismatched-selected-validation"}) {
    test::ScopedTempDir temp("mmltk-train-observation-bound");
    const auto output = temp / "output";
    const auto executable =
        script(temp, std::string("MMLTK_TRAIN_FIXTURE_PROGRESS=") + mode +
                         " \"" MMLTK_TRAIN_REQUEST_FIXTURE "\" \"$@\" > /dev/null\n");
    auto client = TrainProcessClient::launch(train_request(output), executable);
    REQUIRE(ready(client.pid_fd()));
    CHECK_THROWS(client.consume_exit());
  }
}

TEST_CASE("Train preparation reaches the observer before metrics and ignores duplicate progress",
          "[gui][services][train]") {
  test::ScopedTempDir temp("mmltk-train-preparation");
  auto client = launch_train_ignoring_term(temp);
  const auto path = temp / "output" / "preparation.json";
  const auto write = [&](const std::string_view content) {
    {
      std::ofstream stream(path);
      stream << content;
    }
    REQUIRE(ready(client.progress_fd()));
  };
  write(R"({"stage":"Dataset"})");
  const auto progress = client.consume_progress();
  REQUIRE(progress);
  CHECK(progress->progress.status == "Opening compiled datasets");
  CHECK(progress->progress.completed == 0);
  CHECK(progress->progress.total == 0);
  CHECK_FALSE(progress->metrics);
  write(R"({"stage":"Dataset"})");
  CHECK_FALSE(client.consume_progress());
  write(R"({"stage":"Sampling"})");
  const auto sampling = client.consume_progress();
  REQUIRE(sampling);
  CHECK(sampling->progress.status == "Preparing sampling plan");
  CHECK(sampling->progress.sequence > progress->progress.sequence);
  write(R"({"stage":"Optimizers"})");
  const auto ready_for_optimizer = client.consume_progress();
  REQUIRE(ready_for_optimizer);
  CHECK(ready_for_optimizer->progress.sequence > progress->progress.sequence);
  CHECK(ready_for_optimizer->progress.status == "Preparing optimizers and validation");
  write(R"({"stage":"Unknown"})");
  CHECK_THROWS(client.consume_progress());
}

TEST_CASE("Train process client escalates a stopped process group", tags) {
  test::ScopedTempDir temp("mmltk-train-service");
  auto client = launch_train_ignoring_term(temp);
  REQUIRE(client.request_stop(false));
  REQUIRE(ready(client.control_fd()));
  REQUIRE(client.consume_stop_request());
  REQUIRE(ready(client.escalation_fd()));
  CHECK(client.consume_escalation());
  const auto terminal = await_train_exit(client);
  CHECK(terminal->outcome == services::TrainProcessExitOutcome::Cancelled);
  REQUIRE(WIFSIGNALED(terminal->wait_status));
  CHECK(WTERMSIG(terminal->wait_status) == SIGKILL);
}

TEST_CASE("Train process client retains group custody after its leader exits", tags) {
  test::ScopedTempDir temp("mmltk-train-service");
  const auto executable = script(temp, "(trap '' TERM; exec sleep 30) &\nexit 0\n");
  auto client = TrainProcessClient::launch(train_request(temp / "output"), executable, {},
                                           {.escalation_delay = 10ms});
  REQUIRE(ready(client.pid_fd()));
  CHECK_FALSE(client.consume_exit().has_value());
  REQUIRE(client.request_stop(true));
  REQUIRE(ready(client.control_fd()));
  REQUIRE(client.consume_stop_request());
  REQUIRE(ready(client.escalation_fd()));
  static_cast<void>(client.consume_escalation());
  const auto terminal = client.consume_exit();
  REQUIRE(terminal.has_value());
  CHECK_FALSE(client.consume_exit().has_value());
}

TEST_CASE("Train process client destructor reaps a live process group", tags) {
  test::ScopedTempDir temp("mmltk-train-service");
  const auto executable = script(temp, "exec sleep 30\n");
  pid_t group = -1;
  {
    auto client = TrainProcessClient::launch(train_request(temp / "output"), executable);
    group = client.process_group_id();
    REQUIRE(group > 0);
  }
  CHECK(::kill(-group, 0) == -1);
  CHECK(errno == ESRCH);
}

TEST_CASE(
    "Train observes persistence failure beyond bounded console output without a progress file",
    "[gui][services][train]") {
  test::ScopedTempDir temp("mmltk-train-persistence-marker");
  const auto executable = script(temp,
                                 "head -c 131064 /dev/zero\n"
                                 "printf '\\nMMLTK_TRAIN_PERSISTENCE_FAILED_V1\\n'\n");
  // CLEANUP-IGNORE: The existing process completion helper is shared; each test keeps its own launched child alive while checking a different terminal result.
  auto client = TrainProcessClient::launch(train_request(temp / "output"), executable);
  const auto result = finish_train_client(client);
  CHECK(result.terminal.outcome == services::TrainProcessExitOutcome::Succeeded);
  REQUIRE(result.terminal.final_progress.has_value());
  CHECK(result.terminal.final_progress->persistence.degraded);
  CHECK(result.output.size() <= kTrainProcessReadBudget);
  CHECK_FALSE(result.terminal.final_progress->persistence.error.empty());
}

TEST_CASE(
    "artifact benchmark requests admit canonical selections and Directory ignores retained choices",
    "[gui][services][benchmark]") {
  ArtifactCompileRequest request{
    .kind = mmltk::controller::services::ArtifactCompileKind::Benchmark,
    .source = "/source",
    .output = "/output",
    .preset = "rf-detr-nano",
    .resolution = 384U};
  for (const auto dataset :
       {data::BenchmarkDatasetVariant::CocoCustom, data::BenchmarkDatasetVariant::Coconut}) {
    for (const auto validation : {data::CoconutValidation::Coconut, data::CoconutValidation::Stock,
                                  data::CoconutValidation::CoconutStock}) {
      request.benchmark_selection = {dataset, validation};
      CHECK(request.valid());
    }
  }
  request.benchmark_selection.dataset = static_cast<data::BenchmarkDatasetVariant>(255);
  CHECK_FALSE(request.valid());
  request.benchmark_selection = {data::BenchmarkDatasetVariant::Coconut,
                                 static_cast<data::CoconutValidation>(255)};
  CHECK_FALSE(request.valid());
  request.kind = mmltk::controller::services::ArtifactCompileKind::Directory;
  CHECK(request.valid());
}
}  // namespace mmltk::controller::subsystems::system

namespace mmltk::controller::subsystems::system {
TEST_CASE("benchmark transfer projection preserves typed facts at the exact image plateau",
          "[gui][services][progress]") {
  using Source = data::BenchmarkDatasetSource;
  data::BenchmarkCompileProgress native;
  native.phase = data::DatasetCompilePhase::Extracting;
  native.projected_output_bytes = 1039610446176ULL;
  native.sources = {{.source = Source::kCoco2017,
                     .activity = "Old COCO activity",
                     .completed_images = 123U,
                     .total_images = 123U},
                    {.source = Source::kObjects365V2,
                     .activity = {},
                     .completed_images = 170161U,
                     .total_images = 408551U},
                    {.source = Source::kOpenImagesV7,
                     .activity = {},
                     .completed_images = 56008U,
                     .total_images = 56008U}};
  native.current_source = Source::kObjects365V2;
  native.tracks.acquisition.active = true;
  // Formatting/projection consumes immutable native facts directly. Reporter
  // scheduling and coalescing are covered by the real HTTP cases below.
  const auto project = [&](data::BenchmarkTransferProgress transfer, std::string activity) {
    auto& source = native.sources[1];
    source.transfer = transfer;
    source.activity = std::move(activity);
    source.completed_bytes = transfer.completed_bytes;
    source.total_bytes = transfer.total_bytes;
    source.byte_total_known = transfer.total_bytes != 0;
    const auto displayed = project_artifact_progress(native);
    REQUIRE(displayed.sources.size() == 3U);
    REQUIRE(displayed.sources[1].transfer);
    CHECK(*displayed.sources[1].transfer == transfer);
    CHECK(displayed.sources == native.sources);
    CHECK(displayed.tracks == native.tracks);
    CHECK(displayed.projected_output_bytes == 1039610446176ULL);
    CHECK(displayed.sources[1].completed_images == 170161U);
    CHECK(displayed.activity == "Objects365 v2 · " + source.activity);
    return displayed;
  };
  for (const bool resumed : {false, true}) {
    for (const auto attempt : {1U, 2U}) {
      const auto operation =
          std::string(resumed ? "Resuming " : "Downloading ") + "objects365-patch-17";
      data::BenchmarkTransferProgress transfer{.completed_bytes = 100U,
                                               .total_bytes = 1000U,
                                               .retained_bytes = resumed ? 64U : 0U,
                                               .attempt = attempt,
                                               .resumed = resumed};
      const auto first = project(transfer, operation);
      const auto detail = data::format_benchmark_source_status(first.sources[1], "Acquiring");
      CHECK(detail.contains("100 / 1000 bytes"));
      CHECK(detail.contains("attempt " + std::to_string(attempt)));
      if (resumed)
        CHECK(detail.contains("retained 64 bytes"));
      transfer.completed_bytes = 200U;
      const auto second = project(transfer, operation);
      CHECK(second.activity == first.activity);
      CHECK(second.sources[1].transfer != first.sources[1].transfer);
      CHECK(data::format_benchmark_source_status(second.sources[1], "Acquiring")
                .contains("200 / 1000 bytes"));
    }
  }
  const auto redownload = project({.completed_bytes = 16U, .total_bytes = 1000U, .attempt = 1U},
                                  "Re-downloading objects365-invalidated-archive");
  CHECK(data::format_benchmark_source_status(redownload.sources[1], "Acquiring")
            .contains("attempt 1"));
  const auto cached = project({.completed_bytes = 5000U, .total_bytes = 5000U, .cache_hit = true},
                              "Reusing cached objects365-cached-patch");
  CHECK(data::format_benchmark_source_status(cached.sources[1], "Acquiring")
            .contains("5000 / 5000 bytes reused"));
  const data::BenchmarkTransferProgress unknown{.completed_bytes = 32U, .attempt = 1U};
  const auto live = project(unknown, "Downloading objects365-live-patch");
  const auto detail = data::format_benchmark_source_status(live.sources[1], "Acquiring");
  CHECK(detail.contains("32 bytes (total unknown)"));
  CHECK_FALSE(detail.contains("reused"));
  for (const auto prefix : {"Verifying cached ", "Verifying downloaded "})
    (void)project(unknown, std::string(prefix) + "objects365-live-patch");
  native.current_source.reset();
  native.activity = "Preparing labels";
  CHECK(project_artifact_progress(native).activity == "Preparing labels");
  native.phase = data::DatasetCompilePhase::Labels;
  native.activity = "Preparing compiled labels";
  CHECK(project_artifact_progress(native).activity == "Preparing compiled labels");
  native.current_source = Source::kObjects365V2;
  native.sources[1].transfer.reset();
  native.sources[1].activity = "Repairing patch-17";
  native.tracks.pixels.active = true;
  native.tracks.pixels.total = 20U;
  const auto repairing = project_artifact_progress(native);
  CHECK(repairing.activity == "Objects365 v2 · Repairing patch-17");
  CHECK(repairing.tracks.pixels.active);
  CHECK(repairing.tracks.pixels.total == 20U);
  native.sources[1].activity.assign(4096U, 'x');
  CHECK(project_artifact_progress(native).activity.size() <= domain::kArtifactProgressTextCapacity);
}
}  // namespace mmltk::controller::subsystems::system

namespace mmltk::controller::subsystems::system {
TEST_CASE("real ranged HTTP restart reaches the bounded artifact activity as a re-download",
          "[gui][services][progress]") {
  using namespace data::benchmark_internal;
  test::ScopedTempDir root("artifact-range-restart");
  std::vector<std::uint8_t> payload(4096U);
  for (std::size_t i = 0U; i < payload.size(); ++i) {
    payload[i] = static_cast<std::uint8_t>(i % 251U);
  }
  data::testsupport::HttpServer server(payload);
  DownloadRequest request{"objects365-restart",
                          server.url("restart"),
                          root / "archive.bin",
                          root / "archive.lock",
                          payload.size(),
                          mmltk::common::io::sha256_hex(mmltk::common::io::sha256_bytes(payload)),
                          1U};
  request.source = data::BenchmarkDatasetSource::kObjects365V2;
  constexpr std::uint64_t retained = 512U;
  mmltk::backend::data::testsupport::seed_partial_benchmark_download(
      request, std::span{payload}.first(retained));
  server.RestartNextRangedTransfer();
  std::vector<DownloadProgress> observed;
  std::vector<domain::ArtifactProgress> displayed;
  bool traced_restart = false;
  bool traced_completion = false;
  const auto trace = make_trace_sink(
      {data::CompileTraceSelection({"benchmark.download.progress", "benchmark.download.complete"}),
       [&](const std::string_view event, const std::string_view fields) {
         const auto value = nlohmann::json::parse(fields);
         if (event == "benchmark.download.progress" && value.at("redownload").get<bool>()) {
           traced_restart = true;
         }
         if (event == "benchmark.download.complete") {
           traced_completion = value.at("redownload").get<bool>();
         }
       }});
  std::vector<DownloadResult> completed;
  {
    ProgressReporter reporter(
        [&](const auto& update) { displayed.push_back(project_artifact_progress(update)); }, trace);
    ArtifactProgressTotals totals;
    reporter.phase(data::DatasetCompilePhase::Extracting);
    reporter.source_images(data::BenchmarkDatasetSource::kCoco2017, 123U, 123U);
    reporter.source_images(data::BenchmarkDatasetSource::kObjects365V2, 170161U, 408551U);
    reporter.source_images(data::BenchmarkDatasetSource::kOpenImagesV7, 56008U, 56008U);
    completed = download_artifacts(
        {request}, 1U, {},
        [&](const auto& update) {
          observed.push_back(update);
          totals.update(update, reporter);
        },
        trace);
    reporter.flush();
  }
  REQUIRE(completed.size() == 1U);
  bool saw_retained = false, saw_restart = false;
  std::size_t next_observation = 0;
  for (const auto& value : displayed) {
    CHECK(value.valid());
    const auto& source = value.sources[1];
    if (!source.transfer)
      continue;  // Initial source-image observations.
    const auto found =
        std::find_if(observed.begin() + next_observation, observed.end(),
                     [&](const auto& update) { return update.transfer == *source.transfer; });
    REQUIRE(found != observed.end());
    next_observation = static_cast<std::size_t>(found - observed.begin()) + 1;
    const auto& update = *found;
    CHECK(value.tracks.acquisition.completed == update.transfer.completed_bytes);
    CHECK(value.tracks.acquisition.total == update.transfer.total_bytes);
    CHECK(source.source == update.source);
    CHECK(source.completed_images == 170161U);
    CHECK(value.activity.size() <= domain::kArtifactProgressTextCapacity);
    if (update.transfer.resumed) {
      CHECK_FALSE(saw_restart);
      saw_retained = true;
      CHECK(update.transfer.retained_bytes == retained);
      CHECK(value.activity == "Objects365 v2 · Resuming objects365-restart");
      CHECK(
          data::format_benchmark_source_status(source, "Acquiring").contains("retained 512 bytes"));
    }
    if (update.redownload) {
      CHECK(saw_retained);
      saw_restart = true;
      CHECK_FALSE(update.transfer.resumed);
      CHECK(update.transfer.retained_bytes == 0U);
      CHECK(value.activity == "Objects365 v2 · Re-downloading objects365-restart");
    }
  }
  CHECK(saw_retained);
  CHECK(saw_restart);
  REQUIRE_FALSE(displayed.empty());
  CHECK(displayed.back().tracks.acquisition.completed == payload.size());
  CHECK(displayed.back().tracks.acquisition.total == payload.size());
  CHECK(traced_restart);
  CHECK(traced_completion);
  CHECK(mmltk::common::io::sha256_file(request.destination) ==
        mmltk::common::io::sha256_bytes(payload));
  CHECK_FALSE(completed.front().identity.empty());
  CHECK(read_json_file(request.destination.string() + ".download.json").at("identity") ==
        completed.front().identity);
  const auto requests_before = server.requests();
  std::vector<domain::ArtifactProgress> cached_displayed;
  std::vector<DownloadProgress> cache_observed;
  std::vector<DownloadResult> cached;
  {
    ProgressReporter reporter(
        [&](const auto& update) { cached_displayed.push_back(project_artifact_progress(update)); },
        trace);
    reporter.phase(data::DatasetCompilePhase::Downloading);
    cached = download_artifacts({request}, 1U, {}, [&](const auto& update) {
      cache_observed.push_back(update);
      reporter.transfers().update(update, reporter);
    });
    reporter.flush();
  }
  CHECK(cached.front().cache_hit);
  CHECK(cached.front().identity == completed.front().identity);
  REQUIRE_FALSE(cache_observed.empty());
  for (const auto& update : cache_observed) {
    CHECK(update.transfer.cache_hit);
    CHECK_FALSE(update.redownload);
  }
  REQUIRE_FALSE(cached_displayed.empty());
  REQUIRE(cached_displayed.back().sources[1].transfer);
  CHECK(*cached_displayed.back().sources[1].transfer == cache_observed.back().transfer);
  CHECK(cached_displayed.back().activity == "Objects365 v2 · Reusing cached objects365-restart");
  CHECK(data::format_benchmark_source_status(cached_displayed.back().sources[1], "Acquiring")
            .contains("4096 / 4096 bytes reused"));
  CHECK(server.requests() == requests_before);
  server.Check();
}
}  // namespace mmltk::controller::subsystems::system

namespace mmltk::controller::subsystems::system {
TEST_CASE("real unknown metadata bytes remain open ended through artifact projection",
          "[gui][services][progress]") {
  using namespace data::benchmark_internal;
  using Source = data::BenchmarkDatasetSource;
  test::ScopedTempDir root("artifact-unknown-metadata");
  const std::vector<std::uint8_t> payload(1024U * 1024U, 37U);
  data::testsupport::HttpServer server(payload);
  server.OmitContentLength();
  server.GateNextTransfer();
  bool mixed = false;
  auto source = Source::kCoco2017;
  SECTION("unknown only") {
  }
  SECTION("mixed artifacts in one source") {
    mixed = true;
  }
  SECTION("mixed artifacts across sources") {
    mixed = true;
    source = Source::kObjects365V2;
  }
  std::vector<data::BenchmarkCompileProgress> native;
  std::vector<domain::ArtifactProgress> displayed;
  std::promise<void> open_ended;
  auto observed = open_ended.get_future();
  bool notified = false;
  const BenchmarkTraceSink trace;
  const DownloadRequest unknown{"metadata-unknown",
                                server.url("unknown"),
                                root / "unknown.bin",
                                root / "unknown.lock",
                                0U,
                                {},
                                1U,
                                false,
                                source};
  std::vector<DownloadResult> downloaded;
  {
    ProgressReporter reporter(
        [&](const auto& update) {
          native.push_back(update);
          displayed.push_back(project_artifact_progress(update));
          const auto current =
              std::ranges::find(update.sources, source, &data::BenchmarkSourceProgress::source);
          if (!notified && current != update.sources.end() && current->transfer &&
              current->transfer->completed_bytes > 0U && current->transfer->total_bytes == 0U) {
            notified = true;
            open_ended.set_value();
          }
        },
        trace);
    ArtifactProgressTotals totals;
    reporter.phase(data::DatasetCompilePhase::Downloading);
    if (mixed) {
      DownloadRequest known{"coco-known",
                            server.url("known"),
                            root / "known.bin",
                            root / "known.lock",
                            payload.size(),
                            {},
                            1U};
      // Preseeded artifact admission takes the ordinary cache path, with no network request.
      test::write_binary_file(known.destination, payload);
      (void)download_artifacts({known}, 1U, {},
                               [&](const auto& update) { totals.update(update, reporter); });
      REQUIRE(server.requests() == 0U);
    }
    auto transfer = test::launch_async([&] {
      return download_artifacts({unknown}, 1U, {},
                                [&](const auto& update) { totals.update(update, reporter); });
    });
    const test::ScopedTestCleanup settle([&] { server.ReleasePartial(); });
    REQUIRE(server.WaitPartial());
    test::await_test_future(observed, "positive unknown-length metadata progress");
    server.ReleasePartial();
    downloaded = test::await_test_future(transfer, "unknown-length metadata completion");
    reporter.flush();
  }
  REQUIRE(downloaded.size() == 1U);
  CHECK(downloaded.front().size == payload.size());
  REQUIRE(displayed.size() == native.size());
  bool saw_open_ended = false;
  for (std::size_t i = 0U; i < native.size(); ++i) {
    CHECK(displayed[i].valid());
    CHECK(displayed[i].sources == native[i].sources);
    CHECK(displayed[i].completed == native[i].completed);
    CHECK(displayed[i].total == native[i].total);
    std::uint64_t completed = 0U;
    std::uint64_t total = 0U;
    bool known = true;
    for (const auto& contribution : native[i].sources) {
      completed += contribution.completed_bytes;
      total += contribution.total_bytes;
      known = known && contribution.byte_total_known;
    }
    CHECK(native[i].completed == completed);
    CHECK(native[i].total == (known ? total : 0U));
    if (!known && native[i].completed > (mixed ? payload.size() : 0U)) {
      saw_open_ended = true;
      CHECK(displayed[i].activity ==
            std::string(data::benchmark_source_label(source)) + " · Downloading metadata-unknown");
      const auto current =
          std::ranges::find(displayed[i].sources, source, &data::BenchmarkSourceProgress::source);
      REQUIRE(current != displayed[i].sources.end());
      REQUIRE(current->transfer);
      CHECK(current->transfer->completed_bytes > 0U);
      CHECK(current->transfer->total_bytes == 0U);
      CHECK(data::format_benchmark_source_status(*current, "Acquiring").contains("total unknown"));
    }
  }
  CHECK(saw_open_ended);
  CHECK(displayed.back().completed == payload.size() * (mixed ? 2U : 1U));
  CHECK(displayed.back().total == displayed.back().completed);
  CHECK(mmltk::common::io::sha256_file(unknown.destination) ==
        mmltk::common::io::sha256_bytes(payload));
  CHECK(read_json_file(unknown.destination.string() + ".download.json").at("identity") ==
        downloaded.front().identity);
  server.Check();
}
}  // namespace mmltk::controller::subsystems::system

namespace mmltk::controller::subsystems::system {
TEST_CASE("Train process retains bounded late fatal causes independently of console output", tags) {
  test::ScopedTempDir temp("mmltk-train-fatal");
  const auto executable =
      script(temp,
             "head -c 131072 /dev/zero; printf '\\n'\n"
             "printf 'fatal: mmltk rfdetr error: CUDA out of memory. Tried to allocate 24.00 MiB. "
             "GPU 0 has a total capacity of 11.62 GiB of which 42.00 MiB is free.\n'\n"
             "exit 1\n");
  // CLEANUP-IGNORE: The existing process completion helper is shared; each test keeps its own launched child alive while checking a different terminal result.
  auto client = TrainProcessClient::launch(train_request(temp / "output"), executable);
  const auto result = finish_train_client(client);
  CHECK(result.output.size() == services::kTrainProcessReadBudget);
  CHECK(result.terminal.exit_code == 1);
  CHECK(result.terminal.signal_number == 0);
  CHECK(result.terminal.error.contains("CUDA out of memory"));
  CHECK(result.terminal.error.contains("42.00 MiB"));
  CHECK(result.terminal.error.contains("Reduce batch size or training lanes"));
  CHECK_FALSE(client.consume_exit().has_value());
}

TEST_CASE("Train process publishes fatal causes before bounded peer retirement",
          "[gui][services][train]") {
  const bool long_cause = GENERATE(false, true);
  test::ScopedTempDir temp("mmltk-train-failed-peer");
  const std::string cause = "training source lacks admitted file metadata" +
                            (long_cause ? std::string(1100, 'x') : std::string{});
  const auto executable = script(
      temp, "trap '' TERM\nprintf 'fatal: mmltk rfdetr error: " + cause + "\\n'\nexec sleep 60\n");
  const auto path = temp / "trace.jsonl";
  services::DiagnosticsClient diagnostics{path};
  services::RuntimeDiagnostics runtime_diagnostics{diagnostics.producer()};
  auto client = TrainProcessClient::launch(
      train_request(temp / "output"), executable, {},
      {.escalation_delay = 50ms, .diagnostics = runtime_diagnostics.target()});
  std::string discarded;
  REQUIRE(ready(client.stdout_fd()));
  client.consume_output(discarded);
  const auto progress = client.consume_progress();
  REQUIRE(progress);
  CHECK(progress->failure == cause);
  CHECK(progress->progress.status == "Training failed: " + progress->failure);
  CHECK(client.active());
  CHECK_FALSE(client.consume_exit());
  CHECK(diagnostics.counters().accepted == 1);
  diagnostics.close();
  diagnostics.wait_closed();
  REQUIRE(diagnostics.terminal() == services::DiagnosticsTerminal::Drained);
  std::ifstream diagnostic_input(path);
  const auto diagnostic = nlohmann::json::parse(diagnostic_input);
  CHECK(diagnostic.at("event") == "training.worker_failed");
  CHECK(diagnostic.at("message") == progress->failure);
  const auto result = finish_train_client(client);
  CHECK(result.terminal.outcome == TrainProcessExitOutcome::Failed);
  CHECK(result.terminal.signal_number == SIGKILL);
  CHECK(result.terminal.error.contains(progress->failure));
  CHECK_FALSE(client.active());
}

TEST_CASE("Train process distinguishes fatal causes from warnings and generic parent failures",
          tags) {
  const auto scenario = GENERATE(0, 1, 2, 3, 4, 5);
  test::ScopedTempDir temp("mmltk-train-fatal-order");
  std::string body;
  if (scenario == 0)
    body =
        "printf 'allocator warning: CUDA out of memory\\nfat'; printf 'al: mmltk rfdetr error: "
        "invalid checkpoint\\n'\nexit 7\n";
  if (scenario == 1)
    body =
        "printf 'fatal: mmltk rfdetr error: CUDA out of memory. 42 MiB free.\\nfatal: distributed "
        "training failed\\n'\nexit 7\n";
  if (scenario == 2)
    body = "exit 7\n";
  if (scenario == 3)
    body = "kill -TERM $$\n";
  if (scenario == 4)
    body =
        "printf 'fatal: mmltk rfdetr error: invalid \\377\\000 text '; head -c 131072 "
        "/dev/zero\nexit 7\n";
  if (scenario == 5)
    body = "printf 'nonfatal: CUDA out of memory warning\\n'\nexit 7\n";
  auto client = TrainProcessClient::launch(train_request(temp / "output"), script(temp, body));
  // Single-byte reads force every envelope and UTF-8 boundary across calls.
  const auto result = run_train_failure_with_split_output(client, scenario == 4 ? 4096U : 1U);
  CHECK(result.terminal.error.size() <= contracts::kComputeErrorCapacity);
  CHECK(mmltk::common::types::valid_utf8(result.terminal.error));
  if (scenario == 0) {
    CHECK(result.terminal.error.contains("invalid checkpoint"));
    CHECK_FALSE(result.terminal.error.contains("out of memory"));
  }
  if (scenario == 1)
    CHECK(result.terminal.error.contains("CUDA out of memory"));
  if (scenario == 2)
    CHECK(result.terminal.error.contains("status 7"));
  if (scenario == 3) {
    CHECK(result.terminal.signal_number == SIGTERM);
    CHECK(result.terminal.exit_code == 128 + SIGTERM);
    CHECK(result.terminal.error.contains("signal 15"));
  }
  if (scenario == 4)
    CHECK(result.terminal.error.contains("invalid ?  text"));
  if (scenario == 5) {
    CHECK(result.terminal.error.contains("status 7"));
    CHECK_FALSE(result.terminal.error.contains("out of memory"));
    CHECK_FALSE(result.terminal.error.contains("Reduce batch"));
  }
}

TEST_CASE("Train process selects distributed fatal detail independently of worker order", tags) {
  const bool reverse = GENERATE(false, true);
  const std::string generic =
      "non-finite RF-DETR loss or gradients encountered during native training";
  const std::string detailed = generic + " nonfinite_losses=[loss_ce=nan]";
  std::string first = generic, second = detailed, expected = detailed;
  SECTION("criterion identity survives a healthy worker report") {
  }
  SECTION("parameter identity survives a healthy worker report") {
    second = expected = generic + " nonfinite_param=class_embed.weight";
  }
  SECTION("gradient identity survives a healthy worker report") {
    second = expected = generic + " nonfinite_grad=class_embed.bias";
  }
  SECTION("all workers report only the generic symptom") {
    second = expected = generic;
  }
  SECTION("generic parent envelope cannot replace worker detail") {
    first = "distributed training failed";
  }
  SECTION("local parent envelope cannot replace worker detail") {
    first = "local training exited unsuccessfully";
  }
  SECTION("distinct concrete failure takes precedence over the agreed symptom") {
    first = expected = "CUDA out of memory. 42 MiB free.";
  }
  SECTION("distinct concrete failures have stable precedence") {
    first = expected = "CUDA out of memory. 42 MiB free.";
    second = "invalid checkpoint";
  }
  SECTION("distinct detailed worker causes have stable precedence") {
    first = expected = generic + " nonfinite_losses=[loss_bbox=inf]";
  }
  if (reverse)
    std::swap(first, second);
  test::ScopedTempDir temp("mmltk-train-nonfinite-order");
  const auto executable =
      script(temp, "printf 'fatal: mmltk rfdetr error: " + first +
                       "\\nfatal: mmltk rfdetr error: " + second + "\\n'\nexit 7\n");
  auto client = TrainProcessClient::launch(train_request(temp / "output"), executable);
  // Exercise split envelopes without retaining console text.
  const auto result = run_train_failure_with_split_output(client);
  CHECK(result.terminal.exit_code == 7);
  CHECK(result.terminal.error.starts_with("local training exited with status 7: " + expected));
  CHECK(result.terminal.error.size() <= contracts::kComputeErrorCapacity);
  CHECK(mmltk::common::types::valid_utf8(result.terminal.error));
}

TEST_CASE("Train consumes native selected results and typed degraded persistence",
          "[gui][services][train]") {
  const bool selected = GENERATE(false, true);
  test::ScopedTempDir temp("training-native-progress");
  const auto mode = selected ? "selected-result" : "degraded";
  const auto executable =
      script(temp, std::string("MMLTK_TRAIN_FIXTURE_PROGRESS=") + mode +
                       " \"" MMLTK_TRAIN_REQUEST_FIXTURE "\" \"$@\" > /dev/null\n");
  // CLEANUP-IGNORE: The existing process completion helper is shared; each test keeps its own launched child alive while checking a different terminal result.
  auto client = TrainProcessClient::launch(train_request(temp / "output"), executable);
  const auto result = finish_train_client(client);
  REQUIRE(result.terminal.outcome == services::TrainProcessExitOutcome::Succeeded);
  REQUIRE(result.terminal.final_progress);
  const auto& progress = *result.terminal.final_progress;
  CHECK(progress.checkpoint_path == (selected ? "frozen-selected.pt" : "checkpoint.pt"));
  CHECK(progress.persistence.degraded == !selected);
  if (!selected) {
    CHECK(progress.persistence.dropped_records == 9);
    CHECK(progress.persistence.error == "epoch append failed");
  }
}

TEST_CASE("Train preserves a canonical remote first cause across generic parent lines",
          "[gui][services][train]") {
  enum class Parent {
    Before,
    After,
    Silent
  };
  const auto parent = GENERATE(Parent::Before, Parent::After, Parent::Silent);
  test::ScopedTempDir temp("training-native-failure");
  const std::string generic = "printf 'fatal: distributed training failed\\n'\n";
  const std::string native =
      "MMLTK_TRAIN_FIXTURE_PROGRESS=remote-fatal \"" MMLTK_TRAIN_REQUEST_FIXTURE
      "\" \"$@\" > /dev/null\n";
  const auto executable = script(
      temp, parent == Parent::Silent
                ? native
                : (parent == Parent::Before ? generic + native : native + generic) + "exit 7\n");
  // CLEANUP-IGNORE: The existing process completion helper is shared; each test keeps its own launched child alive while checking a different terminal result.
  auto client = TrainProcessClient::launch(train_request(temp / "output"), executable);
  // On a silent, successful child exit only the final structured read can reveal the failure.
  const auto terminal =
      parent == Parent::Silent ? *await_train_exit(client) : finish_train_client(client).terminal;
  CHECK(terminal.outcome == services::TrainProcessExitOutcome::Failed);
  CHECK(terminal.exit_code == (parent == Parent::Silent ? 0 : 7));
  CHECK(terminal.error.contains("remote optimizer allocation failed"));
  REQUIRE(terminal.final_progress);
  CHECK(terminal.final_progress->failure == "remote optimizer allocation failed");
  REQUIRE(terminal.final_progress->metrics);
  CHECK(terminal.final_progress->metrics->sequence == 8);
  const auto& failure = terminal.final_progress->metrics->progress.failure;
  REQUIRE(failure);
  CHECK(failure->detail == "remote optimizer allocation failed");
  CHECK(failure->session_id == "session");
  CHECK(failure->model_id == 7);
  CHECK(failure->first_cause == 19);
}
}  // namespace mmltk::controller::subsystems::system
