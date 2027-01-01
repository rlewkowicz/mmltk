#include "file_work_queue.h"
#include "compile_observation.h"
#include "common/concurrency/worker_pool.h"
#include "common/system/cpu_affinity.h"
#include "pch_std.h"

namespace mmltk::backend::data::detail {
/// Shares prepared file records between submitting threads, service workers and outstanding
/// reservations.
struct FileWorkQueue::Impl {
  /// Identifies the compile dispatcher whose callback can lend this thread to another operation.
  static thread_local Impl* current;

  /// Advances the wait generation if the subscribed queue still exists.
  static void wake(const std::weak_ptr<Impl>& weak) {
    if (auto owner = weak.lock()) {
      {
        const std::lock_guard lock(owner->mutex);
        ++owner->generation;
      }
      owner->changed.notify_all();
    }
  }

  /// Derives which measurements to collect once from the installed trace selection.
  struct ObservationDemand {
    /// Enables clocks and fault accounting for physical, completion or service totals.
    bool timing;
    /// Requests the producer's transfer size for running events or timing totals.
    bool operation_bytes;
    /// Enables admission numbering and retirement accounting for selected events.
    bool counts;

    /// Includes measurements needed indirectly by cumulative service events.
    explicit ObservationDemand(const Observer& observer)
        : timing(observer.accepts("file.physical_completed") ||
                 observer.accepts("file.completed") || observer.accepts("file.service.stopped")),
          operation_bytes(timing || observer.accepts("file.running")),
          counts(operation_bytes || observer.accepts("file.service.started") ||
                 observer.accepts("file.admitted") || observer.accepts("file.wait_cpu") ||
                 observer.accepts("file.wait_records")) {}
  };
  /// Distinguishes records eligible for cancellation from calls already admitted.
  enum class State {
    /// Available for a new reservation.
    Free,
    /// Capacity held by a producer before it supplies an operation.
    Reserved,
    /// Accepted and still cancellable without dispatch.
    Queued,
    /// Claimed by one worker before physical admission.
    Waiting,
    /// Physical call owns the borrowed context until return.
    Running,
    /// One owner is retiring the operation and delivering its callback.
    Completing
  };

  /// Prepares one reusable submission slot and its scheduler state.
  struct Record {
    /// Keeps the callable and its captures until completion delivery.
    Operation operation;
    /// Settles the handle returned to the submitting caller.
    CompileExecution::CompletionSource completion;
    /// Controls which thread may claim or retire the slot.
    State state = State::Free;
    /// Binds admission and producer accounting to the reserved class.
    CompileWorkClass work_class = CompileWorkClass::Output;
    /// Admission sequence used to correlate selected trace events.
    std::uint64_t observation = 0;
    /// Optional starting point for queue latency.
    CompileObservationClock queued_at{false};
    /// Keeps scheduler storage alive until a borrowed runtime task runs, even after cancellation.
    std::shared_ptr<Impl> dispatch_owner;
    /// Reusable worker-pool task bound to this slot and its index.
    std::unique_ptr<mmltk::common::concurrency::WorkerPool::BorrowedTask> dispatch;
  };

