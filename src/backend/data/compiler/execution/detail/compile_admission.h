#pragma once
#include "compile_resources.h"
#include "compile_workspace.h"
#include "common/math/checked_arithmetic.h"
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <source_location>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mmltk::backend::data::detail {
/// Expose a producer's unused byte capacity to other admitted work for a bounded lifetime. A
/// borrower prolongs the producing commitment without retaining its workers or callbacks.
struct CompileWorkspaceOffer {
  /// Limit borrowing to the unused portion offered by this producer.
  std::uint64_t bytes = 0;
  /// Count outstanding draws that must retire before withdrawal completes.
  std::size_t borrowers = 0;
  /// Track the offered bytes already assigned to borrowers.
  std::uint64_t lent = 0;
};

/// Share a single accounting lifetime across aliases of an admitted resource grant.
struct CompileAllowance::Credits {
  /// Group shared draws so a partition can retain loans without a second charge. Allocate a new
  /// snapshot under the admission mutex before changing borrower counts so allocation failure
  /// preserves both owners.
  class Loans final {
    /// Hold a quantified draw against a single producer offer.
    struct Loan {
      /// Keep the lending producer's offer alive for the lifetime of this draw.
      std::shared_ptr<CompileWorkspaceOffer> offer;
      /// Remember the exact byte amount to return on final release.
      std::uint64_t bytes;

      /// Charge the byte draw and count one additional borrower.
      Loan(std::shared_ptr<CompileWorkspaceOffer> value, std::uint64_t count)
          : offer(std::move(value)), bytes(count) {
        offer->lent += bytes;
        ++offer->borrowers;
      }

      /// Return the draw and remove its borrower when the last alias retires.
      ~Loan() {
        offer->lent -= bytes;
        --offer->borrowers;
      }
    };

    /// Retain shared loan records across storage partitions.
    std::vector<std::shared_ptr<Loan>> loans_;

  public:
    /// Begin with no borrowed capacity.
    Loans() = default;
    /// Require explicit sharing of loan records through the partition operation.
    Loans(const Loans&) = delete;
    /// Prevent assignment from silently replacing outstanding loan custody.
    Loans& operator=(const Loans&) = delete;

    /// Check whether any producer still backs these workspace bytes.
    [[nodiscard]] bool empty() const noexcept { return loans_.empty(); }

    /// Draw the requested bytes across offers or unwind the partial charges on failure.
    void attach(const std::vector<std::shared_ptr<CompileWorkspaceOffer>>& offers,
                std::uint64_t bytes) {
      std::vector<std::shared_ptr<Loan>> selected;
      selected.reserve(offers.size());
      for (const auto& offer : offers) {
        const auto draw = std::min(bytes, offer->bytes - offer->lent);
        if (!draw)
          continue;
        selected.push_back(std::make_shared<Loan>(offer, draw));
        bytes -= draw;
        if (!bytes)
          break;
      }
      if (bytes)
        throw std::logic_error("compile workspace loan exceeds participating offers");
      loans_.swap(selected);
    }

    /// Share the existing quantified draws without charging their producers again.
    void clone(const Loans& source) { loans_ = source.loans_; }

    /// Release this owner's references to all borrowed capacity.
    void retire() noexcept { loans_.clear(); }
  };

  /// Retain all borrowed workspace charges until the last physical descendant releases them.
  Loans workspace_loans;

  /// Share an aligned allocation's padding charge independently of its payload slices.
  struct ArenaPadding {
    /// Retain the admission ledger until the last padding owner retires.
    std::shared_ptr<CompileAdmission> owner;
    /// Measure charged bytes beyond the useful workspace.
    std::uint64_t bytes = 0;
    /// Choose whether the padding belongs to retained handle or transient accounting.
    bool retained_handles = false;
    /// Return padding to the appropriate budget after physical retirement.
    ~ArenaPadding();
  };

  /// Keep shared padding charged until all aliases have released their physical leases.
  std::shared_ptr<ArenaPadding> arena_padding;
  /// Hold the actual supplied workspace for this credit.
  CompileArenaLease arena;
  /// Share the session-wide admission authority governing this grant.
  std::shared_ptr<CompileAdmission> owner;
  /// Retain the outstanding dimensions of the admitted request.
  CompileResources resources;

  /// Return this grant's charged bytes, including shared padding only at its oldest owner.
  [[nodiscard]] std::uint64_t charged_bytes() const noexcept {
    // An ancestry walk counts shared physical padding only at its oldest owner.
    if (arena_padding) {
      for (auto* ancestor = parent.get(); ancestor; ancestor = ancestor->parent.get())
        if (ancestor->arena_padding == arena_padding)
          return resources.bytes;
      return resources.bytes + arena_padding->bytes;
    }
    return resources.bytes;
  }

  /// Keep the producer's promises available to dependent work.
  std::shared_ptr<Credits> parent;
  /// Count unclaimed descriptor promises for future continuations.
  std::size_t available = 0;
  /// Track descriptor capacity drawn from an ancestor's promises.
  std::size_t borrowed = 0;
  /// Delay workspace retirement while CPU users hold the grant.
  std::size_t cpu_users = 0;
  /// Prevent an uncommitted grant from returning resources it never charged.
  bool charged = false;
  /// Remember that this owner has finished its descriptor operations.
  bool descriptors_retired = false;
  /// Close the grant to further draws on its continuation promises.
  bool continuations_released = false;
  /// Defer release until active users, offers and physical backing have settled.
  bool workspace_retirement_pending = false;
  /// Identify the site responsible for the reservation in diagnostic observations.
  std::source_location location;
  /// Prevent concurrent offers and resizing while unused bytes are on loan.
  std::shared_ptr<CompileWorkspaceOffer> workspace_offer;
  /// Record the physical lane indices reserved for external execution.
  std::vector<std::size_t> cpu_lanes;
  /// Expose the processor identifiers assigned to those lanes.
  std::vector<int> cpus;

  /// Bind a request to its ledger and initialize its dependent descriptor capacity.
  Credits(std::shared_ptr<CompileAdmission> value, CompileResources demand,
          std::shared_ptr<Credits> producing)
      : owner(std::move(value)),
        resources(demand),
        parent(std::move(producing)),
        available(demand.continuation_descriptors) {}

  /// Release the remaining charged resources on final ownership loss.
  ~Credits();
};

/// Enforce shared byte, descriptor and processor limits for compiler work and its continuations.
struct CompileAdmission {
  /// Refer to the resource grant carrying physical and ancestry information.
  using Credits = CompileAllowance::Credits;
  /// Identify which admission predicates a transition can affect.
  using Change = CompileChange;

  /// Explain whether a request fits and how much offered capacity it needs.
  struct Eligibility {
    /// Indicate that every applicable constraint permits admission.
    bool fits = false;
    /// Quantify the byte draw required from active producer offers.
    std::uint64_t loan_bytes = 0;
    /// Identify the first constraint that prevents this admission.
    CompileResourceDenial denial = CompileResourceDenial::None;
  };

  /// Share physical workspace availability with the resource checks.
  std::shared_ptr<CompileArenaBank> arenas;
  /// Serialize reservations, returns and readiness publication.
  std::mutex mutex;
  /// Wake callers waiting on admission predicate changes.
  std::condition_variable changed;
  /// Advance the general wait generation for changes beyond pressure alone.
  std::uint64_t generation = 0;
  /// Version resource eligibility independently of unrelated notifications.
  std::uint64_t resource_generation = 0;
  /// Record pending readiness under the lock for later callback delivery outside it.
  std::function<void(Change)> publish_change;
  /// Return externally granted lane indices to the scheduler.
  std::function<void(std::span<const std::size_t>)> release_cpus;
  /// Reserve processor capacity for protected work classes.
  std::size_t protected_cpus = 0;
  /// Set the normal transient byte target for this execution.
  std::uint64_t target = 0;
  /// Count transient workspace bytes currently charged.
  std::uint64_t bytes = 0;
  /// Track retained-handle bytes separately from transient workspace.
  std::uint64_t handle_bytes = 0;
  /// Sum positive byte offers still open for borrowing.
  std::uint64_t offered_bytes = 0;
  /// Account for opaque library allocations outside supplied workspace.
  std::uint64_t opaque_bytes = 0;
  /// Index producers with positive lendable capacity, leaving zero-sized offers private.
  std::vector<std::shared_ptr<CompileWorkspaceOffer>> workspace_offers;
  /// Bound the combined live and promised descriptor demand.
  std::size_t descriptor_capacity = 0;
  /// Count descriptors assigned to operations.
  std::size_t descriptors = 0;
  /// Count outstanding descriptor promises still available to dependent work.
  std::size_t committed = 0;
  /// Limit CPU grants to the resolved execution domain.
  std::size_t cpu_capacity = 0;
  /// Record occupied scheduler CPU capacity.
  std::size_t active = 0;
  /// Count processors currently granted to external helpers.
  std::size_t external_cpus = 0;
  /// Track registered admission waiters including non-resource changes.
  std::size_t waiters = 0;
  /// Count external waiters currently contributing to resource pressure.
  std::size_t resource_waiters = 0;
  /// Count parked records waiting for bytes or descriptors.
  std::size_t resource_jobs = 0;
  /// Count withdrawing offers still waiting on physical borrowers.
  std::size_t withdrawals = 0;
  /// Identify the parent allowance of the selected exceptional request. The selected constraint
  /// pauses new transient production while existing consumers finish.
  const Credits* draining_parent = nullptr;
  /// Close new transient production while this oversized request drains competing storage.
  std::uint64_t draining_bytes = 0;

  /// Detect exceptional backing anywhere in the allowance ancestry.
  [[nodiscard]] static bool exceptional_custody(const Credits* credit) {
    for (; credit; credit = credit->parent.get())
      if (credit->arena.exceptional())
        return true;
    return false;
  }

  /// Check whether supplied bytes cannot fit any eligible normal arena extent.
  [[nodiscard]] bool oversized(CompileResources value) const {
    return value.supplied_workspace && value.bytes && arenas &&
           !arenas->normal_fit(value.bytes, value.completion_workspace, value.workspace_class,
                               value.workspace_window);
  }

  /// Enable optional admission cost accounting.
  bool tracing = false;
  /// Retain diagnostic credit identities only when observations require them.
  bool observe_credits = false;
  /// Count calls that evaluate resource eligibility.
  mutable std::uint64_t eligibility_probes = 0;
  /// Accumulate observed time to acquire the admission lock in nanoseconds.
  std::uint64_t admission_lock_ns = 0;
  /// Borrow active credit records for diagnostics under the admission lock.
  std::vector<Credits*> observed_credits;

  /// Advance affected generations, publish relevant changes and wake waiting callers.
  void notify(Change change) noexcept {
    if (change == Change::None)
      return;
    if (includes(change, Change::Resources))
      ++resource_generation;
    // Pressure registration must not invalidate its own failed reserve attempt.
    if (change != Change::Pressure)
      ++generation;
    changed.notify_all();
    if (publish_change)
      publish_change(change);
  }

  /// Report whether external demands or parked records need resource reclamation.
  [[nodiscard]] bool pressure() const noexcept { return resource_waiters || resource_jobs; }

  /// Adjust a pressure counter and notify when new pressure arrives or the last blocker leaves.
  void change_pressure(std::size_t& owners, bool before, bool after) noexcept {
    if (before == after)
      return;
    const auto previous = pressure();
    if (after)
      ++owners;
    else
      --owners;
    if (after || previous != pressure())
      notify(Change::Pressure);
  }

  /// Protect consumer descriptor headroom while counting a producer's explicit promises only once.
  [[nodiscard]] std::size_t descriptor_ceiling(CompileResources value) const {
    // An explicit dependent promise already reserves consumer headroom. Count
    // that capacity once; otherwise persistent output files can strand every
    // source before its first open even though its complete chain fits.
    const auto headroom = value.producer ? std::min<std::size_t>(8, descriptor_capacity / 4) : 0;
    return descriptor_capacity - (headroom - std::min(headroom, value.continuation_descriptors));
  }

  /// Check that the request can fit static descriptor and external CPU limits.
  [[nodiscard]] bool feasible(CompileResources value) const {
    const auto ceiling = descriptor_ceiling(value);
    return (!value.cpu_workers || value.cpu_workers < cpu_capacity) &&
           value.continuation_descriptors <= ceiling &&
           value.descriptors <= ceiling - value.continuation_descriptors;
  }

  /// Reject infeasible work and external CPU grants on a scheduled CPU job.
  void require(CompileResources value, bool cpu_job = false) const {
    if (cpu_job && value.cpu_workers)
      throw InsufficientCompileResources("benchmark CPU job cannot own an external CPU grant");
    if (value.cpu_workers && value.cpu_workers >= cpu_capacity)
      throw std::invalid_argument("external benchmark work must retain a CPU for consumers");
    if (!feasible(value))
      throw InsufficientCompileResources("benchmark operation exceeds resource admission");
  }

  /// Test transient capacity with parent lineage, pending retry costs and exceptional exclusions.
  [[nodiscard]] bool fits_bytes(CompileResources value, const Credits* parent = nullptr,
                                std::uint64_t retiring_bytes = 0,
                                CompileRetryCustody retry = {}) const {
    if (value.retained_handles || !value.bytes)
      return true;
    const auto requested = reservation_bytes(value);
    const auto remaining = bytes - std::min(bytes, retiring_bytes);
    if (requested <= target && retry.bytes_ <= target - requested &&
        remaining <= target - requested - retry.bytes_)
      return true;
    // A legal oversized consumer may finish its own retained input. The complete
    // lineage is charged, and unrelated transient users must first retire.
    std::uint64_t lineage = 0;
    for (auto* credit = parent; credit; credit = credit->parent.get())
      if (!credit->resources.retained_handles)
        lineage += credit->charged_bytes();
    // Returned local input belongs to the failed draw's prospective lineage.
    // Subtract common ancestry instead of adding potentially oversized totals.
    return remaining <= lineage && retry.bytes_ - retry.lineage_bytes_ == lineage - remaining;
  }

  /// Charge supplied storage at its arena reservation extent where required.
  [[nodiscard]] std::uint64_t reservation_bytes(CompileResources value) const {
    return value.supplied_workspace && value.bytes && arenas
               ? arenas->reservation_bytes(value.bytes, value.completion_workspace,
                                           value.workspace_class, value.workspace_window)
               : value.bytes;
  }

  /// Determine usable descriptor headroom including any unclaimed parent promise.
  [[nodiscard]] std::size_t descriptor_room(CompileResources value,
                                            const Credits* parent = nullptr) const {
    const auto ceiling = descriptor_ceiling(value);
    const auto used = descriptors + committed;  // Always bounded by physical capacity.
    const auto free = used < ceiling ? ceiling - used : 0;
    // A consumer may already occupy producer headroom. Its physical charge must
    // not prevent a producer from using capacity that it committed earlier.
    return std::min(ceiling, free + (parent ? parent->available : 0));
  }

  /// Evaluate current constraints and report the required loan or a specific denial without
  /// charging. Only ready pixel work with admitted input and output or a label projection owning
  /// geometry may borrow. Prospective retirement adjusts charged workspace only.
  [[nodiscard]] Eligibility eligibility(CompileResources value, const Credits* parent = nullptr,
                                        bool finite_consumer = false,
                                        std::uint64_t retiring_bytes = 0,
                                        std::uint64_t retiring_arena_bytes = 0) const {
    if (tracing)
      ++eligibility_probes;
    if (!feasible(value))
      return {.denial = CompileResourceDenial::Infeasible};
    if (draining_bytes && value.bytes && !value.retained_handles &&
        !(value.supplied_workspace && value.bytes == draining_bytes && parent == draining_parent) &&
        !(parent && finite_consumer))
      return {.denial = CompileResourceDenial::ExceptionalDrain};
    if (arenas && arenas->exceptional_active() && value.bytes && !exceptional_custody(parent)) {
      // An admitted reader may redeem its promised descriptor while another
      // lane owns the exceptional arena. File controls consume no arena bytes.
      const bool promised = value.retained_handles && !value.supplied_workspace && parent &&
                            value.descriptors &&
                            value.descriptors + value.continuation_descriptors <= parent->available;
      if (!promised)
        return {.denial = CompileResourceDenial::ExceptionalLineage};
    }
    if (value.supplied_workspace && value.bytes && arenas) {
      if (!arenas->fits(value.bytes, value.completion_workspace, value.workspace_class,
                        value.workspace_window)) {
        // Shape fit ignores fragmentation and busy slices. Only shapes exceeding
        // all compatible regions have an exclusive exceptional route.
        const auto occupied = arenas->snapshot().leased;
        if (arenas->exceptional_active() || occupied > retiring_arena_bytes)
          return {.denial = CompileResourceDenial::ArenaBusy};
        if (!arenas->normal_fit(value.bytes, value.completion_workspace, value.workspace_class,
                                value.workspace_window)) {
          std::uint64_t lineage = 0;
          for (auto* credit = parent; credit; credit = credit->parent.get())
            if (!credit->resources.retained_handles)
              lineage += credit->charged_bytes();
          if (bytes - std::min(bytes, retiring_bytes) != lineage)
            return {.denial = CompileResourceDenial::RetainedLineage};
        }
      }
    }
    if (value.cpu_workers &&
        (value.cpu_workers > cpu_capacity - std::min(cpu_capacity, protected_cpus) ||
         external_cpus + active > cpu_capacity - value.cpu_workers))
      return {.denial = CompileResourceDenial::Cpu};
    if (value.descriptors + value.continuation_descriptors > descriptor_room(value, parent))
      return {.denial = CompileResourceDenial::Descriptors};
    if (fits_bytes(value, parent, retiring_bytes))
      return {.fits = true};
    const auto requested = reservation_bytes(value);
    if (!finite_consumer || value.producer || value.cpu_workers || value.retained_handles ||
        !requested || requested > target)
      return {.denial = CompileResourceDenial::Bytes};
    const auto remaining = bytes - std::min(bytes, retiring_bytes);
    if (offered_bytes > remaining)
      return {.denial = CompileResourceDenial::LoanCapacity};
    std::uint64_t loaned = 0;
    for (const auto& offer : workspace_offers)
      loaned += offer->lent;
    const auto uncovered = remaining - loaned;
    const auto room = target - requested;
    const auto needed = uncovered > room ? uncovered - room : 0;
    if (needed > offered_bytes - loaned)
      return {.denial = CompileResourceDenial::LoanCapacity};
    return {.fits = true, .loan_bytes = needed};
  }

  /// Estimate how many descriptors retirement would free for a waiting lineage.
  [[nodiscard]] static std::size_t descriptor_return(
      const Credits* credit, const Credits* parent,
      std::span<const CompileAllowance> returning = {}) {
    if (!credit)
      return 0;
    const auto count = credit->resources.descriptors + credit->available;
    auto borrowed = std::min(count, credit->borrowed);
    auto* ancestor = credit->parent.get();
    while (ancestor && borrowed) {
      const bool retiring = std::ranges::any_of(returning, [&](const CompileAllowance& value) {
        return value.credits_.get() == ancestor;
      });
      if (!retiring && !ancestor->descriptors_retired && !ancestor->continuations_released)
        return count - (ancestor == parent ? 0 : borrowed);
      borrowed = std::min(borrowed, ancestor->borrowed);
      ancestor = ancestor->parent.get();
    }
    return count;
  }

  /// Check whether retiring the proposed storage or descriptors helps this pending request. Count
  /// only bytes the physical owner can explicitly retire outside active CPU and lending scopes.
  [[nodiscard]] bool reclamation_useful(CompileResources demand, const Credits* parent,
                                        const Credits* workspace, const Credits* descriptor,
                                        CompileRetryCustody retry = {}) const {
    const bool bytes_return = workspace && !workspace->resources.retained_handles &&
                              workspace->resources.bytes && !workspace->arena &&
                              !workspace->cpu_users && !workspace->workspace_offer;
    const auto descriptors_return =
        descriptor_return(workspace, parent) +
        (descriptor == workspace ? 0 : descriptor_return(descriptor, parent));
    if (!bytes_return && !descriptors_return)
      return false;
    // An exclusive workspace must drain unrelated transient custody even when
    // today's first denial is fragmentation or descriptor capacity.
    if (draining_bytes || oversized(demand))
      return true;
    const bool unknown = !demand.bytes && !demand.descriptors && !demand.continuation_descriptors &&
                         !demand.cpu_workers && !demand.opaque_bytes;
    if (unknown)
      return true;
    const auto needed = demand.descriptors + demand.continuation_descriptors;
    if (descriptors_return && needed - std::min(needed, retry.promised_) + retry.descriptors_ >
                                  descriptor_room(demand, parent))
      return true;
    // Inspect the independent byte constraint even when arena eligibility failed
    // first. A matching contribution is useful when several owners must retire.
    return bytes_return && !fits_bytes(demand, parent, 0, retry);
  }

  /// Restore promises to the first live ancestor or release their outstanding commitment.
  void return_promise(Credits* parent, std::size_t count) noexcept {
    while (parent && count) {
      if (!parent->descriptors_retired && !parent->continuations_released) {
        parent->available += count;
        return;
      }
      const auto upstream = std::min(count, parent->borrowed);
      parent->borrowed -= upstream;
      committed -= count - upstream;
      count = upstream;
      parent = parent->parent.get();
    }
  }

  /// Return live descriptor charges and reconcile any dependent claims.
  void return_descriptors(Credits& credit, std::size_t closed, std::size_t unused) noexcept {
    descriptors -= closed;
    committed -= unused;
    const auto returned = std::min(closed + unused, credit.borrowed);
    credit.borrowed -= returned;
    committed += returned;
    return_promise(credit.parent.get(), returned);
    notify(Change::Resources);
  }

  /// Check that a transferred grant covers the task's quantities and storage conventions.
  static bool covers(const Credits& credit, CompileResources demand) {
    const auto held = credit.resources;
    return (!demand.supplied_workspace || held.supplied_workspace) &&
           (!demand.bytes || demand.workspace_window == held.workspace_window) &&
           demand.opaque_bytes <= held.opaque_bytes && demand.bytes <= held.bytes &&
           demand.descriptors <= held.descriptors && demand.cpu_workers <= held.cpu_workers &&
           (!demand.bytes || demand.retained_handles == held.retained_handles) &&
           (!demand.producer || held.producer) &&
           demand.continuation_descriptors <= credit.available;
  }

  /// Revalidate eligibility and commit the resource charges and producer loans for a grant.
  void charge(Credits& credit, bool finite_consumer = false,
              std::source_location location = std::source_location::current()) {
    /// Guard additions to admission counters against overflow.
    using mmltk::common::math::checked_add;
    const auto value = credit.resources;
    const auto admitted = eligibility(value, credit.parent.get(), finite_consumer);
    if (!admitted.fits)
      throw InsufficientCompileResources("compile operation no longer fits resource admission");
    const auto claim = checked_add(value.descriptors, value.continuation_descriptors,
                                   "benchmark continuation admission overflow");
    const auto borrowed = credit.parent ? std::min(claim, credit.parent->available) : 0;
    auto& storage = value.retained_handles ? handle_bytes : bytes;
    const auto reserved = reservation_bytes(value);
    const auto next_bytes = checked_add(storage, reserved, "benchmark byte admission overflow");
    const auto next_descriptors =
        checked_add(descriptors, value.descriptors, "benchmark descriptor admission overflow");
    const auto next_commitment = checked_add(committed - borrowed, value.continuation_descriptors,
                                             "benchmark continuation admission overflow");
    const auto next_cpus =
        checked_add(external_cpus, value.cpu_workers, "benchmark CPU admission overflow");
    const auto next_opaque =
        checked_add(opaque_bytes, value.opaque_bytes, "compile opaque library charge overflow");
    if (admitted.loan_bytes)
      credit.workspace_loans.attach(workspace_offers, admitted.loan_bytes);
    if (reserved != value.bytes) {
      credit.arena_padding = std::make_shared<Credits::ArenaPadding>();
      credit.arena_padding->owner = credit.owner;
      credit.arena_padding->retained_handles = value.retained_handles;
    }
    if (value.supplied_workspace && value.bytes && arenas)
      credit.arena = arenas->acquire(
          value.bytes,
          !arenas->normal_fit(value.bytes, value.completion_workspace, value.workspace_class,
                              value.workspace_window),
          value.completion_workspace, value.workspace_class, value.workspace_window);
    if (credit.arena_padding)
      credit.arena_padding->bytes = reserved - value.bytes;
    storage = next_bytes;
    descriptors = next_descriptors;
    committed = next_commitment;
    external_cpus = next_cpus;
    opaque_bytes = next_opaque;
    credit.borrowed = borrowed;
    if (credit.parent)
      credit.parent->available -= borrowed;
    credit.charged = true;
    notify((value.bytes || value.descriptors || value.continuation_descriptors ? Change::Resources
                                                                               : Change::None) |
           (value.cpu_workers ? Change::Cpu : Change::None));
    if (observe_credits)
      try {
        observed_credits.push_back(&credit);
        credit.location = location;
      } catch (...) { /* Diagnostic tracking cannot change admission. */
      }
  }

  /// Return workspace and CPU charges when settled, preserving any active descriptor ancestry.
  /// Destroy detached ancestry after releasing the mutex.
  [[nodiscard]] std::shared_ptr<Credits> retire_workspace(Credits& credit) noexcept {
    if (!credit.workspace_retirement_pending || credit.cpu_users || credit.workspace_offer ||
        credit.arena)
      return {};
    credit.workspace_retirement_pending = false;
    auto& value = credit.resources;
    const bool resources_changed =
        value.bytes || !credit.workspace_loans.empty() || (!credit.borrowed && credit.parent);
    const auto returned_cpus = std::exchange(value.cpu_workers, 0);
    external_cpus -= returned_cpus;
    if (!credit.cpu_lanes.empty() && release_cpus)
      release_cpus(credit.cpu_lanes);
    credit.cpu_lanes.clear();
    (value.retained_handles ? handle_bytes : bytes) -= std::exchange(value.bytes, 0);
    credit.workspace_loans.retire();
    notify((resources_changed ? Change::Resources : Change::None) |
           (returned_cpus ? Change::Cpu : Change::None));
    // Live descriptor draws still need their producing promise chain. Storage
    // descendants retain their own charges and loans regardless of this parent.
    return credit.borrowed ? std::shared_ptr<Credits>{} : std::move(credit.parent);
  }

  /// Return the remaining charges and wake affected waiters at final release.
  void release(Credits& credit) noexcept {
    {
      const std::lock_guard lock(mutex);
      const auto value = credit.resources;
      if (observe_credits)
        std::erase(observed_credits, &credit);
      credit.workspace_loans.retire();
      (value.retained_handles ? handle_bytes : bytes) -= value.bytes;
      descriptors -= value.descriptors;
      external_cpus -= value.cpu_workers;
      opaque_bytes -= value.opaque_bytes;
      if (!credit.cpu_lanes.empty() && release_cpus)
        release_cpus(credit.cpu_lanes);
      // Children hold this credit, so its own children have all returned before
      // destruction. Return the borrowed promise atomically with physical release.
      committed = committed - credit.available + credit.borrowed;
      return_promise(credit.parent.get(), credit.borrowed);
      notify((value.bytes || value.descriptors || credit.available || credit.borrowed
                  ? Change::Resources
                  : Change::None) |
             (value.cpu_workers ? Change::Cpu : Change::None));
    }
    changed.notify_all();
  }

  /// Update the waiter population and the subset applying resource pressure.
  void change_waiters(bool add, bool resource) {
    const auto previous = pressure();
    if (add)
      ++waiters;
    else
      --waiters;
    if (resource)
      change_pressure(resource_waiters, !add, add);
    changed.notify_all();
    if (previous == pressure() && publish_change)
      publish_change(Change::Cpu);
  }

  /// Register a blocking wait for exactly its active lifetime.
  struct Waiter {
    /// Borrow the ledger whose waiter counts this guard updates.
    CompileAdmission& owner;
    /// Indicate whether this wait contributes to resource pressure.
    bool resource;

    /// Enter the appropriate waiter counts while the admission lock is held.
    explicit Waiter(CompileAdmission& value, bool needs_resources = false)
        : owner(value), resource(needs_resources) {
      owner.change_waiters(true, resource);
    }

    /// Balance the waiter counts on every exit.
    ~Waiter() { owner.change_waiters(false, resource); }

    /// Prevent another guard from inheriting the same registration.
    Waiter(const Waiter&) = delete;
    /// Forbid assignment that could lose a pending waiter registration.
    Waiter& operator=(const Waiter&) = delete;
  };

  /// Lend unused stable input capacity and wait for all physical descendants on withdrawal.
  class OfferScope final {
    /// Retain the originating grant while callbacks can borrow its surplus.
    std::shared_ptr<Credits> producer_;
    /// Share the offer with each quantified borrower until physical retirement.
    std::shared_ptr<CompileWorkspaceOffer> offer_ = std::make_shared<CompileWorkspaceOffer>();

  public:
    /// Validate the live prefix and publish the remaining capacity without allowing reentry. Hold
    /// the producing admission mutex through construction. The scope assumes withdrawal
    /// responsibility after successful publication.
    OfferScope(std::shared_ptr<Credits> producer, std::uint64_t live_bytes)
        : producer_(std::move(producer)) {
      auto& owner = *producer_->owner;
      const auto& resources = producer_->resources;
      if (producer_->arena || resources.retained_handles || live_bytes > resources.bytes ||
          !producer_->workspace_loans.empty() || producer_->workspace_retirement_pending)
        throw std::invalid_argument("benchmark workspace offer exceeds stable input custody");
      if (producer_->workspace_offer)
        throw std::invalid_argument("benchmark input already offers unused workspace");
      offer_->bytes = resources.bytes - live_bytes;
      const auto total = mmltk::common::math::checked_add(owner.offered_bytes, offer_->bytes,
                                                          "benchmark workspace offer overflow");
      if (offer_->bytes)
        owner.workspace_offers.push_back(offer_);
      producer_->workspace_offer = offer_;
      owner.offered_bytes = total;
      owner.notify(Change::Resources);
    }

    /// Disable new draws before waiting for borrowers and finish any deferred workspace retirement.
    ~OfferScope() noexcept {
      auto& owner = *producer_->owner;
      std::shared_ptr<Credits> retired_parent;
      std::unique_lock lock(owner.mutex);
      if (offer_->bytes)
        std::erase(owner.workspace_offers, offer_);
      owner.offered_bytes -= offer_->bytes;
      owner.notify(Change::Resources);
      if (offer_->borrowers) {
        // Withdrawal prevents new borrowers first. Actual idle/active storage must
        // retire even on callback failure/cancellation; this wait needs no polling
        // and never replaces the callback's original exception.
        Waiter reclaim(owner, true);
        ++owner.withdrawals;
        owner.changed.wait(lock, [&] { return offer_->borrowers == 0; });
        --owner.withdrawals;
      }
      producer_->workspace_offer.reset();
      retired_parent = owner.retire_workspace(*producer_);
      owner.notify(Change::Resources);
    }

    /// Keep withdrawal responsibility with the original scope.
    OfferScope(const OfferScope&) = delete;
    /// Prevent reassignment of an outstanding workspace offer.
    OfferScope& operator=(const OfferScope&) = delete;
  };
};
}  // namespace mmltk::backend::data::detail
