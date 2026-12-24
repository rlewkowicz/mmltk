#include "detail/training_distributed.h"
#include "detail/training_card_exchange.h"
#include "detail/training_collective.h"
#include "detail/training_publication_timing.h"
#include "training_partition.h"
#include <sys/socket.h>
#include <atomic>
#include <condition_variable>
#include <thread>
#include <functional>
#include <mutex>
#include <set>
#include <stop_token>
#include <system_error>
#include <cerrno>
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include <unistd.h>
#include <charconv>
#include <format>
#include <cstdlib>
#include "detail/training_continuation.h"
#include "src/backend/models/rfdetr/core/model.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "src/common/io/file_digest.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/serialization/reflected_cbor.h"
#include "src/backend/models/rfdetr/contract/training_artifacts.h"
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
#include "src/pch_std.h"
namespace mmltk::backend::models::rfdetr {
namespace tc = mmltk::backend::ml::cuda;
namespace gpu = mmltk::frameworks::gpu;
namespace {
namespace serial = frameworks::serialization;
constexpr serial::wire::Limits failure_limits{.max_bytes = 68U * 1024U, .max_items = 32, .max_depth = 8};
std::vector<std::uint8_t> encode_failure(const TrainingFailure& cause) {
 serial::wire::ByteBuffer encoded;
 if (!serial::encode(cause, encoded, failure_limits)) throw std::runtime_error("training failure exceeds canonical bounds");
 const auto* begin = reinterpret_cast<const std::uint8_t*>(encoded.data());
 return {begin, begin + encoded.size()};
}
TrainingFailure decode_failure(std::span<const std::uint8_t> bytes) {
 const auto decoded = serial::decode<TrainingFailure>({std::as_bytes(bytes), {}}, failure_limits);
 if (!decoded) throw std::runtime_error("invalid distributed training first cause");
 return *decoded;
}
// One bounded attempt. There is no blocking fallback on the rank's exit
// path. The launcher always retains independent process and release status.
void send_failure(int descriptor, const std::vector<std::uint8_t>& wire) noexcept {
 if (descriptor >= 0) (void)::send(descriptor, wire.data(), wire.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
}
// One supervisor per rank. Only armed obligations have a deadline. A slot
// stays allocated until its CUDA stream has passed the release callback or
// its complete owner enters terminal custody.
class CommunicationDeadlines final {
 using Clock = std::chrono::steady_clock;
 struct Expiry final {
  std::vector<std::uint8_t> timeout, lost;
  explicit Expiry(const std::string& session = {}, std::uint64_t model = 0)
      : timeout(encode_failure({session, model, 1, "training publication or retirement timed out"})), lost(encode_failure({session, model, 1, "training parent control lost"})) {}
 };

public:
 void SetOrigin(const std::string& session, std::uint64_t model) {
  Expiry next(session, model);
  std::lock_guard lock(mutex_);
  std::swap(next, expiry_);
 }
 void RememberClaim(std::vector<std::uint8_t> wire) {
  std::lock_guard lock(mutex_);
  if (claim_.empty()) claim_.swap(wire);
 }
 struct Pending final {
  CommunicationDeadlines* owner{};
  Pending* next{};
  Pending* previous{};
  Clock::time_point deadline{};
  void arm(CommunicationDeadlines* active) {
   if (!active) return;
   owner = active;
   std::lock_guard lock(owner->mutex_);
   deadline = Clock::now() + owner->limit_;
   previous = owner->last_;
   if (previous)
    previous->next = this;
   else
    owner->first_ = this;
   owner->last_ = this;
   if (!previous) owner->changed_.notify_one();
  }
  void release() noexcept {
   if (!owner) return;
   std::lock_guard lock(owner->mutex_);
   if (previous)
    previous->next = next;
   else
    owner->first_ = next;
   if (next)
    next->previous = previous;
   else
    owner->last_ = previous;
   if (!previous) owner->changed_.notify_one();
   owner = nullptr;
   next = previous = nullptr;
  }
  static void complete(void* pending) noexcept { static_cast<Pending*>(pending)->release(); }
 };
 struct Scope final {
  Pending pending;
  explicit Scope(CommunicationDeadlines* deadlines) { pending.arm(deadlines); }
  ~Scope() { pending.release(); }
  Scope(const Scope&) = delete;
 };
 CommunicationDeadlines(std::chrono::milliseconds limit, std::stop_token parent, int relay, std::atomic<bool>& reported)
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
        if (stop.stop_requested()) return;
        // The rendezvous, model owner, allocators or error streams can be the
        // stalled resource. All bytes are ready before entering the obligation.
        if (!reported.exchange(true)) send_failure(relay, !claim_.empty() ? claim_ : (parent.stop_requested() ? expiry_.lost : expiry_.timeout));
        ::_exit(124);
       }) {}

private:
 std::mutex mutex_;
 std::condition_variable changed_;
 Pending* first_{};
 Pending* last_{};
 std::chrono::milliseconds limit_;
 Expiry expiry_;
 std::vector<std::uint8_t> claim_;
 std::jthread supervisor_;
};
}  // namespace
void relay_training_failure(int descriptor, const TrainingFailure& cause) noexcept {
 if (descriptor < 0) return;
 try {
  send_failure(descriptor, encode_failure(cause));
 } catch (...) {}
}
std::optional<TrainingFailure> receive_training_failure(int descriptor) {
 std::array<std::uint8_t, failure_limits.max_bytes> bytes{};
 ssize_t received;
 do { received = ::recv(descriptor, bytes.data(), bytes.size(), MSG_TRUNC | MSG_DONTWAIT); } while (received < 0 && errno == EINTR);
 if (!received || (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) return {};
 if (received < 0 || static_cast<std::size_t>(received) > bytes.size()) throw std::runtime_error("invalid rank failure packet");
 return decode_failure(std::span(bytes).first(static_cast<std::size_t>(received)));
}
struct DistributedContext::Transport final {
 c10::intrusive_ptr<c10d::Store> store;
 c10::intrusive_ptr<c10d::Backend> backend;
 std::optional<std::chrono::milliseconds> timeout;
 std::unique_ptr<detail::TrainingCardExchange> local;
 std::vector<TrainingWorker> members;
 std::optional<TrainingWorkerRole> role;
 std::atomic<bool> aborted{false};
 std::atomic<bool> shutdown{false};
 std::mutex origin_mutex;
 std::string session;
 std::uint64_t model{};
 int relay = -1;
 std::atomic<bool> reported{};
 std::unique_ptr<CommunicationDeadlines> deadlines;
 TrainingFailure origin(std::string_view reason) {
  std::lock_guard lock(origin_mutex);
  return {session, model, 1, std::string(reason.substr(0, 65536))};
 }
 TrainingFailure claim(const TrainingFailure& cause) {
  CommunicationDeadlines::Scope claiming(deadlines.get());
  auto retained = cause;
  if (store) try {
    const auto wire = encode_failure(cause);
    if (deadlines) deadlines->RememberClaim(wire);
    retained = decode_failure(store->compareSet("training/session-first-cause", {}, wire));
   } catch (...) {
    // Loss of the rendezvous must not replace the originating local failure.
   }
  if (!reported.load()) {
   const auto wire = encode_failure(retained);
   if (!reported.exchange(true)) send_failure(relay, wire);
  }
  return retained;
 }
};
void DistributedContext::SetOrigin(std::string_view session, std::uint64_t model) const {
 if (!transport_) return;
 std::lock_guard lock(transport_->origin_mutex);
 if (transport_->session == session && transport_->model == model) return;
 transport_->session = session;
 transport_->model = model;
 if (transport_->deadlines) transport_->deadlines->SetOrigin(transport_->session, model);
}
DistributedContext::DistributedContext() = default;
DistributedContext::~DistributedContext() = default;
DistributedContext::DistributedContext(const DistributedContext&) = default;
DistributedContext& DistributedContext::operator=(const DistributedContext&) = default;
DistributedContext::DistributedContext(DistributedContext&&) noexcept = default;
DistributedContext& DistributedContext::operator=(DistributedContext&&) noexcept = default;
DistributedContext DistributedContext::from_backend(int rank, int world, int device, c10::intrusive_ptr<c10d::Backend> backend) {
 DistributedContext result;
 result.enabled = true;
 result.rank = rank;
 result.world_size = world;
 result.device_id = device;
 result.transport_ = std::make_shared<Transport>();
 result.transport_->backend = std::move(backend);
 return result;
}
c10::intrusive_ptr<c10d::Backend> DistributedContext::backend() const { return transport_->backend; }
c10::intrusive_ptr<c10d::Store> DistributedContext::store() const { return transport_->store; }
DistributedContext make_distributed_context(const TrainRequest& request, std::optional<std::chrono::milliseconds> timeout) {
 const int device = request.device_id, rank = request.distributed_rank, world = request.distributed_world_size;
 if (!request.distributed_worker) {
  DistributedContext result;
  result.device_id = device;
  return result;
 }
 validate_train_placement(request);
 if (request.distributed_store_path.empty() || request.worker_plan.empty()) throw std::runtime_error("distributed training worker requires its materialized launch and store");
#if defined(USE_C10D_NCCL)
 tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
 const bool native = request.transport == TrainingTransport::NativeMultiRank;
 if (!gpu::DeviceDmaSession::Application().borrowed()) throw std::runtime_error("distributed worker requires an authenticated parent DMA session");
 const auto require_setting = [](const char* name, std::string_view expected) {
  const char* value = std::getenv(name);
  if (!value || expected != value) throw std::runtime_error(std::string("unqualified distributed setting ") + name);
 };
 if (request.transport == TrainingTransport::Ordinary) {
  require_setting("NCCL_VRAMSHARE_TRANSPORT", "0");
  if (std::getenv("NCCL_VRAMSHARE_DISTRIBUTED")) throw std::runtime_error("strict protocol leaked into ordinary training");
 } else {
  require_setting("NCCL_VRAMSHARE_DISTRIBUTED", "1");
  require_setting("NCCL_MULTI_RANK_GPU_ENABLE", native ? "1" : "0");
  require_setting("NCCL_VRAMSHARE_WRITE_ONLY_CE", request.transport == TrainingTransport::VulkanTransfer ? "1" : "0");
  require_setting("NCCL_VRAMSHARE_WRITE_ONLY_DIRECT", request.transport == TrainingTransport::VulkanTransfer ? "0" : "1");
 }
 const auto deadline = timeout.value_or(c10d::kProcessGroupNCCLDefaultTimeout);
 auto result = DistributedContext::from_backend(rank, world, device, {});
 auto& transport = *result.transport_;
 transport.timeout = deadline;
 transport.members = request.worker_plan;
 const auto& role = transport.role.emplace(request, rank);
 auto& owner = gpu::DeviceDmaSession::Application();
 transport.relay = owner.result_descriptor();
 transport.deadlines = std::make_unique<CommunicationDeadlines>(deadline, owner.parent_loss(), transport.relay, transport.reported);
 CommunicationDeadlines::Scope admission(transport.deadlines.get());
 // The full world rendezvous owns identities and first cause. Local
 // exchanges send only their ordered representatives into the NCCL group.
 try {
  transport.store = c10::make_intrusive<c10d::FileStore>(request.distributed_store_path.string(), world);
  transport.store->setTimeout(deadline);
  if (const auto communicator = role.communicator()) {
   auto options = c10::make_intrusive<c10d::ProcessGroupNCCL::Options>();
   options->timeout = deadline;
   auto backend = c10::make_intrusive<c10d::ProcessGroupNCCL>(transport.store, communicator->rank, communicator->size, std::move(options));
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
 throw std::runtime_error("distributed RF-DETR training requires a LibTorch build with NCCL/c10d enabled");
#endif
}
void distributed_abort(const DistributedContext& group, std::exception_ptr cause) noexcept {
 if (!group.transport_) return;
 auto& transport = *group.transport_;
 CommunicationDeadlines::Scope aborting(transport.deadlines.get());
 if (cause && !transport.reported) try {
   try {
    std::rethrow_exception(cause);
   } catch (const std::exception& error) { transport.claim(transport.origin(error.what())); } catch (...) {
    transport.claim(transport.origin("unknown training communication failure"));
   }
  } catch (...) {}
 if (!transport.aborted.exchange(true)) {
  if (group.transport_->local) group.transport_->local->Abort();
  if (group.transport_->backend) try {
    group.transport_->backend->abort();
   } catch (...) {}
 }
}
TrainingFailure claim_training_failure(const DistributedContext& group, const TrainingFailure& cause) {
 if (!group.enabled || !group.transport_) return cause;
 return group.transport_->claim(cause);
}
void distributed_shutdown(const DistributedContext& group) {
 if (group.transport_ && !group.transport_->shutdown.exchange(true)) {
  CommunicationDeadlines::Scope draining(group.transport_->deadlines.get());
  try {
   if (group.transport_->local) group.transport_->local->Shutdown();
   if (group.transport_->backend) group.transport_->backend->shutdown();
  } catch (...) {
   distributed_abort(group);
   throw;
  }
 }
}
struct TrainingCollectiveWork::Owner final {
 struct Slot final {
  DistributedContext group;
  std::vector<torch::Tensor> tensors;
  c10::intrusive_ptr<c10d::Work> work;
  at::cuda::CUDAEvent input, output;
  CommunicationDeadlines::Pending publication;
  bool submitted = false, joined = false;
  Slot() { tensors.reserve(1); }
 };
 struct State final {
  State(int device_id, std::size_t capacity) : device(device_id), stream(tc::getCurrentCUDAStream(tc::checked_device_index(device_id))), slots(capacity) {}
  int device;
  tc::TorchCudaStream stream;
  // Keep telemetry off the Torch pool. A producer or the accumulation
  // stream could otherwise borrow the same stream and inherit these waits.
  cudaStream_t observation{};
  ~State() {
   if (observation) (void)cudaStreamDestroy(observation);
  }
  std::vector<Slot> slots;
  std::size_t used = 0;
  std::vector<torch::Tensor> retained;
  at::cuda::CUDAEvent completed;
  cudaError_t failure = cudaSuccess;
  bool completion_recorded = false;
 };
 Owner(int device, std::size_t capacity) : state(std::make_shared<State>(device, capacity)) {
  if (!capacity) throw std::invalid_argument("collective slot capacity must be positive");
 }
 gpu::TerminalCudaRetirementOwner retirement{1U};
 gpu::TerminalCudaRetirementLease terminal = gpu::ReserveTerminalCudaLease(retirement);
 std::shared_ptr<State> state;
};
TrainingCollectiveWork::TrainingCollectiveWork(int device, std::size_t capacity) : owner_(std::make_unique<Owner>(device, capacity)) {}
TrainingCollectiveWork::~TrainingCollectiveWork() {
 if (owner_ && retire() != cudaSuccess) std::move(owner_->terminal).Install(gpu::TerminalCudaCustody::Share(std::move(owner_->state)), cudaErrorUnknown);
}
TrainingCollectiveWork::TrainingCollectiveWork(TrainingCollectiveWork&&) noexcept = default;
TrainingCollectiveWork& TrainingCollectiveWork::operator=(TrainingCollectiveWork&& other) noexcept {
 if (this != &other) {
  TrainingCollectiveWork previous(std::move(*this));
  owner_ = std::move(other.owner_);
 }
 return *this;
}
std::size_t TrainingCollectiveWork::submit(const DistributedContext& group, const torch::Tensor& tensor, detail::TrainingCollective operation, detail::TrainingPublicationTiming* timing) {
 using Kind = detail::TrainingCollective::Kind;
 if (operation.kind() == Kind::HierarchicalMoments) {
  if (!group.enabled || !group.transport_ || !group.transport_->local) throw std::invalid_argument("invalid hierarchical BatchNorm contribution");
  detail::HierarchicalMomentRows::require(tensor);
 }
 auto& state = *owner_->state;
 if (state.failure != cudaSuccess) throw std::runtime_error("training collective owner cannot admit unsettled failure");
 if (state.used == state.slots.size()) throw std::logic_error("training collective capacity exhausted before settlement");
 if (!tensor.is_cuda() || tensor.device().index() != state.device) throw std::invalid_argument("training collective requires its selected CUDA device");
 if (group.enabled && group.device_id != state.device) throw std::invalid_argument("training collective transport uses a different CUDA device");
 if (group.enabled && (!group.transport_ || (!group.transport_->backend && !group.transport_->local) || group.transport_->aborted || group.transport_->shutdown))
  throw std::runtime_error("training collective transport is unavailable");
 if (operation.kind() == Kind::CardSum && (!group.enabled || !group.transport_->local)) throw std::invalid_argument("BatchNorm card sum requires local transport");
 if (group.enabled && operation.kind() != Kind::Broadcast && (tensor.scalar_type() == at::kByte || tensor.scalar_type() == at::kChar || tensor.scalar_type() == at::kBool))
  throw std::invalid_argument("8-bit reductions are outside the qualified training profile");
 const auto stream = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
 if (state.used && stream != state.stream) throw std::logic_error("collective operation changed its launch stream before settlement");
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
   group.transport_->local->Submit(slot.tensors, operation, group.transport_->backend.get(), slot.work, slot.input, slot.output, CommunicationDeadlines::Pending::complete, &slot.publication, timing);
   return index;
  }
  if (timing) {
   // Serialize only observation events. The ordinary launch stream is free
   // to submit later ready buckets before this publication completes.
   timing->recorded = false;
   try {
    if (state.observation || cudaStreamCreateWithFlags(&state.observation, cudaStreamNonBlocking) == cudaSuccess) {
     const auto observer = tc::getStreamFromExternal(state.observation, tc::checked_device_index(state.device));
     slot.input.record(stream);
     slot.input.block(observer);
     timing->start(observer);
    }
   } catch (...) { timing->recorded = false; }
  }
  if (operation.kind() == Kind::Sum)
   slot.work = group.transport_->backend->allreduce(slot.tensors);
  else {
   c10d::BroadcastOptions options;
   options.rootRank = 0;
   options.rootTensor = 0;
   slot.work = group.transport_->backend->broadcast(slot.tensors, options);
  }
  if (!slot.work) throw std::runtime_error("training collective returned no Work handle");
  if (timing && timing->recorded) {
   try {
    const auto observer = tc::getStreamFromExternal(state.observation, tc::checked_device_index(state.device));
    tc::TorchCudaStreamGuard guard(observer);
    if (slot.work->wait())
     timing->finish(observer);
    else
     timing->recorded = false;
   } catch (...) { timing->recorded = false; }
  }
 } catch (...) {
  state.failure = cudaErrorUnknown;
  distributed_abort(group);
  throw;
 }
 return index;
}
std::size_t TrainingCollectiveWork::all_reduce(const DistributedContext& group, const torch::Tensor& tensor, detail::TrainingPublicationTiming* timing) {
 return submit(group, tensor, detail::TrainingCollective::sum(), timing);
}
std::size_t TrainingCollectiveWork::hierarchical_moments(const DistributedContext& group, const torch::Tensor& packet, int card) {
 return submit(group, packet, detail::TrainingCollective::moments(card));
}
std::size_t TrainingCollectiveWork::card_sum(const DistributedContext& group, const torch::Tensor& tensor) { return submit(group, tensor, detail::TrainingCollective::card_sum()); }
std::size_t TrainingCollectiveWork::broadcast(const DistributedContext& group, const torch::Tensor& tensor) { return submit(group, tensor, detail::TrainingCollective::broadcast()); }
void TrainingCollectiveWork::retain(std::span<const torch::Tensor> tensors) {
 auto& state = *owner_->state;
 if (state.used || state.completion_recorded || state.failure != cudaSuccess) throw std::logic_error("collective storage must be retained before submission");
 state.stream = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
 state.retained.assign(tensors.begin(), tensors.end());
}
void TrainingCollectiveWork::join(std::size_t index) {
 auto& state = *owner_->state;
 if (index >= state.used) throw std::logic_error("training collective join outside submitted slots");
 auto& slot = state.slots[index];
 if (slot.joined) return;
 try {
  tc::TorchCudaStreamGuard guard(state.stream);
  CommunicationDeadlines::Scope joining(slot.group.transport_->deadlines.get());
  if (slot.group.transport_->aborted) throw std::runtime_error("training collective was aborted before its stream join");
  if (slot.group.transport_->local)
   slot.output.block(state.stream);
  else if (!slot.work || !slot.work->wait())
   throw std::runtime_error("training collective wait returned false");
  if (slot.group.transport_->aborted) throw std::runtime_error("training collective was aborted during its stream join");
  slot.joined = true;
 } catch (...) {
  state.failure = cudaErrorUnknown;
  distributed_abort(slot.group);
  throw;
 }
}
bool TrainingCollectiveWork::uncertain() const noexcept {
 if (!owner_) return false;
 const auto& state = *owner_->state;
 if (state.failure != cudaSuccess) return true;
 for (std::size_t i = 0; i < state.used; ++i) {
  const auto& slot = state.slots[i];
  if (slot.submitted && (!slot.joined || slot.group.transport_->aborted)) return true;
 }
 return false;
}
void TrainingCollectiveWork::record_completion() {
 auto& state = *owner_->state;
 if (uncertain()) throw std::runtime_error("training collective physical completion is unproved");
 if (!state.used && state.retained.empty()) state.stream = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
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
 if (!state.completion_recorded) throw std::logic_error("training collective completion was not recorded");
 try {
  const auto current = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
  if (current != state.stream) state.completed.block(current);
 } catch (...) {
  state.failure = cudaErrorUnknown;
  throw;
 }
}
void TrainingCollectiveWork::settle() {
 auto& state = *owner_->state;
 if (uncertain()) throw std::runtime_error("training collective physical completion is unproved");
 // clear_completed can release the final group reference. Keep its deadline
 // owner alive through destruction of the pending settlement.
 const auto transport = state.used ? state.slots.front().group.transport_ : nullptr;
 CommunicationDeadlines::Scope settling(transport ? transport->deadlines.get() : nullptr);
 if (!state.completion_recorded) record_completion();
 try {
  tc::TorchCudaStreamGuard guard(state.stream);
  // join() only orders CUDA streams. A physical CPU settlement must let the
  // backend observe peer failure/timeout before waiting on its CUDA fence.
  for (std::size_t index = 0; index < state.used; ++index) {
   const auto& slot = state.slots[index];
   if (slot.work && !slot.work->wait(slot.group.transport_->timeout.value_or(std::chrono::milliseconds::max()))) throw std::runtime_error("training collective completion wait returned false");
  }
  state.completed.synchronize();
 } catch (...) {
  state.failure = cudaErrorUnknown;
  for (std::size_t index = 0; index < state.used; ++index) distributed_abort(state.slots[index].group);
  throw;
 }
 clear_completed();
}
bool TrainingCollectiveWork::release_completed() {
 auto& state = *owner_->state;
 if (uncertain()) throw std::runtime_error("training collective physical completion is unproved");
 if (!state.completion_recorded) throw std::logic_error("training collective completion was not recorded");
 try {
  if (!state.completed.query()) return false;
 } catch (...) {
  state.failure = cudaErrorUnknown;
  throw;
 }
 clear_completed();
 return true;
}
void TrainingCollectiveWork::clear_completed() {
 auto& state = *owner_->state;
 for (std::size_t i = 0; i < state.used; ++i) {
  auto& slot = state.slots[i];
  slot.work.reset();
  slot.tensors.clear();
  slot.group = {};
  slot.submitted = slot.joined = false;
 }
 state.used = 0;
 state.retained.clear();
 state.completion_recorded = false;
}
cudaError_t TrainingCollectiveWork::retire() noexcept {
 if (!owner_) return cudaSuccess;
 const auto& state = *owner_->state;
 if (!state.used && state.retained.empty() && !state.completion_recorded && state.failure == cudaSuccess) return cudaSuccess;
 try {
  settle();
  return cudaSuccess;
 } catch (...) { return cudaErrorUnknown; }
}
void distributed_all_reduce_tensor(const DistributedContext& group, const torch::Tensor& tensor) {
 if (!group.enabled) return;
 TrainingCollectiveWork work(group.device_id);
 work.join(work.all_reduce(group, tensor));
 work.settle();
}
void distributed_barrier(const DistributedContext& group) {
 if (!group.enabled) return;
 // NCCL's barrier is itself an all-reduce. Own its scalar explicitly so even
 // a throwing backend submission cannot hide the barrier's device allocation.
 auto value = torch::zeros({1}, torch::TensorOptions().device(tc::cuda_device(group.device_id)).dtype(torch::kInt32));
 distributed_all_reduce_tensor(group, value);
}
void distributed_agree(const DistributedContext& group, std::string_view turn, std::span<const std::uint8_t> signature) {
 if (!group.enabled) return;
 const auto digest = mmltk::common::io::sha256_bytes(signature);
 auto host = torch::empty({static_cast<std::int64_t>(digest.size())}, torch::TensorOptions().dtype(torch::kUInt8));
 std::memcpy(host.data_ptr(), digest.data(), digest.size());
 auto local = host.to(tc::cuda_device(group.device_id));
 auto reference = local.clone();
 TrainingCollectiveWork work(group.device_id, 2);
 work.join(work.broadcast(group, reference));
 auto differs = local.ne(reference).any().to(torch::kInt32);
 work.join(work.all_reduce(group, differs));
 work.settle();
 if (differs.item<std::int32_t>()) throw std::runtime_error("distributed training admission differs at " + std::string(turn));
}
void agree_training_text(const DistributedContext& group, std::string_view turn, std::string_view value) {
 distributed_agree(group, turn, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
}
namespace {
template <class Value>
void agree_training_value(const DistributedContext& distributed, std::string_view turn, const Value& value) {
 if (!distributed.enabled) return;
 namespace serialization = mmltk::frameworks::serialization;
 serialization::wire::ByteBuffer bytes;
 mmltk::common::io::Sha256Hasher signature;
 // Project canonical fields, including inherited request fields. Archive
 // scalar doubles preserve IEEE identity: an unset best metric is -infinity,
 // which the nested finite-value CBOR representation deliberately rejects.
 mmltk::frameworks::reflection::visit_materialized_members<Value>([&]<class Declaration>(const auto&) {
  const auto& field = value.*Declaration::pointer;
  using Field = std::remove_cvref_t<decltype(field)>;
  mmltk::common::io::Sha256Digest digest;
  if constexpr (std::is_floating_point_v<Field>)
   digest = mmltk::common::io::sha256_bytes(std::bit_cast<std::array<std::uint8_t, sizeof(Field)>>(field));
  else {
   if (!serialization::encode(field, bytes, {.max_bytes = serialization::reflected_maximum_cbor_bytes<Value>(), .max_items = std::numeric_limits<std::uint64_t>::max(), .max_depth = 32}))
    throw std::runtime_error("cannot encode training admission");
   digest = mmltk::common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
  }
  signature.Update(digest);
 });
 const auto digest = signature.Finish();
 distributed_agree(distributed, turn, digest);
}
}  // namespace
void agree_training_request(const DistributedContext& group, const TrainRequest& request) {
 if (!group.enabled) return;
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
void agree_training_grant(const DistributedContext& group, const TrainingBatchGrant& grant) { agree_training_value(group, "training-batch-grant", grant); }
void agree_training_continuation(const DistributedContext& group, const detail::TrainingContinuationValues& value) { agree_training_value(group, "continuation", value); }
void agree_model_inventory(const DistributedContext& distributed, const NativeRfDetrModel& model, std::string_view turn) {
 if (!distributed.enabled) return;
 std::ostringstream signature;
 const auto append = [&](const auto& items) {
  for (const auto& item : items)
   signature << item.key() << ':' << item.value().sizes() << ':' << item.value().strides() << ':' << item.value().scalar_type() << ':' << item.value().requires_grad() << ';';
 };
 append(model.named_parameters(true));
 append(model.named_buffers(true));
 const auto bytes = signature.str();
 distributed_agree(distributed, turn, {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
}
TrainingPrecision agree_training_precision(const DistributedContext& distributed, int device, ComputePrecision precision, bool fused) {
 const auto* properties = at::cuda::getDeviceProperties(tc::checked_device_index(device));
 auto capabilities = torch::tensor({properties->major >= 8 ? 1 : 0, properties->major >= 7 ? 1 : 0}, torch::TensorOptions().dtype(torch::kInt32).device(tc::cuda_device(device)));
 distributed_all_reduce_tensor(distributed, capabilities);
 const auto common = capabilities.to(torch::kCPU);
 const auto* caps = common.const_data_ptr<std::int32_t>();
 if (!precision_supported(precision, caps[0] == distributed.world_size ? 8 : caps[1] == distributed.world_size ? 7 : 0))
  throw std::invalid_argument("Selected training precision is unsupported by one or more selected CUDA devices");
 const auto dtype = precision == ComputePrecision::Float32 ? at::kFloat : precision == ComputePrecision::Float16 ? at::kHalf : at::kBFloat16;
 return {dtype, fused && caps[0] == distributed.world_size};
}
void agree_training_topology(const DistributedContext& distributed, int device) {
 if (!distributed.enabled) return;
#if defined(USE_C10D_NCCL)
 auto& transport = *distributed.transport_;
 CommunicationDeadlines::Scope admitting(transport.deadlines.get());
 auto& session = gpu::DeviceDmaSession::Application();
 const auto& membership = transport.members;
 const auto& role = transport.role.value();
 const auto& local = membership.at(distributed.rank);
 auto* selected = session.Find(device);
 const bool strict = role.transport() != TrainingTransport::Ordinary;
 if (!selected || (strict && selected->Recheck().state != gpu::DmaState::CheckPending) || !selected->available() || selected->capability().identity.gpu_uuid != local.gpu_uuid ||
     local.device_id != device)
  throw std::runtime_error(strict ? "distributed publication requires the verified GPU DMA exporter and live worker UUID" : "ordinary training lost its selected CUDA UUID");
 namespace serial = frameworks::serialization;
 constexpr serial::wire::Limits admission_limits{.max_bytes = 4096, .max_items = 64, .max_depth = 8};
 const auto record = [&](const TrainingWorker& member, int pid) {
  auto* pool = session.Find(member.device_id);
  if (!pool || !pool->available() || pool->capability().identity.gpu_uuid != member.gpu_uuid) throw std::runtime_error("training peer physical GPU changed");
  const auto& backing = pool->backing();
  return detail::WorkerAdmission{member, pid, backing.epoch, backing.inode, role.transport()};
 };
 const auto key = [](int rank) { return "training/device/" + std::to_string(rank); };
 serial::wire::ByteBuffer encoded;
 if (!serial::encode(record(local, ::getpid()), encoded, admission_limits)) throw std::runtime_error("worker admission exceeds canonical bounds");
 const auto* begin = reinterpret_cast<const std::uint8_t*>(encoded.data());
 transport.store->set(key(local.rank), std::vector<std::uint8_t>(begin, begin + encoded.size()));
 std::set<int> processes;
 for (const auto& member : membership) {
  const auto peer = transport.store->get(key(member.rank));
  const auto decoded = serial::decode<detail::WorkerAdmission>({std::span(reinterpret_cast<const std::byte*>(peer.data()), peer.size()), {}}, admission_limits);
  if (!decoded || decoded->pid <= 0 || !processes.insert(decoded->pid).second || *decoded != record(member, decoded->pid))
   throw std::runtime_error("inconsistent distributed training worker identity or backing");
 }
 if (!strict) return;
 if (role.local_exchange())
  transport.local = std::make_unique<detail::TrainingCardExchange>(
   device, role.communicator().has_value(), session.TakeLocalChannel(), *transport.timeout, [&distributed](std::exception_ptr cause) noexcept { distributed_abort(distributed, cause); });
 // First admission in these actual processes checks both stages, including
 // guard words, unaligned byte broadcasts, scratch reuse and the final ack.
 const auto options = torch::TensorOptions().device(tc::cuda_device(device));
 for (const auto type : {at::kByte, at::kInt, at::kLong, at::kFloat, at::kDouble, at::kHalf, at::kBFloat16}) {
  const bool bytes = type == at::kByte;
  const std::int64_t length = bytes ? (8LL << 20) + 3 : 257;
  auto guarded = torch::full({length + 2}, 73, options.dtype(type));
  auto payload = guarded.narrow(0, 1, length);
  for (int epoch = 1; epoch <= 2; ++epoch) {
   payload.fill_(distributed.rank + epoch);
   TrainingCollectiveWork work(device);
   work.join(bytes ? work.broadcast(distributed, payload) : work.all_reduce(distributed, payload));
   work.settle();
   const int expected = bytes ? epoch : distributed.world_size * epoch + distributed.world_size * (distributed.world_size - 1) / 2;
   if (!payload.eq(expected).all().item<bool>() || guarded[0].item<int>() != 73 || guarded[length + 1].item<int>() != 73) throw std::runtime_error("distributed publication guard or epoch mismatch");
  }
 }
 distributed_barrier(distributed);
#else
 (void)device;
 throw std::runtime_error("distributed training requires NCCL");
#endif
}
void broadcast_training_tensors(const DistributedContext& group, const std::vector<torch::Tensor>& tensors, std::size_t bucket_bytes) {
 if (!group.enabled || tensors.empty()) return;
 if (!bucket_bytes) throw std::invalid_argument("broadcast bucket capacity must be positive");
 torch::NoGradGuard no_grad;
 const auto [buckets, limits] = c10d::compute_bucket_assignment_by_size(tensors, {bucket_bytes});
 struct Buffer final {
  explicit Buffer(int device) : work(device) {}
  TrainingCollectiveWork work;
  torch::Tensor storage, flat;
  std::vector<torch::Tensor> items, views;
  bool pending = false;
  void finish() {
   if (!pending) return;
   work.join(0);
   for (std::size_t i = 0; i < items.size(); ++i)
    if (views[i].numel()) items[i].copy_(views[i], true);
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
  if (!buffer.storage.defined() || buffer.storage.scalar_type() != buffer.items.front().scalar_type() || buffer.storage.numel() < elements) {
   buffer.storage = torch::utils::flatten_dense_tensors(buffer.items);
   // Torch's single contiguous input fast path aliases that model tensor.
   // Reusable scratch must have its own allocation before a later bucket fills it.
   if (buffer.items.size() == 1 && buffer.items.front().is_contiguous()) buffer.storage = buffer.storage.clone();
   buffer.flat = buffer.storage;
   buffer.views = torch::utils::unflatten_dense_tensors(buffer.flat, buffer.items);
  } else {
   buffer.flat = buffer.storage.narrow(0, 0, elements);
   buffer.views = torch::utils::unflatten_dense_tensors(buffer.flat, buffer.items);
   for (std::size_t i = 0; i < buffer.items.size(); ++i) buffer.views[i].copy_(buffer.items[i], true);
  }
  // Mark the application slot pending before a potentially throwing submission.
  buffer.pending = true;
  static_cast<void>(buffer.work.broadcast(group, buffer.flat));
 }
 for (auto& buffer : buffers) buffer.finish();
}
void broadcast_training_model(const DistributedContext& group, NativeRfDetrModel& model) {
 torch::NoGradGuard no_grad;
 const auto parameters = model.named_parameters(true);
 const auto buffers = model.named_buffers(true);
 auto invalid = torch::zeros({}, parameters.begin()->value().options().dtype(torch::kInt32));
 std::vector<torch::Tensor> tensors;
 tensors.reserve(parameters.size() + buffers.size());
 const auto append = [&](const auto& items) {
  for (const auto& item : items) {
   tensors.push_back(item.value());
   if (item.value().is_floating_point()) invalid.add_(torch::isfinite(item.value()).all().logical_not().to(torch::kInt32));
  }
 };
 append(parameters);
 append(buffers);
 distributed_all_reduce_tensor(group, invalid);
 if (invalid.item<std::int32_t>() != 0) throw std::runtime_error("nonfinite initialized training model state on a selected rank");
 broadcast_training_tensors(group, tensors);
}
}  // namespace mmltk::backend::models::rfdetr
