#include "detail/training_distributed.h"
#include "detail/training_card_exchange.h"
#include "detail/training_collective.h"
#include "detail/training_publication_timing.h"
#include "training_partition.h"
#include "pch_linux.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "checkpoint/detail/training_continuation.h"
#include "backend/models/rfdetr/core/execution_precision.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/model_tensors.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "common/io/file_digest.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/serialization/reflected_cbor.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include <ATen/cuda/CUDAContext.h>
#include <ATen/cuda/CUDAEvent.h>
#include <torch/csrc/distributed/c10d/Backend.hpp>
#include <torch/csrc/distributed/c10d/Store.hpp>
#include <torch/csrc/distributed/c10d/reducer.hpp>
#include <torch/csrc/utils/tensor_flatten.h>
#if defined(USE_C10D_NCCL)
#include <torch/csrc/distributed/c10d/FileStore.hpp>
#include <torch/csrc/distributed/c10d/ProcessGroupNCCL.hpp>
#endif
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr {
/// Uses Torch CUDA guards and streams for rank-local collective submission.
namespace tc = mmltk::backend::ml::cuda;
/// Uses application GPU ownership and retirement facilities for distributed work.
namespace gpu = mmltk::frameworks::gpu;

namespace {
/// Uses reflected wire records to communicate the originating rank failure.
namespace serial = frameworks::serialization;
/// Limits failure packets to 68 KiB, 32 items and eight levels.
constexpr serial::wire::Limits failure_limits{
  .max_bytes = 68U * 1024U, .max_items = 32, .max_depth = 8};

/// Encodes the retained cause for the rendezvous or launcher, rejecting oversized records.
std::vector<std::uint8_t> encode_failure(const TrainingFailure& cause) {
  serial::wire::ByteBuffer encoded;
  if (!serial::encode(cause, encoded, failure_limits))
    throw std::runtime_error("training failure exceeds canonical bounds");
  const auto* begin = reinterpret_cast<const std::uint8_t*>(encoded.data());
  return {begin, begin + encoded.size()};
}

/// Requires a valid bounded failure record before accepting a peer's cause.
TrainingFailure decode_failure(std::span<const std::uint8_t> bytes) {
  const auto decoded = serial::decode<TrainingFailure>({std::as_bytes(bytes), {}}, failure_limits);
  if (!decoded)
    throw std::runtime_error("invalid distributed training first cause");
  return *decoded;
}

/// Attempts one nonblocking notification on the rank exit path while process and release status
/// remain independently available.
void send_failure(int descriptor, const std::vector<std::uint8_t>& wire) noexcept {
  if (descriptor >= 0)
    (void)::send(descriptor, wire.data(), wire.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
}

/// Supervises armed communication deadlines per rank, keeping CUDA callback slots alive through
/// release or terminal custody.
class CommunicationDeadlines final {
  /// Monotonic time base for communication deadlines.
  using Clock = std::chrono::steady_clock;

  /// Pre-encoded failure records usable even when communication or allocation is stalled.
  struct Expiry final {
    /// Packet reporting an expired publication or retirement deadline.
    std::vector<std::uint8_t> timeout;
    /// Packet reporting loss of the parent control channel.
    std::vector<std::uint8_t> lost;

    /// Builds both failure packets with the current session and model attribution.
    explicit Expiry(const std::string& session = {}, std::uint64_t model = 0)
        : timeout(
              encode_failure({session, model, 1, "training publication or retirement timed out"})),
          lost(encode_failure({session, model, 1, "training parent control lost"})) {}
  };

public:
  /// Replaces prebuilt deadline packets under the supervisor lock.
  void SetOrigin(const std::string& session, std::uint64_t model) {
    Expiry next(session, model);
    std::lock_guard lock(mutex_);
    std::swap(next, expiry_);
  }

  /// Retains the first available claim for use if the failure channel itself stalls.
  void RememberClaim(std::vector<std::uint8_t> wire) {
    std::lock_guard lock(mutex_);
    if (claim_.empty())
      claim_.swap(wire);
  }

  /// Intrusive deadline record retained until host scope exit or CUDA release.
  struct Pending final {
    /// Borrowed supervisor while this record is armed.
    CommunicationDeadlines* owner{};
    /// Following obligation in deadline order.
    Pending* next{};
    /// Preceding obligation for constant-time removal.
    Pending* previous{};
    /// Absolute monotonic expiration of the active obligation.
    Clock::time_point deadline{};

    /// Appends this record to an available supervisor and wakes it for a new earliest deadline.
    void arm(CommunicationDeadlines* active) {
      if (!active)
        return;
      owner = active;
      std::lock_guard lock(owner->mutex_);
      deadline = Clock::now() + owner->limit_;
      previous = owner->last_;
      if (previous)
        previous->next = this;
      else
        owner->first_ = this;
      owner->last_ = this;
      if (!previous)
        owner->changed_.notify_one();
    }

    /// Unlinks an armed record and wakes the supervisor when its earliest obligation changes.
    void release() noexcept {
      if (!owner)
        return;
      std::lock_guard lock(owner->mutex_);
      if (previous)
        previous->next = next;
      else
        owner->first_ = next;
      if (next)
        next->previous = previous;
      else
        owner->last_ = previous;
      if (!previous)
        owner->changed_.notify_one();
      owner = nullptr;
      next = previous = nullptr;
    }

    /// CUDA host callback releasing the supplied pending obligation after stream progress.
    static void complete(void* pending) noexcept { static_cast<Pending*>(pending)->release(); }
  };

  /// Bounds a synchronous communication operation by a scoped deadline.
  struct Scope final {
    /// Embedded obligation whose lifetime spans the guarded operation.
    Pending pending;

    /// Arms a deadline when supervision is available.
    explicit Scope(CommunicationDeadlines* deadlines) { pending.arm(deadlines); }

    /// Removes the deadline during normal or exceptional scope exit.
    ~Scope() { pending.release(); }

    /// Keeps linked deadline storage at a single stable address.
    Scope(const Scope&) = delete;
  };

  /// Watches parent loss and active deadlines, relaying a retained cause or prepared failure before
  /// exiting the rank with status 124.
  CommunicationDeadlines(std::chrono::milliseconds limit, std::stop_token parent, int relay,
                         std::atomic<bool>& reported)
      : limit_(limit), supervisor_([this, parent, relay, &reported](std::stop_token stop) {
          const auto wake = [this] {
            std::lock_guard lock(mutex_);
            changed_.notify_all();
          };
          std::stop_callback cancelled(stop, wake);
          std::stop_callback lost(parent, wake);
          std::unique_lock lock(mutex_);
          while (!stop.stop_requested() && !parent.stop_requested()) {
            if (!first_)
              changed_.wait(lock);
            else if (first_->deadline <= Clock::now())
              break;
            else {
              const auto end = first_->deadline;
              changed_.wait_until(lock, end);
            }
          }
          if (stop.stop_requested())
            return;
          // The rendezvous, model owner, allocators or error streams can be the
          // stalled resource. All bytes are ready before entering the obligation.
          if (!reported.exchange(true))
            send_failure(relay, !claim_.empty()
                                    ? claim_
                                    : (parent.stop_requested() ? expiry_.lost : expiry_.timeout));
          ::_exit(124);
        }) {}

private:
  /// Protects the pending list, failure claim and prepared diagnostics.
  std::mutex mutex_;
  /// Wakes the supervisor on deadline changes, stop or parent loss.
  std::condition_variable changed_;
  /// Earliest outstanding obligation, null when no deadline applies.
  Pending* first_{};
  /// Most recently armed obligation for append operations.
  Pending* last_{};
  /// Maximum duration in milliseconds assigned to each newly armed operation.
  std::chrono::milliseconds limit_;
  /// Current fallback messages for timeout or parent loss.
  Expiry expiry_;
  /// First locally retained failure packet available to the supervisor.
  std::vector<std::uint8_t> claim_;
  /// Joinable worker waiting for cancellation or the earliest active deadline.
  std::jthread supervisor_;
};
}  // namespace

void relay_training_failure(int descriptor, const TrainingFailure& cause) noexcept {
  if (descriptor < 0)
    return;
  try {
    send_failure(descriptor, encode_failure(cause));
  } catch (...) {
  }
}

std::optional<TrainingFailure> receive_training_failure(int descriptor) {
  std::array<std::uint8_t, failure_limits.max_bytes> bytes{};
  ssize_t received;
  do {
    received = ::recv(descriptor, bytes.data(), bytes.size(), MSG_TRUNC | MSG_DONTWAIT);
  } while (received < 0 && errno == EINTR);
  if (!received || (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
    return {};
  if (received < 0 || static_cast<std::size_t>(received) > bytes.size())
    throw std::runtime_error("invalid rank failure packet");
  return decode_failure(std::span(bytes).first(static_cast<std::size_t>(received)));
}

/// Shares rank communication resources, deadline supervision and first-failure state across
/// contexts.
struct DistributedContext::Transport final {
  /// Full-world rendezvous for worker evidence and atomic first-cause selection.
  c10::intrusive_ptr<c10d::Store> store;
  /// Cross-card communicator, absent on local workers represented by a peer.
  c10::intrusive_ptr<c10d::Backend> backend;
  /// Optional backend and communication deadline in milliseconds.
  std::optional<std::chrono::milliseconds> timeout;
  /// Same-card CUDA IPC exchange established for paired local publication.
  std::unique_ptr<detail::TrainingCardExchange> local;
  /// Bound worker plan in rank order for topology admission.
  std::vector<TrainingWorker> members;
  /// Resolved rank duties and communicator membership for this transport.
  std::optional<TrainingWorkerRole> role;
  /// Guards one-time interruption and invalidates unsettled collectives.
  std::atomic<bool> aborted{false};
  /// Prevents repeated orderly drainage or subsequent submission.
  std::atomic<bool> shutdown{false};
  /// Serializes changes to failure attribution.
  std::mutex origin_mutex;
  /// Current session identifier attached to communication errors.
  std::string session;
  /// Logical model identifier active on this communication turn.
  std::uint64_t model{};
  /// Borrowed result socket descriptor, negative when no launcher relay is available.
  int relay = -1;
  /// Prevents duplicate launcher notifications across failure paths.
  std::atomic<bool> reported{};
  /// Rank-local deadline owner retained by active communication slots.
  std::unique_ptr<CommunicationDeadlines> deadlines;

  /// Builds an attributed failure with the diagnostic truncated to 65536 bytes.
  TrainingFailure origin(std::string_view reason) {
    std::lock_guard lock(origin_mutex);
    return {session, model, 1, std::string(reason.substr(0, 65536))};
  }

  /// Claims the first cause through rendezvous and relays it once, keeping the local failure if
  /// rendezvous fails.
  TrainingFailure claim(const TrainingFailure& cause) {
    CommunicationDeadlines::Scope claiming(deadlines.get());
    auto retained = cause;
    if (store)
      try {
        const auto wire = encode_failure(cause);
        if (deadlines)
          deadlines->RememberClaim(wire);
        retained = decode_failure(store->compareSet("training/session-first-cause", {}, wire));
      } catch (...) {
        // Loss of the rendezvous must not replace the originating local failure.
      }
    if (!reported.load()) {
      const auto wire = encode_failure(retained);
      if (!reported.exchange(true))
        send_failure(relay, wire);
    }
    return retained;
  }
};

void DistributedContext::SetOrigin(std::string_view session, std::uint64_t model) const {
  if (!transport_)
    return;
  std::lock_guard lock(transport_->origin_mutex);
  if (transport_->session == session && transport_->model == model)
    return;
  transport_->session = session;
  transport_->model = model;
  if (transport_->deadlines)
    transport_->deadlines->SetOrigin(transport_->session, model);
}

DistributedContext::DistributedContext() = default;
DistributedContext::~DistributedContext() = default;
DistributedContext::DistributedContext(const DistributedContext&) = default;
DistributedContext& DistributedContext::operator=(const DistributedContext&) = default;
DistributedContext::DistributedContext(DistributedContext&&) noexcept = default;
DistributedContext& DistributedContext::operator=(DistributedContext&&) noexcept = default;

DistributedContext DistributedContext::from_backend(int rank, int world, int device,
                                                    c10::intrusive_ptr<c10d::Backend> backend) {
  DistributedContext result;
  result.enabled = true;
  result.rank = rank;
  result.world_size = world;
  result.device_id = device;
  result.transport_ = std::make_shared<Transport>();
  result.transport_->backend = std::move(backend);
  return result;
}

c10::intrusive_ptr<c10d::Backend> DistributedContext::backend() const {
  return transport_->backend;
}

c10::intrusive_ptr<c10d::Store> DistributedContext::store() const {
  return transport_->store;
}

DistributedContext make_distributed_context(const TrainRequest& request,
                                            std::optional<std::chrono::milliseconds> timeout) {
  if (!request.distributed_worker) {
    DistributedContext result;
    result.device_id = request.device_id;
    return result;
  }
  validate_train_placement(request);
  if (request.distributed_store_path.empty() || request.worker_plan.empty())
    throw std::runtime_error(
        "distributed training worker requires its materialized launch and store");
#if defined(USE_C10D_NCCL)
  const auto& member = request.worker_plan.at(request.distributed_rank);
  const int device = member.device_id, rank = member.rank, world = member.world_size;
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  if (!gpu::DeviceDmaSession::Application().borrowed())
    throw std::runtime_error("distributed worker requires an authenticated parent DMA session");
  require_training_rank_environment(request.transport);
  const auto deadline = timeout.value_or(c10d::kProcessGroupNCCLDefaultTimeout);
  auto result = DistributedContext::from_backend(rank, world, device, {});
  auto& transport = *result.transport_;
  transport.timeout = deadline;
  transport.members = request.worker_plan;
  const auto& role = transport.role.emplace(request, rank);
  auto& owner = gpu::DeviceDmaSession::Application();
  transport.relay = owner.result_descriptor();
  transport.deadlines = std::make_unique<CommunicationDeadlines>(
      deadline, owner.parent_loss(), transport.relay, transport.reported);
  CommunicationDeadlines::Scope admission(transport.deadlines.get());
  // The full world rendezvous owns identities and first cause. Local
  // exchanges send only their ordered representatives into the NCCL group.
  try {
    transport.store =
        c10::make_intrusive<c10d::FileStore>(request.distributed_store_path.string(), world);
    transport.store->setTimeout(deadline);
    if (const auto communicator = role.communicator()) {
      auto options = c10::make_intrusive<c10d::ProcessGroupNCCL::Options>();
      options->timeout = deadline;
      auto backend = c10::make_intrusive<c10d::ProcessGroupNCCL>(
          transport.store, communicator->rank, communicator->size, std::move(options));
      backend->setBoundDeviceId(tc::cuda_device(device));
      transport.backend = std::move(backend);
    }
  } catch (...) {
    distributed_abort(result);
    throw;
  }
  return result;
#else
  (void)timeout;
  throw std::runtime_error(
      "distributed RF-DETR training requires a LibTorch build with NCCL/c10d enabled");
#endif
}

void distributed_abort(const DistributedContext& group, std::exception_ptr cause) noexcept {
  if (!group.transport_)
    return;
  auto& transport = *group.transport_;
  CommunicationDeadlines::Scope aborting(transport.deadlines.get());
  if (cause && !transport.reported)
    try {
      try {
        std::rethrow_exception(cause);
      } catch (const std::exception& error) {
        transport.claim(transport.origin(error.what()));
      } catch (...) {
        transport.claim(transport.origin("unknown training communication failure"));
      }
    } catch (...) {
    }
  if (!transport.aborted.exchange(true)) {
    if (group.transport_->local)
      group.transport_->local->Abort();
    if (group.transport_->backend)
      try {
        group.transport_->backend->abort();
      } catch (...) {
      }
  }
}

TrainingFailure claim_training_failure(const DistributedContext& group,
                                       const TrainingFailure& cause) {
  if (!group.enabled || !group.transport_)
    return cause;
  return group.transport_->claim(cause);
}

void distributed_shutdown(const DistributedContext& group) {
  if (group.transport_ && !group.transport_->shutdown.exchange(true)) {
    CommunicationDeadlines::Scope draining(group.transport_->deadlines.get());
    try {
      if (group.transport_->local)
        group.transport_->local->Shutdown();
      if (group.transport_->backend)
        group.transport_->backend->shutdown();
    } catch (...) {
      distributed_abort(group);
      throw;
    }
  }
}

/// Couples operation storage with a reserved destination for uncertain CUDA work.
struct TrainingCollectiveWork::Owner final {
  /// Retains one tensor submission from before backend entry through physical release.
  struct Slot final {
    /// Shared transport kept alive until this slot can be reclaimed.
    DistributedContext group;
    /// Tensor handles supplied to the communicator or local IPC exchange.
    std::vector<torch::Tensor> tensors;
    /// Backend submission handle retained when the selected role receives one.
    c10::intrusive_ptr<c10d::Work> work;
    /// Event ordering local or diagnostic work after launch-stream inputs.
    at::cuda::CUDAEvent input;
    /// Event ordering the launch stream after a local exchange result.
    at::cuda::CUDAEvent output;
    /// Deadline record released by the local publication stream callback.
    CommunicationDeadlines::Pending publication;
    /// Marks a backend entry even when the submission throws before returning work.
    bool submitted = false;
    /// Records successful launch-stream ordering for this slot.
    bool joined = false;

    /// Reserves storage for a single submitted tensor handle.
    Slot() { tensors.reserve(1); }

    /// Reports a submitted slot lacking a completed join or belonging to an aborted group.
    [[nodiscard]] bool uncertain() const noexcept {
      return submitted && (!joined || group.transport_->aborted);
    }

    /// Drops backend, tensor and transport handles after confirmed completion.
    void release() {
      work.reset();
      tensors.clear();
      group = {};
      submitted = joined = false;
    }
  };

  /// Retains operation slots, borrowed storage handles and completion events as one retirement
  /// unit.
  struct State final {
    /// Captures the selected device stream and creates the fixed submission inventory.
    State(int device_id, std::size_t capacity)
        : device(device_id),
          stream(tc::getCurrentCUDAStream(tc::checked_device_index(device_id))),
          slots(capacity) {}

    /// CUDA ordinal required for every submitted packet.
    int device;
    /// Common launch stream retained until the operation settles.
    tc::TorchCudaStream stream;
    /// Separate nonblocking timing stream outside the Torch pool to isolate diagnostic waits.
    cudaStream_t observation{};

    /// Destroys the optional observation stream when its owner is released.
    ~State() {
      if (observation)
        (void)cudaStreamDestroy(observation);
    }

    /// Reusable submission records bounded by the constructor's capacity.
    std::vector<Slot> slots;
    /// Number of slots issued since the last completed release.
    std::size_t used = 0;
    /// Additional application tensor handles retained through the operation fence.
    std::vector<torch::Tensor> retained;
    /// CUDA event proving physical progress beyond the joined operation.
    at::cuda::CUDAEvent completed;
    /// Latched CUDA status preventing reuse after an uncertain handoff.
    cudaError_t failure = cudaSuccess;
    /// Indicates that a fence covers all currently issued work.
    bool completion_recorded = false;

    /// Borrows the occupied prefix of the fixed submission inventory.
    auto issued(this auto& self) noexcept { return std::span(self.slots).first(self.used); }

    /// Checks for a latched failure, an unjoined submission or an aborted transport.
    [[nodiscard]] bool uncertain() const noexcept {
      if (failure != cudaSuccess)
        return true;
      for (const auto& slot : issued())
        if (slot.uncertain())
          return true;
      return false;
    }

    /// Requires successful stream joins and optionally an already recorded completion event.
    void require_joined(bool recorded = false) const {
      if (uncertain())
        throw std::runtime_error("training collective physical completion is unproved");
      if (recorded && !completion_recorded)
        throw std::logic_error("training collective completion was not recorded");
    }
  };

  /// Reserves shared operation state and rejects a zero slot budget.
  Owner(int device, std::size_t capacity) : state(std::make_shared<State>(device, capacity)) {
    if (!capacity)
      throw std::invalid_argument("collective slot capacity must be positive");
  }

  /// Preallocated lease for retaining state after failed physical settlement.
  gpu::ReservedCudaRetirement retirement;
  /// Shared communication resources that can transfer intact to terminal retirement.
  std::shared_ptr<State> state;
};

TrainingCollectiveWork::TrainingCollectiveWork(int device, std::size_t capacity)
    : owner_(std::make_unique<Owner>(device, capacity)) {
}

TrainingCollectiveWork::~TrainingCollectiveWork() {
  if (owner_ && retire() != cudaSuccess)
    std::move(owner_->retirement.lease)
        .Install(gpu::TerminalCudaCustody::Share(std::move(owner_->state)), cudaErrorUnknown);
}

TrainingCollectiveWork::TrainingCollectiveWork(TrainingCollectiveWork&&) noexcept = default;

TrainingCollectiveWork& TrainingCollectiveWork::operator=(TrainingCollectiveWork&& other) noexcept {
  if (this != &other) {
    TrainingCollectiveWork previous(std::move(*this));
    owner_ = std::move(other.owner_);
  }
  return *this;
}

std::size_t TrainingCollectiveWork::submit(const DistributedContext& group,
                                           const torch::Tensor& tensor,
                                           detail::TrainingCollective operation,
                                           detail::TrainingPublicationTiming* timing) {
  /// Selects operation-specific transport and scalar restrictions during submission.
  using Kind = detail::TrainingCollective::Kind;
  if (operation.kind() == Kind::HierarchicalMoments) {
    if (!group.enabled || !group.transport_ || !group.transport_->local)
      throw std::invalid_argument("invalid hierarchical BatchNorm contribution");
    detail::HierarchicalMomentRows::require(tensor);
  }
  auto& state = *owner_->state;
  if (state.failure != cudaSuccess)
    throw std::runtime_error("training collective owner cannot admit unsettled failure");
  if (state.used == state.slots.size())
    throw std::logic_error("training collective capacity exhausted before settlement");
  if (!tensor.is_cuda() || tensor.device().index() != state.device)
    throw std::invalid_argument("training collective requires its selected CUDA device");
  if (group.enabled && group.device_id != state.device)
    throw std::invalid_argument("training collective transport uses a different CUDA device");
  if (group.enabled &&
      (!group.transport_ || (!group.transport_->backend && !group.transport_->local) ||
       group.transport_->aborted || group.transport_->shutdown))
    throw std::runtime_error("training collective transport is unavailable");
  if (operation.kind() == Kind::CardSum && (!group.enabled || !group.transport_->local))
    throw std::invalid_argument("BatchNorm card sum requires local transport");
  if (group.enabled && operation.kind() != Kind::Broadcast &&
      (tensor.scalar_type() == at::kByte || tensor.scalar_type() == at::kChar ||
       tensor.scalar_type() == at::kBool))
    throw std::invalid_argument("8-bit reductions are outside the qualified training profile");
  const auto stream = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
  if ((state.used || !state.retained.empty()) && stream != state.stream)
    throw std::logic_error("collective operation changed its launch stream before settlement");
  state.stream = stream;
  const auto index = state.used;
  auto& slot = state.slots[index];
  // Establish every application reference before calling the backend. The
  // backend may queue device work and throw before returning its Work handle.
  slot.group = group;
  slot.tensors.assign(1, tensor);
  slot.joined = false;
  ++state.used;
  state.completion_recorded = false;
  if (!group.enabled) {
    slot.joined = true;
    return index;
  }
  slot.submitted = true;
  try {
    CommunicationDeadlines::Scope submission(group.transport_->deadlines.get());
    if (group.transport_->local) {
      slot.publication.arm(group.transport_->deadlines.get());
      group.transport_->local->Submit(
          slot.tensors, operation, group.transport_->backend.get(), slot.work, slot.input,
          slot.output, CommunicationDeadlines::Pending::complete, &slot.publication, timing);
      return index;
    }
    if (timing) {
      // Serialize only observation events. The ordinary launch stream is free
      // to submit later ready buckets before this publication completes.
      timing->recorded = false;
      try {
        if (state.observation ||
            cudaStreamCreateWithFlags(&state.observation, cudaStreamNonBlocking) == cudaSuccess) {
          const auto observer =
              tc::getStreamFromExternal(state.observation, tc::checked_device_index(state.device));
          slot.input.record(stream);
          slot.input.block(observer);
          timing->start(observer);
        }
      } catch (...) {
        timing->recorded = false;
      }
    }
    if (operation.kind() == Kind::Sum)
      slot.work = group.transport_->backend->allreduce(slot.tensors);
    else {
      c10d::BroadcastOptions options;
      options.rootRank = 0;
      options.rootTensor = 0;
      slot.work = group.transport_->backend->broadcast(slot.tensors, options);
    }
    if (!slot.work)
      throw std::runtime_error("training collective returned no Work handle");
    if (timing && timing->recorded) {
      try {
        const auto observer =
            tc::getStreamFromExternal(state.observation, tc::checked_device_index(state.device));
        tc::TorchCudaStreamGuard guard(observer);
        if (slot.work->wait())
          timing->finish(observer);
        else
          timing->recorded = false;
      } catch (...) {
        timing->recorded = false;
      }
    }
  } catch (...) {
    state.failure = cudaErrorUnknown;
    distributed_abort(group);
    throw;
  }
  return index;
}

std::size_t TrainingCollectiveWork::all_reduce(const DistributedContext& group,
                                               const torch::Tensor& tensor,
                                               detail::TrainingPublicationTiming* timing) {
  return submit(group, tensor, detail::TrainingCollective::sum(), timing);
}

std::size_t TrainingCollectiveWork::hierarchical_moments(const DistributedContext& group,
                                                         const torch::Tensor& packet, int card) {
  return submit(group, packet, detail::TrainingCollective::moments(card));
}

std::size_t TrainingCollectiveWork::card_sum(const DistributedContext& group,
                                             const torch::Tensor& tensor) {
  return submit(group, tensor, detail::TrainingCollective::card_sum());
}

std::size_t TrainingCollectiveWork::broadcast(const DistributedContext& group,
                                              const torch::Tensor& tensor) {
  return submit(group, tensor, detail::TrainingCollective::broadcast());
}

void TrainingCollectiveWork::retain(std::span<const torch::Tensor> tensors) {
  auto& state = *owner_->state;
  if (state.used || state.completion_recorded || state.failure != cudaSuccess)
    throw std::logic_error("collective storage must be retained before submission");
  state.stream = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
  state.retained.assign(tensors.begin(), tensors.end());
}

void TrainingCollectiveWork::join(std::size_t index) {
  auto& state = *owner_->state;
  if (index >= state.used)
    throw std::logic_error("training collective join outside submitted slots");
  if (state.failure != cudaSuccess)
    throw std::runtime_error("training collective physical completion is unproved");
  auto& slot = state.issued()[index];
  if (slot.joined)
    return;
  try {
    tc::TorchCudaStreamGuard guard(state.stream);
    CommunicationDeadlines::Scope joining(slot.group.transport_->deadlines.get());
    if (slot.group.transport_->aborted)
      throw std::runtime_error("training collective was aborted before its stream join");
    if (slot.group.transport_->local)
      slot.output.block(state.stream);
    else if (!slot.work || !slot.work->wait())
      throw std::runtime_error("training collective wait returned false");
    if (slot.group.transport_->aborted)
      throw std::runtime_error("training collective was aborted during its stream join");
    slot.joined = true;
  } catch (...) {
    state.failure = cudaErrorUnknown;
    distributed_abort(slot.group);
    throw;
  }
}

bool TrainingCollectiveWork::uncertain() const noexcept {
  return owner_ && owner_->state->uncertain();
}

void TrainingCollectiveWork::record_completion() {
  auto& state = *owner_->state;
  state.require_joined();
  if (!state.used && state.retained.empty())
    state.stream = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
  try {
    tc::TorchCudaStreamGuard guard(state.stream);
    state.completed.record(state.stream);
    state.completion_recorded = true;
  } catch (...) {
    state.failure = cudaErrorUnknown;
    throw;
  }
}

void TrainingCollectiveWork::block_current_stream() {
  auto& state = *owner_->state;
  state.require_joined(true);
  try {
    const auto current = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
    if (current != state.stream)
      state.completed.block(current);
  } catch (...) {
    state.failure = cudaErrorUnknown;
    throw;
  }
}

void TrainingCollectiveWork::settle() {
  auto& state = *owner_->state;
  state.require_joined();
  // clear_completed can release the final group reference. Keep its deadline
  // owner alive through destruction of the pending settlement.
  const auto transport = state.used ? state.slots.front().group.transport_ : nullptr;
  CommunicationDeadlines::Scope settling(transport ? transport->deadlines.get() : nullptr);
  if (!state.completion_recorded)
    record_completion();
  try {
    tc::TorchCudaStreamGuard guard(state.stream);
    // join() only orders CUDA streams. A physical CPU settlement must let the
    // backend observe peer failure/timeout before waiting on its CUDA fence.
    for (const auto& slot : state.issued()) {
      if (slot.work && !slot.work->wait(slot.group.transport_->timeout.value_or(
                           std::chrono::milliseconds::max())))
        throw std::runtime_error("training collective completion wait returned false");
    }
    state.completed.synchronize();
  } catch (...) {
    state.failure = cudaErrorUnknown;
    for (const auto& slot : state.issued())
      distributed_abort(slot.group);
    throw;
  }
  clear_completed();
}

bool TrainingCollectiveWork::release_completed() {
  auto& state = *owner_->state;
  state.require_joined(true);
  try {
    if (!state.completed.query())
      return false;
  } catch (...) {
    state.failure = cudaErrorUnknown;
    throw;
  }
  clear_completed();
  return true;
}

void TrainingCollectiveWork::clear_completed() {
  auto& state = *owner_->state;
  state.require_joined(true);
  for (auto& slot : state.issued())
    slot.release();
  state.used = 0;
  state.retained.clear();
  state.completion_recorded = false;
}

cudaError_t TrainingCollectiveWork::retire() noexcept {
  if (!owner_)
    return cudaSuccess;
  const auto& state = *owner_->state;
  if (!state.used && state.retained.empty() && !state.completion_recorded &&
      state.failure == cudaSuccess)
    return cudaSuccess;
  try {
    settle();
    return cudaSuccess;
  } catch (...) {
    return cudaErrorUnknown;
  }
}

void distributed_all_reduce_tensor(const DistributedContext& group, const torch::Tensor& tensor) {
  if (!group.enabled)
    return;
  TrainingCollectiveWork work(group.device_id);
  work.join(work.all_reduce(group, tensor));
  work.settle();
}

void distributed_barrier(const DistributedContext& group) {
  if (!group.enabled)
    return;
  // NCCL's barrier is itself an all-reduce. Own its scalar explicitly so even
  // a throwing backend submission cannot hide the barrier's device allocation.
  auto value = torch::zeros(
      {1}, torch::TensorOptions().device(tc::cuda_device(group.device_id)).dtype(torch::kInt32));
  distributed_all_reduce_tensor(group, value);
}

void distributed_agree(const DistributedContext& group, std::string_view turn,
                       std::span<const std::uint8_t> signature) {
  if (!group.enabled)
    return;
  const auto digest = mmltk::common::io::sha256_bytes(signature);
  auto host = torch::empty({static_cast<std::int64_t>(digest.size())},
                           torch::TensorOptions().dtype(torch::kUInt8));
  std::memcpy(host.data_ptr(), digest.data(), digest.size());
  auto local = host.to(tc::cuda_device(group.device_id));
  auto reference = local.clone();
  TrainingCollectiveWork work(group.device_id, 2);
  work.join(work.broadcast(group, reference));
  auto differs = local.ne(reference).any().to(torch::kInt32);
  work.join(work.all_reduce(group, differs));
  work.settle();
  if (differs.item<std::int32_t>())
    throw std::runtime_error("distributed training admission differs at " + std::string(turn));
}

void agree_training_text(const DistributedContext& group, std::string_view turn,
                         std::string_view value) {
  distributed_agree(group, turn,
                    {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
}

namespace {
/// Compares canonical reflected fields including inherited values, preserving floating-point bit
/// patterns outside nested CBOR encoding.
template <class Value>
void agree_training_value(const DistributedContext& distributed, std::string_view turn,
                          const Value& value) {
  if (!distributed.enabled)
    return;
  /// Provides bounded field encoding for distributed signature construction.
  namespace serialization = mmltk::frameworks::serialization;
  serialization::wire::ByteBuffer bytes;
  mmltk::common::io::Sha256Hasher signature;
  // Project canonical fields, including inherited request fields. Archive
  // scalar doubles preserve IEEE identity: an unset best metric is -infinity,
  // which the nested finite-value CBOR representation deliberately rejects.
  mmltk::frameworks::reflection::visit_materialized_members<Value>([&]<class Declaration>(
                                                                       const auto&) {
    const auto& field = value.*Declaration::pointer;
    /// Selects raw floating-point bytes or reflected serialization by underlying field type.
    using Field = std::remove_cvref_t<decltype(field)>;
    mmltk::common::io::Sha256Digest digest;
    if constexpr (std::is_floating_point_v<Field>)
      digest = mmltk::common::io::sha256_bytes(
          std::bit_cast<std::array<std::uint8_t, sizeof(Field)>>(field));
    else {
      if (!serialization::encode(field, bytes,
                                 {.max_bytes = serialization::reflected_maximum_cbor_bytes<Value>(),
                                  .max_items = std::numeric_limits<std::uint64_t>::max(),
                                  .max_depth = 32}))
        throw std::runtime_error("cannot encode training admission");
      digest = mmltk::common::io::sha256_bytes(
          {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
    }
    signature.Update(digest);
  });
  const auto digest = signature.Finish();
  distributed_agree(distributed, turn, digest);
}
}  // namespace

void agree_training_request(const DistributedContext& group, const TrainRequest& request) {
  if (!group.enabled)
    return;
  auto common = request;
  // Ordered topology owns rank placement. Physical CPU budgets may differ and
  // never enter the mathematical request signature.
  common.device_id = 0;
  common.distributed_rank = 0;
  common.numa_node = -1;
  common.cpu_affinity.clear();
  common.workers = 0;
  agree_training_value(group, "request", common);
}

void agree_training_grant(const DistributedContext& group, const TrainingBatchGrant& grant) {
  agree_training_value(group, "training-batch-grant", grant);
}

void agree_training_continuation(const DistributedContext& group,
                                 const detail::TrainingContinuationValues& value) {
  agree_training_value(group, "continuation", value);
}

void agree_model_inventory(const DistributedContext& distributed, const NativeRfDetrModel& model,
                           std::string_view turn) {
  if (!distributed.enabled)
    return;
  std::ostringstream signature;
  model_tensors(model).visit(
      [&](ModelTensorKind, const std::string& name, const torch::Tensor& value) {
        signature << name << ':' << value.sizes() << ':' << value.strides() << ':'
                  << value.scalar_type() << ':' << value.requires_grad() << ';';
      });
  const auto bytes = signature.str();
  distributed_agree(distributed, turn,
                    {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
}

TrainingPrecision agree_training_precision(const DistributedContext& distributed, int device,
                                           ComputePrecision precision, bool fused) {
  const auto* properties = at::cuda::getDeviceProperties(tc::checked_device_index(device));
  auto capabilities =
      torch::tensor({properties->major >= 8 ? 1 : 0, properties->major >= 7 ? 1 : 0},
                    torch::TensorOptions().dtype(torch::kInt32).device(tc::cuda_device(device)));
  distributed_all_reduce_tensor(distributed, capabilities);
  const auto common = capabilities.to(torch::kCPU);
  const auto* caps = common.const_data_ptr<std::int32_t>();
  if (!precision_supported(precision, caps[0] == distributed.world_size   ? 8
                                      : caps[1] == distributed.world_size ? 7
                                                                          : 0))
    throw std::invalid_argument(
        "Selected training precision is unsupported by one or more selected CUDA devices");
  return {precision_scalar(precision), fused && caps[0] == distributed.world_size};
}

void agree_training_topology(const DistributedContext& distributed, int device) {
  if (!distributed.enabled)
    return;
#if defined(USE_C10D_NCCL)
  auto& transport = *distributed.transport_;
  CommunicationDeadlines::Scope admitting(transport.deadlines.get());
  auto& session = gpu::DeviceDmaSession::Application();
  const auto& membership = transport.members;
  const auto& role = transport.role.value();
  const auto& local = membership.at(distributed.rank);
  if (local.local_rank != role.local_rank() || local.rank != distributed.rank ||
      local.world_size != distributed.world_size)
    throw std::runtime_error("distributed training worker membership changed");
  auto* selected = session.Find(device);
  const bool strict = role.transport() != TrainingTransport::Ordinary;
  if (!selected || (strict && selected->Recheck().state != gpu::DmaState::CheckPending) ||
      !selected->available() || selected->capability().identity.gpu_uuid != local.gpu_uuid ||
      local.device_id != device)
    throw std::runtime_error(
        strict
            ? "distributed publication requires the verified GPU DMA exporter and live worker UUID"
            : "ordinary training lost its selected CUDA UUID");
  /// Encodes bounded physical worker evidence for rendezvous verification.
  namespace serial = frameworks::serialization;
  constexpr serial::wire::Limits admission_limits{
    .max_bytes = 4096, .max_items = 64, .max_depth = 8};
  const auto record = [&](const TrainingWorker& member, int pid) {
    auto* pool = session.Find(member.device_id);
    if (!pool || !pool->available() || pool->capability().identity.gpu_uuid != member.gpu_uuid)
      throw std::runtime_error("training peer physical GPU changed");
    const auto& backing = pool->backing();
    return detail::WorkerAdmission{member, pid, backing.epoch, backing.inode, role.transport()};
  };
  const auto key = [](int rank) {
    return "training/device/" + std::to_string(rank);
  };
  serial::wire::ByteBuffer encoded;
  if (!serial::encode(record(local, ::getpid()), encoded, admission_limits))
    throw std::runtime_error("worker admission exceeds canonical bounds");
  const auto* begin = reinterpret_cast<const std::uint8_t*>(encoded.data());
  transport.store->set(key(local.rank), std::vector<std::uint8_t>(begin, begin + encoded.size()));
  std::set<int> processes;
  for (const auto& member : membership) {
    const auto peer = transport.store->get(key(member.rank));
    const auto decoded = serial::decode<detail::WorkerAdmission>(
        {std::span(reinterpret_cast<const std::byte*>(peer.data()), peer.size()), {}},
        admission_limits);
    if (!decoded || decoded->pid <= 0 || !processes.insert(decoded->pid).second ||
        *decoded != record(member, decoded->pid))
      throw std::runtime_error("inconsistent distributed training worker identity or backing");
  }
  if (!strict)
    return;
  if (role.local_exchange())
    transport.local = std::make_unique<detail::TrainingCardExchange>(
        device, role.communicator().has_value(), session.TakeLocalChannel(), *transport.timeout,
        [&distributed](std::exception_ptr cause) noexcept {
          distributed_abort(distributed, cause);
        });
  // First admission in these actual processes checks both stages, including
  // guard words, unaligned byte broadcasts, scratch reuse and the final ack.
  const auto options = torch::TensorOptions().device(tc::cuda_device(device));
  for (const auto type :
       {at::kByte, at::kInt, at::kLong, at::kFloat, at::kDouble, at::kHalf, at::kBFloat16}) {
    const bool bytes = type == at::kByte;
    const std::int64_t length = bytes ? (8LL << 20) + 3 : 257;
    auto guarded = torch::full({length + 2}, 73, options.dtype(type));
    auto payload = guarded.narrow(0, 1, length);
    for (int epoch = 1; epoch <= 2; ++epoch) {
      payload.fill_(distributed.rank + epoch);
      TrainingCollectiveWork work(device);
      work.join(bytes ? work.broadcast(distributed, payload)
                      : work.all_reduce(distributed, payload));
      work.settle();
      const int expected = bytes ? epoch
                                 : distributed.world_size * epoch +
                                       distributed.world_size * (distributed.world_size - 1) / 2;
      if (!payload.eq(expected).all().item<bool>() || guarded[0].item<int>() != 73 ||
          guarded[length + 1].item<int>() != 73)
        throw std::runtime_error("distributed publication guard or epoch mismatch");
    }
  }
  distributed_barrier(distributed);
#else
  (void)device;
  throw std::runtime_error("distributed training requires NCCL");
#endif
}

void broadcast_training_tensors(const DistributedContext& group,
                                const std::vector<torch::Tensor>& tensors,
                                std::size_t bucket_bytes) {
  if (!group.enabled || tensors.empty())
    return;
  if (!bucket_bytes)
    throw std::invalid_argument("broadcast bucket capacity must be positive");
  torch::NoGradGuard no_grad;
  const auto [buckets, limits] = c10d::compute_bucket_assignment_by_size(tensors, {bucket_bytes});

  /// Retains one of two alternating flattened broadcast workspaces through copy-back.
  struct Buffer final {
    /// Binds one reusable broadcast operation to the selected device.
    explicit Buffer(int device) : work(device) {}

    /// Fences the flattened broadcast and its destination writes.
    TrainingCollectiveWork work;
    /// Independent reusable flattened allocation, cloned when flattening would alias a single model
    /// tensor.
    torch::Tensor storage;
    /// Active prefix of storage sized for the current bucket.
    torch::Tensor flat;
    /// Original model tensor handles requiring root values.
    std::vector<torch::Tensor> items;
    /// Shape-preserving aliases into the current flat buffer.
    std::vector<torch::Tensor> views;
    /// Marks a buffer occupied before the possibly throwing submission.
    bool pending = false;

    /// Joins a pending broadcast, copies nonempty views into their destinations and settles before
    /// reuse.
    void finish() {
      if (!pending)
        return;
      work.join(0);
      for (std::size_t i = 0; i < items.size(); ++i)
        if (views[i].numel())
          items[i].copy_(views[i], true);
      work.settle();
      pending = false;
    }
  };

  std::array<Buffer, 2> buffers{Buffer(group.device_id), Buffer(group.device_id)};
  std::size_t next = 0;
  for (const auto& bucket : buckets) {
    auto& buffer = buffers[next++ % buffers.size()];
    buffer.finish();
    buffer.items.clear();
    buffer.items.reserve(bucket.size());
    std::int64_t elements = 0;
    for (auto index : bucket) {
      buffer.items.push_back(tensors[index]);
      elements += tensors[index].numel();
    }
    buffer.work.retain(buffer.items);
    // Flatten once per required allocation; subsequent compatible buckets reuse
    // the allocation through Torch's unflattened structural views.
    if (!buffer.storage.defined() ||
        buffer.storage.scalar_type() != buffer.items.front().scalar_type() ||
        buffer.storage.numel() < elements) {
      buffer.storage = torch::utils::flatten_dense_tensors(buffer.items);
      // Torch's single contiguous input fast path aliases that model tensor.
      // Reusable scratch must have its own allocation before a later bucket fills it.
      if (buffer.items.size() == 1 && buffer.items.front().is_contiguous())
        buffer.storage = buffer.storage.clone();
      buffer.flat = buffer.storage;
      buffer.views = torch::utils::unflatten_dense_tensors(buffer.flat, buffer.items);
    } else {
      buffer.flat = buffer.storage.narrow(0, 0, elements);
      buffer.views = torch::utils::unflatten_dense_tensors(buffer.flat, buffer.items);
      for (std::size_t i = 0; i < buffer.items.size(); ++i)
        buffer.views[i].copy_(buffer.items[i], true);
    }
    // Mark the application slot pending before a potentially throwing submission.
    buffer.pending = true;
    static_cast<void>(buffer.work.broadcast(group, buffer.flat));
  }
  for (auto& buffer : buffers)
    buffer.finish();
}

void broadcast_training_model(const DistributedContext& group, NativeRfDetrModel& model) {
  torch::NoGradGuard no_grad;
  const auto inventory = model_tensors(model);
  auto invalid =
      torch::zeros({}, inventory.parameters.begin()->value().options().dtype(torch::kInt32));
  std::vector<torch::Tensor> tensors;
  tensors.reserve(inventory.size());
  inventory.visit([&](ModelTensorKind, const std::string&, const torch::Tensor& value) {
    tensors.push_back(value);
    if (value.is_floating_point())
      invalid.add_(torch::isfinite(value).all().logical_not().to(torch::kInt32));
  });
  distributed_all_reduce_tensor(group, invalid);
  if (invalid.item<std::int32_t>() != 0)
    throw std::runtime_error("nonfinite initialized training model state on a selected rank");
  broadcast_training_tensors(group, tensors);
}
}  // namespace mmltk::backend::models::rfdetr
