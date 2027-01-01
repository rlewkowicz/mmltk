#include "native_test_batch.h"
#include "common/system/cpu_affinity.h"
#include "native_test_program.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.tool_command;

namespace mmltk::tools {
namespace {
/// Split eligible detector core tests into two independent jobs.
constexpr int core_shards = 2;

/// Read wall-clock seconds since the Unix epoch for receipts.
double timestamp() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

/// Retain one finished job’s status and wall-clock interval.
struct Completion {
  /// Record the child result using shell exit conventions.
  int status{};
  /// Wall-clock seconds when execution started.
  double begin{};
  /// Wall-clock seconds when the worker finished.
  double end{};

  /// Render the job key, result and timestamps as one tab-separated row.
  std::string row(std::string_view key) const {
    return std::format("{}\t{}\t{:.6f}\t{:.6f}\n", key, status, begin, end);
  }
};

/// Derive the per-job log directory adjacent to the batch report.
fs::path log_directory(const fs::path& report) {
  return report.string() + ".logs";
}
}  // namespace

/// Combine ordered execution evidence with per-program results.
struct NativeTestBatch::Receipt {
  /// Associate each selected executable with its aggregated exit status.
  Outcomes outcomes;
  /// Keep the exact ordered text required to verify publication.
  std::string rows;
  /// Return the first failed status in report order or zero.
  int first = 0;
};

NativeTestBatch::NativeTestBatch(Arguments names, Arguments arguments, std::size_t limit,
                                 bool external_selection)
    : names_(std::move(names)), arguments_(std::move(arguments)) {
  if (!limit || names_.empty())
    throw ToolError("native test batch requires programs and a positive worker count");
  const bool auto_shard =
      limit > 1 && names_.size() > 1 && arguments_.empty() && !external_selection;
  jobs_.reserve(names_.size() + (auto_shard ? core_shards - 1 : 0));
  std::set<std::string_view> seen;
  for (std::size_t index = 0; index < names_.size(); ++index) {
    const auto& name = names_[index];
    if (name.empty() || name == "--" ||
        name.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
            std::string::npos ||
        !seen.insert(name).second)
      throw ToolError("invalid or repeated native test executable: " + name);
    const auto program = frameworks::reflection::try_enum_from_name<NativeTestProgram>(name);
    const auto policy = test_policy(program);
    const bool dataset = policy.inputs == TestInputs::Dataset;
    uses_dataset_ |= dataset;
    if (auto_shard && policy.schedule == TestSchedule::Shardable) {
      for (int shard = 0; shard < core_shards; ++shard)
        jobs_.push_back({index, shard, shard, dataset, name + ".shard-" + std::to_string(shard)});
    } else {
      // Start training alongside core's first shard, even with just two slots.
      const bool priority = policy.schedule != TestSchedule::Ordinary;
      jobs_.push_back({index, -1, priority ? 0 : core_shards, dataset, name});
    }
  }
  workers_ = std::min(limit, jobs_.size());
}

std::optional<NativeTestBatch> NativeTestBatch::headless(const Arguments& arguments,
                                                         std::size_t limit) {
  constexpr std::string_view workflows = "workspace_wayland_workflows";
  const bool ordinary = arguments.empty();
  const bool selected = arguments.size() == 1 && arguments.front() == workflows;
  const bool sections = arguments.size() == 3 && arguments.front() == workflows &&
                        arguments[1] == "-c" && arguments.back().contains(',');
  if (!limit || (!sections && (limit == 1 || (!ordinary && !selected))))
    return {};
  NativeTestBatch batch;
  batch.headless_ = true;
  batch.names_.emplace_back(
      frameworks::reflection::enum_name(suite_programs(NativeSuite::workspace_wayland).front()));
  batch.arguments_ = arguments;
  const auto add = [&](std::string key, std::string filter, std::string group = {}) {
    batch.jobs_.push_back({0, -1, 0, false, std::move(key), {std::move(filter)}, std::move(group)});
  };
  if (sections) {
    std::set<std::string> seen;
    for (const auto part : arguments.back() | std::views::split(',')) {
      const std::string name(part.begin(), part.end());
      if (name.empty() || name.size() > 64 ||
          name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos ||
          !seen.insert(name).second)
        throw ToolError("invalid or repeated Wayland workflow section: " + name);
      add(name, std::string(workflows), "only:" + name);
    }
  } else {
    // Keep related scenarios together to share their prepared models and fixtures.
    if (ordinary)
      add("retained", "workspace_wayland_retained");
    add("screen", std::string(workflows), "screen");
    add("workflows", std::string(workflows), "application");
    // Catch excludes hidden tests from an exclusion-only spec, as in an unfiltered run.
    if (ordinary)
      add("remaining", "~[retained]~[workflows]");
  }
  batch.workers_ = std::min({limit, batch.jobs_.size(), std::size_t{4}});
  return batch;
}

NativeTestBatch::Launch NativeTestBatch::launch(const std::string& directory,
                                                const std::string& repo,
                                                const std::string& owner_tag) const& {
  const auto path =
      std::string("/build/validation/") + (headless_ ? "wayland-" : "native-") + owner_tag + ".tsv";
  return {*this, repo + path,
          command(directory, "/workspace" + path, "/workspace/build/tools/mmltk")};
}

NativeTestBatch::Arguments NativeTestBatch::command(const std::string& directory,
                                                    const std::string& report,
                                                    std::string_view driver) const {
  const auto selection = headless_ ? "wayland" : jobs_.size() == names_.size() ? "whole" : "split";
  auto command = tools::command::self_invocation(
      tools::command::Command::native_test_batch,
      {directory, report, std::to_string(workers_), selection}, {}, driver);
  if (!headless_)
    command.insert(command.end(), names_.begin(), names_.end());
  command.emplace_back("--");
  command.insert(command.end(), arguments_.begin(), arguments_.end());
  return command;
}

int NativeTestBatch::entry(int argc, char** argv) {
  if (argc < 6)
    throw ToolError(
        "expected directory, receipt, workers, selection, programs and -- for native tests");
  const auto separator = std::find(argv + 5, argv + argc, std::string_view("--"));
  const std::string_view selection(argv[4]);
  std::size_t workers{};
  const std::string_view count(argv[3]);
  const auto parsed = std::from_chars(count.data(), count.data() + count.size(), workers);
  if (separator == argv + argc || parsed.ec != std::errc{} ||
      parsed.ptr != count.data() + count.size())
    throw ToolError("invalid native test batch");
  if (selection == "wayland" && separator == argv + 5) {
    const auto batch = headless({separator + 1, argv + argc}, workers);
    if (!batch)
      throw ToolError("invalid Wayland test batch");
    return batch->run(argv[1], argv[2]);
  }
  if (selection != "whole" && selection != "split")
    throw ToolError("invalid native test batch");
  return NativeTestBatch({argv + 5, separator}, {separator + 1, argv + argc}, workers,
                         selection == "whole")
      .run(argv[1], argv[2]);
}

NativeTestBatch::Receipt NativeTestBatch::aggregate(const fs::path& logs) const {
  const auto text = tools::read_text(logs / "completed.tsv");
  if (!text.ends_with('\n'))
    throw ToolError("incomplete native completion record");
  std::map<std::string, Completion> completed;
  std::istringstream input(text);
  for (std::string line; std::getline(input, line);) {
    std::istringstream fields(line);
    std::string key;
    Completion result;
    if (!(fields >> key >> result.status >> result.begin >> result.end) || result.status < 0 ||
        result.status > 255 || !(result.begin > 0 && result.end >= result.begin) ||
        !std::isfinite(result.end) || result.row(key) != line + "\n" ||
        !completed.emplace(key, result).second)
      throw ToolError("invalid or duplicate native completion record: " + key);
  }
  Receipt receipt;
  std::size_t next = 0;
  for (std::size_t index = 0; index < names_.size(); ++index) {
    Completion combined{0, std::numeric_limits<double>::max(), 0};
    while (next < jobs_.size() && jobs_[next].program == index) {
      const auto& key = jobs_[next++].key;
      const auto found = completed.find(key);
      if (found == completed.end() || !fs::is_regular_file(logs / (key + ".log")))
        throw ToolError("missing native test result for " + key);
      const auto& result = found->second;
      combined.begin = std::min(combined.begin, result.begin);
      combined.end = std::max(combined.end, result.end);
      if (!combined.status)
        combined.status = result.status;
    }
    if (!receipt.first)
      receipt.first = combined.status;
    receipt.rows += combined.row(names_[index]);
    receipt.outcomes.emplace(names_[index], combined.status);
  }
  if (completed.size() != jobs_.size())
    throw ToolError("unexpected native test completion record");
  return receipt;
}

int NativeTestBatch::read_results(const fs::path& report, Outcomes& outcomes) const {
  const auto logs = log_directory(report);
  auto receipt = aggregate(logs);
  if (fs::equivalent(report, logs / "completed.tsv") || tools::read_text(report) != receipt.rows)
    throw ToolError("invalid or unpublished ordered native test receipt");
  outcomes = std::move(receipt.outcomes);
  return receipt.first;
}

namespace {
// A slow transcript consumer must never keep a free slot idle. Only this
// thread writes the transcript. The scheduler posts two notices per job.
/// Relay test progress without blocking admission on slow output.
class Transcript {
  /// Describe a start, completion or shutdown message for the writer.
  struct Notice {
    /// Borrow a stable job identifier, using empty to terminate the stream.
    std::string_view key;
    /// Use negative values for starts and nonnegative values for completed jobs.
    int status;
  };

