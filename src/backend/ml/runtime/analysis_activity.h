#pragma once
#include "mmltk/frameworks/reflection/materializer.h"
#include <cstdint>
#include <meta>
#include <utility>

namespace mmltk::backend::ml::runtime {
/// Counts activity synchronously on the calling thread without retaining observers in providers or
/// asynchronous submissions.
struct AnalysisActivity final {
  /// Counts allocations of model input storage.
  std::uint64_t input_allocations{};
  /// Tracks replacements of the input binding seen by the execution lane.
  std::uint64_t input_binding_changes{};
  /// Counts storage allocations for retained analysis results.
  std::uint64_t result_allocations{};
  /// Records allocations of runtime output buffers.
  std::uint64_t output_allocations{};
  /// Counts creation of selection scratch pools for ranking candidates.
  std::uint64_t selection_pools{};
  /// Tracks host registrations for reading survivor counts.
  std::uint64_t count_registrations{};
  /// Counts allocations for analysis control data.
  std::uint64_t control_allocations{};
  /// Tracks host memory registrations associated with control transfers.
  std::uint64_t control_registrations{};
  /// Counts times an existing compact readback buffer had to be replaced.
  std::uint64_t compact_readback_replacements{};
  /// Totals bytes attributed to replacement of compact readback storage.
  std::uint64_t compact_replacement_bytes{};
  /// Counts ordering dependencies inserted before reusing a model input.
  std::uint64_t input_reuse_dependencies{};
  /// Counts bindings of an already prepared final input to execution.
  std::uint64_t prepared_bindings{};
  /// Tracks operations writing model input data.
  std::uint64_t input_writes{};
  /// Totals survivor count bytes copied back to the host.
  std::uint64_t count_readback_bytes{};
  /// Measures bytes transferred to the device for analysis descriptors.
  std::uint64_t descriptor_upload_bytes{};
  /// Counts receipt bytes transferred back for host observation.
  std::uint64_t receipt_readback_bytes{};
  /// Totals bytes attributed to copies within the selected graph.
  std::uint64_t graph_copy_bytes{};
  /// Tracks copy volume specifically associated with graph inputs.
  std::uint64_t graph_input_copy_bytes{};
  /// Points to the optional observer installed on this thread only.
  inline static thread_local AnalysisActivity* current{};

  /// Temporarily selects an activity destination for synchronous operations on the current thread.
  class Scope final {
    /// Keeps the enclosing observation target for restoration on exit.
    AnalysisActivity* previous_;

  public:
    /// Borrow an observer until scope exit or suspend observation with a null pointer.
    explicit Scope(AnalysisActivity* observer) noexcept
        : previous_(std::exchange(current, observer)) {}

    /// Restore the previously active destination without retaining the installed observer.
    ~Scope() { current = previous_; }

    /// Prevent duplicate restoration of a thread's observation target.
    Scope(const Scope&) = delete;
    /// Prohibit replacement of a live scope's saved observer.
    Scope& operator=(const Scope&) = delete;
  };
};

/// Materializes the activity counters in declaration order for aggregation and reporting.
inline constexpr auto kAnalysisActivityMembers =
    frameworks::reflection::materialize<AnalysisActivity>(
        []<class, class Fields>() consteval { return Fields::members; });

/// Add every reflected counter to the running total and return that total by reference.
constexpr AnalysisActivity& operator+=(AnalysisActivity& total,
                                       const AnalysisActivity& next) noexcept {
  []<class Activity>(Activity& sum, const Activity& increment) {
    template for (constexpr auto field : kAnalysisActivityMembers) {
      sum.[:field:] += increment.[:field:];
    }
  }(total, next);
  return total;
}

/// Invoke the visitor with each declared counter name and its recorded value.
template <class Visitor>
constexpr void visit_analysis_activity(const AnalysisActivity& activity, Visitor&& visit) {
  template for (constexpr auto field : kAnalysisActivityMembers)
      visit(std::meta::identifier_of(field), activity.[:field:]);
}
}  // namespace mmltk::backend::ml::runtime
