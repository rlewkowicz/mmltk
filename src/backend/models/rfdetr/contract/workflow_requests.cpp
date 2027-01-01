#include "workflow_requests.h"
#include "execution_plan.h"
#include "deployment.h"
#include "preset_catalog.h"
#include "training_json_migration.h"
#include "training_request_json.h"
#include <algorithm>
#include "common/system/cpu_affinity.h"
#include <array>
#include <cctype>
#include "frameworks/serialization/reflected_json.h"
#include <cstddef>
#include <limits>
#include <meta>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// Raise a runtime error with the caller’s diagnostic on reflected field validation failure.
void require_valid_fields(const auto& request, const char* message) {
  if (mmltk::frameworks::reflection::validate_reflected_fields(request))
    throw std::runtime_error(message);
}

/// Summarizes nonempty model input paths for admission.
struct InputSelection {
  /// Number of supplied weight, graph and engine paths.
  std::size_t count = 0;
  /// Selected artifact kind, meaningful for an unambiguous single input.
  InferenceArtifactKind kind{};
};

/// Count populated artifact paths using the generated input bindings.
InputSelection selected_inputs(const ModelArtifactRequest& request) noexcept {
  InputSelection selection;
  visit_inference_inputs([&]<InferenceArtifactKind Kind, auto Path>() {
    if (!(request.*Path).empty()) {
      ++selection.count;
      selection.kind = Kind;
    }
  });
  return selection;
}
}  // namespace

std::size_t ModelArtifactRequest::selected_input_count() const noexcept {
  return selected_inputs(*this).count;
}

InferenceArtifactKind ModelArtifactRequest::single_input_kind() const {
  const auto selection = selected_inputs(*this);
  if (selection.count != 1U)
    throw std::invalid_argument("automatic RF-DETR inference requires exactly one model artifact");
  return selection.kind;
}

std::string_view inference_backend_spelling(std::optional<InferenceArtifactKind> backend) {
  if (!backend)
    return "auto";
  switch (*backend) {
    case InferenceArtifactKind::Weights:
      return "weights";
    case InferenceArtifactKind::Onnx:
      return "onnx";
    case InferenceArtifactKind::TensorRt:
      return "tensorrt";
  }
  throw std::invalid_argument("RF-DETR inference backend discriminator is invalid");
}

std::optional<InferenceArtifactKind> parse_inference_backend(std::string_view spelling) {
  std::string name(spelling);
  std::ranges::transform(name, name.begin(), [](unsigned char value) {
    return static_cast<char>(std::tolower(value));
  });
  if (name.empty() || name == inference_backend_spelling(std::nullopt))
    return std::nullopt;
  if (name == "native")
    return InferenceArtifactKind::Weights;
  if (name == "trt")
    return InferenceArtifactKind::TensorRt;
  for (auto entry : frameworks::reflection::enum_entries<InferenceArtifactKind>()) {
    if (name == inference_backend_spelling(entry.value))
      return entry.value;
  }
  throw std::invalid_argument("unknown RF-DETR inference backend: " + name);
}

std::vector<InferenceArtifactKind> parse_evaluation_order(std::string_view order) {
  if (order.empty())
    throw std::invalid_argument("RF-DETR eval_order is empty");
  std::vector<InferenceArtifactKind> targets;
  while (!order.empty()) {
    const auto comma = order.find(',');
    const auto spelling = order.substr(0, comma);
    const auto entries = frameworks::reflection::enum_entries<InferenceArtifactKind>();
    const auto match = std::ranges::find_if(entries, [&](const auto& entry) {
      return spelling == inference_backend_spelling(entry.value);
    });
    if (match == entries.end() || std::ranges::contains(targets, match->value))
      throw std::invalid_argument("RF-DETR eval_order contains an invalid backend");
    targets.push_back(match->value);
    if (comma == std::string_view::npos)
      break;
    order.remove_prefix(comma + 1);
  }
  return targets;
}