  /// Preallocate two messages per job plus a shutdown slot.
  std::vector<Notice> notices_;
  /// Publish the number of initialized messages to the waiting writer.
  std::atomic_size_t posted_{};
  /// Notify scheduling code that output processing failed.
  std::atomic_bool failed_{};
  /// Preserve the writer exception until the joining thread checks it.
  std::exception_ptr error_;
  /// Own the single consumer responsible for ordered output.
  std::thread writer_;

public:
  /// Start background reporting with a log directory that outlives the writer.
  Transcript(const fs::path& logs, std::size_t count)
      : notices_(2 * count + 1), writer_([this, &logs] {
          try {
            for (std::size_t i = 0;; ++i) {
              posted_.wait(i);
              const auto [key, status] = notices_[i];
              if (key.empty())
                return;
              const auto log = logs / (std::string(key) + ".log");
              if (status < 0)
                std::cout << "mmltk: starting " << key << ", output in " << log.string() << '\n';
              else {
                std::cout << "mmltk: output for " << key << '\n';
                std::ifstream input(log);
                if (!input)
                  throw ToolError("cannot replay " + log.string());
                if (input.peek() != std::ifstream::traits_type::eof())
                  std::cout << input.rdbuf();
                if (input.bad())
                  throw ToolError("cannot read " + log.string());
                std::cout << "mmltk: " << key << " exited with status " << status << '\n';
              }
              if (!std::cout.flush())
                throw ToolError("native test output failed");
            }
          } catch (...) {
            error_ = std::current_exception();
            failed_.store(true);
            // Wake the scheduler in its existing blocked child-event wait.
            ::kill(::getpid(), SIGCHLD);
          }
        }) {}

