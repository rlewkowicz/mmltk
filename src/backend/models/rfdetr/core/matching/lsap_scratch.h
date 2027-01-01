#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <vector>
#include "common/math/linear_assignment.h"

namespace mmltk::backend::models::rfdetr {
/// Retains rectangular assignment scratch up to the largest problem handled by one solver worker.
struct LsapScratch final {
  /// Uses the supplied memory resource for reusable cost and index storage, defaulting to the
  /// process resource.
  explicit LsapScratch(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
      : costs(resource),
        solver(resource),
        row_indices(resource),
        col_indices(resource),
        batch_rows(resource),
        batch_cols(resource) {}

  /// Stores the current rectangular cost matrix widened to double in row-major order.
  std::pmr::vector<double> costs;
  /// Retains internal work arrays across successive minimum-cost assignment solves.
  common::math::RectangularLsApWorkspace solver;
  /// Collects the selected query rows of the current assignment problem.
  std::pmr::vector<std::int64_t> row_indices;
  /// Pairs each selected query with its chosen target column.
  std::pmr::vector<std::int64_t> col_indices;
  /// Accumulates query indices with group offsets across a single image.
  std::pmr::vector<std::int64_t> batch_rows;
  /// Accumulates matching image-local target columns across query groups.
  std::pmr::vector<std::int64_t> batch_cols;

  /// Reserves index capacity for nonnegative single-problem and grouped assignment sizes without
  /// changing vector lengths.
  void ensure_assignment_capacity(std::int64_t assignment_size,
                                  std::int64_t grouped_assignment_size) {
    row_indices.reserve(static_cast<std::size_t>(assignment_size));
    col_indices.reserve(static_cast<std::size_t>(assignment_size));
    batch_rows.reserve(static_cast<std::size_t>(grouped_assignment_size));
    batch_cols.reserve(static_cast<std::size_t>(grouped_assignment_size));
  }
};
}  // namespace mmltk::backend::models::rfdetr
