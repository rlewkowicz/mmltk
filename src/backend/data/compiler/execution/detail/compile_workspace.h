#pragma once
#include "compile_arena_observation.h"
#include "compile_resources.h"
#include "compile_pixel_workspace.h"
#include "backend/imaging/resample/image_resize.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>
#include <utility>

namespace mmltk::backend::data::detail {
/// Describe normal and protected completion storage requirements for one work class.
struct CompileWorkspaceProfile {
  /// Size a representative ordinary task in bytes.
  std::size_t normal_bytes = 0;
  /// Reserve enough bytes for a task that must complete under pressure.
  std::size_t completion_bytes = 0;
};

/// Partition a bounded pinned budget among reusable contexts, shared work and protected completion.
struct CompileWorkspacePlan {
  /// Limit normal pinned backing to six GiB.
  static constexpr std::uint64_t ceiling = 6ULL << 30;
  /// Record total planned backing including protected windows in bytes.
  std::uint64_t budget = 0;
  /// Reserve shared and class-specific windows before assigning ordinary regions.
  std::uint64_t protected_bytes = 0;
  /// Size the normal reusable context in bytes.
  std::size_t context_bytes = 0;
  /// Count ordinary contexts admitted by the selected budget.
  std::size_t contexts = 0;
  /// Set aside storage for shared source windows in bytes.
  std::size_t shared_bytes = 0;
  /// Record the actual byte capacity of each planned context.
  std::vector<std::size_t> context_capacities;
  /// Index protected completion byte ranges by work class.
  std::vector<std::size_t> completion;
  /// Build a page-aligned plan for the enabled profiles and workers, rejecting budgets unable to
  /// cover protected windows.
  [[nodiscard]] static CompileWorkspacePlan prepare(std::size_t workers,
                                                    std::span<const CompileWorkspaceProfile>,
                                                    std::size_t shared_windows,
                                                    std::uint64_t explicit_budget = 0);
};

/// Estimate square image work and source windows automatically, or divide an explicit budget
/// without protected windows.
[[nodiscard]] CompileWorkspacePlan compile_workspace_plan(
    std::size_t workers, std::uint32_t resolution, bool perceptual, std::size_t reader_window = 0,
    std::uint64_t explicit_budget = 0, std::size_t encoded_window = 0,
    imaging::resample::RgbResizeMethod method = imaging::resample::kDefaultResizeMethod);
/// Plan active classes from a pixel policy, annotation profile and source buffer requirements.
[[nodiscard]] CompileWorkspacePlan compile_workspace_plan(std::size_t workers, CompilePixelPolicy,
                                                          std::span<const CompileWorkClass> enabled,
                                                          CompileWorkspaceProfile annotations,
                                                          std::size_t encoded_window,
                                                          std::size_t pixel_input_bytes = 0,
                                                          std::size_t source_window = 0);

/// Share an arena extent across immutable descendants until the final physical borrower releases
/// it.
class CompileArenaLease final {
  struct State;
  friend class CompileArenaBank;

  /// Associate an admitted allocation with a particular byte range.
  explicit CompileArenaLease(std::shared_ptr<State> state, std::size_t offset, std::size_t bytes)
      : state_(std::move(state)), offset_(offset), bytes_(bytes) {}

  /// Share backing ownership independently of each view's extent.
  std::shared_ptr<State> state_;
  /// Locate the slice relative to its shared allocation in bytes.
  std::size_t offset_ = 0;
  /// Bound access to the number of bytes assigned to this view.
  std::size_t bytes_ = 0;

public:
  /// Create a lease without a backing allocation.
  CompileArenaLease() = default;

  /// Test whether storage ownership is present.
  [[nodiscard]] explicit operator bool() const noexcept { return bool(state_); }

