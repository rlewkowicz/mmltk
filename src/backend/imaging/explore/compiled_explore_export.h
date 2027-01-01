#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string_view>
#include <vector>

namespace mmltk::backend::data {
class CompiledDataset;
}

/// Declare the CPU placement shared with export workers.
namespace mmltk::common::system {
struct ExecutionPlacement;
}

/// Browse, render and export committed selections from compiled datasets.
namespace mmltk::backend::imaging::explore {
/// Retain a matched dataset and filter order across gallery retirement or path replacement.
struct CompiledExploreSelection final {
  /// Shared immutable source retained for all selected indices.
  std::shared_ptr<const data::CompiledDataset> dataset;
  /// Shared compiled image indices in committed browsing order.
  std::shared_ptr<const std::vector<std::uint32_t>> order;
};

/// Filter exported objects by class and required annotation types.
struct ExploreExportOptions final {
  /// One flag per dataset class with at least one selected.
  std::vector<bool> visible_classes;
  /// Permit box-only export. Mask and skeleton exports always include bounding boxes.
  bool boxes;
  /// Require instance masks and include their runs.
  bool masks;
  /// Require complete class keypoint sets and emit joint data.
  bool skeletons;
};

/// Running totals reported as completed images drain in order.
struct ExploreExportProgress {
  /// Selection entries consumed, including skipped images.
  std::uint32_t processed = 0;
  /// Nonempty images included in the staged manifest.
  std::uint32_t written = 0;
};
MMLTK_REFLECT_FIELDS(ExploreExportProgress)
/// Receive updated counts on the draining thread.
using ExportProgressSink = std::function<void(ExploreExportProgress)>;
/// Publish a nonempty train, val or test split atomically. Return false on no matches, cancellation
/// before admission or denied admission. Invalid selections, options, splits and I/O failures
/// throw. Capture placement before narrowing affinity. Default workers use eligible CPUs minus two,
/// clamped from one to selection size. Publication I/O runs outside the admission lock.
[[nodiscard]] bool export_compiled_selection(const CompiledExploreSelection&,
                                             const ExploreExportOptions&, std::string_view split,
                                             const std::filesystem::path& destination,
                                             std::stop_token, const ExportProgressSink& = {},
                                             const std::function<bool()>& begin_publication = {},
                                             const common::system::ExecutionPlacement* = nullptr,
                                             std::size_t workers = 0);
}  // namespace mmltk::backend::imaging::explore
