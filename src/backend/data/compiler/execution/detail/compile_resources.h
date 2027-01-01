#pragma once
#include "frameworks/reflection/reflected_field_policy.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <stdexcept>

namespace mmltk::backend::data::detail {
/// Group work by CPU admission and workspace protection needs.
enum class CompileWorkClass : std::uint8_t {
  /// Reserve service opportunities for obtaining source artifacts.
  Acquisition,
  /// Group header, projection and archive processing.
  Extraction,
  /// Group metadata, normalization, repair and label tasks.
  Annotations,
  /// Schedule image decoding and conversion.
  Pixels,
  /// Schedule selected source data collection.
  Gather,
  /// Group cache writes and final artifact output.
  Output,
  /// Bound class-indexed arrays and mark an unassigned grant.
  Count
};
/// Select the events that can make a waiting compiler owner ready.
enum class CompileChange : std::uint8_t {
  /// Express an empty set of change causes.
  None = 0,
  /// Indicate that physical resource admission may have changed.
  Resources = 1,
  /// Signal a change in lane availability or scheduling demand.
  Cpu = 2,
  /// Signal that scheduler record eligibility may have changed.
  Records = 4,
  /// Wake a single registered owner for its own state transition.
  Local = 8,
  /// Indicate that resource waiters need a reclamation decision.
  Pressure = 16,
  /// Wake blocked operations for cancellation, failure or retirement.
  Interruption = 32,
  /// Report a change to a reserved admission turn.
  Fairness = 64
};

/// Combine multiple readiness causes in a single mask.
[[nodiscard]] constexpr CompileChange operator|(CompileChange left, CompileChange right) noexcept {
  return static_cast<CompileChange>(static_cast<unsigned>(left) | static_cast<unsigned>(right));
}

/// Select the causes common to two readiness masks.
[[nodiscard]] constexpr CompileChange operator&(CompileChange left, CompileChange right) noexcept {
  return static_cast<CompileChange>(static_cast<unsigned>(left) & static_cast<unsigned>(right));
}

/// Accumulate additional causes in an existing mask.
constexpr CompileChange& operator|=(CompileChange& left, CompileChange right) noexcept {
  return left = left | right;
}

/// Check whether any reported change intersects the requested interests.
[[nodiscard]] constexpr bool includes(CompileChange interests, CompileChange cause) noexcept {
  return (interests & cause) != CompileChange::None;
}
/// Identify which workspace reserve may supplement ordinary storage.
enum class CompileWorkspaceWindow : std::uint8_t {
  /// Request the regular task workspace route.
  Task,
  /// Allow the protected window dedicated to shared source data.
  SharedSource
};
/// Explain which constraint prevented a compiler resource draw.
enum class CompileResourceDenial : std::uint8_t {
  /// Indicate that no modeled constraint denied the request.
  None,
  /// Reject a shape that cannot fit static execution limits.
  Infeasible,
  /// Leave transient capacity available for the selected oversized request.
  ExceptionalDrain,
  /// Exclude unrelated storage while an exceptional allocation is active.
  ExceptionalLineage,
  /// Report that no compatible physical range is currently available.
  ArenaBusy,
  /// Identify existing storage ownership preventing an exceptional allocation.
  RetainedLineage,
  /// Preserve enough execution lanes for protected work.
  Cpu,
  /// Report insufficient room for the requested files and dependent promises.
  Descriptors,
  /// Report insufficient transient capacity for the requested byte charge.
  Bytes,
  /// Report that producer offers cannot cover the needed temporary draw.
  LoanCapacity,
  /// Protect the reserved turn of an older eligible demand.
  AgedDemand,
  /// Indicate that the relevant class cannot claim another scheduler record.
  Records
};
class CompileExecution;
struct CompileWorkspacePlan;
struct CompileAdmission;

/// Signal that requested work cannot be admitted under the available resource constraints.
class InsufficientCompileResources : public std::runtime_error {
public:
  /// Accept a runtime error message explaining the limiting resource.
  using std::runtime_error::runtime_error;
};

/// Declare the complete storage, descriptor and processor needs of a compiler operation.
struct CompileResources {
  /// Request payload or retained control storage in bytes before arena alignment.
  std::uint64_t bytes = 0;
  /// Reserve capacity for files opened directly by this operation.
  std::size_t descriptors = 0;
  /// Protect downstream descriptor capacity and exclude this producer from borrowing unused
  /// workspace. Reserve consumer scratch and output together with the producer.
  bool producer = false;
  /// Request external processors while leaving at least one lane available for consumers. The
  /// nonpreemptible grant includes the calling CPU.
  std::size_t cpu_workers = 0;
  /// Account small persistent file or lease controls separately from data buffers.
  bool retained_handles = false;
  /// Promise descriptor capacity to explicitly bound downstream operations.
  std::size_t continuation_descriptors = 0;
  /// Request payload from the fixed arena. Admission charges alignment separately.
  bool supplied_workspace = false;
  /// Permit the work to use its class's protected completion capacity.
  bool completion_workspace = false;
  /// Identify the class eligible to consume reserved completion storage.
  CompileWorkClass workspace_class = CompileWorkClass::Count;
  /// Account for library bookkeeping outside the supplied workspace in bytes.
  std::uint64_t opaque_bytes = 0;
  /// Choose the compatible task or shared-source workspace region.
  CompileWorkspaceWindow workspace_window = CompileWorkspaceWindow::Task;
  /// Compare every resource quantity, admission flag and workspace selection.
  bool operator==(const CompileResources&) const = default;
  /// Request 8 KiB of retained control storage per descriptor with optional producer and
  /// continuation commitments.
  [[nodiscard]] static CompileResources handles(std::size_t count, bool producer = false,
                                                std::size_t continuation = 0);
};
MMLTK_REFLECT_FIELDS(CompileResources)

/// Override the scheduler's default resource limits for a compilation.
struct CompileExecutionLimits {
  /// Set the transient byte target, defaulting to the workspace plan's budget.
  std::uint64_t transient_bytes = 0;
  /// Limit simultaneous descriptor commitments to the smaller of this nonzero cap and available
  /// process headroom.
  std::size_t descriptors = 0;
  /// Cap claimed job records at no fewer than the worker count, using an automatic limit for zero.
  std::size_t task_records = 0;
  /// Share an optional precomputed arrangement of physical workspace regions.
  std::shared_ptr<const CompileWorkspacePlan> workspace_plan{};
};

/// Describe a prospective retry from actual credits returned before waiting without retaining those
/// credits.
class CompileRetryCustody {
  friend class CompileExecution;
  friend struct CompileAdmission;
  /// Sum the bytes from allowances returned before the retry.
  std::uint64_t bytes_ = 0;
  /// Isolate bytes shared with the failed request's producer ancestry.
  std::uint64_t lineage_bytes_ = 0;
  /// Count returned descriptor draws that must be considered on retry.
  std::size_t descriptors_ = 0;
  /// Account for previously promised descriptor capacity to avoid double charging.
  std::size_t promised_ = 0;

public:
  /// Compare prospective retry costs to identify unchanged demand.
  bool operator==(const CompileRetryCustody&) const = default;
};

/// Share resource custody so the backing is charged once across readers.
class CompileAllowance {
  struct Credits;
  friend struct CompileAdmission;
  friend class CompileResourceWait;

public:
  /// Construct an empty handle that carries no resource credits.
  CompileAllowance() = default;

