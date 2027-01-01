#include "detail/compile_workspace.h"
#include "image_decoder.h"
#include "detail/compile_pixel_workspace.h"
#include "detail/compiled_label_workspace.h"
#include <stb_image.h>
#include "pch_std.h"
#include "detail/compile_resources.h"
#include "common/system/numa_memory.h"
#include "common/math/checked_arithmetic.h"

namespace mmltk::backend::data::detail {
namespace {
/// Check additions when partitioning the workspace byte budget.
using common::math::checked_add;
/// Reject overflow in repeated region and lane size calculations.
using common::math::checked_multiply;
/// Own physically placed memory on the selected NUMA node.
using common::system::NumaMemory;
/// Round the requested storage size to a whole number of pages.
using common::system::page_rounded_bytes;
}  // namespace

CompileWorkspacePlan compile_workspace_plan(std::size_t workers, std::uint32_t resolution,
                                            bool perceptual, std::size_t reader_window,
                                            std::uint64_t explicit_budget,
                                            std::size_t encoded_window,
                                            imaging::resample::RgbResizeMethod method) {
  if (explicit_budget)
    return CompileWorkspacePlan::prepare(workers, {}, 0, explicit_budget);
  constexpr std::array enabled{CompileWorkClass::Acquisition, CompileWorkClass::Extraction,
                               CompileWorkClass::Annotations, CompileWorkClass::Pixels,
                               CompileWorkClass::Gather,      CompileWorkClass::Output};
  return compile_workspace_plan(workers,
                                {std::max(1U, resolution), std::max(1U, resolution),
                                 imaging::resample::ImageResizeMode::Stretch, perceptual, method},
                                enabled, {reader_window, 0}, encoded_window, 0, reader_window);
}

CompileWorkspacePlan compile_workspace_plan(std::size_t workers, CompilePixelPolicy policy,
                                            std::span<const CompileWorkClass> enabled,
                                            CompileWorkspaceProfile annotations,
                                            std::size_t encoded_window,
                                            std::size_t pixel_input_bytes,
                                            std::size_t source_window) {
  // These normal shapes choose reusable capacity, never legal-input admission.
  constexpr std::uint32_t normal_extent = 2048;
  const ImageHeader normal{normal_extent,
                           normal_extent,
                           0,
                           false,
                           ImageEncoding::Png,
                           stbi_workspace_png_profile(normal_extent, normal_extent,
                                                      std::max(encoded_window, pixel_input_bytes))};
  const auto pixels =
      checked_add(compile_pixel_workspace_plan(normal, policy).bytes(),
                  std::max(encoded_window, pixel_input_bytes), "pixel input workspace overflow");
  const auto labels = CompiledLabelWorkspace::required_bytes(normal_extent);
  const std::array<CompileWorkspaceProfile, static_cast<std::size_t>(CompileWorkClass::Count)>
      available{{{64U << 10, 64U << 10},
                 {std::max(encoded_window, annotations.normal_bytes), 64U << 10},
                 {std::max(labels, annotations.normal_bytes),
                  std::max(labels, annotations.completion_bytes)},
                 {pixels, 64U << 10},
                 {labels, 64U << 10},
                 {labels, labels}}};
  std::array<CompileWorkspaceProfile, static_cast<std::size_t>(CompileWorkClass::Count)> profiles{};
  for (const auto kind : enabled) {
    const auto index = static_cast<std::size_t>(kind);
    if (index >= profiles.size())
      throw std::invalid_argument("invalid enabled compile workspace class");
    profiles[index] = available[index];
  }
  return CompileWorkspacePlan::prepare(workers, profiles, std::max(encoded_window, source_window));
}

CompileWorkspacePlan CompileWorkspacePlan::prepare(
    std::size_t workers, std::span<const CompileWorkspaceProfile> profiles, std::size_t shared,
    std::uint64_t explicit_budget) {
  if (!workers || profiles.size() > static_cast<std::size_t>(CompileWorkClass::Count))
    throw std::invalid_argument(
        "compile workspace plan requires CPUs and canonical class profiles");
  CompileWorkspacePlan result;
  result.shared_bytes = page_rounded_bytes(shared);
  auto reserved = result.shared_bytes;
  for (const auto& profile : profiles) {
    const auto completion = page_rounded_bytes(profile.completion_bytes);
    result.completion.push_back(completion);
    reserved = checked_add(reserved, completion, "compile completion workspace overflow");
  }
  result.protected_bytes = reserved;
  if (reserved > ceiling)
    throw InsufficientCompileResources(
        "compile service and completion windows exceed normal pinned ceiling");
  for (const auto& profile : profiles) {
    const auto bytes = page_rounded_bytes(profile.normal_bytes);
    if (bytes <= ceiling - reserved)
      result.context_bytes = std::max(result.context_bytes, bytes);
  }
  const auto requested = checked_add<std::uint64_t>(
      reserved,
      checked_multiply<std::uint64_t>(workers, result.context_bytes,
                                      "compile context workspace overflow"),
      "compile workspace overflow");
  result.budget = explicit_budget
                      ? page_rounded_bytes(explicit_budget)
                      : std::min(ceiling, std::max<std::uint64_t>(256ULL << 20, requested));
  if (result.budget < reserved || result.budget > ceiling)
    throw InsufficientCompileResources("compile pinned budget does not cover protected windows");
  auto available = result.budget - reserved;
  const auto quantum = common::system::host_page_size();
  if (!result.context_bytes)
    result.context_bytes =
        std::max<std::uint64_t>(quantum, available / workers / quantum * quantum);
  // Prepare a fitting context for each enabled class first. Any lane may borrow
  // these stable slices; CPU class floors never imply imaginary storage.
  if (workers >= static_cast<std::size_t>(std::ranges::count_if(profiles, [](const auto& profile) {
        return profile.normal_bytes || profile.completion_bytes;
      }))) {
    std::vector<std::size_t> capacities;
    for (const auto& profile : profiles)
      if (profile.normal_bytes)
        capacities.push_back(page_rounded_bytes(profile.normal_bytes));
    std::ranges::sort(capacities, std::greater<>{});
    for (auto extent : capacities) {
      if (extent > available || result.context_capacities.size() == workers)
        continue;
      result.context_capacities.push_back(extent);
      available -= extent;
    }
  }
  while (result.context_capacities.size() < workers && result.context_bytes <= available) {
    result.context_capacities.push_back(result.context_bytes);
    available -= result.context_bytes;
  }
  if (result.context_capacities.empty() && available >= quantum)
    result.context_capacities.push_back(available / quantum * quantum);
  result.contexts = result.context_capacities.size();
  result.context_bytes = 0;
  for (auto extent : result.context_capacities)
    result.context_bytes = std::max(result.context_bytes, extent);
  return result;
}

namespace {
/// Track an aligned extent in both physical order and free-size order without consuming admitted
/// payload bytes. Free links occupy unused extent tails and allocated links live in lease control,
/// avoiding allocation during splits and merges.
struct ArenaBlock {
  /// Locate the first byte of this physical extent.
  std::byte* data = nullptr;
  /// Measure the extent including alignment in bytes.
  std::size_t size = 0;
  /// Locate the preceding block for backward coalescing.
  ArenaBlock* previous = nullptr;
  /// Locate the following block for splitting and forward coalescing.
  ArenaBlock* next = nullptr;
  /// Link to the preceding free block in the same size bin.
  ArenaBlock* free_previous = nullptr;
  /// Link to the next candidate in the free-size list.
  ArenaBlock* free_next = nullptr;
  /// Indicate whether the block can be selected or merged with a neighbor.
  bool free = false;
};

static_assert(sizeof(ArenaBlock) <= CompileArenaBank::alignment);
static_assert(CompileArenaBank::alignment % alignof(ArenaBlock) == 0);
}  // namespace

/// Keep a single physical allocation alive across all slices of a lease.
struct CompileArenaLease::State {
  /// Hold the ordinary region's allocated block descriptor outside its payload.
  ArenaBlock block;
  /// Expose the usable byte range once backing storage is available.
  std::span<std::byte> memory;
  /// Record the caller's byte request before alignment.
  std::size_t requested = 0;
  /// Identify the owning region for returning an ordinary block.
  std::size_t region = 0;
  /// Select NUMA placement for an exceptional allocation.
  int node = -1;
  /// Distinguish exclusive oversized storage from a normal region lease.
  bool oversized = false;
  /// Return capacity only after a successful acquisition.
  bool acquired = false;
  /// Own the separately materialized oversized backing.
  std::unique_ptr<NumaMemory> exceptional;
  /// Keep the allocation bank alive until the final lease releases its charge.
  std::shared_ptr<CompileArenaBank::State> bank;
  /// Serialize first use of lazily materialized storage.
  mutable std::mutex mutex;
  /// Retire acquired storage and return its capacity to the bank.
  ~State();
};

/// Coordinate reusable NUMA regions and the sole exceptional allocation.
struct CompileArenaBank::State {
  /// Partition a physical allocation into independently managed workspace windows.
  struct Region {
    /// Borrow this region's full aligned range from the bank.
    std::span<std::byte> bytes;
    /// Reserve access for the specified completion class when applicable.
    CompileWorkClass completion = CompileWorkClass::Count;
    /// Distinguish ordinary task storage from protected source windows.
    CompileWorkspaceWindow window = CompileWorkspaceWindow::Task;
    /// Group free extents by the magnitude of their aligned sizes.
    std::array<ArenaBlock*, std::numeric_limits<std::size_t>::digits> bins{};
    /// Skip empty size classes using one occupancy bit per bin.
    std::uint64_t nonempty = 0;
    /// Maintain the aggregate free capacity in bytes across all fragments.
    std::size_t free_bytes = 0;
    /// Track the furthest previously allocated position for reuse observations.
    std::size_t observed_end = 0;

