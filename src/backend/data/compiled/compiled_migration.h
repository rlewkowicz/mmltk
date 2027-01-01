#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "backend/data/compiler/compile_output_options.h"
#include "common/io/file_digest.h"
#include "common/io/path_publication.h"
#include "common/types/cancellation_observation.h"

namespace mmltk::backend::data {
namespace tensor {
class Destinations;
class Object;
}  // namespace tensor

/// Own the private dataset tree and preserve cross-volume intent for interrupted tensor attempts.
class CompiledPublicationDirectory final {
public:
  /// Reserve the output and its destinations subject to source and overwrite constraints.
  CompiledPublicationDirectory(const std::filesystem::path& output, const CompileOutputOptions&,
                               const std::filesystem::path& source, bool overwrite);
  /// Adopt admitted destinations and create a private directory using the requested naming pattern.
  CompiledPublicationDirectory(const std::filesystem::path& output, tensor::Destinations,
                               std::string_view prefix, std::string_view suffix, const char* error,
                               const std::filesystem::path& source = {});
  /// Release staging resources while preserving evidence needed for recovery.
  ~CompiledPublicationDirectory() noexcept;
  /// Borrow the private path used to assemble the output tree.
  [[nodiscard]] const std::filesystem::path& path() const noexcept;
  /// Borrow the intended public directory name.
  [[nodiscard]] const std::filesystem::path& output() const noexcept;
  /// Verify the original staging directory and borrow its descriptor during production.
  int check_staging() const;
  /// Transfer destination ownership after checking staging and output options.
  [[nodiscard]] tensor::Destinations take_destinations(const std::filesystem::path& staging,
                                                       const CompileOutputOptions&);
  /// Bind the finished tree to the supplied generation or production evidence. Tensor exchanges
  /// preserve the old tree. Legacy publication reports its cleanup outcome.
  void seal(std::shared_ptr<const tensor::Object> inspected = {},
            std::optional<common::io::FileSnapshot> produced = {});
  /// Exchange the sealed tree, returning cleanup status for legacy output and retaining the entire
  /// previous tensor tree.
  [[nodiscard]] std::optional<common::io::PathPublicationResult> publish(
      bool overwrite, common::concurrency::CancellationObservation = {});

private:
  struct State;
  /// Own the lock, staging directory and publication evidence through the exchange.
  std::unique_ptr<State> state_;
};

/// Identify one legacy partition to include in a migration.
struct CompiledSplitSource final {
  /// Name the destination partition for this input.
  std::string split;
  /// Locate the compiled split file to read.
  std::filesystem::path path;
};

/// Report the committed tensor generation and its storage footprint.
struct TensorPublication final {
  /// Count bytes in the complete tensor object.
  std::uint64_t bytes{};
  /// Identify the committed version within the dataset.
  std::uint64_t generation{};
  /// Count every indexed slot including non-image entries.
  std::uint64_t slots{};
  /// Count the images represented by the published splits.
  std::uint64_t images{};
  /// Record the incremental shard bytes charged to each split in plan order.
  std::vector<std::uint64_t> split_bytes;
  /// Capture the committed coordinator identity for later publication checks.
  common::io::FileSnapshot coordinator{};
};

/// Report progress separately for transfer and verification.
struct MigrationProgress {
  /// Receive completed slots and the full publication slot count.
  using Report = std::function<void(std::uint64_t completed, std::uint64_t slots)>;
  /// Notify the caller as rows reach output storage.
  Report copied{};
  /// Notify the caller as written rows pass verification.
  Report verified{};
};

/// Convert the supplied legacy splits into a verified tensor generation while retaining any
/// untouched partitions.
[[nodiscard]] TensorPublication migrate_compiled_dataset(
    std::span<const CompiledSplitSource>, const std::filesystem::path& output,
    const CompileOutputOptions&, common::concurrency::CancellationObservation = {},
    const MigrationProgress& = {});
/// Classify an inspected generation for explicit recovery decisions.
enum class GenerationState {
  /// Identify an unfinished publication attempt.
  Pending,
  /// Identify the generation referenced by the live coordinator.
  Published,
  /// Identify a superseded generation retained on disk.
  Previous,
  /// Flag incomplete or inconsistent recovery evidence.
  Damaged
};

/// Describe the state and files found for a generation.
struct GenerationInspection {
  /// Locate the inspected publication record.
  std::filesystem::path path;
  /// Summarize the result of validating the record and its members.
  GenerationState state{};
  /// List the shard paths associated with this attempt.
  std::vector<std::filesystem::path> members{};
  /// Report the recorded generation number when available.
  std::uint64_t generation{};
};

/// Inspect publication records and their members without changing the selected generation.
[[nodiscard]] std::vector<GenerationInspection> inspect_tensor_generations(
    const std::filesystem::path&);
/// List unfinished or damaged attempts for explicit recovery outside normal sample selection.
[[nodiscard]] std::vector<std::filesystem::path> pending_tensor_generations(
    const std::filesystem::path& output);
}  // namespace mmltk::backend::data
