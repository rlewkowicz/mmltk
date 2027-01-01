#include "backend/ml/torch/tests/catch_support.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "frameworks/process/subprocess_utils.h"
#include "distributed_launch.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "common/types/string_utils.h"
#include "pch_std.h"
#include "pch_linux.h"
#include "encoder_training_fixture.h"
#include "checkpoint/detail/training_session_checkpoint.h"
#include "test_support/filesystem_test_utils.hpp"

namespace mmltk::backend::models::rfdetr::testsupport {
namespace process = mmltk::frameworks::process;

std::optional<std::array<int, 2>> device_pair(std::string_view text) {
  const auto comma = text.find(',');
  if (comma == text.npos)
    return {};
  const auto ordinal = [](std::string_view value) {
    using namespace mmltk::common::types;
    return is_ascii_digits(value) ? parse_integer<int>(value) : std::nullopt;
  };
  const auto first = ordinal(text.substr(0, comma)), second = ordinal(text.substr(comma + 1));
  if (!first || !second || *first == *second)
    return {};
  return std::array{*first, *second};
}

TEST_CASE("Explicit paired training requires two distinct complete decimal device ordinals",
          "[rfdetr][training][distributed]") {
  const std::array expected{12, 0};
  CHECK(device_pair("12,0") == expected);
  for (auto text : {"", "0", "0,1,2", "0,1x", "0x,1", "0,,1", ",1", "1,", "-1,2", "0,0", "1,01",
                    "2147483648,0"}) {
    CAPTURE(text);
    CHECK_FALSE(device_pair(text).has_value());
  }
}

std::array<int, 2> selected_devices() {
  const int count = mmltk::testsupport::checked_cuda_device_count();
  std::array<int, 2> devices{0, 1};
  if (const auto* selected = std::getenv("MMLTK_TRAINING_TEST_DEVICE_IDS")) {
    const auto requested = device_pair(selected);
    INFO("MMLTK_TRAINING_TEST_DEVICE_IDS requires two distinct comma-separated decimal ordinals");
    REQUIRE(requested.has_value());
    devices = *requested;
  } else if (count < 2)
    SKIP("Two distinct CUDA devices are required for paired training.");
  REQUIRE(devices[0] < count);
  REQUIRE(devices[1] < count);
  return devices;
}

void require_successful_workers(Workers& workers, std::span<const int> devices) {
  std::set<int> pids;
  visit_distributed_results(workers, devices, [&](std::size_t rank, const WorkerResult& result) {
    CAPTURE(rank, result.assigned_device, result.pid, result.retired);
    const int exit_code = WIFEXITED(result.status) ? WEXITSTATUS(result.status) : -1;
    if (!result.setup_failure && result.pid > 0 && result.pid != ::getpid() && exit_code == 0 &&
        result.cause.empty() && result.retired) {
      CHECK(pids.insert(result.pid).second);
      return;
    }
    const int signal_number = WIFSIGNALED(result.status) ? WTERMSIG(result.status) : 0;
    CAPTURE(result.status, exit_code, signal_number, result.cause);
    INFO(result.output);
    if (result.setup_failure)
      FAIL_CHECK("worker setup failed at "
                 << process::child_setup_stage_label(result.setup_failure->stage) << ", errno "
                 << result.setup_failure->error_number);
    else
      FAIL_CHECK("training worker failed to complete and retire successfully");
  });
  REQUIRE(workers.size() == devices.size());
  REQUIRE(pids.size() == devices.size());
}
}  // namespace mmltk::backend::models::rfdetr::testsupport

using namespace mmltk::backend::models::rfdetr::testsupport;
namespace process = mmltk::frameworks::process;

