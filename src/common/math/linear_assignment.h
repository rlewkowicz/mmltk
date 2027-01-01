#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include <memory_resource>

namespace mmltk::common::math {
/// Distinguish a completed matching from infeasible or invalid cost input.
enum class RectangularLsApStatus : std::uint8_t {
  /// Every entry on the smaller side was matched, including the empty case.
  kOk = 0,
  /// No finite augmenting path can complete the assignment.
  kInfeasible = 1,
  /// A cost is NaN or becomes negative infinity after conversion to minimization.
  kInvalid = 2,
};

/// Reusable mutable scratch space for one rectangular assignment solve at a time.
struct RectangularLsApWorkspace {
  /// Back all scratch arrays with the supplied memory resource, which must outlive their
  /// allocations.
  explicit RectangularLsApWorkspace(
      std::pmr::memory_resource* resource = std::pmr::get_default_resource())
      : transposed_cost(resource),
        row_duals(resource),
        column_duals(resource),
        shortest_path_costs(resource),
        path(resource),
        column_for_row(resource),
        row_for_column(resource),
        visited_rows(resource),
        visited_columns(resource),
        remaining_columns(resource),
        sorted_indices(resource) {}

  /// Writable matrix used only when transposing tall inputs or negating costs for maximization.
  std::pmr::vector<double> transposed_cost;
  /// Dual potentials for rows of the normalized minimization problem.
  std::pmr::vector<double> row_duals;
  /// Column potentials subtracted when computing reduced edge costs.
  std::pmr::vector<double> column_duals;
  /// Best reduced path cost found to each column in the current search.
  std::pmr::vector<double> shortest_path_costs;
  /// Predecessor row for each column along the current augmenting paths.
  std::pmr::vector<std::intptr_t> path;
  /// Current matched column for each normalized row, initially minus one.
  std::pmr::vector<std::intptr_t> column_for_row;
  /// Reverse matching with minus one marking an available column.
  std::pmr::vector<std::intptr_t> row_for_column;
  /// Mark rows reached during the current search for dual updates.
  std::pmr::vector<bool> visited_rows;
  /// Record columns removed from consideration during this augmentation.
  std::pmr::vector<bool> visited_columns;
  /// Working list of unvisited column indices, initially in reverse order.
  std::pmr::vector<std::intptr_t> remaining_columns;
  /// Permutation used to restore ascending input row order after solving a transposed problem.
  std::pmr::vector<std::intptr_t> sorted_indices;
};

/// Minimize or maximize a row-major cost matrix with nonnegative dimensions. On success each output
/// receives one zero-based index per element of the smaller dimension, in ascending row order.
RectangularLsApStatus solve_rectangular_linear_sum_assignment(int64_t num_rows, int64_t num_cols,
                                                              const double* cost_matrix,
                                                              bool maximize, int64_t* row_indices,
                                                              int64_t* col_indices,
                                                              RectangularLsApWorkspace& workspace);
}  // namespace mmltk::common::math
