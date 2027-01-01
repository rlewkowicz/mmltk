#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mmltk::backend::media::live::performance {
/// Selects which analyzed presentations contribute to latency evidence.
enum class AnalysisCoverage : std::uint8_t {
  /// Measure the first analyzed presentation of each source.
  first_source,
  /// Distinguish forwards by their execution identity when matching display commits.
  distinct_forward
};
MMLTK_REFLECT_ENUM(AnalysisCoverage)
/// Bounds per-window frame inventories while accommodating capture at 240 frames per second.
inline constexpr std::size_t analysis_inventory_capacity = 16384;
/// Sets the length of one capture analysis window in seconds.
inline constexpr unsigned capture_analysis_seconds = 5;
/// Specifies how many capture windows the measurement mapping reserves.
inline constexpr unsigned capture_window_count = 3;
/// Counts initial operations reserved for warming the capture workload.
inline constexpr unsigned capture_warmup_operations = 20;
/// Sets the reference capture rate in frames per second.
inline constexpr unsigned capture_target_fps = 120;
/// Defines the age and settlement deadline in nanoseconds for capture acceptance.
inline constexpr std::uint64_t capture_deadline_ns = 83'333'300;
/// Provides a soft single-crop timing reference in nanoseconds.
inline constexpr std::uint64_t single_crop_reference_ns = 2'800'000;
static_assert(analysis_inventory_capacity >= capture_analysis_seconds * 240);
/// Identifies the starting observation for an analysis duration.
enum class AnalysisOrigin : std::uint8_t {
  /// Measure elapsed time from validated source arrival.
  Arrival,
  /// Measure age from the original media timestamp.
  Source,
  /// Measure compact product transfer stages.
  Readback,
  /// Time a discrete operation independently of presentation age.
  Operation
};

/// Associates a duration slot with its time origin and clock quality.
struct AnalysisClock {
  /// Selects the timestamp or operation boundary used as the starting point.
  AnalysisOrigin origin;
  /// Separates estimated timestamps from directly observed clock values.
  bool estimated{};
};
/// Assigns fixed dense slots to nanosecond duration distributions in the analysis mapping.
enum class AnalysisDuration : std::uint8_t {
  /// Measure analyzed display commit delay from observed arrival.
  arrival_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Arrival}]] = 0,
  /// Track commit delay from arrival when the timing is estimated.
  estimated_arrival_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Arrival, true}]] = 1,
  /// Measure source timestamp age at analyzed display commit.
  source_timestamp_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Source}]] = 2,
  /// Track estimated source timestamp age at analyzed commit.
  estimated_source_timestamp_to_analyzed_commit[[= AnalysisClock{AnalysisOrigin::Source, true}]] =
      3,
  /// Time submission of the compact candidate readback.
  readback_submission[[= AnalysisClock{AnalysisOrigin::Readback}]] = 4,
  /// Measure from readback submission start through physical transfer completion.
  readback_physical_settlement[[= AnalysisClock{AnalysisOrigin::Readback}]] = 5,
  /// Account for time spent delivering diagnostic observations.
  diagnostic_delivery[[= AnalysisClock{AnalysisOrigin::Operation}]] = 6,
  /// Measure the wait for collector capacity before admitting an inference.
  sample_credit[[= AnalysisClock{AnalysisOrigin::Operation}]] = 7,
  /// Measure device time mapping a desktop capture for access.
  desktop_map_gpu[[= AnalysisClock{AnalysisOrigin::Operation}]] = 8,
  /// Measure GPU time sampling desktop pixels.
  desktop_sample_gpu[[= AnalysisClock{AnalysisOrigin::Operation}]] = 9,
  /// Measure device time unmapping desktop capture storage.
  desktop_unmap_gpu[[= AnalysisClock{AnalysisOrigin::Operation}]] = 10,
  /// Record host time spent settling the desktop capture return.
  desktop_return_wall[[= AnalysisClock{AnalysisOrigin::Operation}]] = 11,
  /// Measure the delay between desktop settlement and publication.
  desktop_publication[[= AnalysisClock{AnalysisOrigin::Operation}]] = 12
};
MMLTK_REFLECT_ENUM(AnalysisDuration)
static_assert(frameworks::reflection::enum_values_match_positions<AnalysisDuration>(),
              "analysis duration slots must be dense");
/// Indexes reflected clock annotations by the stable duration ordinal.
inline constexpr auto analysis_clocks =
    frameworks::reflection::materialize<AnalysisDuration>([]<class, class Input>() consteval {
      std::array<AnalysisClock, Input::enumerators.size()> clocks{};
      std::size_t index{};
      template for (constexpr auto member : Input::enumerators) {
        clocks[index++] = frameworks::reflection::reflected_annotation<member, AnalysisClock>();
      }
      return clocks;
    });

/// Pairs arrival and media timestamp metrics of the same clock quality.
struct AnalyzedEndpoints {
  /// Names the arrival-based metric selected for this quality.
  frameworks::reflection::EnumEntry<AnalysisDuration> arrival{};
  /// Names the source-based metric selected for this quality.
  frameworks::reflection::EnumEntry<AnalysisDuration> source{};
};

/// Resolve both presentation age metrics by estimated status at compile time, rejecting missing or
/// duplicate annotations.
inline constexpr auto analyzed_endpoints = [] consteval {
  std::array<AnalyzedEndpoints, 2> endpoints{};  // indexed by estimated
  for (const auto entry : frameworks::reflection::enum_entries<AnalysisDuration>()) {
    const auto clock = analysis_clocks[static_cast<std::size_t>(entry.value)];
    if (clock.origin == AnalysisOrigin::Readback || clock.origin == AnalysisOrigin::Operation)
      continue;
    auto& quality = endpoints[clock.estimated];
    auto& endpoint = clock.origin == AnalysisOrigin::Source ? quality.source : quality.arrival;
    if (!endpoint.name.empty())
      throw "repeated analyzed origin and clock";
    endpoint = entry;
  }
  for (const auto quality : endpoints)
    if (quality.arrival.name.empty() || quality.source.name.empty())
      throw "missing analyzed origin or clock";
  return endpoints;
}();
}  // namespace mmltk::backend::media::live::performance