    /// Recognize unrestricted task space without a completion reservation.
    [[nodiscard]] bool ordinary() const noexcept {
      return window == CompileWorkspaceWindow::Task && completion == CompileWorkClass::Count;
    }

    /// Check whether the request may use this ordinary, source or class-specific completion window.
    [[nodiscard]] bool eligible(bool completing, CompileWorkClass kind,
                                CompileWorkspaceWindow requested) const noexcept {
      return ordinary() || (window != CompileWorkspaceWindow::Task && window == requested) ||
             (completing && kind != CompileWorkClass::Count && completion == kind);
    }

    /// Map a positive aligned byte extent to its logarithmic size class.
    [[nodiscard]] static std::size_t bin(std::size_t size) noexcept {
      return std::bit_width(size / alignment) - 1;
    }

    /// Remove a free extent and clear the occupancy bit when the bin empties.
    void unlink(ArenaBlock& block) noexcept {
      const auto index = bin(block.size);
      if (block.free_previous)
        block.free_previous->free_next = block.free_next;
      else
        bins[index] = block.free_next;
      if (block.free_next)
        block.free_next->free_previous = block.free_previous;
      if (!bins[index])
        nonempty &= ~(std::uint64_t{1} << index);
    }

    /// Place a free block descriptor in unused storage and link both neighboring indexes.
    ArenaBlock* insert(std::byte* data, std::size_t size, ArenaBlock* previous,
                       ArenaBlock* next) noexcept {
      const auto index = bin(size);
      auto* block =
          std::construct_at(reinterpret_cast<ArenaBlock*>(data + size - alignment),
                            ArenaBlock{data, size, previous, next, nullptr, bins[index], true});
      if (previous)
        previous->next = block;
      if (next)
        next->previous = block;
      if (bins[index])
        bins[index]->free_previous = block;
      bins[index] = block;
      nonempty |= std::uint64_t{1} << index;
      return block;
    }

