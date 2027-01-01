#include "shared_cuda_event.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include <cuda_runtime_api.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::ml::cuda {
/// Provides device guards, failure recording and terminal ownership for event operations.
namespace gpu = mmltk::frameworks::gpu;

/// Coordinates fixed event storage and settlement across the pool and outstanding leases.
struct CudaEventPool::State final : std::enable_shared_from_this<State> {
private:
  /// Controls admission while one thread settles all events at shutdown.
  enum class Lifecycle : std::uint8_t {
    /// Permits new records and waits on current leases.
    open,
    /// Blocks new work while normal event settlement proceeds.
    closing,
    /// Requires a terminal outcome when the settling thread finishes.
    terminal_closing,
    /// Indicates that normal settlement is complete and no ticket remains usable.
    closed,
    /// Marks permanent shutdown after a CUDA failure or exhausted generation.
    terminal,
  };
  /// Tracks when an event can be recorded again without overwriting a leased observation.
  enum class SlotState : std::uint8_t {
    /// Makes the event available for the next reservation.
    free,
    /// Protects a slot while an unlocked CUDA record is in flight.
    recording,
    /// Allows the current ticket holder to enqueue stream waits.
    leased,
    /// Defers reuse until a completion query succeeds.
    retiring,
  };

  /// Pairs a reusable CUDA event with its current ownership generation.
  struct Slot final {
    /// Holds the device event until successful destruction clears the handle.
    cudaEvent_t event = nullptr;
    /// Distinguishes successive recordings that reuse this slot index.
    std::uint64_t generation = 0;
    /// Determines whether the slot may be leased, waited on or recycled.
    SlotState state = SlotState::free;
  };

public:
  /// Validate device and capacity and seed the free ring with each slot exactly once.
  State(const int device, const std::size_t capacity,
        gpu::TerminalCudaRetirementLease terminal_lease)
      : owner_(gpu::make_cuda_device_owner<State, &State::record_failure>(this, device)),
        capacity_(capacity),
        free_count_(capacity),
        terminal_lease_(std::move(terminal_lease)) {
    if (device < 0) {
      throw std::invalid_argument("CUDA event pool requires a valid owning device");
    }
    if (capacity == 0 || capacity > max_capacity) {
      throw std::invalid_argument("CUDA event pool capacity is outside its fixed bound");
    }
    for (std::size_t index = 0; index < capacity_; ++index) {
      free_slots_[index] = static_cast<std::uint16_t>(index);
    }
  }

  /// Forbid copying storage referenced by active event tickets.
  State(const State&) = delete;
  /// Keep the event owner and its synchronization state bound to the same instance.
  State& operator=(const State&) = delete;

  /// Return the CUDA device ordinal used for scoped event calls.
  [[nodiscard]] int device() const noexcept { return owner_.device; }

  /// Return the fixed number of event slots initialized for this owner.
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  /// Create untimed events after shared ownership exists and retain unresolved resources on partial
  /// failure.
  void initialize() {
    gpu::CudaDeviceScope scope(owner_);
    std::size_t created = 0;
    cudaError_t failure = scope.status();
    bool unresolved = false;
    if (scope) {
      for (; created < capacity_; ++created) {
        failure = cudaEventCreateWithFlags(&slots_[created].event, cudaEventDisableTiming);
        if (failure != cudaSuccess) {
          break;
        }
      }
      if (failure != cudaSuccess) {
        while (created != 0) {
          --created;
          const cudaError_t destroyed = cudaEventDestroy(slots_[created].event);
          scope.RecordFailure(destroyed);
          if (destroyed == cudaSuccess) {
            slots_[created].event = nullptr;
          } else {
            unresolved = true;
          }
        }
      }
      const cudaError_t finalized = scope.FinalizeStatus(failure);
      if (failure == cudaSuccess) {
        failure = finalized;
        unresolved = finalized != cudaSuccess;
      }
    } else {
      failure = scope.Finalize();
    }
    if (failure == cudaSuccess) {
      return;
    }
    lifecycle_ = Lifecycle::terminal;
    if (unresolved) {
      handoff_terminal(failure);
    }
    gpu::ensure_cuda_ok(failure, "create owner CUDA event pool");
  }

