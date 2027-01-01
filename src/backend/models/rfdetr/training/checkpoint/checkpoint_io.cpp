
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>
#include "backend/ml/torch/archive.h"
#include "backend/ml/torch/archive_cbor.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "backend/models/rfdetr/core/model_state.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include "detail/checkpoint_private.h"
#include "optimization/native_optimizer_private.h"
#include "detail/training_continuation.h"
#include "optimization/model_ema.h"
#include <unordered_map>
#include <type_traits>
#include <utility>
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr::detail {
void publish_native_checkpoint_archive(torch::serialize::OutputArchive& archive,
                                       mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                                       const std::filesystem::path& destination,
                                       const std::filesystem::path& explicit_descriptor) {
  readback.Complete();
  ClassArtifactPublication publication(destination, explicit_descriptor);
  archive.save_to(publication.staged_artifact().string());
  publication.Publish();
}
/// Uses the ML archive codec for bounded supervision records.
namespace archive_serialization = mmltk::backend::ml::serialization;

namespace {
/// Archive key holding the optional supervision configuration as CBOR.
constexpr char kTrainingSupervisionKey[] = "training_supervision_config_cbor";
/// Tensor name prefix excluded from ordinary weights publications.
constexpr std::string_view kTrainingSupervisionPrefix = "training_supervision.";
/// Limits supervision records to 64 items and eight levels of nesting.
constexpr archive_serialization::CborArchiveBudget kTrainingSupervisionCborBudget{
  .max_items = 64U,
  .max_depth = 8U,
};
}  // namespace

void write_state_archive(torch::serialize::OutputArchive& archive, const char* key,
                         const std::vector<NormalizedModelStateEntry>& entries,
                         StateInventory inventory,
                         mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                         std::size_t first_slot) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_checkpoint_save_write_state_archive{
    "rfdetr.checkpoint.save.write_state_archive"};
  torch::serialize::OutputArchive state_archive;
  const auto included = [&](const auto& entry) {
    return inventory == StateInventory::Complete ||
           !entry.name.starts_with(kTrainingSupervisionPrefix);
  };
  const auto entry_count = inventory == StateInventory::Complete
                               ? entries.size()
                               : static_cast<std::size_t>(std::ranges::count_if(entries, included));
  mmltk::backend::ml::serialization::write_int(state_archive, "entry_count",
                                               static_cast<int64_t>(entry_count));
  std::size_t output_index = 0;
  for (const auto& entry : entries) {
    const auto slot = first_slot++;
    if (!included(entry)) {
      continue;
    }
    torch::serialize::OutputArchive entry_archive;
    mmltk::backend::ml::serialization::write_string(entry_archive, "name", entry.name);
    entry_archive.write("tensor", readback.Stage(slot));
    state_archive.write(mmltk::backend::ml::serialization::archive_entry_name(output_index++),
                        entry_archive);
  }
  archive.write(key, state_archive);
}

void write_native_checkpoint_metadata(torch::serialize::OutputArchive& archive,
                                      const NativeCheckpointMetadata& metadata) {
  if (metadata.num_queries <= 0 || metadata.num_select <= 0 ||
      metadata.num_select > metadata.num_queries) {
    throw std::runtime_error(
        "RF-DETR native checkpoint requires positive num_queries and num_select <= num_queries");
  }
  const ResolvedClassLayout layout(metadata.class_layout);
  if (layout.output_width() != static_cast<std::size_t>(metadata.num_classes))
    throw std::runtime_error("native checkpoint class layout disagrees with tensor output width");
  mmltk::backend::ml::serialization::write_string(
      archive, model_state_detail::metadata_key<^^NativeCheckpointMetadata::class_layout>,
      encode_class_layout(metadata.class_layout));
  mmltk::backend::ml::serialization::write_string(
      archive, model_state_detail::metadata_key<^^NativeCheckpointMetadata::native_configuration>,
      encode_checkpoint_configuration(checkpoint_configuration(metadata)));
  mmltk::backend::ml::serialization::write_string(archive, "format", kNativeCheckpointFormat);
  mmltk::backend::ml::serialization::write_int(archive, "format_version",
                                               kNativeCheckpointFormatVersion);
  model_state_detail::visit_archive_scalars(
      metadata, [&]<std::meta::info, class Value>(const char* key, const Value& value) {
        if constexpr (std::is_same_v<Value, std::string>)
          archive_serialization::write_string(archive, key, value);
        else
          archive_serialization::write_int(archive, key, value);
      });
  if (metadata.encoder_pretraining) {
    if (!encoder_pretraining_provenance_valid(*metadata.encoder_pretraining))
      throw std::invalid_argument("invalid encoder pretraining provenance");
    archive_serialization::write_cbor_record(
        archive, model_state_detail::provenance_key, *metadata.encoder_pretraining,
        {.max_items = 32, .max_depth = 4}, "cannot encode encoder pretraining provenance");
  }
  metadata.for_each_optional_field([&]<class Optional>(const char* key, const Optional& value) {
    if constexpr (std::is_same_v<typename Optional::value_type, bool>)
      mmltk::backend::ml::serialization::write_optional_bool(archive, key, value);
    else if constexpr (std::is_same_v<typename Optional::value_type, int64_t>)
      mmltk::backend::ml::serialization::write_optional_int(archive, key, value);
    else
      mmltk::backend::ml::serialization::write_optional_double(archive, key, value);
  });
}