  /// Serializes record transitions, service demand and observable totals.
  std::mutex mutex;
  /// Wakes service, capacity and drain waiters on queue transitions.
  std::condition_variable changed;
  /// Fixed storage keeps slot addresses stable across submissions.
  std::vector<Record> records;
  /// Dedicated compile dispatchers joined during shutdown.
  std::vector<std::jthread> services;
  /// Borrowed allocator of compile service grants and class producers.
  CompileExecution* execution = nullptr;
  /// Borrowed runtime executor for prepared dispatch tasks.
  mmltk::common::concurrency::WorkerPool* pool = nullptr;
  /// Receives capacity notifications after runtime slots are reusable.
  RuntimeReadiness runtime_readiness;
  /// Keeps each compile class open while it has outstanding slots.
  std::array<std::optional<CompileExecution::Producer>,
             static_cast<std::size_t>(CompileWorkClass::Count)>
      producers;
  /// Counts reservations and accepted work still holding each class open.
  std::array<std::size_t, static_cast<std::size_t>(CompileWorkClass::Count)> class_pending{};
  /// Counts unclaimed records eligible for each service class.
  std::array<std::size_t, static_cast<std::size_t>(CompileWorkClass::Count)> queued{};
  /// Publishes classes with queued work and an available dispatcher.
  std::unique_ptr<CompileExecution::ServiceDemand> demand;
  /// Subscribes the compile queue to CPU changes while demand is armed.
  std::unique_ptr<CompileExecution::Readiness> readiness;
  /// Shared failure delivered to work stopped before physical admission.
  const std::exception_ptr cancelled =
      std::make_exception_ptr(std::runtime_error("file operation cancelled before admission"));
  /// Number of slots unavailable for a new reservation.
  std::size_t pending = 0;
  /// Starting point for the next circular record search.
  std::size_t cursor = 0;
  /// Runtime notifications still holding completion custody after returning capacity.
  std::size_t notifying = 0;
  /// Maximum number of compile dispatchers available to the queue.
  std::size_t service_capacity = 0;
  /// Dispatchers occupied by a call or callback, excluding temporarily lent threads.
  std::size_t busy_services = 0;
  /// Change token checked under the mutex to prevent lost readiness wakes.
  std::uint64_t generation = 0;
  /// Closes local admission and prevents new physical calls.
  bool stopping = false;
  /// Tells service loops to leave before their threads are joined.
  bool shutdown = false;
  /// Optional event sink invoked after releasing queue locks.
  const Observer observer;
  /// Cached decisions for skipping unrequested measurements.
  const ObservationDemand observation_demand;
  /// Selected count of successfully submitted operations.
  std::uint64_t admitted = 0;
  /// Selected count of retired operations, including cancellations.
  std::uint64_t completed = 0;
  /// Aggregate timing and fault data accumulated when records return.
  Observation totals;

  /// Allocates fixed record storage and rejects zero capacity.
  explicit Impl(std::size_t capacity, Observer sink = {})
      : records(capacity), observer(std::move(sink)), observation_demand(observer) {
    if (!capacity)
      throw std::invalid_argument("file queue requires prepared records");
  }

  /// Emits a queue snapshot only for selected events.
  void observe(std::string_view event) noexcept {
    if (observer.accepts(event))
      observe(event, Observation{});
  }

  /// Combines operation measurements with a locked snapshot, then isolates sink failures outside
  /// the lock.
  void observe(std::string_view event, Observation value) noexcept {
    if (!observer.accepts(event))
      return;
    {
      const std::lock_guard lock(mutex);
      value.records = pending;
      value.capacity = records.size();
      value.services = service_capacity;
      value.busy = busy_services;
      value.admitted = admitted;
      value.completed = completed;
      value.total_bytes = totals.total_bytes;
      value.total_queue_ns = totals.total_queue_ns;
      value.total_physical_ns = totals.total_physical_ns;
      value.total_cpu_ns = totals.total_cpu_ns;
      value.total_callback_ns = totals.total_callback_ns;
      value.total_minor_faults = totals.total_minor_faults;
      value.total_major_faults = totals.total_major_faults;
      value.incomplete |= totals.incomplete;
      for (const auto& record : records) {
        const auto kind = static_cast<std::size_t>(record.work_class);
        if (record.state == State::Queued || record.state == State::Waiting)
          ++value.queued[kind];
        if (record.state == State::Running)
          ++value.running[kind];
        if (record.state == State::Completing)
          ++value.completing[kind];
      }
    }
    try {
      observer(event, value);
    } catch (...) {
    }
  }

  /// Wakes and joins dispatchers before unregistering readiness on the owning thread.
  void stop_services() {
    {
      const std::lock_guard lock(mutex);
      shutdown = true;
    }
    changed.notify_all();
    services.clear();
    // Unregister while the caller retains this owner; a final weak callback must
    // never destroy its own Readiness registration on the notifier thread.
    readiness.reset();
    observe("file.service.stopped");
  }

  /// Throws on local stop or compile interruption before reporting capacity.
  void check_admission() const {
    if (stopping)
      throw std::runtime_error("file queue admission after stop");
    if (execution)
      if (const auto error = execution->interruption())
        std::rethrow_exception(error);
  }