    /// Find a fitting block in the requested size bin or the next occupied larger bin.
    [[nodiscard]] ArenaBlock* find(std::size_t size) const noexcept {
      if (size > free_bytes)
        return nullptr;
      const auto index = bin(size);
      // Only the size's own bin can contain undersized fragments. Every block in
      // the next occupied bin fits; bounded bin selection skips all smaller ones.
      ArenaBlock* best = nullptr;
      for (auto* block = bins[index]; block; block = block->free_next)
        if (block->size >= size && (!best || block->size < best->size)) {
          best = block;
          if (block->size == size)
            return best;
        }
      if (best)
        return best;
      const auto larger = nonempty & (~std::uint64_t{1} << index);
      return larger ? bins[std::countr_zero(larger)] : nullptr;
    }

    /// Measure the largest contiguous free extent or return zero for a full region.
    [[nodiscard]] std::size_t largest() const noexcept {
      if (!nonempty)
        return 0;
      std::size_t result = 0;
      for (auto* block = bins[std::bit_width(nonempty) - 1]; block; block = block->free_next)
        result = std::max(result, block->size);
      return result;
    }

    /// Transfer a free extent to a lease and reindex any unused tail.
    void acquire(ArenaBlock& free, ArenaBlock& owned, std::size_t size) noexcept {
      unlink(free);
      owned = free;
      owned.free = false;
      owned.free_previous = owned.free_next = nullptr;
      if (owned.previous)
        owned.previous->next = &owned;
      if (owned.next)
        owned.next->previous = &owned;
      const auto remaining = owned.size - size;
      owned.size = size;
      if (remaining)
        owned.next = insert(owned.data + size, remaining, &owned, owned.next);
      free_bytes -= size;
    }