  /// Record into a reserved slot, returning no ticket on saturation and closing on CUDA failure.
  [[nodiscard]] std::optional<Ticket> record(cudaStream_t stream, const char* context) {
    const auto reserved = reserve_slot(context);
    if (!reserved.has_value()) {
      return std::nullopt;
    }
    const Ticket ticket = *reserved;
    gpu::CudaDeviceScope scope(owner_);
    const cudaError_t status =
        scope ? scope.FinalizeStatus(cudaEventRecord(slots_[ticket.slot].event, stream))
              : scope.Finalize();
    const bool admitted = finish_record(ticket, status);
    if (status != cudaSuccess) {
      close(true);
      gpu::ensure_cuda_ok(status, context);
    }
    if (!admitted) {
      return std::nullopt;
    }
    return ticket;
  }

  /// Validate a live ticket and enqueue a dependency on the supplied stream, closing on failure.
  void wait(const Ticket ticket, cudaStream_t stream, const char* context) {
    cudaEvent_t event = nullptr;
    {
      std::scoped_lock lock(mutex_);
      Slot& slot = checked_lease_locked(ticket);
      event = slot.event;
      ++active_cuda_calls_;
    }
    gpu::CudaDeviceScope scope(owner_);
    const cudaError_t status =
        scope ? scope.FinalizeStatus(cudaStreamWaitEvent(stream, event, 0)) : scope.Finalize();
    finish_cuda_call(status != cudaSuccess);
    if (status != cudaSuccess) {
      close(true);
      gpu::ensure_cuda_ok(status, context);
    }
  }

  /// Validate the current lease and queue its event for deferred recycling under the lock.
  void retire(const Ticket ticket) {
    std::scoped_lock lock(mutex_);
    checked_lease_locked(ticket);
    push_retiring_locked(ticket.slot);
  }

  /// Return an unretired ticket during destruction only if its generation still owns an open slot.
  void abandon(const Ticket ticket) noexcept {
    std::scoped_lock lock(mutex_);
    if (!is_open_locked() || ticket.slot >= capacity_) {
      return;
    }
    const Slot& slot = slots_[ticket.slot];
    if (slot.generation != ticket.generation || slot.state != SlotState::leased) {
      return;
    }
    push_retiring_locked(ticket.slot);
  }

  /// Stop admission and elect one settler to drain active calls before destroying or retaining
  /// events.
  void close(const bool terminal) noexcept {
    {
      std::unique_lock lock(mutex_);
      if (lifecycle_ == Lifecycle::closed || lifecycle_ == Lifecycle::terminal) {
        return;
      }
      if (terminal) {
        request_terminal_locked();
      } else if (lifecycle_ == Lifecycle::open) {
        lifecycle_ = Lifecycle::closing;
      }
      if (settlement_started_) {
        lifecycle_changed_.wait(lock, [this] {
          return lifecycle_ == Lifecycle::closed || lifecycle_ == Lifecycle::terminal;
        });
        return;
      }
      settlement_started_ = true;
      lifecycle_changed_.wait(lock, [this] { return active_cuda_calls_ == 0; });
    }
    // Only the settler can use the reservation now. Finish with its owner
    // outside the lock, before a waiting pool destructor can release the slot.
    const Settlement settlement = settle_events();
    if (settlement.unresolved) {
      handoff_terminal(settlement.failure);
    } else {
      terminal_lease_ = {};
    }
    {
      std::scoped_lock lock(mutex_);
      const bool failed =
          lifecycle_ == Lifecycle::terminal_closing || settlement.failure != cudaSuccess;
      lifecycle_ = failed ? Lifecycle::terminal : Lifecycle::closed;
      for (std::size_t index = 0; index < capacity_; ++index) {
        slots_[index].state = SlotState::free;
      }
    }
    lifecycle_changed_.notify_all();
  }

private:
  /// Check the admission state while holding the pool mutex.
  [[nodiscard]] bool is_open_locked() const noexcept { return lifecycle_ == Lifecycle::open; }

  /// Throw on a closed or closing pool before using any ticket.
  void require_open_locked() const {
    if (!is_open_locked()) {
      throw std::runtime_error("CUDA event pool is closed");
    }
  }

  /// Escalate an open or normally closing pool to terminal shutdown under the lock.
  void request_terminal_locked() noexcept {
    if (lifecycle_ == Lifecycle::open || lifecycle_ == Lifecycle::closing) {
      lifecycle_ = Lifecycle::terminal_closing;
    }
  }

  /// Preserve the first CUDA status failure reported by the device owner.
  void record_failure(const cudaError_t failure) noexcept {
    gpu::record_first_cuda_failure(first_failure_, failure);
  }

