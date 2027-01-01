#include <algorithm>
#include "common/types/container_utils.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include "frameworks/gpu/memory/device_dma_session.h"
#include <span>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "cli_output.h"
#include "cli_signal_scope.h"
#include "backend/data/compiled/compiled_migration.h"
#include "backend/data/compiled/compiled_projection.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/data/compiled/compiled_object_manifest.h"
#include "cli_options.h"
#include "spdmon/spdmon.hpp"
#include "backend/data/compiled/compiled_file_utils.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/imaging/explore/compiled_explore_export.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/data/compiled/compiled_tensor_format.h"
#include "backend/data/loading/compiled_slice.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/compiled_transfer.h"
#include "common/types/cancellation_observation.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include <cstddef>
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <cuda_runtime.h>
#include <limits>
#if MMLTK_BUILD_RFDETR_NATIVE
#include "backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#endif
import mmltk.common.logging.mmltk_logging;
#include "common/system/execution_policy.h"
#include "frameworks/reflection/reflected_descriptors.h"

/// Access the application DMA session and the benchmark's CUDA consumer stream.
namespace gpu = mmltk::frameworks::gpu;
/// Use the compiled dataset readers, compiler and migration services from root handlers.
namespace data = mmltk::backend::data;
/// Keep process logging overrides separate from command arguments.
namespace logging = mmltk::common::logging;
/// Use the same option descriptors for argument validation and help.
namespace reflection = mmltk::frameworks::reflection;
/// Apply process placement before launching command workers.
namespace common_system = mmltk::common::system;

#if MMLTK_BUILD_RFDETR_NATIVE
namespace mmltk::entrypoints::cli {
/// Dispatch the arguments after the RF-DETR prefix. Workers relay failures through the borrowed
/// session when it has a result channel.
/// @param arguments Subcommand and options left after removing process flags.
/// @param logging_options Overrides to forward to child processes.
/// @param help_requested Show help without executing the selected task.
/// @param sources Inherited DMA session, or null for standalone dispatch.
/// @return The command exit status, or one for an unknown command or unhandled failure.
int handle_rfdetr_cli(std::span<const std::string_view> arguments,
                      const logging::CliOverrides& logging_options, bool help_requested,
                      gpu::DeviceDmaSession* sources);
}  // namespace mmltk::entrypoints::cli
#endif

