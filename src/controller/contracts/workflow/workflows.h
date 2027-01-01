#pragma once
#include "prediction_output.h"
#include "validation_display.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>

namespace mmltk::controller::contracts {
/// Persisted workspace feature identities in dense zero-based declaration order.
enum class FeatureId : std::uint8_t {
  /// Prepare datasets and train models.
  Train = 0U,
  /// Evaluate models against a labeled dataset.
  Validate = 1U,
  /// Run inference on a selected input.
  Predict = 2U,
  /// Edit labels and save annotated scenes.
  Annotate = 3U,
  /// Convert a model into deployment artifacts.
  Export = 4U,
  /// Capture and analyze incoming frames.
  Live = 5U,
  /// Browse and filter compiled datasets.
  Explore = 6U,
};
MMLTK_REFLECT_ENUM(FeatureId)
/// Number of feature positions in reflected workflow metadata.
inline constexpr std::size_t kFeatureCount =
    frameworks::reflection::enum_entries<FeatureId>().size();
static_assert(frameworks::reflection::enum_values_match_positions<FeatureId>(),
              "persisted feature identifiers must be dense and zero-based in declaration order");

/// Check that a feature ordinal falls within the declared workflow range.
[[nodiscard]] constexpr bool valid_feature(const FeatureId feature) noexcept {
  return static_cast<std::size_t>(feature) < kFeatureCount;
}
}  // namespace mmltk::controller::contracts

namespace mmltk::controller::contracts::reflection {
/// Declaration annotation limiting a request or setting to the listed workflows.
template <std::size_t Count>
struct FeatureScope final {
  /// Feature identifiers in the annotation's declared order.
  std::array<mmltk::controller::contracts::FeatureId, Count> values;
  /// Compare every position in two scopes of equal extent.
  constexpr bool operator==(const FeatureScope&) const noexcept = default;
};
/// Treat unrelated annotations as independent of workflow scope.
template <class>
inline constexpr bool is_feature_scope_annotation = false;
/// Recognize workflow annotations of any declared extent.
template <std::size_t Count>
inline constexpr bool is_feature_scope_annotation<FeatureScope<Count>> = true;
/// Scope large enough to contain every supported feature.
using AllFeatureScope = FeatureScope<mmltk::controller::contracts::kFeatureCount>;

/// Build an unrestricted feature list from the reflected workflow declarations.
[[nodiscard]] consteval AllFeatureScope all_feature_scope() {
  AllFeatureScope result{};
  std::size_t index = 0U;
  for (const auto entry : frameworks::reflection::enum_entries<FeatureId>())
    result.values[index++] = entry.value;
  return result;
}

/// Form a nonempty annotation from the supplied feature identifiers.
template <class... Rest>
  requires(std::same_as<mmltk::controller::contracts::FeatureId, Rest> && ...)
[[nodiscard]] consteval auto feature_scope(const mmltk::controller::contracts::FeatureId first,
                                           const Rest... rest) {
  return FeatureScope<1U + sizeof...(Rest)>{{first, rest...}};
}
/// Role assigned to a field within an operation snapshot.
enum class OperationStateSemantic : std::uint8_t {
  /// Whether the operation is still in flight.
  Active,
  /// Latest progress measurements for the operation.
  Progress,
  /// Current disposition or settled result.
  Terminal,
};
MMLTK_REFLECT_ENUM(OperationStateSemantic)

/// Mark a snapshot member for generic operation display.
struct OperationStateField final {
  /// Role consumed when projecting the operation state.
  OperationStateSemantic semantic = OperationStateSemantic::Progress;
  /// Compare the assigned snapshot roles.
  constexpr bool operator==(const OperationStateField&) const noexcept = default;
};
/// Meaning of a progress measurement for generic workflow display.
enum class ProgressFieldSemantic : std::uint8_t {
  /// Phase name or current status message.
  StageOrStatus,
  /// Description of the work underway.
  ActivityOrDetail,
  /// Number of work units already finished.
  Completed,
  /// Expected work quantity used to display progress.
  Total,
  /// Time spent processing the operation.
  Elapsed,
  /// Estimated time until completion.
  Remaining,
  /// Work units processed per unit time.
  Throughput,
  /// Estimated size of the resulting output.
  ProjectedOutput,
  /// Count of omitted instances.
  Dropped,
  /// Count of images set aside during processing.
  Quarantined,
};
MMLTK_REFLECT_ENUM(ProgressFieldSemantic)

/// Annotate a measurement with its role in progress display.
struct ProgressField final {
  /// Interpretation supplied to consumers of the measurement.
  ProgressFieldSemantic semantic = ProgressFieldSemantic::StageOrStatus;
  /// Compare the roles assigned to two measurements.
  constexpr bool operator==(const ProgressField&) const noexcept = default;
};

/// Workflow permissions owned by one declaration and consumed by schema, CLI, diagnostics and
/// generated Rust.
struct ReflectedWorkflowPolicy final {
  /// Fixed storage whose populated prefix lists eligible features.
  std::array<mmltk::controller::contracts::FeatureId, mmltk::controller::contracts::kFeatureCount>
      workflows{};
  /// Number of feature entries in use.
  std::size_t count = 0U;

