#include "training_identity.h"
#include "train_process_client.h"
#include "frameworks/serialization/reflected_json.h"
#include "diagnostics/runtime_diagnostic_span.h"
#include "common/types/utf8.h"
#include <dirent.h>
#include "pch_linux.h"
#include <sys/epoll.h>
#include <sys/inotify.h>
#include "pch_std.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/training_document_limits.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "common/io/event_fd.h"
#include "common/io/poll.h"
#include "common/io/scoped_fd.h"
#include "train_command.h"
#include "frameworks/process/subprocess_utils.h"

namespace mmltk::controller::services {
/// Training records and request contracts shared with the child CLI.
namespace r = mmltk::backend::models::rfdetr;
/// Captured child setup and wait-status utilities.
namespace process = mmltk::frameworks::process;

namespace {
/// Consume at most 16 KiB of progress filesystem notifications per pass.
constexpr std::size_t kProgressEdgeReadBudget = std::size_t{16U} * 1024U;

/// Constrain process failure text to the compute error budget.
[[nodiscard]] std::string bounded_error(std::string value) {
  return mmltk::controller::contracts::bounded_compute_error(std::move(value));
}

/// Repair malformed text and replace allocator advice with training-specific guidance on GPU
/// exhaustion.
[[nodiscard]] std::string failure_text(std::string_view cause) {
  std::string text;
  const bool oom = cause.starts_with("CUDA out of memory") ||
                   (cause.starts_with("training rank ") && cause.contains(" | CUDA out of memory"));
  if (oom) {
    const auto advice = cause.find(" If reserved");
    if (advice != std::string_view::npos)
      cause = cause.substr(0, advice);
  }
  while (!cause.empty()) {
    const auto length = mmltk::common::types::utf8_prefix_length(cause);
    if (length == 0U) {
      text += '?';
      cause.remove_prefix(1U);
      continue;
    }
    const auto byte = static_cast<unsigned char>(cause.front());
    if (length == 1U && (byte < 32U || byte == 127U))
      text += ' ';
    else
      text.append(cause.substr(0, length));
    cause.remove_prefix(length);
  }
  if (oom)
    text += " Reduce batch size or training lanes to lower GPU memory use, then start again.";
  return text;
}

/// Require status and checkpoint text within their respective application limits.
void validate_progress_fields(const std::string& status, const std::string& checkpoint) {
  if (!mmltk::controller::contracts::valid_compute_text(
          status, mmltk::controller::contracts::kComputeStatusCapacity)) {
    throw std::runtime_error("train progress status exceeds fixed capacity");
  }
  if (!mmltk::controller::contracts::valid_compute_text(
          checkpoint, mmltk::controller::contracts::kComputePathCapacity)) {
    throw std::runtime_error("train checkpoint path exceeds fixed capacity");
  }
}

/// Create a nonblocking control counter or throw on failure.
[[nodiscard]] int event_descriptor() {
  const int descriptor = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
  if (descriptor < 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to create train control eventfd");
  return descriptor;
}

/// Create a monotonic escalation timer or throw on failure.
[[nodiscard]] int timer_descriptor() {
  const int descriptor = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
  if (descriptor < 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to create train escalation timerfd");
  return descriptor;
}

/// Create the lifecycle readiness set and register the escalation timer.
[[nodiscard]] int lifecycle_descriptor(const int timer) {
  const int descriptor = ::epoll_create1(EPOLL_CLOEXEC);
  if (descriptor < 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to create train lifecycle epoll fd");
  epoll_event event{.events = EPOLLIN, .data = {.u64 = 0U}};
  if (::epoll_ctl(descriptor, EPOLL_CTL_ADD, timer, &event) == 0)
    return descriptor;
  const int error = errno;
  ::close(descriptor);
  throw std::system_error(error, std::generic_category(),
                          "failed to register train escalation timer");
}

/// Send a signal to a positive process group without throwing.
void signal_group(const pid_t group, const int signal) noexcept {
  if (group > 0 && ::kill(-group, signal) != 0 && errno != ESRCH)
    return;
}

/// Watch the output directory for training publications and return the readiness descriptor.
[[nodiscard]] int progress_descriptor(const std::filesystem::path& directory, int& watch) {
  const int descriptor = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
  if (descriptor < 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to create train progress inotify fd");
  watch = ::inotify_add_watch(descriptor, directory.c_str(),
                              IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF);
  if (watch >= 0)
    return descriptor;
  const int error = errno;
  ::close(descriptor);
  throw std::system_error(error, std::generic_category(),
                          "failed to register train progress watch");
}

/// Read a bounded regular training document, returning empty for unavailable input and throwing on
/// excess size.
[[nodiscard]] std::string bounded_file(
    const std::filesystem::path& path,
    std::size_t limit = r::kTrainingProgressDocumentLimits.max_bytes) {
  const mmltk::common::io::ScopedFd input(
      ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY));
  struct stat info{};
  if (input.get() < 0 || ::fstat(input.get(), &info) != 0 || !S_ISREG(info.st_mode) ||
      info.st_size < 0)
    return {};
  if (static_cast<std::uintmax_t>(info.st_size) > limit)
    throw std::runtime_error("train progress document exceeds its fixed admission limit");
  const auto size = static_cast<std::size_t>(info.st_size);
  std::string result;
  result.resize_and_overwrite(size, [&](char* bytes, std::size_t) noexcept {
    std::size_t consumed = 0;
    while (consumed < size) {
      const ssize_t count = ::read(input.get(), bytes + consumed, size - consumed);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        break;
      consumed += static_cast<std::size_t>(count);
    }
    return consumed;
  });
  return result;
}

/// Consume bounded filesystem notifications and indicate whether progress should be reread.
[[nodiscard]] bool consume_progress_edges(const int descriptor, const int watch) {
  std::array<char, 4096U> buffer{};
  std::size_t consumed = 0U;
  bool relevant = false;
  while (consumed < kProgressEdgeReadBudget) {
    const ssize_t count = ::read(descriptor, buffer.data(), buffer.size());
    if (count < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return relevant;
      throw std::system_error(errno, std::generic_category(),
                              "failed to consume train progress edge");
    }
    if (count == 0)
      return relevant;
    consumed += static_cast<std::size_t>(count);
    for (std::size_t offset = 0U; offset < static_cast<std::size_t>(count);) {
      const auto* event = reinterpret_cast<const inotify_event*>(buffer.data() + offset);
      if (event->wd == watch && event->len != 0U &&
          (event->mask & (IN_CLOSE_WRITE | IN_MOVED_TO)) != 0U) {
        const std::string_view name{event->name};
        relevant = relevant || name == r::kTrainingProgressFile ||
                   name == r::kTrainingResultsFile || name == r::kTrainingLogFile ||
                   name == r::kTrainingPreparationFile;
      }
      offset += sizeof(inotify_event) + event->len;
    }
  }
  return relevant;
}
}  // namespace

void TrainProcessClient::State::arm_escalation(std::chrono::milliseconds delay) {
  const auto deadline = std::chrono::steady_clock::now() + delay;
  if (escalation_deadline && *escalation_deadline <= deadline)
    return;
  const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count();
  const itimerspec timer{
    .it_interval = {},
    .it_value = {.tv_sec = nanos / 1'000'000'000LL, .tv_nsec = nanos % 1'000'000'000LL}};
  if (::timerfd_settime(escalation_fd.get(), 0, &timer, nullptr) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "failed to arm train escalation timerfd");
  escalation_deadline = deadline;
}

// Only the fatal envelope selects a cause. Allocator warnings and progress
// are deliberately ignored. Every byte is scanned even after retention fills.
void TrainProcessClient::State::consume_failure_byte(const char byte) {
  constexpr std::string_view marker = "fatal: ";
  if (byte == '\n' || byte == '\r') {
    finish_failure_line();
    fatal_marker = 0;
    failure_line_start = true;
    return;
  }
  if (capturing_failure && failure_line.size() < kFailureCapacity)
    failure_line.push_back(byte);
  if (!failure_line_start)
    return;
  if (byte != marker[fatal_marker]) {
    failure_line_start = false;
    fatal_marker = 0;
    return;
  }
  if (++fatal_marker == marker.size()) {
    if (failure_line.capacity() < kFailureCapacity)
      failure_line.reserve(kFailureCapacity);
    if (failure_cause.capacity() < kFailureCapacity)
      failure_cause.reserve(kFailureCapacity);
    capturing_failure = true;
    failure_line_start = false;
    fatal_marker = 0;
  }
}

void TrainProcessClient::State::finish_failure_line() {
  if (!capturing_failure)
    return;
  capturing_failure = false;
  std::string_view cause = failure_line;
  constexpr std::string_view envelope = "mmltk rfdetr error: ";
  if (cause.starts_with(envelope))
    cause.remove_prefix(envelope.size());
  // Concrete failures outrank the globally agreed nonfinite symptom; its
  // rank-local detail outranks healthy ranks' generic report. Parent envelopes
  // add no cause. Break ties by text so worker scheduling cannot select a cause.
  constexpr std::string_view retained_prefix = "training first cause: ";
  const bool original = cause.starts_with(retained_prefix);
  if (original)
    cause.remove_prefix(retained_prefix.size());
  /// Ranks fatal causes independently of worker scheduling, breaking ties by text.
  enum class Specificity {
    /// A parent envelope contributes no independent cause.
    Parent,
    /// A shared nonfinite symptom without rank-local detail.
    Nonfinite,
    /// A rank-specific explanation of the nonfinite symptom.
    NonfiniteDetail,
    /// A concrete failure taking precedence over generic or nonfinite reports.
    Concrete
  };
  const auto specificity = [](std::string_view value) {
    if (value == "local training exited unsuccessfully" || value == "distributed training failed")
      return Specificity::Parent;
    constexpr std::string_view nonfinite =
        "non-finite RF-DETR loss or gradients encountered during native training";
    if (value == nonfinite)
      return Specificity::Nonfinite;
    if (value.starts_with(nonfinite) &&
        (value.contains(" nonfinite_losses=[") || value.contains(" nonfinite_param=") ||
         value.contains(" nonfinite_grad=")))
      return Specificity::NonfiniteDetail;
    return Specificity::Concrete;
  };
  if (!cause.empty()) {
    const auto incoming = specificity(cause), retained = specificity(failure_cause);
    if (!claimed_failure && (original || failure_cause.empty() || incoming > retained ||
                             (incoming == retained && cause < failure_cause))) {
      claimed_failure = original;
      // A failed rank can leave peers inside GPU work. Publish its cause now and
      // bound physical cleanup even if the launcher cannot finish normally.
      if (failure_cause.empty() && !reaped && !term_sent && !kill_sent)
        arm_escalation(escalation_delay);
      failure_cause.assign(cause);
      status_dirty = true;
      std::string message;
      diagnostics.Emit([&] {
        message = failure_text(failure_cause);
        return RuntimeDiagnosticFact{.owner = contracts::DiagnosticOwner::Training,
                                     .event = "training.worker_failed",
                                     .participant = "train",
                                     .value = static_cast<std::uint64_t>(group),
                                     .context = {.document_resource = output_directory.native()},
                                     .message = message};
      });
    }
  }
  failure_line.clear();
}

bool TrainProcessClient::State::tracks(const pid_t candidate) const noexcept {
  return std::ranges::any_of(
      group_members, [candidate](const GroupMember& member) { return member.pid == candidate; });
}

void TrainProcessClient::State::refresh_group_members() {
  if (group <= 0) {
    group_members.clear();
    group_tracking = false;
    group_quiesced = true;
    return;
  }
  std::unique_ptr<DIR, int (*)(DIR*)> directory{::opendir("/proc"), &::closedir};
  if (!directory)
    throw std::system_error(errno, std::generic_category(),
                            "failed to inspect train process group");
  bool found = false;
  while (const dirent* entry = ::readdir(directory.get())) {
    char* end = nullptr;
    errno = 0;
    const long encoded = std::strtol(entry->d_name, &end, 10);
    if (errno != 0 || end == entry->d_name || *end != '\0' || encoded <= 0 ||
        encoded > std::numeric_limits<pid_t>::max())
      continue;
    const pid_t candidate = static_cast<pid_t>(encoded);
    std::array<char, 64U> path{};
    if (const int length = std::snprintf(path.data(), path.size(), "/proc/%ld/stat", encoded);
        length <= 0 || static_cast<std::size_t>(length) >= path.size())
      continue;
    mmltk::common::io::ScopedFd stat_fd(::open(path.data(), O_RDONLY | O_CLOEXEC));
    if (stat_fd.get() < 0)
      continue;
    std::array<char, 4096U> stat{};
    const ssize_t count = ::read(stat_fd.get(), stat.data(), stat.size() - 1U);
    if (count <= 0)
      continue;
    stat[static_cast<std::size_t>(count)] = '\0';
    const char* closing = std::strrchr(stat.data(), ')');
    if (!closing || closing[1] == '\0' || closing[2] == 'Z')
      continue;
    char* cursor = nullptr;
    errno = 0;
    static_cast<void>(std::strtol(closing + 3, &cursor, 10));
    if (cursor == closing + 3 || errno != 0)
      continue;
    const char* group_begin = cursor;
    errno = 0;
    const long candidate_group = std::strtol(group_begin, &cursor, 10);
    if (cursor == group_begin || errno != 0 || candidate_group != group)
      continue;
    found = true;
    if (tracks(candidate))
      continue;
    if (group_members.size() == group_members.capacity())
      throw std::runtime_error("train process group exceeds fixed member capacity");
    const int descriptor = static_cast<int>(::syscall(SYS_pidfd_open, candidate, 0U));
    if (descriptor < 0) {
      if (errno == ESRCH)
        continue;
      throw std::system_error(errno, std::generic_category(), "failed to watch train group member");
    }
    mmltk::common::io::ScopedFd member(descriptor);
    epoll_event event{.events = EPOLLIN, .data = {.u64 = static_cast<std::uint64_t>(candidate)}};
    if (::epoll_ctl(lifecycle_fd.get(), EPOLL_CTL_ADD, member.get(), &event) != 0)
      throw std::system_error(errno, std::generic_category(),
                              "failed to register train group member");
    group_members.push_back(GroupMember{.pid = candidate, .pidfd = std::move(member)});
  }
  group_tracking = found || !group_members.empty();
  group_quiesced = !group_tracking;
}

bool TrainProcessClient::State::consume_lifecycle() {
  std::array<epoll_event, 64U> events{};
  bool escalated = false;
  for (;;) {
    const int count =
        ::epoll_wait(lifecycle_fd.get(), events.data(), static_cast<int>(events.size()), 0);
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0)
      throw std::system_error(errno, std::generic_category(),
                              "failed to consume train lifecycle readiness");
    if (count == 0)
      break;
    for (int i = 0; i < count; ++i) {
      const auto id = events[static_cast<std::size_t>(i)].data.u64;
      if (id == std::numeric_limits<std::uint64_t>::max()) {
        mmltk::common::io::drain_event_fd(source_memory.failure_fd());
        if (!reaped && !term_sent && !kill_sent) {
          signal_group(group, SIGTERM);
          term_sent = true;
          arm_escalation(escalation_delay);
        }
        continue;
      }
      if (id == 0U) {
        mmltk::common::io::drain_event_fd(escalation_fd.get());
        if (!kill_sent)
          signal_group(group, SIGKILL);
        kill_sent = true;
        escalated = true;
        continue;
      }
      const auto found = std::ranges::find_if(group_members, [id](const GroupMember& member) {
        return member.pid == static_cast<pid_t>(id);
      });
      if (found != group_members.end())
        group_members.erase(found);
    }
  }
  if (group_tracking && group_members.empty())
    refresh_group_members();
  return escalated;
}

TrainProcessClient::TrainProcessClient() noexcept = default;

TrainProcessClient::TrainProcessClient(State state) noexcept : state_(std::move(state)) {
}

TrainProcessClient::~TrainProcessClient() noexcept {
  force_reap();
}

TrainProcessClient::TrainProcessClient(TrainProcessClient&&) noexcept = default;

TrainProcessClient TrainProcessClient::launch(const r::TrainRequest& request,
                                              const std::filesystem::path& cli_path,
                                              const std::string_view fallback_preset_name,
                                              const TrainProcessOptions options) {
  if (options.escalation_delay && *options.escalation_delay <= std::chrono::milliseconds::zero())
    throw std::invalid_argument("train escalation delay must be positive");
  std::filesystem::create_directories(request.output_dir);
  std::error_code cleanup_error;
  std::filesystem::remove(request.output_dir / r::kTrainingProgressFile);
  std::filesystem::remove(request.output_dir / r::kTrainingResultsFile);
  std::filesystem::remove(request.output_dir / r::kTrainingLogFile, cleanup_error);
  std::filesystem::remove(request.output_dir / r::kTrainingPreparationFile, cleanup_error);
  const auto arguments = build_train_command_arguments(request, fallback_preset_name);
  std::vector<std::string> argv_storage;
  argv_storage.reserve(arguments.size() + 1U);
  argv_storage.push_back(cli_path.string());
  // CLEANUP-IGNORE: Different process protocols append their own arguments before using the shared owning ArgvBuffer; prefixes and launch contracts differ.
  argv_storage.insert(argv_storage.end(), arguments.begin(), arguments.end());
  auto source_memory = options.source_memory ? options.source_memory->PrepareChild(argv_storage)
                                             : mmltk::frameworks::gpu::DeviceDmaChild{};
  const auto control = source_memory.descriptor();
  const mmltk::frameworks::process::ArgvBuffer argv(std::move(argv_storage));
  auto child = process::spawn_captured_child_process(
      "local training", process::captured_exec([&](const int setup) noexcept {
        if (control >= 0)
          process::require_child_setup_step(::fcntl(control, F_SETFD, 0) == 0, setup,
                                            process::ChildSetupStage::PreserveDescriptor);
        ::execv(argv.program(), argv.data());
      }));
  try {
    const pid_t child_pid = child.pid();
    if (::setpgid(child_pid, child_pid) != 0 && errno != EACCES && errno != ESRCH) {
      throw std::system_error(errno, std::generic_category(),
                              "failed to establish train process group");
    }
    State state;
    state.pid = child_pid;
    state.group = child_pid;
    state.nested_launcher = !request.distributed_worker && request.device_ids.size() > 1;
    state.pidfd.reset(child.release_pidfd());
    state.stdout_fd.reset(child.release_stdout_fd());
    state.setup_fd.reset(child.release_setup_error_fd());
    state.output_directory = request.output_dir;
    state.diagnostics = options.diagnostics;
    state.source_catalog = r::training_source_catalog(request);
    state.requested_precision = request.requested_deployment_precision();
    state.status_dirty = true;
    state.progress_fd.reset(progress_descriptor(state.output_directory, state.progress_watch));
    state.control_fd.reset(event_descriptor());
    state.escalation_fd.reset(timer_descriptor());
    state.lifecycle_fd.reset(lifecycle_descriptor(state.escalation_fd.get()));
    if (options.escalation_delay)
      state.stop_delay = state.escalation_delay = *options.escalation_delay;
    else
      state.stop_delay = state.escalation_delay + kTrainRankStopGrace;
    state.refresh_group_members();
    source_memory.Attach(child_pid);
    state.source_memory = std::move(source_memory);
    if (state.source_memory.failure_fd() >= 0) {
      epoll_event failed{.events = EPOLLIN,
                         .data = {.u64 = std::numeric_limits<std::uint64_t>::max()}};
      if (::epoll_ctl(state.lifecycle_fd.get(), EPOLL_CTL_ADD, state.source_memory.failure_fd(),
                      &failed))
        throw std::system_error(errno, std::generic_category(),
                                "register training source supervision");
    }
    static_cast<void>(child.release_pid());
    return TrainProcessClient{std::move(state)};
  } catch (...) {
    const pid_t pid = child.pid();
    signal_group(pid, SIGKILL);
    child.close();
    throw;
  }
}

bool TrainProcessClient::active() const noexcept {
  return state_ && !state_->terminal_consumed;
}

std::int32_t TrainProcessClient::process_group_id() const noexcept {
  return state_ ? state_->group : -1;
}

// CLEANUP-IGNORE: Adjacent getters expose different descriptor members, without a shared execution sequence.
int TrainProcessClient::stdout_fd() const noexcept {
  return state_ ? state_->stdout_fd.get() : -1;
}

int TrainProcessClient::pid_fd() const noexcept {
  return state_ ? state_->pidfd.get() : -1;
}

// CLEANUP-IGNORE: Adjacent getters expose different descriptor members, without a shared execution sequence.
int TrainProcessClient::setup_error_fd() const noexcept {
  return state_ ? state_->setup_fd.get() : -1;
}

int TrainProcessClient::progress_fd() const noexcept {
  return state_ ? state_->progress_fd.get() : -1;
}

// CLEANUP-IGNORE: Adjacent getters expose different descriptor members, without a shared execution sequence.
int TrainProcessClient::control_fd() const noexcept {
  return state_ ? state_->control_fd.get() : -1;
}

int TrainProcessClient::escalation_fd() const noexcept {
  return state_ ? state_->lifecycle_fd.get() : -1;
}

bool TrainProcessClient::request_stop(const bool force) noexcept {
  if (!active())
    return false;
  state_->stop_requested = true;
  state_->force_requested = state_->force_requested || force;
  return mmltk::common::io::signal_event_fd(state_->control_fd.get());
}

bool TrainProcessClient::consume_stop_request() {
  if (!active())
    return false;
  mmltk::common::io::drain_event_fd(state_->control_fd.get());
  if (state_->force_requested) {
    if (!state_->kill_sent)
      signal_group(state_->group, SIGKILL);
    state_->kill_sent = true;
  } else if (state_->cooperative_stop || state_->term_sent || state_->kill_sent) {
    return true;
  } else if (state_->source_memory.failure_fd() >= 0) {
    state_->source_memory.RequestStop();
    state_->cooperative_stop = true;
  } else {
    if (state_->nested_launcher && state_->pid > 0)
      (void)::kill(state_->pid, SIGTERM);
    else
      signal_group(state_->group, SIGTERM);
    state_->term_sent = true;
  }
  const bool draining =
      state_->cooperative_stop && state_->failure_cause.empty() && !state_->kill_sent;
  state_->arm_escalation(draining ? state_->stop_delay : state_->escalation_delay);
  return true;
}

bool TrainProcessClient::consume_escalation() {
  if (!active())
    return false;
  return state_->consume_lifecycle();
}

std::size_t TrainProcessClient::consume_output(std::string& output, const std::size_t budget,
                                               const std::size_t retention_limit) {
  std::size_t read = 0U;
  if (!state_ || state_->stdout_fd.get() < 0 || budget == 0U)
    return read;
  std::array<char, 4096U> bytes{};
  while (read < budget) {
    const ssize_t count =
        ::read(state_->stdout_fd.get(), bytes.data(), std::min(bytes.size(), budget - read));
    if (count > 0) {
      constexpr auto marker = r::kTrainingPersistenceFailureLine;
      for (std::size_t index = 0; index < static_cast<std::size_t>(count); ++index) {
        const char byte = bytes[index];
        state_->consume_failure_byte(byte);
        if (byte == marker[state_->persistence_marker])
          ++state_->persistence_marker;
        else
          state_->persistence_marker = byte == marker.front() ? 1 : 0;
        if (state_->persistence_marker == marker.size()) {
          state_->persistence_marker = 0;
          state_->persistence_failed = true;
          state_->status_dirty = true;
        }
      }
      if (output.size() < retention_limit)
        output.append(bytes.data(),
                      std::min(static_cast<std::size_t>(count), retention_limit - output.size()));
      read += static_cast<std::size_t>(count);
      continue;
    }
    if (count == 0) {
      state_->stdout_fd.reset();
      return read;
    }
    if (errno == EINTR)
      continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK)
      return read;
    throw std::system_error(errno, std::generic_category(), "failed to read train output");
  }
  return read;
}

std::optional<TrainProcessProgress> TrainProcessClient::consume_progress() {
  if (!active())
    return std::nullopt;
  const bool changed = consume_progress_edges(state_->progress_fd.get(), state_->progress_watch);
  if (!changed && !state_->status_dirty)
    return std::nullopt;
  state_->status_dirty = false;
  return read_progress();
}

std::optional<r::TrainingProgressDocument> TrainProcessClient::read_document(bool after_exit) {
  const auto& directory = state_->output_directory;
  const auto matches_observation = [&](const r::TrainingRecord& record) {
    return state_->observed_run.empty() ||
           same_training_attempt(record, state_->observed_run, state_->observed_attempt);
  };
  std::optional<r::TrainingSelection> published;
  const auto validate = [&](const r::TrainingProgressDocument& value) {
    r::validate_training_progress_document(value, state_->source_catalog,
                                           state_->requested_precision);
    if (!matches_observation(value.record))
      throw std::runtime_error("foreign training progress source");
    if (state_->observed_selection && value.sources.selected != state_->observed_selection)
      throw std::runtime_error("training progress differs from the observed selection");
    if (value.sources.deployment) {
      if (!published)
        published = mmltk::frameworks::serialization::decode_reflected_json<r::TrainingSelection>(
            bounded_file(directory / r::kTrainingSelectionFile,
                         r::kTrainingSelectionObserverLimits.max_bytes),
            r::kTrainingSelectionObserverLimits);
      if (value.sources.selected != published)
        throw std::runtime_error("training deployment differs from the published selection");
    }
  };
  std::optional<r::TrainingProgressDocument> mirror;
  std::exception_ptr mirror_error = state_->progress_error;
  bool admitted_mirror = false;
  const auto reject_mirror = [&](std::exception_ptr error) {
    admitted_mirror = false;
    if (!mirror_error)
      mirror_error = std::move(error);
    state_->persistence_failed = true;
  };
  try {
    mirror = r::decode_training_progress_document_json(
        bounded_file(directory / r::kTrainingProgressFile));
    if (mirror) {
      validate(*mirror);
      admitted_mirror = true;
    }
  } catch (...) {
    reject_mirror(std::current_exception());
  }
  try {
    const auto read_manifest = [&]() -> std::optional<r::TrainingRun> {
      const auto text =
          bounded_file(directory / r::kTrainingRunFile, r::kTrainingManifestLimits.max_bytes);
      if (text.empty())
        return std::nullopt;
      auto run = r::decode_training_run_json(text);
      if (admitted_mirror && !same_training_attempt(mirror->record, run.run_id, run.attempt_id))
        reject_mirror(
            std::make_exception_ptr(std::runtime_error("foreign training progress source")));
      return run;
    };
    const bool first_mirror = admitted_mirror && state_->observed_run.empty();
    auto manifest = first_mirror ? read_manifest() : std::nullopt;
    if (admitted_mirror && !after_exit && !mirror_error)
      return mirror;
    auto result = r::decode_training_progress_document_json(
        bounded_file(directory / r::kTrainingResultsFile));
    if (result && matches_observation(result->record)) {
      if (!first_mirror)
        manifest = read_manifest();
      // Without an independent identity, recovery still needs the decoded
      // mirror's run and attempt. Only admitted selections constrain the result.
      const bool need_mirror_identity =
          admitted_mirror || (mirror_error && !manifest && state_->observed_run.empty());
      if ((!manifest ||
           same_training_attempt(result->record, manifest->run_id, manifest->attempt_id)) &&
          (!need_mirror_identity ||
           (mirror && same_training_attempt(mirror->record, result->record.run_id,
                                            result->record.attempt_id)))) {
        validate(*result);
        if (!result->final)
          throw std::runtime_error("final training result lacks terminal facts");
        if (admitted_mirror && mirror->sources.selected &&
            mirror->sources.selected != result->sources.selected)
          throw std::runtime_error("final training result differs from the observed selection");
        return result;
      }
    }
  } catch (...) {
    if (!mirror_error)
      throw;
  }
  if (mirror_error)
    std::rethrow_exception(mirror_error);
  return mirror;
}

std::optional<TrainProcessProgress> TrainProcessClient::read_progress(bool after_exit) {
  if (state_->progress_sequence == std::numeric_limits<std::uint64_t>::max())
    throw std::runtime_error("train progress sequence exhausted");
  if (!state_->failure_cause.empty() && !state_->group_quiesced) {
    auto failure = failure_text(state_->failure_cause);
    TrainProcessProgress update{.progress = {.sequence = ++state_->progress_sequence,
                                             .status = "Training failed: " + failure},
                                .failure = std::move(failure)};
    update.sources.catalog = state_->source_catalog;
    return update;
  }
  RuntimeDiagnosticSpan<RuntimeDiagnosticTarget, RuntimeDiagnosticFact> diagnostic(
      state_->diagnostics, [&] {
        RuntimeDiagnosticFact begin{
          .owner = contracts::DiagnosticOwner::Training,
          .event = "training.progress.read.begin",
          .context = {.document_resource = state_->output_directory.native()}};
        auto end = begin;
        end.event = "training.progress.read.end";
        return std::pair{begin, end};
      });
  std::optional<r::TrainingProgressDocument> document;
  try {
    document = read_document(after_exit);
    if (document) {
      state_->observed_run = document->record.run_id;
      state_->observed_attempt = document->record.attempt_id;
      if (!state_->observed_selection && document->sources.selected)
        state_->observed_selection = document->sources.selected;
    }
  } catch (...) {
    state_->persistence_failed = true;
    throw;
  }
  if (!document && !state_->persistence_failed) {
    const auto text = bounded_file(state_->output_directory / r::kTrainingPreparationFile,
                                   r::kTrainingPreparationLimits.max_bytes);
    if (text.empty() || !state_->observed_run.empty())
      return std::nullopt;
    const auto preparation =
        mmltk::frameworks::serialization::decode_reflected_json<r::TrainingPreparationProgress>(
            text, r::kTrainingPreparationLimits);
    if (state_->preparation == preparation)
      return std::nullopt;
    state_->preparation = preparation;
    std::string status;
    switch (preparation.stage) {
      case r::TrainingPreparationStage::Runtime:
        status = "Preparing runtime";
        break;
      case r::TrainingPreparationStage::Distributed:
        status = "Connecting training GPUs";
        break;
      case r::TrainingPreparationStage::Dataset:
        status = "Opening compiled datasets";
        break;
      case r::TrainingPreparationStage::Sampling:
        status = "Preparing sampling plan";
        break;
      case r::TrainingPreparationStage::Model:
        status = "Constructing training model";
        break;
      case r::TrainingPreparationStage::Optimizers:
        status = "Preparing optimizers and validation";
        break;
      case r::TrainingPreparationStage::Checkpoint:
        status = "Loading model checkpoint";
        break;
      case r::TrainingPreparationStage::Weights:
        status = "Loading GPU weights";
        break;
      case r::TrainingPreparationStage::Synchronization:
        status = "Synchronizing training GPUs and session";
        break;
    }
    TrainProcessProgress update{
      .progress = {.sequence = ++state_->progress_sequence, .status = std::move(status)}};
    update.sources.catalog = state_->source_catalog;
    return update;
  }
  std::string status = "training";
  std::uint64_t completed = 0, total = 0;
  std::filesystem::path checkpoint;
  std::optional<r::TrainingRecord> metrics;
  r::TrainingSources sources;
  r::TrainingPersistence persistence;
  if (document) {
    const auto& facts = document->record.progress;
    switch (facts.phase) {
      case r::TrainingPhase::Starting:
        status = "starting";
        break;
      case r::TrainingPhase::Train:
        status = "training";
        break;
      case r::TrainingPhase::Validate:
        status = facts.evaluation_purpose == r::EvaluationPurpose::FinalTest
                     ? "testing selected output"
                 : facts.evaluation_purpose == r::EvaluationPurpose::SelectionValidation
                     ? "evaluating selection candidate"
                     : "validating";
        break;
      case r::TrainingPhase::EpochComplete:
        status = "epoch complete";
        break;
      case r::TrainingPhase::Completed:
        status = "completed";
        if (document->sources.deployment) {
          switch (document->sources.deployment->status) {
            case r::TrainingDeploymentStatus::Pending:
              status = "Training completed · preparing selected model";
              break;
            case r::TrainingDeploymentStatus::Deployed:
              status = "Training completed · deployment ready";
              break;
            case r::TrainingDeploymentStatus::Failed:
              status = "Training completed · deployment failed";
              break;
            case r::TrainingDeploymentStatus::Cancelled:
              status = "Training completed · deployment cancelled";
              break;
          }
        }
        break;
      case r::TrainingPhase::Error:
        status = "failed";
        break;
      case r::TrainingPhase::Cancelled:
        status = "cancelled";
        break;
      case r::TrainingPhase::Merge:
        status = "averaging models";
        break;
    }
    if (facts.phase != r::TrainingPhase::Validate || facts.evaluation_purpose) {
      completed = facts.completed_images;
      total = facts.total_images;
    }
    if (!total && facts.total_epochs > 0 && facts.phase != r::TrainingPhase::Validate &&
        facts.phase != r::TrainingPhase::Train) {
      total = facts.total_epochs;
      completed = std::min<std::uint64_t>(std::max(0, facts.epoch + 1), total);
    }
    checkpoint = facts.artifact ? facts.artifact->path : facts.checkpoint_path;
    if (checkpoint.empty())
      checkpoint = facts.full_checkpoint_path;
    persistence = document->persistence;
    if (facts.failure && !facts.failure->detail.empty()) {
      state_->failure_line.assign(facts.failure->detail, 0, State::kFailureCapacity);
      state_->capturing_failure = true;
      state_->finish_failure_line();
    }
    sources = std::move(document->sources);
    metrics = std::move(document->record);
  }
  state_->persistence_failed |= persistence.degraded;
  persistence.degraded = state_->persistence_failed;
  if (persistence.degraded && persistence.error.empty())
    persistence.error = "Training metric persistence is incomplete";
  validate_progress_fields(status, checkpoint.string());
  ++state_->progress_sequence;
  return TrainProcessProgress{
    .progress = {.sequence = state_->progress_sequence,
                 .completed = std::min(completed, total),
                 .total = total,
                 .status = std::move(status)},
    .checkpoint_path = std::move(checkpoint),
    .metrics = std::move(metrics),
    .sources = std::move(sources),
    .persistence = std::move(persistence),
    .failure = state_->failure_cause.empty() ? std::string{} : failure_text(state_->failure_cause)};
}

std::optional<TrainProcessExit> TrainProcessClient::consume_exit(std::string* retained_output) {
  if (!active())
    return std::nullopt;
  auto& terminal = state_->terminal;
  if (!state_->reaped) {
    int status = 0;
    pid_t result;
    do {
      result = ::waitpid(state_->pid, &status, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result == 0)
      return std::nullopt;
    if (result != state_->pid)
      throw std::system_error(errno, std::generic_category(), "failed to reap train process");
    state_->reaped = true;
    const bool cooperative = state_->cooperative_stop || state_->term_sent;
    terminal = process::decode_child_exit(status);
    state_->stop_explains_exit =
        state_->stop_requested &&
        (terminal.signal ? ((state_->term_sent && terminal.signal == SIGTERM) ||
                            (state_->kill_sent && terminal.signal == SIGKILL))
                         : (terminal.code == 0 || (cooperative && terminal.code == 128 + SIGTERM)));
    state_->pid = -1;
    state_->pidfd.reset();
  }
  static_cast<void>(state_->consume_lifecycle());
  if (!state_->group_tracking) {
    signal_group(state_->group, SIGKILL);
    state_->kill_sent = true;
    state_->refresh_group_members();
  }
  if (!state_->group_quiesced)
    return std::nullopt;
  const auto setup = mmltk::frameworks::process::read_child_setup_failure(state_->setup_fd.get());
  state_->setup_fd.reset();
  // Reaped children can still have buffered output, including a late persistence
  // failure after the visible console budget. Consume every remaining chunk.
  std::string discarded;
  auto& output = retained_output ? *retained_output : discarded;
  while (state_->stdout_fd.get() >= 0) {
    if (!consume_output(output, kTrainProcessReadBudget,
                        retained_output ? kTrainProcessReadBudget : 0))
      break;
  }
  state_->finish_failure_line();
  const auto retirement = state_->source_memory.Retired();
  TrainProcessExit exit{.outcome = TrainProcessExitOutcome::Failed,
                        .wait_status = terminal.status,
                        .exit_code = terminal.code,
                        .signal_number = terminal.signal,
                        .setup_failure = setup.has_value(),
                        .final_progress = {},
                        .error = {}};
  std::string final_read_error;
  std::exception_ptr invalid_progress;
  const bool clean_process =
      !setup && retirement.released && (state_->stop_explains_exit || terminal.code == 0);
  const auto clean = [&] {
    return clean_process && state_->failure_cause.empty();
  };
  try {
    exit.final_progress = read_progress(true);
  } catch (const std::exception& error) {
    if (clean())
      invalid_progress = std::current_exception();
    else
      final_read_error = bounded_error(error.what());
  }
  if (setup) {
    exit.error = bounded_error(
        mmltk::frameworks::process::format_child_setup_failure(*setup, "local training") +
        " (exit status " + std::to_string(exit.exit_code) + ")");
    exit.outcome = TrainProcessExitOutcome::Failed;
  } else if (clean())
    exit.outcome = state_->stop_explains_exit ? TrainProcessExitOutcome::Cancelled
                                              : TrainProcessExitOutcome::Succeeded;
  else {
    exit.outcome = TrainProcessExitOutcome::Failed;
    exit.error =
        "local training " + (exit.signal_number != 0
                                 ? "terminated by signal " + std::to_string(exit.signal_number)
                                 : "exited with status " + std::to_string(exit.exit_code));
    if (!retirement.released)
      exit.error += " without physical source release (" + retirement.DescribeFailure() + ")";
    if (!state_->failure_cause.empty())
      exit.error += ": " + failure_text(state_->failure_cause);
  }
  if (!final_read_error.empty() && exit.outcome == TrainProcessExitOutcome::Failed)
    exit.error = bounded_error(exit.error + "; final training record: " + final_read_error);
  state_->terminal_consumed = true;
  state_->group = -1;
  state_->progress_fd.reset();
  state_->control_fd.reset();
  state_->escalation_fd.reset();
  state_->lifecycle_fd.reset();
  if (invalid_progress)
    std::rethrow_exception(invalid_progress);
  return exit;
}

TrainProcessRunResult TrainProcessClient::Run(TrainProcessStopToken token,
                                              const TrainProcessProgressObserver progress) {
  if (!active())
    throw std::logic_error("cannot run an inactive train process");
  mmltk::common::io::ScopedFd stop_fd(token.release());
  std::string output;
  for (;;) {
    if (!state_->progress_error) {
      try {
        if (const auto update = consume_progress())
          progress(*update);
      } catch (...) {
        state_->progress_error = std::current_exception();
      }
    }
    if (auto terminal = consume_exit(&output)) {
      if (terminal->final_progress)
        progress(*terminal->final_progress);
      return {.terminal = std::move(*terminal), .output = std::move(output)};
    }
    // Invalid progress still fails the operation. Drain a live borrower before
    // reporting it so a local decoding error cannot revoke application storage.
    if (state_->progress_error && !state_->reaped) {
      if (state_->source_memory.failure_fd() < 0)
        std::rethrow_exception(std::exchange(state_->progress_error, {}));
      if (!state_->stop_requested)
        static_cast<void>(request_stop(false));
    }
    std::array<pollfd, 6U> ready{{
      {.fd = stdout_fd(), .events = POLLIN, .revents = 0},
      {.fd = pid_fd(), .events = POLLIN, .revents = 0},
      {.fd = state_->progress_error ? -1 : progress_fd(), .events = POLLIN, .revents = 0},
      {.fd = control_fd(), .events = POLLIN, .revents = 0},
      {.fd = escalation_fd(), .events = POLLIN, .revents = 0},
      {.fd = stop_fd.get(), .events = POLLIN, .revents = 0},
    }};
    const int count = mmltk::common::io::poll_descriptors(ready);
    if (count < 0)
      throw std::system_error(errno, std::generic_category(),
                              "failed to wait for train process readiness");
    for (const pollfd& descriptor : ready) {
      if ((descriptor.revents & POLLNVAL) != 0) {
        throw std::runtime_error("train readiness source became invalid");
      }
    }
    if ((ready[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      consume_output(output, kTrainProcessReadBudget, kTrainProcessReadBudget);
    }
    if ((ready[3].revents & POLLIN) != 0)
      static_cast<void>(consume_stop_request());
    if ((ready[4].revents & POLLIN) != 0)
      static_cast<void>(consume_escalation());
    if ((ready[5].revents & POLLIN) != 0) {
      mmltk::common::io::drain_event_fd(stop_fd.get());
      static_cast<void>(request_stop(false));
    }
  }
}

void TrainProcessClient::force_reap() noexcept {
  if (!active())
    return;
  signal_group(state_->group, SIGKILL);
  if (!state_->reaped && state_->pid > 0)
    static_cast<void>(mmltk::frameworks::process::wait_child_process(state_->pid));
  try {
    state_->refresh_group_members();
    while (!state_->group_quiesced) {
      pollfd ready{.fd = state_->lifecycle_fd.get(), .events = POLLIN, .revents = 0};
      const int result = mmltk::common::io::poll_descriptors({&ready, 1U});
      if (result <= 0)
        std::terminate();
      static_cast<void>(state_->consume_lifecycle());
    }
  } catch (...) {
    std::terminate();
  }
  state_->terminal_consumed = true;
  state_->progress_fd.reset();
  state_.reset();
}
}  // namespace mmltk::controller::services
