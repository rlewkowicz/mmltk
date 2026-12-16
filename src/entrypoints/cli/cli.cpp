#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include <span>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "cli_output.h"
#include "cli_signal_scope.h"
#include "src/backend/data/compiled/compiled_migration.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "cli_options.h"
#include "spdmon/spdmon.hpp"
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/imaging/explore/compiled_explore_export.h"
#include "src/backend/data/compiler/dataset_compiler.h"
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/compiled_source_reader.h"
#include "src/backend/data/loading/compiled_transfer.h"
#include "src/common/types/cancellation_observation.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include <cstddef>
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include <cuda_runtime.h>
#include <limits>
#if MMLTK_BUILD_RFDETR_NATIVE
#include "src/backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#endif
import mmltk.common.logging.mmltk_logging;
#include "src/common/system/execution_policy.h"
#include "src/frameworks/reflection/reflected_descriptors.h"
namespace gpu = mmltk::frameworks::gpu;
namespace data = mmltk::backend::data;
namespace logging = mmltk::common::logging;
namespace reflection = mmltk::frameworks::reflection;
namespace common_system = mmltk::common::system;
#if MMLTK_BUILD_RFDETR_NATIVE
namespace mmltk::entrypoints::cli {
int handle_rfdetr_cli(std::span<const std::string_view> arguments, const logging::CliOverrides& logging_options, gpu::DeviceDmaSession* sources);
}
#endif
namespace {
using namespace mmltk::entrypoints::cli::root_options;
[[nodiscard]] reflection::ParsedCommand<data::CompilerConfig> parse_compile_request(const std::span<const std::string_view> arguments) {
 auto parsed = reflection::parse<data::CompilerConfig>(arguments, kCompileOptions);
 if (!parsed) throw parsed.error();
 return std::move(*parsed);
}
[[nodiscard]] BenchCommandRequest parse_bench_request(const std::span<const std::string_view> arguments) {
 auto parsed = reflection::parse<BenchCommandRequest>(arguments, kBenchOptions);
 if (!parsed) throw parsed.error();
 return std::move(parsed->request);
}
[[nodiscard]] InfoCommandRequest parse_info_request(const std::span<const std::string_view> arguments) {
 auto parsed = reflection::parse<InfoCommandRequest>(arguments, kInfoOptions);
 if (!parsed) throw parsed.error();
 return std::move(parsed->request);
}
[[nodiscard]] std::vector<std::string_view> non_logging_arguments(const int argc, char** argv, const int start) {
 std::vector<std::string_view> result;
 result.reserve(argc > start ? static_cast<std::size_t>(argc - start) : 0U);
 for (int index = start; index < argc; ++index) {
  const std::string_view argument(argv[index]);
  if (argument == "--log-level" || argument == "--log-file" || argument == "--log-dir") {
   ++index;
   continue;
  }
  if (argument.starts_with("--log-level=") || argument.starts_with("--log-file=") || argument.starts_with("--log-dir=")) { continue; }
  result.push_back(argument);
 }
 return result;
}
void run_compile(const data::CompilerConfig& config) {
 const auto started = std::chrono::steady_clock::now();
 std::size_t last_done = 0U;
 std::size_t total = 0U;
 spdmon::ProgressBar bar("compile", 0U, "img");
 bar.set_postfix("scanning");
 mmltk::entrypoints::cli::CliSignalScope signals;
 const auto stop = mmltk::common::concurrency::CancellationObservation::Borrow(signals);
 const data::DatasetCompilePlan plan = data::DatasetCompiler::prepare(config, {config.split}, stop);
 struct ProgressState final {
  std::size_t* last_done;
  std::size_t* total;
  spdmon::ProgressBar* bar;
 } state{&last_done, &total, &bar};
 data::CompileTelemetry telemetry{plan.splits[0].image_count, {.context = &state, .report = [](void* context, const data::CompileProgress& progress) noexcept {
  auto& progress_state = *static_cast<ProgressState*>(context);
  if (progress.total != *progress_state.total) {
   *progress_state.total = progress.total;
   progress_state.bar->set_total(*progress_state.total);
  }
  if (progress.done > *progress_state.last_done) {
   progress_state.bar->add(progress.done - *progress_state.last_done);
   *progress_state.last_done = progress.done;
  }
  progress_state.bar->set_postfix(data::format_dataset_compile_tracks(progress.tracks));
 }}};
 data::DatasetCompiler::compile(plan, 0U, &telemetry, stop);
 bar.close();
 const auto finished = std::chrono::steady_clock::now();
 const double seconds = std::chrono::duration<double>(finished - started).count();
 if (logging::enabled(spdlog::level::info)) {
  logging::info([&](auto& current) { current.info("compile: done in {:.1f} seconds", seconds); });
 } else {
  std::printf("compile: done in %.1f seconds\n", seconds);
 }
}
void run_info(const std::string& compiled_path) {
 const data::CompiledFile selected(compiled_path);
 const auto header = selected.header();
 if (const auto& tensor = selected.object()) {
  const auto& metadata = tensor->manifest().control;
  std::printf("Tensor v%u · %s · generation %llu · %u shards · %llu bytes\n", metadata.version, data::tensor::uuid_text(metadata.object).c_str(), static_cast<unsigned long long>(metadata.generation),
   metadata.shards, static_cast<unsigned long long>(metadata.object_bytes));
 }
 std::printf("File: %s\n", compiled_path.c_str());
 std::printf("Images: %u\n", header.num_images);
 std::printf("Size: %ux%u\n", header.image_width, header.image_height);
 std::printf("Stride: %zu bytes/image (%.2f KB)\n", static_cast<std::size_t>(header.image_stride), static_cast<double>(header.image_stride) / 1024.0);
 std::printf("Classes: %u\n", header.num_classes);
 std::printf("Maximum instances per image: %u\n", header.max_instances_per_image);
 std::printf("Maximum label payload per image: %u bytes\n", header.max_label_bytes);
 for (std::uint32_t index = 0U; index < header.num_classes; ++index) std::printf("  [%u] %s\n", index, header.class_names[index].data());
 std::printf("Batches (bs=1): %u\n", header.num_images);
}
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
 if (!pool) throw std::runtime_error("benchmark source backing unavailable");
 pool->context().Bind();
 const auto count = std::min(config.batch_size, loader.num_images());
 if (!count || !loader.image_stride() || count > std::numeric_limits<std::size_t>::max() / loader.image_stride()) throw std::invalid_argument("invalid benchmark output extent");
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
 std::printf("workload=%s requested=%s actual=%s final_output_bytes=%zu pool_epoch=%llu reason=%s\n", workload, std::string(reflection::enum_name(request.source_transfer)).c_str(),
  std::string(reflection::enum_name(loader.reader().actual())).c_str(), bytes, static_cast<unsigned long long>(loader.reader().backing().epoch), loader.reader().reason().c_str());
 std::printf("Benchmarking: %zu images, batch=%zu, stride=%zu, epochs=%d, gpu=%d\n", loader.num_images(), config.batch_size, loader.image_stride(), request.epochs, config.device_id);
 for (int epoch = 0; epoch < request.epochs; ++epoch) {
  const auto started = std::chrono::steady_clock::now();
  if (config.stop.stop_requested()) throw data::ReadCancelled();
  loader.begin_epoch();
  data::Batch batch{};
  std::size_t total = 0U;
  while (loader.next_batch(batch, config.stop)) {
   loader.handoff_batch(batch, native);
   const auto consume = [&](std::size_t row, const data::CompiledSlice& slice) {
    auto* target = destination + row * loader.image_stride() / sizeof(float);
    const auto* source = batch.device_images ? batch.device_images + row * loader.image_stride() / sizeof(float) : nullptr;
#if MMLTK_BUILD_RFDETR_NATIVE
    namespace model = mmltk::backend::models::rfdetr;
    model::normalize_gpu_batch(source, target, 1, 1, loader.image_height(), loader.image_width(), model::GpuPreprocessOutputType::Float32, native, slice);
#else
    if (source)
     gpu::ensure_cuda_ok(cudaMemcpyAsync(target, source, loader.image_stride(), cudaMemcpyDeviceToDevice, native), "benchmark retained output");
    else
     data::CompiledSourceReader::copy_output(slice, {target, loader.image_stride() / sizeof(float)}, native);
#endif
   };
   try {
    if (batch.ranges)
     batch.ranges->images({batch.image_indices, batch.num_images}, native, consume, batch.stop);
    else
     for (std::size_t row = 0; row < batch.num_images; ++row) consume(row, {});
   } catch (...) {
    auto primary = std::current_exception();
    try {
     loader.release_batch(batch, native);
    } catch (...) {}
    std::rethrow_exception(primary);
   }
   total += batch.num_images;
   loader.release_batch(batch, native);
  }
  loader.synchronize();
  if (config.stop.stop_requested()) throw data::ReadCancelled();
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  const auto& observed = transfers.counts();
  std::printf("source_route=%s cumulative_host_bytes=%llu file_bytes=%llu raw_bytes=%llu physical_requests=%llu cache_hits=%llu aliases=%llu\n",
   observed.raw_readers.load()    ? "raw"
   : observed.file_readers.load() ? "file"
    : observed.gdr_readers.load() ? "GdrCopy"
                                  : "H2d",
   static_cast<unsigned long long>(observed.host.load()), static_cast<unsigned long long>(observed.file.load()), static_cast<unsigned long long>(observed.raw.load()),
   static_cast<unsigned long long>(observed.physical.load()), static_cast<unsigned long long>(observed.hits.load()), static_cast<unsigned long long>(observed.aliases.load()));
  std::printf("Epoch %d: %zu images in %.2f sec (%.0f img/sec)\n", epoch, total, seconds, seconds > 0.0 ? static_cast<double>(total) / seconds : 0.0);
 }
}
using RootCommandHandler = int (*)(std::span<const std::string_view>, const logging::CliOverrides&, bool, gpu::DeviceDmaSession*);
struct RootCommand final {
 std::string_view name;
 std::string_view description;
 RootCommandHandler handler;
 bool starts_gpu_session = true;
};
int handle_compile(const std::span<const std::string_view> arguments, const logging::CliOverrides&, const bool help_requested, gpu::DeviceDmaSession*) {
 if (help_requested) {
  std::puts(reflection::help("mmltk compile [options]", "Compile a raw dataset split", kCompileOptions).c_str());
  return 0;
 }
 auto parsed = parse_compile_request(arguments);
 constexpr auto width = reflection::unique_descriptor_index(kCompileOptions, reflection::accessor_member_identity<data::CompilerConfig, &data::CompilerConfig::target_width>());
 constexpr auto height = reflection::unique_descriptor_index(kCompileOptions, reflection::accessor_member_identity<data::CompilerConfig, &data::CompilerConfig::target_height>());
 if (parsed.presence.test(width) && !parsed.presence.test(height)) parsed.request.target_height = parsed.request.target_width;
 run_compile(parsed.request);
 return 0;
}
int handle_bench(const std::span<const std::string_view> arguments, const logging::CliOverrides&, const bool help_requested, gpu::DeviceDmaSession*) {
 if (help_requested) {
  std::puts(reflection::help("mmltk bench [options]", "Benchmark streaming throughput", kBenchOptions).c_str());
  return 0;
 }
 run_bench(parse_bench_request(arguments));
 return 0;
}
int handle_info(const std::span<const std::string_view> arguments, const logging::CliOverrides&, const bool help_requested, gpu::DeviceDmaSession*) {
 if (help_requested) {
  std::puts(reflection::help("mmltk info [options]", "Inspect compiled metadata", kInfoOptions).c_str());
  return 0;
 }
 run_info(parse_info_request(arguments).compiled_path);
 return 0;
}
int handle_migrate(const std::span<const std::string_view> arguments, const logging::CliOverrides&, const bool help_requested, gpu::DeviceDmaSession*) {
 if (help_requested) {
  std::puts(reflection::help("mmltk migrate [options]", "Verify and copy format-12 splits into one tensor object", kMigrationOptions).c_str());
  return 0;
 }
 auto parsed = reflection::parse<MigrationRequest>(arguments, kMigrationOptions);
 if (!parsed) throw parsed.error();
 const auto& request = parsed->request;
 mmltk::entrypoints::cli::CliSignalScope signals;
 const auto stop = mmltk::common::concurrency::CancellationObservation::Borrow(signals);
 std::vector<data::CompiledSplitSource> inputs;
 data::CompiledSources sources;
 for (const auto& path : sources.enumerate(request.source_dir, stop)) inputs.push_back({path.stem().string(), path});
 spdmon::ProgressBar bar("migrate", 0U, "steps");
 std::uint64_t last{};
 for (const auto& item : data::inspect_tensor_generations(request.output_dir))
  if (item.state == data::GenerationState::Pending || item.state == data::GenerationState::Damaged)
   std::fprintf(stderr, "Retained %s tensor generation %llu at %s (%zu named members)\n", item.state == data::GenerationState::Damaged ? "damaged" : "incomplete",
    static_cast<unsigned long long>(item.generation), item.path.c_str(), item.members.size());
 std::uint64_t copied{}, verified{};
 const auto update = [&](std::uint64_t total) {
  const auto completed = copied + verified;
  if (!completed) {
   bar.set_total(total * 2);
   return;
  }
  if (completed != 2 * total && completed > 1 && completed - last < 64 && completed != total && verified != 1) return;
  bar.add(completed - last);
  last = completed;
  bar.set_postfix("copied " + std::to_string(copied) + "/" + std::to_string(total) + " verified " + std::to_string(verified) + "/" + std::to_string(total));
 };
 const auto publication = data::migrate_compiled_dataset(inputs, request.output_dir, request.layout, stop, {.copied = [&](auto done, auto total) {
  copied = done;
  update(total);
 }, .verified = [&](auto done, auto total) {
  verified = done;
  update(total);
 }});
 bar.close();
 std::printf("Published %llu images in %llu slots (%llu bytes)\n", static_cast<unsigned long long>(publication.images), static_cast<unsigned long long>(publication.slots),
  static_cast<unsigned long long>(publication.bytes));
 return 0;
}
int handle_dataset_export(const std::span<const std::string_view> arguments, const logging::CliOverrides&, const bool help_requested, gpu::DeviceDmaSession*) {
 if (help_requested) {
  std::puts(reflection::help("mmltk export-dataset [options]", "Export a class from a compiled dataset", kDatasetExportOptions).c_str());
  return 0;
 }
 auto parsed = reflection::parse<DatasetExportRequest>(arguments, kDatasetExportOptions);
 if (!parsed) throw parsed.error();
 const auto& request = parsed->request;
 namespace explore = mmltk::backend::imaging::explore;
 auto source = std::make_shared<data::CompiledDataset>(data::CompiledDataset::open(request.compiled_path));
 const auto names = source->class_names();
 const auto found = std::ranges::find(names, request.class_name);
 if (found == names.end()) throw std::invalid_argument("compiled dataset has no class named " + request.class_name);
 explore::ExploreExportOptions options{std::vector<bool>(names.size(), false), request.boxes, request.masks, request.skeletons};
 options.visible_classes[static_cast<std::size_t>(found - names.begin())] = true;
 auto order = std::make_shared<std::vector<std::uint32_t>>();
 order->reserve(source->eligible_count());
 for (auto slot : source->eligible_slots()) order->push_back(slot);
 spdmon::ProgressBar bar("export", order->size(), "img");
 explore::ExploreExportProgress last;
 const bool published = explore::export_compiled_selection({source, order}, options, request.split, request.output_dir, {}, [&](auto progress) {
  bar.add(progress.processed - last.processed);
  last = progress;
  bar.set_postfix(std::to_string(last.written) + " images written");
 }, {}, nullptr, request.workers);
 bar.close();
 if (published)
  std::printf("Exported %u images to %s\n", last.written, request.output_dir.c_str());
 else
  std::puts("No images contain qualifying objects.");
 return 0;
}
#if MMLTK_BUILD_RFDETR_NATIVE
int handle_rfdetr(const std::span<const std::string_view> arguments, const logging::CliOverrides& logging_options, bool, gpu::DeviceDmaSession* sources) {
 return mmltk::entrypoints::cli::handle_rfdetr_cli(arguments, logging_options, sources);
}
#endif
inline constexpr std::array kRootCommands{
 RootCommand{"compile", "Compile a raw dataset split", &handle_compile},
 RootCommand{"migrate", "Verify and copy format-12 splits to tensor storage", &handle_migrate, false},
 RootCommand{"bench", "Benchmark a compiled dataset", &handle_bench},
 RootCommand{"info", "Inspect compiled metadata", &handle_info, false},
 RootCommand{"export-dataset", "Export a class and annotation types from a compiled dataset", &handle_dataset_export},
#if MMLTK_BUILD_RFDETR_NATIVE
 RootCommand{"rfdetr", "RF-DETR model tooling, inference, evaluation, and training", &handle_rfdetr, false},
#endif
};
consteval bool root_commands_are_valid() {
 for (std::size_t left = 0U; left < kRootCommands.size(); ++left) {
  if (kRootCommands[left].name.empty() || kRootCommands[left].handler == nullptr) { return false; }
  for (std::size_t right = left + 1U; right < kRootCommands.size(); ++right) {
   if (kRootCommands[left].name == kRootCommands[right].name) return false;
  }
 }
 return true;
}
static_assert(root_commands_are_valid());
[[nodiscard]] const RootCommand* find_root_command(const std::string_view name) noexcept {
 const auto found = std::ranges::find(kRootCommands, name, &RootCommand::name);
 return found == kRootCommands.end() ? nullptr : &*found;
}
void print_root_help() {
 std::fputs(
  "High-throughput dataset compilation, inspection, and streaming "
  "benchmarks\nUsage: mmltk <command>\nCommands:",
  stdout);
 for (const auto& command : kRootCommands) mmltk::entrypoints::cli::print_command_help_line(command.name, command.description);
 std::fputc('\n', stdout);
}
}  // namespace
int main(const int argc, char** argv) {
 try {
  logging::CliOverrides logging_options;
  logging::initialize(logging::merge(logging::config_from_env("mmltk"), logging_options = logging::scan_cli_overrides(argc, argv)));
  (void)common_system::apply_process_execution_policy();
  const std::string_view first = argc > 1 ? argv[1] : "";
  const bool borrower = first.starts_with(gpu::DeviceDmaSession::kInheritance);
  const auto filtered = non_logging_arguments(argc, argv, borrower ? 2 : 1);
  if (filtered.empty() || filtered.front() == "--help" || filtered.front() == "-h") {
   print_root_help();
   return 0;
  }
  const RootCommand* command = find_root_command(filtered.front());
  if (command == nullptr) { throw std::runtime_error("unknown command: " + std::string(filtered.front())); }
  const std::span<const std::string_view> arguments{filtered.begin() + 1, filtered.end()};
  const bool help_requested = std::ranges::find(arguments, std::string_view{"--help"}) != arguments.end() || std::ranges::find(arguments, std::string_view{"-h"}) != arguments.end();
  gpu::DeviceDmaSession* sources{};
  if (borrower) {
   const auto inherited = first.substr(gpu::DeviceDmaSession::kInheritance.size());
   if (inherited.empty()) throw std::invalid_argument("missing DMA parent invitation");
   sources = &gpu::DeviceDmaSession::Application(inherited);
  } else if (!help_requested && command->starts_gpu_session)
   sources = &gpu::DeviceDmaSession::Application();
  return command->handler(arguments, logging_options, help_requested, sources);
 } catch (const std::exception& error) { logging::report_fatal("mmltk error", error.what()); } catch (...) {
  logging::report_fatal("mmltk error", "unknown exception");
 }
 return 1;
}