    /// Return a leased block and merge adjacent free extents within this region.
    void release(ArenaBlock& owned) noexcept {
      auto* data = owned.data;
      auto size = owned.size;
      auto* previous = owned.previous;
      auto* next = owned.next;
      free_bytes += size;
      if (previous && previous->free) {
        unlink(*previous);
        data = previous->data;
        size += previous->size;
        previous = previous->previous;
      }
      if (next && next->free) {
        unlink(*next);
        size += next->size;
        next = next->next;
      }
      insert(data, size, previous, next);
    }
  };

  /// Retain the capacity and placement policy used to build this bank.
  CompileWorkspacePlan plan;
  /// Own the physical NUMA allocations backing all normal regions.
  std::vector<NumaMemory> memory;
  /// Keep independently coalesced windows over the physical storage.
  std::vector<Region> regions;
  /// Notify the admission owner after a physical capacity change.
  std::function<void()> released;
  /// Serialize block selection, accounting and capacity snapshots.
  mutable std::mutex mutex;
  /// Track useful bytes currently leased from ordinary backing.
  std::uint64_t leased = 0;
  /// Reserve the aligned size of the active exceptional request.
  std::uint64_t exceptional = 0;
  /// Measure the oversized storage physically materialized so far.
  std::uint64_t exceptional_locked = 0;
  /// Record the highest observed normal budget plus exceptional backing in bytes.
  std::uint64_t peak = 0;
  /// Count observed normal leases starting in previously used storage.
  std::uint64_t reused = 0;
  /// Count physically materialized exceptional allocations returned to the system.
  std::uint64_t retired = 0;
  /// Identify the node selected for an oversized workspace.
  int exceptional_node = -1;
  /// Enable accounting for allocation, occupancy and reuse diagnostics.
  bool observing = false;
  /// Retain the original exceptional payload size before rounding for observations.
  std::uint64_t exceptional_requested = 0;
  /// Count active allocations while detailed observation is enabled.
  std::uint64_t observed_live = 0;
  /// Track the sum of occupied physical extents in bytes.
  std::uint64_t observed_occupied = 0;
  /// Accumulate successful observed acquisitions including reuse.
  std::uint64_t lease_acquisitions = 0;
  /// Remember the maximum simultaneous allocation count.
  std::uint64_t allocation_high_water = 0;
  /// Remember the largest observed aggregate occupancy in bytes.
  std::uint64_t occupied_high_water = 0;

  /// Record a new live extent and update both peak measurements when enabled.
  void observe_acquire(std::uint64_t bytes) noexcept {
    if (!observing)
      return;
    ++lease_acquisitions;
    observed_occupied += bytes;
    allocation_high_water = std::max(allocation_high_water, ++observed_live);
    occupied_high_water = std::max(occupied_high_water, observed_occupied);
  }

  /// Subtract an observed nonempty lease from live occupancy.
  void observe_release(std::uint64_t bytes) noexcept {
    if (!observing || !bytes)
      return;
    --observed_live;
    observed_occupied -= bytes;
  }

  /// Pair a fitting free block with its owning window.
  struct Selection {
    /// Index the region that supplied the candidate.
    std::size_t region = 0;
    /// Borrow the selected free node only while the bank lock is held.
    ArenaBlock* block = nullptr;
  };

