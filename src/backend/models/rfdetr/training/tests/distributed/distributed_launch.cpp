#include "distributed_launch.h"
#include "backend/models/rfdetr/training/distributed/detail/training_collective.h"
#include "common/concurrency/event_cancellation.h"
#include <sstream>
#include <exception>
#include "backend/models/rfdetr/training/training_partition.h"
#include "common/io/scoped_fd.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include <c10/cuda/CUDACachingAllocator.h>
#include <fcntl.h>
#include <poll.h>
#include <thread>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/wait.h>
#include <memory>
#include <stdexcept>
#include <chrono>
#include <utility>

namespace mmltk::backend::models::rfdetr::testsupport {
namespace process = mmltk::frameworks::process;
namespace gpu = mmltk::frameworks::gpu;
namespace r = mmltk::backend::models::rfdetr;

namespace {
// A fixture bridge forwards the real offers and recorded-event packets.
// It changes just the selected edge, without informing either participant.
class CardRelay final {
  common::io::ScopedFd peers_[2];
  Fault& fault_;
  std::jthread relay_;

  void forward() {
    pollfd events[] = {{peers_[0].get(), POLLIN, 0}, {peers_[1].get(), POLLIN, 0}};
    for (;;) {
      int ready;
      do {
        ready = ::poll(events, 2, -1);
      } while (ready < 0 && errno == EINTR);
      if (ready <= 0)
        break;
      for (int i : {0, 1}) {
        if (!events[i].revents)
          continue;
        std::array<std::byte, 512> packet{};
        auto count = ::recv(events[i].fd, packet.data(), packet.size(), MSG_TRUNC);
        if (count <= 0 || count > static_cast<ssize_t>(packet.size()))
          return;
        if (count == sizeof(detail::CardTurn)) {
          detail::CardTurn turn{};
          std::memcpy(&turn, packet.data(), sizeof(turn));
          if (turn.phase == fault_.phase && !fault_.injected.exchange(true)) {
            if (fault_.mode == FailureMode::Withhold)
              continue;
            if (fault_.mode == FailureMode::Death) {
              const auto victim = follower.load();
              if (victim > 0)
                (void)::kill(victim, SIGKILL);
              return;
            }
            --turn.epoch;
            std::memcpy(packet.data(), &turn, sizeof(turn));
          }
        }
        if (::send(events[1 - i].fd, packet.data(), count, MSG_NOSIGNAL) != count)
          return;
      }
    }
  }

  void close() noexcept {
    for (const auto& fd : peers_)
      (void)::shutdown(fd.get(), SHUT_RDWR);
  }

public:
  std::atomic<int> follower{-1};

  CardRelay(common::io::ScopedFd& endpoint, Fault& fault) : fault_(fault) {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds))
      throw std::runtime_error("fixture relay socketpair");
    peers_[0] = std::move(endpoint);
    peers_[1].reset(fds[0]);
    endpoint.reset(fds[1]);
    relay_ = std::jthread([this] {
      forward();
      close();
    });
  }

  ~CardRelay() {
    close();
    if (relay_.joinable())
      relay_.join();
  }
};
}  // namespace

void visit_distributed_results(Workers& children, std::span<const int> devices,
                               std::function_ref<void(std::size_t, WorkerResult&)> visit) {
  std::ostringstream failures;
  if (children.size() != devices.size())
    failures << "worker count differs from launch plan\n";
  for (std::size_t rank = 0; rank < children.size(); ++rank) {
    const int device = rank < devices.size() ? devices[rank] : -1;
    try {
      if (!children[rank].valid()) {
        failures << "rank=" << rank << " device=" << device << " not launched\n";
        continue;
      }
      auto result = children[rank].get();
      if (result.pid <= 0 || result.assigned_device != device)
        failures << "rank=" << rank << " expected device=" << device
                 << " assigned=" << result.assigned_device << " pid=" << result.pid << '\n';
      if (rank < devices.size())
        visit(rank, result);
    } catch (const std::exception& error) {
      failures << "rank=" << rank << " device=" << device << " " << error.what() << '\n';
    } catch (...) {
      failures << "rank=" << rank << " device=" << device << " unknown worker failure\n";
    }
  }
  if (!failures.view().empty())
    throw std::runtime_error(failures.str());
}

