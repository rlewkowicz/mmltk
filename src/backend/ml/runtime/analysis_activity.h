#pragma once
#include "mmltk/frameworks/reflection/materializer.h"
#include <cstdint>
#include <meta>
#include <utility>
namespace mmltk::backend::ml::runtime {
// Optional synchronous observation of operations at their owning sites.
// No provider stores the observer or submits it with asynchronous work.
struct AnalysisActivity final {
 std::uint64_t input_allocations{}, input_binding_changes{}, result_allocations{}, output_allocations{}, selection_pools{}, count_registrations{};
 std::uint64_t control_allocations{}, control_registrations{}, compact_readback_replacements{}, compact_replacement_bytes{};
 std::uint64_t input_reuse_dependencies{}, prepared_bindings{}, input_writes{};
 std::uint64_t count_readback_bytes{}, descriptor_upload_bytes{}, receipt_readback_bytes{}, graph_copy_bytes{}, graph_input_copy_bytes{};
 inline static thread_local AnalysisActivity* current{};
 class Scope final {
  AnalysisActivity* previous_;

 public:
  explicit Scope(AnalysisActivity* observer) noexcept : previous_(std::exchange(current, observer)) {}
  ~Scope() { current = previous_; }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
 };
};
inline constexpr auto kAnalysisActivityMembers = frameworks::reflection::materialize<AnalysisActivity>([]<class, class Fields>() consteval { return Fields::members; });
constexpr AnalysisActivity& operator+=(AnalysisActivity& total, const AnalysisActivity& next) noexcept {
 []<class Activity>(Activity& sum, const Activity& increment) {
  template for (constexpr auto field : kAnalysisActivityMembers) { sum.[:field:] += increment.[:field:]; }
 }(total, next);
 return total;
}
template <class Visitor>
constexpr void visit_analysis_activity(const AnalysisActivity& activity, Visitor&& visit) {
 template for (constexpr auto field : kAnalysisActivityMembers) visit(std::meta::identifier_of(field), activity.[:field:]);
}
}  // namespace mmltk::backend::ml::runtime
