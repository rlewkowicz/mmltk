#include "frameworks/process/subprocess_utils.h"
#include "common/concurrency/event_cancellation.h"
#include "common/io/scoped_fd.h"
#include <sys/eventfd.h>
#include <spawn.h>
#include <sys/socket.h>
#include <fcntl.h>
#include "frameworks/gpu/memory/device_dma_session.h"
#include <poll.h>
#include <stop_token>
#include "backend/models/rfdetr/inference/prediction_delivery.h"
#include <signal.h>
#include <sys/syscall.h>
#include <chrono>
#include <spdlog/spdlog.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include "cli_output.h"
#include "cli_signal_scope.h"
#include "rfdetr_cli_options.h"
#include "spdmon/spdmon.hpp"
#include "backend/data/benchmark/benchmark_dataset_compiler.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/models/rfdetr/contract/cli.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/inference/evaluation.h"
#include "backend/models/rfdetr/inference/validate.h"
#include "backend/models/rfdetr/training/training_partition.h"
#include "backend/models/rfdetr/training/train.h"
#include "backend/models/rfdetr/training/checkpoint.h"
#include "common/system/runtime_paths.h"
#include "controller/services/training/train_command.h"
#include "controller/services/artifact_store.h"
#include "frameworks/reflection/reflected_descriptors.h"
import mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.prediction;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
import mmltk.common.logging.mmltk_logging;
/// Manage the shared GPU source session and each training rank's DMA lease.
namespace gpu = mmltk::frameworks::gpu;
/// Decode worker termination separately from DMA release status.
namespace process = mmltk::frameworks::process;
/// Prepare training splits and acquire benchmark sources through the dataset compiler.
namespace data = mmltk::backend::data;
/// Propagate CLI logging policy to model helpers and per-rank sinks.
namespace logging = mmltk::common::logging;
/// Use reflected option presence when resolving command defaults.
namespace reflection = mmltk::frameworks::reflection;
/// Dispatch native model operations using the RF-DETR command catalog.
namespace rfdetr = mmltk::backend::models::rfdetr;
/// Prepare encoder artifacts and serialize child training requests through controller services.
namespace services = mmltk::controller::services;