  /// Move the reserved retirement lease into shared custody of unresolved event resources.
  void handoff_terminal(const cudaError_t failure) noexcept {
    std::move(terminal_lease_)
        .Install(gpu::TerminalCudaCustody::Share(shared_from_this()), failure);
  }

  /// Reports both the first shutdown error and whether live CUDA handles may remain.
  struct Settlement final {
    /// Requires terminal custody when event destruction could not be confirmed.
    bool unresolved = false;
    /// Captures the earliest device, synchronization, destruction or restoration error.
    cudaError_t failure = cudaSuccess;
  };

  /// Synchronize nonfree events and attempt every destruction under the owning device scope.
  [[nodiscard]] Settlement settle_events() noexcept {
    Settlement result{};
    gpu::CudaDeviceScope scope(owner_);
    if (!scope) {
      result.failure = scope.Finalize();
      for (std::size_t index = 0; index < capacity_; ++index) {
        result.unresolved = result.unresolved || slots_[index].event != nullptr;
      }
      return result;
    }
    for (std::size_t index = 0; index < capacity_; ++index) {
      const cudaEvent_t event = slots_[index].event;
      if (event == nullptr) {
        continue;
      }
      const cudaError_t synchronized =
          slots_[index].state == SlotState::free ? cudaSuccess : cudaEventSynchronize(event);
      const cudaError_t destroyed = cudaEventDestroy(event);
      scope.RecordFailure(synchronized);
      scope.RecordFailure(destroyed);
      if (result.failure == cudaSuccess && synchronized != cudaSuccess) {
        result.failure = synchronized;
      }
      if (result.failure == cudaSuccess && destroyed != cudaSuccess) {
        result.failure = destroyed;
      }
      if (destroyed == cudaSuccess) {
        slots_[index].event = nullptr;
      } else {
        result.unresolved = true;
      }
    }
    const cudaError_t restored = scope.FinalizeStatus(result.failure);
    if (result.failure == cudaSuccess) {
      result.failure = restored;
    }
    return result;
  }

  /// Claim a free generation or query the oldest retiring event without blocking on device
  /// completion.
  [[nodiscard]] std::optional<Ticket> reserve_slot(const char* context) {
    for (;;) {
      Ticket retiring{};
      bool generation_exhausted = false;
      {
        std::scoped_lock lock(mutex_);
        require_open_locked();
        if (free_count_ != 0) {
          const std::uint16_t slot_index = pop_free_locked();
          Slot& slot = slots_[slot_index];
          if (slot.generation == std::numeric_limits<std::uint64_t>::max()) {
            push_free_locked(slot_index);
            request_terminal_locked();
            generation_exhausted = true;
          } else {
            ++slot.generation;
            slot.state = SlotState::recording;
            ++active_cuda_calls_;
            return Ticket{slot_index, slot.generation};
          }
        } else if (retiring_count_ == 0) {
          return std::nullopt;
        } else {
          const auto index = retiring_slots_[retiring_head_];
          retiring = {index, slots_[index].generation};
          ++active_cuda_calls_;
        }
      }
      if (generation_exhausted) {
        close(true);
        throw std::overflow_error("CUDA event pool generation capacity is exhausted");
      }
      gpu::CudaDeviceScope scope(owner_);
      cudaError_t status = scope.status();
      if (scope) {
        const cudaError_t queried = cudaEventQuery(slots_[retiring.slot].event);
        const cudaError_t restored =
            scope.FinalizeStatus(queried == cudaErrorNotReady ? cudaSuccess : queried);
        status =
            queried == cudaErrorNotReady && restored == cudaSuccess ? cudaErrorNotReady : restored;
      } else {
        status = scope.Finalize();
      }
      {
        std::scoped_lock lock(mutex_);
        --active_cuda_calls_;
        // Another recorder can recycle the same slot while the query is unlocked.
        if (status == cudaSuccess && is_open_locked() && retiring_count_ != 0 &&
            retiring_slots_[retiring_head_] == retiring.slot &&
            slots_[retiring.slot].generation == retiring.generation) {
          pop_retiring_locked();
          slots_[retiring.slot].state = SlotState::free;
          push_free_locked(retiring.slot);
        } else if (status != cudaSuccess && status != cudaErrorNotReady) {
          request_terminal_locked();
        }
      }
      lifecycle_changed_.notify_all();
      if (status != cudaSuccess && status != cudaErrorNotReady) {
        close(true);
        gpu::ensure_cuda_ok(status, context);
      }
      if (status == cudaErrorNotReady) {
        return std::nullopt;
      }
    }
  }