  /// Test membership in the populated prefix. The caller must ensure the count fits the array.
  [[nodiscard]] constexpr bool allows(
      const mmltk::controller::contracts::FeatureId workflow) const noexcept {
    for (std::size_t index = 0U; index < count; ++index) {
      if (workflows[index] == workflow)
        return true;
    }
    return false;
  }

  /// Require a nonempty bounded list of distinct, recognized features.
  [[nodiscard]] constexpr bool valid() const noexcept {
    if (count == 0U || count > workflows.size())
      return false;
    for (std::size_t left = 0U; left < count; ++left) {
      if (!mmltk::controller::contracts::valid_feature(workflows[left]))
        return false;
      for (std::size_t right = left + 1U; right < count; ++right) {
        if (workflows[left] == workflows[right])
          return false;
      }
    }
    return true;
  }

  /// Compare stored feature positions and the populated count.
  constexpr bool operator==(const ReflectedWorkflowPolicy&) const noexcept = default;
};

/// Collect an explicit scope, preserving absence for inheritance and marking duplicate or malformed
/// scopes invalid.
template <class Annotation>
constexpr void collect_workflow_scope(std::optional<ReflectedWorkflowPolicy>& scope,
                                      const Annotation& annotation) {
  if constexpr (is_feature_scope_annotation<Annotation>) {
    if (scope || annotation.values.size() > kFeatureCount) {
      scope.emplace();
      return;
    }
    auto& policy = scope.emplace();
    for (const auto feature : annotation.values)
      policy.workflows[policy.count++] = feature;
    if (!policy.valid())
      policy.count = 0U;
  }
}

/// Read a type's workflow annotations, returning no policy when the context should be inherited.
template <class Type>
[[nodiscard]] consteval std::optional<ReflectedWorkflowPolicy> reflected_workflow_policy() {
  std::optional<ReflectedWorkflowPolicy> scope;
  frameworks::reflection::visit_annotations<^^Type>(
      [&](const auto& annotation) { collect_workflow_scope(scope, annotation); });
  return scope;
}
}  // namespace mmltk::controller::contracts::reflection