namespace mmltk::entrypoints::cli {
namespace {
/// Bring the RF-DETR argument bindings into the private dispatcher.
using namespace rfdetr_options;

/// Default an omitted benchmark destination to ./compiled. Local compilation requires both
/// directories and rejects benchmark cache or replacement settings.
void finalize_compile_request(CompileCliRequest& request) {
  if (request.benchmark_resolution != 0) {
    if (request.output_dir.empty())
      request.output_dir = "./compiled";
    return;
  }
  if (request.source_dir.empty() || request.output_dir.empty()) {
    throw std::runtime_error("rfdetr compile requires --source-dir and --output-dir");
  }
  if (!request.cache_dir.empty()) {
    throw std::runtime_error(
        "rfdetr compile --cache-dir requires "
        "--compile-benchmark-dataset");
  }
  if (request.overwrite) {
    throw std::runtime_error(
        "rfdetr compile --overwrite requires "
        "--compile-benchmark-dataset");
  }
}

/// Connect compilation and training to the process signal handlers.
using mmltk::entrypoints::cli::CliSignalScope;

/// Run a benchmark acquisition or compile local train and validation splits. Share progress across
/// Tensor13 splits and pass signal cancellation to each compiler.
void run_compile(const CompileCliRequest& request) {
  CliSignalScope signal_scope;
  const auto stop = mmltk::common::concurrency::CancellationObservation::Borrow(signal_scope);
  if (request.benchmark_resolution != 0) {
    data::BenchmarkCompilerConfig config;
    data::apply_compile_options(config, request);
    config.output_dir = request.output_dir;
    config.cache_dir = request.cache_dir;
    config.resolution = static_cast<std::uint32_t>(request.benchmark_resolution);
    config.num_workers = request.num_workers;
    config.overwrite = request.overwrite;
    config.cancel_requested = stop;
    config.progress = [](const data::BenchmarkCompileProgress& progress) {
      spdmon::ProgressBar::log(data::format_dataset_compile_tracks(progress.tracks));
      if (!progress.activity.empty())
        spdmon::ProgressBar::log(progress.activity);
      for (const auto& source : progress.sources)
        if (!source.activity.empty() || source.transfer || source.complete) {
          spdmon::ProgressBar::log(
              std::string(data::benchmark_source_label(source.source)) + " · " +
              data::format_benchmark_source_status(source, "Acquiring") + " · " +
              std::to_string(source.completed_bytes) + "/" +
              (source.byte_total_known ? std::to_string(source.total_bytes) : "?") + " bytes · " +
              std::to_string(source.completed_images) + "/" + std::to_string(source.total_images) +
              " images · " + std::to_string(source.invalidated_images) + " invalidated");
        }
    };
    if (logging::enabled(spdlog::level::trace)) {
      config.trace = [](const std::string_view event, const std::string_view fields) {
        if (fields.empty()) {
          return;
        }
        logging::log_if_enabled("rfdetr.benchmark", spdlog::level::trace, [&](auto& current) {
          current.trace("{{\"event\":\"{}\",\"fields\":{}}}", event, fields);
        });
      };
    }
    data::compile_benchmark_dataset(std::move(config));
    return;
  }
  data::CompilerConfig config;
  data::apply_compile_options(config, request);
  config.source_dir = request.source_dir.string();
  config.output_dir = request.output_dir.string();
  config.target_width = static_cast<std::uint32_t>(request.resolution);
  config.target_height = static_cast<std::uint32_t>(request.resolution);
  config.num_workers = request.num_workers;
  config.cuda_mask_batch_size = request.cuda_mask_batch_size;
  config.cuda_device_id = request.cuda_device_id;
  const auto plan = data::DatasetCompiler::prepare(std::move(config), {"train", "val"}, stop);
  const bool joint = plan.config.layout.format == data::CompileFormat::Tensor13;
  const auto group = joint ? plan.splits.size() : 1U;
  for (std::size_t split_index = 0; split_index < plan.splits.size(); split_index += group) {
    spdmon::ProgressBar bar(
        joint ? "compile train + val" : "compile " + plan.splits[split_index].split, 0U,
        joint ? "steps" : "img");
    CompileProgressOutput progress(bar, plan.splits[split_index].image_count,
                                   CompileProgressOutput::Order::TracksFirst);
    for (std::size_t i = 0; i < group; ++i)
      data::DatasetCompiler::compile(plan, split_index + i, &progress.telemetry(), stop);
    bar.close();
  }
}

/// Replace this process with the sibling ONNX inspector, preserving logging overrides.
/// @throws std::system_error if execv fails.
[[noreturn]] void exec_onnx_info_tool(const std::filesystem::path& model_path,
                                      const logging::CliOverrides& logging_options) {
  const auto tool = mmltk::common::system::runtime_paths::current_executable_path().parent_path() /
                    "mmltk-rfdetr-onnx-info";
  std::vector<std::string> arguments{tool.string(), model_path.string()};
  logging::append_logging_arguments(arguments, logging_options);
  const mmltk::frameworks::process::ArgvBuffer argv(std::move(arguments));
  ::execv(argv.program(), argv.data());
  const int error = errno;
  throw std::system_error(error, std::generic_category(), "failed to exec ONNX info helper");
}

/// Require a prediction destination. Consume image paths in order, deriving basenames and
/// zero-based IDs before model validation. An empty list selects compiled input.
void finalize_predict_request(PredictCliRequest& state) {
  if (state.request.output_path.empty())
    throw std::invalid_argument("rfdetr predict requires --output");
  state.request.image_inputs.clear();
  const auto count = state.image_paths.size();
  const auto source_kind = count == 0U ? rfdetr::PredictSourceKind::CompiledDataset
                                       : rfdetr::PredictSourceKind::ImageFiles;
  state.request.image_inputs.reserve(count);
  for (std::size_t index = 0U; index < count; ++index) {
    auto& path = state.image_paths[index];
    auto source_name = path.filename().string();
    state.request.image_inputs.push_back({
      .image_path = std::move(path),
      .source_name = std::move(source_name),
      .image_id = static_cast<std::int64_t>(index),
    });
  }
  decltype(state.image_paths){}.swap(state.image_paths);
  state.request.source_kind = source_kind;
  state.request = rfdetr::finalize_predict_request(std::move(state.request));
}

/// Decode an exclusive JSON request or mark explicit scalar recipe overrides before resolving
/// defaults. Reject simultaneous single-device and device-list selectors.
void apply_train_presence(ParsedTrain& parsed) {
  auto& [state, presence] = parsed;
  constexpr auto json_index = ParsedTrain::ordinal<kTrainOptions, &TrainCliRequest::request_json>;
  if (presence.test(json_index)) {
    for (std::size_t index = 0; index < kTrainOptions.size(); ++index)
      if (index != json_index && presence.test(index))
        throw std::invalid_argument(
            "--request-json is mutually exclusive with scalar train options");
    state.request = rfdetr::decode_train_request_json(state.request_json);
    return;
  }
  TrainRelation::VisitMembers([&]<class Entry>() {
    if (presence.test(recipe_ordinal<Entry>))
      TrainRelation::template set_override<Entry::destination>(state.request.recipe.overrides);
  });
  rfdetr::resolve_train_recipe(state.request.recipe);
  if (presence.test(kSingleDevice) && presence.test(kDeviceList)) {
    throw std::runtime_error("rfdetr train accepts only one of --device-id/--gpu or --device-ids");
  }
}

/// Supervise distributed training until every child exits. Keep process status, GPU lease release
/// and the first reported training failure distinct.
class DistributedTrainingProcess final {
public:
  /// Launch one child per worker partition, then reap the group. On cancellation allow a bounded
  /// drain before killing stragglers. On supervision exceptions kill and reap launched children
  /// before rethrowing.
  /// @param request Training settings that must resolve to at least two partitions.
  /// @param logging_options Overrides used to derive separate rank log files.
  /// @param sources Borrowed application session that grants each worker its DMA lease.
  /// @param cancellation Borrowed signal scope polled alongside rank and failure descriptors.
  /// @return Zero on success, 128 plus SIGTERM on clean cancellation, or a failure code.
  static int Run(TrainRequest request, const logging::CliOverrides& logging_options,
                 gpu::DeviceDmaSession& sources, const CliSignalScope& cancellation) {
    rfdetr::bind_training_workers(request);
    const auto& partitions = request.worker_plan;
    auto channels = rfdetr::training_worker_channels(request);
    const mmltk::frameworks::process::ArgvBuffer environment(
        rfdetr::training_rank_environment(request.transport));
    if (partitions.size() < 2U)
      throw std::logic_error("distributed training requires multiple partitions");
    const auto logging_config = logging::merge(logging::config_from_env("mmltk"), logging_options);
    auto pattern = (std::filesystem::temp_directory_path() / "mmltk-rfdetr-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
      throw std::system_error(errno, std::generic_category(), "create private training rendezvous");

    /// Keep the private rendezvous directory alive until child cleanup finishes.
    struct Rendezvous {
      /// Shared store path passed to every rank in this training session.
      std::filesystem::path file;

      /// Attempt to remove the store and then its parent without masking training errors.
      ~Rendezvous() {
        std::error_code error;
        std::filesystem::remove(file, error);
        std::filesystem::remove(file.parent_path(), error);
      }
    } directory{std::filesystem::path(pattern) / "session.store"};

    const auto& store = directory.file;
    std::vector<mmltk::common::io::ScopedFd> descriptors(partitions.size());
    int sockets[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets))
      throw std::system_error(errno, std::generic_category(), "create training failure channel");
    mmltk::common::io::ScopedFd reader(sockets[0]), sender(sockets[1]);
    const auto reports = 2 * partitions.size();
    std::vector<pollfd> events(reports + 2, {-1, POLLIN, 0});
    events[reports].fd = reader.get();
    events.back().fd = cancellation.descriptor();
    std::vector<pid_t> children;
    children.reserve(partitions.size());
    std::vector<gpu::DeviceDmaChild> controls;
    controls.reserve(partitions.size());
    try {
      for (const auto& partition : partitions) {
        const auto worker = rfdetr::training_rank_request(request, partition.rank, store);
        auto arguments = services::build_train_command_arguments(worker);
        auto worker_logging = logging_options;
        if (logging_config.enabled()) {
          // Rotating sinks belong to one process; ranks must not rotate or replace
          // one another's file when they start or reach the rotation limit.
          const auto base = logging_config.log_file.value_or(
              logging_config.log_dir.value_or(request.output_dir) / "mmltk.log");
          worker_logging.log_file =
              base.parent_path() / (base.stem().string() + ".rank-" +
                                    std::to_string(partition.rank) + base.extension().string());
        }
        logging::append_logging_arguments(arguments, worker_logging);
        arguments.insert(arguments.begin(),
                         mmltk::common::system::runtime_paths::current_executable_path().string());
        mmltk::common::io::ScopedFd report(::fcntl(sender.get(), F_DUPFD_CLOEXEC, 3));
        if (report.get() < 0)
          throw std::system_error(errno, std::generic_category(),
                                  "duplicate training result channel");
        auto control = sources.PrepareChild(arguments, std::move(channels.at(partition.rank)),
                                            std::move(report));
        const mmltk::frameworks::process::ArgvBuffer argv(std::move(arguments));
        posix_spawn_file_actions_t actions;
        int error = ::posix_spawn_file_actions_init(&actions);
        if (error)
          throw std::system_error(error, std::generic_category(), "initialize RF-DETR worker");
        const auto descriptor = control.descriptor();
        error = ::posix_spawn_file_actions_adddup2(&actions, descriptor, descriptor);
        pid_t pid{};
        if (!error)
          error = ::posix_spawn(&pid, argv.program(), &actions, nullptr, argv.data(),
                                environment.data());
        ::posix_spawn_file_actions_destroy(&actions);
        if (error)
          throw std::system_error(error, std::generic_category(), "start RF-DETR worker");
        children.push_back(pid);
        control.Attach(pid);
        controls.push_back(std::move(control));
        const int descriptor_fd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
        if (descriptor_fd < 0)
          throw std::system_error(errno, std::generic_category(), "monitor training worker");
        descriptors[partition.rank].reset(descriptor_fd);
        events[partition.rank].fd = descriptor_fd;
        events[partitions.size() + partition.rank].fd = controls.back().failure_fd();
      }

      /// Record both outcomes needed to distinguish clean cancellation from rank failure.
      struct RankExit final {
        /// Whether the worker released its DMA mappings, including details of any failed release.
        gpu::DeviceDmaRetirement retirement;
        /// Decoded exit code and signal from the reaped process.
        process::ChildExit child;
      };

      std::vector<RankExit> exits(children.size());
      int result = 0;
      bool cancelled = false;
      const auto failed = [&](const RankExit& terminal) {
        return !terminal.retirement.released ||
               (terminal.child.code &&
                !(cancelled && !terminal.child.signal && terminal.child.code == 128 + SIGTERM));
      };
      std::optional<rfdetr::TrainingFailure> retained;
      std::optional<std::size_t> first_unreleased;
      std::string failure;
      std::size_t remaining = children.size();
      std::optional<std::chrono::steady_clock::time_point> deadline;
      const auto stop = [&](int cause, bool aborting = false) {
        const auto limit =
            std::chrono::steady_clock::now() +
            (cancelled && !aborting ? services::kTrainRankStopGrace : std::chrono::seconds(3));
        if (result) {
          if (deadline && aborting)
            deadline = std::min(*deadline, limit);
          return;
        }
        result = cause;
        events.back().fd = -1;
        // Leave room for outer group reaping. Keep the short failure deadline
        // when a rank has aborted or a real communication error was observed.
        deadline = limit;
        if (!aborting)
          for (auto& control : controls)
            control.RequestStop();
      };
      while (remaining) {
        const auto timeout =
            deadline
                ? std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(
                                                   *deadline - std::chrono::steady_clock::now())
                                                   .count()))
                : -1;
        // CLEANUP-IGNORE: EINTR returns to this worker-group deadline loop; the tool child loop owns different cancellation and reaping.
        const int ready = ::poll(events.data(), events.size(), timeout);
        if (ready < 0 && errno == EINTR)
          continue;
        if (ready < 0)
          throw std::system_error(errno, std::generic_category(), "observe training workers");
        if (!ready) {
          for (auto pid : children)
            if (pid > 0)
              static_cast<void>(::kill(pid, SIGKILL));
          deadline.reset();
          continue;
        }
        if (!retained && events[reports].revents) {
          retained = rfdetr::receive_training_failure(reader.get());
          if (retained) {
            events[reports].fd = -1;
            // The originating rank has already entered the abort path. Allow
            // rank zero to persist the agreed failure while bounding sibling exit.
            stop(1, true);
          }
        }
        if (events.back().revents) {
          if (sources.parent_loss().stop_requested()) {
            failure = "training launcher lost the application owner";
            stop(1);
          } else {
            cancelled = !result;
            stop(128 + SIGTERM);
          }
        }
        for (std::size_t i = 0; i < children.size(); ++i) {
          auto& release = events[partitions.size() + i];
          if (children[i] > 0 && release.revents) {
            // A peer may exit first after this supervisor quarantines the shared pools.
            if (!first_unreleased)
              first_unreleased = i;
            release.fd = -1;
            stop(1, true);
          }
          if (children[i] <= 0 || !events[i].revents)
            continue;
          const int status = process::wait_child_process(children[i]);
          if (status < 0) {
            const int error = errno;
            if (error == ECHILD)
              children[i] = -1;
            throw std::system_error(error, std::generic_category(), "reap training worker");
          }
          children[i] = -1;
          release.fd = events[i].fd = -1;
          --remaining;
          auto& terminal = exits[i];
          terminal.retirement = controls[i].Retired();
          if (!terminal.retirement.released && !first_unreleased)
            first_unreleased = i;
          terminal.child = process::decode_child_exit(status);
          // A dying rank cannot necessarily report. Let the remaining ranks
          // send their agreed detail through the bounded drain in either order.
          if (failed(terminal))
            stop(terminal.child.code ? terminal.child.code : 1, true);
        }
      }
      if (!retained)
        retained = rfdetr::receive_training_failure(reader.get());
      std::string evidence;
      for (std::size_t i = 0; i < exits.size(); ++i) {
        const auto& terminal = exits[i];
        if (!failed(terminal))
          continue;
        if (!evidence.empty())
          evidence += ", ";
        evidence += "rank " + std::to_string(i);
        evidence += terminal.child.signal ? " signal " + std::to_string(terminal.child.signal)
                                          : " exit " + std::to_string(terminal.child.code);
        evidence += terminal.retirement.released ? " released" : " unreleased";
      }
      if (retained)
        failure = std::move(retained->detail);
      if (!evidence.empty()) {
        // Keep shared status separate from rank identities. One receipt and all
        // 16 exit records leave room for the first cause in the 800-byte field.
        if (first_unreleased)
          evidence += " | first failed release (" +
                      exits[*first_unreleased].retirement.DescribeFailure() + ")";
        if (!failure.empty())
          evidence += " | " + failure;
        failure = "training " + evidence;
      }
      if (!failure.empty())
        logging::report_fatal("training first cause", failure, std::nullopt, "rfdetr.cli");
      return retained || (cancelled && !failure.empty()) ? 1 : result;
    } catch (...) {
      for (auto pid : children)
        if (pid > 0)
          (void)::kill(pid, SIGKILL);
      for (auto pid : children)
        if (pid > 0)
          (void)process::wait_child_process(pid);
      throw;
    }
  }
};