void validate_build_engine_request(const BuildEngineRequest& request) {
  request.deployment.validate();
  if (request.as_supplied && request.deployment.calibration)
    throw std::invalid_argument("as-supplied engine compilation does not take calibration");
  require_valid_fields(request, "invalid RF-DETR build-engine fields");
  if (request.output_path.empty() || request.onnx_path.empty() || !request.weights_path.empty() ||
      !request.tensorrt_path.empty()) {
    throw std::runtime_error("rfdetr build-engine requires --onnx and --output");
  }
}

void validate_export_onnx_source(const ExportOnnxRequest& request) {
  request.deployment.validate();
  require_valid_fields(request, "invalid RF-DETR export-onnx fields");
  if (request.selected_input_count() != 1 || !request.tensorrt_path.empty() ||
      (!request.weights_path.empty() && request.deployment.maximum_batch_size)) {
    throw std::runtime_error(
        "rfdetr export-onnx requires one weights or ONNX input and --output; native weights "
        "require a fixed batch");
  }
}

void validate_export_onnx_request(const ExportOnnxRequest& request) {
  validate_export_onnx_source(request);
  if (request.output_path.empty())
    throw std::runtime_error("rfdetr export-onnx requires --output");
}

void validate_predict_request(const PredictRequest& request) {
  if (request.deployment)
    request.deployment->validate();
  require_valid_fields(request, "invalid RF-DETR predict fields");
  (void)derive_execution_facts(request, 0);
  const bool compiled_source = request.source_kind == PredictSourceKind::CompiledDataset &&
                               !request.compiled_path.empty() && request.image_inputs.empty() &&
                               request.video_path.empty();
  const bool image_source = request.source_kind == PredictSourceKind::ImageFiles &&
                            request.compiled_path.empty() && !request.image_inputs.empty() &&
                            request.video_path.empty();
  const bool video_source = request.source_kind == PredictSourceKind::VideoFile &&
                            !request.video_path.empty() && request.compiled_path.empty() &&
                            request.image_inputs.empty();
  if ((!compiled_source && !image_source && !video_source) ||
      request.selected_input_count() != 1U) {
    throw std::runtime_error(
        "rfdetr predict requires exactly one source (compiled dataset, images, or video), and one "
        "model artifact");
  }
}

void validate_validate_request(const ValidateRequest& request) {
  if (request.deployment)
    request.deployment->validate();
  require_valid_fields(request, "invalid RF-DETR validation fields");
  (void)derive_execution_facts(request, 0);
  if (request.compiled_path.empty() || request.selected_input_count() == 0U ||
      (request.recompile && request.source_dir.empty()))
    throw std::runtime_error("rfdetr validate requires compiled input and a model artifact");
}

