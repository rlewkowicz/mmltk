#pragma once
#include "src/frameworks/reflection/reflection_metadata.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
namespace mmltk::backend::media::live::performance {
enum class AnalysisCoverage : std::uint8_t { first_source, distinct_forward };
MMLTK_REFLECT_ENUM(AnalysisCoverage)
inline constexpr std::size_t analysis_inventory_capacity = 16384;
inline constexpr unsigned capture_analysis_seconds = 60, capture_window_count = 3, capture_warmup_operations = 20;
inline constexpr unsigned capture_target_fps = 120;
inline constexpr std::uint64_t capture_deadline_ns = 83'333'300;
inline constexpr std::uint64_t single_crop_reference_ns = 2'800'000;
static_assert(analysis_inventory_capacity >= capture_analysis_seconds * 240);
enum class AnalysisOrigin : std::uint8_t { Arrival, Source, Readback, Operation };
struct AnalysisClock {
 AnalysisOrigin origin;
 bool estimated{};
};
// These ordinals are fixed slots in the analysis mapping.
enum class AnalysisDuration : std::uint8_t {
 arrival_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Arrival}]] = 0,
 estimated_arrival_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Arrival, true}]] = 1,
 source_timestamp_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Source}]] = 2,
 estimated_source_timestamp_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Source, true}]] = 3,
 readback_submission[[= AnalysisClock{AnalysisOrigin::Readback}]] = 4,
 readback_physical_settlement[[= AnalysisClock{AnalysisOrigin::Readback}]] = 5,
 diagnostic_delivery[[= AnalysisClock{AnalysisOrigin::Operation}]] = 6,
 sample_credit[[= AnalysisClock{AnalysisOrigin::Operation}]] = 7,
 desktop_map_gpu[[= AnalysisClock{AnalysisOrigin::Operation}]] = 8,
 desktop_sample_gpu[[= AnalysisClock{AnalysisOrigin::Operation}]] = 9,
 desktop_unmap_gpu[[= AnalysisClock{AnalysisOrigin::Operation}]] = 10,
 desktop_return_wall[[= AnalysisClock{AnalysisOrigin::Operation}]] = 11,
 desktop_publication[[= AnalysisClock{AnalysisOrigin::Operation}]] = 12
};
MMLTK_REFLECT_ENUM(AnalysisDuration)
inline constexpr auto analysis_clocks = frameworks::reflection::materialize<AnalysisDuration>([]<class, class Input>() consteval {
 std::array<AnalysisClock, Input::enumerators.size()> clocks{};
 std::size_t index{};
 template for (constexpr auto member : Input::enumerators) {
  if (static_cast<std::size_t>([:member:]) != index) throw "analysis duration slots must be dense";
  clocks[index++] = frameworks::reflection::reflected_annotation<member, AnalysisClock>();
 }
 return clocks;
});
struct AnalyzedEndpoints {
 frameworks::reflection::EnumEntry<AnalysisDuration> arrival{}, source{};
};
inline constexpr auto analyzed_endpoints = [] consteval {
 std::array<AnalyzedEndpoints, 2> endpoints{};  // indexed by estimated
 for (const auto entry : frameworks::reflection::enum_entries<AnalysisDuration>()) {
  const auto clock = analysis_clocks[static_cast<std::size_t>(entry.value)];
  if (clock.origin == AnalysisOrigin::Readback || clock.origin == AnalysisOrigin::Operation) continue;
  auto& quality = endpoints[clock.estimated];
  auto& endpoint = clock.origin == AnalysisOrigin::Source ? quality.source : quality.arrival;
  if (!endpoint.name.empty()) throw "repeated analyzed origin and clock";
  endpoint = entry;
 }
 for (const auto quality : endpoints)
  if (quality.arrival.name.empty() || quality.source.name.empty()) throw "missing analyzed origin or clock";
 return endpoints;
}();
}  // namespace mmltk::backend::media::live::performance