namespace mmltk::controller::contracts {
/// Payload-free action restricted to the specified nonempty set of features.
template <mmltk::controller::contracts::FeatureId... Features>
  requires(sizeof...(Features) != 0U)
struct[[= mmltk::controller::contracts::reflection::feature_scope(Features...)]]
    WorkflowIntent final {
  /// Compile-time workflow identities authorized by the intent.
  static constexpr std::array<mmltk::controller::contracts::FeatureId, sizeof...(Features)>
      features{Features...};
};

/// Request evaluation with the supplied sample presentation choices.
struct[[= reflection::feature_scope(FeatureId::Validate)]] ValidateWorkflowIntent final {
  /// Overlay and display preferences captured for this validation run.
  ValidationRunPreview preview{};
};

/// Request prediction with per-run rendering and saving options.
struct[[= reflection::feature_scope(FeatureId::Predict)]] PredictWorkflowIntent final {
  /// Display settings applied to predicted results.
  PredictionRunPreview preview{};
  /// Sampling and video output choices captured at submission.
  PredictionOutputSettings saving{};
  /// Expected dataset image count. Zero defers sizing to inspection, otherwise a changed count
  /// rejects the run.
  std::uint64_t compiled_population = 0;
};

/// Request model conversion using the installed export settings.
struct[[= reflection::feature_scope(FeatureId::Export)]] ExportWorkflowIntent final {};

/// Expose static reflected field policies for a feature-restricted intent.
template <FeatureId... Features>
[[nodiscard]] consteval const auto& materialized_field_policies(
    std::type_identity<WorkflowIntent<Features...>>) {
  return mmltk::frameworks::reflection::kReflectedFieldPolicies<WorkflowIntent<Features...>>;
}
MMLTK_REFLECT_FIELDS(ValidateWorkflowIntent)
MMLTK_REFLECT_FIELDS(PredictWorkflowIntent)
MMLTK_REFLECT_FIELDS(ExportWorkflowIntent)
/// Selection operation required by a workflow's file picker.
enum class FileDialogMode : std::uint8_t {
  /// Choose an existing input file.
  OpenFile,
  /// Choose a directory for input or output.
  OpenFolder,
  /// Specify a destination file for writing.
  SaveFile,
};
MMLTK_REFLECT_ENUM(FileDialogMode)
}  // namespace mmltk::controller::contracts

namespace mmltk::controller::contracts::reflection {
/// Mark stored bookkeeping that ordinary settings edits cannot change.
struct PersistenceMetadata final {
  /// All instances carry the same persistence ownership marker.
  constexpr bool operator==(const PersistenceMetadata&) const noexcept = default;
};

/// Own a compile-time string literal used as a dialog annotation parameter.
template <std::size_t Extent>
struct FileDialogLiteral final {
  /// Literal bytes including the terminating null.
  char value[Extent]{};

  /// Copy the full character array into the annotation at compile time.
  consteval FileDialogLiteral(const char (&source)[Extent]) {
    for (std::size_t index = 0U; index < Extent; ++index)
      value[index] = source[index];
  }

  /// Borrow the literal text excluding the final terminator.
  [[nodiscard]] constexpr std::string_view view() const noexcept {
    static_assert(Extent > 0U);
    return {value, Extent - 1U};
  }

  /// Compare the complete stored character sequences.
  constexpr bool operator==(const FileDialogLiteral&) const noexcept = default;
};

/// Describe a workflow path picker directly on the owning setting.
template <FileDialogLiteral Title, FileDialogLiteral Filter, FileDialogLiteral Pattern>
struct FileDialog final {
  /// Operation the picker performs, defaulting to opening a file.
  mmltk::controller::contracts::FileDialogMode mode =
      mmltk::controller::contracts::FileDialogMode::OpenFile;
  /// Static prompt for the path selection.
  static constexpr std::string_view title = Title.view();
  /// Static name shown for the active file filter.
  static constexpr std::string_view filter = Filter.view();
  /// Static glob expressions identifying eligible filenames.
  static constexpr std::string_view pattern = Pattern.view();
  /// Compare selection modes for annotations with the same literal metadata.
  constexpr bool operator==(const FileDialog&) const noexcept = default;
};
/// Exclude unrelated annotations from file picker discovery.
template <class>
inline constexpr bool is_file_dialog_annotation = false;
/// Recognize dialog metadata independently of its prompt and filter literals.
template <FileDialogLiteral Title, FileDialogLiteral Filter, FileDialogLiteral Pattern>
inline constexpr bool is_file_dialog_annotation<FileDialog<Title, Filter, Pattern>> = true;
}  // namespace mmltk::controller::contracts::reflection