TrainingBatchPartition validate_train_placement(const TrainRequest& request) {
  const TrainingBatchPartition partition(request);
  const auto selected = partition.role();
  (void)training_execution_lanes(request);
  if (!frameworks::reflection::enum_contains(request.normalization) ||
      (request.normalization == TrainingNormalization::AlternateCardGlobal &&
       !selected.local_exchange()))
    throw std::invalid_argument(
        "alternate-card-global requires paired workers with hierarchical transport");
  const auto ranks = training_devices(request);
  if (!frameworks::reflection::unique_nonnegative_identifiers(request.device_ids) ||
      request.device_id < 0 || request.workers < 0)
    throw std::invalid_argument("invalid training device set or worker budget");
  if (request.numa_node < -1 ||
      (!request.numa_nodes.empty() &&
       (request.numa_nodes.size() != request.device_ids.size() || request.numa_node != -1)) ||
      (request.device_ids.size() > 1 && request.numa_node != -1) ||
      std::ranges::any_of(request.numa_nodes, [](int node) { return node < -1; }))
    throw std::invalid_argument(
        "use --numa-nodes with one node per --device-ids rank; --numa-node is single-device only");
  if (selected.paired()) {
    for (int rank = 0; rank < selected.world_size(); ++rank) {
      const TrainingWorkerRole role(request, rank);
      if (ranks[rank] < 0 || ranks[rank] != ranks[role.first_rank()] ||
          ranks.front() == ranks.back() ||
          (!request.device_ids.empty() && request.device_ids[role.card()] != ranks[rank]))
        throw std::invalid_argument(
            "worker devices must name each of the two selected GPUs twice, in device order");
    }
    if (request.distributed_worker && ranks[request.distributed_rank] != request.device_id)
      throw std::invalid_argument("inconsistent training worker coordinates");
  }
  if (!request.worker_plan.empty()) {
    const auto allowed = request.distributed_worker || request.cpu_affinity.empty()
                             ? std::vector<int>{}
                             : common::system::parse_cpu_list(request.cpu_affinity);
    std::vector<int> previous_mask;
    std::uint64_t budget{};
    for (int i = 0; i < selected.world_size(); ++i) {
      const TrainingWorkerRole role(request, i);
      const auto& worker = request.worker_plan[i];
      if (worker.rank != i || worker.world_size != role.world_size() ||
          worker.local_rank != role.local_rank() || worker.worker_budget < 0 ||
          worker.numa_node < 0 || worker.cpu_affinity.empty() || worker.gpu_uuid.empty() ||
          worker.device_id < 0 ||
          ((!request.distributed_worker || role.paired() || !request.device_ids.empty()) &&
           worker.device_id != ranks[i]))
        throw std::invalid_argument("invalid resolved worker placement");
      auto mask = common::system::parse_cpu_list(worker.cpu_affinity);
      if ((!allowed.empty() && !std::ranges::includes(allowed, mask)) ||
          (worker.local_rank && std::ranges::any_of(mask, [&](int cpu) {
             return std::ranges::binary_search(previous_mask, cpu);
           })))
        throw std::invalid_argument("worker affinity overlaps or exceeds its requested CPUs");
      previous_mask = std::move(mask);
      if (!request.distributed_worker) {
        const auto node =
            request.numa_nodes.empty() ? request.numa_node : request.numa_nodes[role.card()];
        if (node >= 0 && worker.numa_node != node)
          throw std::invalid_argument("worker contradicts selected NUMA node");
      }
      budget += static_cast<unsigned>(worker.worker_budget);
      for (int j = 0; j < i; ++j) {
        const auto& previous = request.worker_plan[j];
        const bool same = role.same_card(j);
        if ((worker.device_id == previous.device_id) != same ||
            (worker.gpu_uuid == previous.gpu_uuid) != same ||
            (same && (worker.numa_node != previous.numa_node ||
                      worker.cpu_affinity == previous.cpu_affinity)))
          throw std::invalid_argument("inconsistent worker GPU identity");
      }
    }
    if (budget > std::numeric_limits<int>::max())
      throw std::invalid_argument("aggregate worker budget exceeds limits");
    for (const auto& worker : request.worker_plan)
      if (worker.worker_budget !=
          TrainingWorkerRole(request, worker.rank).worker_budget(static_cast<int>(budget)))
        throw std::invalid_argument("worker budget differs from rank partition");
    if (!request.distributed_worker && budget != static_cast<std::uint64_t>(request.workers))
      throw std::invalid_argument("worker budgets differ from the saved launch");
    if (request.distributed_worker) {
      const auto& local = request.worker_plan[request.distributed_rank];
      if (local.device_id != request.device_id || local.worker_budget != request.workers ||
          local.cpu_affinity != request.cpu_affinity || local.numa_node != request.numa_node)
        throw std::invalid_argument("rank-local request differs from agreed placement");
    }
  }
  return partition;
}

