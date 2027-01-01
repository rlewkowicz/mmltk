#pragma once
#include <array>
#include <cstdint>
#include "backend/models/rfdetr/contract/model_config.h"
#include <filesystem>
#include <memory>
#include <functional>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/class_layout.h"
#include "class_artifact.h"
#include "common/io/file_digest.h"
#include <stop_token>
#include "artifacts/model_state_load.h"
#include <torch/serialize/input-archive.h>

/// Derives checkpoint keys and scalar projections from canonical metadata and configuration
/// declarations.
namespace mmltk::backend::models::rfdetr::model_state_detail {
/// Classifies ordinary metadata members as required by default.
template <class T>
inline constexpr bool is_optional = false;
/// Recognizes optional checkpoint evidence for separate presence-aware traversal.
template <class T>
inline constexpr bool is_optional<std::optional<T>> = true;
}  // namespace mmltk::backend::models::rfdetr::model_state_detail

namespace mmltk::backend::models::rfdetr {
/// Identifies native RF-DETR archives in the serialized format marker.
inline constexpr const char* kNativeCheckpointFormat = "mmltk.rfdetr.native_checkpoint";
/// Specifies version five for native checkpoints containing the complete canonical configuration.
inline constexpr int64_t kNativeCheckpointFormatVersion = 5;

/// Combines native configuration, class layout and optional external evidence for checkpoint
/// admission.
struct NativeCheckpointMetadata {
  /// Preserves the meaning of each physical classifier output across loading and transfer.
  ModelClassLayout class_layout;
  /// Names the catalog preset used to interpret weights lacking full native configuration.
  std::string preset_name;
  /// Identifies the originating model artifact kind for checkpoint provenance.
  std::string source_kind;
  /// Records the source weights location carried forward from resolved artifacts.
  std::string source_path;
  /// Retains optional validated evidence of the encoder’s pretrained initialization.
  std::optional<EncoderPretrainingProvenance> encoder_pretraining;
  /// Stores the complete bounded native configuration as JSON in the current checkpoint format.
  std::string native_configuration;
  /// Retains external topology evidence to check against admitted settings without replacing them.
  std::string external_topology;
  /// Records the required classifier output width for layout and tensor validation.
  int64_t num_classes = 0;
  /// Records the source number of queries per group for model resolution.
  int64_t num_queries = 0;
  /// Preserves the source limit on retained ranked predictions.
  int64_t num_select = 0;
  /// Provides optional external evidence of windows per image axis for topology validation.
  /// Supplied facts constrain catalog validation without overriding configuration.
  std::optional<int64_t> topology_num_windows;
  /// Records a declared self-attention head count when it cannot be recovered from weights.
  std::optional<int64_t> topology_sa_nheads;
  /// Records a declared cross-attention head count for comparison with the selected topology.
  std::optional<int64_t> topology_ca_nheads;
  /// Preserves whether the external topology predicts box deltas relative to base extents.
  std::optional<bool> topology_bbox_reparam;
  /// Preserves whether the external decoder reuses its initial reference projection.
  std::optional<bool> topology_lite_refpoint_refine;
  /// Records an optional objective choice to sum instead of average supervision over query groups.
  std::optional<bool> sum_group_losses;
  /// Carries the source’s varifocal classification selection when supplied.
  std::optional<bool> use_varifocal_loss;
  /// Carries the source’s position-supervised classification selection when supplied.
  std::optional<bool> use_position_supervised_loss;
  /// Preserves the optional independently weighted binary classification policy.
  std::optional<bool> ia_bce_loss;
  /// Records whether intermediate decoder outputs participate in the checkpoint’s objective.
  std::optional<bool> aux_loss;
  /// Preserves the divisor controlling the sampled mask point budget.
  std::optional<int64_t> mask_point_sample_ratio;
  /// Supplies the optional focal class balancing factor used by the source model.
  std::optional<double> focal_alpha;
  /// Preserves the source classification contribution to the weighted objective.
  std::optional<double> cls_loss_coef;
  /// Preserves the source coefficient for matched box coordinate error.
  std::optional<double> bbox_loss_coef;
  /// Preserves the source coefficient for matched generalized overlap error.
  std::optional<double> giou_loss_coef;
  /// Carries the sampled foreground cross-entropy coefficient from segmentation training.
  std::optional<double> mask_ce_loss_coef;
  /// Carries the mask Dice coefficient from segmentation training.
  std::optional<double> mask_dice_loss_coef;
  /// Retains the optional normalized joint coordinate loss coefficient.
  std::optional<double> keypoint_l1_loss_coef;
  /// Retains the optional joint findability loss coefficient.
  std::optional<double> keypoint_findable_loss_coef;
  /// Retains the optional joint visibility loss coefficient.
  std::optional<double> keypoint_visible_loss_coef;
  /// Retains the optional Gaussian joint localization coefficient.
  std::optional<double> keypoint_nll_loss_coef;
  /// Specifies the source classification weight for bipartite assignment when declared.
  std::optional<double> set_cost_class;
  /// Specifies the source coordinate-distance weight for bipartite assignment when declared.
  std::optional<double> set_cost_bbox;
  /// Specifies the source generalized overlap weight for bipartite assignment when declared.
  std::optional<double> set_cost_giou;
  /// Copies required like-named configuration fields with compile-time type checks and supported
  /// integer widening.
  void capture_required(const NativeRfDetrConfig& config);