  /// Publish the recorded ticket only while open and signal settlement after releasing the
  /// in-flight count.
  [[nodiscard]] bool finish_record(const Ticket ticket, const cudaError_t status) noexcept {
    bool admitted = false;
    {
      std::scoped_lock lock(mutex_);
      --active_cuda_calls_;
      Slot& slot = slots_[ticket.slot];
      if (status == cudaSuccess && is_open_locked()) {
        slot.state = SlotState::leased;
        admitted = true;
      } else {
        push_retiring_locked(ticket.slot);
      }
      if (status != cudaSuccess) {
        request_terminal_locked();
      }
    }
    lifecycle_changed_.notify_all();
    return admitted;
  }

  /// Release an active call, escalate failure when necessary and wake waiting closers.
  void finish_cuda_call(const bool terminal) noexcept {
    {
      std::scoped_lock lock(mutex_);
      --active_cuda_calls_;
      if (terminal) {
        request_terminal_locked();
      }
    }
    lifecycle_changed_.notify_all();
  }

  /// Require an open owner, in-range slot and matching live generation before returning the slot.
  Slot& checked_lease_locked(const Ticket ticket) {
    require_open_locked();
    if (ticket.slot >= capacity_) {
      throw std::logic_error("CUDA event lease slot is outside its owner");
    }
    Slot& slot = slots_[ticket.slot];
    if (slot.generation != ticket.generation || slot.state != SlotState::leased) {
      throw std::logic_error("CUDA event lease no longer owns its slot");
    }
    return slot;
  }

  /// Take the oldest available slot from a nonempty free ring under the lock.
  [[nodiscard]] std::uint16_t pop_free_locked() noexcept {
    const std::uint16_t slot = free_slots_[free_head_];
    free_head_ = (free_head_ + 1) % capacity_;
    --free_count_;
    return slot;
  }

  /// Append a reusable index to the bounded free ring under the lock.
  void push_free_locked(const std::uint16_t slot) noexcept {
    const std::size_t tail = (free_head_ + free_count_) % capacity_;
    free_slots_[tail] = slot;
    ++free_count_;
  }

  /// Mark a slot retiring and append it to the completion queue under the lock.
  void push_retiring_locked(const std::uint16_t slot) noexcept {
    slots_[slot].state = SlotState::retiring;
    const std::size_t tail = (retiring_head_ + retiring_count_) % capacity_;
    retiring_slots_[tail] = slot;
    ++retiring_count_;
  }

  /// Advance the retiring ring after rechecking the queried generation under the lock.
  void pop_retiring_locked() noexcept {
    retiring_head_ = (retiring_head_ + 1) % capacity_;
    --retiring_count_;
  }

  /// Preserves the first device error across concurrent scope reports.
  std::atomic<cudaError_t> first_failure_{cudaSuccess};
  /// Binds device selection and failure callbacks to this shared state.
  const gpu::CudaDeviceOwner owner_;
  /// Defines the active prefix and wrap point for both slot rings.
  const std::size_t capacity_;
  /// Keeps CUDA handles and ownership generations at stable indices.
  std::array<Slot, max_capacity> slots_{};
  /// Stores immediately reusable slot indices in reservation order.
  std::array<std::uint16_t, max_capacity> free_slots_{};
  /// Stores returned slots awaiting event completion in retirement order.
  std::array<std::uint16_t, max_capacity> retiring_slots_{};
  /// Indexes the next reusable slot in the circular free queue.
  std::size_t free_head_ = 0;
  /// Counts entries available without querying CUDA.
  std::size_t free_count_ = 0;
  /// Selects the oldest pending completion query.
  std::size_t retiring_head_ = 0;
  /// Counts retired events that have yet to return to the free queue.
  std::size_t retiring_count_ = 0;
  /// Prevents event destruction while CUDA operations run outside the mutex.
  std::size_t active_cuda_calls_ = 0;
  /// Determines which operations and shutdown transitions remain legal.
  Lifecycle lifecycle_ = Lifecycle::open;
  /// Elects a single owner for event settlement across concurrent close calls.
  bool settlement_started_ = false;
  /// Reserves failure custody before any device resource can escape cleanup.
  gpu::TerminalCudaRetirementLease terminal_lease_{};
  /// Serializes ticket validation, queue changes and shutdown admission.
  std::mutex mutex_;
  /// Wakes settlement waiters after active calls finish or final state is published.
  std::condition_variable lifecycle_changed_;
};
}  // namespace mmltk::backend::ml::cuda