  /// Join a still-running writer before releasing its message storage.
  ~Transcript() {
    if (writer_.joinable())
      close();
  }

  /// Check asynchronously whether the transcript consumer encountered an error.
  bool failed() const { return failed_.load(); }

  /// Publish one borrowed job key and wake the consumer.
  void post(std::string_view key, int status = -1) {
    const auto next = posted_.load(std::memory_order_relaxed);
    notices_[next] = {key, status};
    posted_.store(next + 1);
    posted_.notify_one();
  }

  /// Send the termination marker and join the writer once.
  void close() {
    post({});
    writer_.join();
  }

  /// Complete pending output and rethrow any writer exception.
  void check() {
    close();
    if (error_)
      std::rethrow_exception(error_);
  }
};

// Own the whole process group until the child has been reaped. Block
// cancellation across spawn and registration, then wait on kernel events.
/// Own test process groups through admission, cancellation and reaping.
class Workers {
  /// Associate a running process group with its batch job.
  struct Child {
    /// Identify the child and its dedicated process group.
    pid_t pid;
    /// Index the owning batch’s job description.
    std::size_t job;
    /// Retain the launch time in epoch seconds for completion evidence.
    double begin;
  };

  /// Track all spawned children awaiting collection.
  std::vector<Child> active;
  /// Collect child and cancellation signals through synchronous waits.
  sigset_t events{};
  /// Preserve the incoming signal mask for child launches and teardown.
  sigset_t original{};
  /// Reuse spawn settings for isolated process groups and signal masks.
  tools::detail::SpawnAttributes attributes;

  /// Force remaining groups to exit and reap their leaders.
  void stop() noexcept {
    for (const auto& child : active)
      ::kill(-child.pid, SIGKILL);
    for (const auto& child : active)
      while (::waitpid(child.pid, nullptr, 0) < 0 && errno == EINTR) {
      }
    active.clear();
  }

