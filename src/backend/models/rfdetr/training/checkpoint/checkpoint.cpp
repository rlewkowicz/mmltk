#include "checkpoint.h"
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include "backend/ml/torch/archive.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include "detail/checkpoint_private.h"
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
ModelStateLoadSummary load_model_weights(NativeRfDetrModel& model,
                                         const std::filesystem::path& weights_path,
                                         const bool strict) {
  const auto checkpoint = decode_model_state(weights_path);
  return apply_checkpoint_to_module(model, checkpoint, strict);
}

ModelStateLoadSummary apply_checkpoint_to_module(NativeRfDetrModel& module,
                                                 const DecodedNativeModelState& checkpoint,
                                                 const bool strict) {
  if (strict)
    require_checkpoint_model_topology(module.config(), checkpoint.metadata);
  return module.load_normalized_state(checkpoint.entries(), strict,
                                      &checkpoint.metadata.class_layout);
}

ModelStateLoadSummary apply_checkpoint_to_module(NativeRfDetrModel& module,
                                                 const std::filesystem::path& checkpoint_path,
                                                 bool strict) {
  const auto checkpoint = decode_model_state(checkpoint_path);
  return apply_checkpoint_to_module(module, checkpoint, strict);
}

namespace {
/// Validates decoded state, reserves tensor readback slots and publishes the chosen inventory with
/// native metadata.
void save_checkpoint_state(const std::filesystem::path& checkpoint_path,
                           const DecodedNativeModelState& checkpoint,
                           detail::StateInventory inventory,
                           const std::filesystem::path& explicit_descriptor) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_checkpoint_save_total{
    "rfdetr.checkpoint.save.total"};
  const auto selected = std::filesystem::absolute(checkpoint_path);
  std::filesystem::create_directories(selected.parent_path());
  validate_decoded_model_state(checkpoint);
  mmltk::backend::ml::cuda::TensorReadbackBuffers readback;
  readback.Begin();
  detail::reserve_state_archive(checkpoint.entries(), readback, 0);
  torch::serialize::OutputArchive archive;
  detail::write_native_checkpoint_metadata(archive, checkpoint.metadata);
  detail::write_state_archive(archive, "state", checkpoint.entries(), inventory, readback, 0);
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_checkpoint_save_archive_save_to{
      "rfdetr.checkpoint.save.archive_save_to"};
    detail::publish_native_checkpoint_archive(archive, readback, selected, explicit_descriptor);
  }
}
}  // namespace

void save_native_checkpoint(const std::filesystem::path& checkpoint_path,
                            const DecodedNativeModelState& checkpoint,
                            const std::filesystem::path& explicit_descriptor) {
  save_checkpoint_state(checkpoint_path, checkpoint, detail::StateInventory::Ordinary,
                        explicit_descriptor);
}

DecodedNativeModelState normalize_checkpoint_to_native(
    const std::filesystem::path& input_path, const std::filesystem::path& output_path,
    const std::filesystem::path& class_layout_path) {
  auto checkpoint = decode_model_state(input_path, {}, class_layout_path);
  save_checkpoint_state(output_path, checkpoint, detail::StateInventory::Complete,
                        class_layout_path);
  return checkpoint;
}
}  // namespace mmltk::backend::models::rfdetr