void reserve_state_archive(const std::vector<NormalizedModelStateEntry>& entries,
                           mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                           std::size_t first_slot) {
  std::vector<torch::Tensor> sources;
  sources.reserve(entries.size());
  for (const auto& entry : entries)
    sources.push_back(entry.tensor);
  readback.Reserve(sources, first_slot);
}

void write_training_supervision_config(torch::serialize::OutputArchive& archive,
                                       const TrainingSupervisionConfig& config) {
  if (config == TrainingSupervisionConfig{}) {
    return;
  }
  archive_serialization::write_cbor_record(
      archive, kTrainingSupervisionKey, config, kTrainingSupervisionCborBudget,
      "failed to encode bounded RF-DETR training supervision configuration");
}

TrainingSupervisionConfig read_training_supervision_config(
    torch::serialize::InputArchive& archive) {
  torch::Tensor tensor;
  if (!archive.try_read(kTrainingSupervisionKey, tensor)) {
    c10::IValue value;
    if (archive.try_read(kTrainingSupervisionKey, value))
      throw std::runtime_error("invalid RF-DETR training supervision CBOR blob");
    return {};
  }
  auto decoded = archive_serialization::read_cbor_record<TrainingSupervisionConfig>(
      std::move(tensor), kTrainingSupervisionCborBudget,
      "invalid RF-DETR training supervision CBOR blob",
      "invalid RF-DETR training supervision CBOR configuration");
  if (!training_supervision_config_valid(decoded)) {
    throw std::runtime_error("invalid RF-DETR training supervision CBOR configuration");
  }
  return decoded;
}

void require_resume_training_supervision_config(torch::serialize::InputArchive& archive,
                                                const TrainingSupervisionConfig& expected) {
  if (read_training_supervision_config(archive) != expected) {
    throw std::runtime_error(
        "native RF-DETR resume checkpoint training supervision configuration does not match");
  }
}

std::vector<torch::Tensor> read_ema_shadow_archive(torch::serialize::InputArchive& archive,
                                                   std::span<const std::string> expected_names,
                                                   std::stop_token stop) {
  std::vector<torch::Tensor> shadow;
  model_state_detail::read_indexed_state(
      archive, stop,
      [&](int64_t count) {
        if (!std::cmp_equal(count, expected_names.size()))
          throw std::runtime_error(
              "RF-DETR training checkpoint state count does not match the bounded active "
              "inventory");
        shadow.reserve(expected_names.size());
      },
      [&](std::size_t index, std::string name) -> torch::Tensor& {
        if (name != expected_names[index])
          throw std::runtime_error(
              "RF-DETR training checkpoint state names do not match the active inventory");
        return shadow.emplace_back();
      });
  return shadow;
}
}  // namespace mmltk::backend::models::rfdetr::detail

namespace mmltk::backend::models::rfdetr {
TrainingCheckpoint detail::inspect_training_model_checkpoint(
    const DecodedNativeModelState& decoded, const std::filesystem::path& path, std::stop_token stop,
    const detail::TrainingContinuation* admitted) {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  if (!decoded.class_artifact)
    throw std::runtime_error("training checkpoint lacks exact native artifact admission");
  decoded.class_artifact->RequireUnchanged(stop);
  const auto& state = decoded;
  if (!state.admitted_archive())
    throw std::runtime_error("training checkpoint lacks its native archive");
  auto& archive = *state.admitted_archive();
  TrainingCheckpoint result;
  result.path = std::filesystem::canonical(path);
  decoded.class_artifact->file()->snapshot.RequireUnchanged(result.path);
  result.class_layout = decoded.metadata.class_layout;
  result.original_weights = decoded.metadata.source_path;
  result.encoder_pretraining = decoded.metadata.encoder_pretraining;
  std::optional<detail::TrainingContinuation> decoded_continuation;
  if (!admitted)
    decoded_continuation = detail::read_training_continuation(archive);
  const auto* continuation = admitted               ? admitted
                             : decoded_continuation ? &*decoded_continuation
                                                    : nullptr;
  if (!continuation) {
    decoded.class_artifact->RequireUnchanged(stop);
    return result;
  }
  const auto& request = continuation->configuration;
  torch::serialize::InputArchive optimizer;
  archive.read("optimizer", optimizer);
  std::unordered_map<std::string, torch::Tensor> tensors;
  tensors.reserve(state.entries().size());
  for (const auto& entry : state.entries()) {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    tensors.emplace(entry.name, entry.tensor);
  }
  const auto names = NativeOptimizer::InspectCheckpoint(
      request.recipe.optimizer, optimizer, tensors, stop, &continuation->values.schedule);
  if (request.use_ema) {
    torch::serialize::InputArchive ema;
    archive.read("ema_state", ema);
    const auto shadow = detail::read_ema_shadow_archive(ema, names, stop);
    std::vector<torch::Tensor> parameters;
    parameters.reserve(names.size());
    for (const auto& name : names) {
      if (stop.stop_requested())
        throw ArtifactPublicationCancelled{};
      parameters.push_back(tensors.at(name));
    }
    ModelEma::validate_cpu_shadow(parameters, shadow, stop);
  }
  decoded.class_artifact->RequireUnchanged(stop);
  result.original_class_descriptor = continuation->values.training_original_descriptor;
  result.attempt_id = continuation->values.training_attempt_id;
  result.epoch = static_cast<int>(continuation->values.epoch);
  result.configuration = request;
  result.evaluated_weights = request.use_ema ? EvaluatedWeights::Ema : EvaluatedWeights::Ordinary;
  result.resumable = true;
  return result;
}
}  // namespace mmltk::backend::models::rfdetr