  /// Advertises runnable classes under the queue lock and limits CPU subscriptions to active
  /// demand.
  void update_demand() noexcept {
    if (!demand)
      return;
    CompileExecution::ServiceDemand::Classes classes{};
    if (!stopping && !shutdown && busy_services < service_capacity)
      for (std::size_t kind = 0; kind < classes.size(); ++kind)
        classes[kind] = queued[kind] != 0;
    demand->update(classes);
    if (readiness)
      readiness->interests(std::ranges::any_of(classes, [](bool selected) { return selected; })
                               ? CompileChange::Cpu
                               : CompileChange::None);
  }

  /// Removes one queued slot from class selection and advances the search cursor.
  void claim(std::size_t index) noexcept {
    records[index].state = State::Waiting;
    --queued[static_cast<std::size_t>(records[index].operation.service_class)];
    cursor = (index + 1) % records.size();
  }

  /// Frees the slot, retires idle producers and wakes capacity waiters. Abandoned reservations
  /// produce neither completion observations nor runtime readiness callbacks.
  void return_record(std::size_t index, const Observation* value = nullptr) noexcept {
    {
      const std::lock_guard lock(mutex);
      auto& record = records[index];
      record.state = State::Free;
      const auto service_class = static_cast<std::size_t>(record.work_class);
      --pending;
      if (!--class_pending[service_class])
        producers[service_class].reset();
      if (value && runtime_readiness.available)
        ++notifying;
      ++generation;
      if (value && observation_demand.counts)
        ++completed;
      if (value && observation_demand.timing) {
        totals.total_bytes += value->bytes;
        totals.total_queue_ns += value->queue_ns;
        totals.total_physical_ns += value->duration_ns;
        totals.total_cpu_ns += value->cpu_ns;
        totals.total_callback_ns += value->callback_ns;
        totals.total_minor_faults += value->minor_faults;
        totals.total_major_faults += value->major_faults;
        totals.incomplete |= value->incomplete;
      }
    }
    changed.notify_all();
    if (execution)
      execution->notify_change(CompileChange::Records);
  }

  /// Delivers completion once, preserving the physical error over callback failures, and settles
  /// the handle after any runtime readiness notification.
  void finish(std::size_t index, std::exception_ptr error, Observation value = {}) noexcept {
    CompileObservationClock callback_clock{observation_demand.timing};
    auto operation = std::move(records[index].operation);
    const auto observation = records[index].observation;
    auto completion = records[index].completion;
    // Only the record's completion owner gets here. An admitted syscall has
    // returned, and all callbacks finish outside both queue and admission locks.
    if (operation.completed)
      try {
        operation.completed(error);
      } catch (...) {
        if (!error)
          error = std::current_exception();
      }
    const auto service_class = records[index].work_class;
    auto* const context = operation.context;
    operation = {};
    if (!runtime_readiness.available)
      completion.settle(error);
    if (observation_demand.timing) {
      value.callback_ns = callback_clock.elapsed();
      if (!value.operation)
        value.queue_ns = records[index].queued_at.elapsed();
    }
    return_record(index, &value);
    value.operation = observation;
    value.work_class = service_class;
    value.failed = bool(error);
    observe("file.completed", value);
    if (runtime_readiness.available) {
      runtime_readiness.available(runtime_readiness.context, context);
      completion.settle(error);
      {
        const std::lock_guard lock(mutex);
        --notifying;
      }
      changed.notify_all();
    }
  }