  /// With the bank mutex held, prefer a fitting ordinary block over eligible protected windows.
  /// Protected windows remain distinct even within a shared allocation.
  [[nodiscard]] Selection select(std::size_t bytes, bool completion, CompileWorkClass kind,
                                 CompileWorkspaceWindow window) const {
    Selection selected;
    bool selected_ordinary = false;
    for (std::size_t i = 0; i < regions.size(); ++i) {
      const auto& value = regions[i];
      if (!value.eligible(completion, kind, window))
        continue;
      const bool ordinary = value.ordinary();
      if (selected.block && selected_ordinary && !ordinary)
        continue;
      auto* block = value.find(bytes);
      if (block && (!selected.block || (ordinary && !selected_ordinary) ||
                    (ordinary == selected_ordinary && block->size < selected.block->size))) {
        selected = {i, block};
        selected_ordinary = ordinary;
      }
    }
    return selected;
  }

  /// Return the physical charge under lock and notify the admission owner afterward.
  void release(CompileArenaLease::State& lease) {
    {
      const std::lock_guard lock(mutex);
      if (lease.oversized) {
        observe_release(exceptional);
        exceptional = 0;
        if (observing)
          exceptional_requested = 0;
        if (observing && exceptional_locked)
          ++retired;
        exceptional_locked = 0;
      } else {
        observe_release(lease.block.size);
        regions[lease.region].release(lease.block);
        leased -= lease.requested;
      }
    }
    if (released)
      released();
  }

