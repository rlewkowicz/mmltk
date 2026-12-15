#pragma once
#include "compile_layout_options.h"
#include <array>
#include <cstddef>
#include <string>
#include "src/backend/data/loading/data_loading_options.h"
#include "src/backend/data/compiler/dataset_compiler.h"
#include "src/frameworks/reflection/cli_declarations.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/frameworks/reflection/reflected_descriptors.h"
namespace mmltk::entrypoints::cli::root_options {
namespace data = mmltk::backend::data;
namespace reflection = mmltk::frameworks::reflection;
struct BenchCommandRequest final : data::DataLoadingOptions {
 MMLTK_MAX_PATH_BYTES std::string compiled_path;
 MMLTK_MINIMUM(std::size_t, 1U) std::size_t batch_size = 32U;
 MMLTK_MINIMUM(int, 1) int epochs = 1;
 MMLTK_MINIMUM(int, 0) int device_id = 0;
};
struct MigrationRequest final {
 MMLTK_MAX_PATH_BYTES std::string source_dir;
 MMLTK_MAX_PATH_BYTES std::string output_dir;
 data::CompileOutputOptions layout{.format=data::CompileFormat::Tensor13};
};
MMLTK_REFLECT_FIELDS(MigrationRequest)
struct InfoCommandRequest final {
 MMLTK_MAX_PATH_BYTES std::string compiled_path;
};
struct DatasetExportRequest final {
 MMLTK_MAX_PATH_BYTES std::string compiled_path;
 MMLTK_MAX_PATH_BYTES std::string output_dir;
 MMLTK_MAX_BYTES(256) std::string class_name;
 MMLTK_MAX_BYTES(16) std::string split = "train";
 bool boxes = true, masks = false, skeletons = false;
 MMLTK_MINIMUM(std::size_t, 0U) std::size_t workers = 0;
};
MMLTK_REFLECT_FIELDS(BenchCommandRequest)
MMLTK_REFLECT_FIELDS(InfoCommandRequest)
MMLTK_REFLECT_FIELDS(DatasetExportRequest)
using Compile = reflection::CliScope<data::CompilerConfig>;
using Migrate=reflection::CliScope<MigrationRequest>;
inline constexpr auto kMigrationOptions=with_compile_layout(std::array{
 MMLTK_CLI_OPTION(Migrate, source_dir, "Directory containing format-12 splits", "Dataset", {}, {}, true),
 MMLTK_CLI_OPTION(Migrate, output_dir, "Tensor coordinator directory", "Dataset", {}, {}, true)
});
static_assert((reflection::audit_descriptors(kMigrationOptions),true));
using Bench = reflection::CliScope<BenchCommandRequest>;
using Info = reflection::CliScope<InfoCommandRequest>;
using DatasetExport = reflection::CliScope<DatasetExportRequest>;
inline constexpr auto kCompileOptions=mmltk::entrypoints::cli::with_compile_layout(std::array{
 MMLTK_CLI_OPTION(Compile, resize_method, "RGB resampling: Native, TorchBilinear or TorchBilinearAntialias", "Dataset"),
 MMLTK_CLI_OPTION(Compile, resize_mode, "Image geometry: Stretch or Letterbox", "Dataset"), MMLTK_CLI_OPTION(Compile, perceptual_downscale, "Perceptual shrinking", "Dataset"),
 MMLTK_CLI_OPTION(Compile, source_dir, "Source dataset directory", "Dataset", "source_dir", {}, true),
 MMLTK_CLI_OPTION(Compile, output_dir, "Compiled binary output directory", "Dataset", "output_dir", {}, true), MMLTK_CLI_OPTION(Compile, split, "Dataset split", "Dataset", "split", {}, true),
 MMLTK_CLI_NAMED(Compile, target_width, "--width", "Target image width", "Dataset"), MMLTK_CLI_NAMED(Compile, target_height, "--height", "Target image height", "Dataset"),
 MMLTK_CLI_OPTION(Compile, cuda_mask_batch_size, "CUDA mask batch size", "Execution"), MMLTK_CLI_OPTION(Compile, cuda_device_id, "CUDA device id", "Execution", "--gpu"),
 MMLTK_CLI_NAMED(Compile, num_workers, "--workers", "CPU worker budget", "Execution")
});
inline constexpr std::array kBenchOptions{
 mmltk::frameworks::reflection::option_with_flag_alias<BenchCommandRequest, &BenchCommandRequest::source_transfer, mmltk::backend::data::SourceTransfer::GdrCopy, mmltk::backend::data::SourceTransfer::H2d>(
  "--source-transfer","Compiled inputs (Auto, DmaRequired, H2d, GdrCopy)","Execution","--gdrcopy"),
 MMLTK_CLI_OPTION(Bench, numa_node, "GPU-local NUMA node (-1 automatic)", "Execution"), MMLTK_CLI_NAMED(Bench, compiled_path, "--compiled", "Compiled dataset binary", "Dataset", "compiled", {}, true),
 MMLTK_CLI_OPTION(Bench, batch_size, "Streaming batch size", "Execution", "batch_size"), MMLTK_CLI_OPTION(Bench, epochs, "Number of epochs", "Execution", "num_epochs"),
 MMLTK_CLI_NAMED(Bench, device_id, "--gpu", "CUDA-visible device index", "Execution")
};
inline constexpr std::array kInfoOptions{MMLTK_CLI_NAMED(Info, compiled_path, "--compiled", "Compiled dataset binary", "Dataset", "compiled", {}, true)};
inline constexpr std::array kDatasetExportOptions{
 MMLTK_CLI_NAMED(DatasetExport, compiled_path, "--compiled", "Compiled dataset binary", "Dataset", {}, {}, true),
 MMLTK_CLI_NAMED(DatasetExport, output_dir, "--output", "New Directory dataset destination", "Dataset", {}, {}, true),
 MMLTK_CLI_NAMED(DatasetExport, class_name, "--class", "Exact class name to retain", "Dataset", {}, {}, true), MMLTK_CLI_OPTION(DatasetExport, split, "Output split: train, val or test", "Dataset"),
 MMLTK_CLI_OPTION(DatasetExport, boxes, "Include bounding boxes", "Annotations"), MMLTK_CLI_OPTION(DatasetExport, masks, "Require and include masks", "Annotations"),
 MMLTK_CLI_OPTION(DatasetExport, skeletons, "Require and include skeletons", "Annotations"), MMLTK_CLI_OPTION(DatasetExport, workers, "CPU workers (0: eligible CPUs minus two)", "Execution")
};
inline constexpr std::array kCompileUnexposed{reflection::unexposed<data::CompilerConfig, &data::CompilerConfig::worker_cpus>(
 "execution resolves the concrete CPU set from the container "
 "allocation")};
static_assert((reflection::audit_descriptors(kCompileOptions, kCompileUnexposed), true));
static_assert((reflection::audit_descriptors(kBenchOptions), true));
static_assert((reflection::audit_descriptors(kInfoOptions), true));
static_assert((reflection::audit_descriptors(kDatasetExportOptions), true));
}  // namespace mmltk::entrypoints::cli::root_options
