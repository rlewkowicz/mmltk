#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include <algorithm>
#include "src/common/system/cpu_affinity.h"
#include <array>
#include <cctype>
#include "src/frameworks/serialization/reflected_json.h"
#include <cstddef>
#include <limits>
#include <meta>
#include <stdexcept>
#include <string>
#include <vector>
#include "src/frameworks/reflection/field_policy.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
#include "src/frameworks/reflection/reflection_metadata.h"
namespace mmltk::backend::models::rfdetr {
namespace {
void require_valid_fields(const auto& request, const char* message) {
 if (mmltk::frameworks::reflection::validate_reflected_fields(request)) throw std::runtime_error(message);
}
}  // namespace
InferenceArtifactKind ModelArtifactRequest::single_input_kind() const {
 if (selected_input_count() != 1U) throw std::invalid_argument("automatic RF-DETR inference requires exactly one model artifact");
 if (!weights_path.empty()) return InferenceArtifactKind::Weights;
 return onnx_path.empty() ? InferenceArtifactKind::TensorRt : InferenceArtifactKind::Onnx;
}
std::string_view inference_backend_spelling(std::optional<InferenceArtifactKind> backend) {
 if (!backend) return "auto";
 switch (*backend) {
  case InferenceArtifactKind::Weights: return "weights";
  case InferenceArtifactKind::Onnx: return "onnx";
  case InferenceArtifactKind::TensorRt: return "tensorrt";
 }
 throw std::invalid_argument("RF-DETR inference backend discriminator is invalid");
}
std::optional<InferenceArtifactKind> parse_inference_backend(std::string_view spelling) {
 std::string name(spelling);
 std::ranges::transform(name, name.begin(), [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
 if (name.empty() || name == inference_backend_spelling(std::nullopt)) return std::nullopt;
 if (name == "native") return InferenceArtifactKind::Weights;
 if (name == "trt") return InferenceArtifactKind::TensorRt;
 for (auto entry : frameworks::reflection::enum_entries<InferenceArtifactKind>()) {
  if (name == inference_backend_spelling(entry.value)) return entry.value;
 }
 throw std::invalid_argument("unknown RF-DETR inference backend: " + name);
}
std::vector<InferenceArtifactKind> parse_evaluation_order(std::string_view order) {
 if (order.empty()) throw std::invalid_argument("RF-DETR eval_order is empty");
 std::vector<InferenceArtifactKind> targets;
 while (!order.empty()) {
  const auto comma = order.find(',');
  const auto spelling = order.substr(0, comma);
  const auto entries = frameworks::reflection::enum_entries<InferenceArtifactKind>();
  const auto match = std::ranges::find_if(entries, [&](const auto& entry) { return spelling == inference_backend_spelling(entry.value); });
  if (match == entries.end() || std::ranges::contains(targets, match->value)) throw std::invalid_argument("RF-DETR eval_order contains an invalid backend");
  targets.push_back(match->value);
  if (comma == std::string_view::npos) break;
  order.remove_prefix(comma + 1);
 }
 return targets;
}
void validate_build_engine_request(const BuildEngineRequest& request) {
 request.deployment.validate();
 if (request.as_supplied && request.deployment.calibration) throw std::invalid_argument("as-supplied engine compilation does not take calibration");
 require_valid_fields(request, "invalid RF-DETR build-engine fields");
 if (request.output_path.empty() || request.onnx_path.empty() || !request.weights_path.empty() || !request.tensorrt_path.empty()) {
  throw std::runtime_error("rfdetr build-engine requires --onnx and --output");
 }
}
void validate_export_onnx_source(const ExportOnnxRequest& request) {
 request.deployment.validate();
 require_valid_fields(request, "invalid RF-DETR export-onnx fields");
 if (request.selected_input_count() != 1 || !request.tensorrt_path.empty() || (!request.weights_path.empty() && request.deployment.maximum_batch_size)) {
  throw std::runtime_error("rfdetr export-onnx requires one weights or ONNX input and --output; native weights require a fixed batch");
 }
}
void validate_export_onnx_request(const ExportOnnxRequest& request) {
 validate_export_onnx_source(request);
 if (request.output_path.empty()) throw std::runtime_error("rfdetr export-onnx requires --output");
}
void validate_predict_request(const PredictRequest& request) {
 if (request.deployment) request.deployment->validate();
 require_valid_fields(request, "invalid RF-DETR predict fields");
 (void)derive_execution_facts(request, 0);
 const bool compiled_source = request.source_kind == PredictSourceKind::CompiledDataset && !request.compiled_path.empty() && request.image_inputs.empty() && request.video_path.empty();
 const bool image_source = request.source_kind == PredictSourceKind::ImageFiles && request.compiled_path.empty() && !request.image_inputs.empty() && request.video_path.empty();
 const bool video_source = request.source_kind == PredictSourceKind::VideoFile && !request.video_path.empty() && request.compiled_path.empty() && request.image_inputs.empty();
 if ((!compiled_source && !image_source && !video_source) || request.selected_input_count() != 1U) {
  throw std::runtime_error("rfdetr predict requires exactly one source (compiled dataset, images, or video), and one model artifact");
 }
}
void validate_validate_request(const ValidateRequest& request) {
 if (request.deployment) request.deployment->validate();
 require_valid_fields(request, "invalid RF-DETR validation fields");
 (void)derive_execution_facts(request, 0);
 if (request.compiled_path.empty() || request.selected_input_count() == 0U || (request.recompile && request.source_dir.empty()))
  throw std::runtime_error("rfdetr validate requires compiled input and a model artifact");
}
void validate_train_placement(const TrainRequest& request) {
 const auto ranks=training_devices(request);
 if (!frameworks::reflection::enum_contains(request.transport) || !frameworks::reflection::unique_nonnegative_identifiers(request.device_ids) ||
     request.device_id<0 || ranks.size()>kMaximumTrainingDevices || request.workers<0)
  throw std::invalid_argument("invalid training device set or worker budget");
 const bool repeated=!request.worker_devices.empty();
 if (repeated) {
  if (ranks.size()!=kPublicationCards*kWorkersPerCard || (!request.distributed_worker && request.device_ids.size()!=kPublicationCards))
   throw std::invalid_argument("the worker hierarchy requires two workers per selected GPU");
  for (std::size_t rank=0;rank<ranks.size();++rank) {
   const auto card=rank/kWorkersPerCard;
   if (ranks[rank]<0 || ranks[rank]!=ranks[card*kWorkersPerCard] || ranks.front()==ranks.back() ||
       (!request.distributed_worker && request.device_ids[card]!=ranks[rank]))
   throw std::invalid_argument("worker devices must name each of the two selected GPUs twice, in device order");
  }
 } else if (request.transport!=training_transport(request.transport,request.distributed_worker?request.distributed_world_size:ranks.size(),false)) {
  throw std::invalid_argument("transport is incompatible with the selected training placement");
 }
 if (request.distributed_worker && (request.distributed_rank<0 || request.distributed_rank>=request.distributed_world_size ||
     request.distributed_world_size<2 || request.distributed_world_size>static_cast<int>(kMaximumTrainingDevices) ||
     (repeated && (request.distributed_world_size!=4 || ranks[request.distributed_rank]!=request.device_id))))
  throw std::invalid_argument("inconsistent training worker coordinates");
 if (!request.worker_plan.empty()) {
  if (request.worker_plan.size()!=(request.distributed_worker?static_cast<std::size_t>(request.distributed_world_size):ranks.size()))
   throw std::invalid_argument("incomplete worker placement");
  const auto allowed=request.distributed_worker || request.cpu_affinity.empty() ? std::vector<int>{} : common::system::parse_cpu_list(request.cpu_affinity);
  std::vector<int> previous_mask;
  std::uint64_t budget{};
  for (std::size_t i=0;i<request.worker_plan.size();++i) {
   const auto& worker=request.worker_plan[i];
   if (worker.rank!=static_cast<int>(i) || worker.world_size!=static_cast<int>(request.worker_plan.size()) ||
       worker.local_rank!=(repeated?static_cast<int>(i%2):0) || worker.worker_budget<0 || worker.numa_node<0 || worker.cpu_affinity.empty() ||
       worker.gpu_uuid.empty() || worker.device_id<0 || ((!request.distributed_worker || repeated) && worker.device_id!=ranks[i]))
    throw std::invalid_argument("invalid resolved worker placement");
   const auto mask=common::system::parse_cpu_list(worker.cpu_affinity);
   if ((!allowed.empty() && !std::ranges::includes(allowed,mask)) ||
       (worker.local_rank && std::ranges::any_of(mask,[&](int cpu){return std::ranges::binary_search(previous_mask,cpu);})))
    throw std::invalid_argument("worker affinity overlaps or exceeds its requested CPUs");
   previous_mask=mask;
   if (!request.distributed_worker) {
    const auto card=repeated?i/kWorkersPerCard:i;
    if (!request.numa_nodes.empty() && card>=request.numa_nodes.size()) throw std::invalid_argument("missing GPU NUMA placement");
    const auto node=request.numa_nodes.empty()?request.numa_node:request.numa_nodes[card];
    if (node>=0 && worker.numa_node!=node) throw std::invalid_argument("worker contradicts selected NUMA node");
   }
   budget+=static_cast<unsigned>(worker.worker_budget);
   for (std::size_t j=0;j<i;++j) {
    const auto& previous=request.worker_plan[j];
    const bool same=repeated && i/2==j/2;
    if ((worker.device_id==previous.device_id)!=same || (worker.gpu_uuid==previous.gpu_uuid)!=same ||
        (same && (worker.numa_node!=previous.numa_node || worker.cpu_affinity==previous.cpu_affinity)))
     throw std::invalid_argument("inconsistent worker GPU identity");
   }
  }
  if (budget>std::numeric_limits<int>::max()) throw std::invalid_argument("aggregate worker budget exceeds limits");
  for (const auto& worker:request.worker_plan)
   if (worker.worker_budget!=training_worker_budget(static_cast<int>(budget),worker.rank,worker.world_size))
    throw std::invalid_argument("worker budget differs from rank partition");
  if (!request.distributed_worker && budget!=static_cast<std::uint64_t>(request.workers))
   throw std::invalid_argument("worker budgets differ from the saved launch");
  if (request.distributed_worker) {
   const auto& local=request.worker_plan[request.distributed_rank];
   if (local.device_id!=request.device_id || local.worker_budget!=request.workers || local.cpu_affinity!=request.cpu_affinity || local.numa_node!=request.numa_node)
    throw std::invalid_argument("rank-local request differs from agreed placement");
  }
 }
 if (request.numa_node < -1 || (!request.numa_nodes.empty() && (request.numa_nodes.size() != request.device_ids.size() || request.numa_node != -1)) ||
     (request.device_ids.size() > 1 && request.numa_node != -1) || std::ranges::any_of(request.numa_nodes, [](int node) { return node < -1; }))
  throw std::invalid_argument("use --numa-nodes with one node per --device-ids rank; --numa-node is single-device only");
}
void validate_train_request(const TrainRequest& request) {
 if (request.deployment) request.deployment->validate();
 require_valid_fields(request, "invalid RF-DETR training fields");
 validate_train_placement(request);
 (void)derive_execution_facts(request, 0);
 (void)derive_training_validation_facts(request, 0);
 if (!training_supervision_config_valid(request.training_supervision)) { throw std::runtime_error("invalid RF-DETR training supervision configuration"); }
 if (training_supervision_enabled(request.training_supervision) && request.compilation_mode == CompilationMode::kFullTrace) {
  throw std::runtime_error("RF-DETR Match-Free and denoising supervision do not support full-trace compilation");
 }
 if (const PresetCatalogEntry* preset = find_preset_catalog_entry(request.preset_name)) {
  if (const auto error = training_supervision_admission_error(preset->task, preset->decoder_layer_count, request.training_supervision)) throw std::runtime_error(std::string(*error));
  NativeRfDetrConfig model_config = native_config_from_preset(*preset);
  if (!native_model_config_valid(model_config)) throw std::runtime_error("RF-DETR preset has invalid task or head topology");
  model_config.training_supervision = request.training_supervision;
  if (training_supervision_enabled(request.training_supervision) && request.num_queries != 0U) {
   if (request.num_queries > static_cast<std::size_t>(std::numeric_limits<int>::max())) throw std::runtime_error("RF-DETR supervision query layout exceeds the native model limit");
   model_config.num_queries = static_cast<int>(request.num_queries);
  }
  if (!training_supervision_model_config_valid(model_config)) throw std::runtime_error("RF-DETR training supervision is incompatible with the selected model");
 }
 if (!request.valid_source_transfer()) throw std::invalid_argument("invalid compiled source transfer choice");
 if (request.train_compiled_path.empty() || request.val_compiled_path.empty() || request.output_dir.empty()) {
  throw std::runtime_error("RF-DETR train requires --train-compiled, --val-compiled, and --output-dir");
 }
 if (request.from_scratch && (find_preset_catalog_entry(request.preset_name) == nullptr || !request.class_layout_path.empty())) {
  throw std::runtime_error("rfdetr train --from-scratch requires a known --preset and no --class-layout");
 }
 if (!request.from_scratch && !request.encoder_weights_path.empty()) throw std::runtime_error("encoder weights are valid only for --from-scratch training");
 const std::size_t input_count = static_cast<std::size_t>(!request.weights_path.empty()) + static_cast<std::size_t>(!request.resume_path.empty()) + static_cast<std::size_t>(request.from_scratch);
 const bool distributed = request.distributed_worker ? request.distributed_rank >= 0 && request.distributed_world_size > 1 && !request.distributed_store_path.empty()
                                                     : request.distributed_rank == 0 && request.distributed_world_size == 1 && request.distributed_store_path.empty();
 if (input_count != 1U || !gpu_augmentation_config_valid(request.gpu_augmentation) || !mmltk::frameworks::reflection::unique_nonnegative_identifiers(request.device_ids) ||
     !mmltk::frameworks::reflection::enum_contains(request.recipe.lr_scheduler) || !distributed) {
  throw std::runtime_error("rfdetr train requires train/validation data, output, and exactly one of --weights, --from-scratch, or --resume");
 }
}
std::string encode_train_request_json(const TrainRequest& request) {
 validate_train_request(request);
 std::array<std::byte, kMaximumTrainRequestJsonBytes> scratch;
 auto text = mmltk::frameworks::serialization::reflected_json(request, scratch, {.max_bytes = scratch.size(), .max_items = 4096, .max_depth = 32}).dump();
 if (text.size() > kMaximumTrainRequestJsonBytes) throw std::invalid_argument("training request JSON exceeds 64 KiB");
 return text;
}
void migrate_deployment_record(nlohmann::json& deployment) {
 using frameworks::reflection::materialized_member_name;
 constexpr auto transfer = materialized_member_name<&DeploymentCalibration::source_transfer>();
 auto calibration = deployment.find(materialized_member_name<&DeploymentBuild::calibration>());
 if (calibration != deployment.end() && calibration->is_object() && !calibration->contains(transfer)) {
  (*calibration)[transfer] = frameworks::reflection::enum_name(DeploymentCalibration{}.source_transfer);
 }
}
void migrate_train_request_record(nlohmann::json& record) {
 if (!record.is_object()) throw std::invalid_argument("training request must be an object");
 const data::DataLoadingOptions defaults{};
 using frameworks::reflection::materialized_member_name;
 const auto complete=[&]<auto Field>(auto value) {
  constexpr auto key=materialized_member_name<Field>();
  if (!record.contains(key)) record[key]=std::move(value);
 };
 complete.operator()<&TrainRequest::worker_devices>(nlohmann::json::array());
 complete.operator()<&TrainRequest::worker_plan>(nlohmann::json::array());
 complete.operator()<&TrainRequest::transport>(frameworks::reflection::enum_name(TrainRequest{}.transport));
 auto preference=defaults.legacy_preference;
 if (const auto legacy=record.find("h2d_dataloader"); legacy!=record.end()) {
  if (!legacy->is_boolean()) throw std::invalid_argument("historical h2d_dataloader must be Boolean");
  preference=data::legacy_transfer(legacy->get<bool>());
  record.erase(legacy);
 }
 using frameworks::reflection::enum_name;
 if (!record.contains("legacy_preference")) record["legacy_preference"]=enum_name(preference);
 if (!record.contains("source_transfer")) record["source_transfer"]=enum_name(defaults.source_transfer);
 if (auto deployment = record.find("deployment"); deployment != record.end()) migrate_deployment_record(*deployment);
 if (const auto legacy = record.find("validation_loss"); legacy != record.end()) {
  if (!legacy->is_boolean()) throw std::invalid_argument("historical validation_loss must be boolean");
  record.erase(legacy);
 }
 if (const auto legacy = record.find("amp"); legacy != record.end()) {
  if (!record.contains("precision")) record["precision"] = legacy->get<bool>() ? "Float16" : "Float32";
  record.erase("amp");
 }
 if (!record.contains("precision")) record["precision"] = "Float16";
 if (!record.contains("deployment")) record["deployment"] = nullptr;
 if (!record.contains("from_scratch")) record["from_scratch"] = false;
 if (!record.contains("encoder_weights_path")) record["encoder_weights_path"] = "";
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
  request.device_ids.clear();
  request.numa_nodes.clear();
  request.workers=0;
  request.cpu_affinity.clear();
  for (const auto& worker:request.worker_plan) {
   if (worker.local_rank==0) {
    request.device_ids.push_back(worker.device_id);
    request.numa_nodes.push_back(worker.numa_node);
   }
   if (worker.worker_budget>std::numeric_limits<int>::max()-request.workers) throw std::overflow_error("worker budget overflows");
   request.workers+=worker.worker_budget;
  }
  request.numa_node=-1;
  request.device_id=request.device_ids.front();
  request.distributed_worker=false;
  request.distributed_world_size=1;
  request.distributed_rank=0;
  request.distributed_store_path.clear();
 }
 request.encoder_weights_path.clear();
 return request;
}
void normalize_train_resume_request(TrainRequest& request, const std::filesystem::path& checkpoint) {
 request.from_scratch = false;
 request.encoder_weights_path.clear();
 request.weights_path.clear();
 request.class_layout_path.clear();
 request.resume_path = checkpoint;
}
TrainRequest decode_train_request_json(const std::string_view text) {
 if (text.empty() || text.size() > kMaximumTrainRequestJsonBytes) throw std::invalid_argument("training request JSON must fit 64 KiB");
 constexpr mmltk::frameworks::serialization::wire::Limits limits{.max_bytes = kMaximumTrainRequestJsonBytes, .max_items = 4096, .max_depth = 32};
 auto document = mmltk::frameworks::serialization::parse_bounded_json(text, limits);
 migrate_train_request_record(document);
 auto request = mmltk::frameworks::serialization::decode_reflected_json<TrainRequest>(document.dump(), limits);
 validate_train_request(request);
 return request;
}
}  // namespace mmltk::backend::models::rfdetr
