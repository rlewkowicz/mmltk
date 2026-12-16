#pragma once
#include "deployment_input.h"
#include "src/common/io/file_digest.h"
#include <map>
#include <cuda_runtime_api.h>
#include <optional>
#include <functional>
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
class CalibrationCancelled final : public std::runtime_error {
public:
 CalibrationCancelled() : std::runtime_error("calibration cancelled") {}
};
inline void check_calibration_stop(std::stop_token stop) {
 if (stop.stop_requested()) throw CalibrationCancelled{};
}
class CalibrationReader final {
public:
 explicit CalibrationReader(const AdmittedDeploymentInput& input, std::stop_token stop = {}, std::optional<int> device = {}, cudaStream_t stream = nullptr);
 ~CalibrationReader();
 CalibrationReader(const CalibrationReader&) = delete;
 CalibrationReader& operator=(const CalibrationReader&) = delete;
 [[nodiscard]] std::size_t size() const noexcept;
 [[nodiscard]] std::size_t batch_elements() const noexcept;
 [[nodiscard]] const AdmittedDeploymentInput& input() const noexcept;
 [[nodiscard]] const std::map<std::filesystem::path, common::io::FileSnapshot>& source_files() const noexcept;
 [[nodiscard]] const data::CompiledDataset* compiled_source() const noexcept;
 [[nodiscard]] data::CompiledSourceReader& compiled_reader(int device, cudaStream_t stream, std::stop_token stop = {});
 [[nodiscard]] std::span<const std::uint32_t> compiled_slots() const noexcept;
 // Directory and array rows are normalized FP32. Compiled rows are the stored
 // unit RGB planes, normalized by the native GPU preprocessor on the probe stream.
 // Returns real row count and fills the fixed batch, repeating its final row.
 std::size_t read_batch(std::size_t first, std::span<float> output, std::stop_token stop = {});
 [[nodiscard]] DeploymentArtifactFact deployment_fact(std::stop_token stop = {});
 [[nodiscard]] std::function<void(std::stop_token)> source_verifier() const;
 void require_live_admission(std::stop_token stop = {});
 void require_sources_unchanged(std::stop_token stop = {}) const;

private:
 struct State;
 std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr::precision