namespace {
/// Use request types and descriptors for the top-level dataset commands.
using namespace mmltk::entrypoints::cli::root_options;

/// Prepare and compile just the requested split, observing termination signals during both steps.
/// Report elapsed wall time in seconds.
void run_compile(const data::CompilerConfig& config) {
  const auto started = std::chrono::steady_clock::now();
  spdmon::ProgressBar bar("compile", 0U, "img");
  bar.set_postfix("scanning");
  mmltk::entrypoints::cli::CliSignalScope signals;
  const auto stop = mmltk::common::concurrency::CancellationObservation::Borrow(signals);
  const data::DatasetCompilePlan plan =
      data::DatasetCompiler::prepare(config, {config.split}, stop);
  /// Adapt the compiler's telemetry stream to the single-split progress display.
  using mmltk::entrypoints::cli::CompileProgressOutput;
  CompileProgressOutput progress(bar, plan.splits[0].image_count,
                                 CompileProgressOutput::Order::CountsFirst);
  data::DatasetCompiler::compile(plan, 0U, &progress.telemetry(), stop);
  bar.close();
  const auto finished = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(finished - started).count();
  if (logging::enabled(spdlog::level::info)) {
    logging::info([&](auto& current) { current.info("compile: done in {:.1f} seconds", seconds); });
  } else {
    std::printf("compile: done in %.1f seconds\n", seconds);
  }
}

/// Print split geometry and class metadata to stdout. For projected splits, open the referenced
/// pixel object to report its origin.
void run_info(const InfoCommandRequest& request) {
  const auto& compiled_path = request.compiled_path;
  data::CompiledFile selected(compiled_path);
  const auto header = selected.header();
  if (const auto& tensor = selected.object()) {
    const auto& metadata = tensor->manifest().control;
    std::printf("Tensor v%u · %s · generation %llu · %u shards · %llu bytes\n", metadata.version,
                data::tensor::uuid_text(metadata.object).c_str(),
                static_cast<unsigned long long>(metadata.generation), metadata.shards,
                static_cast<unsigned long long>(metadata.object_bytes));
  } else if (header.version == data::kProjectionVersion) {
    const auto split = data::CompiledDataset::open(std::move(selected));
    std::printf("Projected v%u from %s\n", header.version, split.pixel_object()->path().c_str());
    std::printf("Instances: %zu · mask runs: %zu · stored bytes: %llu\n", split.label_count(),
                split.run_count(), static_cast<unsigned long long>(header.total_file_size));
  }
  std::printf("File: %s\n", compiled_path.c_str());
  std::printf("Images: %u\n", header.num_images);
  std::printf("Size: %ux%u\n", header.image_width, header.image_height);
  std::printf("Stride: %zu bytes/image (%.2f KB)\n", static_cast<std::size_t>(header.image_stride),
              static_cast<double>(header.image_stride) / 1024.0);
  std::printf("Classes: %u\n", header.num_classes);
  std::printf("Maximum instances per image: %u\n", header.max_instances_per_image);
  std::printf("Maximum label payload per image: %u bytes\n", header.max_label_bytes);
  for (std::uint32_t index = 0U; index < header.num_classes; ++index)
    std::printf("  [%u] %s\n", index, header.class_names[index].data());
  std::printf("Batches (bs=1): %u\n", header.num_images);
}

/// Measure shuffled loader throughput through GPU consumption and synchronization. Timings are per
/// epoch and transfer counters accumulate across epochs. Cancelled reads and missing DMA backing
/// propagate to the caller.
void run_bench(const BenchCommandRequest& request) {
  mmltk::entrypoints::cli::CliSignalScope signals;
  data::DatasetLoader::Config config;
  config.stop = signals.token();
  config.loading = request;
  config.compiled_path = request.compiled_path;
  config.batch_size = request.batch_size;
  config.device_id = request.device_id;
  config.shuffle = true;
  data::CompiledTransferWindow transfers;
  data::DatasetLoader loader(config);
  auto* pool = gpu::DeviceDmaSession::Application().Find(config.device_id);
  if (!pool)
    throw std::runtime_error("benchmark source backing unavailable");
  pool->context().Bind();
  const auto count = std::min(config.batch_size, loader.num_images());
  if (!count || !loader.image_stride() ||
      count > std::numeric_limits<std::size_t>::max() / loader.image_stride())
    throw std::invalid_argument("invalid benchmark output extent");
  const auto bytes = count * loader.image_stride();
  float* destination = nullptr;
  gpu::ensure_cuda_ok(cudaMalloc(&destination, bytes), "allocate benchmark consumer output");
  std::unique_ptr<float, decltype(&cudaFree)> output(destination, &cudaFree);
  gpu::ImageStream consumer(pool->context());
  const auto native = reinterpret_cast<cudaStream_t>(consumer.native_handle());
#if MMLTK_BUILD_RFDETR_NATIVE
  constexpr const char* workload = "loader+transfer+FP32 model normalization";
#else
  constexpr const char* workload = "loader+transfer+retained D2D output";
#endif
  std::printf(
      "workload=%s requested=%s actual=%s final_output_bytes=%zu pool_epoch=%llu reason=%s\n",
      workload, std::string(reflection::enum_name(request.source_transfer)).c_str(),
      std::string(reflection::enum_name(loader.reader().actual())).c_str(), bytes,
      static_cast<unsigned long long>(loader.reader().backing().epoch),
      loader.reader().reason().c_str());
  std::printf("Benchmarking: %zu images, batch=%zu, stride=%zu, epochs=%d, gpu=%d\n",
              loader.num_images(), config.batch_size, loader.image_stride(), request.epochs,
              config.device_id);
  for (int epoch = 0; epoch < request.epochs; ++epoch) {
    const auto started = std::chrono::steady_clock::now();
    if (config.stop.stop_requested())
      throw data::ReadCancelled();
    loader.begin_epoch();
    data::Batch batch{};
    std::size_t total = 0U;
    while (loader.next_batch(batch, config.stop)) {
      loader.handoff_batch(batch, native);
      const auto consume = [&](std::size_t row, const data::CompiledSlice& slice) {
        auto* target = destination + row * loader.image_stride() / sizeof(float);
        const auto* source = batch.device_images
                                 ? batch.device_images + row * loader.image_stride() / sizeof(float)
                                 : nullptr;
#if MMLTK_BUILD_RFDETR_NATIVE
        /// Include the model's FP32 input normalization in native benchmark timings.
        namespace model = mmltk::backend::models::rfdetr;
        model::normalize_gpu_batch(source, target, 1, 1, loader.image_height(),
                                   loader.image_width(), model::GpuPreprocessOutputType::Float32,
                                   native, slice);
#else
        if (source)
          gpu::ensure_cuda_ok(cudaMemcpyAsync(target, source, loader.image_stride(),
                                              cudaMemcpyDeviceToDevice, native),
                              "benchmark retained output");
        else
          data::CompiledSourceReader::copy_output(
              slice, {target, loader.image_stride() / sizeof(float)}, native);
#endif
      };
      try {
        if (batch.ranges)
          batch.ranges->images({batch.image_indices, batch.num_images}, native, consume,
                               batch.stop);
        else
          for (std::size_t row = 0; row < batch.num_images; ++row)
            consume(row, {});
      } catch (...) {
        auto primary = std::current_exception();
        try {
          loader.release_batch(batch, native);
        } catch (...) {
        }
        std::rethrow_exception(primary);
      }
      total += batch.num_images;
      loader.release_batch(batch, native);
    }
    loader.synchronize();
    if (config.stop.stop_requested())
      throw data::ReadCancelled();
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    const auto& observed = transfers.counts();
    std::printf(
        "source_route=%s cumulative_host_bytes=%llu file_bytes=%llu raw_bytes=%llu "
        "physical_requests=%llu cache_hits=%llu aliases=%llu\n",
        observed.raw_readers.load()    ? "raw"
        : observed.file_readers.load() ? "file"
        : observed.gdr_readers.load()  ? "GdrCopy"
                                       : "H2d",
        static_cast<unsigned long long>(observed.host.load()),
        static_cast<unsigned long long>(observed.file.load()),
        static_cast<unsigned long long>(observed.raw.load()),
        static_cast<unsigned long long>(observed.physical.load()),
        static_cast<unsigned long long>(observed.hits.load()),
        static_cast<unsigned long long>(observed.aliases.load()));
    std::printf("Epoch %d: %zu images in %.2f sec (%.0f img/sec)\n", epoch, total, seconds,
                seconds > 0.0 ? static_cast<double>(total) / seconds : 0.0);
  }
}

/// Copy and verify enumerated splits as one tensor object. Report incomplete and damaged
/// generations at the destination before starting.
void run_migrate(const MigrationRequest& request) {
  mmltk::entrypoints::cli::CliSignalScope signals;
  const auto stop = mmltk::common::concurrency::CancellationObservation::Borrow(signals);
  std::vector<data::CompiledSplitSource> inputs;
  data::CompiledSources sources;
  for (const auto& path : sources.enumerate(request.source_dir, stop))
    inputs.push_back({path.stem().string(), path});
  spdmon::ProgressBar bar("migrate", 0U, "steps");
  std::uint64_t last{};
  for (const auto& item : data::inspect_tensor_generations(request.output_dir))
    if (item.state == data::GenerationState::Pending ||
        item.state == data::GenerationState::Damaged)
      std::fprintf(stderr, "Retained %s tensor generation %llu at %s (%zu named members)\n",
                   item.state == data::GenerationState::Damaged ? "damaged" : "incomplete",
                   static_cast<unsigned long long>(item.generation), item.path.c_str(),
                   item.members.size());
  std::uint64_t copied{}, verified{};
  const auto update = [&](std::uint64_t total) {
    const auto completed = copied + verified;
    if (!completed) {
      bar.set_total(total * 2);
      return;
    }
    if (completed != 2 * total && completed > 1 && completed - last < 64 && completed != total &&
        verified != 1)
      return;
    bar.add(completed - last);
    last = completed;
    bar.set_postfix("copied " + std::to_string(copied) + "/" + std::to_string(total) +
                    " verified " + std::to_string(verified) + "/" + std::to_string(total));
  };
  const auto publication =
      data::migrate_compiled_dataset(inputs, request.output_dir, request.layout, stop,
                                     {.copied =
                                          [&](auto done, auto total) {
                                            copied = done;
                                            update(total);
                                          },
                                      .verified =
                                          [&](auto done, auto total) {
                                            verified = done;
                                            update(total);
                                          }});
  bar.close();
  std::printf("Published %llu images in %llu slots (%llu bytes)\n",
              static_cast<unsigned long long>(publication.images),
              static_cast<unsigned long long>(publication.slots),
              static_cast<unsigned long long>(publication.bytes));
}

/// Publish train and validation projections using the selected profile's class order and
/// resolution. Report retained annotations per split.
void run_project(const ProjectionRequest& request) {
  const auto& profile = mmltk::backend::models::rfdetr::learning_profile(request.profile);
  mmltk::entrypoints::cli::CliSignalScope signals;
  const std::vector<std::string_view> classes(profile.classes.begin(), profile.classes.end());
  const auto reports = data::project_compiled_dataset(
      request.source_dir, request.output_dir, profile.preset().resolution, classes,
      mmltk::common::concurrency::CancellationObservation::Borrow(signals));
  for (std::size_t i = 0; i < reports.size(); ++i) {
    const auto& split = reports[i];
    std::printf(
        "Published %s.bin at %ux%u with %u images, %llu instances, %llu masks, %llu runs, %llu "
        "bytes\n",
        i ? "val" : "train", profile.preset().resolution, profile.preset().resolution, split.images,
        static_cast<unsigned long long>(split.instances),
        static_cast<unsigned long long>(split.masks), static_cast<unsigned long long>(split.runs),
        static_cast<unsigned long long>(split.bytes));
  }
}

/// Export eligible images in source order through Explore. An unknown class is an error. A known
/// class with no qualifying objects yields an empty-selection message.
void run_dataset_export(const DatasetExportRequest& request) {
  /// Use the same class filtering and Directory export pipeline as Explore.
  namespace explore = mmltk::backend::imaging::explore;
  auto source =
      std::make_shared<data::CompiledDataset>(data::CompiledDataset::open(request.compiled_path));
  const auto names = source->class_names();
  const auto found = std::ranges::find(names, request.class_name);
  if (found == names.end())
    throw std::invalid_argument("compiled dataset has no class named " + request.class_name);
  explore::ExploreExportOptions options{std::vector<bool>(names.size(), false), request.boxes,
                                        request.masks, request.skeletons};
  options.visible_classes[static_cast<std::size_t>(found - names.begin())] = true;
  auto order = std::make_shared<std::vector<std::uint32_t>>();
  order->reserve(source->eligible_count());
  for (auto slot : source->eligible_slots())
    order->push_back(slot);
  spdmon::ProgressBar bar("export", order->size(), "img");
  explore::ExploreExportProgress last;
  const bool published = explore::export_compiled_selection(
      {source, order}, options, request.split, request.output_dir, {},
      [&](auto progress) {
        bar.add(progress.processed - last.processed);
        last = progress;
        bar.set_postfix(std::to_string(last.written) + " images written");
      },
      {}, nullptr, request.workers);
  bar.close();
  if (published)
    std::printf("Exported %u images to %s\n", last.written, request.output_dir.c_str());
  else
    std::puts("No images contain qualifying objects.");
}

/// One entry in the root dispatch table, including its help and GPU startup policy.
struct RootCommand final {
  /// Exact first command token after process options have been removed.
  std::string_view name;
  /// Summary printed beside the name in the root command list.
  std::string_view description;
  /// Handle the remaining arguments, logging overrides, help flag and optional borrowed session.
  /// Return a process exit status.
  int (*handler)(std::span<const std::string_view>, const logging::CliOverrides&, bool,
                 gpu::DeviceDmaSession*);
  /// Open the application DMA session before executing this command when none was inherited.
  bool starts_gpu_session;
  /// Longer explanation for the generated command help.
  std::string_view detail{};
  /// Render option help directly. A null pointer delegates help to the nested dispatcher.
  void (*print_help)(const RootCommand&) = nullptr;
};

/// Bind a typed runner to its parser and help text at compile time. Enable CompileLayout for
/// storage and dimension defaults that depend on option presence.
template <const auto& Options, auto Run, bool CompileLayout = false>
consteval RootCommand root_command(std::string_view name, std::string_view description,
                                   bool starts_gpu_session, std::string_view detail = {}) {
  return {
    .name = name,
    .description = description,
    .handler =
        [](std::span<const std::string_view> arguments, const logging::CliOverrides&, bool,
           gpu::DeviceDmaSession*) {
          if constexpr (CompileLayout)
            Run(mmltk::entrypoints::cli::parse_compile_layout<Options>(arguments).request);
          else
            Run(reflection::parse_or_throw(arguments, Options).request);
          return 0;
        },
    .starts_gpu_session = starts_gpu_session,
    .detail = detail.empty() ? description : detail,
    .print_help =
        [](const RootCommand& command) {
          std::puts(reflection::help("mmltk " + std::string(command.name) + " [options]",
                                     command.detail, Options)
                        .c_str());
        },
  };
}

/// Root commands in help order, including RF-DETR only in native model builds.
inline constexpr std::array kRootCommands{
  root_command<kCompileOptions, run_compile, true>("compile", "Compile a raw dataset split", true),
  root_command<kMigrationOptions, run_migrate, true>(
      "migrate", "Verify and copy format-12 splits to tensor storage", false,
      "Verify and copy format-12 splits into one tensor object"),
  root_command<kProjectionOptions, run_project>(
      "project", "Project a training profile with shared Tensor13 images", false,
      "Project the first profile class into splits with shared Tensor13 images"),
  root_command<kBenchOptions, run_bench>("bench", "Benchmark a compiled dataset", true,
                                         "Benchmark streaming throughput"),
  root_command<kInfoOptions, run_info>("info", "Inspect compiled metadata", false),
  root_command<kDatasetExportOptions, run_dataset_export>(
      "export-dataset", "Export a class and annotation types from a compiled dataset", true,
      "Export a class from a compiled dataset"),
#if MMLTK_BUILD_RFDETR_NATIVE
  RootCommand{"rfdetr", "RF-DETR model tooling, inference, evaluation, and training",
              &mmltk::entrypoints::cli::handle_rfdetr_cli, false},
#endif
};

/// Require distinct, nonempty command names and a handler for every entry.
consteval bool root_commands_are_valid() {
  for (std::size_t left = 0U; left < kRootCommands.size(); ++left) {
    if (kRootCommands[left].name.empty() || kRootCommands[left].handler == nullptr) {
      return false;
    }
    for (std::size_t right = left + 1U; right < kRootCommands.size(); ++right) {
      if (kRootCommands[left].name == kRootCommands[right].name)
        return false;
    }
  }
  return true;
}

static_assert(root_commands_are_valid());

/// Return the static entry matching the exact command name, or null for an unknown token.
[[nodiscard]] const RootCommand* find_root_command(const std::string_view name) noexcept {
  return mmltk::common::find_by_member(kRootCommands, name, &RootCommand::name);
}

/// List the commands compiled into this executable on stdout.
void print_root_help() {
  std::fputs(
      "High-throughput dataset compilation, inspection, and streaming "
      "benchmarks\nUsage: mmltk <command>\nCommands:",
      stdout);
  for (const auto& command : kRootCommands)
    mmltk::entrypoints::cli::print_command_help_line(command.name, command.description);
  std::fputc('\n', stdout);
}
}  // namespace