  /// Test whether the handle has an admitted credit owner.
  [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(credits_); }

  /// Return the byte amount currently retained by this grant.
  [[nodiscard]] std::uint64_t bytes() const noexcept;
  /// Return the direct descriptor capacity still assigned to this grant.
  [[nodiscard]] std::size_t descriptors() const noexcept;
  /// Borrow the supplied arena bytes, materializing exceptional storage when necessary.
  [[nodiscard]] std::span<std::byte> workspace() const;
  /// Check whether this workspace uses the exclusive oversized allocation.
  [[nodiscard]] bool exceptional_workspace() const noexcept;
  /// Borrow the assigned processor list until the external grant physically retires.
  [[nodiscard]] std::span<const int> cpus() const noexcept;

  /// Test whether two nonempty allowances share the same credit owner.
  [[nodiscard]] bool aliases(const CompileAllowance& other) const noexcept {
    return credits_ && credits_ == other.credits_;
  }

  /// Request byte and external processor retirement after releasing storage. Active users, offers
  /// and supplied arena leases preserve charges until settled. Join workers before requesting
  /// retirement. Aliases retain descriptor commitments and partitioned children retain separate
  /// byte charges.
  void retire_workspace() const noexcept;
  /// Release unused continuation promises and route subsequent child returns through this grant.
  void release_unused_continuation() const noexcept;
  /// Return direct and unused promised capacity after closing files and transferring all needed
  /// child reservations. Live children may still return through the retired owner.
  void retire_descriptors() const noexcept;
  /// Transfer a settled storage prefix to a new grant without recharging it, sharing loan
  /// obligations for positive partitions. Partition before exposing the grant to readers and
  /// outside any unused-workspace offer.
  [[nodiscard]] CompileAllowance split_storage(std::uint64_t);

private:
  friend class CompileExecution;

  /// Adopt shared admission credits without charging another reservation.
  explicit CompileAllowance(std::shared_ptr<Credits> value) : credits_(std::move(value)) {}

  /// Keep resource ancestry and physical grants alive through their last alias.
  std::shared_ptr<Credits> credits_;
};
}  // namespace mmltk::backend::data::detail