  /// Wait for a tracked signal and return minus one on timeout.
  int wait(const timespec* timeout) const {
    int signal;
    do {
      signal = ::sigtimedwait(&events, nullptr, timeout);
    } while (signal == -1 && errno == EINTR);
    if (signal == -1 && errno != EAGAIN)
      throw std::system_error(errno, std::generic_category(), "wait for native tests");
    return signal;
  }

public:
  /// Reserve worker capacity and block tracked signals before spawning.
  explicit Workers(std::size_t limit) {
    active.reserve(limit);
    ::sigemptyset(&events);
    for (int signal : {SIGCHLD, SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGPIPE})
      ::sigaddset(&events, signal);
    if (::sigprocmask(SIG_BLOCK, &events, &original) < 0)
      throw std::system_error(errno, std::generic_category(), "block native test signals");
  }

  /// Terminate outstanding jobs and restore the previous signal mask.
  ~Workers() {
    stop();
    ::sigprocmask(SIG_SETMASK, &original, nullptr);
  }

  /// Report whether all launched children have been collected.
  bool empty() const { return active.empty(); }

  /// Drain pending events without blocking when another job can start.
  int next_event(bool room) const {
    // Drain pending signals between admissions. Block only when there is
    // no work ready to launch.
    constexpr timespec now{};
    return wait(room ? &now : nullptr);
  }

