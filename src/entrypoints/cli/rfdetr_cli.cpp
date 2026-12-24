#include "src/frameworks/process/subprocess_utils.h"
#include "src/common/concurrency/event_cancellation.h"
#include "src/common/io/scoped_fd.h"
#include <sys/eventfd.h>
#include <spawn.h>
#include <sys/socket.h>
#include <fcntl.h>
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include <poll.h>
#include <stop_token>
#include <thread>
#include "tool_launch.h"
#include "src/backend/models/rfdetr/inference/prediction_delivery.h"
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <poll.h>
#include <chrono>
#include <cstdlib>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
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
#include "src/backend/data/benchmark/benchmark_dataset_compiler.h"
#include "src/backend/data/compiler/dataset_compiler.h"
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/models/rfdetr/contract/cli.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/model_state.h"
#include "src/backend/models/rfdetr/inference/evaluation.h"
#include "src/backend/models/rfdetr/inference/validate.h"
#include "src/backend/models/rfdetr/training/training_partition.h"
#include "src/backend/models/rfdetr/training/train.h"
#include "src/backend/models/rfdetr/training/checkpoint.h"
#include "src/common/system/runtime_paths.h"
#include "src/controller/services/training/train_command.h"
#include "src/controller/services/artifact_store.h"
#include "src/frameworks/reflection/reflected_descriptors.h"
import mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.prediction;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
import mmltk.common.logging.mmltk_logging;
namespace gpu = mmltk::frameworks::gpu;
namespace data = mmltk::backend::data;
namespace logging = mmltk::common::logging;
namespace reflection = mmltk::frameworks::reflection;
namespace rfdetr = mmltk::backend::models::rfdetr;
namespace services = mmltk::controller::services;
namespace mmltk::entrypoints::cli {
namespace {
using namespace rfdetr_options;
template <class Request, std::size_t Count>
void print_command_help(const rfdetr::RfdetrCommandDescriptor& command, const std::array<reflection::OptionDescriptor<Request>, Count>& options) {
 std::puts(reflection::help("mmltk rfdetr " + std::string(command.name) + " [options]", command.description, options).c_str());
}
template <class Request, class Options>
[[nodiscard]] Request parse_request(const std::span<const std::string_view> arguments, const Options& options) {
 auto parsed = reflection::parse<Request>(arguments, options);
 if (!parsed) throw parsed.error();
 return std::move(parsed->request);
}
void apply_train_presence(TrainCliRequest& state, const reflection::PresenceSet& presence);
[[nodiscard]] TrainCliRequest parse_train_request(const std::span<const std::string_view> arguments) {
 auto parsed = reflection::parse<TrainCliRequest>(arguments, kTrainOptions);
 if (!parsed) throw parsed.error();
 apply_train_presence(parsed->request, parsed->presence);
 return std::move(parsed->request);
}
void finalize_compile_request(CompileCliRequest& request) {
 if (request.benchmark_resolution != 0) {
  if (request.output_dir.empty()) request.output_dir = "./compiled";
  return;
 }
 if (request.source_dir.empty() || request.output_dir.empty()) { throw std::runtime_error("rfdetr compile requires --source-dir and --output-dir"); }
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
using mmltk::entrypoints::cli::CliSignalScope;
void run_compile(const CompileCliRequest& request) {
 CliSignalScope signal_scope;
 const auto stop = mmltk::common::concurrency::CancellationObservation::Borrow(signal_scope);
 if (request.benchmark_resolution != 0) {
  data::BenchmarkCompilerConfig config;
  config.layout = request.layout;
  config.output_dir = request.output_dir;
  config.cache_dir = request.cache_dir;
  config.resolution = static_cast<std::uint32_t>(request.benchmark_resolution);
  config.num_workers = request.num_workers;
  config.overwrite = request.overwrite;
  config.perceptual_downscale = request.perceptual_downscale;
  config.resize_mode = request.resize_mode;
  config.resize_method = request.resize_method;
  config.cancel_requested = stop;
  config.progress = [](const data::BenchmarkCompileProgress& progress) {
   spdmon::ProgressBar::log(data::format_dataset_compile_tracks(progress.tracks));
   if (!progress.activity.empty()) spdmon::ProgressBar::log(progress.activity);
   for (const auto& source : progress.sources)
    if (!source.activity.empty() || source.transfer || source.complete) {
     spdmon::ProgressBar::log(std::string(data::benchmark_source_label(source.source)) + " · " + data::format_benchmark_source_status(source, "Acquiring") + " · " +
                              std::to_string(source.completed_bytes) + "/" + (source.byte_total_known ? std::to_string(source.total_bytes) : "?") + " bytes · " +
                              std::to_string(source.completed_images) + "/" + std::to_string(source.total_images) + " images · " + std::to_string(source.invalidated_images) + " invalidated");
    }
  };
  if (logging::enabled(spdlog::level::trace)) {
   config.trace = [](const std::string_view event, const std::string_view fields) {
    if (fields.empty()) { return; }
    logging::log_if_enabled("rfdetr.benchmark", spdlog::level::trace, [&](auto& current) { current.trace("{{\"event\":\"{}\",\"fields\":{}}}", event, fields); });
   };
  }
  data::compile_benchmark_dataset(std::move(config));
  return;
 }
 data::CompilerConfig config;
 config.layout = request.layout;
 config.perceptual_downscale = request.perceptual_downscale;
 config.resize_mode = request.resize_mode;
 config.resize_method = request.resize_method;
 config.source_dir = request.source_dir.string();
 config.output_dir = request.output_dir.string();
 config.target_width = static_cast<std::uint32_t>(request.resolution);
 config.target_height = static_cast<std::uint32_t>(request.resolution);
 config.num_workers = request.num_workers;
 config.cuda_mask_batch_size = request.cuda_mask_batch_size;
 config.cuda_device_id = request.cuda_device_id;
 const auto plan = data::DatasetCompiler::prepare(config, {"train", "val"}, stop);
 const bool joint = plan.config.layout.format == data::CompileFormat::Tensor13;
 const auto group = joint ? plan.splits.size() : 1U;
 for (std::size_t split_index = 0; split_index < plan.splits.size(); split_index += group) {
  std::size_t completed = 0U;
  spdmon::ProgressBar bar(joint ? "compile train + val" : "compile " + plan.splits[split_index].split, 0U, joint ? "steps" : "img");
  struct ProgressState final {
   std::size_t* completed;
   spdmon::ProgressBar* bar;
  } state{&completed, &bar};
  data::CompileTelemetry telemetry{plan.splits[split_index].image_count, {.context = &state, .report = [](void* context, const data::CompileProgress& progress) noexcept {
   auto& progress_state = *static_cast<ProgressState*>(context);
   progress_state.bar->set_total(progress.total);
   progress_state.bar->set_postfix(data::format_dataset_compile_tracks(progress.tracks));
   if (progress.done > *progress_state.completed) {
    progress_state.bar->add(progress.done - *progress_state.completed);
    *progress_state.completed = progress.done;
   }
  }}};
  for (std::size_t i = 0; i < group; ++i) data::DatasetCompiler::compile(plan, split_index + i, &telemetry, stop);
  bar.close();
 }
}
void append_logging_arguments(std::vector<std::string>& arguments, const logging::CliOverrides& logging_options) {
 if (logging_options.level) {
  const auto level_name = spdlog::level::to_string_view(*logging_options.level);
  arguments.push_back("--log-level=" + std::string(level_name.data(), level_name.size()));
 }
 if (logging_options.log_file) arguments.push_back("--log-file=" + logging_options.log_file->string());
 if (logging_options.log_dir) arguments.push_back("--log-dir=" + logging_options.log_dir->string());
}
[[noreturn]] void exec_onnx_info_tool(const std::filesystem::path& model_path, const logging::CliOverrides& logging_options) {
 const auto tool = mmltk::entrypoints::cli::resolve_sibling_tool_path("mmltk-rfdetr-onnx-info").string();
 std::vector<std::string> arguments{tool, model_path.string()};
 append_logging_arguments(arguments, logging_options);
 auto argv = mmltk::entrypoints::cli::make_exec_argv(arguments);
 ::execv(argv.front(), argv.data());
 throw std::system_error(errno, std::generic_category(), "failed to exec ONNX info helper");
}
void finalize_predict_request(PredictCliRequest& state) {
 if (state.request.output_path.empty()) throw std::invalid_argument("rfdetr predict requires --output");
 state.request.image_inputs.clear();
 const auto count = state.image_paths.size();
 const auto source_kind = count == 0U ? rfdetr::PredictSourceKind::CompiledDataset : rfdetr::PredictSourceKind::ImageFiles;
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
void apply_train_presence(TrainCliRequest& state, const reflection::PresenceSet& presence) {
 constexpr auto json_index = reflection::unique_descriptor_index(kTrainOptions, reflection::accessor_member_identity<TrainCliRequest, &TrainCliRequest::request_json>());
 if (presence.test(json_index)) {
  for (std::size_t index = 0; index < kTrainOptions.size(); ++index)
   if (index != json_index && presence.test(index)) throw std::invalid_argument("--request-json is mutually exclusive with scalar train options");
  state.request = rfdetr::decode_train_request_json(state.request_json);
  return;
 }
 using Relation = reflection::catalog_provider_relation<TrainRecipeCatalog>;
 constexpr auto selector = Recipe::path<&TrainRecipeSettings::optimizer>;
 Relation::VisitMembers([&]<class Entry>() {
  constexpr auto destination = reflection::rebase_member_path<TrainCliRequest, TrainRecipeSettings>(selector, Entry::destination);
  constexpr auto index = reflection::unique_descriptor_index(kTrainOptions, reflection::accessor_member_identity<TrainCliRequest, destination>());
  if (presence.test(index)) Relation::template set_override<Entry::destination>(state.request.recipe.overrides);
 });
 rfdetr::resolve_train_recipe(state.request.recipe);
 constexpr auto device_id = Train::path<&TrainRequest::device_id>;
 constexpr auto device_ids = Train::path<&TrainRequest::device_ids>;
 constexpr auto device_id_index = reflection::unique_descriptor_index(kTrainOptions, reflection::accessor_member_identity<TrainCliRequest, device_id>());
 constexpr auto device_ids_index = reflection::unique_descriptor_index(kTrainOptions, reflection::accessor_member_identity<TrainCliRequest, device_ids>());
 if (presence.test(device_id_index) && presence.test(device_ids_index)) { throw std::runtime_error("rfdetr train accepts only one of --device-id/--gpu or --device-ids"); }
}
class DistributedTrainingProcess final {
public:
 static int Run(TrainRequest request, const logging::CliOverrides& logging_options, gpu::DeviceDmaSession& sources) {
  CliSignalScope cancellation;
  std::stop_callback lost(sources.parent_loss(), [] { request_cli_cancel(SIGTERM); });
  rfdetr::bind_training_workers(request);
  const auto& partitions = request.worker_plan;
  auto channels = rfdetr::training_worker_channels(request);
  const mmltk::frameworks::process::ArgvBuffer environment(rfdetr::training_rank_environment(request.transport));
  if (partitions.size() < 2U) throw std::logic_error("distributed training requires multiple partitions");
  const auto logging_config = logging::merge(logging::config_from_env("mmltk"), logging_options);
  auto pattern = (std::filesystem::temp_directory_path() / "mmltk-rfdetr-XXXXXX").string();
  if (!::mkdtemp(pattern.data())) throw std::system_error(errno, std::generic_category(), "create private training rendezvous");
  struct Rendezvous {
   std::filesystem::path file;
   ~Rendezvous() {
    std::error_code error;
    std::filesystem::remove(file, error);
    std::filesystem::remove(file.parent_path(), error);
   }
  } directory{std::filesystem::path(pattern) / "session.store"};
  const auto& store = directory.file;
  std::vector<mmltk::common::io::ScopedFd> descriptors(partitions.size());
  int sockets[2];
  if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets)) throw std::system_error(errno, std::generic_category(), "create training failure channel");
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
     const auto base = logging_config.log_file.value_or(logging_config.log_dir.value_or(request.output_dir) / "mmltk.log");
     worker_logging.log_file = base.parent_path() / (base.stem().string() + ".rank-" + std::to_string(partition.rank) + base.extension().string());
    }
    append_logging_arguments(arguments, worker_logging);
    arguments.insert(arguments.begin(), mmltk::common::system::runtime_paths::current_executable_path().string());
    mmltk::common::io::ScopedFd report(::fcntl(sender.get(), F_DUPFD_CLOEXEC, 3));
    if (report.get() < 0) throw std::system_error(errno, std::generic_category(), "duplicate training result channel");
    auto control = sources.PrepareChild(arguments, std::move(channels.at(partition.rank)), std::move(report));
    const mmltk::frameworks::process::ArgvBuffer argv(std::move(arguments));
    posix_spawn_file_actions_t actions;
    int error = ::posix_spawn_file_actions_init(&actions);
    if (error) throw std::system_error(error, std::generic_category(), "initialize RF-DETR worker");
    const auto descriptor = control.descriptor();
    error = ::posix_spawn_file_actions_adddup2(&actions, descriptor, descriptor);
    pid_t pid{};
    if (!error) error = ::posix_spawn(&pid, argv.program(), &actions, nullptr, argv.data(), environment.data());
    ::posix_spawn_file_actions_destroy(&actions);
    if (error) throw std::system_error(error, std::generic_category(), "start RF-DETR worker");
    children.push_back(pid);
    control.Attach(pid);
    controls.push_back(std::move(control));
    const int descriptor_fd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (descriptor_fd < 0) throw std::system_error(errno, std::generic_category(), "monitor training worker");
    descriptors[partition.rank].reset(descriptor_fd);
    events[partition.rank].fd = descriptor_fd;
    events[partitions.size() + partition.rank].fd = controls.back().failure_fd();
   }
   struct RankExit final {
    bool term_sent{}, kill_sent{}, retired{};
    int signal{}, code{};
    bool induced() const noexcept { return (signal == SIGTERM && term_sent) || (signal == SIGKILL && kill_sent); }
   };
   std::vector<RankExit> exits(children.size());
   const auto terminate = [&](int signal) {
    for (std::size_t i = 0; i < children.size(); ++i) {
     // A pidfd already ready in this poll belongs to an independent exit.
     if (children[i] <= 0 || events[i].revents || ::kill(children[i], signal) != 0) continue;
     (signal == SIGTERM ? exits[i].term_sent : exits[i].kill_sent) = true;
    }
   };
   int result = 0;
   bool cancelled = false;
   std::optional<rfdetr::TrainingFailure> retained;
   std::string failure;
   std::size_t remaining = children.size();
   std::optional<std::chrono::steady_clock::time_point> deadline;
   const auto stop = [&](int cause, bool aborting = false) {
    if (result) return;
    result = cause;
    events.back().fd = -1;
    // Leave room to reap and drain before the outer controller's default
    // five-second group escalation, even if progress exposed the cause first.
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    if (!aborting) terminate(SIGTERM);
   };
   while (remaining) {
    const auto timeout = deadline ? std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now()).count())) : -1;
    // CLEANUP-IGNORE: EINTR returns to this worker-group deadline loop; the tool child loop owns different cancellation and reaping.
    const int ready = ::poll(events.data(), events.size(), timeout);
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) throw std::system_error(errno, std::generic_category(), "observe training workers");
    if (!ready) {
     terminate(SIGKILL);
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
      release.fd = -1;
      if (!result) {
       failure = "training rank " + std::to_string(i) + " lost source control or failed to retire";
       stop(1, true);
      }
     }
     if (children[i] <= 0 || !events[i].revents) continue;
     int status{};
     pid_t done;
     do { done = ::waitpid(children[i], &status, 0); } while (done < 0 && errno == EINTR);
     if (done < 0) throw std::system_error(errno, std::generic_category(), "reap training worker");
     children[i] = -1;
     release.fd = events[i].fd = -1;
     --remaining;
     auto& terminal = exits[i];
     terminal.retired = controls[i].Retired();
     terminal.signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
     terminal.code = terminal.signal ? 128 + terminal.signal : WEXITSTATUS(status);
     // A dying rank cannot necessarily report. Let the remaining ranks
     // send their agreed detail through the bounded drain in either order.
     if (terminal.code || !terminal.retired) stop(terminal.code ? terminal.code : 1, true);
    }
   }
   if (!retained) retained = rfdetr::receive_training_failure(reader.get());
   std::string evidence;
   bool unexpected_signal = false;
   for (std::size_t i = 0; i < exits.size(); ++i) {
    const auto& terminal = exits[i];
    if (terminal.induced() || (!terminal.code && terminal.retired)) continue;
    unexpected_signal |= terminal.signal != 0;
    if (!evidence.empty()) evidence += ", ";
    evidence += "rank " + std::to_string(i);
    evidence += terminal.signal ? " signal " + std::to_string(terminal.signal) : " exit " + std::to_string(terminal.code);
    evidence += terminal.retired ? " released" : " unreleased";
   }
   if (cancelled && !unexpected_signal) return 128 + SIGTERM;
   if (retained) failure = std::move(retained->detail);
   if (!evidence.empty()) {
    // At most 16 compact rank records leave room for the original detail
    // within report_fatal's 800-byte field, even with every release missing.
    if (!failure.empty()) evidence += " | " + failure;
    failure = "training " + evidence;
   }
   if (!failure.empty()) logging::report_fatal("training first cause", failure, std::nullopt, "rfdetr.cli");
   return retained ? 1 : result;
  } catch (...) {
   for (auto pid : children)
    if (pid > 0) (void)::kill(pid, SIGKILL);
   for (auto pid : children)
    if (pid > 0)
     while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
   throw;
  }
 }
};
int dispatch_command(const rfdetr::RfdetrCommandDescriptor& descriptor, const std::span<const std::string_view> arguments, const bool help_requested, const logging::CliOverrides& logging_options,
 gpu::DeviceDmaSession* sources) {
 if (!help_requested && !sources && descriptor.command != rfdetr::RfdetrCommand::Info && descriptor.command != rfdetr::RfdetrCommand::Train) sources = &gpu::DeviceDmaSession::Application();
 switch (descriptor.command) {
  case rfdetr::RfdetrCommand::Compile: {
   if (help_requested) {
    print_command_help(descriptor, kCompileOptions);
    return 0;
   }
   auto parsed = parse_compile_layout<CompileCliRequest, kCompileOptions>(arguments);
   finalize_compile_request(parsed.request);
   run_compile(parsed.request);
   return 0;
  }
  case rfdetr::RfdetrCommand::Info: {
   if (help_requested) {
    print_command_help(descriptor, kInfoOptions);
    return 0;
   }
   const auto request = parse_request<InfoCliRequest>(arguments, kInfoOptions);
   if (static_cast<unsigned>(!request.onnx_path.empty()) + static_cast<unsigned>(!request.tensorrt_path.empty()) != 1U) {
    throw std::runtime_error(
     "rfdetr info requires exactly one of --onnx or "
     "--tensorrt");
   }
   if (!request.onnx_path.empty()) exec_onnx_info_tool(request.onnx_path, logging_options);
   rfdetr::ModelArtifactRequest artifacts;
   artifacts.tensorrt_path = request.tensorrt_path;
   const rfdetr::ModelInfo info = rfdetr::inspect_tensorrt_model(artifacts, request.device_id);
   rfdetr::print_model_metadata(info, 0U, 0U, rfdetr::ValidationLogMode::Interactive);
   return 0;
  }
  case rfdetr::RfdetrCommand::BuildEngine: {
   if (help_requested) {
    print_command_help(descriptor, kBuildEngineOptions);
    return 0;
   }
   const auto request = parse_request<BuildEngineRequest>(arguments, kBuildEngineOptions);
   rfdetr::build_tensorrt_engine(request);
   return 0;
  }
  case rfdetr::RfdetrCommand::ExportOnnx: {
   if (help_requested) {
    print_command_help(descriptor, kExportOnnxOptions);
    return 0;
   }
   const auto request = parse_request<ExportOnnxRequest>(arguments, kExportOnnxOptions);
   rfdetr::export_onnx(request);
   return 0;
  }
  case rfdetr::RfdetrCommand::Predict: {
   if (help_requested) {
    print_command_help(descriptor, kPredictOptions);
    return 0;
   }
   auto state = parse_request<PredictCliRequest>(arguments, kPredictOptions);
   finalize_predict_request(state);
   const auto result = rfdetr::run_prediction(state.request);
   rfdetr::print_prediction_summary(state.request, result);
   return 0;
  }
  case rfdetr::RfdetrCommand::Evaluate: {
   if (help_requested) {
    print_command_help(descriptor, kEvaluateOptions);
    return 0;
   }
   auto request = parse_request<EvaluateRequest>(arguments, kEvaluateOptions);
   if (request.compiled_path.empty()) throw std::runtime_error("rfdetr evaluate requires --compiled");
   request = rfdetr::finalize_evaluate_request(std::move(request));
   const auto result = rfdetr::run_evaluation(request);
   rfdetr::print_evaluation_summary(request, result);
   return 0;
  }
  case rfdetr::RfdetrCommand::Validate: {
   if (help_requested) {
    print_command_help(descriptor, kValidateOptions);
    return 0;
   }
   auto request = parse_request<ValidateRequest>(arguments, kValidateOptions);
   if (request.compiled_path.empty()) throw std::runtime_error("rfdetr validate requires --compiled");
   request = rfdetr::finalize_validate_request(std::move(request));
   const auto result = rfdetr::run_validation(request);
   rfdetr::write_validation_report(request, result);
   rfdetr::print_validation_run_summary(request, result);
   return 0;
  }
  case rfdetr::RfdetrCommand::Train: {
   if (help_requested) {
    print_command_help(descriptor, kTrainOptions);
    return 0;
   }
   auto state = parse_train_request(arguments);
   auto request = rfdetr::finalize_train_request(std::move(state.request));
   if (!sources) {
    if (request.distributed_worker) throw std::invalid_argument("distributed worker requires its launching parent");
    sources = &gpu::DeviceDmaSession::Application();
   }
   if (request.from_scratch) {
    auto cancellation = services::ArtifactCancellationSource::Mint();
    CliSignalScope signals(cancellation.second.descriptor());
    services::prepare_train_encoder(request, services::ArtifactStore{}, cancellation.second);
   }
   if (!request.distributed_worker && request.device_ids.size() > 1U) { return DistributedTrainingProcess::Run(request, logging_options, *sources); }
   std::optional<CliSignalScope> deployment_signals;
   const auto result = rfdetr::run_training(request, [&] { return deployment_signals.emplace().token(); });
   rfdetr::print_training_summary(request, result);
   return 0;
  }
  case rfdetr::RfdetrCommand::NormalizeWeights: {
   if (help_requested) {
    print_command_help(descriptor, kNormalizeOptions);
    return 0;
   }
   auto request = parse_request<NormalizeWeightsRequest>(arguments, kNormalizeOptions);
   if (request.input_path.empty() || request.output_path.empty()) { throw std::runtime_error("rfdetr normalize-weights requires --input and --output"); }
   request.input_path = std::filesystem::absolute(request.input_path).lexically_normal();
   request.output_path = std::filesystem::absolute(request.output_path).lexically_normal();
   const auto checkpoint = rfdetr::normalize_checkpoint_to_native(request.input_path, request.output_path, request.class_layout_path);
   if (logging::enabled(spdlog::level::info)) {
    logging::info("rfdetr.cli",
     [&](auto& current) { current.info("rfdetr.normalize-weights: wrote {} tensors for preset={} to {}", checkpoint.tensor_count(), checkpoint.metadata.preset_name, request.output_path.string()); });
   } else {
    std::printf("rfdetr.normalize-weights: wrote %zu tensors for preset=%s to %s\n", checkpoint.tensor_count(), checkpoint.metadata.preset_name.c_str(), request.output_path.c_str());
   }
   return 0;
  }
 }
 throw std::logic_error("RF-DETR command vocabulary is incomplete");
}
void print_rfdetr_help() {
 std::fputs(
  "RF-DETR model tooling for compilation, inference, evaluation, and "
  "training\nUsage: mmltk rfdetr <command>\nCommands:",
  stdout);
 for (const auto& command : rfdetr::kRfdetrCommands) mmltk::entrypoints::cli::print_command_help_line(command.name, command.description);
 std::fputc('\n', stdout);
}
}  // namespace
int handle_rfdetr_cli(const std::span<const std::string_view> arguments, const logging::CliOverrides& logging_options, gpu::DeviceDmaSession* sources) {
 if (arguments.empty() || arguments.front() == "--help" || arguments.front() == "-h") {
  print_rfdetr_help();
  return 0;
 }
 const auto command = rfdetr::parse_rfdetr_command(arguments.front());
 if (!command) {
  logging::report_fatal("mmltk rfdetr unknown command", arguments.front());
  return 1;
 }
 const auto* descriptor = rfdetr::rfdetr_command_descriptor(*command);
 if (descriptor == nullptr) throw std::logic_error("RF-DETR command descriptor is missing");
 const auto command_arguments = arguments.subspan(1U);
 const bool help_requested =
  std::ranges::find(command_arguments, std::string_view{"--help"}) != command_arguments.end() || std::ranges::find(command_arguments, std::string_view{"-h"}) != command_arguments.end();
 try {
  return dispatch_command(*descriptor, command_arguments, help_requested, logging_options, sources);
 } catch (const rfdetr::TrainingPeerCancelled&) {
  // The session's rank-zero terminal owns the already-claimed first cause.
  return 1;
 } catch (const std::exception& error) {
  if (sources && sources->result_descriptor() >= 0)
   rfdetr::relay_training_failure(sources->result_descriptor(), {"", 0, 1, std::string(error.what()).substr(0, 65536)});
  else
   logging::report_fatal("mmltk rfdetr error", error.what(), std::nullopt, "rfdetr.cli");
 } catch (...) {
  if (sources && sources->result_descriptor() >= 0)
   rfdetr::relay_training_failure(sources->result_descriptor(), {"", 0, 1, "unknown training worker exception"});
  else
   logging::report_fatal("mmltk rfdetr error", "unknown exception", std::nullopt, "rfdetr.cli");
 }
 return 1;
}
}  // namespace mmltk::entrypoints::cli
