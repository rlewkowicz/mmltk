#include "model_descriptor.h"
#include <array>
#include <cstddef>
#include <span>
#include <type_traits>
#include <meta>
#include "frameworks/reflection/record_projection.h"
#include "artifacts.h"
#include "model_registry.h"
#include "backend/models/rfdetr/contract/contract.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"

namespace mmltk::backend::models::rfdetr {
MMLTK_REFLECT_FIELDS(RfdetrContractContribution)
}

namespace mmltk::backend::models::catalog {
MMLTK_REFLECT_FIELDS(ModelPresetDescriptor)
MMLTK_REFLECT_FIELDS(ModelDescriptor)

namespace {
/// Copies a reflected contract member after verifying its presence and exact type at compile time.
template <class Target, class Destination, class Source>
constexpr void project_field(Destination& destination, const Source& source) {
  /// Source member matching the target's reflected identity.
  using Field = frameworks::reflection::matching_record_field_t<Source, Target::pointer>;
  static_assert(!std::is_void_v<Field>, "unclassified model catalog member");
  static_assert(std::is_same_v<typename Target::member_type, typename Field::member_type>);
  destination.*Target::pointer = source.*Field::pointer;
}

/// Materializes the fixed preset inventory and rejects mismatched counts or unnamed tasks at
/// compile time.
template <std::size_t PresetCount, class ContractContribution>
consteval auto project_presets(const ContractContribution& contribution) {
  std::array<ModelPresetDescriptor, PresetCount> presets{};
  if (contribution.presets.size() != PresetCount)
    throw "model contract preset extent does not match its catalog projection";
  for (std::size_t index = 0U; index < presets.size(); ++index) {
    const auto& source = contribution.presets[index];
    const auto task = model_task_name(source.task);
    if (!task)
      throw "model task lacks a catalog projection";
    frameworks::reflection::visit_record_fields<ModelPresetDescriptor>(
        [&]<class Target>(const auto&) {
          constexpr auto name = frameworks::reflection::materialized_member_name<Target::pointer>();
          if constexpr (name == std::meta::identifier_of(^^ModelPresetDescriptor::model_id))
            project_field<Target>(presets[index], contribution);
          else if constexpr (name == std::meta::identifier_of(^^ModelPresetDescriptor::task))
            presets[index].*Target::pointer = *task;
          else
            project_field<Target>(presets[index], source);
        });
  }
  return presets;
}

/// Combines a model's reflected contract fields with the static span of projected presets.
template <class ContractContribution>
consteval ModelDescriptor project_model(const ContractContribution& contribution,
                                        const std::span<const ModelPresetDescriptor> presets) {
  ModelDescriptor descriptor{};
  frameworks::reflection::visit_record_fields<ModelDescriptor>([&]<class Target>(const auto&) {
    if constexpr (frameworks::reflection::materialized_member_name<Target::pointer>() ==
                  std::meta::identifier_of(^^ModelDescriptor::presets))
      descriptor.*Target::pointer = presets;
    else
      project_field<Target>(descriptor, contribution);
  });
  return descriptor;
}

/// Catalog storage derived from the canonical RF-DETR contract.
inline constexpr auto kRfdetrPresets =
    project_presets<mmltk::backend::models::rfdetr::kPresetCatalog.size()>(
        mmltk::backend::models::rfdetr::kRfdetrContract);
/// Static family descriptors backing every registry lookup.
inline constexpr std::array kModels{
  project_model(mmltk::backend::models::rfdetr::kRfdetrContract, kRfdetrPresets),
  // CLEANUP-IGNORE: The projected model inventory closes independently from validation of its source preset rows.
};

/// Checks required metadata, parent associations and uniqueness of family and preset keys.
[[nodiscard]] consteval bool catalog_is_valid() {
  // CLEANUP-IGNORE: Model-catalog validation audits projected models; preset validation owns different invariants.
  for (std::size_t model_index = 0U; model_index < kModels.size(); ++model_index) {
    const auto& model = kModels[model_index];
    if (model.model_id.empty() || model.display_name.empty() || model.presets.empty() ||
        model.infer_artifact_preset == nullptr) {
      return false;
    }
    for (std::size_t sibling_index = model_index + 1U; sibling_index < kModels.size();
         ++sibling_index) {
      if (model.model_id == kModels[sibling_index].model_id)
        return false;
    }
    for (std::size_t preset_index = 0U; preset_index < model.presets.size(); ++preset_index) {
      const auto& preset = model.presets[preset_index];
      if (preset.model_id != model.model_id || preset.preset_name.empty() ||
          preset.display_name.empty() || preset.size_label.empty() || preset.task.empty() ||
          preset.canonical_weight_filename.empty() || preset.resolution == 0U) {
        return false;
      }
      for (std::size_t sibling_model_index = model_index; sibling_model_index < kModels.size();
           ++sibling_model_index) {
        const auto& sibling_model = kModels[sibling_model_index];
        const std::size_t first_sibling_preset =
            sibling_model_index == model_index ? preset_index + 1U : 0U;
        for (std::size_t sibling_preset_index = first_sibling_preset;
             sibling_preset_index < sibling_model.presets.size(); ++sibling_preset_index) {
          if (preset.preset_name == sibling_model.presets[sibling_preset_index].preset_name) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

static_assert(catalog_is_valid());
}  // namespace

std::span<const ModelDescriptor> models() noexcept {
  return kModels;
}
}  // namespace mmltk::backend::models::catalog

#include <filesystem>
#include <string_view>

namespace mmltk::backend::models::catalog {
const ModelDescriptor* find_model(const std::string_view model_id) noexcept {
  for (const ModelDescriptor& model : models()) {
    if (model.model_id == model_id)
      return &model;
  }
  return nullptr;
}

const ModelDescriptor* find_model_for_preset(const std::string_view preset_name) noexcept {
  for (const ModelDescriptor& model : models()) {
    for (const ModelPresetDescriptor& preset : model.presets) {
      if (preset.preset_name == preset_name)
        return &model;
    }
  }
  return nullptr;
}

const ModelDescriptor* find_model_for_artifact_path(const std::filesystem::path& artifact_path) {
  const ModelDescriptor* candidate = nullptr;
  for (const ModelDescriptor& model : models()) {
    if (model.infer_artifact_preset != nullptr &&
        !model.infer_artifact_preset(artifact_path).empty()) {
      if (candidate != nullptr && candidate != &model)
        return nullptr;
      candidate = &model;
    }
  }
  return candidate;
}
}  // namespace mmltk::backend::models::catalog