  /// Commits physical admission under lock, runs the call and releases its CPU grant before
  /// invoking callbacks.
  void perform(std::size_t index,
               std::optional<CompileExecution::ServiceGrant> grant = {}) noexcept {
    auto* dispatcher = std::exchange(current, nullptr);
    std::exception_ptr error;
    std::optional<Observation> observation;
    std::optional<CompileObservationBody> body;
    if (observation_demand.operation_bytes) {
      observation.emplace();
      observation->operation = records[index].observation;
      observation->bytes = records[index].operation.bytes;
      observation->work_class = records[index].operation.service_class;
      if (observation_demand.timing)
        observation->queue_ns = records[index].queued_at.elapsed();
    }
    try {
      if (grant)
        mmltk::common::system::set_thread_affinity({grant->cpu()});
      {
        const std::lock_guard lock(mutex);
        if (stopping)
          std::rethrow_exception(cancelled);
        // This short transition commits physical admission. Cancellation either
        // precedes it or joins the admitted call through its actual return.
        records[index].state = State::Running;
      }
      if (observation)
        observe("file.running", *observation);
      if (observation_demand.timing)
        body.emplace(true);
      if (records[index].operation.work)
        records[index].operation.work();
      else
        records[index].operation.call(records[index].operation.context);
    } catch (...) {
      error = std::current_exception();
    }
    if (body) {
      const auto elapsed = body->elapsed();
      observation->duration_ns = elapsed.wall_ns;
      observation->cpu_ns = elapsed.cpu_ns;
      observation->minor_faults = elapsed.minor_faults;
      observation->major_faults = elapsed.major_faults;
      observation->incomplete = elapsed.incomplete;
    }
    // A callback retains the dispatcher and producer, but not its CPU grant.
    grant.reset();
    current = dispatcher;
    {
      const std::lock_guard lock(mutex);
      records[index].state = State::Completing;
    }
    if (observation) {
      observation->failed = bool(error);
      observe("file.physical_completed", *observation);
    }
    finish(index, error, observation.value_or(Observation{}));
  }

  /// Claims a runtime slot only if cancellation has not already retired it.
  void dispatch(std::size_t index) noexcept {
    {
      const std::lock_guard lock(mutex);
      if (records[index].state != State::Queued)
        return;
      claim(index);
    }
    perform(index);
  }

  /// Dispatches one grant-matched compile operation or returns false on stop, shutdown or awaited
  /// completion.
  bool dispatch_one(const CompileExecution::Completion* awaited = nullptr) {
    std::size_t selected = records.size();
    std::optional<CompileExecution::ServiceGrant> grant;
    std::exception_ptr error;
    {
      std::unique_lock lock(mutex);
      for (;;) {
        if (stopping || shutdown || (awaited && awaited->ready()))
          return false;
        const auto observed = generation;
        error = {};
        try {
          grant = demand->try_grant();
        } catch (...) {
          error = std::current_exception();
        }
        for (std::size_t turn = 0; turn < records.size(); ++turn) {
          const auto candidate = (cursor + turn) % records.size();
          const auto& record = records[candidate];
          if (record.state == State::Queued &&
              (error || (grant && record.operation.service_class == grant->work_class()))) {
            selected = candidate;
            claim(selected);
            ++busy_services;
            update_demand();
            break;
          }
        }
        if (selected != records.size())
          break;
        if (observer.accepts("file.wait_cpu") &&
            std::ranges::any_of(queued, [](std::size_t count) { return count != 0; })) {
          lock.unlock();
          observe("file.wait_cpu");
          lock.lock();
        }
        // Readiness publication and this predicate share the queue lock. A failed
        // grant leaves both the record and its demand armed until a real change.
        changed.wait(lock, [&] {
          return stopping || shutdown || generation != observed || (awaited && awaited->ready());
        });
      }
    }
    auto* previous = std::exchange(current, this);
    if (error) {
      {
        const std::lock_guard lock(mutex);
        records[selected].state = State::Completing;
      }
      finish(selected, error);
    } else
      perform(selected, std::move(grant));
    current = previous;
    {
      const std::lock_guard lock(mutex);
      --busy_services;
      update_demand();
      ++generation;
    }
    changed.notify_all();
    return true;
  }