/// Show option help or execute the selected model workflow. Training resolves its own session
/// after parsing and requires an inherited one for worker ranks.
/// @return The workflow exit status. Errors propagate to the RF-DETR handler.
int dispatch_command(const rfdetr::RfdetrCommandDescriptor& descriptor,
                     const std::span<const std::string_view> arguments, const bool help_requested,
                     const logging::CliOverrides& logging_options, gpu::DeviceDmaSession* sources) {
  if (!help_requested && !sources && descriptor.command != rfdetr::RfdetrCommand::Info &&
      descriptor.command != rfdetr::RfdetrCommand::Train)
    sources = &gpu::DeviceDmaSession::Application();
  const auto show_help = [&](const auto& options) {
    if (help_requested)
      std::puts(reflection::help("mmltk rfdetr " + std::string(descriptor.name) + " [options]",
                                 descriptor.description, options)
                    .c_str());
    return help_requested;
  };
  const auto execute = [&]<class Request, std::size_t N>(
                           const std::array<reflection::OptionDescriptor<Request>, N>& options,
                           auto run) {
    if (!show_help(options))
      run(reflection::parse_or_throw(arguments, options).request);
    return 0;
  };
  switch (descriptor.command) {
    case rfdetr::RfdetrCommand::Compile: {
      constexpr auto& options = kCompileOptions;
      if (show_help(options))
        return 0;
      auto parsed = parse_compile_layout<options>(arguments);
      finalize_compile_request(parsed.request);
      run_compile(parsed.request);
      return 0;
    }
    case rfdetr::RfdetrCommand::Info:
      return execute(kInfoOptions, [&](const auto& request) {
        if (static_cast<unsigned>(!request.onnx_path.empty()) +
                static_cast<unsigned>(!request.tensorrt_path.empty()) !=
            1U) {
          throw std::runtime_error(
              "rfdetr info requires exactly one of --onnx or "
              "--tensorrt");
        }
        if (!request.onnx_path.empty())
          exec_onnx_info_tool(request.onnx_path, logging_options);
        rfdetr::ModelArtifactRequest artifacts;
        artifacts.tensorrt_path = request.tensorrt_path;
        const rfdetr::ModelInfo info = rfdetr::inspect_tensorrt_model(artifacts, request.device_id);
        rfdetr::print_model_metadata(info, 0U, 0U, rfdetr::ValidationLogMode::Interactive);
      });
    case rfdetr::RfdetrCommand::BuildEngine:
      return execute(kBuildEngineOptions,
                     [](const auto& request) { rfdetr::build_tensorrt_engine(request); });
    case rfdetr::RfdetrCommand::ExportOnnx:
      return execute(kExportOnnxOptions, [](const auto& request) { rfdetr::export_onnx(request); });
    case rfdetr::RfdetrCommand::Predict:
      return execute(kPredictOptions, [](auto state) {
        finalize_predict_request(state);
        const auto result = rfdetr::run_prediction(state.request);
        rfdetr::print_prediction_summary(state.request, result);
      });
    case rfdetr::RfdetrCommand::Evaluate:
      return execute(kEvaluateOptions, [](auto request) {
        if (request.compiled_path.empty())
          throw std::runtime_error("rfdetr evaluate requires --compiled");
        request = rfdetr::finalize_evaluate_request(std::move(request));
        const auto result = rfdetr::run_evaluation(request);
        rfdetr::print_evaluation_summary(request, result);
      });
    case rfdetr::RfdetrCommand::Validate:
      return execute(kValidateOptions, [](auto request) {
        if (request.compiled_path.empty())
          throw std::runtime_error("rfdetr validate requires --compiled");
        request = rfdetr::finalize_validate_request(std::move(request));
        const auto result = rfdetr::run_validation(request);
        rfdetr::write_validation_report(request, result);
        rfdetr::print_validation_run_summary(request, result);
      });
    case rfdetr::RfdetrCommand::Train: {
      constexpr auto& options = kTrainOptions;
      if (show_help(options))
        return 0;
      CliSignalScope signals;
      auto parsed = reflection::parse_or_throw(arguments, options);
      apply_train_presence(parsed);
      auto request = rfdetr::finalize_train_request(std::move(parsed.request.request));
      if (!sources) {
        if (request.distributed_worker)
          throw std::invalid_argument("distributed worker requires its launching parent");
        sources = &gpu::DeviceDmaSession::Application();
      }
      const auto interrupt = [] {
        request_cli_cancel(SIGTERM);
      };
      std::stop_callback requested(sources->parent_stop(), interrupt);
      std::stop_callback lost(sources->parent_loss(), interrupt);
      const auto cancelled = [&] {
        if (sources->parent_loss().stop_requested())
          throw std::runtime_error("training lost the application owner");
        return 128 + SIGTERM;
      };
      try {
        if (request.from_scratch) {
          mmltk::common::concurrency::ScopedEventCancellation<services::ArtifactCancellationSource>
              cancellation(signals.token());
          services::prepare_train_encoder(request, services::ArtifactStore{}, cancellation.token());
        }
        if (!request.distributed_worker && signals.cancelled())
          return cancelled();
        if (!request.distributed_worker && request.device_ids.size() > 1U)
          return DistributedTrainingProcess::Run(request, logging_options, *sources, signals);
        const auto result = rfdetr::run_training(request, signals.token());
        rfdetr::print_training_summary(request, result);
        return 0;
      } catch (const services::ArtifactPreparationCancelled&) {
        return cancelled();
      } catch (const rfdetr::TrainingCancelled&) {
        return cancelled();
      }
    }
    case rfdetr::RfdetrCommand::NormalizeWeights:
      return execute(kNormalizeOptions, [](auto request) {
        if (request.input_path.empty() || request.output_path.empty()) {
          throw std::runtime_error("rfdetr normalize-weights requires --input and --output");
        }
        request.input_path = std::filesystem::absolute(request.input_path).lexically_normal();
        request.output_path = std::filesystem::absolute(request.output_path).lexically_normal();
        const auto checkpoint = rfdetr::normalize_checkpoint_to_native(
            request.input_path, request.output_path, request.class_layout_path);
        if (logging::enabled(spdlog::level::info)) {
          logging::info("rfdetr.cli", [&](auto& current) {
            current.info("rfdetr.normalize-weights: wrote {} tensors for preset={} to {}",
                         checkpoint.tensor_count(), checkpoint.metadata.preset_name,
                         request.output_path.string());
          });
        } else {
          std::printf("rfdetr.normalize-weights: wrote %zu tensors for preset=%s to %s\n",
                      checkpoint.tensor_count(), checkpoint.metadata.preset_name.c_str(),
                      request.output_path.c_str());
        }
      });
  }
  throw std::logic_error("RF-DETR command vocabulary is incomplete");
}

