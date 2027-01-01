#pragma once
#include <torch/types.h>
#include <string>
#include <string_view>
#include <stdexcept>
#include <utility>
#include <functional>
#include <vector>

namespace mmltk::backend::models::rfdetr {
/// Pairs a normalized checkpoint name with its parameter or buffer value.
struct NormalizedModelStateEntry {
  /// Unique model-relative name used to find a destination tensor.
  std::string name;
  /// Reference-counted tensor retaining the decoded source storage.
  torch::Tensor tensor;
};

/// Accounts for transferred parameters and every mismatch found during admission.
struct ModelStateLoadSummary {
  /// Names successfully staged for copying into the model.
  std::vector<std::string> loaded_names;
  /// Required or optional destination names absent from the source.
  std::vector<std::string> missing_names;
  /// Supplied entries with no accepted destination.
  std::vector<std::string> unexpected_names;
  /// Names whose tensor contents or geometry prevent loading.
  std::vector<std::string> incompatible_names;
  /// Parameters deliberately left at their fresh initialization.
  std::vector<std::string> initialized_names;
};

/// Reports rejected model state alongside structured matching diagnostics.
class ModelStateAdmissionError final : public std::runtime_error {
public:
  /// Take ownership of the failure description and complete admission summary.
  ModelStateAdmissionError(std::string message, ModelStateLoadSummary summary)
      : std::runtime_error(std::move(message)), summary_(std::move(summary)) {}

  /// Borrow the detailed mismatch report for the exception lifetime.
  [[nodiscard]] const ModelStateLoadSummary& summary() const noexcept { return summary_; }

private:
  /// Owned record of accepted, missing and conflicting tensor names.
  ModelStateLoadSummary summary_;
};

namespace detail {
/// Registered weight name for learned query features.
inline constexpr std::string_view kQueryFeatureWeight = "query_feat.weight";
/// Registered weight name for learned reference points.
inline constexpr std::string_view kReferencePointWeight = "refpoint_embed.weight";

/// Stages converted source tensors separately from destination handles before mutation.
struct NormalizedModelStateCandidate {
  /// Matching and initialization decisions accumulated during staging.
  ModelStateLoadSummary summary;
  /// Mutable model tensors ordered in parallel with the prepared values.
  std::vector<torch::Tensor> destinations;
  /// Source values converted to each corresponding destination’s device and dtype.
  std::vector<torch::Tensor> tensors;
  /// Retain any admitted source and recheck it before mutation and after copying while rollback
  /// remains available.
  std::function<void()> validate_source;
};

/// Stage a shape match on the target device and dtype, recording undefined or mismatched inputs as
/// incompatible.
inline bool stage_model_state_tensor(NormalizedModelStateCandidate& candidate,
                                     const std::string& name, const torch::Tensor& source,
                                     const torch::Tensor& destination) {
  if (!source.defined() || source.sizes() != destination.sizes()) {
    candidate.summary.incompatible_names.push_back(name);
    return false;
  }
  candidate.destinations.push_back(destination);
  candidate.tensors.push_back(source.to(destination.device(), destination.scalar_type()));
  candidate.summary.loaded_names.push_back(name);
  return true;
}
/// Selects required tensor coverage and transfer-specific adaptation rules.
enum class NormalizedModelStateAdmission {
  /// Require complete matching state without transfer adaptation.
  Exact,
  /// Require core state while permitting absent or extra training supervision parameters.
  RequiredCore,
  /// Stage compatible tensors without rejecting the entire state for reported mismatches.
  PartialExact,
  /// Adapt a fresh model while requiring compatible core parameters.
  FreshTransfer,
  /// Allow partial parameter coverage under fresh-transfer adaptation rules.
  PartialFreshTransfer,
};
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