  /// Borrow this range and materialize exceptional backing on demand outside scheduler locks.
  [[nodiscard]] std::span<std::byte> bytes() const;
  /// Return the usable byte length of the current view.
  [[nodiscard]] std::size_t capacity() const noexcept;
  /// Identify a lease backed by an exclusive oversized allocation.
  [[nodiscard]] bool exceptional() const noexcept;
  /// Create a checked subrange sharing the original allocation lifetime.
  [[nodiscard]] CompileArenaLease slice(std::size_t offset, std::size_t bytes) const;
};

/// Manage reusable placed storage and a separate exclusive route for requests exceeding ordinary
/// capacity.
class CompileArenaBank final {
  friend class CompileArenaLease;
  struct State;
  /// Retain region metadata and physical storage through outstanding leases.
  std::shared_ptr<State> state_;

public:
  /// Set the minimum allocation boundary used for ordinary slices in bytes.
  static constexpr std::size_t alignment = 64;

  /// Report planned capacity, physical use and optional arena diagnostics.
  struct Snapshot {
    /// Give the normal pinned budget in bytes.
    std::uint64_t locked = 0;
    /// Add materialized exceptional memory to ordinary backing in bytes.
    std::uint64_t resident = 0;
    /// Count requested ordinary workspace bytes in use.
    std::uint64_t leased = 0;
    /// Measure currently materialized oversized storage in bytes.
    std::uint64_t exceptional = 0;
    /// Record peak total backing including ordinary storage during exceptional use.
    std::uint64_t exceptional_peak = 0;
    /// Measure the charged exceptional extent even before materialization.
    std::uint64_t exceptional_reserved = 0;
    /// Count observed allocations revisiting already used portions of a region.
    std::uint64_t reused = 0;
    /// Count exceptional allocations physically released after materialization.
    std::uint64_t physical_retirements = 0;
    /// Include optional occupancy, alignment and fragmentation measurements.
    CompileArenaObservation observation{};
  };

  /// Allocate the planned regions across NUMA nodes and notify the caller after physical capacity
  /// changes.
  CompileArenaBank(const CompileWorkspacePlan&, std::span<const int> numa_nodes,
                   std::function<void()> released, bool observe = false);
  /// Borrow the fixed plan used to initialize the bank.
  [[nodiscard]] const CompileWorkspacePlan& plan() const noexcept;
  /// Test current availability, using ordinary storage before compatible protected windows.
  [[nodiscard]] bool fits(std::size_t bytes, bool completion = false,
                          CompileWorkClass = CompileWorkClass::Count,
                          CompileWorkspaceWindow = CompileWorkspaceWindow::Task) const;
  /// Check structural fit in a compatible region independent of occupancy or active exceptional
  /// work.
  [[nodiscard]] bool normal_fit(std::size_t bytes, bool completion = false,
                                CompileWorkClass = CompileWorkClass::Count,
                                CompileWorkspaceWindow = CompileWorkspaceWindow::Task) const;
  /// Return the largest compatible normal region size in bytes.
  [[nodiscard]] std::size_t normal_capacity(
      bool completion = false, CompileWorkClass = CompileWorkClass::Count,
      CompileWorkspaceWindow = CompileWorkspaceWindow::Task) const noexcept;
  /// Compute the occupancy-independent aligned charge, using page rounding for oversized requests.
  [[nodiscard]] std::size_t reservation_bytes(
      std::size_t bytes, bool completion = false, CompileWorkClass = CompileWorkClass::Count,
      CompileWorkspaceWindow = CompileWorkspaceWindow::Task) const;
  /// Test whether an exceptional reservation still holds exclusive access.
  [[nodiscard]] bool exceptional_active() const;
  /// Lease a compatible range or, after unrelated users drain, reserve an oversized allocation
  /// materialized on first byte access.
  [[nodiscard]] CompileArenaLease acquire(std::size_t bytes, bool exceptional,
                                          bool completion = false,
                                          CompileWorkClass = CompileWorkClass::Count,
                                          CompileWorkspaceWindow = CompileWorkspaceWindow::Task);
  /// Capture a consistent accounting snapshot while holding the bank lock.
  [[nodiscard]] Snapshot snapshot() const;
  /// Report the largest currently available contiguous extent for the requested workspace class and
  /// window.
  [[nodiscard]] std::uint64_t largest_available(bool completion, CompileWorkClass,
                                                CompileWorkspaceWindow) const;
};
}  // namespace mmltk::backend::data::detail