/// List model commands in catalog order on stdout without opening a GPU session.
void print_rfdetr_help() {
  std::fputs(
      "RF-DETR model tooling for compilation, inference, evaluation, and "
      "training\nUsage: mmltk rfdetr <command>\nCommands:",
      stdout);
  for (const auto& command : rfdetr::kRfdetrCommands)
    mmltk::entrypoints::cli::print_command_help_line(command.name, command.description);
  std::fputc('\n', stdout);
}
}  // namespace

int handle_rfdetr_cli(const std::span<const std::string_view> arguments,
                      const logging::CliOverrides& logging_options, bool help_requested,
                      gpu::DeviceDmaSession* sources) {
  if (arguments.empty() || help_token(arguments.front())) {
    print_rfdetr_help();
    return 0;
  }
  const auto* descriptor = rfdetr::parse_rfdetr_command(arguments.front());
  if (!descriptor) {
    logging::report_fatal("mmltk rfdetr unknown command", arguments.front());
    return 1;
  }
  try {
    return dispatch_command(*descriptor, arguments.subspan(1U), help_requested, logging_options,
                            sources);
  } catch (const rfdetr::TrainingPeerCancelled&) {
    // The session's rank-zero terminal owns the already-claimed first cause.
    return 1;
  } catch (const std::exception& error) {
    if (sources && sources->result_descriptor() >= 0)
      rfdetr::relay_training_failure(sources->result_descriptor(),
                                     {"", 0, 1, std::string(error.what()).substr(0, 65536)});
    else
      logging::report_fatal("mmltk rfdetr error", error.what(), std::nullopt, "rfdetr.cli");
  } catch (...) {
    if (sources && sources->result_descriptor() >= 0)
      rfdetr::relay_training_failure(sources->result_descriptor(),
                                     {"", 0, 1, "unknown training worker exception"});
    else
      logging::report_fatal("mmltk rfdetr error", "unknown exception", std::nullopt, "rfdetr.cli");
  }
  return 1;
}
}  // namespace mmltk::entrypoints::cli
