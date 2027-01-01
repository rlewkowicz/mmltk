#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace mmltk::backend::data {
/// Bound a source progress message to 1024 bytes.
inline constexpr std::size_t kDatasetCompileProgressTextCapacity = 1024U;
/// Identify the benchmark origin contributing acquisition and repair progress.
enum class BenchmarkDatasetSource : std::uint8_t {
  /// Report contributions from the 2017 COCO release.
  kCoco2017,
  /// Track the second Objects365 release independently of the first.
  kObjects365V2,
  /// Track the seventh Open Images release.
  kOpenImagesV7,
  /// Report acquisition and normalization of COCONut data.
  kCoconut,
  /// Track the original Objects365 release independently of version two.
  kObjects365V1,
};

/// Return the source's display label or a fallback for an unknown value.
[[nodiscard]] inline constexpr std::string_view benchmark_source_label(
    BenchmarkDatasetSource source) noexcept {
  switch (source) {
    case BenchmarkDatasetSource::kCoco2017:
      return "COCO 2017";
    case BenchmarkDatasetSource::kObjects365V2:
      return "Objects365 v2";
    case BenchmarkDatasetSource::kOpenImagesV7:
      return "Open Images v7";
    case BenchmarkDatasetSource::kCoconut:
      return "COCONut";
    case BenchmarkDatasetSource::kObjects365V1:
      return "Objects365 v1";
  }
  return "Unknown source";
}

/// Describe the latest artifact transfer separately from cumulative source totals.
struct BenchmarkTransferProgress final {
  /// Count the retained prefix and accepted writes, excluding discarded response bodies.
  std::uint64_t completed_bytes = 0;
  /// Give the expected byte length, using zero until the size is established.
  std::uint64_t total_bytes = 0;
  /// Count durable bytes available before the current attempt.
  std::uint64_t retained_bytes = 0;
  /// Identify the current attempt within the artifact transfer.
  std::uint32_t attempt = 0;
  /// Indicate that the artifact was satisfied from local storage.
  bool cache_hit = false;
  /// Indicate that acquisition continued from a retained prefix.
  bool resumed = false;

  /// Require retained bytes to fit completed bytes and completed bytes to fit any known total.
  [[nodiscard]] bool valid() const noexcept {
    return retained_bytes <= completed_bytes &&
           (total_bytes == 0 || completed_bytes <= total_bytes);
  }

  /// Compare all counters and transfer outcomes for snapshot changes.
  bool operator==(const BenchmarkTransferProgress&) const = default;
};
MMLTK_REFLECT_FIELDS(BenchmarkTransferProgress)

/// Summarize acquisition, reuse and repair for one benchmark source.
struct BenchmarkSourceProgress {
  /// Associate the accumulated counts with a dataset release.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
  /// Describe the current source operation within the progress text bound.
  MMLTK_MAX_BYTES(kDatasetCompileProgressTextCapacity) std::string activity;
  /// Attach the latest individual artifact observation when available.
  std::optional<BenchmarkTransferProgress> transfer{};
  /// Accumulate accepted bytes across contributions from this source.
  std::uint64_t completed_bytes = 0;
  /// Sum reported byte targets subject to the total-known flag.
  std::uint64_t total_bytes = 0;
  /// Count successful image contributions still credited to this source.
  std::uint64_t completed_images = 0;
  /// Give the expected image population for this source.
  std::uint64_t total_images = 0;
  /// Count previously credited images explicitly removed during repair.
  std::uint64_t invalidated_images = 0;
  /// Count retries independently of successful image progress.
  std::uint64_t retry_count = 0;
  /// Report whether acquisition used cached source data.
  bool cache_hit = false;
  /// Report whether source acquisition continued an earlier transfer.
  bool resumed = false;
  /// Indicate that this source has finished contributing.
  bool complete = false;
  /// Clear when an observed contribution has unknown size, leaving unobserved sources neutral.
  bool byte_total_known = true;
  /// Compare source identity, activity, counters and optional transfer detail.
  bool operator==(const BenchmarkSourceProgress&) const = default;
};
MMLTK_REFLECT_ENUM(BenchmarkDatasetSource)
MMLTK_REFLECT_FIELDS(BenchmarkSourceProgress)
/// Classify independent compiler work using fixed-size facts suitable for nonthrowing snapshots.
enum class DatasetCompileActivity : std::uint8_t {
  /// Indicate that work has yet to start or resume.
  Waiting,
  /// Mark a track skipped because this input needs no corresponding work.
  Unnecessary,
  /// Report that inputs are being obtained or reused.
  Acquiring,
  /// Report conversion of source records to a consistent representation.
  Normalizing,
  /// Report work that readies inputs for compilation.
  Preparing,
  /// Report active transformation into compiled storage.
  Compiling,
  /// Indicate that the track has finished its required contributions.
  Complete
};
/// Choose the unit shared by the completed, total and invalidated counters.
enum class DatasetCompileUnit : std::uint8_t {
  /// Count discrete contributions with no more specific unit.
  Items,
  /// Measure the amount of transferred data.
  Bytes,
  /// Measure progress by source or compiled image.
  Images,
  /// Measure progress by processed table record.
  Rows
};
MMLTK_REFLECT_ENUM(DatasetCompileActivity)
MMLTK_REFLECT_ENUM(DatasetCompileUnit)