  /// Visits optional detection settings by archive key while skipping topology evidence.
  template <class Self, class Visitor>
  void for_each_detection_field(this Self&& self, Visitor&& visitor) {
    self.template for_each_field<false>(std::forward<Visitor>(visitor));
  }

  /// Visits both detection and topology scalar options without including structured provenance.
  template <class Self, class Visitor>
  void for_each_optional_field(this Self&& self, Visitor&& visitor) {
    self.template for_each_field<true>(std::forward<Visitor>(visitor));
  }

private:
  /// Dispatches reflected scalar bindings in declaration order under the selected topology policy.
  template <bool IncludeTopology, class Self, class Visitor>
  void for_each_field(this Self&& self, Visitor&& visitor);
};

namespace model_state_detail {
/// Derives the persistent archive key from the declared metadata member name.
template <std::meta::info Field>
inline constexpr auto metadata_key = std::define_static_string(std::meta::identifier_of(Field));
/// Names the CBOR encoder provenance entry using the corresponding metadata key.
inline constexpr auto provenance_key = std::define_static_string(
    std::string(metadata_key<^^NativeCheckpointMetadata::encoder_pretraining>) + "_cbor");
/// Identifies query and selection counts for dedicated archive validation.
template <std::meta::info Field>
inline constexpr bool query_field = Field == ^^NativeCheckpointMetadata::num_queries ||
                                    Field == ^^NativeCheckpointMetadata::num_select;

/// Visits required string and integer metadata separately from structured and optional fields.
template <class Metadata, class Visitor>
void visit_archive_scalars(Metadata& metadata, Visitor&& visitor) {
  model_config_detail::visit_fields<model_config_detail::members<NativeCheckpointMetadata>>(
      [&]<auto field> {
        /// Checks the reflected field type before passing an archive scalar to the visitor.
        using Value = typename[:std::meta::type_of(field):];
        if constexpr (!is_optional<Value> &&
                      field != ^^NativeCheckpointMetadata::class_layout&& field !=
                          ^^NativeCheckpointMetadata::native_configuration&& field !=
                          ^^NativeCheckpointMetadata::external_topology) {
          static_assert(std::is_same_v<Value, std::string> || std::is_same_v<Value, int64_t>);
          visitor.template operator()<field>(metadata_key<field>, metadata.[:field:]);
        }
      });
}

/// Admits the entry count before filling callback-provided tensor destinations and honors
/// cancellation between entries.
void read_indexed_state(torch::serialize::InputArchive&, std::stop_token,
                        std::function_ref<void(int64_t)> admit,
                        std::function_ref<torch::Tensor&(std::size_t, std::string)> destination);

/// Links one optional metadata value to its authoritative native configuration member.
struct ScalarBinding final {
  /// Identifies the checkpoint member reporting an optional scalar fact.
  std::meta::info evidence;
  /// Identifies the matching native field used for comparison or projection.
  std::meta::info native;
  /// Distinguishes topology evidence from fields that configure detection behavior.
  bool topology;
};

/// Builds unique typed metadata bindings at compile time and rejects ambiguous or incompatible
/// fields.
inline constexpr auto scalar_bindings = [] consteval {
  constexpr auto fields = [] consteval {
    std::vector<std::meta::info> result;
    model_config_detail::visit_fields<model_config_detail::members<NativeCheckpointMetadata>>(
        [&]<auto member>() {
          /// Selects optional scalar evidence while excluding structured encoder pretraining
          /// provenance.
          using Field = typename[:std::meta::type_of(member):];
          if constexpr (is_optional<Field> &&
                        !std::is_same_v<Field, std::optional<EncoderPretrainingProvenance>>)
            result.push_back(member);
        });
    return std::define_static_array(result);
  }();
  constexpr std::string_view prefix = "topology_";
  std::array<ScalarBinding, fields.size()> result{};
  std::size_t count = 0;
  for (auto evidence : fields) {
    auto name = std::meta::identifier_of(evidence);
    const bool topology = name.starts_with(prefix);
    if (topology)
      name.remove_prefix(prefix.size());
    const auto native = model_config_detail::field_named<NativeRfDetrConfig>(name);
    const auto target = std::meta::dealias(std::meta::type_of(native));
    const auto optional = std::meta::dealias(std::meta::type_of(evidence));
    if (!((optional == (^^std::optional<bool>) && target == ^^bool) ||
          (optional == (^^std::optional<double>) && target == ^^double) ||
          (optional == (^^std::optional<int64_t>) &&
           (target == std::meta::dealias(^^int64_t) || (topology && target == ^^int)))))
      throw "checkpoint scalar and native configuration fields disagree";
    for (std::size_t i = 0; i < count; ++i)
      if (result[i].native == native)
        throw "ambiguous checkpoint scalar";
    result[count++] = {evidence, native, topology};
  }
  return result;
}();
}  // namespace model_state_detail

template <bool IncludeTopology, class Self, class Visitor>
void NativeCheckpointMetadata::for_each_field(this Self&& self, Visitor&& visitor) {
  model_config_detail::visit_fields<model_state_detail::scalar_bindings>([&]<auto binding>() {
    if constexpr (IncludeTopology || !binding.topology) {
      visitor(model_state_detail::metadata_key<binding.evidence>, self.[:binding.evidence:]);
    }
  });
}

/// Owns normalized checkpoint tensors and optional retained archive storage for a single admission.
class DecodedNativeModelState {
public:
  /// Creates an empty decoded payload ready to receive normalized entries.
  DecodedNativeModelState();
  /// Releases the normalized entry inventory and any retained native archive.
  ~DecodedNativeModelState();
  /// Transfers decoded tensor storage and admitted file evidence to a new owner.
  DecodedNativeModelState(DecodedNativeModelState&&) noexcept;
  /// Takes over another decoded state and releases this owner’s previous payload.
  DecodedNativeModelState& operator=(DecodedNativeModelState&&) noexcept;
  /// Prevents copying archive custody and the potentially large tensor inventory.
  DecodedNativeModelState(const DecodedNativeModelState&) = delete;
  /// Disallows implicit duplication of an admitted model state.
  DecodedNativeModelState& operator=(const DecodedNativeModelState&) = delete;
  /// Describes the resolved source schema, model configuration and training evidence.
  NativeCheckpointMetadata metadata;
  /// Shares the admitted artifact and descriptor evidence used to verify subsequent resolution.
  std::shared_ptr<const ClassArtifactAdmission> class_artifact;
  /// Counts the normalized entries currently held by this state.
  [[nodiscard]] std::size_t tensor_count() const noexcept;
  /// Takes ownership of an already normalized tensor inventory.
  explicit DecodedNativeModelState(std::vector<NormalizedModelStateEntry> entries);
  /// Borrows the entry vector until replacement, consumption or release of the decoded payload.
  [[nodiscard]] const std::vector<NormalizedModelStateEntry>& entries() const noexcept;
  /// Returns the retained input archive pointer or null if no archive is held.
  [[nodiscard]] torch::serialize::InputArchive* admitted_archive() const noexcept;
  /// Takes exclusive ownership of a native input archive, replacing any prior one.
  void retain_admitted_archive(std::unique_ptr<torch::serialize::InputArchive> archive);
  /// Moves the normalized entry vector to the caller independently of the retained archive.
  [[nodiscard]] std::vector<NormalizedModelStateEntry> consume_entries();
  /// Clears normalized entries and releases the native archive while preserving metadata and file
  /// evidence.
  void release_admission() noexcept;
  /// Replaces the normalized inventory without changing the admitted metadata.
  void replace_entries(std::vector<NormalizedModelStateEntry> entries);

private:
  struct Impl;
  /// Owns the private normalized vector and native archive independently of public schema evidence.
  std::unique_ptr<Impl> impl_;
};

/// Pairs a resolved model configuration with the decoded tensors that established it.
struct ResolvedModelState {
  /// Contains the selected topology, class interpretation and artifact provenance.
  ResolvedModelArtifacts artifacts;
  /// Keeps admitted tensor and archive storage available for subsequent loading.
  DecodedNativeModelState model_state;
};

/// Serializes a valid native configuration to bounded JSON and rejects oversized encoded output.
[[nodiscard]] std::string encode_checkpoint_configuration(const NativeRfDetrConfig&);
/// Decodes bounded native JSON and rejects missing, malformed or semantically invalid
/// configuration.
[[nodiscard]] NativeRfDetrConfig decode_checkpoint_configuration(std::string_view);
/// Reconciles native configuration or an admitted preset with checkpoint counts, detection settings
/// and topology evidence.
[[nodiscard]] NativeRfDetrConfig checkpoint_configuration(const NativeCheckpointMetadata&);
/// Checks provenance, class width, unique defined tensor entries and required class and joint
/// schema consistency.
void validate_decoded_model_state(const DecodedNativeModelState& state);
/// Requires exact agreement on non-policy model fields between the destination and checkpoint.
void require_checkpoint_model_topology(const NativeRfDetrConfig&, const NativeCheckpointMetadata&);
/// Compares admitted layouts and normalized model configurations while allowing resolution
/// differences.
[[nodiscard]] bool same_native_model_semantics(const NativeCheckpointMetadata&,
                                               const NativeCheckpointMetadata&);
/// Classifies the weights container independently of the filename extension.
enum class ModelStateContainer {
  /// Indicates readable bytes without a recognized weights format.
  Unknown,
  /// Identifies a supported pickle signature or a Python tensor archive.
  Python,
  /// Identifies an archive containing native Torch code or constants records.
  Native
};
/// Inspects signatures and archive records and reports truncation, corrupt structure or excessive
/// native metadata.
[[nodiscard]] ModelStateContainer identify_model_state_container(const std::filesystem::path&);

/// Couples an observed file identity with its recognized weights container.
struct ModelStateFile final {
  /// Preserves the file snapshot for detecting changes after inspection.
  common::io::FileSnapshot snapshot;
  /// Determines which decoder should handle the inspected bytes.
  ModelStateContainer container;
};

/// Snapshots the selected file and rejects containers that cannot be admitted as weights.
[[nodiscard]] ModelStateFile inspect_model_state_file(const std::filesystem::path&);
/// Checks for native archive structure while propagating file and corruption errors.
[[nodiscard]] bool is_native_checkpoint_file(const std::filesystem::path& checkpoint_path);
/// Decodes and validates native checkpoint entries, retaining the archive and resolving class
/// evidence with cancellation support.
[[nodiscard]] DecodedNativeModelState decode_native_model_state(
    const std::filesystem::path& checkpoint_path, std::stop_token stop = {});
/// Admits native or Python weights with optional existing evidence and class descriptor, rejecting
/// changed artifacts and honoring cancellation.
[[nodiscard]] DecodedNativeModelState decode_model_state(
    const std::filesystem::path& checkpoint_path,
    std::shared_ptr<const ClassArtifactAdmission> admission = {},
    const std::filesystem::path& class_layout_path = {}, std::stop_token stop = {});
/// Exports nonempty normalized model state and metadata through the upstream checkpoint writer.
void write_upstream_model_state(const std::filesystem::path& checkpoint_path,
                                const DecodedNativeModelState& model_state);
/// Decodes weights once and resolves the requested preset and image resolution against the same
/// admitted state.
[[nodiscard]] ResolvedModelState resolve_model_state(
    const std::filesystem::path& weights_path, std::string_view preset_name, int resolution,
    const std::filesystem::path& class_layout_path = {},
    std::shared_ptr<const ClassArtifactAdmission> admission = {}, std::stop_token stop = {});
/// Requires unchanged matching file evidence before resolving configuration, topology and class
/// layout from decoded state.
[[nodiscard]] ResolvedModelArtifacts resolve_admitted_model_artifacts(
    const DecodedNativeModelState&, const std::filesystem::path& weights_path,
    std::string_view preset_name, int resolution,
    const std::filesystem::path& class_layout_path = {}, std::stop_token stop = {});
/// Captures required counts, source provenance, class meaning and native configuration for
/// checkpoint serialization.
[[nodiscard]] NativeCheckpointMetadata make_native_checkpoint_metadata(
    const ResolvedModelArtifacts& artifacts, int64_t num_classes);
/// Returns the resolved configuration and artifact facts without retaining the decoded tensor
/// inventory.
[[nodiscard]] ResolvedModelArtifacts resolve_model_artifacts(
    const std::filesystem::path& weights_path, std::string_view preset_name, int resolution);
}  // namespace mmltk::backend::models::rfdetr