TrainingBatchPartition validate_train_request(const TrainRequest& request) {
  if (request.deployment)
    request.deployment->validate();
  require_valid_fields(request, "invalid RF-DETR training fields");
  const auto partition = validate_train_placement(request);
  (void)derive_execution_facts(request, 0);
  (void)derive_training_validation_facts(request, 0);
  if (!training_supervision_config_valid(request.training_supervision)) {
    throw std::runtime_error("invalid RF-DETR training supervision configuration");
  }
  if (training_supervision_enabled(request.training_supervision) &&
      request.compilation_mode == CompilationMode::kFullTrace) {
    throw std::runtime_error(
        "RF-DETR Match-Free and denoising supervision do not support full-trace compilation");
  }
  if (const PresetCatalogEntry* preset = find_preset_catalog_entry(request.preset_name)) {
    if (const auto error = training_supervision_admission_error(
            preset->task, preset->decoder_layer_count, request.training_supervision))
      throw std::runtime_error(std::string(*error));
    NativeRfDetrConfig model_config = native_config_from_preset(*preset);
    if (!native_model_config_valid(model_config))
      throw std::runtime_error("RF-DETR preset has invalid task or head topology");
    model_config.training_supervision = request.training_supervision;
    if (training_supervision_enabled(request.training_supervision) && request.num_queries != 0U) {
      if (request.num_queries > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("RF-DETR supervision query layout exceeds the native model limit");
      model_config.num_queries = static_cast<int>(request.num_queries);
    }
    if (!training_supervision_model_config_valid(model_config))
      throw std::runtime_error(
          "RF-DETR training supervision is incompatible with the selected model");
  }
  if (!request.valid_source_transfer())
    throw std::invalid_argument("invalid compiled source transfer choice");
  if (request.train_compiled_path.empty() || request.val_compiled_path.empty() ||
      request.output_dir.empty()) {
    throw std::runtime_error(
        "RF-DETR train requires --train-compiled, --val-compiled, and --output-dir");
  }
  if (request.from_scratch && (find_preset_catalog_entry(request.preset_name) == nullptr ||
                               !request.class_layout_path.empty())) {
    throw std::runtime_error(
        "rfdetr train --from-scratch requires a known --preset and no --class-layout");
  }
  if (!request.from_scratch && !request.encoder_weights_path.empty())
    throw std::runtime_error("encoder weights are valid only for --from-scratch training");
  const std::size_t input_count = static_cast<std::size_t>(!request.weights_path.empty()) +
                                  static_cast<std::size_t>(!request.resume_path.empty()) +
                                  static_cast<std::size_t>(request.from_scratch);
  const bool distributed = request.distributed_worker ? request.distributed_rank >= 0 &&
                                                            request.distributed_world_size > 1 &&
                                                            !request.distributed_store_path.empty()
                                                      : request.distributed_rank == 0 &&
                                                            request.distributed_world_size == 1 &&
                                                            request.distributed_store_path.empty();
  if (input_count != 1U || !gpu_augmentation_config_valid(request.gpu_augmentation) ||
      !mmltk::frameworks::reflection::enum_contains(request.recipe.lr_scheduler) || !distributed) {
    throw std::runtime_error(
        "rfdetr train requires train/validation data, output, and exactly one of --weights, "
        "--from-scratch, or --resume");
  }
  return partition;
}

std::string encode_train_request_json(const TrainRequest& request) {
  validate_train_request(request);
  std::array<std::byte, kTrainRequestJsonLimits.max_bytes> scratch;
  auto text =
      mmltk::frameworks::serialization::reflected_json(request, scratch, kTrainRequestJsonLimits)
          .dump();
  if (text.size() > kTrainRequestJsonLimits.max_bytes)
    throw std::invalid_argument("training request JSON exceeds 64 KiB");
  return text;
}

void migrate_deployment_record(nlohmann::json& deployment) {
  /// Locate the calibration object by its reflected deployment key.
  using frameworks::reflection::materialized_member_name;
  auto calibration = deployment.find(materialized_member_name<&DeploymentBuild::calibration>());
  if (calibration != deployment.end() && calibration->is_object())
    detail::complete_missing_field<&DeploymentCalibration::source_transfer>(
        *calibration, DeploymentCalibration{}.source_transfer);
}

void migrate_train_request_record(nlohmann::json& record) {
  if (!record.is_object())
    throw std::invalid_argument("training request must be an object");
  const data::DataLoadingOptions defaults{};
  /// Preserve explicitly supplied values when completing training request metadata.
  using detail::complete_missing_field;
  /// Resolve serialized request names directly from canonical fields.
  using frameworks::reflection::materialized_member_name;
  complete_missing_field<&TrainRequest::worker_devices>(record, nlohmann::json::array());
  complete_missing_field<&TrainRequest::worker_plan>(record, nlohmann::json::array());
  complete_missing_field<&TrainRequest::transport>(record, TrainRequest{}.transport);
  detail::complete_missing_fields<TrainingBatchPolicy>(record);
  auto preference = defaults.legacy_preference;
  if (const auto legacy = record.find("h2d_dataloader"); legacy != record.end()) {
    if (!legacy->is_boolean())
      throw std::invalid_argument("historical h2d_dataloader must be Boolean");
    preference = data::legacy_transfer(legacy->get<bool>());
    record.erase(legacy);
  }
  complete_missing_field<&TrainRequest::legacy_preference>(record, preference);
  complete_missing_field<&TrainRequest::source_transfer>(record, defaults.source_transfer);
  if (auto deployment = record.find(materialized_member_name<&TrainRequest::deployment>());
      deployment != record.end())
    migrate_deployment_record(*deployment);
  if (const auto legacy = record.find("validation_loss"); legacy != record.end()) {
    if (!legacy->is_boolean())
      throw std::invalid_argument("historical validation_loss must be boolean");
    record.erase(legacy);
  }
  if (const auto legacy = record.find("amp"); legacy != record.end()) {
    constexpr auto precision = materialized_member_name<&TrainRequest::precision>();
    if (!record.contains(precision))
      record[precision] = frameworks::reflection::enum_name(
          legacy->get<bool>() ? ComputePrecision::Float16 : ComputePrecision::Float32);
    record.erase("amp");
  }
  complete_missing_field<&TrainRequest::precision>(record, ComputePrecision::Float16);
  complete_missing_field<&TrainRequest::deployment>(record, nullptr);
  complete_missing_field<&TrainRequest::from_scratch>(record, false);
  complete_missing_field<&TrainRequest::encoder_weights_path>(record, "");
}

TrainRequest reusable_train_request(TrainRequest request, const TrainRequest* original) {
  if (original) {
    request.from_scratch = original->from_scratch;
    request.weights_path = original->weights_path;
    request.class_layout_path = original->class_layout_path;
    request.resume_path = original->resume_path;
  }
  if (request.distributed_worker && !request.worker_plan.empty()) {
    validate_train_placement(request);
    const auto cards = TrainingWorkerRole(request, request.distributed_rank).card_count();
    request.device_ids.clear();
    request.numa_nodes.clear();
    request.device_ids.reserve(cards);
    request.numa_nodes.reserve(cards);
    request.workers = 0;
    request.cpu_affinity.clear();
    // Validation established one local rank zero per card, in device order.
    for (const auto& worker : request.worker_plan) {
      if (worker.local_rank == 0) {
        request.device_ids.push_back(worker.device_id);
        request.numa_nodes.push_back(worker.numa_node);
      }
      if (worker.worker_budget > std::numeric_limits<int>::max() - request.workers)
        throw std::overflow_error("worker budget overflows");
      request.workers += worker.worker_budget;
    }
    request.numa_node = -1;
    request.device_id = request.device_ids.front();
    request.distributed_worker = false;
    request.distributed_world_size = 1;
    request.distributed_rank = 0;
    request.distributed_store_path.clear();
  }
  request.encoder_weights_path.clear();
  return request;
}

void normalize_train_resume_request(TrainRequest& request,
                                    const std::filesystem::path& checkpoint) {
  request.from_scratch = false;
  request.encoder_weights_path.clear();
  request.weights_path.clear();
  request.class_layout_path.clear();
  request.resume_path = checkpoint;
}

TrainRequest decode_train_request_json(const std::string_view text) {
  if (text.empty() || text.size() > kTrainRequestJsonLimits.max_bytes)
    throw std::invalid_argument("training request JSON must fit 64 KiB");
  auto document =
      mmltk::frameworks::serialization::parse_bounded_json(text, kTrainRequestJsonLimits);
  migrate_train_request_record(document);
  auto request = mmltk::frameworks::serialization::decode_reflected_json<TrainRequest>(
      document.dump(), kTrainRequestJsonLimits);
  validate_train_request(request);
  return request;
}
}  // namespace mmltk::backend::models::rfdetr