/// Configure logging and execution policy, then dispatch one command or help request. Propagate
/// handler status and report uncaught failures once with exit code one.
int main(const int argc, char** argv) {
  try {
    const auto parsed = logging::scan_cli_arguments(argc, argv);
    logging::initialize(logging::merge(logging::config_from_env("mmltk"), parsed.overrides));
    (void)common_system::apply_process_execution_policy();
    const std::string_view first = argc > 1 ? argv[1] : "";
    const bool borrower = first.starts_with(gpu::DeviceDmaSession::kInheritance);
    const auto filtered = std::span(parsed.retained).subspan(borrower ? 1U : 0U);
    if (filtered.empty() || mmltk::entrypoints::cli::help_token(filtered.front())) {
      print_root_help();
      return 0;
    }
    const RootCommand* command = find_root_command(filtered.front());
    if (command == nullptr) {
      throw std::runtime_error("unknown command: " + std::string(filtered.front()));
    }
    const std::span<const std::string_view> arguments{filtered.begin() + 1, filtered.end()};
    const bool help_requested = std::ranges::any_of(arguments, mmltk::entrypoints::cli::help_token);
    gpu::DeviceDmaSession* sources{};
    if (borrower) {
      const auto inherited = first.substr(gpu::DeviceDmaSession::kInheritance.size());
      if (inherited.empty())
        throw std::invalid_argument("missing DMA parent invitation");
      sources = &gpu::DeviceDmaSession::Application(inherited);
    } else if (!help_requested && command->starts_gpu_session)
      sources = &gpu::DeviceDmaSession::Application();

    /// Return inherited mappings after all handler consumers exit while the main thread still has
    /// a working CUDA context.
    struct BorrowedSources final {
      /// Borrowed session to retire, or null when this process owns the sources.
      gpu::DeviceDmaSession* session;

      /// Shut down a borrowed session on both normal return and exception unwinding.
      ~BorrowedSources() {
        if (session)
          session->Shutdown();
      }
    } borrowed_sources{borrower ? sources : nullptr};

    if (help_requested && command->print_help) {
      command->print_help(*command);
      return 0;
    }
    return command->handler(arguments, parsed.overrides, help_requested, sources);
  } catch (const std::exception& error) {
    logging::report_fatal("mmltk error", error.what());
  } catch (...) {
    logging::report_fatal("mmltk error", "unknown exception");
  }
  return 1;
}
