#pragma once
#include "deployment_input.h"
#include "common/io/file_digest.h"
#include <cstddef>
#include <cstdint>
#include <map>
#include <cuda_runtime_api.h>
#include <optional>
#include <functional>
#include <exception>
#include <filesystem>
#include <string>
#include <memory>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <vector>

namespace mmltk::backend::data {
class CompiledDataset;
class CompiledSourceReader;
}  // namespace mmltk::backend::data

namespace mmltk::backend::models::rfdetr::precision {
/// Distinguishes a stopped calibration operation from a malformed source or execution failure.
class CalibrationCancelled final : public std::runtime_error {
public:
  /// Constructs the standard calibration cancellation diagnostic.
  CalibrationCancelled() : std::runtime_error("calibration cancelled") {}
};

/// Raises CalibrationCancelled when the supplied token requests a stop.
inline void check_calibration_stop(std::stop_token stop) {
  if (stop.stop_requested())
    throw CalibrationCancelled{};
}

/// After stream settlement and any terminal storage transfer, propagates operation errors and lets
/// retirement failures supersede cancellation.
void finish_calibration_operation(std::exception_ptr operation, cudaError_t retirement,
                                  std::exception_ptr allocator_failure = {},
                                  const char* label = "calibration session retirement");

/// Owns a verified calibration selection and reusable buffers for fixed-size probe batches.
class CalibrationReader final {
public:
  /// Admits a static input and checks its sources, optionally binding compiled reads to a device
  /// and stream.
  explicit CalibrationReader(const AdmittedDeploymentInput& input, std::stop_token stop = {},
                             std::optional<int> device = {}, cudaStream_t stream = nullptr);
  /// Releases the source readers, file handles and calibration scratch.
  ~CalibrationReader();
  /// Prevents copying a reader with mutable decode buffers.
  CalibrationReader(const CalibrationReader&) = delete;
  /// Disallows replacing a reader by sharing its execution state.
  CalibrationReader& operator=(const CalibrationReader&) = delete;
  /// Counts selected real images without padding.
  [[nodiscard]] std::size_t size() const noexcept;
  /// Returns the required output span length in floats for one graph batch.
  [[nodiscard]] std::size_t batch_elements() const noexcept;
  /// Borrows the admitted request with its resolved calibration path.
  [[nodiscard]] const AdmittedDeploymentInput& input() const noexcept;
  /// Returns the snapshots used to verify source identity.
  [[nodiscard]] const std::map<std::filesystem::path, common::io::FileSnapshot>& source_files()
      const noexcept;
  /// Borrows the compiled dataset, or returns null for array and directory inputs.
  [[nodiscard]] const data::CompiledDataset* compiled_source() const noexcept;
  /// Borrows the compiled reader for its admitted transfer policy and rejects changes of execution
  /// device or stream.
  [[nodiscard]] data::CompiledSourceReader& compiled_reader(int device, cudaStream_t stream,
                                                            std::stop_token stop = {});
  /// Borrows the ordered eligible slots used for compiled calibration.
  [[nodiscard]] std::span<const std::uint32_t> compiled_slots() const noexcept;

  /// Describes one logical batch and the padding needed by a static graph.
  struct Batch {
    /// Ordinal of the first selected sample in this batch.
    std::size_t first;
    /// Number of real rows included in statistics.
    std::size_t real;
    /// Fixed graph row count including padding.
    std::size_t extent;
    /// Borrowed compiled indices for real rows, empty for other sources.
    std::span<const std::uint32_t> slots;
    /// Borrowed source path included in invalid-sample errors.
    const std::filesystem::path& path;

    /// Returns the exclusive destination row, extending the final real sample through the padding.
    [[nodiscard]] std::size_t destination_end(std::size_t row) const noexcept {
      return row + 1 == real ? extent : row + 1;
    }

    /// Rejects a nonfinite real row with its absolute sample ordinal and source path.
    void require_finite(std::size_t invalid) const;
  };

  /// Describes the interval starting at a valid sample ordinal, throwing for an out-of-range start.
  [[nodiscard]] Batch batch(std::size_t first) const;
  /// Fills an exact batch with normalized floats or compiled unit RGB awaiting GPU normalization,
  /// repeating the last row for padding and returning the real count. Normalize compiled rows on
  /// the probe stream.
  std::size_t read_batch(std::size_t first, std::span<float> output, std::stop_token stop = {});
  /// Verifies admission and obtains the deployment identity for the selected logical content,
  /// sharing completed proofs.
  [[nodiscard]] DeploymentArtifactFact deployment_fact(std::stop_token stop = {});
  /// Returns a callable retaining the selection, pixel object and any proof for later verification.
  [[nodiscard]] std::function<void(std::stop_token)> source_verifier() const;
  /// Checks the active compiled transfer path and rejects required DMA without an execution device.
  void require_live_admission(std::stop_token stop = {});
  /// Verifies directory membership, source files and any backing pixel object against admission.
  void require_sources_unchanged(std::stop_token stop = {}) const;

private:
  struct State;
  /// Exclusive mutable reader state with shared immutable source evidence.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr::precision