  /// Create an exclusive job log and track the child on successful spawn.
  int launch(std::size_t index, double begin, const std::vector<std::string>& command,
             const fs::path& log, char* const* environment) {
    /// Convert a failed spawn preparation call into a contextual error.
    using tools::detail::spawn_check;
    auto arguments = tools::detail::argument_pointers(command);
    tools::detail::SpawnActions actions;
    spawn_check(
        ::posix_spawn_file_actions_addopen(&actions.value, STDIN_FILENO, "/dev/null", O_RDONLY, 0),
        "native test stdin");
    auto output = tools::detail::command_descriptor(
        ::open(log.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (output.get() < 0)
      throw std::system_error(errno, std::generic_category(), "create " + log.string());
    spawn_check(::posix_spawn_file_actions_adddup2(&actions.value, output.get(), STDOUT_FILENO),
                "native test log");
    spawn_check(::posix_spawn_file_actions_adddup2(&actions.value, STDOUT_FILENO, STDERR_FILENO),
                "native test stderr");
    spawn_check(::posix_spawn_file_actions_addclosefrom_np(&actions.value, STDERR_FILENO + 1),
                "native test descriptors");
    spawn_check(::posix_spawnattr_setsigmask(&attributes.value, &original),
                "native test signal mask");
    spawn_check(::posix_spawnattr_setflags(&attributes.value,
                                           POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK),
                "native test process group");
    Child child{-1, index, begin};
    const int error = ::posix_spawn(&child.pid, command.front().c_str(), &actions.value,
                                    &attributes.value, arguments.data(), environment);
    if (!error)
      active.push_back(child);
    return error;
  }

  /// Count active children occupying batch capacity.
  std::size_t size() const { return active.size(); }

  /// Deliver all available child statuses even when notifications coalesce.
  void reap(auto&& finish) {
    // SIGCHLD can coalesce, including with a cancellation. Account for
    // every child that has already exited before the next decision.
    while (!active.empty()) {
      int status;
      const auto pid = ::waitpid(-1, &status, WNOHANG);
      if (pid < 0 && errno == EINTR)
        continue;
      if (pid < 0)
        throw std::system_error(errno, std::generic_category(), "reap native test");
      if (!pid)
        break;
      const auto child = std::ranges::find(active, pid, &Child::pid);
      if (child == active.end())
        throw ToolError("untracked native test child");
      const auto done = *child;
      *child = active.back();
      active.pop_back();
      finish(done, wait_status(status, UnknownWait::signal_bits).shell_code);
    }
  }

  /// Request process-group termination before escalating after the grace period.
  void cancel(std::chrono::seconds grace) {
    for (const auto& child : active)
      ::kill(-child.pid, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + grace;
    while (!active.empty()) {
      const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 deadline - std::chrono::steady_clock::now())
                                 .count();
      if (remaining <= 0)
        break;
      const timespec timeout{remaining / 1'000'000'000, remaining % 1'000'000'000};
      if (wait(&timeout) != SIGCHLD)
        break;
      // A cooperative leader can leave a descendant that ignored SIGTERM.
      reap([](const Child& child, int) { ::kill(-child.pid, SIGKILL); });
    }
    stop();
  }
};
}  // namespace

int NativeTestBatch::run(const fs::path& directory, const fs::path& report) const try {
  const auto logs = log_directory(report);
  if (::mkdir(logs.c_str(), 0700) < 0)
    throw std::system_error(errno, std::generic_category(), "create " + logs.string());
  const auto completed = logs / "completed.tsv";
  tools::FileDescriptor results(
      ::open(completed.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
  if (results.get() < 0)
    throw std::system_error(errno, std::generic_category(), "open " + completed.string());
  fs::create_hard_link(completed, report);
  tools::Environment defaults;
  if (workers_ > 1) {
    const auto threads = std::to_string(
        std::max<std::size_t>(1, mmltk::common::system::CpuAffinity::capture().count() / workers_));
    for (const char* name : tensor_threads)
      if (!std::getenv(name))
        defaults.emplace(name, threads);
  }
  tools::CommandEnvironment<> dataset(defaults),
      ordinary(defaults, {"MMLTK_DMA_STORAGE_LAYOUT", "MMLTK_DMA_FILE_UNAVAILABLE"});
  std::vector<std::size_t> order(jobs_.size());
  std::iota(order.begin(), order.end(), 0);
  if (workers_ > 1)
    std::ranges::stable_sort(order, {}, [&](std::size_t index) { return jobs_[index].priority; });
  Workers workers(workers_);
  Transcript transcript(logs, jobs_.size());
  const auto finish = [&](std::size_t index, int status, double begin) {
    const auto& key = jobs_[index].key;
    tools::write_all(results.get(), Completion{status, begin, timestamp()}.row(key),
                     "write native test completion");
    transcript.post(key, status);
  };
  std::size_t next = 0;
  while (next < order.size() || !workers.empty()) {
    const auto signal = workers.next_event(next < order.size() && workers.size() < workers_);
    if (signal == -1) {
      const auto index = order[next++];
      const auto& job = jobs_[index];
      const auto& name = names_[job.program];
      const auto log = logs / (job.key + ".log");
      Arguments command;
      std::optional<tools::CommandEnvironment<>> session;
      if (headless_) {
        const auto artifacts = logs / job.key;
        fs::create_directory(artifacts);
        auto environment = defaults;
        environment["MMLTK_WAYLAND_ARTIFACT_DIR"] = artifacts.string();
        environment["MMLTK_LOG_DIR"] = artifacts.string();
        environment["MMLTK_WAYLAND_WORKFLOW_GROUP"] = job.workflows;
        session.emplace(environment);
        command = tools::command::self_invocation(tools::command::Command::headless_compositor,
                                                  {"--", directory.string()});
        command.insert(command.end(), job.filters.begin(), job.filters.end());
      } else {
        command.emplace_back((directory / name).string());
        command.insert(command.end(), arguments_.begin(), arguments_.end());
      }
      // Catch defaults to randomized ordering with a different seed in
      // each process. Both partitions must see the same ordered registry.
      if (job.shard >= 0)
        command.insert(command.end(),
                       {"--order", "decl", "--shard-count", std::to_string(core_shards),
                        "--shard-index", std::to_string(job.shard)});
      transcript.post(job.key);
      const auto begin = timestamp();
      const auto error = workers.launch(index, begin, command, log,
                                        session       ? session->data()
                                        : job.dataset ? dataset.data()
                                                      : ordinary.data());
      if (error) {
        tools::write_text(log, command.front() + ": " + std::strerror(error) + "\n");
        finish(index, error == ENOENT ? 127 : 126, begin);
      }
      continue;
    }
    workers.reap([&](const auto& done, int status) { finish(done.job, status, done.begin); });
    if (transcript.failed())
      break;
    if (signal != SIGCHLD) {
      // The compositor supervisor settles the test process group before Weston.
      workers.cancel(std::chrono::seconds(headless_ ? 15 : 1));
      return 128 + signal;
    }
  }
  transcript.check();
  const auto receipt = aggregate(logs);
  tools::write_text(logs / "ordered", receipt.rows);
  fs::rename(logs / "ordered", report);
  return receipt.first;
} catch (const std::exception& error) {
  std::cerr << "mmltk: native test batch failed: " << error.what() << '\n';
  return 125;
}
}  // namespace mmltk::tools