TEST_CASE("Two selected GPUs retain the global training objective and early NCCL overlap",
          "[rfdetr][training][distributed][nccl]") {
  const auto devices = selected_devices();
  const auto store = std::filesystem::temp_directory_path() /
                     ("mmltk-training-nccl-" + std::to_string(::getpid()));
  std::filesystem::remove(store);
  namespace process = mmltk::frameworks::process;
  std::string scenario;
  SECTION("complete trajectory, target preparation and count handoff on empty ranks") {
    scenario = "trajectory";
  }
  SECTION("PE grouped training and exact Resume") {
    scenario = "family-rf-detr-femto";
  }
  SECTION("DINO Base grouped training and exact Resume") {
    scenario = "family-rf-detr-xlarge";
  }
  SECTION("Keypoint grouped training and exact Resume on empty ranks") {
    scenario = "family-rf-detr-keypoint-preview";
  }
  SECTION("first-rank cancellation aborts waiting peer") {
    scenario = "cancel";
  }
  SECTION("failure after an early bucket retains custody and aborts waiting peer") {
    scenario = "early-failure";
  }
  SECTION("cancellation retains a real in-flight count collective") {
    scenario = "cancel-count";
  }
  SECTION("cancellation retains a real in-flight metric collective") {
    scenario = "cancel-metric";
  }
  SECTION("cancellation retains real in-flight coalesced broadcasts") {
    scenario = "cancel-broadcast";
  }
  CAPTURE(scenario);
  auto children = start_distributed_workers(
      store, devices, scenario, false, mmltk::backend::models::rfdetr::TrainingTransport::Ordinary);
  visit_distributed_results(
      children, devices, [&](std::size_t rank, process::CapturedChildProcessResult& result) {
        INFO(result.output);
        CHECK_FALSE(result.setup_failure.has_value());
        if (scenario == "trajectory" || scenario.starts_with("family-")) {
          CHECK(WIFEXITED(result.status));
          if (WIFEXITED(result.status))
            CHECK(WEXITSTATUS(result.status) == 0);
        } else {
          if (rank == 0) {
            const auto expected = scenario.starts_with("cancel-")
                                      ? "injected " + scenario.substr(7) + " cancellation"
                                  : scenario == "early-failure"
                                      ? std::string("injected failure after early gradient bucket")
                                      : std::string("injected training cancellation");
            const auto first = result.output.find(expected);
            CHECK(first != std::string::npos);
            if (first != std::string::npos)
              CHECK(result.output.find(expected, first + expected.size()) == std::string::npos);
            if (scenario == "early-failure")
              CHECK(result.output.contains("early bucket failure custody verified"));
          }
          if (rank == 1 && scenario.starts_with("cancel-"))
            CHECK(result.output.contains(scenario.substr(7) +
                                         " collective terminal custody verified"));
          CHECK(((WIFEXITED(result.status) && WEXITSTATUS(result.status) != 0) ||
                 WIFSIGNALED(result.status)));
          CHECK_FALSE(result.output.contains("cancelled peer unexpectedly completed"));
        }
      });
  std::filesystem::remove(store);
}

TEST_CASE("Every rank checks the measured batch grant before training",
          "[rfdetr][training][dma_balance][dma_distributed][nccl]") {
  auto devices = selected_devices();
  // Device ordinals must never determine the collective contribution order.
  if (devices[0] < devices[1])
    std::swap(devices[0], devices[1]);
  const mmltk::testsupport::ScopedTempDir root("distributed-batch-grant");
  auto workers = start_distributed_workers(root / "rendezvous", devices, "batch-grant");
  require_successful_workers(workers, devices);
}

TEST_CASE(
    "distributed scratch workers share admitted initialization and retire a rank zero import "
    "failure",
    "[rfdetr][training][distributed][encoder_pretraining][nccl]") {
  namespace r = mmltk::backend::models::rfdetr;
  const auto evidence = r::testsupport::encoder_training_evidence();
  if (!evidence)
    SKIP("real distributed scratch requires explicit MMLTK_RFDETR_ENCODER_PRETRAINING_DIR");
  const auto devices = selected_devices();
  const mmltk::testsupport::ScopedTempDir root("distributed-scratch");
  auto request = r::testsupport::encoder_training_request(root.path(), *evidence);
  request.device_ids.assign(devices.begin(), devices.end());
  const auto store = root / "rendezvous";
  const auto run = [&](bool success) {
    std::filesystem::remove(store);
    auto children = start_distributed_workers(store, request, kScratchRun, std::array{0, 1});
    std::array<std::string, 2> output;
    std::array<int, 2> pids{};
    REQUIRE(children.size() == pids.size());
    visit_distributed_results(children, devices, [&](std::size_t rank, WorkerResult& result) {
      pids[rank] = result.pid;
      output[rank] = std::move(result.output);
      INFO(output[rank]);
      CHECK_FALSE(result.setup_failure);
      CHECK(WIFEXITED(result.status));
      if (WIFEXITED(result.status))
        CHECK((WEXITSTATUS(result.status) == 0) == success);
      if (success)
        CHECK(result.retired);
    });
    CHECK(pids[0] != pids[1]);
    return output;
  };
  run(true);
  const auto initial_path = request.output_dir / "session.json";
  const r::TrainingSessionAdmission initial(initial_path);
  REQUIRE(initial.model(0).metadata.encoder_pretraining);
  r::testsupport::require_reusable_encoder_request(initial.manifest().request);
  const auto alias = request.encoder_weights_path;
  std::filesystem::remove(alias);
  r::normalize_train_resume_request(request, initial_path);
  request.output_dir = root / "resumed";
  request.epochs = 2;
  run(true);
  const r::TrainingSessionAdmission resumed(request.output_dir / "session.json");
  CHECK(resumed.manifest().initialization == initial.manifest().initialization);
  CHECK(resumed.model(0).metadata.encoder_pretraining ==
        initial.model(0).metadata.encoder_pretraining);
  request.resume_path.clear();
  request.from_scratch = true;
  request.encoder_weights_path = alias;
  request.output_dir = root / "rejected";
  std::ofstream(alias) << "invalid original source";
  const auto rejected = run(false);
  CHECK(rejected[0].contains("encoder pretraining: source byte count differs from catalog"));
  CHECK(rejected[1].contains("training peer cancelled"));
  CHECK_FALSE(std::filesystem::exists(request.output_dir / "session.json"));
}
