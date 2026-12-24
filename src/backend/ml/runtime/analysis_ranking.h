#pragma once
#include "analysis_shape.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <string_view>
namespace mmltk::backend::ml::runtime {
// Host observation of submitted work. All five names refer to static storage.
struct AnalysisRankingWork final {
 std::string_view operation{}, provider{}, input_scalar{}, score_scalar{}, precision{};
 std::uint32_t input_resolution{};
 AnalysisShape scores{};
 std::uint32_t selected_per_row{}, ordered_per_row{};
 // Current-operation storage can alias the lane's retained eager allocation. Captured keys belong to the graph pool.
 std::uint64_t key_storage_bytes{}, eager_key_bytes{}, captured_key_bytes{};
 bool masks{}, keypoints{}, proposals{}, admitted_masks{}, admitted_keypoints{};
 bool operator==(const AnalysisRankingWork&) const = default;
};
// These three physical report keys predate the native receipt. Every other key is its member's name.
[[nodiscard]] consteval std::string_view analysis_ranking_key(std::meta::info field) {
 if (field == ^^AnalysisRankingWork::selected_per_row) return "selected";
 if (field == ^^AnalysisRankingWork::ordered_per_row) return "ordered";
 if (field == ^^AnalysisRankingWork::key_storage_bytes) return "key_bytes";
 return std::meta::identifier_of(field);
}
inline constexpr auto kAnalysisRankingMembers = frameworks::reflection::materialize<AnalysisRankingWork>([]<class, class Fields>() consteval {
 for (std::size_t i = 0; i < Fields::members.size(); ++i)
  for (std::size_t j = 0; j < i; ++j)
   if (analysis_ranking_key(Fields::members[i]) == analysis_ranking_key(Fields::members[j])) throw "duplicate analysis ranking key";
 return Fields::members;
});
template <std::meta::info Field>
[[nodiscard]] constexpr decltype(auto) ranking_report_value(const AnalysisRankingWork& work) noexcept {
 if constexpr (Field == ^^AnalysisRankingWork::scores)
  return std::array{work.scores.extents[0], work.scores.extents[1], work.scores.extents[2]};
 else
  return (work.[:Field:]);
}
// Each representation supplies values by native field identity. Report writers own their output format.
template <class Receipt, class Visitor>
constexpr void visit_analysis_ranking(const Receipt& receipt, Visitor&& visit) {
 template for (constexpr auto field : kAnalysisRankingMembers) {
  constexpr auto key = analysis_ranking_key(field);
  const auto& value = ranking_report_value<field>(receipt);
  if constexpr (field == ^^AnalysisRankingWork::precision) {
   if (value.empty())
    visit(key, nullptr);
   else
    visit(key, value);
  } else {
   visit(key, value);
  }
 }
}
}  // namespace mmltk::backend::ml::runtime