/// Describe the activity and progress of one independently advancing track.
struct DatasetCompileTrack final {
  /// Count accepted work in the declared unit.
  std::uint64_t completed = 0;
  /// Give the expected amount when the total is known.
  std::uint64_t total = 0;
  /// Distinguish a measured zero target from an unknown amount.
  bool total_known = false;
  /// Mark work currently in progress, mutually exclusive with completion.
  bool active = false;
  /// Mark the track as settled and inactive.
  bool complete = false;
  /// Explain the work represented by the current counters.
  DatasetCompileActivity activity = DatasetCompileActivity::Waiting;
  /// Count successful contributions later removed by repair, excluding attempts.
  std::uint64_t invalidated = 0;
  /// Identify the quantity measured by the counters.
  DatasetCompileUnit unit = DatasetCompileUnit::Items;

  /// Check enum values, any known upper bound and mutually exclusive activity flags.
  [[nodiscard]] bool valid() const noexcept {
    return frameworks::reflection::enum_contains(unit) &&
           frameworks::reflection::enum_contains(activity) &&
           (!total_known || completed <= total) && !(active && complete);
  }

  /// Compare progress counts, activity flags and the measurement unit.
  bool operator==(const DatasetCompileTrack&) const = default;
};

/// Keep independent acquisition, annotation and image milestones in one snapshot.
struct DatasetCompileTracks final {
  /// Measure source acquisition in bytes by default.
  DatasetCompileTrack acquisition{.unit = DatasetCompileUnit::Bytes};
  /// Measure annotation preparation in images by default.
  DatasetCompileTrack labels{.unit = DatasetCompileUnit::Images};
  /// Measure pixel preparation in images by default.
  DatasetCompileTrack pixels{.unit = DatasetCompileUnit::Images};
  /// Require every reflected progress track to satisfy its local invariants.
  [[nodiscard]] bool valid() const noexcept;
  /// Compare all track observations including invalidations.
  bool operator==(const DatasetCompileTracks&) const = default;
};
MMLTK_REFLECT_FIELDS(DatasetCompileTrack)
MMLTK_REFLECT_FIELDS(DatasetCompileTracks)

inline bool DatasetCompileTracks::valid() const noexcept {
  bool result = true;
  frameworks::reflection::visit_materialized_members<DatasetCompileTracks>(
      [&]<class Field>(const auto&) { result = result && (this->*Field::pointer).valid(); });
  return result;
}

/// Render counts, unknown totals, activity and any repair deductions for each track.
[[nodiscard]] inline std::string format_dataset_compile_tracks(const DatasetCompileTracks& tracks) {
  const auto format = [](std::string_view name, const DatasetCompileTrack& track) {
    return std::string(name) + " " + std::to_string(track.completed) + "/" +
           (track.total_known ? std::to_string(track.total) : "?") +
           (track.activity == DatasetCompileActivity::Unnecessary ? " unnecessary"
            : track.complete                                      ? " complete"
            : track.active                                        ? " active"
                                                                  : " waiting") +
           (track.invalidated ? " (" + std::to_string(track.invalidated) + " invalidated)" : "");
  };
  std::string result;
  frameworks::reflection::visit_materialized_members<DatasetCompileTracks>(
      [&]<class Field>(const auto&) {
        constexpr auto name = [] consteval -> std::string_view {
          if constexpr (Field::pointer == &DatasetCompileTracks::acquisition)
            return "Acquisition";
          else if constexpr (Field::pointer == &DatasetCompileTracks::labels)
            return "Labels/masks";
          else if constexpr (Field::pointer == &DatasetCompileTracks::pixels)
            return "Pixels";
          else
            static_assert(false, "missing compile track CLI name");
        }();
        if (!result.empty())
          result += " | ";
        result += format(name, tracks.*Field::pointer);
      });
  return result;
}
}  // namespace mmltk::backend::data
