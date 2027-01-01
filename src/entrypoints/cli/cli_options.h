#pragma once
#include "compile_layout_options.h"
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include "backend/data/loading/data_loading_options.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "entrypoints/source_transfer_options.h"
#include "frameworks/reflection/cli_declarations.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflected_descriptors.h"

/// Request shapes and option bindings shared by the root dataset parser and its generated help.
namespace mmltk::entrypoints::cli::root_options {

/// Reuse the compiler's storage defaults and the loader's transfer policy in CLI requests.
namespace data = mmltk::backend::data;
/// Bind option descriptors to request members and audit their coverage at compile time.
namespace reflection = mmltk::frameworks::reflection;

/// Load shuffled epochs from one compiled split using the inherited placement and transfer policy.
struct BenchCommandRequest final : data::DataLoadingOptions {
  /// Compiled split opened by the benchmark loader.
  MMLTK_MAX_PATH_BYTES std::string compiled_path;
  /// Maximum images per batch. Output space is capped at the split's image count.
  MMLTK_MINIMUM(std::size_t, 1U) std::size_t batch_size = 32U;
  /// Positive number of complete passes timed independently.
  MMLTK_MINIMUM(int, 1) int epochs = 1;
  /// CUDA-visible index used for both the loader and the consuming stream.
  MMLTK_MINIMUM(int, 0) int device_id = 0;
};

/// Collect format-12 splits for publication as a verified tensor object.
struct MigrationRequest final {
  /// Source directory whose file stems identify the input splits.
  MMLTK_MAX_PATH_BYTES std::string source_dir;
  /// Coordinator directory for the published generation and its recovery records.
  MMLTK_MAX_PATH_BYTES std::string output_dir;
  /// Target tensor placement shared across the input splits.
  data::CompileOutputOptions layout{.format = data::CompileFormat::Tensor13};
};
MMLTK_REFLECT_FIELDS(MigrationRequest)

/// Derive a pair of profile-specific splits that retain a dependency on the source pixels.
struct ProjectionRequest final {
  /// File-backed Stretch Tensor13 directory that must remain available to projection readers.
  MMLTK_MAX_PATH_BYTES std::string source_dir;
  /// New directory in which train and validation are published together.
  MMLTK_MAX_PATH_BYTES std::string output_dir;
  /// Profile key selecting the target resolution and first foreground class to retain.
  MMLTK_MAX_BYTES(backend::models::rfdetr::kLearningProfileKeyBytes) std::string profile;
};
MMLTK_REFLECT_FIELDS(ProjectionRequest)

/// Select one split for inspection without starting a GPU session.
struct InfoCommandRequest final {
  /// Compiled file to inspect, including its source reference for a projection.
  MMLTK_MAX_PATH_BYTES std::string compiled_path;
};

/// Select one class and at least one annotation type for Directory export.
struct DatasetExportRequest final {
  /// Compiled split whose eligible slots supply the export order.
  MMLTK_MAX_PATH_BYTES std::string compiled_path;
  /// New dataset root published only when qualifying images exist.
  MMLTK_MAX_PATH_BYTES std::string output_dir;
  /// Exact class name in the source catalog.
  MMLTK_MAX_BYTES(256) std::string class_name;
  /// Output partition name, independent of the source split.
  MMLTK_MAX_BYTES(16) std::string split = "train";
  /// Include bounding boxes in the exported annotations.
  bool boxes = true;
  /// Keep only instances with a mask and export their masks.
  bool masks = false;
  /// Require and export the full set of joints defined by the class catalog.
  bool skeletons = false;
  /// CPU worker budget. Zero reserves two CPUs when possible, keeping at least one worker.
  MMLTK_MINIMUM(std::size_t, 0U) std::size_t workers = 0;
};
MMLTK_REFLECT_FIELDS(BenchCommandRequest)
MMLTK_REFLECT_FIELDS(InfoCommandRequest)
MMLTK_REFLECT_FIELDS(DatasetExportRequest)

/// Bind the single-split command directly to the dataset compiler configuration.
using Compile = reflection::CliScope<data::CompilerConfig>;
/// Resolve migration options against the source, destination and target layout.
using Migrate = reflection::CliScope<MigrationRequest>;

/// Combine migration paths with storage controls, leaving resize policy fixed by the source.
inline constexpr auto kMigrationOptions = with_compile_layout(std::array{
  MMLTK_CLI_OPTION(Migrate, source_dir, "Directory containing format-12 splits", "Dataset", {}, {},
                   true),
  MMLTK_CLI_OPTION(Migrate, output_dir, "Tensor coordinator directory", "Dataset", {}, {}, true)});
static_assert((reflection::audit_descriptors(kMigrationOptions), true));

/// Bind projection arguments to the two directories and the learning profile.
using Project = reflection::CliScope<ProjectionRequest>;

/// Require both projection paths and a profile before opening the source.
inline constexpr std::array kProjectionOptions{
  MMLTK_CLI_NAMED(Project, source_dir, "--source",
                  "File-backed Stretch Tensor13 directory containing train.bin and val.bin",
                  "Dataset", {}, {}, true),
  MMLTK_CLI_NAMED(Project, output_dir, "--output", "New directory for both projected splits",
                  "Dataset", {}, {}, true),
  MMLTK_CLI_OPTION(Project, profile, "Learning profile selecting the catalog and model resolution",
                   "Dataset", {}, {}, true)};
static_assert((reflection::audit_descriptors(kProjectionOptions), true));

/// Expose the benchmark request together with inherited loading settings.
using Bench = reflection::CliScope<BenchCommandRequest>;
/// Resolve inspection arguments against the split selection.
using Info = reflection::CliScope<InfoCommandRequest>;
/// Bind export flags to the class, output partition and annotation filters.
using DatasetExport = reflection::CliScope<DatasetExportRequest>;

/// Compose single-split geometry and execution options with shared resize and storage settings.
inline constexpr auto kCompileOptions = compile_options(std::array{
  MMLTK_CLI_OPTION(Compile, source_dir, "Source dataset directory", "Dataset", "source_dir", {},
                   true),
  MMLTK_CLI_OPTION(Compile, output_dir, "Compiled binary output directory", "Dataset", "output_dir",
                   {}, true),
  MMLTK_CLI_OPTION(Compile, split, "Dataset split", "Dataset", "split", {}, true),
  MMLTK_CLI_NAMED(Compile, target_width, "--width", "Target image width", "Dataset"),
  MMLTK_CLI_NAMED(Compile, target_height, "--height", "Target image height", "Dataset"),
  MMLTK_CLI_OPTION(Compile, cuda_mask_batch_size, "CUDA mask batch size", "Execution"),
  MMLTK_CLI_OPTION(Compile, cuda_device_id, "CUDA device id", "Execution", "--gpu"),
  MMLTK_CLI_NAMED(Compile, num_workers, "--workers", "CPU worker budget", "Execution")});

/// Require a compiled input in the selected scope. Supply an alias only for commands that accept
/// an alternate spelling.
template <class Scope>
[[nodiscard]] consteval auto compiled_option(std::string_view alias = {}) {
  return MMLTK_CLI_NAMED(Scope, compiled_path, "--compiled", "Compiled dataset binary", "Dataset",
                         alias, {}, true);
}

/// Use the common source transfer selector alongside benchmark placement and workload settings.
inline constexpr std::array kBenchOptions{
  source_transfer_option<BenchCommandRequest>(),
  MMLTK_CLI_OPTION(Bench, numa_node, "GPU-local NUMA node (-1 automatic)", "Execution"),
  compiled_option<Bench>("compiled"),
  MMLTK_CLI_OPTION(Bench, batch_size, "Streaming batch size", "Execution", "batch_size"),
  MMLTK_CLI_OPTION(Bench, epochs, "Number of epochs", "Execution", "num_epochs"),
  MMLTK_CLI_NAMED(Bench, device_id, "--gpu", "CUDA-visible device index", "Execution")};

/// Accept a compiled split as the only inspection input.
inline constexpr std::array kInfoOptions{compiled_option<Info>("compiled")};

/// Require a source, destination and class before applying the optional annotation filters.
inline constexpr std::array kDatasetExportOptions{
  compiled_option<DatasetExport>(),
  MMLTK_CLI_NAMED(DatasetExport, output_dir, "--output", "New Directory dataset destination",
                  "Dataset", {}, {}, true),
  MMLTK_CLI_NAMED(DatasetExport, class_name, "--class", "Exact class name to retain", "Dataset", {},
                  {}, true),
  MMLTK_CLI_OPTION(DatasetExport, split, "Output split: train, val or test", "Dataset"),
  MMLTK_CLI_OPTION(DatasetExport, boxes, "Include bounding boxes", "Annotations"),
  MMLTK_CLI_OPTION(DatasetExport, masks, "Require and include masks", "Annotations"),
  MMLTK_CLI_OPTION(DatasetExport, skeletons, "Require and include skeletons", "Annotations"),
  MMLTK_CLI_OPTION(DatasetExport, workers, "CPU workers (0: eligible CPUs minus two)",
                   "Execution")};

/// Account for CPU placement resolved by the runtime when auditing the compiler option set.
inline constexpr std::array kCompileUnexposed{MMLTK_CLI_UNEXPOSED(
    Compile, worker_cpus, "execution resolves the concrete CPU set from the container allocation")};
static_assert((reflection::audit_descriptors(kCompileOptions, kCompileUnexposed), true));
static_assert((reflection::audit_descriptors(kBenchOptions), true));
static_assert((reflection::audit_descriptors(kInfoOptions), true));
static_assert((reflection::audit_descriptors(kDatasetExportOptions), true));
}  // namespace mmltk::entrypoints::cli::root_options
