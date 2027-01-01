#pragma once
#include "analysis_shape.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <string_view>

namespace mmltk::backend::ml::runtime {
/// Records submitted ranking work on the host with static storage required for all five name views.
struct AnalysisRankingWork final {
  /// Names the ranking operation whose dimensions and memory use were observed.
  std::string_view operation{};
  /// Identifies the implementation responsible for scoring and selection.
  std::string_view provider{};
  /// Names the scalar format of the model input.
  std::string_view input_scalar{};
  /// Names the scalar format of the score tensor.
  std::string_view score_scalar{};
  /// Supplies the execution precision label or an empty view when unreported.
  std::string_view precision{};
  /// Records the spatial input resolution associated with the submitted work.
  std::uint32_t input_resolution{};
  /// Describes the score tensor whose first three dimensions appear in reports.
  AnalysisShape scores{};
  /// Counts candidates retained from each score row.
  std::uint32_t selected_per_row{};
  /// Counts candidates ordered within each row during ranking.
  std::uint32_t ordered_per_row{};
  /// Reports bytes used by current keys, which may alias retained eager storage.
  std::uint64_t key_storage_bytes{};
  /// Measures memory retained for ranking keys outside graph capture.
  std::uint64_t eager_key_bytes{};
  /// Measures key memory owned by the captured graph pool.
  std::uint64_t captured_key_bytes{};
  /// Indicates that the ranking work includes mask data.
  bool masks{};
  /// Indicates that the work includes keypoint data.
  bool keypoints{};
  /// Marks proposal geometry participating in the observed work.
  bool proposals{};
  /// Records admission of the mask output independently of model support.
  bool admitted_masks{};
  /// Records admission of the keypoint output independently of model support.
  bool admitted_keypoints{};
  /// Compare the full observation including dimensions, storage and head admission.
  bool operator==(const AnalysisRankingWork&) const = default;
};

/// Resolve the stable report label for a reflected field, shortening selected, ordered and key
/// storage names.
[[nodiscard]] consteval std::string_view analysis_ranking_key(std::meta::info field) {
  if (field == ^^AnalysisRankingWork::selected_per_row)
    return "selected";
  if (field == ^^AnalysisRankingWork::ordered_per_row)
    return "ordered";
  if (field == ^^AnalysisRankingWork::key_storage_bytes)
    return "key_bytes";
  return std::meta::identifier_of(field);
}

/// Materialize the ranking members and reject duplicate report keys at compile time.
inline constexpr auto kAnalysisRankingMembers =
    frameworks::reflection::materialize<AnalysisRankingWork>([]<class, class Fields>() consteval {
      for (std::size_t i = 0; i < Fields::members.size(); ++i)
        for (std::size_t j = 0; j < i; ++j)
          if (analysis_ranking_key(Fields::members[i]) == analysis_ranking_key(Fields::members[j]))
            throw "duplicate analysis ranking key";
      return Fields::members;
    });

/// Expose the first three score extents or borrow the requested native field.
template <std::meta::info Field>
[[nodiscard]] constexpr decltype(auto) ranking_report_value(
    const AnalysisRankingWork& work) noexcept {
  if constexpr (Field == ^^AnalysisRankingWork::scores)
    return std::array{work.scores.extents[0], work.scores.extents[1], work.scores.extents[2]};
  else
    return (work.[:Field:]);
}

/// Visit report keys and typed values in declaration order, mapping an empty precision to null.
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