  /// Record the actual locked exceptional extent and notify after releasing the bank lock.
  void materialized(std::size_t extent) {
    {
      const std::lock_guard lock(mutex);
      exceptional_locked = extent;
      if (observing)
        peak = std::max(peak, plan.budget + extent);
    }
    if (released)
      released();
  }
};

CompileArenaLease::State::~State() {
  exceptional.reset();  // Physical retirement precedes eligibility publication.
  if (acquired)
    bank->release(*this);
}

CompileArenaBank::CompileArenaBank(const CompileWorkspacePlan& plan, std::span<const int> nodes,
                                   std::function<void()> released, bool observe)
    : state_(std::make_shared<State>()) {
  if (nodes.empty())
    throw std::invalid_argument("compile arena has no resolved NUMA placement");
  const auto page = common::system::host_page_size();
  auto protected_bytes = plan.shared_bytes;
  for (auto bytes : plan.completion) {
    if (bytes % page)
      throw std::invalid_argument("compile completion window is not page aligned");
    protected_bytes = checked_add(protected_bytes, bytes, "compile protected workspace overflow");
  }
  auto committed = protected_bytes;
  std::size_t largest = 0;
  for (auto bytes : plan.context_capacities) {
    if (!bytes || bytes % page)
      throw std::invalid_argument("compile context is not page aligned");
    committed = checked_add(committed, bytes, "compile arena extent overflow");
    largest = std::max(largest, bytes);
  }
  if (!plan.budget || plan.budget > CompileWorkspacePlan::ceiling || plan.budget % page ||
      plan.shared_bytes % page || protected_bytes != plan.protected_bytes ||
      committed > plan.budget || plan.contexts != plan.context_capacities.size() ||
      plan.contexts > nodes.size() || largest != plan.context_bytes ||
      plan.completion.size() > static_cast<std::size_t>(CompileWorkClass::Count))
    throw std::invalid_argument("compile arena requires a checked fitting workspace plan");
  auto& state = *state_;
  state.plan = plan;
  state.released = std::move(released);
  state.exceptional_node = nodes.front();
  state.observing = observe;

  /// Associate an execution node with its planned physical backing. Pooling ordinary bytes per node
  /// allows a large image to exceed one planning context while respecting the total budget.
  struct NodeCapacity {
    /// Identify the NUMA node receiving this allocation.
    int node;
    /// Budget the aggregate backing assigned to this node in bytes.
    std::size_t bytes;
  };

  std::vector<NodeCapacity> capacities{
    {nodes.front(), static_cast<std::size_t>(plan.budget - committed + protected_bytes)}};
  for (std::size_t i = 0; i < plan.context_capacities.size(); ++i) {
    const auto node = nodes[i];
    const auto capacity = std::ranges::find(capacities, node, &NodeCapacity::node);
    if (capacity == capacities.end())
      capacities.push_back({node, plan.context_capacities[i]});
    else
      capacity->bytes += plan.context_capacities[i];
  }
  state.memory.reserve(capacities.size());
  state.regions.reserve(capacities.size() + plan.completion.size() + 2);
  const auto allocate = [&](std::size_t bytes, int node) {
    state.memory.emplace_back(node, NumaMemory::Lock::Pages);
    try {
      state.memory.back().ensure_bytes(bytes);
    } catch (const std::bad_alloc&) {
      throw std::system_error(
          std::make_error_code(std::errc::not_enough_memory),
          "prepare fixed pinned compile arena on NUMA node " + std::to_string(node));
    }
    return std::span(static_cast<std::byte*>(state.memory.back().data()),
                     state.memory.back().capacity_bytes());
  };
  const auto region = [&](std::span<std::byte> bytes,
                          CompileWorkClass completion = CompileWorkClass::Count,
                          CompileWorkspaceWindow window = CompileWorkspaceWindow::Task) {
    if (bytes.empty())
      return;
    auto& value = state.regions.emplace_back();
    value.bytes = bytes;
    value.completion = completion;
    value.window = window;
    value.free_bytes = bytes.size();
    value.insert(bytes.data(), bytes.size(), nullptr, nullptr);
  };
  std::span<std::byte> tail;
  for (const auto& capacity : capacities) {
    auto memory = capacity.bytes ? allocate(capacity.bytes, capacity.node) : std::span<std::byte>{};
    if (capacity.node == nodes.front()) {
      const auto ordinary = memory.size() - protected_bytes;
      region(memory.first(ordinary));
      tail = memory.subspan(ordinary);
    } else
      region(memory);
  }
  for (std::size_t i = 0; i < plan.completion.size(); ++i)
    if (const auto bytes = plan.completion[i]) {
      region(tail.first(bytes), static_cast<CompileWorkClass>(i));
      tail = tail.subspan(bytes);
    }
  if (plan.shared_bytes)
    region(tail.first(plan.shared_bytes), CompileWorkClass::Count,
           CompileWorkspaceWindow::SharedSource);
}

const CompileWorkspacePlan& CompileArenaBank::plan() const noexcept {
  return state_->plan;
}

bool CompileArenaBank::fits(std::size_t bytes, bool completion, CompileWorkClass kind,
                            CompileWorkspaceWindow window) const {
  const std::lock_guard lock(state_->mutex);
  if (state_->exceptional)
    return false;
  if (!bytes)
    return true;
  if (!normal_fit(bytes, completion, kind, window))
    return false;
  return state_
             ->select(reservation_bytes(bytes, completion, kind, window), completion, kind, window)
             .block != nullptr;
}

bool CompileArenaBank::normal_fit(std::size_t bytes, bool completion, CompileWorkClass kind,
                                  CompileWorkspaceWindow window) const {
  return bytes <= normal_capacity(completion, kind, window);
}

std::size_t CompileArenaBank::normal_capacity(bool completion, CompileWorkClass kind,
                                              CompileWorkspaceWindow window) const noexcept {
  // Shape and protection are immutable after bank construction.
  std::size_t largest = 0;
  for (const auto& region : state_->regions)
    if (region.eligible(completion, kind, window))
      largest = std::max(largest, region.bytes.size());
  return largest;
}

std::size_t CompileArenaBank::reservation_bytes(std::size_t bytes, bool completion,
                                                CompileWorkClass kind,
                                                CompileWorkspaceWindow window) const {
  if (!bytes)
    return 0;
  if (!normal_fit(bytes, completion, kind, window))
    return page_rounded_bytes(bytes);
  return checked_add(bytes, alignment - 1, "compile arena alignment overflow") / alignment *
         alignment;
}

bool CompileArenaBank::exceptional_active() const {
  const std::lock_guard lock(state_->mutex);
  return state_->exceptional != 0;
}

CompileArenaLease CompileArenaBank::acquire(std::size_t bytes, bool exceptional, bool completion,
                                            CompileWorkClass kind, CompileWorkspaceWindow window) {
  if (!bytes)
    return {};
  const auto extent = reservation_bytes(bytes, completion, kind, window);
  auto lease = std::make_shared<CompileArenaLease::State>();
  lease->bank = state_;
  lease->requested = bytes;
  const std::lock_guard lock(state_->mutex);
  if (state_->exceptional)
    throw InsufficientCompileResources("compile exceptional lineage has not physically retired");
  const auto selected = state_->select(extent, completion, kind, window);
  if (selected.block) {
    const auto i = selected.region;
    auto& value = state_->regions[i];
    lease->memory = {selected.block->data, bytes};
    lease->region = i;
    value.acquire(*selected.block, lease->block, extent);
    lease->acquired = true;
    state_->observe_acquire(extent);
    if (state_->observing) {
      const auto offset = static_cast<std::size_t>(lease->block.data - value.bytes.data());
      if (offset < value.observed_end)
        ++state_->reused;
      value.observed_end = std::max(value.observed_end, offset + extent);
    }
    state_->leased += bytes;
    return CompileArenaLease(std::move(lease), 0, bytes);
  }
  if (!exceptional || state_->leased || normal_fit(bytes, completion, kind, window))
    throw InsufficientCompileResources("compile arena has no fitting available extent");
  lease->oversized = true;
  lease->node = state_->exceptional_node;
  state_->exceptional = extent;
  lease->acquired = true;
  state_->observe_acquire(extent);
  if (state_->observing)
    state_->exceptional_requested = bytes;
  return CompileArenaLease(std::move(lease), 0, bytes);
}

CompileArenaBank::Snapshot CompileArenaBank::snapshot() const {
  const std::lock_guard lock(state_->mutex);
  Snapshot result{state_->plan.budget, state_->plan.budget + state_->exceptional_locked,
                  state_->leased,      state_->exceptional_locked,
                  state_->peak,        state_->exceptional,
                  state_->reused,      state_->retired};
  if (state_->observing) {
    auto& value = result.observation;
    value.lease_acquisitions = state_->lease_acquisitions;
    value.allocation_high_water = state_->allocation_high_water;
    value.occupied_high_water = state_->occupied_high_water;
    value.requested_bytes = state_->leased + state_->exceptional_requested;
    value.live_allocations = state_->observed_live;
    value.occupied_bytes = state_->observed_occupied;
    value.alignment_loss = value.occupied_bytes - value.requested_bytes;
    value.backing_regions = state_->memory.size() + (state_->exceptional_locked ? 1 : 0);
    std::uint64_t registered = 0;
    for (const auto& region : state_->regions) {
      const auto bytes = region.bytes.size();
      registered += bytes;
      const auto occupied = bytes - region.free_bytes;
      if (region.window == CompileWorkspaceWindow::SharedSource)
        value.shared_occupied += occupied;
      else if (region.completion != CompileWorkClass::Count)
        value.completion_occupied += occupied;
      else {
        value.ordinary_capacity += bytes;
        value.largest_ordinary_capacity =
            std::max<std::uint64_t>(value.largest_ordinary_capacity, bytes);
        value.ordinary_free_bytes += region.free_bytes;
        value.largest_ordinary_extent =
            std::max<std::uint64_t>(value.largest_ordinary_extent, region.largest());
      }
    }
    value.unregistered_bytes = state_->plan.budget - registered;
  }
  return result;
}

std::uint64_t CompileArenaBank::largest_available(bool completion, CompileWorkClass kind,
                                                  CompileWorkspaceWindow window) const {
  const std::lock_guard lock(state_->mutex);
  if (state_->exceptional)
    return 0;
  std::uint64_t largest = 0;
  for (const auto& region : state_->regions)
    if (region.eligible(completion, kind, window))
      largest = std::max<std::uint64_t>(largest, region.largest());
  return largest;
}

std::span<std::byte> CompileArenaLease::bytes() const {
  if (!state_)
    return {};
  const std::lock_guard lock(state_->mutex);
  if (state_->oversized && !state_->exceptional) {
    auto memory = std::make_unique<NumaMemory>(state_->node, NumaMemory::Lock::Pages);
    memory->ensure_bytes(state_->requested);
    state_->memory = {static_cast<std::byte*>(memory->data()), memory->capacity_bytes()};
    state_->exceptional = std::move(memory);
    state_->bank->materialized(state_->memory.size());
  }
  return state_->memory.subspan(offset_, bytes_);
}

std::size_t CompileArenaLease::capacity() const noexcept {
  return state_ ? bytes_ : 0;
}

bool CompileArenaLease::exceptional() const noexcept {
  return state_ && state_->oversized;
}

CompileArenaLease CompileArenaLease::slice(std::size_t offset, std::size_t bytes) const {
  if (!state_ || offset > bytes_ || bytes > bytes_ - offset)
    throw std::out_of_range("compile arena slice exceeds its custody");
  return CompileArenaLease(state_, offset_ + offset, bytes);
}
}  // namespace mmltk::backend::data::detail
