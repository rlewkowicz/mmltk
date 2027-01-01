#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <optional>
#include <string_view>

namespace mmltk::acceptance::wayland {
enum class ProductObservation : std::uint8_t {
  Idle,
  Advancing,
  ActiveControl,
  Held,
  PrivateControl
};

struct StageRequirements {
  const char* name;
  ProductObservation product;
  constexpr StageRequirements() = default;

  consteval StageRequirements(std::string_view spelling, ProductObservation expected)
      : name(std::define_static_string(spelling)), product(expected) {}

  constexpr bool active_capture() const {
    return product == ProductObservation::Advancing ||
           product == ProductObservation::ActiveControl || product == ProductObservation::Held;
  }

  constexpr bool advancing_product() const { return product == ProductObservation::Advancing; }

  constexpr bool instrumented() const { return product != ProductObservation::ActiveControl; }

  constexpr bool reported() const { return product != ProductObservation::PrivateControl; }
};
enum class WorkloadStage : std::uint8_t {
  Static[[= StageRequirements{"static", ProductObservation::Idle}]],
  RetainedReader[[= StageRequirements{"retained-reader", ProductObservation::Advancing}]],
  Preview[[= StageRequirements{"preview", ProductObservation::Advancing}]],
  AnalysisControl[[= StageRequirements{"analysis-control", ProductObservation::ActiveControl}]],
  Analysis[[= StageRequirements{"analysis", ProductObservation::Advancing}]],
  WithheldControl[[= StageRequirements{"withheld-control", ProductObservation::PrivateControl}]],
  Held[[= StageRequirements{"held", ProductObservation::Held}]],
  Stopped[[= StageRequirements{"stopped", ProductObservation::Idle}]],
  StoppedWithMeter[[= StageRequirements{"stopped-with-meter", ProductObservation::Idle}]],
};
enum class WorkloadOutcome : std::uint8_t {
  failed = 1,
  unavailable = 2,
  ineligible = 3
};
MMLTK_REFLECT_ENUM(WorkloadOutcome)

struct IssueClassification {
  WorkloadOutcome outcome;
  unsigned priority;
};
enum class WorkloadIssueKind : std::uint8_t {
  endpoint_missing[[= IssueClassification{WorkloadOutcome::unavailable, 0}]],
  admission_unavailable[[= IssueClassification{WorkloadOutcome::unavailable, 1}]],
  geometry_unverified[[= IssueClassification{WorkloadOutcome::ineligible, 1}]],
  mode_changed[[= IssueClassification{WorkloadOutcome::ineligible, 1}]],
  inspection_failure[[= IssueClassification{WorkloadOutcome::failed, 2}]],
  model_failure[[= IssueClassification{WorkloadOutcome::failed, 3}]],
  capture_loss[[= IssueClassification{WorkloadOutcome::failed, 3}]],
  restoration_failure[[= IssueClassification{WorkloadOutcome::failed, 4}]],
};
MMLTK_REFLECT_ENUM(WorkloadIssueKind)

namespace detail {
template <class Facts>
struct WorkloadPolicies {
  template <class Enum, class Input>
  consteval auto operator()() const {
    std::array<Facts, Input::enumerators.size()> policies{};
    std::size_t index = 0;
    template for (constexpr auto member : Input::enumerators) {
      if (static_cast<std::size_t>([:member:]) != index)
        throw "workload values must be dense";
      policies[index++] = frameworks::reflection::reflected_annotation<member, Facts>();
    }
    return policies;
  }
};
}  // namespace detail

inline constexpr auto workload_stages = frameworks::reflection::materialize<WorkloadStage>(
    detail::WorkloadPolicies<StageRequirements>{});
inline constexpr auto workload_issues = frameworks::reflection::materialize<WorkloadIssueKind>(
    detail::WorkloadPolicies<IssueClassification>{});

constexpr StageRequirements requirements(WorkloadStage stage) {
  return workload_stages.at(static_cast<std::size_t>(stage));
}

constexpr IssueClassification classification(WorkloadIssueKind kind) {
  return workload_issues.at(static_cast<std::size_t>(kind));
}

constexpr std::optional<WorkloadStage> parse_workload_stage(std::string_view name) {
  for (std::size_t i = 0; i < workload_stages.size(); ++i)
    if (name == workload_stages[i].name)
      return static_cast<WorkloadStage>(i);
  return {};
}

static_assert([] {
  for (std::size_t i = 0; i < workload_stages.size(); ++i)
    if (parse_workload_stage(workload_stages[i].name) != static_cast<WorkloadStage>(i))
      return false;
  return true;
}());
}  // namespace mmltk::acceptance::wayland