  /// Services compile operations until local dispatch terminates.
  void service() {
    while (dispatch_one()) {
    }
  }
};

thread_local FileWorkQueue::Impl* FileWorkQueue::Impl::current = nullptr;

FileWorkQueue::FileWorkQueue(CompileExecution& execution, std::size_t records, std::size_t services,
                             Observer observer)
    : impl_(std::make_shared<Impl>(records, std::move(observer))) {
  if (!services || services > execution.workers())
    throw std::invalid_argument("file service capacity exceeds compile CPU budget");
  impl_->execution = &execution;
  impl_->service_capacity = services;
  impl_->demand = std::make_unique<CompileExecution::ServiceDemand>(execution);
  impl_->readiness = std::make_unique<CompileExecution::Readiness>(
      execution, CompileChange::None,
      [weak = std::weak_ptr<Impl>(impl_)](CompileExecution::Readiness&,
                                          CompileExecution::Readiness::Changes) {
        Impl::wake(weak);
      });
  try {
    for (std::size_t i = 0; i < services; ++i)
      impl_->services.emplace_back([owner = impl_] { owner->service(); });
  } catch (...) {
    impl_->stop_services();
    throw;
  }
  impl_->observe("file.service.started");
}

FileWorkQueue::FileWorkQueue(mmltk::common::concurrency::WorkerPool& pool, std::size_t records,
                             RuntimeReadiness readiness)
    : impl_(std::make_shared<Impl>(records)) {
  impl_->pool = &pool;
  impl_->runtime_readiness = readiness;
  for (std::size_t index = 0; index < records; ++index) {
    auto& record = impl_->records[index];
    record.dispatch = std::make_unique<mmltk::common::concurrency::WorkerPool::BorrowedTask>(
        &record, index, [](void* context, std::size_t selected) {
          auto owner = std::move(static_cast<Impl::Record*>(context)->dispatch_owner);
          owner->dispatch(selected);
        });
  }
}

FileWorkQueue::~FileWorkQueue() {
  cancel();
  join();
  impl_->stop_services();
}

void FileWorkQueue::wait(const CompileExecution::Completion& completion) {
  if (Impl::current != impl_.get() || !impl_->execution || completion.ready()) {
    completion.wait();
    return;
  }
  completion.subscribe(
      [weak = std::weak_ptr<Impl>(impl_)](std::exception_ptr) { Impl::wake(weak); });

  /// Restores the callback's dispatcher accounting on every exit from a nested wait.
  struct ResumeService {
    /// Queue whose busy count was temporarily reduced.
    Impl& owner;

    /// Reclaims the dispatcher, recomputes demand and wakes affected waiters.
    ~ResumeService() {
      {
        const std::lock_guard lock(owner.mutex);
        ++owner.busy_services;
        owner.update_demand();
        ++owner.generation;
      }
      owner.changed.notify_all();
    }
  } resume{*impl_};

  {
    const std::lock_guard lock(impl_->mutex);
    --impl_->busy_services;
    impl_->update_demand();
    ++impl_->generation;
  }
  impl_->changed.notify_all();
  while (!completion.ready() && impl_->dispatch_one(&completion)) {
  }
  completion.wait();
}

FileWorkQueue::Reservation::Reservation(std::shared_ptr<Impl> owner, std::size_t index)
    : owner_(std::move(owner)), index_(index) {
}

FileWorkQueue::Reservation::~Reservation() {
  release();
}

FileWorkQueue::Reservation::Reservation(Reservation&& other) noexcept
    : owner_(std::move(other.owner_)), index_(other.index_) {
}

FileWorkQueue::Reservation& FileWorkQueue::Reservation::operator=(Reservation&& other) noexcept {
  if (this != &other) {
    // CLEANUP-IGNORE: These move assignments retire different resources and transfer different remaining members; the shared prefix is not a common ownership algorithm.
    release();
    owner_ = std::move(other.owner_);
    index_ = other.index_;
  }
  return *this;
}

void FileWorkQueue::Reservation::release() noexcept {
  if (auto owner = std::move(owner_))
    owner->return_record(index_);
}

std::optional<FileWorkQueue::Reservation> FileWorkQueue::try_reserve_record(CompileWorkClass kind) {
  const auto service_class = static_cast<std::size_t>(kind);
  if (service_class >= impl_->class_pending.size())
    throw std::invalid_argument("invalid file operation service class");
  std::unique_lock lock(impl_->mutex);
  impl_->check_admission();
  const auto position = std::ranges::find(impl_->records, Impl::State::Free, &Impl::Record::state);
  if (position == impl_->records.end()) {
    lock.unlock();
    impl_->observe("file.wait_records");
    return {};
  }
  CompileExecution::CompletionSource completion{impl_->execution};
  std::optional<CompileExecution::Producer> producer;
  if (!impl_->class_pending[service_class] && impl_->execution)
    producer.emplace(impl_->execution->open_class(kind));
  position->completion = std::move(completion);
  position->work_class = kind;
  position->state = Impl::State::Reserved;
  if (producer)
    impl_->producers[service_class] = std::move(producer);
  ++impl_->class_pending[service_class];
  ++impl_->pending;
  return Reservation(impl_, static_cast<std::size_t>(position - impl_->records.begin()));
}

CompileExecution::Completion FileWorkQueue::Reservation::submit(Operation operation) {
  if (!owner_)
    throw std::logic_error("file operation has no reserved record");
  if (!operation.call && !operation.work)
    throw std::invalid_argument("empty borrowed file operation");
  auto owner = owner_;
  std::unique_lock lock(owner->mutex);
  owner->check_admission();
  auto& record = owner->records[index_];
  if (operation.service_class != record.work_class)
    throw std::invalid_argument("file operation changed its reserved service class");
  auto result = record.completion.completion();
  record.operation = std::move(operation);
  record.state = Impl::State::Queued;
  if (owner->pool) {
    record.dispatch_owner = owner;
    try {
      owner->pool->enqueue_borrowed(*record.dispatch);
    } catch (...) {
      record.dispatch_owner.reset();
      operation = std::move(record.operation);
      record.state = Impl::State::Reserved;
      lock.unlock();
      throw;
    }
  }
  if (owner->observation_demand.counts)
    record.observation = ++owner->admitted;
  if (owner->observation_demand.timing)
    record.queued_at = CompileObservationClock(true);
  ++owner->queued[static_cast<std::size_t>(record.work_class)];
  owner->update_demand();
  ++owner->generation;
  owner_.reset();
  lock.unlock();
  owner->changed.notify_all();
  owner->observe("file.admitted");
  return result;
}

std::optional<CompileExecution::Completion> FileWorkQueue::try_submit(Operation operation) {
  if (!operation.call && !operation.work)
    throw std::invalid_argument("empty borrowed file operation");
  auto record = try_reserve_record(operation.service_class);
  if (!record)
    return {};
  return record->submit(std::move(operation));
}

bool FileWorkQueue::has_capacity() const {
  const std::lock_guard lock(impl_->mutex);
  impl_->check_admission();
  return impl_->pending < impl_->records.size();
}

bool FileWorkQueue::observes_operation_bytes() const noexcept {
  return impl_->observation_demand.operation_bytes;
}

CompileExecution::Completion FileWorkQueue::submit(Operation operation) {
  if (impl_->execution && impl_->execution->on_lane())
    throw std::logic_error("blocking file admission inside a compile lane");
  for (;;) {
    if (auto completion = try_submit(operation))
      return std::move(*completion);
    std::unique_lock lock(impl_->mutex);
    impl_->changed.wait(lock, [&] {
      return impl_->stopping || (impl_->execution && impl_->execution->interruption()) ||
             std::ranges::any_of(impl_->records, [](const Impl::Record& record) {
               return record.state == Impl::State::Free;
             });
    });
  }
}

void FileWorkQueue::join() {
  std::unique_lock lock(impl_->mutex);
  impl_->changed.wait(lock, [&] { return !impl_->pending && !impl_->notifying; });
}

void FileWorkQueue::cancel() noexcept {
  {
    const std::lock_guard lock(impl_->mutex);
    impl_->stopping = true;
    impl_->update_demand();
  }
  // Claimed records settle on their service thread; queued records can settle
  // here even while every service is in a physical call. Local stop withdraws
  // only this queue's demand and never interrupts the execution owner.
  impl_->changed.notify_all();
  if (impl_->execution)
    impl_->execution->notify_change(CompileChange::Records);
  for (std::size_t index = 0; index < impl_->records.size(); ++index) {
    {
      const std::lock_guard lock(impl_->mutex);
      auto& record = impl_->records[index];
      if (record.state != Impl::State::Queued)
        continue;
      record.state = Impl::State::Completing;
      --impl_->queued[static_cast<std::size_t>(record.operation.service_class)];
    }
    impl_->finish(index, impl_->cancelled);
  }
}
}  // namespace mmltk::backend::data::detail
