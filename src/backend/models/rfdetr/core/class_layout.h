#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "backend/models/rfdetr/contract/class_layout.h"

namespace mmltk::backend::models::rfdetr {
/// Validates classifier output semantics and caches the physical-to-reported class mapping.
/// Physical slot order preserves top-k tie behavior and query identity independently of catalog
/// order.
class ResolvedClassLayout final {
public:
  /// Take ownership of the layout and reject conflicting roles, incomplete mappings or invalid
  /// scoring.
  explicit ResolvedClassLayout(ModelClassLayout record);

  /// Borrow the validated declaration including provenance.
  [[nodiscard]] const ModelClassLayout& record() const noexcept { return record_; }

  /// Access the shared immutable foreground catalog for this layout.
  [[nodiscard]] const std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog>& catalog()
      const noexcept {
    return catalog_;
  }

  /// Report whether class references resolve to foreground categories.
  [[nodiscard]] bool semantic() const noexcept { return semantic_; }

  /// Count every physical logit including excluded positions.
  [[nodiscard]] std::size_t output_width() const noexcept { return record_.slots.size(); }

  /// Borrow per-slot class references with negative entries for ineligible outputs.
  [[nodiscard]] std::span<const std::int64_t> physical_references() const noexcept {
    return physical_references_;
  }

  /// Count positions eligible to become prediction candidates.
  [[nodiscard]] std::size_t eligible_count() const noexcept { return eligible_count_; }

  /// Return foreground or raw-slot coordinates according to layout resolution.
  [[nodiscard]] mmltk::backend::data::catalog::ClassReferenceDomain domain() const noexcept;
  /// Copy classifier counts, score conventions and evidence for lightweight inspection.
  [[nodiscard]] ModelClassLayoutSummary summary() const;
  /// Require sigmoid logits and optionally reject unresolved class identities.
  void require_execution(bool require_semantic = false) const;

private:
  /// Owned class mapping checked at construction.
  ModelClassLayout record_;
  /// Immutable class names and joint schemas constructed from the foreground record.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog_;
  /// Projection from each physical position to its reported reference.
  std::vector<std::int64_t> physical_references_;
  /// Cached number of foreground or unresolved candidate slots.
  std::size_t eligible_count_ = 0;
  /// All eligible positions have a semantic foreground assignment.
  bool semantic_ = true;
};

/// Build an all-negative training layout with ordered foreground slots and one unused tail.
[[nodiscard]] ModelClassLayout native_training_class_layout(
    const mmltk::backend::data::catalog::ClassCatalog& catalog);
/// Count named joints per training class and append zero for the reserved output.
[[nodiscard]] std::vector<std::uint16_t> native_training_keypoint_counts(
    const mmltk::backend::data::catalog::ClassCatalog& catalog);
/// Create a raw-slot layout, rejecting empty or oversized classifier widths.
[[nodiscard]] ModelClassLayout unresolved_class_layout(std::size_t output_width);
/// Map sparse COCO category IDs into 91 slots and mark gaps unused.
[[nodiscard]] ModelClassLayout coco_class_layout(ClassLayoutProvenance provenance);
/// Validate deployment metadata and serialize it within the class record budget.
[[nodiscard]] std::string encode_deployment_fact(const DeploymentArtifactFact&);
/// Decode bounded JSON into checked build and calibration provenance.
[[nodiscard]] DeploymentArtifactFact decode_deployment_fact(std::string_view);
/// Serialize a verified class mapping, enforcing the escaped JSON limit.
[[nodiscard]] std::string encode_class_layout(const ModelClassLayout& layout);
/// Decode and validate class metadata before returning an owned layout.
[[nodiscard]] ModelClassLayout decode_class_layout(std::string_view text);
/// Encode a valid task and joint schema as bounded JSON.
[[nodiscard]] std::string encode_output_contract(const RfdetrOutputContract& contract);
/// Read a task-specific output contract and reject unsupported topology.
[[nodiscard]] RfdetrOutputContract decode_output_contract(std::string_view text);
/// Check digest, metadata and output assignments before writing descriptor JSON.
[[nodiscard]] std::string encode_class_descriptor(const ModelClassDescriptor& descriptor);
/// Read a bounded companion descriptor and reject inconsistent nested records.
[[nodiscard]] ModelClassDescriptor decode_class_descriptor(std::string_view text);
/// Merge output declarations by name, rejecting incompatible roles or excessive counts.
[[nodiscard]] std::vector<RfdetrNamedOutputRole> class_descriptor_output_roles(
    std::span<const ModelClassDescriptor> descriptors);
/// Reconcile embedded and supplied layouts, preserving unresolved name evidence and requiring the
/// exact output width.
[[nodiscard]] ModelClassLayout admit_artifact_class_layout(
    std::size_t output_width, const std::optional<ModelClassLayout>& embedded,
    std::span<const ModelClassDescriptor> descriptors);
}  // namespace mmltk::backend::models::rfdetr
