#pragma once
#include <cstddef>
#include <stop_token>
#include "backend/models/rfdetr/contract/training_metrics.h"
#include <filesystem>
#include <span>
#include <string>
#include "backend/ml/cuda/tensor_readback.h"
#include <vector>
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "backend/models/rfdetr/core/model_state.h"
#include <torch/types.h>
#include <torch/serialize.h>

namespace mmltk::backend::models::rfdetr::detail {
struct TrainingContinuation;
/// Inspects an admitted native archive, validating optimizer and ordered EMA state for
/// continuations and rechecking file evidence.
[[nodiscard]] TrainingCheckpoint inspect_training_model_checkpoint(
    const DecodedNativeModelState&, const std::filesystem::path&, std::stop_token = {},
    const TrainingContinuation* admitted = nullptr);
/// Reserves consecutive readback slots for tensors in source order starting at the supplied index.
void reserve_state_archive(const std::vector<NormalizedModelStateEntry>& entries,
                           mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                           std::size_t first_slot);
/// Completes pending tensor transfers before staging and publishing the archive through class
/// artifact publication.
void publish_native_checkpoint_archive(torch::serialize::OutputArchive& archive,
                                       mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                                       const std::filesystem::path& destination,
                                       const std::filesystem::path& explicit_descriptor = {});
/// Writes model topology and provenance after checking query dimensions, output width and any
/// encoder pretraining record.
void write_native_checkpoint_metadata(torch::serialize::OutputArchive& archive,
                                      const NativeCheckpointMetadata& metadata);
/// Controls which named tensors are included in a native state subarchive.
enum class StateInventory {
  /// Omits training supervision tensors from the published weights.
  Ordinary,
  /// Includes every supplied entry for normalization or full continuation.
  Complete
};
/// Writes named tensors under the supplied key while retaining original readback slot positions for
/// skipped entries.
void write_state_archive(torch::serialize::OutputArchive&, const char* key,
                         const std::vector<NormalizedModelStateEntry>&, StateInventory,
                         mmltk::backend::ml::cuda::TensorReadbackBuffers&, std::size_t first_slot);
/// Stores a bounded supervision record only when settings differ from defaults.
void write_training_supervision_config(torch::serialize::OutputArchive& archive,
                                       const TrainingSupervisionConfig& config);
/// Returns default supervision for an absent entry and rejects malformed or invalid records.
[[nodiscard]] TrainingSupervisionConfig read_training_supervision_config(
    torch::serialize::InputArchive& archive);
/// Rejects resume when saved supervision settings differ from the expected configuration.
void require_resume_training_supervision_config(torch::serialize::InputArchive& archive,
                                                const TrainingSupervisionConfig& expected);
/// Reads EMA tensors in parameter order, rejecting count or name mismatches and honoring
/// cancellation.
[[nodiscard]] std::vector<torch::Tensor> read_ema_shadow_archive(
    torch::serialize::InputArchive& ema_archive, std::span<const std::string> expected_names,
    std::stop_token stop = {});
}  // namespace mmltk::backend::models::rfdetr::detail
