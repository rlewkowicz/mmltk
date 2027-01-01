#include "detail/training_card_exchange.h"
#include "detail/training_collective.h"
#include "detail/training_publication_timing.h"
#include "backend/models/rfdetr/core/layers/batch_moments.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <torch/csrc/distributed/c10d/Backend.hpp>
#include <torch/utils.h>
#include "pch_linux.h"
#include <sys/time.h>
#include <cuda_runtime_api.h>
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr::detail {
namespace {
/// Uses Torch device and stream guards to order local exchange work.
namespace tc = backend::ml::cuda;
/// Uses GPU framework error reporting and terminal custody for IPC resources.
namespace gpu = frameworks::gpu;
/// Turns failed CUDA calls into operation-specific exchange errors.
using gpu::ensure_cuda_ok;
/// Eight MiB of shared device scratch reused for chunked transfers.
constexpr std::int64_t kCapacity = 8LL << 20;
/// Selects the data or acknowledgment phase of a local socket message.
using Phase = CardPhase;
/// Carries the peer-checked chunk identity and phase.
using Turn = CardTurn;
/// Distinguishes global, local and hierarchical collective routes.
using Kind = TrainingCollective::Kind;

/// Transfers exported CUDA handles during the peer handshake.
struct Offer final {
  /// Representative's exported device allocation shared by both workers.
  cudaIpcMemHandle_t memory{};
  /// Exported events separating contribution and result traffic.
  std::array<cudaIpcEventHandle_t, 2> events{};
};
}  // namespace

void HierarchicalMomentRows::require(const at::Tensor& packet) {
  BatchMoments::require_rows(packet, count);
}

at::Tensor HierarchicalMomentRows::workers(const at::Tensor& packet) {
  return packet.narrow(0, 0, kWorkersPerCard);
}

at::Tensor HierarchicalMomentRows::cards(const at::Tensor& packet) {
  return packet.narrow(0, kWorkersPerCard, kPublicationCards);
}

/// Owns the peer connection, serialized exchange stream and shared CUDA resources.
struct TrainingCardExchange::State final {
  /// CUDA ordinal on which the shared scratch must reside.
  int device;
  /// Indicates ownership of the exported allocation and cross-card communicator.
  bool leader;
  /// Owned local socket carrying handles and ordered turn metadata.
  common::io::ScopedFd channel;
  /// High-priority stream serializing chunk copies and peer event waits.
  tc::TorchCudaStream stream;
  /// Serializes submission and orderly shutdown across caller threads.
  std::mutex issue;
  /// Atomically prevents repeated socket aborts and subsequent work.
  std::atomic<bool> stopped{};
  /// Marks handles potentially visible to a peer, requiring acknowledged cleanup.
  bool exposed{};
  /// Indicates that imports and exports have been released successfully.
  bool closed{};
  /// Shared turn number advanced once per packet submission.
  std::uint64_t epoch{};
  /// Locally owned events recorded before notifying the peer.
  std::array<cudaEvent_t, 2> outgoing{};
  /// Imported peer events used to order local reads and writes.
  std::array<cudaEvent_t, 2> incoming{};
  /// Device buffer allocated by the representative and mapped by its paired worker.
  void* scratch{};

  /// Takes ownership of the peer socket and acquires a high-priority stream on the selected device.
  State(int selected, bool representative, common::io::ScopedFd socket)
      : device(selected),
        leader(representative),
        channel(std::move(socket)),
        stream(tc::getStreamFromPool(true, tc::checked_device_index(device))) {}

  /// Sends one fixed-size record, retrying interruptions and rejecting short writes.
  void send(const auto& value) {
    ssize_t count;
    do {
      count = ::send(channel.get(), &value, sizeof(value), MSG_NOSIGNAL);
    } while (count < 0 && errno == EINTR);
    if (count != sizeof(value))
      throw std::system_error(count < 0 ? errno : EPIPE, std::generic_category(),
                              "training IPC send");
  }

  /// Receives exactly one typed record, rejecting truncation, disconnects and socket failures.
  template <class T>
  T receive() {
    T value{};
    ssize_t count;
    do {
      count = ::recv(channel.get(), &value, sizeof(value), MSG_TRUNC);
    } while (count < 0 && errno == EINTR);
    if (count != sizeof(value))
      throw std::system_error(count < 0 ? errno : EPIPE, std::generic_category(),
                              "training IPC acknowledgment lost");
    return value;
  }

  /// Installs positive socket deadlines, exchanges CUDA IPC handles and verifies device-local
  /// scratch.
  void open(std::chrono::milliseconds timeout) {
    if (channel.get() < 0 || timeout.count() <= 0)
      throw std::invalid_argument("missing local training IPC invitation");
    tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
    const timeval deadline{timeout.count() / 1000, (timeout.count() % 1000) * 1000};
    for (int opt : {SO_SNDTIMEO, SO_RCVTIMEO})
      if (::setsockopt(channel.get(), SOL_SOCKET, opt, &deadline, sizeof(deadline)))
        throw std::system_error(errno, std::generic_category(), "training IPC deadline");
    Offer mine{};
    for (std::size_t i = 0; i < outgoing.size(); ++i) {
      ensure_cuda_ok(
          cudaEventCreateWithFlags(&outgoing[i], cudaEventInterprocess | cudaEventDisableTiming),
          "create local publication event");
      ensure_cuda_ok(cudaIpcGetEventHandle(&mine.events[i], outgoing[i]),
                     "export local publication event");
    }
    if (leader) {
      ensure_cuda_ok(cudaMalloc(&scratch, kCapacity), "allocate local aggregate exchange");
      ensure_cuda_ok(cudaIpcGetMemHandle(&mine.memory, scratch), "export local aggregate exchange");
    }
    exposed = true;
    send(mine);
    auto other = receive<Offer>();
    for (std::size_t i = 0; i < incoming.size(); ++i)
      ensure_cuda_ok(cudaIpcOpenEventHandle(&incoming[i], other.events[i]),
                     "import local publication event");
    if (!leader)
      ensure_cuda_ok(cudaIpcOpenMemHandle(&scratch, other.memory, cudaIpcMemLazyEnablePeerAccess),
                     "import local aggregate exchange");
    cudaPointerAttributes attributes{};
    ensure_cuda_ok(cudaPointerGetAttributes(&attributes, scratch),
                   "inspect local training IPC allocation");
    if (attributes.type != cudaMemoryTypeDevice || attributes.device != device)
      throw std::runtime_error("training IPC is not device-local");
  }

  /// Selects the event pair used by contribution or result traffic.
  static std::size_t direction(const Turn& turn) {
    return turn.phase == Phase::Result || turn.phase == Phase::Released;
  }

  /// Records the relevant outgoing event before sending its turn identity.
  void notify(Turn turn) {
    ensure_cuda_ok(cudaEventRecord(outgoing[direction(turn)], stream.stream()),
                   "record local training publication");
    send(turn);
  }

  /// Rejects a stale or mismatched turn before queuing the corresponding peer-event wait.
  void expect(Turn turn) {
    if (receive<Turn>() != turn)
      throw std::runtime_error("stale or mismatched training publication epoch");
    ensure_cuda_ok(cudaStreamWaitEvent(stream.stream(), incoming[direction(turn)], 0),
                   "wait for local training publication");
  }

  /// Transfers a flattened tensor in bounded chunks, acknowledging each queued read before peer
  /// event and scratch reuse. One issuing stream per rank orders reuse across caller streams,
  /// buckets and scalar types.
  void move(torch::Tensor& flat, bool result, TrainingCollective operation) {
    const auto width = static_cast<std::int64_t>(flat.element_size());
    const auto total = flat.numel();
    const auto chunk = kCapacity / width;
    const bool writer = leader == result;
    const auto data = result ? Phase::Result : Phase::Contribution;
    const auto ack = result ? Phase::Released : Phase::Consumed;
    for (std::int64_t start = 0; start < total;) {
      const auto elements = std::min(chunk, total - start);
      auto slice = flat.narrow(0, start, elements);
      auto view = torch::from_blob(scratch, {elements}, flat.options().requires_grad(false));
      Turn turn{epoch,
                flat.nbytes(),
                static_cast<std::uint64_t>(start),
                data,
                static_cast<std::int32_t>(flat.scalar_type()),
                operation.kind() == Kind::Broadcast,
                operation.kind() == Kind::CardSum,
                operation.kind() == Kind::HierarchicalMoments ? operation.card() : -1};
      if (writer) {
        view.copy_(slice, true);
        notify(turn);
        turn.phase = ack;
        expect(turn);
      } else {
        expect(turn);
        if (result)
          slice.copy_(view, true);
        else
          slice.add_(view);
        turn.phase = ack;
        notify(turn);
      }
      start += elements;
    }
  }

  /// Rejects work after socket interruption or completed closure.
  void require_open() const {
    if (stopped || closed)
      throw std::runtime_error("unavailable local training exchange");
  }

  /// Drains both streams, releases imports and verifies peer acknowledgment before freeing exported
  /// resources.
  void close() {
    if (closed)
      return;
    if (exposed)
      require_open();
    tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
    if (exposed) {
      stream.synchronize();
      Turn turn{epoch, 0, 0, Phase::Drained};
      send(turn);
      if (receive<Turn>() != turn)
        throw std::runtime_error("inconsistent training IPC drain");
      for (auto& event : incoming) {
        ensure_cuda_ok(cudaEventDestroy(event), "release local publication import");
        event = nullptr;
      }
      if (!leader) {
        ensure_cuda_ok(cudaIpcCloseMemHandle(scratch), "close local training IPC import");
        scratch = nullptr;
      }
      turn.phase = Phase::Closed;
      send(turn);
      if (receive<Turn>() != turn)
        throw std::runtime_error("missing training IPC release acknowledgment");
    }
    if (scratch)
      ensure_cuda_ok(cudaFree(scratch), "release local aggregate exchange");
    for (auto event : outgoing)
      if (event)
        ensure_cuda_ok(cudaEventDestroy(event), "release local publication event");
    closed = true;
  }
};

TrainingCardExchange::TrainingCardExchange(int device, bool representative,
                                           common::io::ScopedFd channel,
                                           std::chrono::milliseconds timeout,
                                           std::function_ref<void(std::exception_ptr)> report)
    : state_(std::make_shared<State>(device, representative, std::move(channel))) {
  try {
    state_->open(timeout);
  } catch (...) {
    report(std::current_exception());
    Abort();
    if (!state_->exposed)
      try {
        state_->close();
      } catch (...) {
      }
    if (!state_->closed)
      std::move(retirement_.lease)
          .Install(gpu::TerminalCudaCustody::Share(std::move(state_)), cudaErrorUnknown);
    throw;
  }
}

TrainingCardExchange::~TrainingCardExchange() {
  if (!state_->closed) {
    Abort();
    std::move(retirement_.lease)
        .Install(gpu::TerminalCudaCustody::Share(std::move(state_)), cudaErrorUnknown);
  }
}

void TrainingCardExchange::Abort() noexcept {
  if (!state_->stopped.exchange(true))
    ::shutdown(state_->channel.get(), SHUT_RDWR);
}

void TrainingCardExchange::Shutdown() {
  std::lock_guard lock(state_->issue);
  state_->close();
}

void TrainingCardExchange::Submit(std::vector<torch::Tensor>& tensors, TrainingCollective operation,
                                  c10d::Backend* backend, c10::intrusive_ptr<c10d::Work>& work,
                                  at::cuda::CUDAEvent& input, at::cuda::CUDAEvent& output,
                                  void (*complete)(void*), void* pending,
                                  TrainingPublicationTiming* timing) {
  auto& state = *state_;
  std::lock_guard lock(state.issue);
  state.require_open();
  if (tensors.size() != 1)
    throw std::invalid_argument("local training exchange requires one packet");
  auto& tensor = tensors.front();
  if (state.leader != bool(backend) || !tensor.is_contiguous() ||
      state.epoch == std::numeric_limits<std::uint64_t>::max())
    throw std::runtime_error("unavailable local training exchange");
  ++state.epoch;
  torch::NoGradGuard no_grad;
  const auto caller = tc::getCurrentCUDAStream(tc::checked_device_index(state.device));
  input.record(caller);
  tc::TorchCudaStreamGuard guard(state.stream);
  input.block(state.stream);
  if (timing)
    timing->start(state.stream);
  // Statistics use two disjoint local rows and two disjoint card rows in
  // one retained allocation. Only the two merged card rows cross the link.
  const bool moments = operation.kind() == Kind::HierarchicalMoments;
  auto contributions = moments ? HierarchicalMomentRows::workers(tensor) : tensor;
  auto flat = contributions.view({-1});
  if (operation.kind() != Kind::Broadcast)
    state.move(flat, false, operation);
  if (moments) {
    tensor = HierarchicalMomentRows::cards(tensor);
    if (state.leader)
      merge_batch_moments(contributions, kWorkersPerCard).store(tensor[operation.card()]);
    flat = tensor.view({-1});
  }
  if (state.leader && operation.kind() != Kind::CardSum) {
    if (operation.kind() == Kind::Broadcast)
      work = backend->broadcast(tensors);
    else
      work = backend->allreduce(tensors);
    if (!work || !work->wait())
      throw std::runtime_error("representative publication did not join its CUDA stream");
  }
  state.move(flat, true, operation);
  if (timing)
    timing->finish(state.stream);
  ensure_cuda_ok(cudaLaunchHostFunc(state.stream.stream(), complete, pending),
                 "record physical local publication release");
  output.record(state.stream);
}
}  // namespace mmltk::backend::models::rfdetr::detail
