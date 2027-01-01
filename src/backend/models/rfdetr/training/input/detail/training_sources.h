#pragma once
#include "backend/data/compiled/compiled_file_utils.h"
#include "common/io/file_digest.h"
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace mmltk::common::concurrency {
class WorkerPool;
}

namespace mmltk::backend::data {
class CompiledDataset;
}

namespace mmltk::backend::models::rfdetr {
struct DistributedContext;
struct TrainRequest;

/// Establishes matching input generations across ranks before loader construction, giving training
/// aliases random access.
class TrainingSourceAdmission final {
public:
  /// Retains an admitted path and generation plus any selected compiled dataset or pending legacy
  /// descriptor.
  class Proof final {
  public:
    /// Checks the admitted file generation and any associated pixel object, throwing on change.
    void require_unchanged() const;

  private:
    friend class TrainingSourceAdmission;
    /// Starts a proof for a path whose snapshot and optional compiled source will be supplied
    /// during admission.
    explicit Proof(std::filesystem::path);
    /// Stores the absolute source pathname used for generation checks.
    std::filesystem::path path_;
    /// Captures file identity and metadata for rank agreement and later change detection.
    common::io::FileSnapshot snapshot_;
    /// Shares an opened dataset with compatible aliases and retained calibration proofs.
    std::shared_ptr<const data::CompiledDataset> dataset_;
    /// Keeps the selected legacy descriptor available for header inspection or index loading.
    std::optional<data::CompiledFile> legacy_;
  };

  /// Admits training first, checks configured split and initialization generations across ranks and
  /// rejects missing training metadata.
  TrainingSourceAdmission(const TrainRequest&, const DistributedContext&);
  /// Returns a training generation proof for deployment while reserving any legacy descriptor for
  /// the loader.
  [[nodiscard]] Proof calibration() const;
  /// Opens an admitted absolute dataset path using the reader pool and shares legacy mappings by
  /// file generation.
  [[nodiscard]] std::shared_ptr<const data::CompiledDataset> open(const std::filesystem::path&,
                                                                  common::concurrency::WorkerPool&);
  /// Checks the admitted path and returns header and catalog information without requiring a legacy
  /// index load.
  [[nodiscard]] data::CompiledDatasetInfo inspect(const std::filesystem::path&) const;
  /// Borrows the admitted file snapshot by absolute path and throws when the path is unknown.
  [[nodiscard]] const common::io::FileSnapshot& snapshot(const std::filesystem::path&) const;
  /// Revalidates every admitted generation, including selected compiled pixel objects.
  void require_unchanged() const;

private:
  /// Looks up the first exact stored pathname and throws the supplied diagnostic on a miss.
  [[nodiscard]] std::size_t position(
      const std::filesystem::path&,
      const char* missing = "training source lacks admitted file metadata") const;
  /// Owns proofs in role order with the training generation first.
  std::vector<Proof> files_;
};
}  // namespace mmltk::backend::models::rfdetr
