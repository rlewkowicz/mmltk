#include "model_state.h"
#include "common/io/file_digest.h"
#include "class_layout.h"
#include "backend/models/rfdetr/contract/weight_catalog.h"
#include "pch_std.h"
#include "common/io/file_memory.h"
#include "artifact_publication.h"
#include <caffe2/serialize/inline_container.h>
#include "backend/ml/torch/archive.h"
#include "backend/ml/torch/archive_cbor.h"
#include "detail/class_tensor_axes.h"
#include "keypoint_layout.h"
#include "frameworks/serialization/json_wire.h"
#include "frameworks/serialization/serialization.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"

namespace mmltk::backend::models::rfdetr {
/// Decode an upstream checkpoint through the Python bridge into owned native tensors and metadata.
DecodedNativeModelState decode_upstream_python_model_state(
    const std::filesystem::path& checkpoint_path);

namespace model_state_detail {
/// Torch archive reader for indexed checkpoint state.
using torch::serialize::InputArchive;

void read_indexed_state(InputArchive& archive, std::stop_token stop,
                        std::function_ref<void(int64_t)> admit,
                        std::function_ref<torch::Tensor&(std::size_t, std::string)> destination) {
  /// Shared tensor serialization used to extract indexed checkpoint names and values.
  namespace io = mmltk::backend::ml::serialization;
  const auto count = io::require_int(archive, "entry_count");
  admit(count);
  for (int64_t index = 0; index < count; ++index) {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    InputArchive entry;
    const auto slot = static_cast<std::size_t>(index);
    archive.read(io::archive_entry_name(slot), entry);
    auto& target = destination(slot, io::require_string(entry, "name"));
    target = io::require_tensor(entry, "tensor");
  }
}
}  // namespace model_state_detail

/// Holds decoded tensors and any admitted Torch archive behind the movable state.
struct DecodedNativeModelState::Impl final {
  /// Normalized name and tensor pairs retained in checkpoint order.
  std::vector<NormalizedModelStateEntry> entries;
  /// Optional archive kept alive for additional native checkpoint reads.
  std::unique_ptr<torch::serialize::InputArchive> native_archive;
};

DecodedNativeModelState::DecodedNativeModelState() : impl_(std::make_unique<Impl>()) {
}

DecodedNativeModelState::~DecodedNativeModelState() = default;
DecodedNativeModelState::DecodedNativeModelState(DecodedNativeModelState&&) noexcept = default;
DecodedNativeModelState& DecodedNativeModelState::operator=(DecodedNativeModelState&&) noexcept =
    default;

std::size_t DecodedNativeModelState::tensor_count() const noexcept {
  return impl_->entries.size();
}

DecodedNativeModelState::DecodedNativeModelState(std::vector<NormalizedModelStateEntry> entries)
    : DecodedNativeModelState() {
  impl_->entries = std::move(entries);
}

const std::vector<NormalizedModelStateEntry>& DecodedNativeModelState::entries() const noexcept {
  return impl_->entries;
}

torch::serialize::InputArchive* DecodedNativeModelState::admitted_archive() const noexcept {
  return impl_->native_archive.get();
}

void DecodedNativeModelState::retain_admitted_archive(
    std::unique_ptr<torch::serialize::InputArchive> archive) {
  impl_->native_archive = std::move(archive);
}

std::vector<NormalizedModelStateEntry> DecodedNativeModelState::consume_entries() {
  return std::move(impl_->entries);
}

void DecodedNativeModelState::release_admission() noexcept {
  impl_->entries.clear();
  impl_->native_archive.reset();
}

void DecodedNativeModelState::replace_entries(std::vector<NormalizedModelStateEntry> entries) {
  impl_->entries = std::move(entries);
}

namespace {
/// Return an absolute existing checkpoint path, rejecting empty and missing selections.
[[nodiscard]] std::filesystem::path selected_checkpoint_path(const std::filesystem::path& path) {
  if (path.empty()) {
    throw std::runtime_error("RF-DETR checkpoint path must not be empty");
  }
  const auto selected = std::filesystem::absolute(path);
  if (!std::filesystem::exists(selected)) {
    throw std::runtime_error("missing RF-DETR checkpoint file: " + selected.string());
  }
  return selected;
}

/// Check for the exact native checkpoint format identifier.
[[nodiscard]] bool supported_format(const std::string_view format) noexcept {
  return format == kNativeCheckpointFormat;
}

/// Infer a preset from raw tensor topology, returning null on no match and rejecting ambiguity.
const PresetCatalogEntry* infer_state_preset(
    const std::vector<NormalizedModelStateEntry>& entries) {
  const torch::Tensor *pe_patch = nullptr, *pe_positions = nullptr, *regular_patch = nullptr,
                      *regular_positions = nullptr;
  bool segmentation = false, keypoints = false, malformed_decoder = false;
  int decoder_layers = 0;
  for (const auto& entry : entries) {
    if (!pe_patch && entry.name == "backbone.0.encoder.model.patch_embed.proj.weight")
      pe_patch = &entry.tensor;
    else if (!regular_patch &&
             entry.name ==
                 "backbone.0.encoder.encoder.embeddings.patch_embeddings.projection.weight")
      regular_patch = &entry.tensor;
    else if (!pe_positions && entry.name == "backbone.0.encoder.model.pos_embed")
      pe_positions = &entry.tensor;
    else if (!regular_positions &&
             entry.name == "backbone.0.encoder.encoder.embeddings.position_embeddings")
      regular_positions = &entry.tensor;
    else if (entry.name == "keypoint_embed.layers.2.weight")
      keypoints = true;
    else if (entry.name.starts_with("segmentation_head."))
      segmentation = true;
    constexpr std::string_view prefix = "transformer.decoder.layers.";
    if (!entry.name.starts_with(prefix))
      continue;
    const auto suffix = std::string_view(entry.name).substr(prefix.size());
    const auto end = suffix.find('.');
    if (end == std::string_view::npos)
      continue;
    int layer = -1;
    const auto parsed = std::from_chars(suffix.data(), suffix.data() + end, layer);
    if (parsed.ec != std::errc{} || parsed.ptr != suffix.data() + end || layer < 0 || layer >= 64)
      malformed_decoder = true;
    else
      decoder_layers = std::max(decoder_layers, layer + 1);
  }
  const bool pe = pe_patch != nullptr;
  const auto* patch = pe ? pe_patch : regular_patch;
  const auto* positions = pe ? pe_positions : regular_positions;
  if (!patch || !positions || patch->dim() != 4 || positions->dim() != 3)
    return nullptr;
  if (malformed_decoder)
    throw std::invalid_argument("invalid decoder state layer identity");
  const PresetCatalogEntry* match = nullptr;
  for (const auto& preset : kPresetCatalog) {
    if (pe != (preset.backbone.kind == BackboneKind::PeCoreTiny) ||
        (preset.task == ModelTask::Keypoints) != keypoints ||
        (preset.task == ModelTask::Segmentation) != segmentation ||
        preset.decoder_layer_count != decoder_layers ||
        patch->size(0) != preset.backbone.dimension || patch->size(1) != 3 ||
        patch->size(2) != preset.patch_size || patch->size(3) != preset.patch_size ||
        positions->size(0) != 1 ||
        positions->size(1) !=
            preset.positional_encoding_size * preset.positional_encoding_size + 1 ||
        positions->size(2) != preset.backbone.dimension)
      continue;
    if (match)
      throw std::invalid_argument("raw RF-DETR state has ambiguous catalog topology");
    match = &preset;
  }
  return match;
}

/// Permit an absent optional query pair but reject nonpositive or excessive selections.
void validate_queries(const NativeCheckpointMetadata& metadata, const std::string& path,
                      bool required) {
  if (!required && metadata.num_queries == 0 && metadata.num_select == 0) {
    return;
  }
  if (!model_config_detail::valid_queries(metadata.num_queries, metadata.num_select)) {
    throw std::runtime_error("RF-DETR native checkpoint has invalid query metadata: " + path);
  }
}

/// Apply supplied scalar overrides that do not alter model topology.
void apply_checkpoint_detection_overrides(NativeRfDetrConfig& config,
                                          const NativeCheckpointMetadata& metadata) {
  model_config_detail::visit_fields<model_state_detail::scalar_bindings>([&]<auto binding>() {
    if constexpr (!binding.topology)
      if (const auto& value = metadata.[:binding.evidence:])
        config.[:binding.native:] = *value;
  });
}

/// Capture effective nontopological settings as checkpoint evidence.
void capture_checkpoint_detection_metadata(NativeCheckpointMetadata& metadata,
                                           const NativeRfDetrConfig& config) {
  model_config_detail::visit_fields<model_state_detail::scalar_bindings>([&]<auto binding>() {
    if constexpr (!binding.topology)
      metadata.[:binding.evidence:] = config.[:binding.native:];
  });
}

/// Reject supplied topology fields that disagree with the preset.
void validate_checkpoint_topology(const NativeRfDetrConfig& config,
                                  const NativeCheckpointMetadata& metadata) {
  model_config_detail::visit_fields<model_state_detail::scalar_bindings>([&]<auto binding>() {
    if constexpr (binding.topology) {
      const auto& value = metadata.[:binding.evidence:];
      if (value && *value != config.[:binding.native:])
        throw std::invalid_argument("RF-DETR checkpoint topology disagrees with selected preset: " +
                                    std::string(std::meta::identifier_of(binding.native)));
    }
  });
}

/// Recognize configuration fields allowed to change during an exact topology comparison.
consteval bool configuration_policy_field(std::meta::info member) {
  /// Native configuration type whose members define topology policy.
  using Config = NativeRfDetrConfig;
  if (member == ^^Config::preset_name || member == ^^Config::resolution ||
      member == ^^Config::num_select || member == ^^Config::training_supervision)
    return true;
  for (auto binding : model_state_detail::scalar_bindings)
    if (!binding.topology && binding.native == member)
      return true;
  return false;
}

/// Limit checkpoint configuration JSON to 64 KiB and twice the classifier slot limit in items.
constexpr frameworks::serialization::wire::Limits kConfigurationLimits{
  .max_bytes = 65536U, .max_items = 2U * kMaximumClassOutputSlots};
}  // namespace

std::string encode_checkpoint_configuration(const NativeRfDetrConfig& config) {
  if (!native_model_config_valid(config))
    throw std::invalid_argument("invalid native RF-DETR checkpoint configuration");
  std::vector<std::byte> bytes;
  if (!mmltk::frameworks::serialization::encode(config, bytes, kConfigurationLimits))
    throw std::invalid_argument("RF-DETR configuration exceeds artifact budget");
  auto text =
      mmltk::frameworks::serialization::json_from_cbor({bytes, {}}, kConfigurationLimits).dump();
  if (text.size() > kConfigurationLimits.max_bytes)
    throw std::invalid_argument("RF-DETR configuration escaped JSON exceeds artifact budget");
  return text;
}

NativeRfDetrConfig decode_checkpoint_configuration(std::string_view text) {
  if (text.empty() || text.size() > kConfigurationLimits.max_bytes)
    throw std::invalid_argument("missing or oversized native RF-DETR configuration");
  const auto bytes = mmltk::frameworks::serialization::json_to_cbor(text, kConfigurationLimits);
  auto decoded = mmltk::frameworks::serialization::decode<NativeRfDetrConfig>({bytes, {}},
                                                                              kConfigurationLimits);
  if (!decoded || !native_model_config_valid(*decoded))
    throw std::invalid_argument("malformed native RF-DETR configuration");
  return std::move(*decoded);
}

NativeRfDetrConfig checkpoint_configuration(const NativeCheckpointMetadata& metadata) {
  NativeRfDetrConfig result;
  if (!metadata.native_configuration.empty())
    result = decode_checkpoint_configuration(metadata.native_configuration);
  else {
    const auto* preset = find_preset_catalog_entry(metadata.preset_name);
    if (!preset)
      throw std::invalid_argument("legacy/external RF-DETR state requires an admitted preset");
    result = native_config_from_preset(*preset);
    result.num_classes = static_cast<int>(metadata.num_classes);
    if (metadata.num_queries > 0)
      result.num_queries = static_cast<int>(metadata.num_queries);
    if (metadata.num_select > 0)
      result.num_select = static_cast<int>(metadata.num_select);
  }
  apply_checkpoint_detection_overrides(result, metadata);
  if (result.num_classes != metadata.num_classes || result.num_queries != metadata.num_queries ||
      result.num_select != metadata.num_select)
    throw std::invalid_argument(
        "native RF-DETR configuration conflicts with checkpoint class/query metadata");
  if (!metadata.external_topology.empty()) {
    const auto topology = nlohmann::json::parse(metadata.external_topology);
    const auto require = [&]<class Value>(std::string_view name, const Value& expected) {
      const auto found = topology.find(name);
      if (found != topology.end() && *found != nlohmann::json(expected))
        throw std::invalid_argument("unsupported or conflicting external RF-DETR topology: " +
                                    std::string(name));
    };
    // One external-to-native conversion; ordinary native configuration remains canonical.
    require("encoder", backbone_encoder_name(result.backbone.kind));
    require("out_feature_indexes", result.backbone.features);
    require("vit_encoder_num_layers", result.backbone.layers);
    require("projector_scale", std::array{std::string_view("P4")});
    require("position_embedding", "sine");
    require("decoder_norm", "LN");
    require("decoder_norm_type", "LN");
    require("layer_norm", true);
    require("rms_norm", false);
    require("encoder_only", false);
    require("backbone_only", false);
    require("num_channels", 3);
    require("num_feature_levels", 1);
    require("dropout", 0.0);
    require("drop_path", 0.0);
    require("drop_path_rate", 0.0);
    require("num_decoder_registers", 0);
    require("num_registers", 0);
    require("num_register_tokens", 0);
    require("mask_downsample_ratio", 4);
    require("use_grouppose_keypoints", result.has_keypoints());
    require("dual_projector", result.projector == ProjectorKind::DualKeypointOnly);
    require("dual_projector_kp_only", result.projector == ProjectorKind::DualKeypointOnly);
    require("grouppose_keypoint_dim_downscale", result.keypoint_dimension_downscale);
    require("keypoint_cross_attn", result.keypoint_cross_attention);
    require("inter_instance_kp_attn", result.inter_instance_keypoint_attention);
    if (const auto counts = topology.find("num_keypoints_per_class"); counts != topology.end()) {
      if (!counts->is_array() || counts->size() > kMaximumClassOutputSlots)
        throw std::invalid_argument("invalid external keypoint counts");
      std::vector<std::uint16_t> admitted;
      for (const auto& count : *counts) {
        if (!count.is_number_integer() || count.get<int64_t>() < 0 ||
            count.get<int64_t>() >
                static_cast<int64_t>(mmltk::backend::data::catalog::kKeypointsPerClassCapacity))
          throw std::invalid_argument("invalid external joint count");
        admitted.push_back(count.get<std::uint16_t>());
      }
      if (metadata.native_configuration.empty())
        result.keypoints_per_class = std::move(admitted);
      else
        require("num_keypoints_per_class", result.keypoints_per_class);
    }
    if (const auto schedule = topology.find("window_block_indexes");
        schedule != topology.end() && !schedule->is_null()) {
      std::vector<int> windowed;
      if (result.backbone.kind == BackboneKind::PeCoreTiny)
        throw std::invalid_argument("PE-Core-T does not admit a separate window block schedule");
      for (int index = 0; index < result.backbone.layers; ++index)
        if (std::ranges::find(result.backbone.features, index) == result.backbone.features.end())
          windowed.push_back(index);
      require("window_block_indexes", windowed);
    }
    [&]<class Config>(const Config& configuration) {
      template for (constexpr auto field : model_config_detail::members<Config>) {
        /// Unqualified destination type for converting an external configuration field.
        using Value = std::remove_cvref_t<decltype(configuration.[:field:])>;
        if constexpr (std::is_arithmetic_v<Value>)
          require(std::meta::identifier_of(field), configuration.[:field:]);
      }
    }(result);
  }
  validate_checkpoint_topology(result, metadata);
  if (!native_model_config_valid(result))
    throw std::invalid_argument("RF-DETR checkpoint has unsupported topology");
  return result;
}

void require_checkpoint_model_topology(const NativeRfDetrConfig& destination,
                                       const NativeCheckpointMetadata& metadata) {
  const auto source = checkpoint_configuration(metadata);
  // Execution resolution, selection and training policy can be requested anew.
  // Every remaining native fact participates automatically in exact topology.
  []<class Config>(const Config& admitted, const Config& selected) {
    template for (constexpr auto member : model_config_detail::members<Config>) {
      constexpr bool policy = configuration_policy_field(member);
      if constexpr (!policy)
        if (admitted.[:member:] != selected.[:member:])
          throw std::invalid_argument("exact checkpoint loading conflicts with model topology: " +
                                      std::string(std::meta::identifier_of(member)));
    }
  }(source, destination);
}

bool same_native_model_semantics(const NativeCheckpointMetadata& left,
                                 const NativeCheckpointMetadata& right) {
  if (left.class_layout != right.class_layout)
    return false;
  const auto a = checkpoint_configuration(left);
  auto b = checkpoint_configuration(right);
  // Optional metadata records supplied evidence; the admitted configuration
  // owns its effective meaning. Resolution belongs to the execution context
  // and was not persisted by format 4. Session/data identities bind that context.
  b.resolution = a.resolution;
  return a == b;
}

void validate_decoded_model_state(const DecodedNativeModelState& state) {
  if (state.metadata.encoder_pretraining &&
      !encoder_pretraining_provenance_valid(*state.metadata.encoder_pretraining))
    throw std::invalid_argument("invalid encoder pretraining provenance");
  const ResolvedClassLayout layout(state.metadata.class_layout);
  if (state.metadata.num_classes <= 0 ||
      layout.output_width() != static_cast<std::size_t>(state.metadata.num_classes))
    throw std::invalid_argument("checkpoint output width disagrees with its class layout");
  std::optional<NativeRfDetrConfig> config;
  if (!state.metadata.native_configuration.empty() || !state.metadata.preset_name.empty())
    config = checkpoint_configuration(state.metadata);
  std::optional<KeypointTensorLayout> keypoints;
  if (config)
    keypoints.emplace(config->keypoints_per_class);
  std::unordered_set<std::string_view> names;
  names.reserve(state.tensor_count());
  for (const auto& entry : state.entries()) {
    if (entry.name.empty() || entry.name.size() > 4096 || !names.insert(entry.name).second)
      throw std::invalid_argument("checkpoint tensor names must be unique and nonempty");
    if (!entry.tensor.defined())
      throw std::invalid_argument("undefined checkpoint tensor: " + entry.name);
    if (config) {
      const auto& value = *config;
      if (entry.name == "_kp_active_mask") {
        const auto supplied = KeypointTensorLayout::from_active_mask(entry.tensor);
        if (!std::ranges::equal(supplied.counts(), keypoints->counts()))
          throw std::invalid_argument("checkpoint active mask conflicts with model configuration");
        supplied.require_class_layout(layout);
      }
      if (entry.name == "transformer.decoder.keypoint_class_mask" &&
          (!value.has_keypoints() || entry.tensor.scalar_type() != torch::kBool ||
           !torch::equal(entry.tensor.to(torch::kCPU), keypoints->class_mask())))
        throw std::invalid_argument("checkpoint keypoint attention mask disagrees with schema");
      const bool dino_patch =
          entry.name == "backbone.0.encoder.encoder.embeddings.patch_embeddings.projection.weight";
      const bool pe_patch = entry.name == "backbone.0.encoder.model.patch_embed.proj.weight";
      if (dino_patch || pe_patch) {
        const std::array<int64_t, 4> expected{value.backbone.dimension, 3, value.patch_size,
                                              value.patch_size};
        if (pe_patch != (value.backbone.kind == BackboneKind::PeCoreTiny) ||
            entry.tensor.sizes() != c10::IntArrayRef(expected) || !entry.tensor.is_floating_point())
          throw std::invalid_argument(
              "checkpoint patch embedding disagrees with admitted backbone");
      }
    }
    const auto axis = detail::class_tensor_shape(entry.name);
    if (!axis)
      continue;
    if (!entry.tensor.defined() || entry.tensor.dim() != axis->rank ||
        entry.tensor.size(axis->dimension) <= 0)
      throw std::invalid_argument("invalid class-dependent checkpoint tensor: " + entry.name);
    if (axis->coordinates == detail::ClassTensorCoordinates::NamedJoints) {
      if (!config || !config->has_keypoints() ||
          entry.tensor.size(axis->dimension) != keypoints->compact_count())
        throw std::invalid_argument(
            "joint-dependent checkpoint tensor disagrees with admitted schema: " + entry.name);
      continue;
    }
    const bool classifier = axis->coordinates == detail::ClassTensorCoordinates::OutputSlots;
    const auto box_columns =
        axis->coordinates == detail::ClassTensorCoordinates::ForegroundWithBoxes ? 4 : 0;
    if (classifier || layout.record().supervision_in_foreground_order) {
      const auto expected =
          classifier ? layout.output_width() : layout.catalog()->size() + box_columns;
      if (entry.tensor.size(axis->dimension) != static_cast<std::int64_t>(expected))
        throw std::invalid_argument("class-dependent checkpoint tensor disagrees with layout: " +
                                    entry.name);
    } else if (entry.tensor.size(axis->dimension) <= box_columns) {
      throw std::invalid_argument("external supervision tensor has no class-input block: " +
                                  entry.name);
    }
  }
  if (config && config->has_keypoints()) {
    if (!names.contains("_kp_active_mask") ||
        !names.contains("transformer.decoder.keypoint_class_mask"))
      throw std::invalid_argument("keypoint checkpoint is missing its schema masks");
    keypoints->require_class_layout(layout);
  }
}

ModelStateContainer identify_model_state_container(const std::filesystem::path& checkpoint_path) {
  const auto path = selected_checkpoint_path(checkpoint_path);
  std::ifstream stream(path, std::ios::binary);
  std::array<char, 4> signature{};
  stream.read(signature.data(), signature.size());
  if (!stream)
    throw std::invalid_argument("truncated checkpoint container: " + path.string() +
                                ". Select a complete weights archive.");
  if (signature != std::array<char, 4>{'P', 'K', 3, 4})
    return static_cast<unsigned char>(signature[0]) == 0x80 && signature[1] >= 2 &&
                   signature[1] <= 5
               ? ModelStateContainer::Python
               : ModelStateContainer::Unknown;
  try {
    caffe2::serialize::PyTorchStreamReader reader(path.string());
    // InputArchive is a TorchScript archive. Python pickle archives do not
    // contain its constants/code members. Identification never loads tensors.
    const auto records = reader.getAllRecords();
    const bool native = std::ranges::any_of(records, [](const auto& name) {
      return name == "constants.pkl" || name.starts_with("code/");
    });
    if (native && reader.getRecordSize("data.pkl") > 16U * kClassLayoutByteBudget)
      throw std::invalid_argument("native checkpoint metadata exceeds admission budget");
    return native                         ? ModelStateContainer::Native
           : reader.hasRecord("data.pkl") ? ModelStateContainer::Python
                                          : ModelStateContainer::Unknown;
  } catch (const std::exception& error) {
    throw std::runtime_error("corrupt RF-DETR checkpoint archive: " + path.string() + ": " +
                             error.what());
  }
}

bool is_native_checkpoint_file(const std::filesystem::path& checkpoint_path) {
  return identify_model_state_container(checkpoint_path) == ModelStateContainer::Native;
}

ModelStateFile inspect_model_state_file(const std::filesystem::path& path) {
  const auto snapshot = common::io::FileSnapshot::Read(path);
  const auto container = identify_model_state_container(path);
  if (container == ModelStateContainer::Unknown)
    throw std::invalid_argument("Unsupported RF-DETR weights: " + path.string() +
                                ". Select a weights archive or use Resume for a training session.");
  return {snapshot, container};
}

/// Decode and validate a native CPU archive with stop checks during reads.
static DecodedNativeModelState load_native_model_state(const std::filesystem::path& checkpoint_path,
                                                       std::stop_token stop) {
  const auto selected = selected_checkpoint_path(checkpoint_path);
  const auto path = selected.string();
  const auto snapshot = mmltk::common::io::FileSnapshot::Read(selected);
  if (!is_native_checkpoint_file(selected))
    throw std::invalid_argument("not an RF-DETR native archive");
  auto admitted_archive = std::make_unique<model_state_detail::InputArchive>();
  auto& archive = *admitted_archive;
  const auto file = mmltk::common::io::FileHandle::open_readonly(path);
  const auto bytes = file.size();
  archive.load_from(
      [&](std::uint64_t offset, void* target, std::size_t count) {
        if (offset > bytes || count > bytes - offset)
          throw std::runtime_error("checkpoint archive read outside file");
        std::size_t copied = 0;
        while (copied != count) {
          if (stop.stop_requested())
            throw ArtifactPublicationCancelled{};
          const auto chunk = std::min<std::size_t>(count - copied, 1024U * 1024U);
          file.pread_all(static_cast<std::byte*>(target) + copied, chunk, offset + copied);
          copied += chunk;
        }
        return copied;
      },
      [&] { return bytes; }, torch::Device(torch::kCPU));
  if (!supported_format(mmltk::backend::ml::serialization::require_string(archive, "format"))) {
    throw std::runtime_error("RF-DETR checkpoint is not a native checkpoint: " + path);
  }
  const auto version = mmltk::backend::ml::serialization::require_int(archive, "format_version");
  if (version != 4 && version != kNativeCheckpointFormatVersion) {
    throw std::runtime_error("unsupported RF-DETR native checkpoint format version " +
                             std::to_string(version) + ": " + path);
  }
  DecodedNativeModelState result;
  auto& metadata = result.metadata;
  if (version == kNativeCheckpointFormatVersion) {
    metadata.native_configuration = mmltk::backend::ml::serialization::require_string(
        archive,
        model_state_detail::metadata_key<^^NativeCheckpointMetadata::native_configuration>);
    static_cast<void>(decode_checkpoint_configuration(metadata.native_configuration));
  }
  model_state_detail::visit_archive_scalars(
      metadata, [&]<std::meta::info Field, class Value>(const char* key, Value& value) {
        /// Common archive helpers for reading bounded model metadata and state entries.
        namespace io = mmltk::backend::ml::serialization;
        if constexpr (model_state_detail::query_field<Field>)
          value = io::require_int(archive, key);
        else if (const auto saved = io::read_optional_value<Value>(archive, key))
          value = *saved;
        else if constexpr (Field == ^^NativeCheckpointMetadata::source_kind)
          value = "native";
        else if constexpr (Field == ^^NativeCheckpointMetadata::source_path)
          value = path;
      });
  c10::IValue provenance;
  if (archive.try_read(model_state_detail::provenance_key, provenance)) {
    if (!provenance.isTensor())
      throw std::runtime_error("invalid encoder pretraining CBOR metadata");
    metadata.encoder_pretraining =
        mmltk::backend::ml::serialization::read_cbor_record<EncoderPretrainingProvenance>(
            provenance.toTensor(), {.max_items = 32, .max_depth = 4},
            "invalid encoder pretraining CBOR extent", "invalid encoder pretraining provenance");
    if (!encoder_pretraining_provenance_valid(*metadata.encoder_pretraining))
      throw std::runtime_error("invalid encoder pretraining provenance");
  }
  validate_queries(metadata, path, true);
  metadata.class_layout = decode_class_layout(mmltk::backend::ml::serialization::require_string(
      archive, model_state_detail::metadata_key<^^NativeCheckpointMetadata::class_layout>));
  if (metadata.num_classes < 0 ||
      static_cast<std::size_t>(metadata.num_classes) != metadata.class_layout.slots.size())
    throw std::runtime_error("native checkpoint output width disagrees with class layout");
  metadata.for_each_optional_field([&archive]<class Name, class Optional>(const Name& name,
                                                                          Optional& field) {
    field = mmltk::backend::ml::serialization::read_optional_value<typename Optional::value_type>(
        archive, name);
  });
  model_state_detail::InputArchive state_archive;
  archive.read("state", state_archive);
  std::vector<NormalizedModelStateEntry> entries;
  model_state_detail::read_indexed_state(
      state_archive, stop,
      [&](int64_t count) {
        if (count < 0 || count > 100000)
          throw std::runtime_error("RF-DETR checkpoint entry_count is negative: " + path);
        entries.reserve(static_cast<std::size_t>(count));
      },
      [&](std::size_t, std::string name) -> torch::Tensor& {
        return entries.emplace_back(NormalizedModelStateEntry{std::move(name), {}}).tensor;
      });
  result.replace_entries(std::move(entries));
  if (version == 4) {
    const auto converted = checkpoint_configuration(metadata);
    if (converted.backbone.kind != BackboneKind::DinoV2Small || converted.has_keypoints() ||
        converted.dec_layers == 0 || metadata.class_layout.foreground.keypoints)
      throw std::invalid_argument(
          "native format 4 contains topology outside its historical schema");
    metadata.native_configuration = encode_checkpoint_configuration(converted);
  }
  validate_decoded_model_state(result);
  result.retain_admitted_archive(std::move(admitted_archive));
  snapshot.RequireUnchanged(selected);
  return result;
}

namespace {
/// Adapt verified checkpoint queries per group when encoder evidence establishes the grouping.
void normalize_legacy_official_queries(DecodedNativeModelState& state,
                                       const NativeRfDetrConfig& config) {
  const int64_t rows = static_cast<int64_t>(config.num_queries) * config.group_detr;
  const std::array specifications{
    std::pair{detail::kQueryFeatureWeight, static_cast<int64_t>(config.hidden_dim)},
    std::pair{detail::kReferencePointWeight, int64_t{4}}};
  auto entries = state.consume_entries();
  std::array<NormalizedModelStateEntry*, specifications.size()> queries{};
  int64_t source_rows = 0;
  for (std::size_t index = 0; index < specifications.size(); ++index) {
    const auto& [name, width] = specifications[index];
    const auto found = std::ranges::find(entries, name, &NormalizedModelStateEntry::name);
    if (found == entries.end() || !found->tensor.defined() || found->tensor.dim() != 2 ||
        found->tensor.size(0) < rows || found->tensor.size(1) != width ||
        (source_rows && found->tensor.size(0) != source_rows))
      throw std::invalid_argument("verified legacy asset has incompatible query tensor: " +
                                  std::string(name));
    queries[index] = &*found;
    source_rows = found->tensor.size(0);
  }
  // Only hash-verified published assets enter this path. Their complete,
  // matching encoder head inventories establish the missing group layout, as
  // in pinned upstream weights.load_pretrain_weights. A flat prefix would mix
  // groups when a published model uses fewer queries than its checkpoint.
  const std::array<std::pair<std::string, std::string_view>, 2> heads{
    {{detail::kEncoderClassAxis.prefix(), "weight"},
     {"transformer.enc_out_bbox_embed.", "layers.0.weight"}}};
  std::array<std::unordered_set<int64_t>, 2> groups;
  int64_t maximum_group = -1;
  for (const auto& entry : entries) {
    for (std::size_t index = 0; index < heads.size(); ++index) {
      const auto& [prefix, suffix] = heads[index];
      std::string_view name(entry.name);
      if (!name.starts_with(prefix))
        continue;
      name.remove_prefix(prefix.size());
      const auto end = name.find('.');
      if (end == std::string_view::npos || name.substr(end + 1) != suffix)
        continue;
      int64_t group = -1;
      const auto parsed = std::from_chars(name.data(), name.data() + end, group);
      if (parsed.ec != std::errc{} || parsed.ptr != name.data() + end || group < 0 ||
          group >= source_rows)
        continue;
      groups[index].insert(group);
      maximum_group = std::max(maximum_group, group);
    }
  }
  const auto source_groups = maximum_group + 1;
  const bool known_groups = source_groups > 0 && groups[0] == groups[1] &&
                            std::ssize(groups[0]) == source_groups &&
                            source_rows % source_groups == 0;
  if (source_rows > rows) {
    for (auto* query : queries) {
      if (known_groups) {
        const auto source_queries = source_rows / source_groups;
        if (config.group_detr > source_groups || config.num_queries > source_queries)
          throw std::invalid_argument(
              "verified legacy asset cannot expand its published query layout");
        const auto width = query->tensor.size(1);
        query->tensor = query->tensor.view({source_groups, source_queries, width})
                            .narrow(0, 0, config.group_detr)
                            .narrow(1, 0, config.num_queries)
                            .contiguous()
                            .view({rows, width});
      } else {
        // Preserve upstream's legacy fallback when the published inventory does
        // not establish a complete group layout.
        query->tensor = query->tensor.narrow(0, 0, rows).clone();
      }
    }
  }
  state.replace_entries(std::move(entries));
}

/// Remove the unused pose projection only after verifying its complete expected tensor inventory.
void normalize_legacy_keypoint_projection(DecodedNativeModelState& state,
                                          const NativeRfDetrConfig& config) {
  constexpr std::string_view prefix = "keypoint_head.keypoint_proj.";
  if (std::ranges::none_of(state.entries(),
                           [&](const auto& entry) { return entry.name.starts_with(prefix); }))
    return;
  // The pinned Preview checkpoint retains this unused pre-GroupPose head
  // (upstream models/weights.py). Admit its complete verified inventory only.
  const KeypointTensorLayout keypoints(config.keypoints_per_class);
  if (!config.has_keypoints() || config.hidden_dim != 256 || config.num_classes != 2 ||
      config.keypoints_per_class.size() != 2 || keypoints.compact_count() != 17 ||
      keypoints.maximum_joints() != 17)
    throw std::invalid_argument("legacy GroupPose projection disagrees with admitted topology");
  constexpr std::array<int64_t, 2> hidden_weight{256, 256}, projection_weight{238, 256};
  constexpr std::array<int64_t, 1> hidden_bias{256}, projection_bias{238};
  const std::array<std::pair<std::string_view, c10::IntArrayRef>, 4> expected{{
    {"keypoint_head.keypoint_proj.0.weight", hidden_weight},
    {"keypoint_head.keypoint_proj.0.bias", hidden_bias},
    {"keypoint_head.keypoint_proj.2.weight", projection_weight},
    {"keypoint_head.keypoint_proj.2.bias", projection_bias},
  }};
  std::array<bool, 4> seen{};
  for (const auto& entry : state.entries()) {
    if (!entry.name.starts_with(prefix))
      continue;
    const auto found = std::ranges::find_if(
        expected, [&](const auto& specification) { return specification.first == entry.name; });
    if (found == expected.end())
      throw std::invalid_argument("unknown legacy GroupPose projection tensor: " + entry.name);
    const auto index = static_cast<std::size_t>(found - expected.begin());
    if (seen[index] || !entry.tensor.defined() || entry.tensor.scalar_type() != torch::kFloat32 ||
        entry.tensor.sizes() != found->second)
      throw std::invalid_argument("invalid legacy GroupPose projection tensor: " + entry.name);
    seen[index] = true;
  }
  if (!std::ranges::all_of(seen, [](bool supplied) { return supplied; }))
    throw std::invalid_argument("incomplete legacy GroupPose projection");
  auto entries = state.consume_entries();
  std::erase_if(entries, [&](const auto& entry) { return entry.name.starts_with(prefix); });
  state.replace_entries(std::move(entries));
}
}  // namespace

DecodedNativeModelState decode_model_state(const std::filesystem::path& checkpoint_path,
                                           std::shared_ptr<const ClassArtifactAdmission> admission,
                                           const std::filesystem::path& class_layout_path,
                                           std::stop_token stop) {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  const auto selected = selected_checkpoint_path(checkpoint_path);
  const auto [snapshot, container] = inspect_model_state_file(selected);
  const bool native = container == ModelStateContainer::Native;
  if (!admission)
    admission = std::make_shared<const ClassArtifactAdmission>(selected, class_layout_path, nullptr,
                                                               stop, !native);
  if (!admission->Matches(selected, class_layout_path, stop))
    throw std::runtime_error("checkpoint admission does not match selected artifact");
  admission->RequireUnchanged(stop);
  const auto& digests = admission->file();
  if (digests->snapshot != snapshot)
    throw std::runtime_error("checkpoint changed during archive identification");
  digests->snapshot.RequireUnchanged(selected);
  DecodedNativeModelState result;
  bool normalize_legacy_queries = false;
  if (native) {
    result = load_native_model_state(selected, stop);
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
  } else {
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
    result = decode_upstream_python_model_state(selected);
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    const bool lacks_query_layout =
        result.metadata.num_queries <= 0 && result.metadata.native_configuration.empty() &&
        (result.metadata.external_topology.empty() ||
         !nlohmann::json::parse(result.metadata.external_topology).contains("group_detr"));
    result.metadata.source_kind = "upstream-python";
    result.metadata.source_path = selected.string();
    const PresetCatalogEntry* preset = nullptr;
    for (const auto& asset : weight_catalog())
      if (asset.md5_hash == digests->md5) {
        preset = find_model_preset_by_weight_filename(asset.filename);
        break;
      }
    if (!preset && !result.metadata.native_configuration.empty())
      preset = find_preset_catalog_entry(
          decode_checkpoint_configuration(result.metadata.native_configuration).preset_name);
    if (!preset)
      preset = find_model_preset_by_weight_filename(selected.filename().string());
    if (preset == nullptr) {
      preset = infer_model_preset_from_path(selected);
    }
    if (!preset)
      preset = infer_state_preset(result.entries());
    if (preset != nullptr) {
      result.metadata.preset_name = std::string(preset->preset_name);
      result.metadata.num_classes = preset->class_count;
      if (result.metadata.num_queries <= 0) {
        result.metadata.num_queries = preset->query_count;
      }
      if (result.metadata.num_select <= 0) {
        result.metadata.num_select = preset->selected_query_count;
      }
    }
    for (const auto& entry : result.entries()) {
      if (const auto axis = detail::kDecoderClassAxis.Match(entry.name);
          axis && entry.tensor.defined() && entry.tensor.dim() > axis->dimension) {
        result.metadata.num_classes = entry.tensor.size(axis->dimension);
        break;
      }
    }
    if (result.metadata.class_layout.slots.empty()) {
      auto evidence = std::move(result.metadata.class_layout.class_name_evidence);
      result.metadata.class_layout =
          unresolved_class_layout(static_cast<std::size_t>(result.metadata.num_classes));
      result.metadata.class_layout.class_name_evidence = std::move(evidence);
    }
    for (const auto& asset : weight_catalog()) {
      if (asset.md5_hash != digests->md5)
        continue;
      normalize_legacy_queries = lacks_query_layout;
      if (asset.classifier_width != result.metadata.num_classes)
        throw std::invalid_argument(
            "verified asset classifier width disagrees with its hash-bound evidence");
      const auto embedded = result.metadata.class_layout;
      auto source_evidence = std::move(result.metadata.class_layout.class_name_evidence);
      const ClassLayoutProvenance provenance{ClassLayoutOrigin::VerifiedAsset,
                                             std::string(asset.filename),
                                             mmltk::common::io::sha256_hex(digests->sha256)};
      switch (asset.class_layout) {
        case OfficialClassLayout::CocoSparse:
          result.metadata.class_layout = coco_class_layout(provenance);
          break;
        case OfficialClassLayout::PersonActiveFirst:
        case OfficialClassLayout::PersonBackgroundFirst: {
          auto& layout = result.metadata.class_layout;
          layout.foreground.names = {{"person"}};
          layout.foreground.keypoints.emplace(
              1U, mmltk::backend::data::catalog::coco_person_keypoint_schema());
          layout.slots.assign(asset.classifier_width, {ClassSlotRole::Unused, std::nullopt});
          const auto foreground_slot =
              asset.class_layout == OfficialClassLayout::PersonActiveFirst ? 0U : 1U;
          if (foreground_slot >= layout.slots.size())
            throw std::invalid_argument("verified person asset has an invalid foreground slot");
          layout.slots[foreground_slot] = {ClassSlotRole::Foreground, 0U};
          const auto background_slot =
              asset.class_layout == OfficialClassLayout::PersonActiveFirst ? 1U : 0U;
          if (background_slot >= layout.slots.size())
            throw std::invalid_argument("verified person asset has an invalid background slot");
          layout.slots[background_slot] = {ClassSlotRole::Background, std::nullopt};
          layout.no_object = NoObjectEncoding::ExplicitBackground;
          layout.provenance = provenance;
          break;
        }
        case OfficialClassLayout::Unresolved:
          throw std::invalid_argument("registered official asset has ambiguous class evidence");
      }
      result.metadata.class_layout.class_name_evidence = std::move(source_evidence);
      if (ResolvedClassLayout(embedded).semantic()) {
        auto expected = result.metadata.class_layout;
        auto supplied = embedded;
        expected.provenance = supplied.provenance;
        if (expected != supplied)
          throw std::invalid_argument(
              "official checkpoint class layout conflicts with hash-bound evidence");
      }
      break;
    }
    const ResolvedClassLayout layout(result.metadata.class_layout);
    if (layout.output_width() != static_cast<std::size_t>(result.metadata.num_classes))
      throw std::runtime_error("external checkpoint output width disagrees with class layout");
#else
    throw std::runtime_error(
        "RF-DETR upstream Python checkpoint loading is disabled at build time: " +
        selected.string());
#endif
  }
  result.metadata.class_layout = admission->Resolve(
      result.metadata.num_classes, std::optional{result.metadata.class_layout}, stop);
  if (!native && !result.metadata.preset_name.empty()) {
    auto config = checkpoint_configuration(result.metadata);
    const auto active = std::ranges::find(result.entries(), std::string_view("_kp_active_mask"),
                                          &NormalizedModelStateEntry::name);
    if (active != result.entries().end()) {
      const auto keypoints = KeypointTensorLayout::from_active_mask(active->tensor);
      const auto counts = keypoints.counts();
      if (!config.has_keypoints() && !counts.empty())
        throw std::invalid_argument("active joint mask on a non-keypoint model");
      if (!result.metadata.native_configuration.empty() &&
          !std::ranges::equal(counts, config.keypoints_per_class))
        throw std::invalid_argument("native configuration conflicts with active joint mask");
      config.keypoints_per_class.assign(counts.begin(), counts.end());
      if (counts.empty()) {
        auto entries = result.consume_entries();
        std::erase_if(entries, [](const auto& entry) { return entry.name == "_kp_active_mask"; });
        result.replace_entries(std::move(entries));
      }
    }
    KeypointTensorLayout(config.keypoints_per_class)
        .require_class_layout(ResolvedClassLayout(result.metadata.class_layout));
    if (normalize_legacy_queries)
      normalize_legacy_official_queries(result, config);
    normalize_legacy_keypoint_projection(result, config);
    result.metadata.native_configuration = encode_checkpoint_configuration(config);
    // External keypoint counts may be stale after upstream head resizing. The
    // tensor mask is authoritative; discard only that superseded optional field.
    if (!result.metadata.external_topology.empty()) {
      auto topology = nlohmann::json::parse(result.metadata.external_topology);
      topology.erase("num_keypoints_per_class");
      result.metadata.external_topology = topology.dump();
    }
  }
  validate_decoded_model_state(result);
  digests->snapshot.RequireUnchanged(selected);
  admission->RequireUnchanged(stop);
  result.class_artifact = std::move(admission);
  return result;
}

DecodedNativeModelState decode_native_model_state(const std::filesystem::path& checkpoint_path,
                                                  std::stop_token stop) {
  auto admission = std::make_shared<const ClassArtifactAdmission>(
      checkpoint_path, std::filesystem::path{}, nullptr, stop);
  auto result = load_native_model_state(admission->artifact_path(), stop);
  result.metadata.class_layout =
      admission->Resolve(result.metadata.num_classes, result.metadata.class_layout, stop);
  result.class_artifact = std::move(admission);
  return result;
}

ResolvedModelState resolve_model_state(const std::filesystem::path& weights_path,
                                       const std::string_view preset_name, const int resolution,
                                       const std::filesystem::path& class_layout_path,
                                       std::shared_ptr<const ClassArtifactAdmission> admission,
                                       std::stop_token stop) {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  const auto selected = selected_checkpoint_path(weights_path);
  auto state = decode_model_state(selected, std::move(admission), class_layout_path, stop);
  auto artifacts = resolve_admitted_model_artifacts(state, selected, preset_name, resolution,
                                                    class_layout_path, stop);
  return {.artifacts = std::move(artifacts), .model_state = std::move(state)};
}

ResolvedModelArtifacts resolve_admitted_model_artifacts(
    const DecodedNativeModelState& state, const std::filesystem::path& weights_path,
    std::string_view preset_name, int resolution, const std::filesystem::path& class_layout_path,
    std::stop_token stop) {
  if (!state.class_artifact)
    throw std::invalid_argument("model resolution requires admitted file evidence");
  state.class_artifact->RequireUnchanged(stop);
  const auto selected = selected_checkpoint_path(weights_path);
  if (common::io::resolved_file_entry(selected) !=
      common::io::resolved_file_entry(state.class_artifact->artifact_path()))
    throw std::invalid_argument("model resolution path differs from admitted state");
  auto evidence = state.class_artifact;
  if (!class_layout_path.empty() &&
      common::io::resolved_file_entry(class_layout_path) !=
          common::io::resolved_file_entry(evidence->descriptor_path()))
    evidence = std::make_shared<const ClassArtifactAdmission>(selected, class_layout_path,
                                                              evidence->file(), stop);
  const PresetCatalogEntry* preset = nullptr;
  if (!state.metadata.preset_name.empty()) {
    preset = find_preset_catalog_entry(state.metadata.preset_name);
  }
  // External pretrained inference already ran in decode_model_state. Native
  // artifacts use embedded metadata or the caller's explicit preset.
  if (preset == nullptr && !preset_name.empty()) {
    preset = find_preset_catalog_entry(preset_name);
  }
  if (preset == nullptr && state.metadata.native_configuration.empty()) {
    throw std::runtime_error("unable to resolve RF-DETR weights preset");
  }
  ResolvedModelArtifacts result;
  result.input_kind =
      state.metadata.source_kind == "upstream-python" ? "upstream-python" : "native-pt";
  result.encoder_pretraining = state.metadata.encoder_pretraining;
  result.input_path = selected;
  result.weights_path = selected;
  result.artifact_root = selected.parent_path();
  result.preset_name =
      preset ? std::string(preset->preset_name)
             : decode_checkpoint_configuration(state.metadata.native_configuration).preset_name;
  result.model_id = selected.stem().string();
  result.class_layout =
      evidence == state.class_artifact
          ? state.metadata.class_layout
          : evidence->Resolve(state.metadata.num_classes, state.metadata.class_layout, stop);
  result.artifact_sha256 = mmltk::common::io::sha256_hex(state.class_artifact->file()->sha256);
  auto configured_metadata = state.metadata;
  if (configured_metadata.native_configuration.empty() && configured_metadata.preset_name.empty() &&
      preset) {
    configured_metadata.preset_name = std::string(preset->preset_name);
    if (configured_metadata.num_queries <= 0)
      configured_metadata.num_queries = preset->query_count;
    if (configured_metadata.num_select <= 0)
      configured_metadata.num_select = preset->selected_query_count;
  }
  result.config = checkpoint_configuration(configured_metadata);
  if (state.metadata.num_classes > 0) {
    result.config.num_classes = static_cast<int>(state.metadata.num_classes);
  }
  result.source_num_queries = state.metadata.num_queries > 0
                                  ? static_cast<int>(state.metadata.num_queries)
                                  : result.config.num_queries;
  result.source_num_select = state.metadata.num_select > 0
                                 ? static_cast<int>(state.metadata.num_select)
                                 : result.config.num_select;
  result.automatic_num_queries_cap = result.config.num_queries;
  if (!preset_name.empty() && result.config.preset_name != preset_name) {
    const auto* declared = find_preset_catalog_entry(preset_name);
    if (declared == nullptr) {
      throw std::runtime_error("unknown RF-DETR preset override: " + std::string(preset_name));
    }
    const auto classes = result.config.num_classes;
    result.config = native_config_from_preset(*declared);
    result.config.num_classes = classes;
    result.automatic_num_queries_cap = result.config.num_queries;
  }
  result.config.num_queries = result.source_num_queries;
  result.config.num_select = result.source_num_select;
  if (resolution > 0) {
    result.config.resolution = resolution;
  }
  validate_checkpoint_topology(result.config, state.metadata);
  apply_checkpoint_detection_overrides(result.config, state.metadata);
  if (!native_model_config_valid(result.config))
    throw std::invalid_argument("RF-DETR artifact has invalid task or head configuration");
  return result;
}

void NativeCheckpointMetadata::capture_required(const NativeRfDetrConfig& config) {
  model_config_detail::visit_fields<model_config_detail::members<NativeCheckpointMetadata>>(
      [&]<auto member>() {
        /// Native checkpoint member type receiving projected evidence.
        using Target = typename[:std::meta::type_of(member):];
        if constexpr (!model_state_detail::is_optional<Target>) {
          constexpr auto source = model_config_detail::matching_field<NativeRfDetrConfig>(
              std::meta::identifier_of(member));
          if constexpr (source != ^^void) {
            /// Declared type of the corresponding source metadata member.
            using Source = typename[:std::meta::type_of(source):];
            static_assert(std::is_same_v<Target, Source> ||
                              (std::is_same_v<Target, int64_t> && std::is_same_v<Source, int>),
                          "incompatible required checkpoint field");
            this->[:member:] = config.[:source:];
          }
        }
      });
}

NativeCheckpointMetadata make_native_checkpoint_metadata(const ResolvedModelArtifacts& artifacts,
                                                         const int64_t num_classes) {
  NativeCheckpointMetadata metadata;
  metadata.class_layout = artifacts.class_layout;
  metadata.encoder_pretraining = artifacts.encoder_pretraining;
  metadata.capture_required(artifacts.config);
  metadata.source_kind = artifacts.input_kind;
  metadata.source_path = artifacts.input_path.string();
  metadata.num_classes = num_classes;
  capture_checkpoint_detection_metadata(metadata, artifacts.config);
  metadata.native_configuration = encode_checkpoint_configuration(artifacts.config);
  return metadata;
}

ResolvedModelArtifacts resolve_model_artifacts(const std::filesystem::path& weights_path,
                                               std::string_view preset_name, int resolution) {
  return resolve_model_state(weights_path, preset_name, resolution).artifacts;
}
}  // namespace mmltk::backend::models::rfdetr