[[noreturn]] void abort_worker_setup(std::exception_ptr cause, std::stop_source& cancellation,
                                     Workers& workers, std::span<const int> devices) {
  cancellation.request_stop();
  std::ostringstream detail;
  try {
    std::rethrow_exception(cause);
  } catch (const std::exception& error) {
    detail << error.what();
  } catch (...) {
    detail << "unknown worker setup failure";
  }
  try {
    visit_distributed_results(workers, devices, [&](std::size_t rank, const WorkerResult& result) {
      detail << "\nrank=" << rank << " device=" << result.assigned_device << " pid=" << result.pid
             << " retired=" << result.retired << " status=" << result.status;
      if (result.setup_failure)
        detail << " setup=" << process::child_setup_stage_label(result.setup_failure->stage)
               << " errno=" << result.setup_failure->error_number;
      detail << " " << result.cause << " " << result.output;
    });
  } catch (const std::exception& error) {
    detail << '\n' << error.what();
  }
  throw std::runtime_error(detail.str());
}

Workers start_distributed_workers(const std::filesystem::path& store,
                                  const std::array<int, 2>& devices, const std::string& scenario,
                                  bool paired, r::TrainingTransport selected, Fault* fault) {
  r::TrainRequest launch;
  launch.train_compiled_path = store;
  launch.val_compiled_path = store;
  launch.output_dir = store.parent_path();
  launch.weights_path = store;
  launch.batch_size = 8;
  launch.device_ids.assign(devices.begin(), devices.end());
  if (paired)
    launch.worker_devices = {devices[0], devices[0], devices[1], devices[1]};
  launch.transport = selected;
  return start_distributed_workers(store, std::move(launch), scenario, {}, fault);
}

Workers start_distributed_workers(const std::filesystem::path& store, TrainRequest launch,
                                  const std::string& scenario, std::span<const int> launch_order,
                                  Fault* fault, std::stop_source cancellation) {
  const auto expected = TrainingWorkerRole(launch, 0).transport();
  // Other fixture routes can leave idle reservations that starve external
  // communicator allocations in the new rank processes.
  c10::cuda::CUDACachingAllocator::emptyCache();
  r::bind_training_workers(launch);
  if (launch.transport != expected)
    throw std::runtime_error("launch silently changed the requested transport");
  const auto world = launch.worker_plan.size();
  if (!launch_order.empty()) {
    if (launch_order.size() != world)
      throw std::invalid_argument("incomplete training launch order");
    std::array<bool, kMaximumTrainingDevices> seen{};
    for (int rank : launch_order) {
      if (rank < 0 || static_cast<std::size_t>(rank) >= world || seen[rank])
        throw std::invalid_argument("invalid training launch order");
      seen[rank] = true;
    }
  }
  auto channels = r::training_worker_channels(launch);
  std::shared_ptr<CardRelay> relay;
  if (fault && fault->mode != FailureMode::Setup && fault->mode != FailureMode::Stall &&
      fault->mode != FailureMode::Blocked)
    relay = std::make_shared<CardRelay>(channels.at(1), *fault);
  const bool quality = scenario == kQualityRun;
  const bool supervision = scenario == kScratchRun || scenario == kSupervisionRun || quality ||
                           scenario == kBalanceRun || scenario == kNormalizationRun;
  Workers children(world);
  std::vector<std::future<void>> attached(world);
  try {
    for (std::size_t index = 0; index < world; ++index) {
      if (fault && fault->mode == FailureMode::Setup && index == 1) {
        fault->injected = true;
        throw std::runtime_error("injected partial launch after first attachment");
      }
      const int rank = launch_order.empty() ? static_cast<int>(index) : launch_order[index];
      auto request = world == 1 ? launch : training_rank_request(launch, rank, store);
      if (world == 1)
        apply_training_partition(request, launch.worker_plan.front());
      std::vector<std::string> args{
        MMLTK_DISTRIBUTED_TRAINING_WORKER, store.string(), std::to_string(rank),
        std::to_string(request.device_id), scenario,       r::encode_train_request_json(request)};
      common::io::ScopedFd receive, report;
      if (fault || supervision) {
        int sockets[2];
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets))
          throw std::runtime_error("cannot observe the real rank failure");
        receive.reset(sockets[0]);
        report.reset(sockets[1]);
      }
      auto control = gpu::DeviceDmaSession::Application().PrepareChild(
          args, std::move(channels.at(rank)), std::move(report));
      std::promise<void> start;
      attached[rank] = start.get_future();
      children[rank] = std::async(
          std::launch::async,
          [relay, supervision, quality, blocked = scenario == "blocked-claim" && rank == 1,
           receive = std::move(receive), rank, args = std::move(args), control = std::move(control),
           selected = launch.transport, throughput = scenario.starts_with("peer-"),
           start = std::move(start), device = request.device_id,
           stop = cancellation.get_token()]() mutable {
            // A setup exception must release the wait even if the future retains the callable.
            auto started = std::move(start);
            process::ArgvBuffer arguments(std::move(args)),
                environment(r::training_rank_environment(selected));
            const int fd = control.descriptor();
            int launched = -1;
            using Cancellation = common::concurrency::EventCancellationSource<WorkerResult, false>;
            common::concurrency::ScopedEventCancellation<Cancellation> cancel(stop);
            process::CapturedChildProcessResult result;
            std::string supervision_error;
            try {
              result = process::run_captured_child_process(
                  "training-nccl", "distributed training helper",
                  [&](int output, int errors) {
                    process::prepare_captured_output_child(output, errors);
                    process::require_child_setup_step(::fcntl(fd, F_SETFD, 0) == 0, errors,
                                                      process::ChildSetupStage::PreserveDescriptor);
                    ::execve(arguments.program(), arguments.data(), environment.data());
                    process::fail_child_setup(errors, process::ChildSetupStage::Exec);
                  },
                  {},
                  std::chrono::seconds(quality      ? 86400
                                       : throughput ? 900
                                                    : 600),
                  cancel.token().descriptor(), false, process::kCapturedChildReadBudget,
                  [&](int pid) {
                    launched = pid;
                    if (relay && rank == 1)
                      relay->follower = pid;
                    control.Attach(pid);
                    started.set_value();
                  });
            } catch (const std::exception& error) {
              supervision_error = error.what();
              result.output = supervision_error;
            }
            const auto until = std::chrono::steady_clock::now();
            const auto retirement = control.Retired();
            // Supervision reports a missing release with the full result from each rank.
            if (!supervision && !retirement.released && WIFEXITED(result.status) &&
                !WEXITSTATUS(result.status))
              throw std::runtime_error("rank exited before release: " +
                                       retirement.DescribeFailure());
            std::string cause;
            std::chrono::nanoseconds blocked_for{};
            if (blocked && supervision_error.empty()) {
              // Leave this endpoint full until the worker is gone. Its first packet
              // timestamps the attempt to make an ordinary claim against the lock.
              std::int64_t claim_started{};
              if (::recv(receive.get(), &claim_started, sizeof(claim_started),
                         MSG_TRUNC | MSG_DONTWAIT) != sizeof(claim_started))
                throw std::runtime_error("worker failed to fill the result channel");
              blocked_for =
                  std::chrono::duration_cast<std::chrono::nanoseconds>(until.time_since_epoch()) -
                  std::chrono::nanoseconds(claim_started);
            } else if (receive.get() >= 0) {
              if (auto retained = r::receive_training_failure(receive.get())) {
                cause = std::move(retained->detail);
                if (supervision && cause.empty())
                  cause = "rank reported a failure without detail";
              }
            }
            if (!supervision_error.empty()) {
              if (!cause.empty())
                cause += '\n';
              cause += supervision_error;
            }
            return WorkerResult{std::move(result), launched,    retirement.released,
                                std::move(cause),  blocked_for, device};
          });
      if (!launch_order.empty() || (fault && fault->mode == FailureMode::Setup))
        attached[rank].get();
    }
    for (auto& ready : attached)
      if (ready.valid())
        ready.get();
  } catch (...) {
    channels.clear();
    relay.reset();
    abort_worker_setup(std::current_exception(), cancellation, children, training_devices(launch));
  }
  return children;
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
