#include "src/acceptance/tests/wayland/performance_workload.h"
#include "src/backend/media/capture/capture_transport.h"
#include "src/backend/media/live/analysis_duration.h"
#include "src/common/system/cpu_affinity.h"
#include "src/common/system/capture_placement_protocol.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "tools/toolchain/product_cpu.h"
// Native Linux host counterpart of ./mmltk. Container-side shell programs and
// existing repository tools remain their own execution boundaries.
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.capture_run;
import mmltk.tools.capture_host_policy;
import mmltk.tools.capture_comparison;
import mmltk.tools.cpp_text;
import mmltk.tools.cpp_digest;
import mmltk.tools.container_commands;
import mmltk.tools.tool_command;
import mmltk.tools.tool_dispatch;
import mmltk.tools.runtime_package;
import mmltk.tools.gpu_dma_package;
import mmltk.tools.prepare_dma_dataset;
namespace {
namespace fs = std::filesystem;
namespace support = mmltk::tools;
namespace commands = mmltk::container_commands;
namespace native = mmltk::tools::command;
namespace package = mmltk::tools::runtime_package;
using mmltk::backend::media::capture::CaptureTransport;
using mmltk::backend::media::capture::DesktopTransport;
using native::Command;
namespace reflection = mmltk::frameworks::reflection;
namespace wayland = mmltk::acceptance::wayland;
using Args = std::vector<std::string>;
std::string env(std::string_view name, std::string_view fallback = {}) {
 const auto value = support::env(name);
 return value.empty() ? std::string(fallback) : value;
}
using support::read_text;
using support::shell_quote;
using support::trim;
using support::write_text;
struct Exit {
 int status;
};
struct Signal {
 int number;
};
volatile sig_atomic_t pending_signal = 0;
volatile sig_atomic_t pending_signal_sender = 0;
volatile sig_atomic_t pending_signal_code = 0;
volatile sig_atomic_t force_signal = 0;
volatile sig_atomic_t cancelling = 0;
void on_signal(int number, siginfo_t* info, void*) {
 if (cancelling || pending_signal) {
  force_signal = number;
 } else {
  pending_signal_sender = info && info->si_code <= 0 ? info->si_pid : 0;
  pending_signal_code = info ? info->si_code : 0;
  pending_signal = number;
 }
}
void install_signals() {
 struct sigaction action{};
 action.sa_sigaction = on_signal;
 action.sa_flags = SA_SIGINFO;
 sigemptyset(&action.sa_mask);
 for (int number : {SIGHUP, SIGINT, SIGQUIT, SIGABRT, SIGPIPE, SIGTERM, SIGUSR1, SIGUSR2}) sigaction(number, &action, nullptr);
}
void interrupted() {
 if (pending_signal && !cancelling) throw Signal{pending_signal};
}
void log(const std::string& message) { std::cerr << "mmltk: " << message << '\n'; }
[[noreturn]] void die(const std::string& message) {
 log(message);
 throw Exit{1};
}
void require(bool condition, const std::string& message) {
 if (!condition) die(message);
}
bool matches(const std::string& text, const std::string& pattern) { return std::regex_match(text, std::regex(pattern)); }
bool starts(std::string_view text, std::string_view prefix) { return text.starts_with(prefix); }
bool within(const std::string& path, const std::string& root, bool same = true) { return (same && path == root) || starts(path, root + "/"); }
std::string lower(std::string text) {
 for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
 return text;
}
std::string filename(const std::string& path) { return fs::path(path).filename().string(); }
std::string parent(const std::string& path) { return fs::path(path).parent_path().string(); }
void append(Args& to, const Args& from) { to.insert(to.end(), from.begin(), from.end()); }
Args source_git_args(const std::string& source, const Args& arguments) {
 Args result{"git", "--no-optional-locks", "-c", "safe.directory=" + source, "-C", source};
 append(result, arguments);
 return result;
}
Args tail(const Args& arguments, std::size_t start = 1) { return Args(arguments.begin() + static_cast<std::ptrdiff_t>(std::min(start, arguments.size())), arguments.end()); }
std::string first(const Args& arguments) { return arguments.empty() ? std::string{} : arguments.front(); }
std::string joined(const Args& arguments, std::string_view delimiter = " ") {
 std::string result;
 bool first_argument = true;
 for (const auto& arg : arguments) {
  if (!first_argument) result += delimiter;
  result += arg;
  first_argument = false;
 }
 return result;
}
std::string quoted(const Args& arguments) {
 Args values;
 for (const auto& value : arguments) values.push_back(shell_quote(value));
 return joined(values);
}
std::string replace(std::string value, std::string_view from, std::string_view to) {
 for (std::size_t at = 0; (at = value.find(from, at)) != std::string::npos; at += to.size()) value.replace(at, from.size(), to);
 return value;
}
Args words(std::string_view text) {
 std::istringstream stream{std::string(text)};
 Args result;
 for (std::string value; stream >> value;) result.push_back(value);
 return result;
}
Args split_zero(std::string_view text) { return support::split(text, '\0'); }
bool present(const std::string& path) {
 std::error_code error;
 return fs::exists(path, error);
}
bool symlink(const std::string& path) {
 std::error_code error;
 return fs::is_symlink(fs::symlink_status(path, error));
}
bool executable(const std::string& path) { return access(path.c_str(), X_OK) == 0; }
bool command_exists(const std::string& name) {
 if (name.find('/') != std::string::npos) return executable(name);
 for (const auto& dir : support::split(env("PATH"), ':'))
  if (executable((dir.empty() ? "." : dir) + "/" + name)) return true;
 return false;
}
std::string read_optional(const std::string& path) {
 try {
  return read_text(path);
 } catch (...) { return {}; }
}
std::string start_ticks(pid_t pid, pid_t expected_parent = -1) {
 const auto text = read_optional("/proc/" + std::to_string(pid) + "/stat");
 const auto end = text.rfind(") ");
 if (end == std::string::npos) return {};
 const auto fields = words(std::string_view(text).substr(end + 2));
 if (fields.size() < 20 || fields[0] == "Z" || (expected_parent >= 0 && fields[1] != std::to_string(expected_parent))) return {};
 return fields[19];
}
struct Fd {
 int value = -1;
 Fd() = default;
 explicit Fd(int fd) : value(fd) {
  if (fd < 0) throw std::runtime_error(std::strerror(errno));
 }
 Fd(const Fd&) = delete;
 Fd& operator=(const Fd&) = delete;
 Fd(Fd&& other) noexcept : value(std::exchange(other.value, -1)) {}
 Fd& operator=(Fd&& other) noexcept {
  if (this != &other) {
   reset();
   value = std::exchange(other.value, -1);
  }
  return *this;
 }
 ~Fd() { reset(); }
 void reset() {
  if (value >= 0) close(std::exchange(value, -1));
 }
};
struct ContainerUser {
 uid_t uid = getuid();
 gid_t gid = getgid();
 std::string target;
};
template <class Capture>
ContainerUser resolve_container_user(Capture&& capture) {
 ContainerUser selected;
 if (selected.uid != 0) return selected;
 selected.target = env("MMLTK_USER");
 if (!selected.target.empty()) {
  selected.uid = static_cast<uid_t>(std::stoul(capture(Args{"id", "-u", selected.target})));
  selected.gid = static_cast<gid_t>(std::stoul(capture(Args{"id", "-g", selected.target})));
 } else {
  for (const auto& line : support::lines(read_text("/etc/passwd"))) {
   const auto fields = support::split(line, ':');
   if (fields.size() < 7) continue;
   if (std::stoul(fields[2]) >= 1000 && !fields[6].ends_with("/nologin") && !fields[6].ends_with("/false")) {
    selected.target = fields[0];
    selected.uid = static_cast<uid_t>(std::stoul(fields[2]));
    selected.gid = static_cast<gid_t>(std::stoul(fields[3]));
    break;
   }
  }
 }
 return selected;
}
std::optional<ContainerUser> consume_bootstrap_handoff() {
 const auto descriptor = env("MMLTK_BOOTSTRAP_LOCK_FD");
 const auto checkout = env("MMLTK_BOOTSTRAP_CHECKOUT");
 const auto cache = env("MMLTK_BOOTSTRAP_CACHE");
 const auto stage = env("MMLTK_BOOTSTRAP_STAGE");
 for (const auto* name : {"MMLTK_BOOTSTRAP_LOCK_FD", "MMLTK_BOOTSTRAP_CHECKOUT", "MMLTK_BOOTSTRAP_CACHE", "MMLTK_BOOTSTRAP_STAGE"}) unsetenv(name);
 if (descriptor.empty()) return {};
 require(matches(descriptor, "[0-9]+"), "invalid bootstrap lock descriptor");
 const int raw = std::stoi(descriptor);
 require(raw > STDERR_FILENO, "invalid bootstrap lock descriptor");
 Fd lock(raw);
 require(fcntl(lock.value, F_SETFD, FD_CLOEXEC) == 0, "cannot adopt bootstrap lock descriptor");
 require(!checkout.empty() && fs::canonical(checkout) == fs::path(checkout) && within(cache, checkout + "/.cache") && fs::weakly_canonical(cache) == fs::path(cache) &&
          parent(stage) == checkout + "/build/.tools-generations" && fs::is_directory(stage),
  "invalid bootstrap tools paths");
 const auto lock_path = checkout + "/.cache/locks/tools.lock";
 struct stat inherited{}, expected{};
 require(fstat(lock.value, &inherited) == 0 && stat(lock_path.c_str(), &expected) == 0 && S_ISREG(inherited.st_mode) && inherited.st_dev == expected.st_dev && inherited.st_ino == expected.st_ino &&
          flock(lock.value, LOCK_EX | LOCK_NB) == 0,
  "invalid bootstrap tools lock");
 const auto selected = resolve_container_user([](const Args& args) {
  support::RunOptions options;
  options.capture_stdout = true;
  const auto result = support::run(args, options);
  if (result.exit_code) throw Exit{result.exit_code};
  return mmltk::tools::text::trim_newlines(result.out);
 });
 auto own = [&](const fs::path& path) {
  struct stat metadata{};
  require(lstat(path.c_str(), &metadata) == 0, "cannot inspect bootstrap tools path '" + path.string() + "'");
  if ((metadata.st_uid != selected.uid || metadata.st_gid != selected.gid) && lchown(path.c_str(), selected.uid, selected.gid) != 0)
   die("cannot own bootstrap tools path '" + path.string() + "': " + std::strerror(errno));
 };
 for (auto path = fs::path(cache) / "cmake"; within(path.string(), checkout + "/.cache"); path = path.parent_path()) own(path);
 for (const auto& path : {checkout + "/.cache/locks", lock_path, checkout + "/build", checkout + "/build/.tools-generations", checkout + "/build/tools", checkout + "/mmltk"}) own(path);
 require(fchmod(lock.value, 0664) == 0, "cannot set bootstrap tools lock permissions");
 for (const auto& tree : {cache + "/cmake/tools", stage}) {
  require(fs::canonical(tree) == fs::path(tree), "bootstrap tools tree must remain inside its owned path: " + tree);
  own(tree);
  for (const auto& entry : fs::recursive_directory_iterator(tree)) own(entry.path());
 }
 // Closing the inherited open-file description releases admission before the
 // wrapper takes checkout/cache locks; no child inherits the descriptor.
 return selected;
}
Fd anonymous_file() {
 std::string pattern = env("TMPDIR", "/tmp") + "/mmltk-native.XXXXXX";
 int fd = mkstemp(pattern.data());
 if (fd < 0) throw std::runtime_error("cannot create temporary file: " + std::string(std::strerror(errno)));
 unlink(pattern.c_str());
 fcntl(fd, F_SETFD, FD_CLOEXEC);
 return Fd(fd);
}
template <class Operation>
ssize_t checked_io(Operation&& operation) {
 for (;;) {
  const auto count = operation();
  if (count >= 0) return count;
  if (errno != EINTR) throw std::runtime_error(std::strerror(errno));
  interrupted();
 }
}
void reap(pid_t child) {
 while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
}
void write_fd(int fd, std::string_view text) {
 while (!text.empty()) {
  const auto count = checked_io([&] { return write(fd, text.data(), text.size()); });
  text.remove_prefix(static_cast<std::size_t>(count));
 }
}
std::string read_fd(int fd) {
 lseek(fd, 0, SEEK_SET);
 std::string result;
 std::array<char, 65536> buffer{};
 for (;;) {
  const auto count = checked_io([&] { return read(fd, buffer.data(), buffer.size()); });
  if (count == 0) return result;
  result.append(buffer.data(), static_cast<std::size_t>(count));
 }
}
int exit_status(int status) { return WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1; }
struct Result {
 int status = 0;
 std::string out;
};
struct Run {
 bool capture = false, quiet = false, stderr_quiet = false, merge = false, to_stderr = false;
 std::optional<std::string> input{};
 std::string input_file{};
 std::map<std::string, std::string> environment{};
};
struct Child {
 pid_t pid;
 std::string start;
};
class Wrapper {
 const support::ProductCpu cpu;
 support::CompilerCache compiler;
 std::string repo, host_workdir, self, cache, repository_cache, buildkit, fingerprints, locks, release_stage;
 std::string container_cache;
 std::string tools_image;
 std::string comparison_runtime, comparison_resume;
 std::string studio_directory;
 bool studio_reference{}, studio_smoke{};
 Args studio_cases;
 unsigned selection_crops{};
 std::string image_name, validation_image, build_image, toolchain_image, gcc_image, payload_image, runtime_base, ubuntu_image, ort_image, dependencies_image, analysis_image;
 std::string base_name, container_name, release_container, package_container, gui_container, test_build_container, test_run_container, tidy_container, cleanup_container, builder;
 std::string donor, cpu_list, mode = "initializing", wrapper_start;
 pid_t wrapper_pid = getpid();
 uid_t uid = getuid();
 gid_t gid = getgid();
 long jobs = 1;
 bool quiet_gui = false, producers_prepared = false, builder_ready = false, default_builder_ready = false, stale_cleaned = false;
 bool cleanup_armed = false, trace_enabled = false;
 std::string headless_cidfile;
 bool capture_rt = false, ordinary_capture = false;
 std::optional<CaptureTransport> capture_usb;
 std::optional<DesktopTransport> capture_desktop;
 bool qualify_capture{};
 static void transport_environment(Args& args, auto route) {
  constexpr bool camera = std::same_as<decltype(route), CaptureTransport>;
  static_assert(camera || std::same_as<decltype(route), DesktopTransport>);
  constexpr auto variable = camera ? "MMLTK_CAPTURE_TRANSPORT=" : "MMLTK_DESKTOP_TRANSPORT=";
  append(args, {"--env", variable + std::string(reflection::enum_name(route))});
 }
 void qualification_environment(Args& args) const {
  if (!qualify_capture) return;
  const bool usb = capture_usb == CaptureTransport::UsbVramDma;
  require(usb != (capture_desktop == DesktopTransport::DesktopVramDma), "qualification requires exactly one explicit VRAM transport");
  const auto name = usb ? reflection::enum_name(*capture_usb) : reflection::enum_name(*capture_desktop);
  append(args, {"--env", "MMLTK_QUALIFY_CAPTURE=" + std::string(name)});
 }
 std::string capture_node = "-1", local_capture_run;
 support::FileDescriptor capture_custody;
 unsigned capture_launch_sequence{};
 struct ContainerInstance {
  std::string id, capture_run;
 };
 ContainerInstance runtime_instance;
 static constexpr const char* instance_format = "{{.ID}} {{.Label \"com.mmltk.capture-run\"}}";
 bool gui = false, build = false, build_gui = false, protocol = false, bindings = false, export_shiftlut = false, update_gui = false, update_firefox = false;
 bool build_tools = false, tidy_tools = false;
 bool tidy = false, third_party = false, prepare_gui = false, test = false, declaration = false, cleanup_report = false, diagnose_io = false, diagnose_nvidia = false, diagnose_gpu = false;
 bool test_config_explicit = false, debugger = false, headless = false, upstream_tests = false, encoder_pretraining_tests = false, quantization_tests = false;
 std::string shiftlut_source, shiftlut_operation, declaration_operation, cleanup_profile, io_path, gpu_image = "runtime", suite, test_config = "release", test_executable;
 Args raw_endpoints;
 bool compilation_container{};
 Args original, passthrough, rewritten, test_args, test_environment, debugger_commands, declaration_args, nvidia_args, nvidia_configuration;
 Args mounts, groups, execution_args, container_command, active_container_names;
 std::string runtime_program;
 bool runtime_no_gpu = false;
 std::string gui_platform, gui_runtime = "/tmp/mmltk-gui-runtime", wayland_host, wayland_container, dbus_host, dbus_container, runtime_label;
 std::string trace_file, ccache_stats, sccache_stats, container_trace, container_ccache_stats, container_sccache_stats, firefox_trace, container_firefox_trace;
 std::string operation_log, test_registration, runtime_registration;
 // Tools admission survives exceptional child exits until finish settles the
 // owned container; a stack-local lock would unlock before cancellation.
 Fd checkout_lock, cache_lock, runtime_lock, tools_stage_lock, saved_stdout, saved_stderr;
 std::vector<pid_t> log_pids;
 std::vector<Child> processes, build_children;
 std::vector<std::pair<std::string, std::string>> daemon_mounts;
 bool mount_mapping_ready = false;
 pid_t active_docker = 0;
 bool done = false;
 static Args tool_arguments(Command selected, const Args& arguments = {}, std::string_view executable = "/workspace/build/tools/mmltk") {
  return native::self_invocation(selected, arguments, {}, executable);
 }
 static std::string tool_shell(Command selected) { return native::shell_invocation(selected, {}, {}, "/workspace/build/tools/mmltk"); }
 void diagnostic_tools(Args& args) { append(args, {"--volume", repo + "/build/tools:/opt/mmltk-tools:ro"}); }
 Result run(const Args& args, Run options = {}) {
  interrupted();
  require(!args.empty(), "empty wrapper process invocation");
  auto argv = support::detail::argument_pointers(args);
  Fd output, input, null;
  if (options.capture) output = anonymous_file();
  if (options.input) {
   input = anonymous_file();
   write_fd(input.value, *options.input);
   lseek(input.value, 0, SEEK_SET);
  } else if (!options.input_file.empty())
   input = Fd(open(options.input_file.c_str(), O_RDONLY | O_CLOEXEC));
  if (options.quiet || options.stderr_quiet) null = Fd(open("/dev/null", O_RDWR | O_CLOEXEC));
  std::cout.flush();
  std::cerr.flush();
  const pid_t pid = fork();
  if (pid < 0) die("cannot start process: " + std::string(std::strerror(errno)));
  if (pid == 0) {
   for (int number : {SIGHUP, SIGINT, SIGQUIT, SIGABRT, SIGPIPE, SIGTERM, SIGUSR1, SIGUSR2}) signal(number, SIG_DFL);
   if (input.value >= 0) dup2(input.value, STDIN_FILENO);
   if (options.capture)
    dup2(output.value, STDOUT_FILENO);
   else if (options.quiet)
    dup2(null.value, STDOUT_FILENO);
   else if (options.to_stderr)
    dup2(STDERR_FILENO, STDOUT_FILENO);
   if (options.merge)
    dup2(STDOUT_FILENO, STDERR_FILENO);
   else if (options.quiet || options.stderr_quiet)
    dup2(null.value, STDERR_FILENO);
   for (const auto& [name, value] : options.environment) setenv(name.c_str(), value.c_str(), 1);
   execvp(argv[0], argv.data());
   const int error = errno;
   const std::string message = "mmltk: " + args[0] + ": " + std::strerror(error) + "\n";
   write(STDERR_FILENO, message.data(), message.size());
   _exit(error == ENOENT ? 127 : 126);
  }
  processes.push_back({pid, start_ticks(pid, getpid())});
  if (!cancelling && cleanup_armed && (mode == "gui" || mode == "raw") && args.size() > 1 && args[0] == "docker" && args[1] == "exec") active_docker = pid;
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
   if (errno == EINTR) {
    if (cancelling && force_signal) stop_process(pid, start_ticks(pid, getpid()), getpid());
    interrupted();
    continue;
   }
   if (errno != ECHILD) die("wait failed: " + std::string(std::strerror(errno)));
   status = 1 << 8;
   break;
  }
  if (active_docker == pid) active_docker = 0;
  std::erase_if(processes, [pid](const Child& item) { return item.pid == pid; });
  interrupted();
  return {exit_status(status), options.capture ? read_fd(output.value) : std::string{}};
 }
 void must(const Args& args, Run options = {}) {
  const auto result = run(args, std::move(options));
  if (result.status) throw Exit{result.status};
 }
 Result capture(const Args& args, bool hide_error = false) { return run(args, {.capture = true, .stderr_quiet = hide_error}); }
 std::string get(const Args& args, bool hide_error = false) {
  const auto result = capture(args, hide_error);
  if (result.status) throw Exit{result.status};
  return mmltk::tools::text::trim_newlines(result.out);
 }
 std::string normalized(const fs::path& path) { return get({"realpath", "-m", "--", path.string()}); }
 std::string existing(const fs::path& path) { return get({"realpath", "-e", "--", path.string()}); }
 bool ok(const Args& args) { return run(args, {.quiet = true}).status == 0; }
 void resolve_daemon_mounts() {
  if (mount_mapping_ready) return;
  mount_mapping_ready = true;
  if (!present("/.dockerenv") || env("MMLTK_DOCKER_CONTAINER") == "host") return;
  const auto container = env("MMLTK_DOCKER_CONTAINER", env("HOSTNAME"));
  const auto inspection = run({"timeout", "--signal=KILL", "15s", "docker", "inspect", "--format", "{{json .Mounts}}", container}, {.capture = true, .stderr_quiet = true});
  require(!inspection.status, "cannot resolve invoking container mount mapping");
  const auto entries = support::json::parse(inspection.out);
  for (const auto& entry : entries) daemon_mounts.emplace_back(entry.at("Destination").get<std::string>(), entry.at("Source").get<std::string>());
  std::sort(daemon_mounts.begin(), daemon_mounts.end(), [](const auto& left, const auto& right) { return left.first.size() > right.first.size(); });
  require(!daemon_mounts.empty(), "invoking container has no daemon-visible bind mounts");
 }
 std::string daemon_path(const std::string& path) {
  for (const auto& [destination, source] : daemon_mounts)
   if (within(path, destination)) return source + path.substr(destination.size());
  require(daemon_mounts.empty() || path == "/" || path == "/dev" || starts(path, "/dev/"), "path is not visible through invoking container mounts: " + path);
  return path;
 }
 Args docker_args(Args args) {
  Args mapped;
  bool container_options = !args.empty() && args.front() == "run";
  for (std::size_t index = 0; index < args.size(); ++index) {
   mapped.push_back(args[index]);
   if (!container_options || index == 0) continue;
   if (!starts(args[index], "-")) {
    container_options = false;
    continue;
   }
   if (args[index] != "--volume") {
    const auto& option = args[index];
    const bool flag =
     option == "--rm" || option == "--init" || option == "--privileged" || option == "--read-only" || option == "-d" || option == "-i" || option == "-t" || option.find('=') != std::string::npos;
    if (!flag && index + 1 < args.size()) mapped.push_back(args[++index]);
    continue;
   }
   require(index + 1 < args.size(), "missing bind mount specification");
   resolve_daemon_mounts();
   const auto specification = args[++index];
   const auto separator = specification.find(':');
   require(separator != std::string::npos, "invalid bind mount specification");
   const auto source = specification.substr(0, separator);
   mapped.push_back(daemon_path(source) + specification.substr(separator));
   if (source == "/" && !daemon_mounts.empty()) {
    const auto destination_end = specification.find(':', separator + 1);
    const auto destination = specification.substr(separator + 1, destination_end - separator - 1);
    const auto mode = destination_end == std::string::npos ? ":rw" : specification.substr(destination_end);
    for (const auto& [local, host] : daemon_mounts) append(mapped, {"--volume", host + ":" + destination + local + mode});
   }
  }
  mapped.insert(mapped.begin(), "docker");
  return mapped;
 }
 Result docker(Args args, Run options = {}) { return run(docker_args(std::move(args)), std::move(options)); }
 void docker_must(Args args, Run options = {}) { must(docker_args(std::move(args)), std::move(options)); }
 std::string docker_get(Args args, bool hide_error = false) { return get(docker_args(std::move(args)), hide_error); }
 bool docker_ok(Args args) { return ok(docker_args(std::move(args))); }
 Args timeout(Args args, int seconds, bool foreground = true) {
  Args result{"timeout"};
  if (foreground) result.push_back("--foreground");
  append(result, {"--signal=KILL", std::to_string(seconds) + "s"});
  append(result, args);
  return result;
 }
 std::string sha(std::string data) {
  auto result = run({"sha256sum"}, {.capture = true, .input = std::move(data)});
  if (result.status) throw Exit{result.status};
  return result.out.substr(0, 64);
 }
 Args sorted_paths(Args paths) {
  std::string input;
  for (const auto& path : paths) {
   input += path;
   input.push_back('\0');
  }
  const auto result = run({"sort", "-z"}, {.capture = true, .input = std::move(input)});
  if (result.status) throw Exit{result.status};
  auto sorted = split_zero(result.out);
  if (!sorted.empty() && sorted.back().empty()) sorted.pop_back();
  return sorted;
 }
 std::string sha_files(const Args& paths) {
  Args command{"sha256sum"};
  append(command, paths);
  auto r = capture(command);
  if (r.status) throw Exit{r.status};
  return r.out;
 }
 std::string fingerprint(const Args& values, const Args& relative_files) {
  std::string data;
  for (const auto& value : values) data += value + "\n";
  Args paths;
  for (const auto& path : relative_files) paths.push_back(repo + "/" + path);
  if (!paths.empty()) data += sha_files(paths);
  return sha(std::move(data));
 }
 void quiet_log(const std::string& text) {
  if (!quiet_gui) log(text);
 }
 std::string user() const { return std::to_string(uid) + ":" + std::to_string(gid); }
 void owned_dirs(const Args& paths) {
  for (const auto& path : paths) {
   must({"install", "-d", "-m", "0755", path});
   chown(path.c_str(), uid, gid);
  }
 }
 std::string workspace_path(const fs::path& path, const std::string& checkout = "/workspace") const { return checkout + path.native().substr(repo.size()); }
 void own_compiler_dirs() { owned_dirs({compiler.cargo_home, compiler.cargo_target, compiler.ccache, compiler.firefox_obj, compiler.mozbuild, compiler.sccache}); }
 void cache_layout() {
  owned_dirs({cache, compiler.cmake / "release", buildkit, fingerprints, locks});
  own_compiler_dirs();
 }
 void compiler_cache_dirs() {
  own_compiler_dirs();
  owned_dirs({compiler.home, compiler.cmake, compiler.ccache_tmp, parent(release_stage), repo + "/build"});
 }
 void labels(Args& args, const std::string& label_mode) {
  append(args, {"--label", "com.mmltk.wrapper=1", "--label", "com.mmltk.repo=" + repo, "--label", "com.mmltk.owner-pid=" + std::to_string(wrapper_pid), "--label",
                "com.mmltk.owner-start=" + wrapper_start, "--label", "com.mmltk.mode=" + label_mode});
 }
 void prepare_lock(const std::string& path) {
  owned_dirs({parent(path)});
  const int descriptor = open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0664);
  if (descriptor < 0) die("cannot open lock file '" + path + "': " + std::strerror(errno));
  Fd fd(descriptor);
  chown(path.c_str(), uid, gid);
  chmod(path.c_str(), 0664);
  require(access(path.c_str(), R_OK | W_OK) == 0, "lock file '" + path + "' is not accessible to uid " + std::to_string(uid));
 }
 Fd lock_file(const std::string& path, int flags, const std::string& error = {}) {
  prepare_lock(path);
  Fd fd(open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC));
  interrupted();
  while (flock(fd.value, flags) != 0) {
   if (errno == EINTR) {
    interrupted();
    continue;
   }
   die(error.empty() ? "cannot lock '" + path + "'" : error);
  }
  interrupted();
  return fd;
 }
 void acquire_mutation() {
  if (checkout_lock.value >= 0) return;
  require(command_exists("flock"), "flock is required");
  prepare_lock(repository_cache + "/locks/runtime.lock");
  checkout_lock = lock_file(repository_cache + "/locks/checkout.lock", LOCK_EX | LOCK_NB, "another build, GUI build, test, or tidy invocation is already active in this checkout");
  cache_lock = lock_file(locks + "/cache-root.lock", LOCK_EX | LOCK_NB, "another invocation is already mutating cache root '" + cache + "'");
 }
 void release_mutation() {
  if (cache_lock.value >= 0) flock(cache_lock.value, LOCK_UN);
  cache_lock.reset();
  if (checkout_lock.value >= 0) flock(checkout_lock.value, LOCK_UN);
  checkout_lock.reset();
 }
 void release_runtime() {
  if (runtime_lock.value >= 0) flock(runtime_lock.value, LOCK_UN);
  runtime_lock.reset();
 }
 bool wait_pid(pid_t pid, int milliseconds) {
  const auto identity = start_ticks(pid);
  if (identity.empty()) return true;
  if (cancelling && force_signal && pid == active_docker) return false;
  Fd fd;
  const int raw_fd = static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
  if (raw_fd < 0) {
   if (errno == ESRCH) return true;
   const auto result = run({"timeout", "--foreground", "--signal=KILL", std::to_string(milliseconds / 1000.0) + "s", "pidwait", "-F", "/dev/stdin"}, {.input = std::to_string(pid) + "\n"});
   return !result.status || start_ticks(pid) != identity;
  }
  fd = Fd(raw_fd);
  pollfd item{fd.value, POLLIN, 0};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  for (;;) {
   const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
   const int result = poll(&item, 1, static_cast<int>(std::max<std::int64_t>(0, remaining)));
   if (result >= 0) return result > 0 || start_ticks(pid) != identity;
   if (errno != EINTR) return start_ticks(pid) != identity;
   if (cancelling && force_signal && pid == active_docker) return false;
   interrupted();
  }
 }
 void stop_process(pid_t pid, const std::string& expected, pid_t expected_parent = -1) {
  if (expected.empty() || start_ticks(pid, expected_parent) != expected) return;
  if (kill(pid, SIGSTOP)) return;
  for (const auto& child : words(read_optional("/proc/" + std::to_string(pid) + "/task/" + std::to_string(pid) + "/children"))) {
   const pid_t child_pid = static_cast<pid_t>(std::stol(child));
   stop_process(child_pid, start_ticks(child_pid, pid), pid);
  }
  if (start_ticks(pid, expected_parent) == expected) kill(pid, SIGKILL);
 }
 void terminate_builds() {
  for (const auto& child : build_children) stop_process(child.pid, child.start, getpid());
  std::vector<Child> owners{{wrapper_pid, wrapper_start}};
  owners.insert(owners.end(), build_children.begin(), build_children.end());
  for (const auto& owner : owners) {
   if (owner.start.empty() || (owner.pid == wrapper_pid && active_container_names.empty())) continue;
   Args args{
    "docker", "ps", "-a", "--no-trunc", "--format", instance_format, "--filter", "label=com.mmltk.owner-pid=" + std::to_string(owner.pid), "--filter", "label=com.mmltk.owner-start=" + owner.start
   };
   if (owner.pid == wrapper_pid)
    for (const auto& name : active_container_names) append(args, {"--filter", "name=^/" + name + "$"});
   const auto ids = run(timeout(args, 5, false), {.capture = true, .stderr_quiet = true});
   for (const auto& line : support::lines(ids.out)) {
    const auto fields = words(line);
    if (fields.empty()) continue;
    if (fields.size() > 1) settle_capture(fields[1]);
    run(timeout({"docker", "rm", "-f", fields[0]}, 5, false), {.quiet = true});
   }
  }
  for (const auto& child : build_children) { reap(child.pid); }
  build_children.clear();
  active_container_names.clear();
 }
 template <class Operation>
 Result owned_container(const std::string& name, Operation&& operation) {
  active_container_names = {name};
  remove_selected(name);
  const auto result = operation();
  // Keep registration on exceptional exits so wrapper shutdown can remove it.
  active_container_names.clear();
  return result;
 }
 Result owned_docker(const std::string& name, Args args, Run options = {}) {
  return owned_container(name, [&] { return docker(std::move(args), std::move(options)); });
 }
 void owned_docker_must(const std::string& name, Args args, Run options = {}) {
  auto r = owned_docker(name, std::move(args), std::move(options));
  if (r.status) throw Exit{r.status};
 }
 void task(std::function<void()> body) {
  std::cout.flush();
  std::cerr.flush();
  const auto pid = fork();
  require(pid >= 0, "cannot start parallel build worker");
  if (!pid) {
   processes.clear();
   build_children.clear();
   active_container_names.clear();
   pending_signal = 0;
   force_signal = 0;
   int result = 0;
   try {
    body();
   } catch (const Exit& error) { result = error.status; } catch (const Signal& signal) {
    result = cancel(signal.number);
   } catch (const std::exception& error) {
    log(error.what());
    result = 1;
   }
   std::cout.flush();
   std::cerr.flush();
   _exit(result);
  }
  build_children.push_back({pid, start_ticks(pid, getpid())});
 }
 void wait_tasks() {
  std::set<pid_t> remaining;
  for (const auto& child : build_children) remaining.insert(child.pid);
  while (!remaining.empty()) {
   int status;
   const auto pid = waitpid(-1, &status, 0);
   if (pid < 0) {
    if (errno == EINTR) {
     interrupted();
     continue;
    }
    die("parallel build wait failed");
   }
   if (!remaining.erase(pid)) continue;
   const int result = exit_status(status);
   if (result) {
    log("parallel build job failed with exit status " + std::to_string(result) + "; stopping its peer");
    terminate_builds();
    throw Exit{result};
   }
  }
  build_children.clear();
  active_container_names.clear();
 }
 int wait_one_task() {
  require(build_children.size() == 1, "expected one owned worker");
  int status = 0;
  while (waitpid(build_children[0].pid, &status, 0) < 0) {
   if (errno == EINTR) {
    interrupted();
    continue;
   }
   die("owned worker wait failed");
  }
  build_children.clear();
  active_container_names.clear();
  return exit_status(status);
 }
 void prepare_logging(std::string path) {
  if (path.empty()) {
   const auto now = std::time(nullptr);
   std::tm local{};
   localtime_r(&now, &local);
   std::ostringstream stamp;
   stamp << std::put_time(&local, "%Y%m%d-%H%M%S");
   path = repo + "/build/logs/mmltk-" + mode + "-" + stamp.str() + "-" + std::to_string(wrapper_pid) + ".log";
  } else if (!starts(path, "/"))
   path = host_workdir + "/" + path;
  fs::create_directories(parent(path));
  Fd file(open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666));
  chown(parent(path).c_str(), uid, gid);
  chown(path.c_str(), uid, gid);
  std::cout.flush();
  std::cerr.flush();
  saved_stdout = Fd(fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3));
  saved_stderr = Fd(fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3));
  for (const int stream : {STDOUT_FILENO, STDERR_FILENO}) {
   int descriptors[2];
   require(pipe2(descriptors, O_CLOEXEC) == 0, "cannot create transcript pipe");
   Fd reader(descriptors[0]), writer(descriptors[1]);
   const auto pid = fork();
   require(pid >= 0, "cannot start transcript capture");
   if (pid == 0) {
    signal(SIGPIPE, SIG_DFL);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    dup2(reader.value, STDIN_FILENO);
    dup2(stream == STDOUT_FILENO ? saved_stdout.value : saved_stderr.value, STDOUT_FILENO);
    dup2(saved_stderr.value, STDERR_FILENO);
    execlp("tee", "tee", "--output-error=warn", "-a", path.c_str(), static_cast<char*>(nullptr));
    _exit(127);
   }
   log_pids.push_back(pid);
   dup2(writer.value, stream);
  }
  operation_log = std::move(path);
  log("writing " + mode + " log to " + operation_log);
 }
 void append_trace(const support::json& record) {
  Fd fd(open(trace_file.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC));
  write_fd(fd.value, record.dump() + "\n");
 }
 void trace_event(const std::string& phase, const std::string& event, const std::string& result = {}) {
  if (!trace_enabled) return;
  const auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  support::json record{{"timestamp_ns", timestamp}, {"pid", getpid()}, {"phase", phase}, {"event", event}, {"result", result}};
  append_trace(record);
 }
 void traced(const std::string& phase, const std::function<void()>& body) {
  trace_event(phase, "start");
  try {
   body();
   trace_event(phase, "finish", "success");
  } catch (const Exit& failure) {
   trace_event(phase, "finish", "failure:" + std::to_string(failure.status));
   throw;
  } catch (const Signal& signal) {
   trace_event(phase, "finish", "failure:" + std::to_string(128 + signal.number));
   throw;
  } catch (...) {
   trace_event(phase, "finish", "failure:1");
   throw;
  }
 }
 void initialize_trace() {
  if (trace_file.empty()) return;
  if (!starts(trace_file, "/")) trace_file = host_workdir + "/" + trace_file;
  trace_file = normalized(trace_file);
  require(within(trace_file, repo, false), "MMLTK_BUILD_TRACE_FILE must stay under " + repo);
  owned_dirs({parent(trace_file)});
  { Fd file(open(trace_file.c_str(), O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC, 0666)); }
  chown(trace_file.c_str(), uid, gid);
  container_trace = "/workspace" + trace_file.substr(repo.size());
  firefox_trace = trace_file;
  if (firefox_trace.ends_with(".jsonl")) firefox_trace.resize(firefox_trace.size() - 6);
  firefox_trace += "-firefox-stage.jsonl";
  write_text(firefox_trace, "");
  chown(firefox_trace.c_str(), uid, gid);
  container_firefox_trace = "/workspace" + firefox_trace.substr(repo.size());
  for (auto [path, container_path, name] :
   {std::tuple{&ccache_stats, &container_ccache_stats, "MMLTK_CCACHE_STATS_FILE"}, std::tuple{&sccache_stats, &container_sccache_stats, "MMLTK_FIREFOX_SCCACHE_STATS_FILE"}}) {
   if (path->empty()) continue;
   *path = normalized(starts(*path, "/") ? *path : host_workdir + "/" + *path);
   require(within(*path, repo + "/build", false), std::string(name) + " must stay under " + repo + "/build");
   owned_dirs({parent(*path)});
   write_text(*path, "");
   chown(path->c_str(), uid, gid);
   *container_path = "/workspace" + path->substr(repo.size());
  }
  trace_enabled = true;
 }
 void stop_previous(const std::string& kind) {
  const Args modes = kind == "test" ? Args{"test"} : Args{"gui", "raw"};
  require(command_exists("docker"), "docker is not installed");
  std::vector<ContainerInstance> containers;
  Args registrations;
  std::map<pid_t, std::string> owners;
  for (const auto& old_mode : modes) {
   auto result =
    capture(timeout({"docker", "ps", "-a", "--no-trunc", "--filter", "label=com.mmltk.wrapper=1", "--filter", "label=com.mmltk.repo=" + repo, "--filter", "label=com.mmltk.mode=" + old_mode,
                     "--format", "{{.ID}} {{.Label \"com.mmltk.owner-pid\"}} {{.Label \"com.mmltk.owner-start\"}} {{.Label \"com.mmltk.capture-run\"}}"},
     15));
   require(!result.status, "could not enumerate previous " + kind + " containers");
   for (const auto& line : support::lines(result.out)) {
    const auto fields = words(line);
    if (fields.empty() || (fields.size() > 1 && fields[1] == std::to_string(wrapper_pid))) continue;
    containers.push_back({fields[0], fields.size() > 3 ? fields[3] : ""});
    if (fields.size() >= 3 && matches(fields[1], "[1-9][0-9]*") && matches(fields[2], "[0-9]+")) owners[static_cast<pid_t>(std::stol(fields[1]))] = fields[2];
   }
  }
  const std::string directory = repository_cache + "/locks";
  std::vector<std::string> pending_runs;
  if (present(directory))
   for (const auto& entry : fs::directory_iterator(directory)) {
    const auto name = entry.path().filename().string();
    if (!entry.is_regular_file() || !starts(name, kind + "-run-") || !name.ends_with(".owner")) continue;
    registrations.push_back(entry.path().string());
    const auto fields = words(read_optional(entry.path().string()));
    if (fields.size() >= 2 && matches(fields[0], "[1-9][0-9]*") && matches(fields[1], "[0-9]+") && fields[0] != std::to_string(wrapper_pid)) {
     owners[static_cast<pid_t>(std::stol(fields[0]))] = fields[1];
     if (fields.size() == 3 && fields[2].starts_with("capture-" + fields[0] + "-" + fields[1] + "-")) pending_runs.push_back(fields[2]);
    }
   }
  if (kind == "runtime")
   for (const auto& [pid, expected] : owners) {
    const auto live = start_ticks(pid);
    if (live == expected && std::stoull(live) > std::stoull(wrapper_start)) die("GUI launch was superseded by a newer runtime invocation");
   }
  for (const auto& [pid, expected] : owners)
   if (start_ticks(pid) == expected) {
    if (kind == "test" || !quiet_gui) log("stopping previous " + kind + " run pid=" + std::to_string(pid));
    kill(pid, SIGTERM);
   }
  for (const auto& token : pending_runs) settle_capture(token);
  if (kind == "runtime")
   for (const auto& [pid, expected] : owners)
    if (start_ticks(pid) == expected) wait_pid(pid, 15000);
  for (const auto& instance : containers) {
   settle_capture(instance.capture_run);
   run(timeout({"docker", "stop", "--time", "22", instance.id}, 25), {.quiet = true});
  }
  for (const auto& [pid, expected] : owners)
   if (start_ticks(pid) == expected && !wait_pid(pid, 5000)) {
    if (kind == "test" || !quiet_gui) log("forcing previous " + kind + " run to stop pid=" + std::to_string(pid));
    stop_process(pid, expected);
    require(wait_pid(pid, 5000), "previous " + kind + " wrapper did not stop");
   }
  for (const auto& instance : containers) run(timeout({"docker", "rm", "-f", instance.id}, 15), {.quiet = true});
  for (const auto& old_mode : modes) {
   auto result = capture(timeout({"docker", "ps", "-aq", "--filter", "label=com.mmltk.wrapper=1", "--filter", "label=com.mmltk.repo=" + repo, "--filter", "label=com.mmltk.mode=" + old_mode}, 15));
   require(!result.status, "could not verify previous " + kind + " container cleanup");
   require(trim(result.out).empty(), "previous " + kind + " containers remain; replacement did not start");
  }
  for (const auto& registration : registrations) fs::remove(registration);
 }
 void begin_test(const std::string& selected) {
  auto admission = lock_file(repository_cache + "/locks/test-admission.lock", LOCK_EX);
  if (selected == "all") stop_previous("test");
  test_registration = repository_cache + "/locks/test-run-" + std::to_string(wrapper_pid) + ".owner";
  write_text(test_registration, std::to_string(wrapper_pid) + " " + wrapper_start + "\n");
 }
 void acquire_runtime() {
  if (runtime_lock.value >= 0) return;
  require(command_exists("flock"), "flock is required");
  auto admission = lock_file(repository_cache + "/locks/runtime-admission.lock", LOCK_EX);
  const auto path = repository_cache + "/locks/runtime.lock";
  prepare_lock(path);
  runtime_lock = Fd(open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC));
  if (gui) {
   if (flock(runtime_lock.value, LOCK_EX | LOCK_NB)) {
    require(!prepare_gui, "GUI container preparation cannot start while a runtime invocation is active");
    ensure_docker();
    ensure_image();
    resolve_gui();
    stop_previous("runtime");
    // flock's bounded wait operates on the same open file description.
    const int flags = fcntl(runtime_lock.value, F_GETFD);
    fcntl(runtime_lock.value, F_SETFD, flags & ~FD_CLOEXEC);
    const int status = run({"flock", "-w", "5", "-x", std::to_string(runtime_lock.value)}).status;
    fcntl(runtime_lock.value, F_SETFD, flags);
    require(!status, "previous runtime did not release its lock; replacement GUI did not start");
   }
  } else
   require(flock(runtime_lock.value, LOCK_SH | LOCK_NB) == 0, "raw mmltk invocation cannot start while the GUI is active");
  runtime_registration = repository_cache + "/locks/runtime-run-" + std::to_string(wrapper_pid) + ".owner";
  write_text(runtime_registration, std::to_string(wrapper_pid) + " " + wrapper_start + "\n");
 }
 bool server_ready() { return docker_ok({"version", "--format", "{{.Server.Version}}"}); }
 std::optional<bool> nvidia_runtime;
 bool has_nvidia_runtime() {
  if (!nvidia_runtime) {
   const auto result = docker({"info", "--format", R"({{if index .Runtimes "nvidia"}}nvidia{{end}})"}, {.capture = true, .stderr_quiet = true});
   nvidia_runtime = result.status == 0 && trim(result.out) == "nvidia";
  }
  return *nvidia_runtime;
 }
 void graphics_devices(Args& args, const std::string& capabilities = "all") {
  // Docker's --gpus hook alone can inject libGLX_nvidia without its Vulkan ICD.
  if (has_nvidia_runtime()) args.push_back("--runtime=nvidia");
  append(args, {"--gpus", "all", "--env", "NVIDIA_DRIVER_CAPABILITIES=" + capabilities});
 }
 void stale_cleanup() {
  if (stale_cleaned) return;
  stale_cleaned = true;
  const auto ids =
   docker({"ps", "-a", "--no-trunc", "--format", instance_format, "--filter", "label=com.mmltk.wrapper=1", "--filter", "label=com.mmltk.repo=" + repo}, {.capture = true, .stderr_quiet = true});
  for (const auto& line : support::lines(ids.out)) {
   const auto fields = words(line);
   if (fields.empty()) continue;
   const auto& id = fields[0];
   auto owner = docker({"inspect", "--format", "{{ index .Config.Labels \"com.mmltk.owner-pid\" }}", id}, {.capture = true, .stderr_quiet = true});
   auto identity = docker({"inspect", "--format", "{{ index .Config.Labels \"com.mmltk.owner-start\" }}", id}, {.capture = true, .stderr_quiet = true});
   const auto owner_pid = trim(owner.out);
   const auto expected = trim(identity.out);
   if (matches(owner_pid, "[1-9][0-9]*") && !expected.empty() && start_ticks(static_cast<pid_t>(std::stol(owner_pid))) == expected) continue;
   quiet_log("removing orphaned wrapper container " + id);
   if (fields.size() > 1) settle_capture(fields[1]);
   docker({"rm", "-f", id}, {.quiet = true});
  }
 }
 void ensure_docker() {
  require(command_exists("docker"), "docker is not installed");
  if (server_ready()) {
   stale_cleanup();
   return;
  }
  quiet_log("docker daemon is unavailable; attempting a best-effort start");
  for (const auto& attempt : std::vector<Args>{
        {"systemctl", "--user", "start", "docker"}, {"systemctl", "start", "docker"}, {"service", "docker", "start"}, {"sudo", "-n", "systemctl", "--user", "start", "docker"},
        {"sudo", "-n", "systemctl", "start", "docker"}, {"sudo", "-n", "service", "docker", "start"}
       })
   if (ok(attempt)) break;
  require(server_ready(), "docker is still unavailable. Start dockerd, then rerun this command.");
  stale_cleanup();
 }
 void ensure_image() { require(docker_ok({"image", "inspect", image_name}), "image '" + image_name + "' is missing. Build it first with: ./mmltk --build"); }
 std::string image_id(const std::string& image) { return docker_get({"image", "inspect", image, "--format", "{{.Id}}"}); }
 std::string image_label(const std::string& image, const std::string& key) { return docker_get({"image", "inspect", image, "--format", "{{ index .Config.Labels \"com.mmltk." + key + "\" }}"}); }
 void verify_label(const std::string& image, const std::string& key, const std::string& expected) {
  const auto actual = image_label(image, key);
  require(actual == expected, "image '" + image + "' label '" + key + "' is '" + (actual.empty() ? "missing" : actual) + "', expected '" + expected + "'");
 }
 void ensure_builder(bool engine = false) {
  bool& ready = engine ? default_builder_ready : builder_ready;
  if (ready) return;
  require(docker_ok({"buildx", "version"}), "docker buildx is required");
  const auto name = engine ? "default" : builder;
  auto inspection = docker({"buildx", "inspect", name}, {.capture = true, .stderr_quiet = !engine, .merge = engine});
  if (inspection.status) {
   require(!engine, "failed to inspect Buildx builder 'default': " + trim(inspection.out));
   quiet_log("creating checkout-scoped Buildx builder '" + builder + "'");
   const auto creation = docker({"buildx", "create", "--name", builder, "--driver", "docker-container"}, {.capture = true, .merge = true});
   if (creation.status) {
    inspection = docker({"buildx", "inspect", builder}, {.capture = true, .stderr_quiet = true});
    require(!inspection.status, "failed to create Buildx builder '" + builder + "': " + trim(creation.out));
   }
  }
  if (!engine) {
   inspection = docker({"buildx", "inspect", builder}, {.capture = true});
   if (inspection.status) throw Exit{inspection.status};
  }
  std::string driver;
  for (const auto& line : support::lines(inspection.out))
   if (starts(line, "Driver:")) {
    auto fields = words(line);
    if (fields.size() > 1) driver = fields[1];
    break;
   }
  require(driver == (engine ? "docker" : "docker-container"),
   "Buildx builder '" + name + "' uses '" + (driver.empty() ? "unknown" : driver) + "', expected " + (engine ? "docker for Docker Engine image contexts" : "docker-container"));
  if (!engine) {
   auto result = docker({"buildx", "inspect", builder, "--bootstrap"}, {.capture = true});
   require(!result.status, "failed to bootstrap Buildx builder '" + builder + "'");
  }
  ready = true;
 }
 std::string image_alias(const std::string& component, const std::string& identity) {
  require(matches(identity, "sha256:[[:xdigit:]]{64}"), "image identity for '" + component + "' is not a Docker image ID: '" + identity + "'");
  auto alias = "mmltk-local-" + component + ":" + identity.substr(7);
  docker_must({"tag", identity, alias});
  verify_alias(alias, identity);
  return alias;
 }
 void verify_alias(const std::string& alias, const std::string& identity) {
  const auto result = docker({"image", "inspect", alias, "--format", "{{.Id}}"}, {.capture = true, .stderr_quiet = true});
  const auto actual = trim(result.out);
  require(!result.status && actual == identity, "local alias '" + alias + "' changed to '" + (actual.empty() ? "missing" : actual) + "', expected '" + identity + "'");
 }
 void cached_image(const std::string& selected_builder, const std::string& target, const std::string& tag, const std::string& dockerfile, const std::string& cache_name, const std::string& input,
  const std::string& context, Args extra = {}) {
  const auto event = cache_name == "runtime" ? "runtime_image" : "image:" + cache_name;
  const auto stamp = fingerprints + "/" + cache_name + ".sha256";
  std::string recorded_fingerprint;
  if (docker_ok({"image", "inspect", tag}))
   recorded_fingerprint = trim(docker({"image", "inspect", tag, "--format", "{{ index .Config.Labels \"com.mmltk.input-fingerprint\" }}"}, {.capture = true, .stderr_quiet = true}).out);
  if (recorded_fingerprint != input) {
   // A cancelled or alternate build can move the mutable tag while retaining
   // the exact previous image under an immutable local alias.
   const auto candidates = docker({"image", "ls", "--no-trunc", "--filter", "label=com.mmltk.input-fingerprint=" + input, "--format", "{{.ID}}"}, {.capture = true});
   if (!candidates.status) {
    std::set<std::string> identities;
    for (const auto& line : support::lines(candidates.out)) {
     const auto id = trim(line);
     if (matches(id, "sha256:[[:xdigit:]]{64}")) identities.insert(id);
    }
    if (identities.size() == 1U) {
     docker_must({"tag", *identities.begin(), tag});
     verify_alias(tag, *identities.begin());
     recorded_fingerprint = image_label(tag, "input-fingerprint");
    }
   }
  }
  if (docker_ok({"image", "inspect", tag}) && recorded_fingerprint == input) {
   owned_dirs({fingerprints});
   if (trim(read_optional(stamp)) != input) write_text(stamp, input + "\n");
   if (cache_name == "runtime") quiet_log("runtime image is current");
   trace_event(event, "cache_hit");
   return;
  }
  require(command_exists("docker"), "docker is not installed");
  Args cache_args;
  const auto image_cache = buildkit + "/" + cache_name;
  if (selected_builder == "default") {
   ensure_builder(true);
   owned_dirs({fingerprints});
  } else {
   ensure_builder();
   require(selected_builder == builder, "unsupported cached Buildx builder '" + selected_builder + "'");
   owned_dirs({fingerprints, image_cache});
   cache_args = {"--cache-to", "type=local,dest=" + image_cache + ",mode=max"};
   if (present(image_cache + "/index.json")) append(cache_args, {"--cache-from", "type=local,src=" + image_cache});
  }
  Args args{"buildx", "build", "--builder", selected_builder, "--progress=plain", "--load"};
  if (target != "-") {
   append(args, {"--target", target});
   quiet_log("building cached image '" + tag + "' from target '" + target + "'");
  } else
   quiet_log("building cached image '" + tag + "'");
  append(args, {"--tag", tag, "--file", dockerfile, "--build-arg", "MMLTK_IMAGE_FINGERPRINT=" + input});
  append(args, cache_args);
  append(args, extra);
  args.push_back(context);
  trace_event(event, "cache_miss");
  const int status = docker(std::move(args)).status;
  if (status) {
   log("failed to build cached image '" + tag + "' (exit " + std::to_string(status) + ")");
   throw Exit{status};
  }
  require(docker_ok({"image", "inspect", tag}), "image '" + tag + "' was not loaded");
  verify_label(tag, "input-fingerprint", input);
  write_text(stamp, input + "\n");
 }
 const support::json& payload_manifest() {
  static const auto manifest = support::json::parse(read_text(repo + "/docker/nvidia-payload.json"));
  return manifest;
 }
 std::string manifest_value(const std::string& key) {
  const auto& manifest = payload_manifest();
  const auto& source = manifest.at("versions").contains(key) ? manifest.at("versions") : manifest;
  return source.at(key).get<std::string>();
 }
 void nvidia_inputs() {
  const auto canonical = manifest_value("donor");
  donor = env("MMLTK_NVIDIA_DONOR_IMAGE", canonical);
  require(donor == canonical && std::regex_search(donor, std::regex("@sha256:[[:xdigit:]]{64}$")), "MMLTK_NVIDIA_DONOR_IMAGE must match the canonical immutable donor in docker/nvidia-payload.json");
  require(manifest_value("platform") == "linux/amd64", "NVIDIA payload requires Linux/amd64");
  const auto order = payload_manifest().at("library_order").get<Args>();
  require(
   order.size() == 4 && std::set<std::string>(order.begin(), order.end()) == std::set<std::string>{"cuda_root", "torch_root", "native_root", "tensorrt_root"}, "unexpected NVIDIA library order");
  Args roots;
  for (const auto& key : order) roots.push_back(manifest_value(key) + (key == "cuda_root" ? "/lib64" : "/lib"));
  nvidia_configuration = {
   "--build-arg", "MMLTK_NVCC_VERSION=" + payload_manifest().at("donor_metadata").at("nvcc_version").get<std::string>(), "--build-arg", "MMLTK_CUDA_ROOT=" + manifest_value("cuda_root"), "--build-arg",
   "MMLTK_PYTHON_ROOT=" + manifest_value("python_root"), "--build-arg", "MMLTK_NVIDIA_LIBRARY_PATH=" + joined(roots, ":"), "--build-arg", "MMLTK_CUDA_VERSION=" + manifest_value("cuda"), "--build-arg",
   "MMLTK_TORCH_VERSION=" + manifest_value("torch"), "--build-arg", "MMLTK_TENSORRT_VERSION=" + manifest_value("tensorrt")
  };
 }
 void verify_payload() {
  verify_label(payload_image, "nvidia-donor", donor);
  verify_label(payload_image, "payload-mode", "extraction");
 }
 void verify_nvidia(const std::string& image, const std::string& payload_mode) {
  verify_label(image, "nvidia-donor", donor);
  verify_label(image, "payload-mode", payload_mode);
  for (const auto* component : {"cuda", "torch", "tensorrt"}) verify_label(image, std::string(component) + "-version", manifest_value(component));
  verify_label(image, "nvcc-version", payload_manifest().at("donor_metadata").at("nvcc_version").get<std::string>());
 }
 void ensure_payload() {
  nvidia_inputs();
  const auto gcc = image_id(gcc_image), alias = image_alias("gcc16", gcc);
  const Args files{
   "docker/Dockerfile.nvidia", "docker/patches/gcc16-nvcc-string-substr.patch", "platform/gpu-dma/licenses/NCCL", "platform/gpu-dma/licenses/NCCL-ThirdParty", "platform/gpu-dma/licenses/VRAMShare",
   "docker/nvidia-payload.json", "platform/gpu-dma/nccl_source.py", "platform/gpu-dma/nccl_publication_check.cpp", "platform/gpu-dma/patches/nccl-distributed.patch",
   "platform/gpu-dma/patches/nccl-write-publication.patch", "platform/gpu-dma/provenance/nccl-source.sha256", "docker/materialize_nvidia_payload.py", "docker/nvidia_payload.py"
  };
  // Only the communication build and donor checks consume this lock here.
  // Kernel, USB and storage pins belong to the separate DMA package.
  const auto lock = support::read_json(repo + "/platform/gpu-dma/sources.lock.json");
  Args selection{"nvidia-payload", donor, gcc, lock.at("sources").at("nccl-vramshare").dump(), lock.at("distributed_sha256").dump(), lock.at("donor_sha256").dump()};
  for (const auto& file : files)
   if (lock.at("input_sha256").contains(file)) append(selection, {file, lock.at("input_sha256").at(file).get<std::string>()});
  const auto input = fingerprint(selection, files);
  cached_image("default", "payload", payload_image, repo + "/docker/Dockerfile.nvidia", "nvidia-payload", input, repo,
   {"--platform", manifest_value("platform"), "--build-context", "mmltk_gcc16=docker-image://" + alias, "--build-arg", "MMLTK_NVIDIA_DONOR_IMAGE=" + donor});
  verify_alias(alias, gcc);
  verify_payload();
 }
 void ensure_gcc() {
  cached_image(builder, "gcc16", gcc_image, repo + "/docker/Dockerfile.gcc", "gcc16", fingerprint({"gcc16", "ubuntu:24.04"}, {"docker/Dockerfile.gcc"}), repo,
   {"--build-arg", "MMLTK_GCC_BUILD_IMAGE=ubuntu:24.04"});
 }
 void ensure_ubuntu() {
  if (!docker_ok({"image", "inspect", "ubuntu:24.04"})) docker_must({"pull", "--platform", "linux/amd64", "ubuntu:24.04"}, {.to_stderr = true});
  require(docker_get({"image", "inspect", "ubuntu:24.04", "--format", "{{.Os}}/{{.Architecture}}"}) == "linux/amd64", "owned Ubuntu base requires Linux/amd64");
  const auto id = image_id("ubuntu:24.04"), alias = image_alias("ubuntu-source", id);
  cached_image("default", "ubuntu", ubuntu_image, repo + "/docker/Dockerfile.ubuntu", "ubuntu", fingerprint({"ubuntu", id}, {"docker/Dockerfile.ubuntu"}), repo,
   {"--build-context", "mmltk_ubuntu=docker-image://" + alias, "--build-arg", "MMLTK_UBUNTU_IDENTITY=" + id});
  verify_alias(alias, id);
  verify_label(ubuntu_image, "ubuntu-identity", id);
  verify_label(ubuntu_image, "ubuntu-source-identity", id);
 }
 void verify_ort() {
  verify_label(ort_image, "ubuntu-identity", image_id(ubuntu_image));
  verify_label(ort_image, "gcc-identity", image_id(gcc_image));
  verify_label(ort_image, "nvidia-payload-identity", image_id(payload_image));
 }
 void ensure_ort() {
  const auto ubuntu = image_id(ubuntu_image), gcc = image_id(gcc_image), payload = image_id(payload_image);
  verify_payload();
  const auto ua = image_alias("ubuntu", ubuntu), ga = image_alias("gcc16", gcc), pa = image_alias("nvidia-payload", payload);
  Args args{
   "--build-context", "mmltk_ubuntu=docker-image://" + ua, "--build-context", "mmltk_gcc16=docker-image://" + ga, "--build-context", "mmltk_nvidia_payload=docker-image://" + pa, "--build-arg",
   "MMLTK_UBUNTU_IDENTITY=" + ubuntu, "--build-arg", "MMLTK_GCC_IDENTITY=" + gcc, "--build-arg", "MMLTK_NVIDIA_PAYLOAD_IDENTITY=" + payload, "--build-arg",
   "MMLTK_ONNXRUNTIME_BUILD_JOBS=" + std::to_string(std::min(jobs, 12L)), "--build-arg", "MMLTK_NVIDIA_NATIVE_ROOT=" + manifest_value("native_root")
  };
  append(args, nvidia_configuration);
  cached_image("default", "onnxruntime", ort_image, repo + "/docker/Dockerfile.onnxruntime", "onnxruntime",
   fingerprint({"onnxruntime", ubuntu, gcc, payload}, {"docker/Dockerfile.onnxruntime", "docker/patches/onnxruntime-1.27.1-cuda-graph-capture.patch", "docker/patches/onnxruntime-1.27.1-gcc16.patch"}),
   repo, args);
  verify_alias(ua, ubuntu);
  verify_alias(ga, gcc);
  verify_alias(pa, payload);
  verify_ort();
 }
 void ensure_toolchain_base() {
  const auto gcc = image_id(gcc_image), ubuntu = image_id(ubuntu_image), ga = image_alias("gcc16", gcc), ua = image_alias("ubuntu", ubuntu);
  cached_image("default", "toolchain", toolchain_image, repo + "/docker/Dockerfile.core", "core-toolchain",
   fingerprint({"toolchain-base", gcc, ubuntu},
    {"docker/Dockerfile.core", "docker/patches/libdeflate-gcc16.patch", "docker/install_trunk.py", "docker/record_compiler_evidence.py", "src/frontend/iced/wasm-opt-wrapper"}),
   repo,
   {"--build-context", "mmltk_gcc16=docker-image://" + ga, "--build-context", "mmltk_ubuntu=docker-image://" + ua, "--build-arg", "MMLTK_GCC_IDENTITY=" + gcc, "--build-arg",
    "MMLTK_UBUNTU_IDENTITY=" + ubuntu});
  verify_alias(ga, gcc);
  verify_alias(ua, ubuntu);
  verify_label(toolchain_image, "gcc-identity", gcc);
  verify_label(toolchain_image, "ubuntu-identity", ubuntu);
 }
 void ensure_dependencies() {
  const auto id = image_id(toolchain_image), alias = image_alias("toolchain-base", id);
  Args arguments{"--build-context", "mmltk_toolchain_base=docker-image://" + alias, "--build-arg", "MMLTK_TOOLCHAIN_BASE_IDENTITY=" + id};
  for (const auto& [name, value] : cpu.bindings()) append(arguments, {"--build-arg", std::format("{}={}", name, value)});
  cached_image("default", "dependencies", dependencies_image, repo + "/docker/Dockerfile.dependencies", "dependencies",
   fingerprint({"dependencies", id, cpu.identity(), cpu.tune()}, {"docker/Dockerfile.dependencies"}), repo, arguments);
  verify_alias(alias, id);
  verify_label(dependencies_image, "toolchain-base-identity", id);
  verify_label(dependencies_image, "cpu-identity", cpu.identity());
 }
 void prepare_producers() {
  nvidia_inputs();
  ensure_builder(true);
  ensure_ubuntu();
  traced("gcc16", [&] { ensure_gcc(); });
  task([&] {
   traced("host_dependencies", [&] {
    ensure_toolchain_base();
    ensure_dependencies();
   });
  });
  task([&] {
   traced("nvidia_payload", [&] { ensure_payload(); });
   traced("onnxruntime", [&] { ensure_ort(); });
  });
  wait_tasks();
 }
 void ensure_build_image(bool refresh_tools = true) {
  nvidia_inputs();
  if (!producers_prepared) {
   prepare_producers();
   producers_prepared = true;
  }
  const auto base = image_id(toolchain_image), payload = image_id(payload_image), dependency = image_id(dependencies_image), ort = image_id(ort_image);
  verify_label(dependencies_image, "toolchain-base-identity", base);
  verify_label(dependencies_image, "cpu-identity", cpu.identity());
  verify_payload();
  verify_ort();
  const auto da = image_alias("dependencies", dependency), pa = image_alias("nvidia-payload", payload), oa = image_alias("onnxruntime", ort);
  const auto compilation = "sha256:" + fingerprint({"compilation", dependency, payload, ort}, {"docker/Dockerfile.toolchain", "docker/patches/gcc16-nvcc-string-substr.patch"});
  const std::map<std::string, std::string> identities{
   {"toolchain-base-identity", base}, {"compilation-identity", compilation}, {"dependencies-identity", dependency}, {"onnxruntime-identity", ort}, {"nvidia-payload-identity", payload}
  };
  if (!refresh_tools && docker_ok({"image", "inspect", build_image}) && std::ranges::all_of(identities, [&](const auto& item) { return image_label(build_image, item.first) == item.second; })) {
   verify_nvidia(build_image, "development");
   return;
  }
  Args args{
   "--build-context", "mmltk_dependencies=docker-image://" + da, "--build-context", "mmltk_nvidia_payload=docker-image://" + pa, "--build-context", "mmltk_onnxruntime=docker-image://" + oa,
   "--build-arg", "MMLTK_COMPILATION_IDENTITY=" + compilation, "--build-arg", "MMLTK_TOOLCHAIN_BASE_IDENTITY=" + base, "--build-arg", "MMLTK_DEPENDENCIES_IDENTITY=" + dependency, "--build-arg",
   "MMLTK_ONNXRUNTIME_IDENTITY=" + ort, "--build-arg", "MMLTK_NVIDIA_PAYLOAD_IDENTITY=" + payload, "--build-arg", "MMLTK_NVIDIA_DONOR_IMAGE=" + donor
  };
  append(args, nvidia_configuration);
  append(args, {"--build-context", "mmltk_tools=" + repo + "/build/tools"});
  cached_image("default", "-", build_image, repo + "/docker/Dockerfile.toolchain", "toolchain",
   fingerprint({"toolchain", base, dependency, payload, ort, trim(read_optional(repo + "/build/tools/.inputs.sha256"))},
    {"docker/Dockerfile.toolchain", "docker/patches/gcc16-nvcc-string-substr.patch", "docker/verify_nvidia_payload.py", "docker/nvidia_payload.py", "tools/toolchain/check_toolchain_invariants.cpp"}),
   repo, args);
  verify_alias(da, dependency);
  verify_alias(pa, payload);
  verify_alias(oa, ort);
  for (const auto& [key, id] : identities) verify_label(build_image, key, id);
  verify_nvidia(build_image, "development");
 }
 std::string prepare_stock_sources(const std::string& directory) {
  require(fs::canonical(directory) == directory && starts(directory, "/var/lib/mmltk-dma/maintenance/inputs/"), "invalid kernel maintenance input directory");
  const auto request = support::read_json(fs::path(directory) / "request.json");
  const auto fedora = request.at("fedora").get<std::string>();
  require(matches(fedora, "[0-9]+"), "invalid Fedora release");
  support::FileHasher hash;
  const auto source_image = build_image + "-stock-" + fedora;
  cached_image("default", "-", source_image, repo + "/platform/gpu-dma/Dockerfile.stock", "stock-kernel-source",
   fingerprint({"stock-kernel-source", fedora, hash(fs::path(directory) / "request.json")}, {"platform/gpu-dma/Dockerfile.stock", "platform/gpu-dma/prepare-stock"}), repo,
   {"--build-arg", "FEDORA_RELEASE=" + fedora, "--build-context", "kernel_inputs=" + directory});
  const auto output = repo + "/build/gpu-dma";
  owned_dirs({output});
  const auto name = release_container + "-stock";
  Args prepare{
   "run", "--rm", "--init", "--name", name, "--user", user(), "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--read-only", "--tmpfs", "/tmp:exec,nosuid,nodev", "--env", "HOME=/tmp",
   "--volume", directory + ":/maintenance:ro", "--volume", output + ":/output:rw", "--volume", repo + "/platform/gpu-dma:/source:ro"
  };
  labels(prepare, "kernel-source");
  const auto identity = image_id(source_image);
  prepare.push_back(identity);
  const auto prepared = owned_docker(name, prepare).status;
  if (prepared) throw Exit{prepared};
  return identity;
 }
 void build_dma_package(std::string maintenance = {}) {
  const auto target = support::dma::deployment();
  const bool ubuntu = target.at("platform") == "ubuntu";
  require(!ubuntu || maintenance.empty(), "Fedora kernel maintenance cannot target an Ubuntu deployment");
  if (maintenance.empty() && fs::is_regular_file(repo + "/build/gpu-dma/current")) {
   const auto selected = trim(read_text(repo + "/build/gpu-dma/current"));
   require(matches(selected, "[a-f0-9]{64}"), "invalid selected DMA package");
   const auto directory = fs::path(repo) / "build/gpu-dma" / selected;
   const auto prior = support::read_json(directory / "manifest.json");
   if (!ubuntu && prior.contains("stock")) maintenance = prior.at("stock").at("directory").get<std::string>();
   std::optional<support::json> verified;
   try {
    verified = support::dma::candidate(repo, false);
   } catch (const support::ToolError& error) { quiet_log("DMA package inputs changed: " + std::string(error.what())); }
   if (verified) {
    const auto development =
     docker_get({"run", "--rm", "--network=none", "--read-only", "--cap-drop=ALL", "--security-opt=no-new-privileges", "--entrypoint", "cat", build_image, "/usr/share/mmltk/nvidia-payload.json"});
    if (support::read_json(directory / "development.json") == support::json::parse(development)) {
     support::FileHasher hash;
     for (const auto& [name, expected] : prior.at("files").items()) {
      const fs::path relative(name);
      require(!relative.is_absolute() && std::ranges::find(relative, fs::path("..")) == relative.end(), "invalid cached DMA artifact path");
      const auto file = directory / relative;
      require(fs::is_regular_file(file) && fs::canonical(file) == file && expected == hash(file), "cached DMA artifact changed: " + name);
     }
     quiet_log("reusing verified DMA package " + verified->at("manifest_sha256").get<std::string>());
     return;
    }
   }
  }
  if (!maintenance.empty()) require(starts(maintenance, "/var/lib/mmltk-dma/maintenance/inputs/") && fs::canonical(maintenance) == maintenance, "invalid stock build inputs");
  const auto lock = support::dma::sources(repo);
  const auto base = image_id(build_image);
  const auto alias = image_alias("dma-development", base);
  const auto kernel = maintenance.empty() ? std::string{} : prepare_stock_sources(maintenance);
  const auto recipe = "platform/gpu-dma/" + std::string(kernel.empty() ? "Dockerfile" : "Dockerfile.stock-build");
  Args contexts{"--build-context", "mmltk_build=docker-image://" + alias};
  const auto kernel_alias = kernel.empty() ? std::string{} : image_alias("dma-kernel", kernel);
  if (!kernel.empty()) append(contexts, {"--build-context", "mmltk_kernel=docker-image://" + kernel_alias});
  const auto builder_image = build_image + "-dma";
  const auto input = fingerprint({"dma-builder", base, kernel}, {recipe});
  cached_image("default", "-", builder_image, repo + "/" + recipe, "dma-builder", input, repo, contexts);
  verify_alias(alias, base);
  if (!kernel.empty()) verify_alias(kernel_alias, kernel);
  const auto output = repo + "/build/gpu-dma";
  owned_dirs({output});
  const auto name = release_container + "-dma";
  Args args{
   "run", "--rm", "--init", "--name", name, "--user", user(), "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--read-only", "--tmpfs", "/tmp:exec,nosuid,nodev", "--env", "HOME=/tmp",
   "--volume", output + ":/output:rw", "--volume", repo + "/platform/gpu-dma:/source/platform/gpu-dma:ro", "--volume", repo + "/docker:/source/docker:ro"
  };
  for (const auto& [path, expected] : lock.at("prerequisites").items()) {
   if (ubuntu || !maintenance.empty()) continue;
   require(fs::is_regular_file(path) && fs::canonical(path) == path, "missing DMA build input " + path);
   append(args, {"--volume", path + ":" + path + ":ro"});
  }
  if (!maintenance.empty()) append(args, {"--volume", maintenance + ":/maintenance:ro"});
  labels(args, "gpu-dma-build");
  const auto id = image_id(builder_image);
  append(args, {id, std::to_string(jobs), id, target.dump()});
  if (!maintenance.empty()) args.push_back("/maintenance/request.json");
  const auto status = owned_docker(name, args).status;
  if (status) throw Exit{status};
 }
 int kernel_maintenance(const Args& arguments) {
  if (arguments.empty() || first(arguments) == "--help" || first(arguments) == "-h") {
   std::cout << "Usage: ./mmltk kernel --upgrade|--activate|--status|--restore|--reboot\n"
                "Upgrade stable Fedora packages, build the matching DMA kernel and NVIDIA modules in containers,\n"
                "install a verified initramfs and select the persistent default. The running boot need not be stock.\n"
                "--activate installs the built package for the existing frozen kernel request without resolving new updates.\n"
                "--restore selects the retained recovery deployment. --reboot requires a verified prepared boot.\n";
   return arguments.empty() ? 2 : 0;
  }
  require(arguments.size() == 1 && geteuid() == 0, "kernel maintenance requires root and one operation");
  require(support::dma::host_platform() == "fedora", "persistent kernel maintenance is Fedora-only, use --gpu-dma on Ubuntu");
  const auto operation = first(arguments);
  require(operation == "--upgrade" || operation == "--activate" || operation == "--status" || operation == "--restore" || operation == "--reboot", "unknown kernel maintenance operation");
  if (operation != "--status") prepare_logging(env("MMLTK_KERNEL_LOG_FILE"));
  const Args helper{"/usr/bin/python3", "-I", repo + "/platform/gpu-dma/host/upgrade"};
  auto invoke = [&](const Args& values) {
   auto command = helper;
   append(command, values);
   const auto result = run(command);
   if (result.status) throw Exit{result.status};
  };
  if (operation != "--upgrade" && operation != "--activate") {
   invoke({operation.substr(2)});
   return 0;
  }
  acquire_mutation();
  if (operation == "--upgrade") invoke({"prepare"});
  const auto pending = support::read_json("/var/lib/mmltk-dma/maintenance/pending.json");
  if (operation == "--upgrade") {
   ensure_docker();
   cache_layout();
   ensure_build_image(false);
   build_dma_package(pending.at("directory").get<std::string>());
  }
  invoke({"activate", repo, release_stage, pending.at("request_sha256").get<std::string>()});
  release_mutation();
  return 0;
 }
 int gpu_dma(const Args& arguments) {
  using support::dma::Action;
  if (arguments.empty() || first(arguments) == "--help" || first(arguments) == "-h") {
   std::cout << commands::gpu_dma_help;
   return arguments.empty() ? 2 : 0;
  }
  if (first(arguments) == "capture-prerequisite") {
   require(arguments.size() == 1, "capture-prerequisite takes no arguments");
   return run(tool_arguments(Command::diagnose_gpu_dma, arguments, self)).status;
  }
  if (first(arguments) == "peer-path") {
   require(arguments.size() == 3, "peer-path requires two PCI BDFs");
   return run(tool_arguments(Command::diagnose_gpu_dma, arguments, self)).status;
  }
  if (first(arguments) == "storage") {
   require(arguments.size() == 1, "storage takes no arguments");
   return run(tool_arguments(Command::prepare_dma_dataset, {}, self)).status;
  }
  if (first(arguments) == "admit-raw-target") {
   require(arguments.size() == 2 && geteuid() == 0 && matches(arguments[1], "[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}"), "root and an exact dedicated PARTUUID required");
   return run({"/usr/bin/python3", "-I", "/usr/local/lib/mmltk-dma/host/admit-raw-target", "--admit-dedicated-target", arguments[1]}).status;
  }
  const auto action = support::dma::parse(first(arguments));
  require(action == Action::enroll ? (arguments.size() == 2 || arguments.size() == 3) : arguments.size() == 1, "unexpected GPU DMA setup argument");
  if (action == Action::enroll) {
   require(geteuid() == 0 && matches(arguments[1], "[a-f0-9]{64}"), "root and reviewed package digest required");
   require(support::dma::candidate(repo, true).value("manifest_sha256", std::string{}) == arguments[1], "reviewed DMA package does not match this host");
   Args enroll{"/usr/bin/python3", "-I", repo + "/platform/gpu-dma/host/install", "enroll", arguments[1]};
   if (arguments.size() == 3) {
    require(package_complete(release_stage) && matches(arguments[2], "[a-f0-9]{64}"), "capture enrollment requires a complete staged release and reviewed browser-host SHA-256");
    append(enroll, {arguments[2], release_stage + "/bin/mmltk-browser-host"});
   }
   return run(timeout(enroll, 600)).status;
  }
  if (action == Action::build) {
   acquire_mutation();
   ensure_docker();
   cache_layout();
   ensure_build_image();
   build_dma_package();
   release_mutation();
   return 0;
  }
  if (action == Action::qualify || action == Action::verify)
   return run({self, "--test", "application-systems", "--executable", "mmltk_frameworks_gpu_tests", "--", "[dma_slots][dma_memory]"}).status;
  return run(tool_arguments(Command::diagnose_gpu_dma, {first(arguments), repo}, self)).status;
 }
 void ensure_runtime_base() {
  nvidia_inputs();
  if (!producers_prepared) {
   ensure_ubuntu();
   ensure_gcc();
   ensure_payload();
   ensure_ort();
  }
  const auto payload = image_id(payload_image), ubuntu = image_id(ubuntu_image), ort = image_id(ort_image);
  verify_payload();
  verify_ort();
  const auto pa = image_alias("nvidia-payload", payload), ua = image_alias("ubuntu", ubuntu), oa = image_alias("onnxruntime", ort);
  Args args{
   "--build-context", "mmltk_nvidia_payload=docker-image://" + pa, "--build-context", "mmltk_ubuntu=docker-image://" + ua, "--build-context", "mmltk_onnxruntime=docker-image://" + oa, "--build-arg",
   "MMLTK_NVIDIA_DONOR_IMAGE=" + donor, "--build-arg", "MMLTK_NVIDIA_PAYLOAD_IDENTITY=" + payload, "--build-arg", "MMLTK_UBUNTU_IDENTITY=" + ubuntu, "--build-arg", "MMLTK_ONNXRUNTIME_IDENTITY=" + ort
  };
  append(args, nvidia_configuration);
  cached_image("default", "runtime-base", runtime_base, repo + "/docker/Dockerfile.runtime-base", "runtime-base",
   fingerprint({"runtime-base", payload, ubuntu, ort}, {"docker/Dockerfile.runtime-base", "docker/verify_nvidia_payload.py", "docker/nvidia_payload.py"}), repo, args);
  verify_alias(pa, payload);
  verify_alias(ua, ubuntu);
  verify_alias(oa, ort);
  verify_label(runtime_base, "nvidia-payload-identity", payload);
  verify_label(runtime_base, "onnxruntime-identity", ort);
  verify_label(runtime_base, "ubuntu-identity", ubuntu);
  verify_nvidia(runtime_base, "runtime");
 }
 void ensure_analysis() {
  ensure_build_image();
  const auto build_id = image_id(build_image);
  const auto current = docker({"image", "inspect", analysis_image, "--format", "{{.Id}}"}, {.capture = true, .stderr_quiet = true});
  if (trim(current.out) != build_id || current.status) {
   quiet_log("tagging source-free toolchain as analysis image '" + analysis_image + "'");
   docker_must({"tag", build_image, analysis_image});
  }
 }
 std::string host_path(const std::string& value) {
  if (starts(value, "/host/")) return value;
  return "/host" + (starts(value, "/") ? value : normalized(host_workdir + "/" + value));
 }
 std::string benchmark_cache(std::string value) {
  if (starts(value, "/host/"))
   value.erase(0, 5);
  else if (!starts(value, "/"))
   value = host_workdir + "/" + value;
  value = normalized(value);
  require(within(value, repo), "--cache-dir must stay within " + repo);
  return "/host" + value;
 }
 static bool path_option(const std::string& name) {
  static const std::set<std::string> options{
   "--source-dir", "--output-dir", "--cache-dir", "--compiled", "--weights", "--class-layout", "--resume", "--onnx", "--tensorrt", "--output", "--input", "--save-engine", "--report-json", "--source",
   "--train-compiled", "--val-compiled", "--test-compiled", "--calibration-path", "--dist-store-file", "--file", "--start-at", "--log-file", "--log-dir", "source_dir", "output_dir", "compiled"
  };
  return options.contains(name);
 }
 void rewrite_args() {
  rewritten.clear();
  raw_endpoints.clear();
  compilation_container = !gui && runtime_program.empty() && support::dma::compiler_role(passthrough);
  if (gui) {
   for (const auto& item : fs::directory_iterator("/dev")) {
    if (!starts(item.path().filename().string(), "mmltk-nvme-") || item.path().filename() == "mmltk-nvme-admit") continue;
    try {
     const auto endpoint = support::dma::shard_destination(item.path());
     if (starts(endpoint, "/dev/")) raw_endpoints.push_back(endpoint);
    } catch (const std::exception&) { /* unavailable to this user */
    }
   }
   std::ranges::sort(raw_endpoints);
  }
  bool expect_path = false, expect_cache = false, expect_files = false;
  for (std::size_t i = 0; i < passthrough.size(); ++i) {
   if (support::dma::project_destination(passthrough, i, host_workdir, compilation_container, raw_endpoints, rewritten)) continue;
   const auto& arg = passthrough[i];
   if (expect_cache) {
    rewritten.push_back(benchmark_cache(arg));
    expect_cache = false;
    continue;
   }
   if (expect_path) {
    rewritten.push_back(host_path(arg));
    expect_path = false;
    continue;
   }
   if (expect_files) {
    if (!starts(arg, "--")) {
     rewritten.push_back(host_path(arg));
     continue;
    }
    expect_files = false;
   }
   if (starts(arg, "--cache-dir=")) {
    rewritten.push_back("--cache-dir=" + benchmark_cache(arg.substr(12)));
    continue;
   }
   if (arg == "--cache-dir") {
    rewritten.push_back(arg);
    expect_cache = true;
    continue;
   }
   if ((tidy || tidy_tools) && arg == "--file") {
    rewritten.push_back(arg);
    expect_files = true;
    continue;
   }
   if (starts(arg, "--") && arg.find('=') != std::string::npos) {
    const auto at = arg.find('=');
    const auto name = arg.substr(0, at);
    rewritten.push_back(path_option(name) ? name + "=" + host_path(arg.substr(at + 1)) : arg);
    continue;
   }
   if (path_option(arg)) {
    rewritten.push_back(arg);
    expect_path = true;
    continue;
   }
   rewritten.push_back(starts(arg, "/") ? host_path(arg) : arg);
  }
 }
 static void execution_policy(Args& args) {
  append(args, {"--cap-add", "SYS_NICE", "--cap-add", "IPC_LOCK", "--ulimit", "memlock=-1:-1", "--ulimit", "nice=40:40", "--ulimit", "rtprio=10:10"});
  struct stat info{};
  if (!stat("/dev/gdrdrv", &info) && S_ISCHR(info.st_mode)) append(args, {"--device", "/dev/gdrdrv"});
 }
 void settle_capture(const std::string& token) {
  if (token.empty()) return;
  require(matches(token, R"(capture-[0-9]+-[0-9]+-[0-9]+\.lease)"), "invalid capture run identity");
  support::capture_rt::CaptureRun::settle(fs::path(repository_cache) / "locks" / token);
 }
 void settle_local_capture(bool* clean_refusal = nullptr) {
  if (local_capture_run.empty()) return;
  support::capture_rt::CaptureRun::settle(fs::path(repository_cache) / "locks" / local_capture_run, capture_custody, clean_refusal);
  capture_custody.reset();
  local_capture_run.clear();
 }
 ContainerInstance selected_container(const std::string& name, bool owned = false) {
  Args args{"docker", "ps", "-a", "--no-trunc", "--filter", "name=^/" + name + "$", "--format", instance_format};
  if (owned) append(args, {"--filter", "label=com.mmltk.owner-pid=" + std::to_string(wrapper_pid), "--filter", "label=com.mmltk.owner-start=" + wrapper_start});
  const auto result = run(timeout(args, 5, false), {.capture = true, .stderr_quiet = true});
  auto fields = words(result.out);
  if (result.status || fields.empty()) return {};
  return {fields[0], fields.size() > 1 ? fields[1] : ""};
 }
 void remove_selected(const std::string& name) {
  const auto old = selected_container(name);
  if (old.id.empty()) return;
  settle_capture(old.capture_run);
  docker({"rm", "-f", old.id}, {.quiet = true});
 }
 void capture_mounts(Args& args) {
  require(local_capture_run.empty(), "previous capture run still holds wrapper custody");
  const auto token = "capture-" + std::to_string(wrapper_pid) + "-" + wrapper_start + "-" + std::to_string(++capture_launch_sequence) + ".lease";
  const auto path = repository_cache + "/locks/" + token;
  capture_custody = support::capture_rt::CaptureRun::create(path);
  local_capture_run = token;
  const auto& registration = test_registration.empty() ? runtime_registration : test_registration;
  require(!registration.empty(), "capture run has no wrapper owner registration");
  // Publish the lease before submitting docker run. Replacement can seal
  // it even when the daemon has not yet published a container ID.
  const auto next = registration + ".next";
  write_text(next, std::to_string(wrapper_pid) + " " + wrapper_start + " " + token + "\n");
  fs::rename(next, registration);
  resolve_daemon_mounts();
  auto source = "source=" + daemon_path(path);
  if (source.find_first_of(",\"") != std::string::npos) source = "\"" + replace(source, "\"", "\"\"") + "\"";
  append(args, {"--label", "com.mmltk.capture-run=" + local_capture_run, "--cgroupns", "host", "--mount", "type=bind,source=/sys/fs/cgroup,target=/sys/fs/cgroup", "--mount",
                "type=bind," + source + ",target=" + support::capture_rt::CaptureRun::mounted_path});
 }
 Args supervised(Args program) const {
  Args supplementary{std::to_string(gid)};
  for (std::size_t i = 1; i < groups.size(); i += 2) supplementary.push_back(groups[i]);
  Args arguments{std::to_string(uid), std::to_string(gid), joined(supplementary, ","), capture_node, "--"};
  append(arguments, program);
  return tool_arguments(Command::capture_isolation, arguments, "/opt/mmltk-tools/mmltk");
 }
 void native_environment(Args& args) {
  if (const char* devices = std::getenv("CUDA_VISIBLE_DEVICES")) append(args, {"--env", "CUDA_VISIBLE_DEVICES=" + std::string{devices}});
  for (const auto* name : {"GDRCOPY_USE_DMABUF_MMAP", "GDRCOPY_ENABLE_LOGGING", "GDRCOPY_LOG_LEVEL", "MMLTK_ANNOTATION_DIAGNOSTICS", "MMLTK_UPSCALE_ONNX_REFERENCE"})
   if (auto value = env(name); !value.empty()) append(args, {"--env", std::string(name) + "=" + value});
  for (const auto* name : {"MMLTK_GDR_TRACE_FILE", "MMLTK_NUMA_TRANSFER_TRACE_FILE"})
   if (auto value = env(name); !value.empty()) append(args, {"--env", std::string(name) + "=" + host_path(value)});
 }
 void logging_environment(Args& args, const std::string& logging_mode, const Args& program_args) {
  std::map<std::string, std::string> values, entries;
  const Args names{"MMLTK_LOG_LEVEL", "MMLTK_LOG_FILE", "MMLTK_LOG_DIR"};
  for (const auto& name : names)
   if (auto value = env(name); !value.empty()) {
    if (name != "MMLTK_LOG_LEVEL") value = host_path(value);
    values[name] = value;
    entries[name] = name + "=" + value;
   }
  if (logging_mode != "exec")
   for (const auto& entry : test_environment) {
    const auto name = entry.substr(0, entry.find('='));
    if (std::find(names.begin(), names.end(), name) != names.end()) {
     values[name] = entry.find('=') == std::string::npos ? env(name) : entry.substr(entry.find('=') + 1);
     entries[name] = entry;
    }
   }
  std::string level = values["MMLTK_LOG_LEVEL"];
  bool valid = matches(lower(level), "(trace|debug|info|warn|warning|error|err|critical|off)?"), destination = !values["MMLTK_LOG_FILE"].empty() || !values["MMLTK_LOG_DIR"].empty();
  for (std::size_t i = 0; valid && i < program_args.size(); ++i) {
   std::string option = program_args[i], value;
   const auto at = option.find('=');
   if (at != std::string::npos) {
    value = option.substr(at + 1);
    option.resize(at);
   } else if (option == "--log-level" || option == "--log-file" || option == "--log-dir") {
    if (++i == program_args.size()) continue;
    value = program_args[i];
   } else
    continue;
   if (option == "--log-level") {
    level = value.empty() ? values["MMLTK_LOG_LEVEL"] : value;
    valid = matches(lower(level), "(trace|debug|info|warn|warning|error|err|critical|off)?");
   } else if (option == "--log-file" || option == "--log-dir")
    destination = true;
  }
  const bool enabled = lower(level) != "off" && (level.empty() ? logging_mode == "wayland" : valid);
  if (enabled && !destination) {
   owned_dirs({repo + "/.mmltk-data/logs"});
   entries["MMLTK_LOG_DIR"] = "MMLTK_LOG_DIR=" + (logging_mode == "wayland" ? "/workspace/.mmltk-data/logs" : host_path(repo + "/.mmltk-data/logs"));
  }
  for (const auto& name : names)
   if (entries.contains(name)) append(args, {"--env", entries[name]});
 }
 void common_groups() {
  groups.clear();
  std::string name = env("MMLTK_USER");
  if (name.empty() && uid != getuid()) {
   if (auto* entry = getpwuid(uid)) name = entry->pw_name;
  }
  Args args{"id", "-G"};
  if (!name.empty()) args.push_back(name);
  auto ids = words(get(args));
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  for (const auto& id : ids) append(groups, {"--group-add", id});
  const auto video = capture({"getent", "group", "video"}, true);
  const auto fields = support::split(trim(video.out), ':');
  if (fields.size() >= 3 && !fields[2].empty()) append(groups, {"--group-add", fields[2]});
 }
 void infer_value(const std::string& name, const std::string& value, const std::string& suffix = {}) {
  if (!value.empty() && env(name).empty()) {
   setenv(name.c_str(), value.c_str(), 1);
   quiet_log("assuming " + name + "=" + value + suffix);
  }
 }
 void infer_gui() {
  Args proc_dirs;
  for (const auto& entry : fs::directory_iterator("/proc"))
   if (matches(entry.path().filename().string(), "[0-9]+")) proc_dirs.push_back(entry.path().string());
  std::sort(proc_dirs.begin(), proc_dirs.end());
  for (const auto& directory : proc_dirs) {
   struct stat info{};
   if (stat(directory.c_str(), &info) || info.st_uid != uid) continue;
   const auto text = read_optional(directory + "/environ");
   const auto entries = split_zero(text);
   for (const auto* name : {"XDG_RUNTIME_DIR", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"})
    if (env(name).empty())
     for (const auto& entry : entries)
      if (starts(entry, std::string(name) + "=")) {
       infer_value(name, entry.substr(std::strlen(name) + 1));
       break;
      }
   if (!env("XDG_RUNTIME_DIR").empty() && !env("WAYLAND_DISPLAY").empty() && !env("DBUS_SESSION_BUS_ADDRESS").empty()) break;
  }
  const auto default_runtime = "/run/user/" + std::to_string(uid);
  if (env("XDG_RUNTIME_DIR").empty() && fs::is_directory(default_runtime)) infer_value("XDG_RUNTIME_DIR", default_runtime);
  if (const auto runtime = env("XDG_RUNTIME_DIR"); !runtime.empty() && present(runtime + "/bus")) infer_value("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + runtime + "/bus");
  if (env("XDG_RUNTIME_DIR").empty() && starts(env("WAYLAND_DISPLAY"), "/")) infer_value("XDG_RUNTIME_DIR", parent(env("WAYLAND_DISPLAY")));
  if (env("WAYLAND_DISPLAY").empty()) {
   const auto runtime = env("XDG_RUNTIME_DIR");
   std::string display;
   if (!runtime.empty()) {
    if (present(runtime + "/wayland-0"))
     display = "wayland-0";
    else if (fs::is_directory(runtime)) {
     Args candidates;
     for (const auto& item : fs::directory_iterator(runtime)) {
      auto name = item.path().filename().string();
      if (starts(name, "wayland-") && !name.ends_with(".lock") && present(item.path().string())) candidates.push_back(name);
     }
     std::sort(candidates.begin(), candidates.end());
     if (!candidates.empty()) display = candidates[0];
    }
   }
   if (display.empty())
    infer_value("WAYLAND_DISPLAY", "wayland-0");
   else
    infer_value("WAYLAND_DISPLAY", display, " from " + runtime + "/" + display);
  }
 }
 void resolve_wayland() {
  infer_gui();
  const auto display = env("WAYLAND_DISPLAY"), runtime = env("XDG_RUNTIME_DIR");
  require(!display.empty(), "--gui requires WAYLAND_DISPLAY to be set on the host");
  require(!runtime.empty(), "--gui requires XDG_RUNTIME_DIR to be set on the host");
  wayland_host = starts(display, "/") ? display : runtime + "/" + display;
  require(present(wayland_host), "--gui requires the Wayland socket '" + runtime + "/" + display + "' to exist on the host");
  gui_platform = "wayland";
  wayland_container = gui_runtime + "/" + filename(wayland_host);
  dbus_host.clear();
  dbus_container.clear();
  const auto address = env("DBUS_SESSION_BUS_ADDRESS");
  if (starts(address, "unix:path=")) {
   const auto path = address.substr(10, address.find(',', 10) == std::string::npos ? std::string::npos : address.find(',', 10) - 10);
   if (present(path)) {
    dbus_host = path;
    dbus_container = gui_runtime + "/" + filename(path);
   } else
    log("warning: DBUS session bus socket '" + path + "' is unavailable; skipping DBUS session bus forwarding");
  }
 }
 void resolve_gui() {
  if (gui && gui_platform.empty()) resolve_wayland();
 }
 std::string tmpfs() const { return gui_runtime + ":rw,mode=700,uid=" + std::to_string(uid) + ",gid=" + std::to_string(gid); }
 void bind(const std::string& source, std::string target = {}, const std::string& access = "rw") {
  if (!present(source)) return;
  for (const auto& spec : mounts)
   if (within(source, spec.substr(0, spec.find(':')))) return;
  mounts.push_back(source + ":" + (target.empty() ? source : target) + ":" + access);
 }
 void prepare_mounts(bool workspace = false) {
  mounts.clear();
  if (workspace || gui) {
   // Keep devtmpfs live across camera reconnects. The devices controller
   // authorizes opens by type and number, including through alternate names.
   bind("/dev");
  } else if (!compilation_container)
   bind("/dev");
  if (!gui && !workspace) return;
  if (workspace && headless) {
   gui_platform = "wayland";
   wayland_container = gui_runtime + "/wayland-mmltk";
   return;
  }
  if (workspace)
   resolve_wayland();
  else
   resolve_gui();
  bind(wayland_host, wayland_container);
  if (!dbus_host.empty()) bind(dbus_host, dbus_container);
  if (fs::is_directory("/run/dbus")) bind("/run/dbus");
 }
 void append_gui_environment(Args& args) {
  append(args, {"--env", "XDG_SESSION_TYPE=" + gui_platform, "--env", "XDG_RUNTIME_DIR=" + gui_runtime, "--env", "GDK_BACKEND=wayland", "--env",
                "__EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/10_nvidia.json", "--env", "GBM_BACKEND=nvidia-drm", "--env", "WAYLAND_DISPLAY=" + filename(wayland_container), "--env",
                "__NV_PRIME_RENDER_OFFLOAD=" + env("__NV_PRIME_RENDER_OFFLOAD", "1")});
  const auto address = env("DBUS_SESSION_BUS_ADDRESS");
  if (!dbus_container.empty())
   append(args, {"--env", "DBUS_SESSION_BUS_ADDRESS=" + replace(address, "unix:path=" + dbus_host, "unix:path=" + dbus_container)});
  else if (!headless && starts(address, "unix:abstract="))
   append(args, {"--env", "DBUS_SESSION_BUS_ADDRESS=" + address});
  for (const auto* name : {"MMLTK_GUI_PIXEL_TRACE", "MMLTK_GUI_INSPECT_PORT", "MOZ_DRM_DEVICE", "MOZ_LOG", "WAYLAND_DEBUG"})
   if (!env(name).empty()) append(args, {"--env", std::string(name) + "=" + env(name)});
  for (const auto* name : {"MMLTK_GUI_TRACE_FILE", "MMLTK_FIREFOX_LOG_FILE"})
   if (!env(name).empty()) append(args, {"--env", std::string(name) + "=" + host_path(env(name))});
 }
 void compiler_devices(Args& args, bool graphical) {
  commands::compiler_devices(
   args, graphical, capture_rt, raw_endpoints, capture_rt && fs::is_directory("/sys/bus/usb/drivers/uvcvideo"), !capture_usb || capture_usb == CaptureTransport::UsbVramDma, ordinary_capture);
 }
 Args runtime_args(const Args& storage) {
  Args args{
   "run", "-d", "--init", "--name", container_name, "--entrypoint", "/bin/sh", "--network", "host", "--ipc", "host", "--user", user(), "--env", "HOME=/tmp/mmltk-home",
   "--label", "com.mmltk.runtime=" + runtime_label, "--volume", "/:/host:rw", "--workdir", "/host" + repo
  };
  if (runtime_no_gpu)
   append(args, {"--env", "NVIDIA_VISIBLE_DEVICES=void"});
  else
   graphics_devices(args);
  append(args, storage);
  if (compilation_container || gui)
   compiler_devices(args, gui);
  else
   args.push_back("--privileged");
  diagnostic_tools(args);
  if (capture_rt) capture_mounts(args);
  execution_policy(args);
  labels(args, mode);
  if (gui) append(args, {"--tmpfs", tmpfs()});
  common_groups();
  append(args, groups);
  for (const auto& mount : mounts) append(args, {"--volume", mount});
  append(args, {image_name, "-lc", "mkdir -p \"${HOME}\" && exec sleep infinity"});
  return args;
 }
 void ensure_container() {
  ensure_docker();
  ensure_image();
  prepare_mounts();
  Args specs{"image=" + image_id(image_name), (compilation_container || gui) ? "privileged=0,scoped-compiler=2" : "privileged=1", "user=" + user(), "home=/tmp/mmltk-home"};
  Args storage;
  specs.push_back("storage=" + support::dma::project_storage(storage, compilation_container || gui));
  specs.push_back(runtime_no_gpu ? "gpu=0" : "gpu=1");
  if (!runtime_no_gpu && has_nvidia_runtime()) specs.push_back("runtime=nvidia");
  if (gui)
   append(specs, {"gui=1", "gui_platform=" + gui_platform, "tmpfs=" + tmpfs()});
  else
   specs.push_back("gui=0");
  for (const auto& endpoint : raw_endpoints) {
   struct stat st{};
   require(!::lstat(endpoint.c_str(), &st) && S_ISCHR(st.st_mode) && st.st_uid == uid, "enrolled endpoint changed");
   specs.push_back("partition=" + endpoint + "/" + std::to_string(st.st_rdev) + "/" + std::to_string(st.st_ino));
  }
  for (const auto& mount : mounts) specs.push_back("mount=" + mount);
  if (capture_rt) specs.push_back("capture-rt=1");
  runtime_label = joined(specs, "|");
  runtime_instance = selected_container(container_name);
  auto discard = [&] {
   settle_capture(runtime_instance.capture_run);
   docker({"rm", "-f", runtime_instance.id}, {.quiet = true});
   runtime_instance = {};
  };
  if (!runtime_instance.id.empty() &&
      (capture_rt || trim(docker({"inspect", "--format", "{{ index .Config.Labels \"com.mmltk.runtime\" }}", runtime_instance.id}, {.capture = true, .stderr_quiet = true}).out) != runtime_label)) {
   quiet_log("recreating " + container_name + " for updated runtime configuration");
   discard();
  }
  if (!runtime_instance.id.empty()) {
   auto running = [&] { return trim(docker({"inspect", "--format", "{{.State.Running}}", runtime_instance.id}, {.capture = true, .stderr_quiet = true}).out) == "true"; };
   if (!running()) docker({"start", runtime_instance.id}, {.capture = true});
   if (!running()) discard();
  }
  if (runtime_instance.id.empty()) {
   auto args = runtime_args(storage);
   const auto started = docker(std::move(args), {.capture = true});
   if (started.status) throw Exit{started.status};
   runtime_instance = {trim(started.out), local_capture_run};
   require(!runtime_instance.id.empty(), "Docker did not return the new container ID");
   return;
  }
  if (gui)
   docker_must({"exec", "-u", "0", runtime_instance.id, "/bin/sh", "-lc",
                "mkdir -p " + shell_quote(gui_runtime) + " && chown " + shell_quote(user()) + " " + shell_quote(gui_runtime) + " && chmod 700 " + shell_quote(gui_runtime)},
    {.capture = true});
 }
 void prepare_invocation(const std::string& studio_site) {
  cleanup_armed = true;
  ensure_container();
  Args environment;
  native_environment(environment);
  append(environment, {"-e", "MMLTK_RFDETR_TEST_CACHE_DIR=/host" + cache + "/tests/rfdetr", "-e", "MMLTK_BENCHMARK_DATASET_CACHE_ROOT=/host" + cache + "/benchmark-dataset/v1"});
  logging_environment(environment, "exec", runtime_program.empty() ? rewritten : Args{});
  if (gui) {
   resolve_gui();
   append_gui_environment(environment);
   if (!env("MMLTK_GUI_INSPECT_PORT").empty() && !env("MMLTK_STUDIO_ELAPSED_MS").empty()) {
    for (const auto* name : {"MMLTK_STUDIO_ELAPSED_MS", "MMLTK_STUDIO_FIXTURE"})
     if (!env(name).empty()) append(environment, {"-e", std::string(name) + "=" + env(name)});
   }
   require(!docker({"exec", runtime_instance.id, "/bin/sh", "-lc", std::string(commands::contract), "mmltk-contract-check", "/opt/mmltk/share/mmltk/browser-app"}).status,
    "runtime image is missing the packaged browser host, browser-bundle verifier, Firefox runtime, GUI assets, or native protocol marker; rebuild with ./mmltk --build");
   require(
    !docker({"exec", runtime_instance.id, "/opt/mmltk/bin/mmltk-browser-bundle-contract", "verify", "/opt/mmltk/share/mmltk/browser-app", "/opt/mmltk/share/mmltk/browser-app/browser_protocol.marker"})
     .status,
    "the packaged GUI browser bundle contract is invalid or incompatible with the native host; rebuild with ./mmltk --build");
  }
  execution_args = {"exec", "-i"};
  if (capture_rt) append(execution_args, {"--user", "0"});
  if (ordinary_capture) append(execution_args, {"--env", "MMLTK_CAPTURE_ORDINARY=1"});
  if (capture_desktop) transport_environment(execution_args, *capture_desktop);
  if (capture_usb) transport_environment(execution_args, *capture_usb);
  qualification_environment(execution_args);
  const bool tty = isatty(0) && isatty(1);
  if (tty) execution_args.push_back("-t");
  append(execution_args, environment);
  append(execution_args, {"-w", "/host" + host_workdir, runtime_instance.id});
  container_command = tty ? Args{} : Args{"stdbuf", "-oL", "-eL"};
  if (!studio_site.empty()) append(container_command, {"/opt/mmltk/bin/mmltk-studio-compiler", "--preview", studio_site});
  container_command.push_back(runtime_program.empty() ? (gui ? "/opt/mmltk/bin/mmltk-browser-host" : "/opt/mmltk/bin/mmltk") : runtime_program);
  append(container_command, rewritten);
  if (capture_rt) container_command = supervised(std::move(container_command));
  if (gui) quiet_log("using packaged browser host and GUI bundle");
 }
 support::Environment compiler_environment(const std::string& checkout) const {
  return {
   {"HOME", workspace_path(compiler.home, checkout)}, {"CARGO_HOME", workspace_path(compiler.cargo_home, checkout)}, {"CARGO_TARGET_DIR", workspace_path(compiler.cargo_target, checkout)},
   {"CARGO_BUILD_JOBS", std::to_string(jobs)}, {"CCACHE_BASEDIR", checkout}, {"CCACHE_DIR", workspace_path(compiler.ccache, checkout)},
   {"CCACHE_TEMPDIR", workspace_path(compiler.ccache_tmp, checkout)}, {"CCACHE_NOHASHDIR", "1"}, {"CCACHE_MAXSIZE", "50G"}, {"CCACHE_SLOPPINESS", "pch_defines,time_macros"}
  };
 }
 Result toolchain_command(const std::string& command, const std::string& owned_name = {}, const std::string& capabilities = {}, Run options = {}) {
  compiler_cache_dirs();
  const auto identity = image_label(build_image, "compilation-identity");
  require(matches(identity, "sha256:[[:xdigit:]]{64}"), "build image lacks its validated compilation identity");
  Args args{"run", "--rm", "--init", "--pull", "never", "--security-opt", "seccomp=unconfined", "--cpuset-cpus", cpu_list, "--user", user()};
  const auto mozbuild = workspace_path(compiler.mozbuild);
  auto variables = compiler_environment("/workspace");
  variables.insert(
   {{"CMAKE_BUILD_PARALLEL_LEVEL", std::to_string(jobs)}, {"MMLTK_CONTAINER_CACHE_ROOT", workspace_path(compiler.compilation)}, {"MMLTK_CONTAINER_RELEASE_STAGE_ROOT", workspace_path(release_stage)},
    {"MMLTK_FIREFOX_CACHE_ROOT", workspace_path(compiler.firefox)}, {"MMLTK_JOBS", std::to_string(jobs)}, {"MMLTK_TOOLCHAIN_ID", identity}, {"MOZBUILD_STATE_PATH", mozbuild},
    {"SCCACHE_BASEDIRS", workspace_path(compiler.firefox_obj) + ":/workspace/third_party/firefox:" + mozbuild + "/sysroot-x86_64-linux-gnu"}, {"SCCACHE_DIR", workspace_path(compiler.sccache)},
    {"SCCACHE_CACHE_SIZE", "20G"}});
  append(args, {"--volume", repo + ":/workspace:rw", "--workdir", "/workspace", "--entrypoint", "/bin/bash"});
  labels(args, mode);
  if (!owned_name.empty()) append(args, {"--name", owned_name});
  for (const auto& [name, value] : std::vector<std::pair<std::string, std::string>>{
        {"MMLTK_PACKAGE_FINGERPRINT", env("MMLTK_PACKAGE_FINGERPRINT")}, {"MMLTK_CCACHE_STATS_FILE", container_ccache_stats}, {"MMLTK_FIREFOX_SCCACHE_STATS_FILE", container_sccache_stats},
        {"MMLTK_BUILD_TRACE_FILE", container_trace}, {"MMLTK_FIREFOX_STAGE_LOG_FILE", container_firefox_trace}
       })
   if (!value.empty()) variables.emplace(name, value);
  for (const auto& [name, value] : variables) append(args, {"--env", name + "=" + value});
  if (mode == "export-shiftlut") {
   append(args, {"--volume", shiftlut_source + ":/shiftlut-source:ro", "--env", "MMLTK_SHIFTLUT_MODE=" + shiftlut_operation});
   if (shiftlut_operation == "--verify-only") append(args, {"--gpus", "all", "--env", "NVIDIA_DRIVER_CAPABILITIES=compute,utility"});
  }
  if (!capabilities.empty()) {
   execution_policy(args);
   graphics_devices(args, capabilities);
  }
  explicit_test_environment(args, variables);
  append(args, {build_image, "-lc", command});
  return docker(std::move(args), std::move(options));
 }
 int owned_toolchain(const std::string& name, std::string_view command, const std::string& capabilities = {}, Run options = {}) {
  return owned_container(name, [&] { return toolchain_command(std::string(command), name, capabilities, std::move(options)); }).status;
 }
 void must_toolchain(const std::string& name, std::string_view command, const std::string& capabilities = {}, Run options = {}) {
  const auto status = owned_toolchain(name, command, capabilities, std::move(options));
  if (status) throw Exit{status};
 }
 std::string file_fingerprint(const std::string& root) {
  std::string data;
  auto emit = [&](std::string_view value) {
   data += value;
   data.push_back('\0');
  };
  auto member = [&](const std::string& path, const std::string& relative) {
   struct stat info{};
   require(lstat(path.c_str(), &info) == 0, "cannot stat '" + path + "'");
   std::ostringstream mode_string;
   mode_string << std::oct << (info.st_mode & 07777);
   emit(mode_string.str());
   if (!relative.empty()) emit(relative);
   if (S_ISLNK(info.st_mode)) {
    emit("link");
    emit(fs::read_symlink(path).string());
   } else {
    const auto sum = get({"sha256sum", "--", path});
    data += sum.substr(0, sum.find(' ')) + "\n";
   }
  };
  if (fs::is_directory(root)) {
   emit("directory");
   Args paths;
   for (const auto& item : fs::recursive_directory_iterator(root)) {
    std::error_code ec;
    const auto status = item.symlink_status(ec);
    if (fs::is_regular_file(status) || fs::is_symlink(status)) paths.push_back("./" + item.path().lexically_relative(root).string());
   }
   for (const auto& path : sorted_paths(std::move(paths))) member(root + "/" + path, path);
  } else if (fs::is_regular_file(root) || symlink(root)) {
   emit("file");
   member(root, {});
  } else
   data = "missing\n";
  return sha(std::move(data));
 }
 std::string package_hash(const std::string& path) { return get(tool_arguments(Command::runtime_package, {"path-fingerprint", path}, self)); }
 bool package_complete(const std::string& path) { return package::complete(path); }
 void firefox_build_input() {
  const auto identity = image_id(toolchain_image);
  require(image_label(build_image, "toolchain-base-identity") == identity, "final toolchain image does not identify its completed dependency image");
  std::string data;
  auto emit = [&](const std::string& value) {
   data += value;
   data.push_back('\0');
  };
  emit("mmltk-firefox-build-input-v4");
  emit(identity);
  emit(cpu.identity());
  emit(cpu.tune());
  for (const auto& [name, path] : std::vector<std::pair<std::string, std::string>>{
        {"desktop-build-definition", "src/entrypoints/desktop/firefox_runtime_build.cmake"}, {"firefox-build-command", "src/entrypoints/desktop/build_firefox_runtime.sh"},
        {"firefox-runtime-manifest", "src/entrypoints/desktop/firefox_runtime_files.txt"}
       }) {
   emit(name);
   emit(file_fingerprint(repo + "/" + path));
  }
  for (const Args& command :
   std::vector<Args>{{"git", "-C", repo, "rev-parse", "HEAD:third_party/firefox"}, {"git", "-C", repo, "diff", "--no-ext-diff", "--binary", "HEAD", "--", "third_party/firefox"}}) {
   const auto result = capture(command);
   if (result.status) throw Exit{result.status};
   data += result.out;
  }
  const auto untracked = capture({"git", "-C", repo, "ls-files", "--others", "--exclude-standard", "-z", "--", "third_party/firefox"});
  if (untracked.status) throw Exit{untracked.status};
  for (const auto& path : split_zero(untracked.out))
   if (!path.empty()) {
    emit("untracked");
    emit(path);
    emit(file_fingerprint(repo + "/" + path));
   }
  const auto hash = sha(std::move(data));
  const auto firefox_input = (compiler.firefox / "build-input.sha256").string();
  const auto next = firefox_input + ".next." + std::to_string(wrapper_pid);
  write_text(next, hash + "\n");
  if (read_optional(firefox_input) == hash + "\n")
   fs::remove(next);
  else {
   fs::rename(next, firefox_input);
   chown(firefox_input.c_str(), uid, gid);
   quiet_log("Firefox build inputs changed");
  }
 }
 std::string package_fingerprint() {
  const auto root = (compiler.cmake / "release").string();
  std::string data = "mmltk-release-package-v8\n" + image_id(build_image) + "\n" + sha_files({repo + "/tools/toolchain/runtime_package.cpp"});
  for (const auto& row : package::inventory()) {
   const std::string path(row.path), kind(row.source_kind), source(row.source_path);
   std::string source_root;
   if (kind == "release")
    source_root = root;
   else if (kind == "repository")
    source_root = repo + "/" + source;
   else if (kind == "firefox")
    source_root = compiler.firefox_obj / "dist/firefox";
   else if (kind == "browser")
    source_root = root + "/frontend/iced/dist";
   else if (kind == "image")
    continue;
   else
    die("unknown runtime package source '" + kind + "'");
   if (kind == "release" || kind == "repository") {
    for (auto entry : row.entries) {
     if (entry.starts_with('?')) entry.remove_prefix(1);
     data += path + "/" + std::string(entry) + " " + package_hash(source_root + "/" + std::string(entry)) + "\n";
    }
   } else {
    data += path + " " + package_hash(source_root) + "\n";
    if (kind == "browser") data += source + " " + package_hash(root + "/" + source) + "\n";
   }
  }
  Args installation_files;
  if (present(root))
   for (const auto& item : fs::recursive_directory_iterator(root))
    if (fs::is_regular_file(item.symlink_status()) && item.path().filename() == "cmake_install.cmake") installation_files.push_back(item.path().string());
  for (const auto& path : sorted_paths(std::move(installation_files))) data += path.substr(root.size() + 1) + " " + file_fingerprint(path) + "\n";
  return sha(std::move(data));
 }
 void runtime_image(const std::string& stage) {
  const auto root = (compiler.cmake / "release").string();
  require(read_optional(root + "/build.ninja").find("build mmltk_frontend_iced_bundle: phony") != std::string::npos &&
           read_optional(root + "/CMakeCache.txt").find("BUILD_MMLTK_BROWSER_HOST:BOOL=ON") != std::string::npos &&
           read_optional(root + "/CMakeCache.txt").find("BUILD_MMLTK_FIREFOX_RUNTIME:BOOL=ON") != std::string::npos,
   "release graph must enable the browser host, browser app, and owned Firefox runtime");
  require(package_complete(stage), "staged release is incomplete or contains test executables");
  const auto id = image_id(runtime_base);
  nvidia_inputs();
  verify_nvidia(runtime_base, "runtime");
  const auto package_result = capture(tool_arguments(Command::runtime_package, {"fingerprint", stage}, self));
  if (package_result.status) throw Exit{package_result.status};
  const auto input = sha("mmltk-runtime-image-v6\n" + id + "\n" + sha_files({repo + "/docker/Dockerfile.runtime", repo + "/tools/toolchain/runtime_package.cpp"}) + package_result.out +
                         trim(read_optional(repo + "/build/tools/.inputs.sha256"))),
             alias = image_alias("runtime-base", id);
  cached_image("default", "-", image_name, repo + "/docker/Dockerfile.runtime", "runtime", input, stage,
   {"--build-context", "mmltk_tools=" + repo + "/build/tools", "--build-arg", "MMLTK_RUNTIME_BASE_IMAGE=" + alias, "--build-arg", "MMLTK_RELEASE_FINGERPRINT=" + input, "--build-arg",
    "MMLTK_RUNTIME_BASE_IDENTITY=" + id});
  verify_alias(alias, id);
  require(image_label(image_name, "release-fingerprint") == input, "runtime image release fingerprint label does not match staged outputs");
  require(image_label(image_name, "runtime-base-identity") == id, "runtime image base identity label does not match " + runtime_base);
  verify_nvidia(image_name, "runtime");
 }
 void stage_release() {
  const auto input = package_fingerprint();
  if (package_complete(release_stage) && trim(read_optional(release_stage + "/.mmltk-package-fingerprint")) == input) {
   quiet_log("staged release is current");
   trace_event("package", "cache_hit");
   runtime_image(release_stage);
   return;
  }
  trace_event("package", "cache_miss");
  const auto next = release_stage + ".next";
  setenv("MMLTK_PACKAGE_FINGERPRINT", input.c_str(), 1);
  quiet_log("installing release into " + next);
  must_toolchain(package_container, commands::package);
  unsetenv("MMLTK_PACKAGE_FINGERPRINT");
  require(package_complete(next), "staged release is incomplete");
  require(trim(read_optional(next + "/.mmltk-package-fingerprint")) == input, "staged release fingerprint is incomplete");
  runtime_image(next);
  const auto previous = release_stage + ".previous";
  fs::remove_all(previous);
  if (present(release_stage)) fs::rename(release_stage, previous);
  fs::rename(next, release_stage);
  fs::remove_all(previous);
 }
 void prepare_tools(bool force) {
  const auto name = base_name + "-tools-bootstrap-" + std::to_string(wrapper_pid);
  const auto result = owned_container(name, [&] {
   return run({"bash", repo + "/tools/bootstrap/bootstrap_mmltk.sh", force ? "--build" : "--ensure", repo},
    {.environment = {{"MMLTK_BOOTSTRAP_CAPTURED", "1"}, {"MMLTK_BOOTSTRAP_CONTAINER", name}, {"MMLTK_BOOTSTRAP_OWNER_PID", std::to_string(wrapper_pid)}, {"MMLTK_BOOTSTRAP_USER", user()}}});
  });
  if (result.status) throw Exit{result.status};
 }
 void run_build() {
  acquire_mutation();
  prepare_tools(false);
  initialize_trace();
  trace_event("build", "start");
  if (trace_enabled) {
   support::json record{
    {"timestamp_ns", std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count()}, {"pid", getpid()}, {"phase", "jobs"}, {"event", "assigned"},
    {"cpus", cpu_list}, {"ninja", jobs}, {"cargo", jobs}, {"firefox", jobs}
   };
   append_trace(record);
  }
  try {
   traced("bootstrap", [&] {
    acquire_mutation();
    ensure_docker();
    cache_layout();
   });
   prepare_producers();
   producers_prepared = true;
   default_builder_ready = true;
   active_container_names = {release_container};
   remove_selected(release_container);
   task([&] {
    traced("release_ninja", [&] {
     ensure_build_image();
     firefox_build_input();
     quiet_log("building the unified Release Ninja graph with " + std::to_string(jobs) + " workers on CPUs " + cpu_list);
     const auto result = toolchain_command(std::string(commands::release_ninja), release_container);
     if (result.status) throw Exit{result.status};
    });
   });
   task([&] { traced("runtime_base", [&] { ensure_runtime_base(); }); });
   wait_tasks();
   traced("package", [&] { stage_release(); });
   release_mutation();
   trace_event("build", "finish", "success");
  } catch (const Exit& error) {
   trace_event("build", "finish", "failure:" + std::to_string(error.status));
   throw;
  }
 }
 void generation(bool application) {
  acquire_mutation();
  ensure_docker();
  cache_layout();
  ensure_build_image();
  if (!application) firefox_build_input();
  quiet_log(application ? "generating typed application bindings" : "generating Protocol-17 cross-language bindings and fixtures");
  must_toolchain(release_container + (application ? "-application-bindings-generation" : "-protocol-generation"), application ? commands::bindings : commands::protocol);
  release_mutation();
 }
 void gui_build() {
  acquire_mutation();
  ensure_docker();
  cache_layout();
  ensure_build_image();
  quiet_log("building iced Release bundle into " + compiler.cmake.native() + "/gui/frontend/iced/dist");
  must_toolchain(gui_container, commands::gui_build);
  release_mutation();
 }
 void lock_update(bool firefox_owner) {
  acquire_mutation();
  ensure_docker();
  cache_layout();
  ensure_build_image();
  if (firefox_owner)
   log("refreshing the Firefox dependency lock from vendored sources");
  else
   quiet_log("updating iced dependency lock for the native browser test graph");
  must_toolchain(firefox_owner ? release_container + "-lock" : gui_container, firefox_owner ? commands::firefox_lock : commands::gui_lock);
  release_mutation();
 }
 void run_tidy() {
  prepare_logging(env("MMLTK_TIDY_LOG_FILE"));
  setenv("MMLTK_TIDY_LOG_FILE", operation_log.c_str(), 1);
  setenv("MMLTK_TIDY_TEE_STARTED", "1", 1);
  acquire_mutation();
  Args common_options, tool_files, product_files;
  std::string resume;
  bool files = false, only_product_resume = false;
  auto relative = [&](std::string path) {
   if (path.starts_with("/host")) path.erase(0, 5);
   if (path.starts_with(repo + "/")) path.erase(0, repo.size() + 1);
   return path;
  };
  std::optional<std::set<std::string>> registered_tools;
  auto standalone_source = [&](const std::string& path) {
   if (!path.starts_with("tools/")) return false;
   if (!registered_tools) {
    const auto tools_lock = lock_file(repository_cache + "/locks/tools.lock", LOCK_EX);
    registered_tools.emplace();
    const auto database = compiler.tools / "compile_commands.json";
    require(fs::is_regular_file(database), "tools compile database is missing; run ./mmltk --build-tools");
    for (const auto& entry : support::json::parse(read_text(database))) {
     auto file = entry.at("file").get<std::string>();
     if (file.starts_with("/workspace/"))
      file.erase(0, 11);
     else
      file = relative(std::move(file));
     registered_tools->insert(std::move(file));
    }
   }
   return registered_tools->contains(path);
  };
  for (std::size_t index = 0; index < rewritten.size(); ++index) {
   const auto& argument = rewritten[index];
   if (argument == "--file") {
    require(!files && resume.empty(), "--file may occur once and cannot be combined with --start-at");
    files = true;
    require(index + 1 < rewritten.size() && !starts(rewritten[index + 1], "--"), "--file requires a source path");
    while (index + 1 < rewritten.size() && !starts(rewritten[index + 1], "--")) {
     const auto path = relative(rewritten[++index]);
     (standalone_source(path) ? tool_files : product_files).push_back(path);
    }
   } else if (argument == "--start-at") {
    require(!files && resume.empty(), "--start-at may occur once and cannot be combined with --file");
    require(index + 1 < rewritten.size() && !starts(rewritten[index + 1], "--"), "--start-at requires a file path");
    resume = relative(rewritten[++index]);
    only_product_resume = !standalone_source(resume);
   } else
    common_options.push_back(argument);
  }
  require(!tidy_tools || (!only_product_resume && product_files.empty()),
   "--tidy-tools selects only the standalone driver graph; use --tidy for product-owned units and the oracle/Wayland image build for their isolated units");
  const bool rust_only = std::find(common_options.begin(), common_options.end(), "--rust-only") != common_options.end();
  require(!tidy_tools || !rust_only, "--tidy-tools does not select Rust sources");
  require(!tidy_tools || !third_party, "--tidy-tools does not select third_party sources");
  auto selection_options = [&](const Args& selected, bool tools) {
   Args result = common_options;
   if (!selected.empty()) {
    result.push_back("--file");
    append(result, selected);
   }
   if (!resume.empty() && tools != only_product_resume) append(result, {"--start-at", resume});
   return result;
  };
  const auto tool_options = selection_options(tool_files, true), product_options = selection_options(product_files, false);
  if (!rust_only && !only_product_resume && (!files || !tool_files.empty())) {
   must({"bash", repo + "/tools/bootstrap/bootstrap_mmltk.sh", "--image", repo}, {.environment = {{"MMLTK_BOOTSTRAP_CAPTURED", "1"}}});
   tools_stage_lock = lock_file(repository_cache + "/locks/tools.lock", LOCK_EX);
   owned_dirs({cache, compiler.tools.parent_path(), compiler.tools});
   Args args{
    "run", "--rm", "--init", "-i", "--name", tidy_container, "--user", user(), "--volume", repo + ":/workspace:rw", "--workdir", "/workspace", "--env", "HOME=/tmp", "--env",
    "MMLTK_REPO_ROOT=/workspace", "--env", "MMLTK_TIDY_BUILD_DIR=" + workspace_path(compiler.tools), "--env", "MMLTK_TIDY_LOG_FILE=" + operation_log, "--env", "MMLTK_TIDY_TEE_STARTED=1",
    "--entrypoint", "/workspace/build/tools/mmltk"
   };
   labels(args, mode);
   diagnostic_tools(args);
   args.push_back(tools_image);
   append(args, tail(tool_arguments(Command::run_static_analysis, {"--tools-only"})));
   append(args, tool_options);
   owned_docker_must(tidy_container, args);
   tools_stage_lock.reset();
  }
  if (tidy_tools || (files && product_files.empty())) {
   release_mutation();
   return;
  }
  ensure_docker();
  ensure_analysis();
  compiler_cache_dirs();
  common_groups();
  Args args{"run", "--rm", "--init", "-i", "--name", tidy_container, "--security-opt", "seccomp=unconfined"};
  labels(args, mode);
  if (isatty(0) && isatty(1)) args.push_back("-t");
  append(args, {"--user", user()});
  const auto checkout = "/host" + repo;
  for (const auto& [name, value] : compiler_environment(checkout)) append(args, {"--env", name + "=" + value});
  append(args, {"--env", "MMLTK_REPO_ROOT=" + checkout, "--env", "MMLTK_TIDY_BUILD_DIR=" + workspace_path(compiler.cmake / "analysis", checkout), "--env", "MMLTK_TIDY_LOG_FILE=/host" + operation_log,
                "--env", "MMLTK_TIDY_TEE_STARTED=1"});
  append(args, {"--volume", "/:/host:rw", "--workdir", "/host" + host_workdir});
  support::dma::project_storage(args, false);
  append(args, groups);
  append(args, {"--entrypoint", "/host" + repo + "/build/tools/mmltk", analysis_image});
  append(args, tail(tool_arguments(Command::run_static_analysis)));
  if (third_party) args.push_back("--third_party");
  append(args, product_options);
  owned_docker_must(tidy_container, args);
  release_mutation();
 }
 int declaration_tool(std::string operation, Args arguments) {
  Command selected = Command::generate_cleanup_json;
  std::string configure;
  Args args{"--raw-cpd"};
  if (operation == "format") {
   selected = Command::format_declarations;
   args.clear();
  } else if (operation == "includes") {
   selected = Command::audit_includes;
   args.clear();
   if (first(arguments) == "--refresh") {
    arguments = tail(arguments);
    configure = commands::configure_release;
   }
  }
  append(args, arguments);
  args = tool_arguments(selected, args);
  acquire_mutation();
  if (operation == "includes") owned_dirs({repo + "/output"});
  ensure_docker();
  cache_layout();
  ensure_build_image();
  const int status = owned_toolchain(cleanup_container, "set -euo pipefail; " + configure + quoted(args));
  release_mutation();
  return status;
 }
 int cleanup_tool_tests(const Args& arguments) {
  require(arguments.empty() || (arguments.size() == 2 && arguments[0] == "--test-name-pattern" && !arguments[1].empty()), "cleanup-tool accepts only --test-name-pattern PATTERN");
  std::string command = "set -uo pipefail; status=0; ";
  for (auto selected : {Command::test_generate_cleanup_json, Command::test_format_declarations, Command::test_review_candidates, Command::test_audit_includes})
   command += quoted(tool_arguments(selected, arguments)) + " || status=$?; ";
  command += "exit ${status}";
  acquire_mutation();
  ensure_docker();
  cache_layout();
  ensure_build_image();
  quiet_log("running cleanup and declaration tooling fixture tests");
  const int status = owned_toolchain(test_run_container, command);
  release_mutation();
  return status;
 }
 void cleanup_reports(const std::string& profile) {
  require(profile == "cpp" || profile == "frontend" || profile == "tools" || profile == "all", "--cleanup-report requires cpp, frontend, tools, or all");
  acquire_mutation();
  ensure_docker();
  cache_layout();
  ensure_build_image();
  for (const auto& selector : profile == "all" ? Args{"cpp", "frontend", "tools"} : Args{profile}) {
   quiet_log("generating " + selector + " cleanup report");
   must_toolchain(cleanup_container, "set -euo pipefail\n" + tool_shell(Command::generate_cleanup_json) + " --" + selector);
  }
  release_mutation();
 }
 std::string existing_diagnostic_image(const std::string& image, const std::string& daemon_message, const std::string& missing_message = {}) {
  require(command_exists("docker"), "docker is not installed");
  require(server_ready(), daemon_message);
  auto result = docker({"image", "inspect", image, "--format", "{{.Id}}"}, {.capture = true, .stderr_quiet = true});
  require(!result.status, missing_message.empty() ? "diagnostic requires existing image '" + image + "'" : missing_message);
  return trim(result.out);
 }
 int log_tool(bool fixture, const Args& arguments) {
  require(repo.find(':') == std::string::npos, "--logs repository path cannot contain ':'");
  const bool tools_ownership = fixture && arguments == Args{"--tools-ownership"};
  const auto id =
   existing_diagnostic_image(build_image, "docker daemon is unavailable; log tooling did not start", "log tooling requires existing image '" + build_image + "'; no image was built or pulled");
  const auto name = container_name + "-logs";
  Args args{
   "run", "--rm", "--init", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--user", tools_ownership ? "0:0" : user(), "--env",
   "PYTHONDONTWRITEBYTECODE=1", "--env", "MMLTK_LOG_HOST_ROOT=" + repo, "--volume", repo + ":/workspace:ro", "--workdir", "/workspace", "--entrypoint", "/workspace/build/tools/mmltk"
  };
  labels(args, mode);
  if (fixture) {
   append(args, {"--tmpfs", "/tmp:rw,exec,nosuid,nodev,size=32m"});
   if (tools_ownership)
    for (const auto* capability : {"CHOWN", "DAC_OVERRIDE", "FOWNER", "SETUID", "SETGID", "KILL"}) append(args, {"--cap-add", capability});
   for (const auto& item : arguments)
    require(tools_ownership || item == "--list-tests" || matches(item, "[A-Za-z_][A-Za-z0-9_]*\\.[A-Za-z_][A-Za-z0-9_]*"),
     "--test log-query-tool expects Class.test_method selectors or the standalone --tools-ownership option");
  }
  args.push_back(id);
  auto invocation = tool_arguments(fixture ? Command::test_log_query : Command::log_query, arguments);
  append(args, tail(invocation));
  return owned_docker(name, args).status;
 }
 int gui_inspect(const Args& arguments) {
  require(repo.find(':') == std::string::npos, "--gui-inspect repository path cannot contain ':'");
  const auto id = existing_diagnostic_image(build_image, "docker daemon is unavailable; GUI inspector did not start");
  const auto name = container_name + "-gui-inspect";
  Args args{
   "run", "--rm", "--init", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "host", "--user", user(), "--volume", repo + ":/workspace:rw",
   "--workdir", "/workspace", "--entrypoint", "/workspace/build/tools/mmltk"
  };
  labels(args, mode);
  args.push_back(id);
  append(args, tail(tool_arguments(Command::gui_inspect, arguments)));
  return owned_docker(name, args).status;
 }
 int gpu_environment(const std::string& selected) {
  if (selected == "--help" || selected == "-h") {
   std::cout << commands::gpu_environment_help;
   return 0;
  }
  require(selected == "runtime" || selected == "wayland-validation" || selected == "development", "--diagnose-gpu-environment accepts runtime, wayland-validation, or development");
  const auto image = selected == "runtime" ? image_name : selected == "wayland-validation" ? validation_image : build_image;
  require(repo.find(':') == std::string::npos, "--diagnose-gpu-environment repository path cannot contain ':'");
  const auto id = existing_diagnostic_image(
              image, "docker daemon is unavailable; GPU environment diagnostic did not start", "diagnostic requires existing image '" + image + "'; no image was built or pulled"),
             name = container_name + "-gpu-environment";
  Args args{
   "run", "--rm", "--init", "--pull", "never", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--user", user(),
   "--tmpfs", "/tmp:rw,noexec,nosuid,nodev,size=32m", "--env", "MMLTK_DIAGNOSTIC_IMAGE=" + image, "--env", "MMLTK_DIAGNOSTIC_IMAGE_ID=" + id, "--entrypoint",
   "/opt/mmltk-tools/mmltk"
  };
  common_groups();
  graphics_devices(args);
  labels(args, "diagnose-gpu-environment");
  append(args, groups);
  diagnostic_tools(args);
  args.push_back(id);
  append(args, tail(tool_arguments(Command::diagnose_gpu_environment)));
  return owned_docker(name, args).status;
 }
 int usb_diagnostic(const Args& arguments) {
  const auto id = existing_diagnostic_image(build_image, "docker daemon is unavailable; USB diagnostic did not start");
  const auto name = container_name + "-usb";
  Args args{
   "run", "--rm", "--init", "--pull", "never", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--user", user(), "--volume",
   "/sys:/host-sys:ro", "--entrypoint", "/opt/mmltk-tools/mmltk"
  };
  labels(args, "diagnose-usb");
  if (std::ranges::find(arguments, std::string{"--video"}) != arguments.end()) {
   append(args, {"--volume", "/dev:/host-dev:ro", "--device-cgroup-rule", "c 81:* r"});
   common_groups();
   append(args, groups);
  }
  diagnostic_tools(args);
  args.push_back(id);
  append(args, tail(tool_arguments(Command::diagnose_usb, arguments)));
  return owned_docker(name, args).status;
 }
 int io_diagnostic(const std::string& input) {
  std::string path;
  try {
   path = existing(input);
  } catch (...) { die("compiled file does not exist: " + input); }
  require(fs::is_regular_file(path) && access(path.c_str(), R_OK) == 0, "--diagnose-io requires a readable regular compiled file");
  require(path.find(':') == std::string::npos, "--diagnose-io file path cannot contain ':'");
  const auto id =
   existing_diagnostic_image(build_image, "docker daemon is unavailable; diagnostic did not start", "diagnostic requires existing image '" + build_image + "'; no image was built or pulled");
  quiet_log("read-only I/O capability report in " + build_image + "; no dataset reads or benchmarks");
  Args args{
   "run", "--rm", "--init", "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--gpus", "all", "--user", user(), "--env",
   "NVIDIA_DRIVER_CAPABILITIES=utility", "--env", "PYTHONDONTWRITEBYTECODE=1", "--env", "MMLTK_DIAGNOSTIC_IMAGE=" + build_image, "--env", "MMLTK_DIAGNOSTIC_IMAGE_ID=" + id, "--volume",
   path + ":/diagnostic/dataset:ro", "--entrypoint", "/opt/mmltk-tools/mmltk"
  };
  common_groups();
  append(args, groups);
  diagnostic_tools(args);
  args.push_back(id);
  append(args, tail(tool_arguments(Command::diagnose_dataset_io, {"/diagnostic/dataset", "--source-path", path})));
  return docker(args).status;
 }
 int nvidia_diagnostic(const Args& arguments) {
  const auto source = first(arguments);
  require(source == "donor" || source == "development", "--diagnose-nvidia-payload requires donor or development, followed by public header filenames");
  const auto headers = tail(arguments);
  for (const auto& header : headers) require(matches(header, "[A-Za-z0-9_.-]+"), "NVIDIA diagnostic headers must be public filenames, without directory paths");
  const auto image = source == "donor" ? manifest_value("donor") : build_image;
  if (source == "donor") {
   const auto output = repo + "/build/diagnostics/nvidia-payload";
   acquire_mutation();
   ensure_docker();
   ensure_builder();
   owned_dirs({output});
   docker_must({"buildx", "build", "--builder", builder, "--progress=plain", "--file", repo + "/docker/Dockerfile.nvidia-diagnostic", "--build-arg", "MMLTK_NVIDIA_DONOR_IMAGE=" + image,
                "--build-context", "mmltk_tools=" + repo + "/build/tools", "--build-arg", "MMLTK_DIAGNOSTIC_HEADERS=" + joined(headers, ","), "--output", "type=local,dest=" + output, repo},
    {.to_stderr = true});
   std::cout << read_text(output + "/headers.json");
   release_mutation();
   return 0;
  }
  const auto id = existing_diagnostic_image(image, "docker daemon is unavailable; diagnostic did not start", "diagnostic requires existing image '" + image + "'; no image was built or pulled");
  quiet_log("read-only NVIDIA header inventory in " + image);
  Args args{
   "run", "--rm", "--init", "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--user", user(), "--env", "PYTHONDONTWRITEBYTECODE=1", "--env",
   "MMLTK_DIAGNOSTIC_IMAGE=" + image, "--env", "MMLTK_DIAGNOSTIC_IMAGE_ID=" + id, "--volume", repo + "/docker:/diagnostic_metadata:ro", "--entrypoint", "/opt/mmltk-tools/mmltk"
  };
  diagnostic_tools(args);
  args.push_back(id);
  append(args, tail(tool_arguments(Command::diagnose_nvidia_payload, headers)));
  return docker(args).status;
 }
 std::string artifact_directory(const std::string& name) {
  owned_dirs({repo + "/build/diagnostics"});
  std::string path = repo + "/build/diagnostics/" + name + ".XXXXXX";
  require(mkdtemp(path.data()) != nullptr, "cannot create diagnostic artifact directory");
  require(chown(path.c_str(), uid, gid) == 0, "cannot set diagnostic artifact ownership");
  return path;
 }
 Args diagnostic_base(const std::string& name, const std::string& tmp_size = "64m") {
  Args args{
   "run", "--rm", "--init", "--pull", "never", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--user", user(), "--workdir",
   "/workspace", "--tmpfs", "/tmp:rw,nosuid,nodev,size=" + tmp_size, "--volume", repo + ":/workspace:ro", "--entrypoint", "/usr/bin/timeout"
  };
  labels(args, mode);
  return args;
 }
 int native_diagnostic(bool link, const Args& arguments) {
  if (first(arguments) == "--help" || first(arguments) == "-h") {
   std::cout << (link ? commands::link_help : commands::symbols_help);
   return 0;
  }
  require(!arguments.empty(), link ? "--diagnose-native-link requires one native target" : "--diagnose-native-symbols requires repository-relative artifacts");
  require(repo.find(':') == std::string::npos, "diagnostic repository path cannot contain ':'");
  const auto id = existing_diagnostic_image(build_image, link ? "docker daemon is unavailable; link diagnostic did not start" : "docker daemon is unavailable; symbol diagnostic did not start");
  const auto name = container_name + (link ? "-native-link" : "-native-symbols");
  auto args = diagnostic_base(name, link ? "1g" : "64m");
  if (link) {
   verify_label(id, "cpu-identity", cpu.identity());
   const auto artifacts = artifact_directory("native-link");
   append(args, {"--volume", artifacts + ":/diagnostic/output:rw", "--volume", repo + ":/host" + repo + ":ro", "--env", "MMLTK_CONTAINER_CACHE_ROOT=" + workspace_path(compiler.compilation)});
   log("native link diagnostic artifacts: " + artifacts);
  }
  append(args, {id, "--signal=KILL", "120s"});
  append(args, tool_arguments(link ? Command::diagnose_native_link : Command::diagnose_native_symbols));
  append(args, arguments);
  return owned_docker(name, args).status;
 }
 int process_diagnostic(Args arguments) {
  if (first(arguments) == "--help" || first(arguments) == "-h") {
   std::cout << commands::process_help;
   return 0;
  }
  std::string selected_mode, action, executable;
  Args selector;
  if (!arguments.empty() && !starts(arguments[0], "--")) {
   selected_mode = arguments[0];
   arguments = tail(arguments);
  }
  if (!arguments.empty()) {
   require(arguments.size() >= 2, "process action requires one executable name");
   action = arguments[0];
   executable = arguments[1];
   require(action == "--backtrace" || action == "--terminate" || action == "--read-file", "unknown process diagnostic action '" + action + "'");
   require(executable == "mmltk" || executable == "firefox" || matches(executable, "mmltk[_-][A-Za-z0-9_-]+"), "expected an exact mmltk or Firefox executable name");
   for (std::size_t i = 2; i < arguments.size(); i += 2) {
    require(i + 1 < arguments.size(), "process diagnostic option requires a value");
    const auto& option = arguments[i];
    const auto& value = arguments[i + 1];
    if (option == "--pid")
     require(matches(value, "[1-9][0-9]*"), "expected a positive container PID");
    else if (option == "--file")
     require(action == "--read-file" && starts(value, "/"), "--file requires --read-file and an absolute container path");
    else if (option == "--comm")
     require(!value.empty() && value.size() <= 15, "--comm requires an exact Linux process name of at most 15 bytes");
    else if (option == "--gdb-command")
     require(action == "--backtrace", "--gdb-command requires --backtrace");
    else
     die("unknown process diagnostic option '" + option + "'");
    append(selector, {option, value});
   }
  }
  require(command_exists("docker"), "docker is not installed");
  Args args{"docker", "ps", "--filter", "label=com.mmltk.wrapper=1", "--filter", "label=com.mmltk.repo=" + repo};
  if (!selected_mode.empty()) append(args, {"--filter", "label=com.mmltk.mode=" + selected_mode});
  append(args, {"--format", "{{.ID}}"});
  const auto result = capture(timeout(args, 15));
  require(!result.status, "could not enumerate running wrapper containers");
  const auto containers = words(result.out);
  if (containers.empty()) {
   require(action.empty(), "no running wrapper container for process action");
   std::cout << "No matching running wrapper containers.\n";
   return 0;
  }
  if (!action.empty()) {
   require(containers.size() == 1, "process action requires exactly one running wrapper container; select WRAPPER_MODE");
   args = {"docker", "exec", "-i", "--user", action == "--backtrace" ? "0" : user()};
   if (action == "--backtrace") args.push_back("--privileged");
   args.push_back(containers[0]);
   append(args, tool_arguments(Command::diagnose_native_process, {action, executable}, "/opt/mmltk-tools/mmltk"));
   append(args, selector);
   return run(timeout(args, 45)).status;
  }
  for (const auto& id : containers) {
   require(
    !run(timeout({"docker", "inspect", "--format", "Container {{.Name}} ({{.Id}}), mode={{index .Config.Labels \"com.mmltk.mode\"}}", id}, 15)).status, "could not inspect wrapper container " + id);
   require(!run(timeout({"docker", "top", id, "-eo", "pid,ppid,etime,time,pcpu,pmem,stat,wchan:32,comm"}, 15)).status, "could not inspect processes in wrapper container " + id);
  }
  return 0;
 }
 int gpu_executable(const std::string& executable_path, const Args& arguments, const Args& inputs = {}, bool no_gpu = false) {
  auto result = docker({"image", "inspect", validation_image, "--format", "{{.Id}}"}, {.capture = true, .stderr_quiet = true});
  require(!result.status, "diagnostic requires existing image '" + validation_image + "'; run ./mmltk --build first");
  const auto id = trim(result.out), name = container_name + "-gpu-program";
  require(executable_path.find(':') == std::string::npos, "diagnostic executable path cannot contain ':'");
  Args args{
   "run", "--rm", "--init", "--pull", "never", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--user", user(),
   "--tmpfs", "/tmp:rw,nosuid,nodev,size=64m", "--volume", executable_path + ":/diagnostic/probe:ro", "--entrypoint", "/usr/bin/timeout"
  };
  if (no_gpu)
   append(args, {"--env", "NVIDIA_VISIBLE_DEVICES=void"});
  else
   graphics_devices(args);
  for (std::size_t i = 0; i < inputs.size(); ++i) append(args, {"--volume", inputs[i] + ":/diagnostic/input/" + std::to_string(i) + ":ro"});
  common_groups();
  labels(args, "diagnose-gpu-program");
  append(args, groups);
  log("standalone diagnostic runtime: " + id);
  append(args, {id, "--signal=KILL", "120s", "/diagnostic/probe"});
  append(args, arguments);
  return owned_docker(name, args).status;
 }
 int gpu_program(Args arguments) {
  if (first(arguments) == "--help" || first(arguments) == "-h") {
   std::cout << commands::gpu_program_help;
   return 0;
  }
  bool torch = false, onnx = false, no_gpu = false;
  Args inputs;
  std::size_t option = 0;
  while (option < arguments.size()) {
   const auto& flag = arguments[option];
   if (flag == "--no-gpu")
    no_gpu = true;
   else if (flag == "--torch")
    torch = true;
   else if (flag == "--onnx")
    onnx = true;
   else if (flag == "--input") {
    require(++option < arguments.size(), "--input requires a readable file path");
    auto path = existing(arguments[option]);
    require(fs::is_regular_file(path) && access(path.c_str(), R_OK) == 0 && !path.contains(':'), "--input requires a readable regular file whose path contains no colon");
    inputs.push_back(std::move(path));
   } else
    break;
   ++option;
  }
  arguments = tail(arguments, option);
  require(!no_gpu || !torch, "--no-gpu cannot combine with the CUDA-enabled --torch diagnostic");
  require(!arguments.empty(), "--diagnose-gpu-program requires a C++ source path");
  std::string source;
  try {
   source = existing(arguments[0]);
  } catch (...) { die("diagnostic source does not exist: " + arguments[0]); }
  arguments = tail(arguments);
  require(fs::is_regular_file(source) && access(source.c_str(), R_OK) == 0 && source.ends_with(".cpp"), "--diagnose-gpu-program requires a readable .cpp file");
  require(source.find(':') == std::string::npos, "diagnostic source path cannot contain ':'");
  const auto id = existing_diagnostic_image(build_image, "docker daemon is unavailable; diagnostic did not start");
  require(docker_ok({"image", "inspect", validation_image}), "diagnostic requires existing image '" + validation_image + "'");
  const auto artifacts = artifact_directory("gpu-program"), name = container_name + "-gpu-program-build";
  Args args{
   "run", "--rm", "--init", "--pull", "never", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--network", "none", "--user", user(), "--tmpfs",
   "/tmp:rw,nosuid,nodev,size=256m", "--volume", parent(source) + ":/diagnostic/source:ro", "--volume", repo + "/third_party/json/include:/diagnostic/include:ro", "--volume",
   artifacts + ":/diagnostic/output:rw", "--env", "MMLTK_DIAGNOSTIC_SOURCE=" + filename(source), "--env", std::string("MMLTK_DIAGNOSTIC_TORCH=") + (torch ? "1" : "0"), "--env",
   std::string("MMLTK_DIAGNOSTIC_ONNX=") + (onnx ? "1" : "0"), "--env", std::string("MMLTK_DIAGNOSTIC_GPU=") + (no_gpu ? "0" : "1"), "--entrypoint", "/usr/bin/timeout"
  };
  labels(args, "diagnose-gpu-program");
  log("standalone diagnostic artifacts: " + artifacts);
  append(args, {id, "--signal=KILL", "120s", "/bin/bash", "-c", std::string(commands::gpu_compile)});
  owned_docker_must(name, args);
  return gpu_executable(artifacts + "/probe", arguments, inputs, no_gpu);
 }
 int benchmark_image(const Args& arguments) {
  require(repo.find(':') == std::string::npos, "diagnostic repository path cannot contain ':'");
  const auto id = existing_diagnostic_image(build_image, "docker daemon is unavailable; image diagnostic did not start"), name = container_name + "-benchmark-image";
  owned_dirs({repo + "/build/validation/benchmark-image"});
  auto args = diagnostic_base(name);
  append(args, {"--security-opt", "seccomp=unconfined", "--ulimit", "nice=40:40", "--volume", repo + "/build/validation/benchmark-image:/evidence:rw"});
  auto query = args;
  append(query, {"--env", "MMLTK_BENCHMARK_NATIVE_REQUIREMENTS=1", id, "--signal=KILL", "600s"});
  append(query, tool_arguments(Command::diagnose_benchmark_image));
  append(query, arguments);
  const auto requirements = owned_docker(name, query, {.capture = true});
  if (requirements.status) return requirements.status;
  Args targets;
  const auto requirement = mmltk::tools::text::trim_newlines(requirements.out);
  if (requirement == "native:compiled")
   targets = {"mmltk_diagnose_compiled_sample"};
  else if (requirement == "native:mask")
   targets = {"mmltk_diagnose_coconut_mask"};
  else if (requirement == "native:compiled,mask")
   targets = {"mmltk_diagnose_compiled_sample", "mmltk_diagnose_coconut_mask"};
  else if (requirement != "native:") {
   std::cout << requirement << '\n';
   return 0;
  }
  if (!targets.empty()) {
   acquire_mutation();
   cache_layout();
   verify_label(id, "cpu-identity", cpu.identity());
   const auto old_image = build_image;
   build_image = id;
   const std::string command =
    "set -euo pipefail\n" + tool_shell(Command::configure_cmake_graph) +
    " release \"${MMLTK_CONTAINER_CACHE_ROOT}/cmake/benchmark-image-release\" -DBUILD_MMLTK_BROWSER_HOST=OFF -DBUILD_MMLTK_FIREFOX_RUNTIME=OFF -DMMLTK_BUILD_JOBS=\"${MMLTK_JOBS}\" "
    "-DMMLTK_FIREFOX_CACHE_ROOT=\"${MMLTK_FIREFOX_CACHE_ROOT}\"\nfor target in " +
    joined(targets) + "; do timeout --signal=KILL 120s cmake --build \"${MMLTK_CONTAINER_CACHE_ROOT}/cmake/benchmark-image-release\" --parallel \"${MMLTK_JOBS}\" --target \"${target}\"; done";
   const auto status = owned_toolchain(name + "-build", command, {}, {.to_stderr = true});
   build_image = old_image;
   if (status) {
    log("benchmark image diagnostic target preparation failed (status=" + std::to_string(status) + ")");
    release_mutation();
    return status;
   }
   append(args, {"--env-file", compiler.cmake / "benchmark-image-release/benchmark-image-diagnostics.env"});
   append(args, {"--volume", repo + ":/host" + repo + ":ro"});
   if (requirement.starts_with("native:compiled")) append(args, support::dma::optional_diagnostic_mounts());
  }
  append(args, {id, "--signal=KILL", "600s"});
  append(args, tool_arguments(Command::diagnose_benchmark_image));
  append(args, arguments);
  const auto status = owned_docker(name, args).status;
  release_mutation();
  return status;
 }
 std::pair<std::string, std::string> ensure_oracle_image(const std::string& revision) {
  must({"bash", repo + "/tools/bootstrap/bootstrap_mmltk.sh", "--image", repo}, {.environment = {{"MMLTK_BOOTSTRAP_CAPTURED", "1"}}});
  const auto tools_id = image_id(tools_image), tools_alias = image_alias("tools", tools_id);
  const auto input = fingerprint({revision, donor, tools_id},
              {"docker/Dockerfile.rfdetr-oracle", "docker/nvidia-payload.json", "tools/oracle/rfdetr_oracle_requirements.txt", "tools/oracle/generate_rfdetr_upstream_oracle.cpp",
               "tools/oracle/rfdetr_deployment_requirements.txt", "tools/oracle/native_catalog.cpp", "tools/oracle/native_catalog.h", "tools/oracle/rfdetr_sources.json",
               "src/backend/models/rfdetr/contract/preset_catalog.h", "src/backend/models/rfdetr/contract/model_topology.h", "src/backend/models/rfdetr/contract/encoder_pretraining.h",
               "src/backend/models/rfdetr/contract/training_supervision.h", "src/backend/models/rfdetr/contract/weight_catalog.h", "src/backend/models/rfdetr/contract/class_layout.h",
               "src/backend/models/rfdetr/contract/output_roles.h", "src/backend/models/rfdetr/contract/model_config.cpp", "src/backend/models/rfdetr/contract/model_config.h",
               "src/backend/models/rfdetr/contract/weight_catalog.cpp", "src/backend/models/rfdetr/contract/contract.h", "src/backend/models/contract/capabilities.h",
               "src/common/types/string_utils.h", "src/backend/data/catalog/keypoint_visibility.h", "src/backend/data/catalog/class_catalog.h", "src/backend/data/catalog/keypoint_schema.h",
               "src/frameworks/reflection/include/mmltk/frameworks/reflection/materializer.h", "src/frameworks/reflection/reflection_metadata.h", "src/frameworks/reflection/reflected_field_policy.h",
               "src/frameworks/reflection/field_policy.h", "src/frameworks/reflection/declaration_annotations.h", "src/frameworks/reflection/reflected_declarations.h", "tools/support/cpp_support.cpp",
               "tools/support/cpp_text.cpp", "tools/support/cpp_digest.cpp", "tools/CMakeLists.txt", "tools/cmake/Toolchain.cmake", "tools/cmake/RuntimeClosure.cmake",
               "tools/cmake/StdModules.cmake"}),
             image = image_name + "-rfdetr-oracle";
  task([&] {
   cached_image("default", "-", image, repo + "/docker/Dockerfile.rfdetr-oracle", "rfdetr-oracle", input, repo,
    {"--platform", manifest_value("platform"), "--build-arg", "MMLTK_NVIDIA_DONOR_IMAGE=" + donor, "--build-context", "mmltk_tools_build=docker-image://" + tools_alias});
  });
  if (const int image_status = wait_one_task(); image_status) throw Exit{image_status};
  return {input, image};
 }
 static constexpr std::array oracle_targets{
  "mmltk_backend_models_rfdetr_core_tests", "mmltk_backend_models_rfdetr_training_tests", "mmltk_backend_models_rfdetr_export_tests", "mmltk_backend_models_rfdetr_inference_tests"
 };
 void oracle_record(const std::string& path, const support::json& record) {
  write_text(path + ".partial", record.dump(2) + "\n");
  fs::rename(path + ".partial", path);
 }
 std::string begin_oracle_attempt(const std::string& root) {
  const auto attempt = std::to_string(wrapper_pid) + "-" + std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  const auto directory = root + "/comparisons/" + attempt;
  owned_dirs({root + "/comparisons"});
  require(fs::create_directory(directory), "oracle attempt identity already exists");
  owned_dirs({directory});
  // Older records are retained distinctly, including pre-attempt verdicts.
  if (present(root + "/verdict.json")) fs::copy_file(root + "/verdict.json", directory + "/previous-verdict.json");
  const support::json record{{"status", "incomplete"}, {"attempt", attempt}, {"native_build", "pending"}, {"manifest_sha256", get({"sha256sum", root + "/manifest.json"}).substr(0, 64)}};
  oracle_record(directory + "/verdict.json", record);
  oracle_record(root + "/verdict.json", record);
  return attempt;
 }
 void finish_oracle_attempt(const std::string& root, const std::string& attempt) {
  const auto directory = root + "/comparisons/" + attempt;
  auto verdict = support::json::parse(read_text(directory + "/verdict.json"));
  const auto manifest = support::json::parse(read_text(root + "/manifest.json"));
  bool complete = !manifest.contains("selected_case");
  if (manifest.contains("selected_case")) verdict["selected_case"] = manifest.at("selected_case");
  verdict["native_build"] = support::json::object();
  for (const auto* target : oracle_targets) {
   const auto path = directory + "/" + target + ".json";
   if (!present(path)) {
    complete = false;
    continue;
   }
   const auto record = support::json::parse(read_text(path));
   if (record.at("attempt") != attempt || record.at("manifest_sha256") != verdict.at("manifest_sha256") || record.at("status") != "passed" || record.at("required_cases") != true) complete = false;
   verdict["native_build"][target] = record;
  }
  verdict["status"] = complete ? "passed_required_checks" : "incomplete";
  require(get({"sha256sum", root + "/manifest.json"}).substr(0, 64) == verdict.at("manifest_sha256").get<std::string>(), "oracle reference changed during comparison attempt");
  verdict["sources"] = manifest.at("sources");
  verdict["assets"] = manifest.at("presets");
  verdict["measurements"] = "unchanged per-family/precision gates; controlled and stock topology; autonomous trajectories and stock AMP differentials remain measurements";
  oracle_record(directory + "/verdict.json", verdict);
  // A superseded invocation may retain its own result but cannot overwrite a
  // newer attempt's current status, including that attempt's cancellation.
  if (support::json::parse(read_text(root + "/verdict.json")).at("attempt") == attempt) oracle_record(root + "/verdict.json", verdict);
 }
 int oracle(Args arguments, bool prepare_only = false) {
  if (first(arguments) == "--help" || first(arguments) == "-h") {
   std::cout << commands::oracle_help;
   return 0;
  }
  const auto sources = support::json::parse(read_text(repo + "/tools/oracle/rfdetr_sources.json"));
  const bool deployment = std::ranges::contains(arguments, std::string{"--quantization-only"});
  const std::string primary = deployment ? "deployment" : "core";
  const std::string revision = sources.at(primary).at("revision").get<std::string>();
  if (arguments == Args{"--build-only"}) {
   mode = "build-rfdetr-oracle";
   prepare_logging(env("MMLTK_BUILD_LOG_FILE"));
   acquire_mutation();
   ensure_docker();
   cache_layout();
   nvidia_inputs();
   ensure_oracle_image(revision);
   release_mutation();
   return 0;
  }
  std::string upstream, plus_upstream, output, sdpa = "default", selected_case;
  bool inventory_only = false, backward_operators = false, export_reference = false, encoder_pretraining_only = false;
  for (std::size_t i = 0; i < arguments.size(); ++i) {
   const auto& option = arguments[i];
   if (option == "--quantization-only") continue;
   if (option == "--inventory-only") {
    inventory_only = true;
   } else if (option == "--encoder-pretraining-only") {
    encoder_pretraining_only = true;
   } else if (option == "--backward-operators") {
    backward_operators = true;
   } else if (option == "--export-reference") {
    export_reference = true;
   } else if (option == "--upstream" || option == "--plus-upstream" || option == "--output" || option == "--case") {
    require(i + 1 < arguments.size() && !arguments[i + 1].empty(), option + " requires a path");
    (option == "--upstream" ? upstream : option == "--plus-upstream" ? plus_upstream : option == "--case" ? selected_case : output) = arguments[++i];
   } else if (option == "--sdpa") {
    require(i + 1 < arguments.size() && (arguments[i + 1] == "default" || arguments[i + 1] == "math"), "--sdpa requires default or math");
    sdpa = arguments[++i];
   } else
    die("unknown RF-DETR oracle option '" + option + "'");
  }
  require(!deployment || (!encoder_pretraining_only && !inventory_only && !backward_operators && !export_reference && selected_case.empty()),
   "--quantization-only excludes encoder-pretraining-only, inventory-only, case, backward-operators and export-reference");
  require(!encoder_pretraining_only || (!inventory_only && selected_case.empty() && !backward_operators && !export_reference),
   "--encoder-pretraining-only excludes inventory-only, case, backward-operators and export-reference");
  require(selected_case.empty() || (!inventory_only && !prepare_only && matches(selected_case, "rf-detr-[a-z0-9-]+-(controlled-group2|stock)-(fp32|fp16|bf16)-b[12]-(train|eval)")),
   "--case requires one exact numerical case identity and cannot be combined with inventory-only");
  require(!backward_operators || !selected_case.empty(), "--backward-operators requires --case ID");
  require(!export_reference || matches(selected_case, "rf-detr-[a-z0-9-]+-controlled-group2-fp32-b1-(train|eval)"), "--export-reference requires one controlled FP32 batch-one --case");
  if (!output.empty()) output = normalized(output);
  const auto require_retained_payloads = [&] {
   require(output.empty() || !present(output + "/retention.json"),
    "reference payloads were retired from this evidence directory; reuse retained cases explicitly or prepare one unfinished --case in a fresh --output directory");
  };
  require_retained_payloads();
  // Only explicitly requested upstream validation enters this owner.
  // Managed source clones are admitted by the same revision/tree/clean checks
  // as explicitly supplied checkouts.
  acquire_mutation();
  for (auto [kind, destination] : std::array{std::pair{primary, &upstream}, std::pair{std::string("plus"), &plus_upstream}}) {
   if (!destination->empty()) continue;
   const auto& pin = sources.at(kind);
   *destination = cache + "/tests/rfdetr/sources/" + pin.at("revision").get<std::string>();
   if (!fs::exists(*destination)) {
    owned_dirs({parent(*destination)});
    must({"git", "clone", "--no-checkout", pin.at("repository").get<std::string>(), *destination});
    must({"git", "-C", *destination, "checkout", "--detach", pin.at("revision").get<std::string>()});
   }
  }
  upstream = existing(upstream);
  plus_upstream = existing(plus_upstream);
  require(upstream.find(':') == std::string::npos && plus_upstream.find(':') == std::string::npos && output.find(':') == std::string::npos, "oracle mount paths cannot contain colons");
  Args source_mounts;
  std::string source_trees;
  for (const auto& [kind, source] : std::array{std::pair{primary, upstream}, std::pair{std::string("plus"), plus_upstream}}) {
   const auto& pin = sources.at(kind);
   require(fs::is_regular_file(source + "/src/" + pin.at("package").get<std::string>() + "/__init__.py"), "oracle source package missing: " + kind);
   const auto source_git = [&](Args command) {
    const auto result = capture(source_git_args(source, command));
    require(!result.status, "cannot inspect oracle source: " + kind);
    return mmltk::tools::text::trim_newlines(result.out);
   };
   require(source_git({"rev-parse", "HEAD"}) == pin.at("revision").get<std::string>(), "oracle requires pinned " + kind + " revision");
   require(source_git({"status", "--porcelain", "--untracked-files=all"}).empty(), "oracle source must be clean: " + kind);
   const auto git_dir = source_git({"rev-parse", "--absolute-git-dir"});
   const auto common_dir = source_git({"rev-parse", "--path-format=absolute", "--git-common-dir"});
   const auto tree = source_git({"rev-parse", "HEAD^{tree}"});
   require(tree == pin.at("tree").get<std::string>(), "oracle source tree disagrees with manifest: " + kind);
   require(git_dir.find(':') == std::string::npos && common_dir.find(':') == std::string::npos, "oracle Git mount paths cannot contain colons");
   require(output.empty() || !within(output, source), "oracle output must be outside read-only source checkouts");
   const auto mount = kind == primary ? "/upstream" : "/plus-upstream";
   append(source_mounts, {"--volume", source + ":" + mount + ":ro", "--volume", git_dir + ":" + mount + "-git:ro", "--volume", common_dir + ":" + mount + "-common:ro"});
   source_trees += tree + "\n";
  }
  const auto weights = repository_cache + "/mmltk/weights";
  owned_dirs({weights});
  if (!prepare_only && !output.empty()) prepare_logging(output + "/wrapper.log");
  ensure_docker();
  cache_layout();
  nvidia_inputs();
  const auto [image_input, image] = ensure_oracle_image(revision);
  const auto name = container_name + "-upstream";
  support::json capability;
  if (!inventory_only) {
   Args probe{
    "run", "--rm", "--init", "--name", name + "-capability", "--gpus", "all", "--network", "none", "--read-only", "--user", user(), "--tmpfs", "/tmp:rw,exec,nosuid,nodev,size=256m", "--env",
    "HOME=/tmp", "--env", "NVIDIA_DRIVER_CAPABILITIES=compute,utility", "--entrypoint", "/opt/rfdetr-oracle/mmltk-rfdetr-upstream-oracle"
   };
   labels(probe, mode);
   append(probe, {image, "--capabilities"});
   const auto observed = owned_docker(name + "-capability", probe, {.capture = true});
   require(!observed.status, "required oracle CUDA precision inspection failed");
   capability = support::json::parse(observed.out);
   require(capability.at("fp32") == true && (encoder_pretraining_only || (capability.at("fp16") == true && capability.at("bf16").is_boolean())), "required oracle precision capability unavailable");
  }
  const auto generation_input = image_input + "\n" + source_trees + "\n" + sdpa + "\n" + capability.dump();
  const auto input =
   sha(generation_input + (selected_case.empty() ? "" : "\ncase=" + selected_case) + (backward_operators ? "\nbackward_operators=true" : "") + (export_reference ? "\nexport_reference=true" : "") +
       (deployment                 ? "\nmode=quantization"
        : encoder_pretraining_only ? "\nmode=encoder-pretraining"
                                   : "\nmode=detector"));
  if (output.empty()) {
   output = cache + "/tests/rfdetr/upstream/" + input + (inventory_only ? "-inventory" : "");
   if (!prepare_only) prepare_logging(output + "/wrapper.log");
  }
  require_retained_payloads();
  require(!within(output, upstream) && !within(output, plus_upstream), "oracle output must be outside read-only source checkouts");
  owned_dirs({output});
  Args args{
   "run", "--rm", "--init", "--name", name, "--gpus", "all", "--ipc", "host", "--network", "bridge", "--read-only", "--user", user(), "--cap-drop", "ALL", "--security-opt", "no-new-privileges",
   "--tmpfs", "/tmp:rw,exec,nosuid,nodev,size=4g", "--env", "HOME=/tmp", "--env", "NVIDIA_DRIVER_CAPABILITIES=compute,utility", "--env", "GIT_OPTIONAL_LOCKS=0", "--env", "HF_HOME=/tmp/huggingface",
   "--env", "TRITON_CACHE_DIR=/tmp/triton", "--volume", weights + ":/weights:rw", "--volume", output + ":/evidence:rw", "--workdir", "/tmp", "--entrypoint", "/usr/bin/timeout"
  };
  if (env("MMLTK_RFDETR_ORACLE_TRACE") == "1") append(args, {"--env", "MMLTK_RFDETR_ORACLE_TRACE=1"});
  // Pin the donor override as well as Torch's reported precision setting.
  // Encoder CPU/CUDA FP32 controls require the requested IEEE arithmetic.
  if (deployment) append(args, {"--env", "PYTHONPATH=/opt/rfdetr-oracle/deployment:/opt/rfdetr-oracle/python"});
  if (encoder_pretraining_only || deployment) append(args, {"--env", "TORCH_ALLOW_TF32_CUBLAS_OVERRIDE=0"});
  append(args, source_mounts);
  execution_policy(args);
  labels(args, mode);
  diagnostic_tools(args);
  append(args, {image, "--signal=TERM", "--kill-after=15s", "172800s", "/opt/rfdetr-oracle/mmltk-rfdetr-upstream-oracle", "--upstream", "/upstream", "--plus-upstream", "/plus-upstream", "--output",
                "/evidence", "--weights", "/weights", "--fingerprint", input, "--sdpa", sdpa});
  if (inventory_only) args.emplace_back("--inventory-only");
  if (deployment) args.emplace_back("--quantization-only");
  if (encoder_pretraining_only) args.emplace_back("--encoder-pretraining-only");
  if (!selected_case.empty()) append(args, {"--case", selected_case});
  if (backward_operators) args.emplace_back("--backward-operators");
  if (export_reference) args.emplace_back("--export-reference");
  int status = 0;
  if (present(output + "/manifest.json")) {
   const auto retained = support::json::parse(read_text(output + "/manifest.json"));
   require(retained.at("fingerprint") == input && retained.at("sources") == sources, "cached upstream evidence provenance changed");
   require(retained.value("selected_case", std::string{}) == selected_case, "cached upstream evidence selection differs");
   require(retained.value("backward_operators", false) == backward_operators, "cached upstream diagnostic selection differs");
   require(retained.value("export_reference", false) == export_reference, "cached upstream export reference selection differs");
   require(retained.value("mode", std::string("detector")) == (deployment ? "quantization" : encoder_pretraining_only ? "encoder-pretraining" : "detector"), "cached upstream evidence mode differs");
   require(retained.at("status") == (deployment                 ? "quantization_references_complete_native_comparison_pending"
                                     : encoder_pretraining_only ? "encoder_references_complete_native_comparison_pending"
                                      : inventory_only          ? "verified_inventory_complete"
                                       : selected_case.empty()  ? "references_complete_native_comparison_pending"
                                                                : "selected_reference_native_comparison_pending"),
    "cached upstream evidence is incomplete");
   if (!inventory_only)
    require(retained.at("format") == (deployment                 ? "mmltk.rfdetr.quantization.v1"
                                      : encoder_pretraining_only ? "mmltk.rfdetr.encoder-pretraining.v1"
                                                                 : "mmltk.rfdetr.upstream-oracle.v2") &&
             retained.at("precision_capability") == capability,
     "cached reference precision capability differs from current hardware");
  } else
   status = owned_docker(name, args).status;
  if (status) {
   release_mutation();
   log("upstream reference production failed (exit " + std::to_string(status) + "); evidence retained in " + output);
   return status;
  }
  for (const auto& entry : fs::recursive_directory_iterator(output)) {
   const auto relative = entry.path().lexically_relative(output).generic_string();
   if (entry.is_regular_file() &&
       (relative == "manifest.json" || relative.starts_with("references/") || relative.starts_with("inventory/") || ((inventory_only || encoder_pretraining_only) && relative.starts_with("assets/"))))
    fs::permissions(entry.path(), fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
  }
  release_mutation();
  if (deployment) {
   if (prepare_only)
    test_environment.push_back("MMLTK_RFDETR_QUANTIZATION_DIR=" + host_path(output));
   else
    log("deployment reference ready: " + output + "/manifest.json");
   return 0;
  }
  if (encoder_pretraining_only) {
   if (prepare_only)
    test_environment.push_back("MMLTK_RFDETR_ENCODER_PRETRAINING_DIR=" + host_path(output));
   else
    log("encoder pretraining references ready: " + output + "/manifest.json; run [encoder_pretraining_oracle] with --env MMLTK_RFDETR_ENCODER_PRETRAINING_DIR=PATH");
   return 0;
  }
  if (inventory_only) {
   log("hash-bound RF-DETR catalog inventory complete: " + output + "/manifest.json");
   return 0;
  }
  if (prepare_only) {
   test_environment.push_back("MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=" + host_path(output));
   return 0;
  }
  if (!selected_case.empty()) {
   log("selected upstream reference ready: " + output + "/manifest.json; run the owning native case explicitly with --env MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=PATH");
   return 0;
  }
  acquire_mutation();
  const auto attempt = begin_oracle_attempt(output);
  release_mutation();
  int failure = 0;
  for (const auto* target : oracle_targets) {
   const Args invocation{
    self, "--test", "rfdetr", "--executable", target, "--env", "MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=" + host_path(output), "--env", "MMLTK_RFDETR_ORACLE_ATTEMPT=" + attempt, "--", "[upstream_oracle]",
    "--warn", "UnmatchedTestSpec"
   };
   task([&, invocation, target] {
    support::RunOptions options;
    options.env["MMLTK_TEST_LOG_FILE"] = output + "/comparisons/" + attempt + "/" + target + ".log";
    support::exec(invocation, options);
   });
   const int status = wait_one_task();
   acquire_mutation();
   const auto receipt_path = output + "/comparisons/" + attempt + "/" + target + ".json";
   if (present(receipt_path)) {
    auto receipt = support::json::parse(read_text(receipt_path));
    receipt["wrapper_exit_status"] = status;
    if (status) receipt["status"] = "failed";
    oracle_record(receipt_path, receipt);
   }
   release_mutation();
   if (!failure) failure = status;
  }
  acquire_mutation();
  finish_oracle_attempt(output, attempt);
  release_mutation();
  if (failure) {
   log("native oracle comparison failed (exit " + std::to_string(failure) + "); incomplete attempt retained: " + attempt);
   return failure;
  }
  require(support::json::parse(read_text(output + "/comparisons/" + attempt + "/verdict.json")).at("status") == "passed_required_checks", "oracle comparison attempt is incomplete");
  log("required oracle comparisons passed for actual native executable set; attempt " + attempt);
  return 0;
 }
 void prepare_baseline_session() {
  const auto pin = support::json::parse(read_text(repo + "/tools/oracle/rfdetr_sources.json")).at("baseline_application");
  const auto revision = pin.at("revision").get<std::string>(), tree = pin.at("tree").get<std::string>();
  acquire_mutation();
  ensure_docker();
  cache_layout();
  ensure_build_image();
  must({"bash", repo + "/tools/bootstrap/bootstrap_mmltk.sh", "--image", repo}, {.environment = {{"MMLTK_BOOTSTRAP_CAPTURED", "1"}}});
  const auto historical_tools_image = image_id(tools_image);
  const auto identity =
   fingerprint({std::string(revision), std::string(tree), image_id(build_image), historical_tools_image}, {"tools/oracle/rfdetr_baseline_session.cpp", "tools/oracle/rfdetr_baseline_session.cmake"});
  const auto base = cache + "/tests/rfdetr/baseline/" + identity;
  const auto source = base + "/source", evidence = base + "/evidence";
  const auto container_base = "/workspace" + base.substr(repo.size());
  const auto container_source = container_base + "/source", container_evidence = container_base + "/evidence";
  const auto file_hash = [&](const std::string& path) { return get({"sha256sum", path}).substr(0, 64); };
  const auto verify = [&](const support::json& record) {
   require(record.at("format_version") == 1 && record.at("application_revision") == revision && record.at("source_tree") == tree && record.at("source_tree_clean") == true &&
            record.at("preparation_identity") == identity,
    "historical fixture provenance differs");
   require(!record.at("files").empty() && !record.at("inputs").empty(), "historical fixture evidence is incomplete");
   std::set<std::string> paths;
   for (const auto& file : record.at("files")) {
    const auto path = fs::canonical(evidence + "/" + file.at("path").get<std::string>()).string();
    require(within(path, evidence, false) && paths.insert(path).second && fs::is_regular_file(path), "historical evidence escapes retained cache or repeats a file");
    require(fs::file_size(path) == file.at("bytes").get<std::uint64_t>() && file_hash(path) == file.at("sha256").get<std::string>(), "historical evidence changed: " + path);
   }
  };
  if (!present(evidence + "/baseline.json")) {
   // Unpublished products have no admitted identity. Retry their production
   // in the same isolated source/build cache without altering a published run.
   fs::remove_all(evidence);
   owned_dirs({base, evidence});
   if (!present(source)) must({"git", "-C", repo, "worktree", "add", "--detach", source, std::string(revision)});
   const auto source_git = [&](Args args) { return get(source_git_args(source, args)); };
   require(
    trim(source_git({"rev-parse", "HEAD"})) == revision && trim(source_git({"rev-parse", "HEAD^{tree}"})) == tree && trim(source_git({"status", "--porcelain", "--untracked-files=all"})).empty(),
    "historical source must be the clean pinned application");
   // Preserve the external harness itself beside the historical executable.
   for (const auto* name : {"rfdetr_baseline_session.cpp", "rfdetr_baseline_session.cmake"}) fs::copy_file(repo + "/tools/oracle/" + name, evidence + "/" + name, fs::copy_options::overwrite_existing);
   const auto build = container_base + "/build";
   const auto tools_build = container_base + "/tools-build";
   const auto old_tools = container_base + "/tools";
   const auto quoted_source = shell_quote(container_source);
   const std::string tools_command = "set -euo pipefail\n{\ncmake -S " + quoted_source + "/tools -B " + shell_quote(tools_build) +
                                     " -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=" + shell_quote(old_tools) + "\ncmake --build " + shell_quote(tools_build) + " --parallel " +
                                     std::to_string(jobs) + " --target mmltk mmltk_tool_tests\ncmake --install " + shell_quote(tools_build) + " --component Runtime\n} 2>&1 | tee " +
                                     shell_quote(container_evidence + "/build.log");
   const auto tools_container = test_build_container + "-historical-tools";
   Args tools_args{
    "run", "--rm", "--init", "--pull", "never", "--name", tools_container, "--security-opt", "seccomp=unconfined", "--cpuset-cpus", cpu_list, "--user", user(), "--volume", repo + ":/workspace:rw",
    "--workdir", "/workspace", "--env", "HOME=/tmp", "--entrypoint", "/bin/bash"
   };
   labels(tools_args, mode);
   append(tools_args, {historical_tools_image, "-lc", tools_command});
   owned_docker_must(tools_container, std::move(tools_args));
   const std::string build_command =
    "set -euo pipefail\nexport CCACHE_DIR=" + shell_quote(container_base + "/ccache") + "\nexport CCACHE_TEMPDIR=" + shell_quote(container_base + "/ccache/tmp") +
    "\nexport MMLTK_CONTAINER_CACHE_ROOT=" + shell_quote(container_base + "/build-cache") + "\nmkdir -p \"$CCACHE_TEMPDIR\"\n{\ncd " + quoted_source + "\ncmake --preset release -B " +
    shell_quote(build) + " -DBUILD_MMLTK_BROWSER_APP=OFF -DBUILD_MMLTK_BROWSER_HOST=OFF -DBUILD_MMLTK_FIREFOX_RUNTIME=OFF -DMMLTK_NATIVE_TOOLS_EXECUTABLE=" + shell_quote(old_tools + "/mmltk") +
    " -DMMLTK_FIREFOX_CACHE_ROOT=" + shell_quote(container_base + "/firefox") + " -DCMAKE_PROJECT_INCLUDE=" + shell_quote(container_evidence + "/rfdetr_baseline_session.cmake") + "\ncmake --build " +
    shell_quote(build) + " --parallel " + std::to_string(jobs) + " --target mmltk_rfdetr_baseline_session\n} 2>&1 | tee -a " + shell_quote(container_evidence + "/build.log") + "\ncp " +
    shell_quote(build + "/mmltk_rfdetr_baseline_session") + " " + shell_quote(container_evidence + "/producer") + "\ncp " + shell_quote(build + "/historical_identity_wrap.h") + " " +
    shell_quote(build + "/historical_identity_wrap.rsp") + " " + shell_quote(container_evidence);
   must_toolchain(test_build_container + "-historical", build_command);
   const std::string produce = "set -euo pipefail\nMMLTK_RFDETR_BASELINE_OUTPUT=" + shell_quote(container_evidence) + " " + shell_quote(container_evidence + "/producer") +
                               " '[historical_producer]' 2>&1 | tee " + shell_quote(container_evidence + "/producer.log");
   must_toolchain(test_run_container + "-historical", produce, "compute,utility");
   require(trim(source_git({"status", "--porcelain", "--untracked-files=all"})).empty(), "historical application source changed during production");
   auto record = support::json::parse(read_text(evidence + "/historical.json"));
   record["format_version"] = 1;
   record["application_revision"] = revision;
   record["source_tree"] = tree;
   record["source_tree_clean"] = true;
   record["preparation_identity"] = identity;
   record["build_image"] = image_id(build_image);
   record["tools_image"] = historical_tools_image;
   record["build_path"] = "producer";
   record["build_sha256"] = file_hash(evidence + "/producer");
   record["build_transcript"] = "build.log";
   record["producer_transcript"] = "producer.log";
   record["harness"] = {
    {"source", "rfdetr_baseline_session.cpp"}, {"include", "rfdetr_baseline_session.cmake"}, {"identity_declarations", "historical_identity_wrap.h"}, {"link_options", "historical_identity_wrap.rsp"}
   };
   record["files"] = support::json::array();
   record["inputs"] = support::json::array();
   for (const auto& entry : fs::recursive_directory_iterator(evidence)) {
    if (!entry.is_regular_file()) continue;
    const auto relative = entry.path().lexically_relative(evidence).generic_string();
    const auto hash = file_hash(entry.path().string());
    record["files"].push_back({{"path", relative}, {"sha256", hash}, {"bytes", entry.file_size()}});
    if (relative.starts_with("inputs/")) record["inputs"].push_back({{"path", relative}, {"sha256", hash}});
   }
   verify(record);
   write_text(evidence + "/.baseline.partial", record.dump(2) + "\n");
   fs::rename(evidence + "/.baseline.partial", evidence + "/baseline.json");
  }
  verify(support::json::parse(read_text(evidence + "/baseline.json")));
  // No renaming of original products: session paths and dataset mtimes are
  // identity-bearing evidence. Current continuation writes to its own root.
  // Reapply custody after interrupted publication as well as fresh production.
  for (const auto& entry : fs::recursive_directory_iterator(evidence)) {
   const auto filename = entry.path().filename().string();
   // Original session custody uses O_RDWR flock files; their empty contents
   // remain hash-bound while current readers acquire/release ordinary leases.
   const bool lease = filename == ".lease" || filename.starts_with(".session.");
   if (entry.is_regular_file() && !lease) fs::permissions(entry.path(), fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
  }
  test_environment.push_back("MMLTK_RFDETR_BASELINE_SESSION=" + container_evidence);
  release_mutation();
 }
 void ensure_validation_image() {
  const auto runtime_result = docker({"image", "inspect", image_name, "--format", "{{.Id}}"}, {.capture = true});
  require(!runtime_result.status, "headless compositor requires the packaged runtime image; run ./mmltk --build first");
  const auto runtime_id = trim(runtime_result.out), runtime_alias = image_alias("wayland-runtime", runtime_id);
  const auto build_result = docker({"image", "inspect", build_image, "--format", "{{.Id}}"}, {.capture = true});
  require(!build_result.status, "headless compositor requires the GCC 16.2 build image; run ./mmltk --build first");
  const auto build_id = trim(build_result.out), build_alias = image_alias("wayland-build", build_id);
  cached_image("default", "-", validation_image, repo + "/docker/Dockerfile.wayland-validation", "wayland-validation",
   fingerprint({"wayland-validation", runtime_id, build_id}, {"docker/Dockerfile.wayland-validation", "tools/wayland/headless_weston_seat.cpp", "tools/CMakeLists.txt", "tools/cmake/Toolchain.cmake",
                                                              "tools/cmake/RuntimeClosure.cmake", "tools/cmake/StdModules.cmake"}),
   repo,
   {"--build-context", "mmltk_runtime=docker-image://" + runtime_alias, "--build-context", "mmltk_build=docker-image://" + build_alias, "--build-arg", "MMLTK_RUNTIME_IDENTITY=" + runtime_id,
    "--build-arg", "MMLTK_BUILD_IDENTITY=" + build_id});
  verify_alias(runtime_alias, runtime_id);
  verify_alias(build_alias, build_id);
  verify_label(validation_image, "runtime-identity", runtime_id);
  verify_label(validation_image, "build-identity", build_id);
 }
 std::optional<std::string> test_environment_value(std::string_view name) const {
  for (const auto& entry : std::views::reverse(test_environment)) {
   const auto separator = entry.find('=');
   if (entry.substr(0, separator) == name) return separator == std::string::npos ? env(std::string(name)) : entry.substr(separator + 1);
  }
  return std::nullopt;
 }
 void explicit_test_environment(Args& args, const support::Environment& owned = {}) {
  for (const auto& entry : test_environment) {
   const auto name = entry.substr(0, entry.find('='));
   if (!owned.contains(name) && name != "MMLTK_LOG_LEVEL" && name != "MMLTK_LOG_FILE" && name != "MMLTK_LOG_DIR" && name != "MMLTK_DMA_STORAGE_LAYOUT" && name != "MMLTK_DMA_FILE_UNAVAILABLE")
    append(args, {"--env", entry});
  }
 }
 void forwarded_test_environment(Args& args) {
  native_environment(args);
  for (const auto* name :
   {"MMLTK_RUN_WORKSPACE_VULKAN_TEST", "MMLTK_RUN_EXPLORE_CUDA_TEST", "MMLTK_RUN_WORKSPACE_WAYLAND_INTEGRATION", "MMLTK_GDR_TEST_DEVICE", "MMLTK_TRAINING_TEST_DEVICE_IDS", "MMLTK_GDR_TEST_BACKEND",
    "TSAN_OPTIONS", "MMLTK_GUI_TRACE_FILE", "MMLTK_GUI_PIXEL_TRACE"})
   if (auto value = env(name); !value.empty()) {
    if (std::string_view(name) == "MMLTK_GUI_TRACE_FILE") value = host_path(value);
    append(args, {"--env", std::string(name) + "=" + value});
   }
 }
 using TestResults = std::map<std::string, int>;
 int test_program(const std::string& graph, const std::string& executable, const Args& arguments, const Args& batch = {}, TestResults* outcomes = nullptr) {
  const auto executable_path = graph + "/" + executable;
  owned_dirs({cache + "/tests/rfdetr"});
  common_groups();
  Args args{
   "run", "--rm", "--init", "-i", "--name", test_run_container, "--ipc", "host", "--network", "host", "--user", user(), "--env", "HOME=" + workspace_path(compiler.home), "--env",
   "GBM_BACKENDS_PATH=/usr/lib/x86_64-linux-gnu/gbm:/usr/lib64/gbm", "--env", "MMLTK_REPO_ROOT=/workspace", "--env", "MMLTK_RFDETR_TEST_CACHE_DIR=" + container_cache + "/tests/rfdetr",
   "--volume", repo + ":/workspace:rw", "--volume", "/:/host:rw", "--workdir", "/workspace"
  };
  graphics_devices(args);
  if (capture_desktop) {
   commands::compiler_devices(args, true, false, {}, false, true);
   qualification_environment(args);
   transport_environment(args, *capture_desktop);
  } else if (capture_rt) {
   commands::compiler_devices(args, true, true, {}, fs::is_directory("/sys/bus/usb/drivers/uvcvideo"), true);
   // devtmpfs follows UVC detach/reattach and makes the authenticated
   // supervisor's USB node visible under the same rules as packaged runs.
   append(args, {"--volume", "/dev:/dev"});
  } else
   append(args, {"--security-opt", "seccomp=unconfined"});
  execution_policy(args);
  labels(args, mode);
  const bool tty = isatty(0) && isatty(1);
  if (tty) args.push_back("-t");
  if (const auto camera = test_environment_value("MMLTK_LIVE_CAMERA_PATH"); !capture_rt && camera && !camera->empty() && fs::exists(*camera)) {
   require(matches(*camera, "/dev/video[0-9]+"), "expected /dev/videoN for hardware camera fixture");
   const auto root = fs::path("/sys/class/video4linux"), selected = fs::canonical(root / fs::path(*camera).filename() / "device");
   for (const auto& item : fs::directory_iterator(root)) {
    std::error_code ec;
    if (fs::canonical(item.path() / "device", ec) == selected && !ec) append(args, {"--device", "/dev/" + item.path().filename().string()});
   }
  }
  using commands::TestInputs;
  const auto inputs = commands::test_inputs(executable);
  const bool physical_inputs = inputs == TestInputs::Dataset || std::ranges::any_of(batch, [](const auto& name) { return commands::test_inputs(name) == TestInputs::Dataset; });
  if (batch.empty() && inputs != TestInputs::Ordinary) {
   try {
    const auto paths = test_environment_value("MMLTK_DMA_RAW_TARGETS").value_or(env("MMLTK_DMA_RAW_TARGETS"));
    if (!paths.empty()) {
     Args devices;
     for (const auto& entry : support::split(paths, ':')) {
      const auto device = support::dma::shard_destination(entry);
      require(starts(device, "/dev/"), "raw fixture requires enrolled partition endpoints");
      append(devices, {"--device", device + ":" + device + ":rw"});
     }
     append(args, devices);
     append(args, {"--env", "MMLTK_DMA_RAW_TARGETS=" + paths});
    }
   } catch (const std::exception& failure) { append(args, {"--env", "MMLTK_DMA_RAW_UNAVAILABLE=" + std::string(failure.what())}); }
  }
  support::dma::project_storage(args, physical_inputs);
  logging_environment(args, "test", arguments);
  forwarded_test_environment(args);
  explicit_test_environment(args);
  append(args, groups);
  if (capture_rt) {
   diagnostic_tools(args);
   qualification_environment(args);
   transport_environment(args, *capture_usb);
   append(args, {"--env", "MMLTK_CAPTURE_RT_OBSERVE=1", "--user", "0"});
   Args case_program{executable_path};
   append(case_program, arguments);
   const auto wrapped = supervised(std::move(case_program));
   const auto result = owned_container(test_run_container, [&] {
    capture_mounts(args);
    append(args, {"--entrypoint", wrapped.front(), build_image});
    append(args, tail(wrapped));
    return docker(std::move(args));
   });
   settle_local_capture();
   return result.status;
  }
  if (!batch.empty()) {
   require(outcomes && !debugger && !capture_desktop && !capture_rt, "invalid native test batch");
   owned_dirs({repo + "/build/validation"});
   const std::string report = "/build/validation/native-" + std::to_string(wrapper_pid) + "-" + wrapper_start + ".tsv";
   const auto command = commands::native_test_batch(batch, graph, "/workspace" + report);
   append(args, {"--entrypoint", command.front(), build_image});
   append(args, tail(command));
   append(args, arguments);
   quiet_log("running " + std::to_string(batch.size()) + " native executables in one container, results in " + repo + report);
   const int container_status = owned_docker(test_run_container, args).status;
   std::ifstream receipt(repo + report);
   int first = 0;
   for (const auto& expected : batch) {
    std::string program, begin, end;
    int status{};
    if (!(receipt >> program >> status >> begin >> end) || program != expected || status < 0 || status > 255) {
     std::cerr << "mmltk: incomplete native test results at " << expected << '\n';
     return container_status ? container_status : 1;
    }
    outcomes->emplace(program, status);
    if (!first) first = status;
   }
   if (first != container_status) std::cerr << "mmltk: native suite result differs from the container exit status\n";
   return container_status ? container_status : first;
  }
  if (debugger) {
   append(args, {"--entrypoint", "/usr/bin/gdb", build_image});
   if (!tty) args.push_back("--batch");
   for (const auto& command : debugger_commands) append(args, {"-ex", command});
   if (debugger_commands.empty() && !tty) append(args, {"-ex", "run", "-ex", "bt"});
   append(args, {"--args", executable_path});
  } else
   append(args, {"--entrypoint", executable_path, build_image});
  append(args, arguments);
  return owned_docker(test_run_container, args).status;
 }
 Result workspace_program(const std::string& executable_path, const Args& arguments, bool ordinary_baseline = false, bool usb_baseline = false, const std::string& transcript = {}) {
  require(docker_ok({"image", "inspect", image_name}), "workspace-wayland requires the packaged runtime image; run ./mmltk --build first");
  owned_dirs({compiler.home, cache + "/tests/rfdetr", repo + "/build/validation"});
  prepare_mounts(true);
  common_groups();
  Args args{
   "run", "--rm", "--init", "-i", "--name", test_run_container, "--ipc", "host", "--network", "host", "--user", user(), "--tmpfs", tmpfs(), "--env",
   "HOME=" + workspace_path(compiler.home), "--env", "MMLTK_REPO_ROOT=/workspace", "--env",
   "MMLTK_RFDETR_TEST_CACHE_DIR=" + container_cache + "/tests/rfdetr", "--env", "MMLTK_RUN_WORKSPACE_WAYLAND_INTEGRATION=1", "--volume", repo + ":/workspace:rw", "--volume", "/:/host:rw", "--workdir",
   "/workspace"
  };
  graphics_devices(args);
  commands::compiler_devices(
   args, true, capture_rt && !ordinary_baseline, {}, capture_rt && fs::is_directory("/sys/bus/usb/drivers/uvcvideo"), !usb_baseline && (!capture_usb || capture_usb == CaptureTransport::UsbVramDma));
  execution_policy(args);
  native_environment(args);
  labels(args, mode);
  if (isatty(0) && isatty(1)) args.push_back("-t");
  append_gui_environment(args);
  support::dma::project_storage(args, true);
  logging_environment(args, "wayland", arguments);
  explicit_test_environment(args);
  append(args, {"--env", "MMLTK_WAYLAND_HOST_CHECKOUT=" + repo});
  append(args, groups);
  for (const auto& mount : mounts) append(args, {"--volume", mount});
  Args prefix;
  if (debugger) {
   prefix = {"/usr/bin/gdb", "--batch", "--return-child-result"};
   for (const auto& command : debugger_commands) append(prefix, {"-ex", command});
   if (debugger_commands.empty()) append(prefix, {"-ex", "run", "-ex", "bt"});
   prefix.push_back("--args");
  }
  if (capture_rt) append(args, {"--env", "MMLTK_CAPTURE_RT_COMPARE=1"});
  if (!ordinary_baseline && !usb_baseline) qualification_environment(args);
  if (capture_desktop) transport_environment(args, ordinary_baseline ? DesktopTransport::PipeWire : *capture_desktop);
  if (capture_usb) {
   transport_environment(args, usb_baseline ? CaptureTransport::V4l2 : *capture_usb);
   append(args, {"--env", "MMLTK_COMPARE_USB=1"});
  }
  auto invocation = commands::workspace_test_command(headless, executable_path, arguments, image_name, validation_image, prefix);
  if (capture_rt && !ordinary_baseline) {
   append(args, {"--env", "MMLTK_CAPTURE_RT_OBSERVE=1"});
   diagnostic_tools(args);
   append(args, {"--user", "0"});
   const auto entry = std::ranges::find(invocation, std::string{"--entrypoint"});
   require(entry != invocation.end() && invocation.end() - entry >= 3, "workspace capture supervisor requires an executable and image");
   Args workload{entry[1]};
   workload.insert(workload.end(), entry + 3, invocation.end());
   const auto image = entry[2];
   invocation.erase(entry, invocation.end());
   auto wrapped = supervised(std::move(workload));
   append(invocation, {"--entrypoint", wrapped.front(), image});
   append(invocation, tail(wrapped));
  }
  append(args, invocation);
  const auto result = owned_container(test_run_container, [&] {
   if (headless) {
    headless_cidfile = repository_cache + "/locks/headless-" + std::to_string(wrapper_pid) + "-" + wrapper_start + ".cid";
    args.insert(args.begin() + 1, {"--cidfile", headless_cidfile});
   }
   if (capture_rt && !ordinary_baseline) {
    Args custody;
    capture_mounts(custody);
    args.insert(args.begin() + 1, custody.begin(), custody.end());
   }
   return docker(std::move(args), {.capture = !transcript.empty(), .merge = !transcript.empty()});
  });
  if (!transcript.empty()) write_text(transcript, result.out);
  settle_local_capture();
  if (!headless_cidfile.empty()) {
   fs::remove(headless_cidfile);
   headless_cidfile.clear();
  }
  return result;
 }
 int studio_parity(const std::string& executable_path) {
  const auto attempt = studio_directory + (studio_reference ? ".capture-" : ".result-") + std::to_string(wrapper_pid) + "-" + wrapper_start;
  owned_dirs({parent(attempt)});
  require(fs::create_directory(attempt), "studio attempt already exists: " + attempt);
  owned_dirs({attempt});
  log("studio evidence " + attempt);
  const auto source = [&](Args arguments) {
   auto result = capture(source_git_args(repo, arguments));
   if (result.status) throw Exit{result.status};
   return std::move(result.out);
  };
  const auto revision = get(source_git_args(repo, {"rev-parse", "HEAD"}));
  auto patch = source({"diff", "--no-ext-diff", "--binary", revision, "--", "src", "third_party", "tools", "docker", "cmake", "CMakeLists.txt"});
  for (const auto& file : split_zero(source({"ls-files", "-z", "--others", "--exclude-standard", "--", "src", "third_party", "tools", "docker", "cmake"}))) {
   if (file.empty()) continue;
   auto change = capture(source_git_args(repo, {"diff", "--no-index", "--binary", "--", "/dev/null", file}));
   require(change.status == 1, "cannot archive untracked studio input: " + file);
   patch += change.out;
  }
  write_text(attempt + "/source.patch", patch);
  const auto mounted = "/workspace" + studio_directory.substr(repo.size());
  support::json request{
   {"directory", mounted}, {"reference", studio_reference}, {"smoke", studio_smoke}, {"cases", studio_cases}, {"runtime", image_name}, {"validation", validation_image}, {"revision", revision},
   {"tree", get(source_git_args(repo, {"rev-parse", revision + "^{tree}"}))}, {"patch_sha256", sha(std::move(patch))}
  };
  write_text(attempt + "/request.json", request.dump(2) + "\n");
  for (const auto file : {"/request.json", "/source.patch"}) chown((attempt + file).c_str(), uid, gid);
  test_environment.push_back("MMLTK_STUDIO_ATTEMPT=/workspace" + attempt.substr(repo.size()));
  const auto result = workspace_program(executable_path, {"workspace_wayland_studio_parity"});
  if (result.status) return result.status;
  const auto output = studio_reference ? studio_directory : attempt;
  const auto manifest = output + "/manifest.json";
  require(present(manifest) && trim(read_optional(output + "/manifest.sha256")) == get({"sha256sum", "--", manifest}).substr(0, 64), "missing or incomplete studio evidence: " + output);
  const auto record = support::json::parse(read_text(manifest));
  for (const auto& [key, value] : request.items()) require(record.at("request").at(key) == value, "studio parity request differs at " + key);
  const bool smoke = studio_reference ? studio_smoke : support::json::parse(read_text(studio_directory + "/manifest.json")).at("request").at("smoke").get<bool>();
  require(record.at("status") == "passed" && record.at("complete") == studio_cases.empty() && record.at("matrix") == (smoke ? "smoke" : "full") &&
           record.at("full_matrix") == (studio_cases.empty() && !smoke),
   "studio parity did not cover the requested cases");
  log("studio " + std::string(studio_reference ? "reference " : "comparison ") + manifest);
  return 0;
 }
 int compare_wayland_runtime(const std::string& executable_path) {
  const auto base = "build/validation/capture-performance-" + std::to_string(wrapper_pid);
  const auto output = repo + "/" + base, mounted = "/workspace/" + base;
  require(fs::create_directory(output), "comparison output already exists: " + output);
  owned_dirs({output});
  support::json comparison{{"requested_baseline_id", comparison_runtime}, {"pairs", support::json::array()}, {"status", "incomplete"}};
  if (!comparison_resume.empty()) {
   const auto prior = existing(comparison_resume);
   require(within(prior, repo + "/build/validation"), "resume comparison must be under this checkout's build/validation");
   comparison = support::json::parse(read_text(prior + "/comparison.json"));
   require(comparison.at("requested_baseline_id") == comparison_runtime && comparison.at("baseline_id") == comparison_runtime, "resume comparison baseline differs");
   const auto& completed = comparison.at("pairs");
   require(completed.is_array() && !completed.empty() && completed.size() < 5, "resume comparison requires one to four qualified pairs");
   require(bool(capture_desktop) == comparison.contains("desktop_treatment") && bool(selection_crops) == comparison.contains("selection_reference") &&
            bool(capture_usb) == comparison.contains("usb_reference") && bool(capture_rt && !capture_usb) == comparison.contains("scheduling_treatments"),
    "resume comparison requires the original selector and capture treatment options");
   image_name = comparison.at("candidate_id").get<std::string>();
   require(matches(image_name, "sha256:[[:xdigit:]]{64}"), "resume comparison candidate is not immutable");
   for (std::size_t pair = 0; pair < completed.size(); ++pair) {
    require(completed.at(pair).at("pair") == pair + 1, "resume comparison pair sequence is invalid");
    for (const auto role : {"baseline", "candidate"}) {
     const auto file = std::to_string(pair + 1) + "-" + role + ".json";
     fs::copy_file(prior + "/" + file, output + "/" + file);
     if (fs::is_regular_file(prior + "/" + file + ".log")) fs::copy_file(prior + "/" + file + ".log", output + "/" + file + ".log");
    }
   }
   for (const auto model : {"model.pt", "selection-model.pt"})
    if (fs::is_regular_file(prior + "/" + model)) fs::copy_file(prior + "/" + model, output + "/" + model);
   for (auto& pair : comparison.at("pairs"))
    if (!pair.contains("fixture_sha256")) pair["fixture_sha256"] = comparison.at("fixture_sha256");
   comparison["resumed_from"] = prior;
   comparison["status"] = "incomplete";
   for (auto field : {"reason", "current_run", "capability", "workload_observations", "observed_configurations"}) comparison.erase(field);
  }
  const auto write = [&] { oracle_record(output + "/comparison.json", comparison); };
  using Outcome = wayland::WorkloadOutcome;
  const auto stop = [&](Outcome outcome, const std::string& reason, std::optional<int> code = {}) {
   const auto status = reflection::enum_name(outcome);
   comparison["status"] = status;
   comparison["reason"] = reason;
   write();
   log("performance comparison " + std::string(status) + ": " + reason + " (" + output + "/comparison.json)");
   return code.value_or(static_cast<int>(outcome));
  };
  write();
  try {
   if (!docker_ok({"image", "inspect", image_name}) || !docker_ok({"image", "inspect", comparison_runtime})) return stop(Outcome::unavailable, "requested local immutable runtime is unavailable");
   const auto candidate_id = image_id(image_name), baseline_id = image_id(comparison_runtime);
   comparison["baseline_id"] = baseline_id;
   comparison["candidate_id"] = candidate_id;
   if (baseline_id.empty() || candidate_id.empty()) return stop(Outcome::unavailable, "requested immutable runtime is unavailable");
   const auto screen_rate = test_environment_value("MMLTK_WAYLAND_SCREEN_DMA_RATE").value_or("");
   const bool desktop_pair = capture_desktop.has_value() || !screen_rate.empty();
   if (capture_desktop) {
    const support::json treatment{
     {"baseline", reflection::enum_name(DesktopTransport::PipeWire)}, {"candidate", reflection::enum_name(*capture_desktop)}, {"rate", screen_rate.empty() ? "120/1" : screen_rate},
     {"different_packages", candidate_id != baseline_id}
    };
    if (!comparison_resume.empty() && comparison.at("desktop_treatment") != treatment) return stop(Outcome::ineligible, "desktop comparison treatment changed");
    comparison["desktop_treatment"] = treatment;
   }
   if (baseline_id != comparison_runtime || (!capture_rt && !capture_desktop && !selection_crops && candidate_id == baseline_id))
    return stop(Outcome::ineligible, "two distinct immutable packages are required");
   const std::array ids{baseline_id, candidate_id};
   std::array<std::string, 2> validations;
   for (unsigned variant = 0; variant < 2; ++variant) {
    image_name = ids[variant];
    if (comparison_resume.empty()) {
     validation_image = "mmltk-performance-validation:" + ids[variant].substr(7);
     ensure_validation_image();
     validations[variant] = image_id(validation_image);
    } else {
     validations[variant] = comparison.at("validation_images").at(variant ? "candidate" : "baseline").get<std::string>();
     if (!docker_ok({"image", "inspect", validations[variant]})) return stop(Outcome::unavailable, "resumed immutable validation image is unavailable");
    }
    verify_label(validations[variant], "runtime-identity", ids[variant]);
   }
   comparison["validation_images"] = {{"baseline", validations[0]}, {"candidate", validations[1]}};
   comparison["fixture_sha256"] = get({"sha256sum", compiler.cmake / test_config / "mmltk_workspace_wayland_integration"}).substr(0, 64);
   write();
   std::map<std::string, std::vector<double>> deltas;
   for (const auto& pair : comparison.at("pairs"))
    for (const auto& [stage, metrics] : pair.at("candidate_minus_baseline").items())
     for (const auto& [field, value] : metrics.items())
      if (value.is_number()) deltas[stage + "/" + field].push_back(value.get<double>());
   bool same_usb_images = false;
   for (unsigned pair = static_cast<unsigned>(comparison.at("pairs").size()); pair < 5; ++pair) {
    std::array<support::json, 2> reports;
    for (unsigned order = 0; order < 2; ++order) {
     const auto variant = (pair + order) % 2;
     const auto file = std::to_string(pair + 1) + (variant ? "-candidate.json" : "-baseline.json");
     image_name = ids[variant];
     validation_image = validations[variant];
     comparison["current_run"] = {{"pair", pair + 1}, {"role", variant ? "candidate" : "baseline"}, {"raw_file", file}, {"runtime_id", ids[variant]}, {"validation_id", validations[variant]}};
     write();
     const auto previous = test_environment.size();
     if (selection_crops) {
      test_environment.push_back("MMLTK_WAYLAND_SELECTION_CROPS=" + std::to_string(selection_crops));
      test_environment.push_back("MMLTK_RFDETR_SELECTION_METHOD=" + std::string(support::capture_rt::selection_role(variant != 0)));
     }
     test_environment.push_back("MMLTK_WAYLAND_PERFORMANCE_RESULT=" + mounted + "/" + file);
     if (capture_desktop && screen_rate.empty()) test_environment.push_back("MMLTK_WAYLAND_SCREEN_DMA_RATE=120/1");
     if (const auto path = test_environment_value("MMLTK_LIVE_CAMERA_PATH"); !desktop_pair && path && !path->empty()) {
      const int status = usb_diagnostic({"--video", "--device", *path});
      if (status) {
       comparison["camera"] = *path;
       return stop(Outcome::unavailable, "USB diagnostic could not establish live camera capability");
      }
     }
     const auto transcript = capture_usb ? output + "/" + file + ".log" : std::string{};
     if (!transcript.empty()) {
      comparison["current_run"]["transcript"] = file + ".log";
      write();
     }
     // A single skipped Catch case can publish an explicit capability report.
     // The required per-run file below still rejects an empty or unmatched run.
     const auto result = workspace_program(executable_path, {"workspace_wayland_performance", "--allow-running-no-tests"}, variant == 0 && !capture_usb, variant == 0 && capture_usb, transcript);
     test_environment.resize(previous);
     if (capture_rt && (variant || capture_usb) && result.status == mmltk::common::system::capture_admission_unavailable_exit)
      return stop(Outcome::unavailable, "the capture supervisor could not admit the requested host reservation; see the fixture transcript");
     if (result.status) return stop(Outcome::failed, "packaged fixture exited with status " + std::to_string(result.status));
     if (!fs::is_regular_file(output + "/" + file)) return stop(Outcome::failed, "packaged fixture did not write its measurement");
     reports[variant] = support::json::parse(read_text(output + "/" + file));
     if (reports[variant].contains("unavailable")) {
      comparison["capability"] = reports[variant];
      return stop(Outcome::unavailable, "fixture reported missing hardware capability");
     }
     if (reports[variant].contains("workload_issue")) {
      const auto& report = reports[variant];
      comparison["workload_observations"][variant ? "candidate" : "baseline"] = report;
      const auto reason = report.at("reason").get<std::string>();
      const auto kind = reflection::try_enum_from_name<wayland::WorkloadIssueKind>(report.at("workload_issue").get<std::string>());
      require(kind.has_value(), "unknown workload observation");
      const auto outcome = wayland::classification(*kind).outcome;
      if (outcome != wayland::WorkloadOutcome::ineligible) return stop(outcome, reason);
     }
    }
    for (const auto& report : reports)
     if (report.contains("workload_issue")) {
      for (unsigned role = 0; role < 2; ++role)
       if (reports[role].contains("fixture")) comparison["observed_configurations"][role ? "candidate" : "baseline"] = reports[role].at("fixture");
      return stop(Outcome::ineligible, report.at("reason").get<std::string>());
     }
    if (capture_usb) {
     try {
      same_usb_images = support::capture_rt::compare_usb_treatment(reports, *capture_usb, ids, validations, comparison["usb_reference"]);
     } catch (const support::ToolError& error) { return stop(static_cast<Outcome>(error.status), error.what()); }
    }
    const auto& baseline = reports[0].at("fixture");
    const auto& candidate = reports[1].at("fixture");
    if (capture_usb) {
     comparison["usb_treatments"].push_back(
      {{"baseline", baseline.at("clock_policy").at("camera")}, {"candidate", candidate.at("clock_policy").at("camera")}, {"baseline_workers", reports[0].at("capture_scheduling")},
       {"candidate_workers", reports[1].at("capture_scheduling")}, {"different_packages", !same_usb_images}});
    } else {
     auto independent_candidate = candidate;
     if (capture_rt) {
      const auto& ordinary = reports[0].at("capture_scheduling");
      const auto& isolated = reports[1].at("capture_scheduling");
      if (ordinary.at("mode") != "ordinary-event-driven" || ordinary.at("verified") != true ||
          ordinary.at("active_workers") != reports[0].at("after_analysis").at("capture_scheduling").at("active_workers") ||
          reports[0].at("after_analysis").at("capture_scheduling").at("verified") != true || isolated.at("irq_route_verified") != true ||
          reports[1].at("after_analysis").at("capture_scheduling").at("irq_route_verified") != true || isolated.at("mode") != "isolated-active" || isolated.at("verified") != true ||
          isolated.at("active_workers").empty())
       return stop(Outcome::unavailable, "actual ordinary and isolated capture worker observations are required");
      const auto reserved = isolated.at("reserved").get<std::vector<int>>();
      const auto& ordinary_policy = baseline.at("clock_policy");
      auto& isolated_policy = independent_candidate.at("clock_policy");
      // The kernel withdraws the reserved logical CPUs from the application
      // domain. Reconstitute the available set before comparing host eligibility.
      auto available = [](const support::json& mask) {
       if (!mask.is_string()) throw std::runtime_error("missing effective CPU eligibility");
       return mmltk::common::system::parse_cpu_list(mask.get<std::string>());
      };
      auto house = available(isolated_policy.at("cpuset_effective"));
      house.insert(house.end(), reserved.begin(), reserved.end());
      std::ranges::sort(house);
      if (house != available(ordinary_policy.at("cpuset_effective"))) return stop(Outcome::ineligible, "CPU availability differs beyond the reservation");
      isolated_policy["cpuset_effective"] = ordinary_policy.at("cpuset_effective");
      try {
       support::capture_rt::compare_capture_policies(
        isolated.at("host"), ordinary_policy, isolated_policy, reports[0].at("platform").at("gpu_configured_clocks"), reports[1].at("platform").at("gpu_configured_clocks"));
      } catch (const support::ToolError& error) { return stop(static_cast<Outcome>(error.status), error.what()); }
      support::json treatment{
       {"ordinary", ordinary}, {"isolated", isolated}, {"different_packages", baseline_id != candidate_id},
       {"scope", baseline_id == candidate_id ? "same-package scheduling treatment" : "scheduling and package differences"}
      };
      comparison["scheduling_treatments"].push_back(treatment);
      if (pair && (comparison.at("scheduling_treatments").front().at("isolated").at("reserved") != isolated.at("reserved") ||
                   comparison.at("scheduling_treatments").front().at("isolated").at("host") != isolated.at("host")))
       return stop(Outcome::ineligible, "isolated reservation or supervised policy changed between pairs");
     }
     if (desktop_pair || test_environment_value("MMLTK_LIVE_CAMERA_PATH").value_or("").empty()) {
      try {
       support::capture_rt::compare_screen_admission(baseline, independent_candidate, pair ? &comparison.at("fixture") : nullptr);
      } catch (const support::ToolError& error) {
       comparison["observed_configurations"] = {{"baseline", baseline}, {"candidate", candidate}};
       return stop(static_cast<Outcome>(error.status), error.what());
      }
     }
     if (baseline != independent_candidate || (pair && comparison.at("fixture") != baseline)) {
      comparison["observed_configurations"] = {{"baseline", baseline}, {"candidate", candidate}};
      return stop(Outcome::ineligible, "observed camera mode, inputs, model, output or clock policy differs");
     }
    }
    if (!reports[1].at("native_probe_attached").get<bool>()) return stop(Outcome::failed, "candidate native sampler did not attach");
    for (unsigned variant = 0; variant < reports.size(); ++variant) {
     const auto& inline_draws = reports[variant].at("workload").at("held_encoder").at("all_canvas_draws_inline");
     if (!inline_draws.is_boolean()) return stop(Outcome::unavailable, std::string(variant ? "candidate" : "baseline") + " has no verified held workspace draw on the application canvas");
     if (variant && inline_draws == false) return stop(Outcome::failed, "candidate retained workspace used a separate pass on the application canvas");
    }
    for (const auto& report : reports) {
     const auto& policy = report.at("fixture").at("clock_policy");
     if (!policy.contains("wayland_current_outputs") || policy.at("wayland_current_outputs").empty() || !policy.contains("gpu") || !policy.at("gpu").contains("rows"))
      return stop(Outcome::unavailable, "compositor output or GPU power/driver conditions unavailable");
     if (!capture_usb && report.at("after_analysis").at("gpu_configured_clocks") != report.at("platform").at("gpu_configured_clocks"))
      return stop(Outcome::ineligible, "configured GPU persistence or clocks changed during active analysis");
     if (!capture_usb && report.at("after_analysis").at("clock_policy") != policy) return stop(Outcome::ineligible, "conditions changed during active analysis");
     bool pressure = false;
     for (const auto& edit : report.at("interaction"))
      if (edit.contains("within_one_render_period")) pressure = edit.at("within_one_render_period").get<bool>();
     if (!pressure) return stop(Outcome::ineligible, "trusted wheel deliveries did not fit one measured render period");
    }
    if (!pair) comparison["fixture"] = baseline;
    support::json change;
    const auto& previous = reports[0].at("windows");
    const auto& current = reports[1].at("windows");
    if (previous.size() != current.size()) return stop(Outcome::failed, "paired window inventory differs");
    for (const auto field : {"inspector_ready_and_navigation_ns", "start_to_model_ready_observation_ns"}) {
     const auto cold = reports[1].at(field).get<double>() - reports[0].at(field).get<double>();
     change["cold"][field] = cold;
     deltas[std::string("cold/") + field].push_back(cold);
    }
    unsigned analysis_sample{};
    bool measured_analysis = false;
    support::json display_coverage;
    for (std::size_t j = 0; j < previous.size(); ++j) {
     const auto& a = previous.at(j);
     const auto& b = current.at(j);
     require(a.at("stage") == b.at("stage") && a.at("instrumented") == b.at("instrumented"), "unmatched performance windows");
     auto stage = a.at("stage").get<std::string>();
     comparison["current_run"]["window"] = stage;
     const auto measured_stage = wayland::parse_workload_stage(stage);
     require(
      measured_stage && wayland::requirements(*measured_stage).reported() && a.at("instrumented") == wayland::requirements(*measured_stage).instrumented(), "invalid reported performance stage");
     if (*measured_stage == wayland::WorkloadStage::Analysis) {
      if (++analysis_sample > 1) stage += "-" + std::to_string(analysis_sample);
      for (const auto* matched : {&a, &b}) {
       if (matched->at("native_interval_ns") != std::uint64_t{mmltk::backend::media::live::performance::capture_analysis_seconds} * 1'000'000'000 ||
           matched->at("browser").value("interval_overflow", true))
        return stop(Outcome::ineligible, "incomplete matched analysis interval");
      }
     }
     auto paired = [&](const std::string& field, const support::json& left, const support::json& right) {
      if (!left.is_number() || !right.is_number()) return;
      const double difference = right.get<double>() - left.get<double>();
      change[stage][field] = difference;
      deltas[stage + "/" + field].push_back(difference);
     };
     const auto &pa = a.at("browser").at("product"), &pb = b.at("browser").at("product");
     if (baseline.at("screen") == true) {
      std::optional<std::string_view> copy_family;
      try {
       copy_family = support::capture_rt::compare_screen_window(*measured_stage, baseline, a, b);
      } catch (const support::ToolError& error) { return stop(static_cast<Outcome>(error.status), error.what()); }
      if (copy_family) {
       const std::string copies = "/copies/" + std::string(*copy_family);
       const auto &left = a.at("native"), &right = b.at("native");
       for (const auto& path : {copies + "/bytes", copies + "/rectangles", copies + "/mean_active_bytes_per_copy", std::string("/source_timestamp_to_gpu/older_than_period")}) {
        const support::json::json_pointer key(path);
        if (left.contains(key) && right.contains(key)) paired(path, left.at(key), right.at(key));
       }
       for (const auto metric : {"screen_pack", "source_timestamp_to_gpu"}) {
        const std::string metric_name(metric);
        support::json evidence = support::json::object();
        for (unsigned role = 0; role < 2; ++role) {
         const auto& native = role ? right : left;
         const auto it = native.find(metric);
         evidence[role ? "candidate" : "baseline"] = it != native.end() && it->is_object() && it->value("count", 0u) && !it->value("overflow", true) ? *it : support::json(nullptr);
        }
        for (const auto* quantile : {"p50_ns", "p95_ns", "p99_ns"}) {
         const auto &prior = evidence.at("baseline"), &next = evidence.at("candidate");
         if (prior.contains(quantile) && next.contains(quantile)) paired(metric_name + "/" + quantile, prior.at(quantile), next.at(quantile));
        }
        // Paired deltas grow the ordered JSON parent; publish the owned
        // measurement after those insertions have finished.
        change[stage]["screen_measurements"][metric_name] = std::move(evidence);
       }
      }
     }
     if (*measured_stage == wayland::WorkloadStage::Analysis) {
      const auto& native = b.at("native");
      const auto& previous_native = a.at("native");
      const auto& treatment = change[stage]["routes"] = {{"baseline", a.value("capture_route", support::json(nullptr))}, {"candidate", b.value("capture_route", support::json(nullptr))}};
      if (capture_desktop &&
          (baseline.at("screen") != true || treatment.at("baseline").is_null() || treatment.at("candidate").is_null() ||
           treatment.at("baseline").at("desktop") != reflection::enum_name(DesktopTransport::PipeWire) || treatment.at("candidate").at("desktop") != reflection::enum_name(*capture_desktop)))
       return stop(Outcome::unavailable, "both observed desktop routes must match the selected treatment");
      if (capture_usb && (!treatment.at("baseline").is_object() || !treatment.at("candidate").is_object() || treatment.at("baseline").at("camera") != reflection::enum_name(CaptureTransport::V4l2) ||
                          treatment.at("candidate").at("camera") != reflection::enum_name(*capture_usb)))
       return stop(Outcome::unavailable, "observed camera routes differ from the selected V4L2 and USB treatments");
      if ((capture_desktop || capture_usb == CaptureTransport::UsbVramDma) &&
          (treatment.at("baseline").value("qualification_run", false) || treatment.at("candidate").at("qualification_run") != qualify_capture))
       return stop(Outcome::ineligible, "qualification mode differs from the requested comparison");
      if (capture_desktop || capture_usb == CaptureTransport::UsbVramDma) {
       const auto& before = treatment.at("baseline");
       const auto& after = treatment.at("candidate");
       try {
        support::capture_rt::require_retained_reader(reports[1], after);
       } catch (const support::ToolError& error) {
        comparison["retained_reader"] = reports[1].value("retained_reader", support::json(nullptr));
        return stop(static_cast<Outcome>(error.status), error.what());
       }
       if (!before.value("known", false) || !after.value("known", false) || before.value("changed", true) || after.value("changed", true) ||
           (capture_desktop && after.value("verified", false) == qualify_capture))
        return stop(Outcome::unavailable, "capture route missing, changed or not admitted for this exact measurement window");
       if (capture_desktop && (!before.contains("layout") || !after.contains("layout") || before.at("layout") != after.at("layout")))
        return stop(Outcome::ineligible, "received desktop planes, visible region or color differ");
       if (!after.value("pitch", 0U) || !after.value("pixel_format", 0U)) return stop(Outcome::unavailable, "received pixel format or pitch unavailable");
       for (const auto* field : {"width", "height", "rate", "pixel_format", "pitch"})
        if (!before.contains(field) || !after.contains(field) || before.at(field) != after.at(field))
         return stop(Outcome::ineligible, "negotiated frame geometry, layout or cadence differs between capture treatments");
      }
      if (previous_native.contains("copies") && native.contains("copies")) {
       for (const auto& [name, current_copy] : native.at("copies").items()) {
        if (!previous_native.at("copies").contains(name)) continue;
        const auto& earlier = previous_native.at("copies").at(name);
        for (const auto* field : {"bytes", "rectangles", "mean_active_bytes_per_copy"}) {
         const auto path = "/copies/" + name + "/" + field;
         if (!change[stage].contains(path) && current_copy.contains(field) && earlier.contains(field)) paired(path, earlier.at(field), current_copy.at(field));
        }
       }
      }
      const support::json::json_pointer frames("/analysis/source_to_display");
      if (native.contains(frames) && previous_native.contains(frames)) {
       const auto& earlier = previous_native.at(frames);
       const auto& later = native.at(frames);
       if (earlier.value("overflow", true) || later.value("overflow", true)) return stop(Outcome::ineligible, "native capture observation capacity exceeded");
       if (capture_desktop || capture_usb == CaptureTransport::UsbVramDma) {
        for (const auto* observed : {&earlier, &later}) {
         if (!observed->value("coverage_complete", false) || observed->value("unaccounted_or_failed", 1U) || !observed->value("settled_in_window", 0U) || !observed->value("useful_completions", 0U))
          return stop(Outcome::failed, "capture observation lacks complete source dispositions or analyzed confirmations");
         if (!observed->value("distinct_confirmed_in_window", 0U) || observed->value("unpaired_confirmations", 1U) || observed->value("duplicates", 1U) || observed->value("stale", 1U) ||
             observed->value("invalid_clocks", 1U))
          return stop(Outcome::unavailable, "physical source confirmations are missing, ambiguous or lack exact release evidence");
        }
       }
       for (const auto& [field, value] : later.items()) {
        if (!earlier.contains(field)) continue;
        const auto prefix = "source_to_display/" + field;
        if (value.is_object()) {
         for (const auto& [stat, current_value] : value.items())
          if (earlier.at(field).contains(stat)) paired(prefix + "/" + stat, earlier.at(field).at(stat), current_value);
        } else
         paired(prefix, earlier.at(field), value);
       }
      } else if (capture_desktop || capture_usb == CaptureTransport::UsbVramDma) {
       return stop(Outcome::unavailable, "both source-to-display observation sets are required");
      }
      const auto left_age = support::capture_rt::analyzed_ages(previous_native);
      const auto right_age = support::capture_rt::analyzed_ages(native);
      change[stage]["matched_analyzed_ages"] = {{"baseline", left_age}, {"candidate", right_age}};
      comparison["current_run"]["matched_analyzed_ages"] = change[stage]["matched_analyzed_ages"];
      if (!native.is_object()) return stop(Outcome::failed, "no candidate observation in the active window");
      if (capture_usb) {
       const auto& prior = a.at("native");
       const auto period = candidate.at("older_than_period").at("threshold_ns").get<std::uint64_t>();
       change[stage]["baseline_v4l2_notification"] = support::capture_rt::capture_notification_distribution(prior, period);
       if (!native.contains("usb")) return stop(Outcome::unavailable, "native USB request measurement unavailable");
       const auto& usb = native.at("usb");
       for (auto key : {"first_chunk_to_write", "write_before_final_request", "final_request_to_ready", "first_chunk_to_physical_completion", "physical_completion_before_final_request"})
        if (!usb.contains(key) || !usb.at(key).value("count", 0u) || usb.at(key).value("overflow", true)) return stop(Outcome::unavailable, "matched USB request-to-frame timing unavailable");
       if (!native.contains(frames) || !support::capture_rt::complete_usb_transfer(usb, native.at(frames)))
        return stop(Outcome::failed, "missing physical request completion, GPU visibility or complete frame accounting");
       change[stage]["candidate_usb"] = usb;
       const auto overlap = support::capture_rt::usb_overlap(usb);
       if (overlap.is_null()) return stop(Outcome::unavailable, "USB submission or physical completion matched counts unavailable");
       change[stage]["subframe_overlap"] = overlap;
       if (overlap.at("physical").at("positive") == 0) comparison["candidate_measured_without_physical_overlap"] = true;
      } else if (capture_rt) {
       const auto period = candidate.at("older_than_period").at("threshold_ns").get<std::uint64_t>();
       const auto prior = support::capture_rt::capture_notification_distribution(a.at("native"), period);
       const auto current = support::capture_rt::capture_notification_distribution(native, period);
       change[stage]["notification_observations"] = {{"baseline", prior}, {"candidate", current}};
       if (current.is_null() || (prior.is_null() && baseline_id == candidate_id))
        return stop(Outcome::unavailable, "matched capture notification distributions require count, p95, p99, maximum and delivery-period misses");
       if (prior.is_null())
        change[stage]["notification_comparison"] = "unavailable in baseline package";
       else
        for (auto field : {"count", "p95_ns", "p99_ns", "maximum_observed_ns", "deadline_misses"}) paired(std::string("dequeue_to_acquisition/") + field, prior.at(field), current.at(field));
      }
      const auto source_unavailable = [&](const support::json& probe) {
       return selection_crops && probe.is_object() && probe.value("unavailable_source_timestamps", 0ULL) > 0 && probe.at("invalid_source_clocks") == 0 &&
              probe.at("source_timestamp_to_gpu").at("count") == 0;
      };
      for (const auto metric : {"source_timestamp_to_gpu", "physical_detector_span", "complete_provider_wall"}) {
       if ((capture_usb || source_unavailable(native)) && std::string_view(metric) == "source_timestamp_to_gpu") continue;
       const auto& sample = native.at(metric);
       if (!sample.at("count").get<unsigned>()) return stop(Outcome::unavailable, std::string("empty active native endpoint: ") + metric);
       if (sample.at("overflow").get<bool>()) return stop(Outcome::failed, std::string("active sample capacity exceeded: ") + metric);
      }
      for (const auto field : {"invalid_source_clocks", "invalid_provider_clocks"})
       if (native.at(field) != 0) return stop(Outcome::ineligible, std::string("active clock validation failed: ") + field);
      if (pa.at("last_frame_window") != pb.at("last_frame_window")) return stop(Outcome::ineligible, "rolling telemetry sample windows differ");
      display_coverage = {{"baseline", a.at("display_evidence")}, {"candidate", b.at("display_evidence")}};
      comparison["current_run"]["paired_display_coverage"] = display_coverage;
      for (const auto& [role, proof] : display_coverage.items()) {
       if (reports[role == "baseline" ? 0 : 1].at("native_probe_attached") != true) continue;
       if (proof.is_null()) return stop(Outcome::unavailable, role + " active native display evidence is unavailable");
       if (proof.at("coverage_complete") != true)
        return stop(Outcome::ineligible,
         role + " active display coverage is incomplete (loss reports " + proof.at("overlapping_loss_reports").dump() + ", invalid display clocks " + proof.at("invalid_display_clocks").dump() + ")");
      }
      for (const auto& [role, clock] : {std::pair{"baseline", pa.at("display_clock")}, std::pair{"candidate", pb.at("display_clock")}})
       if (clock != "confirmed" && clock != "estimated") return stop(Outcome::unavailable, std::string(role) + " packaged display interval has no clock quality");
      if (pa.at("display_clock") != pb.at("display_clock")) return stop(Outcome::ineligible, "active display clock quality differs");
      for (const auto& [role, proof] : display_coverage.items()) {
       if (proof.is_null()) continue;
       if (proof.at("first_visible_source_overflow") == true) return stop(Outcome::unavailable, role + " active first-visible-source distribution overflowed");
       if (proof.at("clock") != pa.at("display_clock") || proof.at("observed") != true)
        return stop(Outcome::unavailable, role + " lacks first-visible-source timing and analyzed feedback at the active interval's clock quality");
      }
      if (selection_crops) {
       try {
        const auto left = support::capture_rt::selection_treatment(a.at("native"), baseline, a.at("browser"), selection_crops, false);
        const auto right = support::capture_rt::selection_treatment(native, candidate, b.at("browser"), selection_crops, true);
        if (left != right || (pair && comparison.at("selection_reference") != left)) return stop(Outcome::ineligible, "physical RF-DETR provider treatments differ");
        comparison["selection_reference"] = left;
        const auto& before = a.at("native").at("analysis");
        const auto& after = native.at("analysis");
        change[stage]["executed_selection"] = {{"baseline", before}, {"candidate", after}};
        const auto quality = mmltk::backend::media::live::performance::analyzed_endpoints[pa.at("display_clock") == "estimated"];
        const auto arrival = quality.arrival.name;
        if (left_age.at(arrival).is_null() || right_age.at(arrival).is_null()) return stop(Outcome::unavailable, "matched analyzed arrival age unavailable at actual display clock quality");
        for (const auto endpoint : {quality.arrival, quality.source}) {
         const std::string metric(endpoint.name);
         for (const auto* key : {"p50_ns", "p95_ns", "p99_ns", "maximum_observed_ns"}) {
          const auto& l = left_age.at(metric);
          const auto& r = right_age.at(metric);
          if (l.contains(key) && r.contains(key)) paired(metric + "/" + key, l.at(key), r.at(key));
         }
        }
       } catch (const support::ToolError& error) { return stop(static_cast<Outcome>(error.status), error.what()); }
      }
      for (const auto* product : {&pa, &pb}) {
       if (product->at("last_frame_window").is_null()) return stop(Outcome::failed, "active timing card has no rolling window descriptor");
       for (const auto& [key, value] : product->at("values").items()) {
        if ((capture_usb || (value.is_null() && source_unavailable(product == &pa ? a.at("native") : native))) && (key == "capture_to_gpu_rolling_ms" || key == "source_to_product_rolling_ms"))
         continue;
        if (!value.is_number()) return stop(Outcome::unavailable, "active packaged product metric unavailable: " + key);
        if (value.get<double>() < 0 || (key.ends_with("_fps") && value.get<double>() <= 0)) return stop(Outcome::failed, "invalid active packaged product metric: " + key);
       }
      }
      if (baseline.at("screen") == true && (a.at("source_ticks") == 0 || b.at("source_ticks") == 0 || !a.at("missed_source_ticks").is_number() || !b.at("missed_source_ticks").is_number()))
       return stop(Outcome::failed, "fixture did not observe the active source interval");
      measured_analysis = true;
     }
     for (const auto& [key, value] : pa.at("values").items()) {
      if (capture_usb && (key == "capture_to_gpu_rolling_ms" || key == "source_to_product_rolling_ms")) continue;
      if ((key == "arrival_to_display_2s_ms" || key == "product_to_display_2s_ms") && pa.at("display_clock") != pb.at("display_clock")) continue;
      paired("product/" + key, value, pb.at("values").at(key));
     }
     for (const auto field :
      {"/source_ticks", "/served_source_ticks", "/missed_source_ticks", "/browser/canvas_frames", "/browser/workspace_changes", "/browser/longest_canvas_gap_ms", "/fixture_cgroup_cpu_cores",
       "/producer_fps", "/fixture_cgroup_cpu_us", "/producer_frames", "/producer_allocations", "/browser/submit_count", "/browser/render_passes", "/browser/p50_interval_ms",
       "/browser/p95_interval_ms", "/browser/p99_interval_ms"}) {
      const support::json::json_pointer path(field);
      paired(field, a.at(path), b.at(path));
     }
    }
    if (!measured_analysis || analysis_sample != 3) return stop(Outcome::failed, "three matched analysis intervals required");
    const auto& baseline_interactions = reports[0].at("interaction_roundtrip");
    const auto& candidate_interactions = reports[1].at("interaction_roundtrip");
    for (const auto* groups : {&baseline_interactions, &candidate_interactions}) {
     for (const auto required : {"modal_entry_or_exit", "resize", "wheel_burst"}) {
      const auto found = groups->find(required);
      if (found == groups->end() || !found->contains("count") || found->at("count") == 0 || !found->contains("p50_ns") || !found->at("p50_ns").is_number())
       return stop(Outcome::failed, std::string("required confirmed interaction endpoint missing: ") + required);
     }
    }
    std::set<std::string> interactions;
    for (const auto* groups : {&baseline_interactions, &candidate_interactions})
     for (const auto& [name, summary] : groups->items()) interactions.insert(name);
    support::json interaction_coverage = support::json::object();
    for (const auto& interaction : interactions) {
     const auto left = baseline_interactions.find(interaction), right = candidate_interactions.find(interaction);
     const bool have_left = left != baseline_interactions.end(), have_right = right != candidate_interactions.end();
     interaction_coverage[interaction] = {
      {"baseline_count", have_left ? left->at("count") : support::json(0)}, {"candidate_count", have_right ? right->at("count") : support::json(0)},
      {"availability", have_left && have_right ? "both observed"
                       : have_left             ? "candidate unobserved"
                                               : "baseline unobserved"}
     };
     // Optional browser event observations are thresholded; absence is not a zero-duration sample.
     if (!have_left || !have_right) continue;
     const auto& summary = *left;
     const auto& other = *right;
     for (const auto field : {"p50_ns", "p95_ns", "p99_ns"}) {
      if (!summary.contains(field) || !other.contains(field)) continue;
      const auto metric = interaction + "/" + field;
      const double difference = other.at(field).get<double>() - summary.at(field).get<double>();
      change["interaction"][metric] = difference;
      deltas["interaction/" + metric].push_back(difference);
     }
    }
    comparison["pairs"].push_back(
     {{"pair", pair + 1}, {"first", pair % 2 ? "candidate" : "baseline"}, {"candidate_minus_baseline", change}, {"display_coverage", display_coverage}, {"interaction_coverage", interaction_coverage},
      {"fixture_sha256", comparison.at("fixture_sha256")},
      {"capture_targets", {{"baseline", reports[0].value("capture_targets", support::json(nullptr))}, {"candidate", reports[1].value("capture_targets", support::json(nullptr))}}}});
    write();
   }
   for (auto& [metric, values] : deltas) {
    std::ranges::sort(values);
    comparison["paired_spread"][metric] = {{"count", values.size()}, {"minimum", values.front()}, {"median", values[values.size() / 2]}, {"maximum", values.back()}};
   }
   if (capture_usb) {
    comparison["usb_route_qualification_eligible"] = same_usb_images;
    comparison["usb_comparison_scope"] = same_usb_images ? "same-package transport treatment" : "transport and package differences";
   }
   if (selection_crops) comparison["selection_scope"] = baseline_id == candidate_id ? "same-package stable and bounded selection" : "selection and package differences";
   comparison.erase("current_run");
   comparison["status"] = "complete";
   write();
   log("matched packaged performance reports: " + output + "/comparison.json");
   return 0;
  } catch (const std::exception& e) { return stop(Outcome::failed, e.what()); } catch (const Exit& e) {
   return stop(Outcome::failed, "wrapper operation failed; see command transcript", e.status);
  }
 }
 int headless_tool_tests(const Args& arguments = {}, Command fixture = Command::test_headless_compositor) {
  const auto id = existing_diagnostic_image(build_image, "docker daemon is unavailable", "headless compositor tooling requires existing image '" + build_image + "'"),
             name = container_name + "-headless-tool";
  Args args{
   "run", "--rm", "--init", "--name", name, "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--ulimit", "core=1:1", "--network", "none", "--user", user(), "--env",
   "PYTHONDONTWRITEBYTECODE=1", "--volume", repo + ":/workspace:ro", "--tmpfs", "/tmp:rw,nosuid,nodev,size=32m", "--workdir", "/workspace", "--entrypoint", "/workspace/build/tools/mmltk"
  };
  labels(args, mode);
  args.push_back(id);
  append(args, tail(tool_arguments(fixture, arguments)));
  return owned_docker(name, args).status;
 }
 int browser_tests(Args arguments) {
  std::string js_pattern, rust_package;
  while (!arguments.empty() && (arguments[0] == "--js-test-name-pattern" || arguments[0] == "--rust-package")) {
   require(arguments.size() >= 2 && !arguments[1].empty(), arguments[0] + " requires a value");
   (arguments[0] == "--js-test-name-pattern" ? js_pattern : rust_package) = arguments[1];
   arguments = tail(arguments, 2);
  }
  require(js_pattern.empty() || rust_package.empty(), "select JavaScript cases or a Rust package in one browser-app invocation");
  acquire_mutation();
  ensure_docker();
  cache_layout();
  ensure_build_image();
  Args escaped;
  for (const auto& argument : arguments) escaped.push_back(replace(argument, ";", "\\;"));
  const std::string configuration =
   quoted({"-DMMLTK_ICED_TEST_ARGUMENTS=" + joined(escaped, ";"), "-DMMLTK_ICED_JS_TEST_PATTERN=" + replace(js_pattern, ";", "\\;"), "-DMMLTK_ICED_TEST_PACKAGE=" + rust_package});
  quiet_log("running iced browser application tests");
  const std::string command = R"MMLTK(set -euo pipefail
browser_test_icds=""
for browser_test_icd in /etc/vulkan/icd.d/*nvidia*.json /usr/share/vulkan/icd.d/*nvidia*.json; do
 if [[ -r "${browser_test_icd}" ]]; then browser_test_icds+="${browser_test_icds:+:}${browser_test_icd}"; fi
done
if [[ -z "${browser_test_icds}" ]]; then
 printf "%s\n" "browser-app tests failed: container NVIDIA Vulkan ICD is unavailable" >&2
 exit 1
fi
export VK_DRIVER_FILES="${browser_test_icds}"
export WGPU_BACKEND=vulkan
)MMLTK" + tool_shell(Command::configure_cmake_graph) +
                              R"MMLTK( gui "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/gui" )MMLTK" + configuration + R"MMLTK(
# Keep the NVIDIA ICD and its initial-exec TLS loaded across headless device
# lifetimes; repeated dlopen/dlclose after test threads start exhausts static TLS.
LD_PRELOAD="libGLX_nvidia.so.0${LD_PRELOAD:+:${LD_PRELOAD}}" \
cmake --build "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/gui" --parallel "${MMLTK_JOBS}" --target mmltk_frontend_iced_tests
)MMLTK" + tool_shell(Command::check_toolchain_invariants) +
                              R"MMLTK( --repo-root /workspace --build-dir "${MMLTK_CONTAINER_CACHE_ROOT}/cmake/gui"
)MMLTK";
  const int status = owned_toolchain(test_run_container, command, "graphics,utility");
  release_mutation();
  return status;
 }
 static const Args& all_targets() {
  static const Args targets{
   "mmltk_acceptance",
   "mmltk_backend_data_tests",
   "mmltk_backend_imaging_resample_tests",
   "mmltk_backend_imaging_raster_tests",
   "mmltk_backend_imaging_annotation_tests",
   "mmltk_backend_imaging_explore_tests",
   "mmltk_backend_imaging_upscale_tests",
   "mmltk_backend_media_live_tests",
   "mmltk_backend_ml_layers_tests",
   "mmltk_backend_ml_cuda_tests",
   "mmltk_backend_models_catalog_tests",
   "mmltk_backend_models_rfdetr_contract_tests",
   "mmltk_backend_models_rfdetr_core_tests",
   "mmltk_backend_models_rfdetr_augmentation_tests",
   "mmltk_backend_models_rfdetr_export_tests",
   "mmltk_backend_media_video_tests",
   "mmltk_backend_models_rfdetr_inference_tests",
   "mmltk_backend_models_rfdetr_training_tests",
   "mmltk_common_system_tests",
   "mmltk_common_concurrency_tests",
   "mmltk_controller_annotation_tests",
   "mmltk_controller_browser_tests",
   "mmltk_controller_visual_systems_tests",
   "mmltk_controller_explore_tests",
   "mmltk_controller_upscale_tests",
   "mmltk_controller_live_tests",
   "mmltk_controller_services_tests",
   "mmltk_test_support_tests",
   "mmltk_controller_shell_tests",
   "mmltk_controller_data_compute_systems_tests",
   "mmltk_entrypoints_cli_tests",
   "mmltk_entrypoints_desktop_tests",
   "mmltk_controller_firefox_process_tests",
   "mmltk_entrypoints_tools_tests",
   "mmltk_frameworks_gpu_tests",
   "mmltk_frameworks_process_tests",
   "mmltk_frameworks_serialization_tests",
   "mmltk_frameworks_transport_tests",
   "mmltk_workspace_wayland_integration",
  };
  return targets;
 }
 static const std::map<std::string, Args>& native_suites() {
  static const std::map<std::string, Args> suites{
   {"application-systems",
    {
     "mmltk_controller_annotation_tests",
     "mmltk_controller_browser_tests",
     "mmltk_controller_services_tests",
     "mmltk_test_support_tests",
     "mmltk_controller_shell_tests",
     "mmltk_controller_data_compute_systems_tests",
     "mmltk_controller_visual_systems_tests",
     "mmltk_controller_explore_tests",
     "mmltk_controller_upscale_tests",
     "mmltk_controller_live_tests",
     "mmltk_frameworks_gpu_tests",
     "mmltk_backend_imaging_explore_tests",
     "mmltk_backend_media_live_tests",
     "mmltk_backend_media_video_tests",
    }},
   {"application-contracts",
    {
     "mmltk_controller_annotation_tests",
     "mmltk_controller_browser_tests",
     "mmltk_controller_services_tests",
     "mmltk_test_support_tests",
     "mmltk_controller_visual_systems_tests",
     "mmltk_controller_explore_tests",
     "mmltk_controller_upscale_tests",
     "mmltk_controller_live_tests",
     "mmltk_frameworks_serialization_tests",
    }},
   {"transport",
    {
     "mmltk_frameworks_transport_tests",
    }},
   {"browser-runtime",
    {
     "mmltk_entrypoints_desktop_tests",
     "mmltk_controller_firefox_process_tests",
    }},
   {"workspace-wayland",
    {
     "mmltk_workspace_wayland_integration",
    }},
   {"cuda-vulkan",
    {
     "mmltk_cuda_vulkan_interop",
    }},
   {"core",
    {
     "mmltk_controller_visual_systems_tests",
     "mmltk_acceptance",
     "mmltk_backend_data_tests",
     "mmltk_backend_imaging_resample_tests",
     "mmltk_backend_models_catalog_tests",
     "mmltk_common_system_tests",
     "mmltk_common_concurrency_tests",
     "mmltk_entrypoints_cli_tests",
     "mmltk_entrypoints_tools_tests",
    }},
   {"rfdetr",
    {
     "mmltk_backend_ml_layers_tests",
     "mmltk_backend_ml_cuda_tests",
     "mmltk_backend_imaging_raster_tests",
     "mmltk_backend_models_rfdetr_contract_tests",
     "mmltk_backend_models_rfdetr_core_tests",
     "mmltk_backend_models_rfdetr_augmentation_tests",
     "mmltk_backend_models_rfdetr_export_tests",
     "mmltk_backend_media_video_tests",
     "mmltk_backend_models_rfdetr_inference_tests",
     "mmltk_backend_models_rfdetr_training_tests",
    }},
   {"rfdetr-profile",
    {
     "mmltk_rfdetr_train_profile_runner",
     "mmltk_rfdetr_profile_runner",
    }},
   {"data-profile", {
                     "mmltk_backend_data_profile_runner",
                    }},
  };
  return suites;
 }
 int run_tests(const std::string& selected, Args arguments) {
  const bool native_reader = selected == "application-systems" && test_executable == "mmltk_controller_live_tests" && arguments == Args{"[live_retained_physical]"} && qualify_capture && !debugger;
  const auto capture_device = test_environment_value("MMLTK_CUDA_TEST_DEVICE");
  const bool selected_device = capture_device && matches(*capture_device, "[0-9]+");
  const auto device_variables = static_cast<std::size_t>(selected_device);
  require(!capture_desktop || selected == "workspace-wayland" || (native_reader && !capture_rt && test_environment.size() == device_variables && *capture_desktop == DesktopTransport::DesktopVramDma),
   "desktop capture tests require workspace-wayland or the scoped physical Live reader");
  const bool native_acquisition = selected == "application-systems" && test_executable == "mmltk_backend_media_live_tests" && arguments == Args{"[usb_acquisition]"} && capture_usb &&
                                  (*capture_usb != CaptureTransport::UsbVramDma || qualify_capture);
  const bool native_physical = (native_reader || (selected == "application-systems" && test_executable == "mmltk_backend_media_live_tests" && arguments == Args{"[usb_vram_physical]"})) &&
                               capture_usb == CaptureTransport::UsbVramDma && qualify_capture;
  const bool native_usb = (native_acquisition || native_physical) && !debugger && test_environment.size() == 1 + device_variables &&
                          matches(test_environment_value("MMLTK_LIVE_CAMERA_PATH").value_or(""), "/dev/video[0-9]+");
  require(!capture_rt || native_usb || selected == "workspace-wayland" || selected == "headless-compositor",
   "native USB fixture requires application-systems with mmltk_backend_media_live_tests [usb_acquisition] or [usb_vram_physical], or mmltk_controller_live_tests [live_retained_physical], --env "
   "MMLTK_LIVE_CAMERA_PATH=/dev/videoN and --capture-usb=ROUTE; UsbVramDma requires --qualify-capture");
  require(!headless || selected == "workspace-wayland", "--headless-compositor is only valid with --test workspace-wayland");
  require(!(upstream_tests || encoder_pretraining_tests || quantization_tests) || selected == "rfdetr" || selected == "all", "--with-upstream is only valid with --test rfdetr or all");
  if (selected == "list" || selected == "help" || selected == "-h" || selected == "--help") {
   require(arguments.empty(), "--test " + selected + " does not accept additional arguments");
   std::cout << commands::test_help;
   return 0;
  }
  if (selected == "gui" || selected == "tsan") die("--test " + selected + " is unavailable in the native Catch2 test graph");
  if (selected == "headless-compositor" || selected == "headless-compositor-tool" || selected == "cleanup-tool" || selected == "log-query-tool") {
   require(!test_config_explicit, "--test " + selected + " does not accept --config");
   require(test_executable.empty(), "--test " + selected + " does not accept --executable");
   require(!debugger, "--test " + selected + " does not accept --gdb or --gdb-command");
   require(test_environment.empty(), "--test " + selected + " does not accept --env");
   begin_test(selected);
   if (selected == "headless-compositor-tool") {
    const auto compositor = headless_tool_tests(arguments);
    if (compositor && compositor != 2) return compositor;
    const auto isolation = headless_tool_tests(arguments, Command::test_capture_isolation);
    return isolation == 2 && compositor == 0 ? 0 : isolation;
   }
   if (selected == "cleanup-tool") return cleanup_tool_tests(arguments);
   if (selected == "log-query-tool") {
    quiet_log("running log query tooling fixture tests");
    return log_tool(true, arguments);
   }
   acquire_mutation();
   ensure_docker();
   cache_layout();
   ensure_validation_image();
   headless = true;
   if (arguments.empty()) arguments.push_back("/usr/bin/true");
   const int status = workspace_program(arguments[0], tail(arguments)).status;
   release_mutation();
   return status;
  }
  if (selected == "browser-app") {
   require(test_config == "release", "--test browser-app owns its GUI graph and does not accept --config");
   require(test_executable.empty(), "--test browser-app does not accept --executable");
   require(!debugger, "--test browser-app does not accept --gdb");
   begin_test(selected);
   return browser_tests(arguments);
  }
  if (selected == "rfdetr-profile" && test_executable != "mmltk_rfdetr_profile_runner") {
   require(!test_config_explicit || test_config == "dev", "rfdetr-profile requires the instrumented dev configuration");
   test_config = "dev";
   if (test_executable.empty()) test_executable = "mmltk_rfdetr_train_profile_runner";
  }
  Args targets, executables;
  if (selected == "build" || selected == "all") {
   require(selected != "build" || arguments.empty(), "--test build does not accept Catch2 arguments");
   targets = all_targets();
   if (selected == "all")
    for (const auto& target : targets)
     if (target != "mmltk_workspace_wayland_integration") executables.push_back(target);
  } else if (const auto it = native_suites().find(selected); it != native_suites().end()) {
   targets = it->second;
   executables = targets;
  } else {
   std::cerr << commands::test_help;
   die("unknown test suite '" + selected + "'");
  }
  if (!test_executable.empty()) {
   require(std::find(targets.begin(), targets.end(), test_executable) != targets.end(), "test executable '" + test_executable + "' is not owned by suite '" + selected + "'");
   targets = {test_executable};
   if (selected != "build") {
    require(std::find(executables.begin(), executables.end(), test_executable) != executables.end(), "target '" + test_executable + "' is not an executable in suite '" + selected + "'");
    executables = {test_executable};
   }
  }
  const bool workspace = selected == "workspace-wayland", cuda_vulkan = selected == "cuda-vulkan";
  require(
   comparison_runtime.empty() || (workspace && headless && arguments.empty() && !debugger), "--compare-runtime requires workspace-wayland --headless-compositor without a case filter or debugger");
  if (workspace) { require(test_config == "release", "workspace-wayland requires the packaged release graph"); }
  if (cuda_vulkan) {
   require(test_config == "release", "cuda-vulkan requires the release graph");
   require(!debugger, "cuda-vulkan runs in the existing validation image without a debugger");
   require(test_environment.empty(), "cuda-vulkan accepts positional program arguments, not --env");
  }
  require(!debugger || executables.size() == 1, "--gdb requires a suite with one executable or an explicit --executable");
  begin_test(selected);
  if (quantization_tests && !test_environment_value("MMLTK_RFDETR_QUANTIZATION_DIR")) {
   const auto preparation = oracle({"--quantization-only"}, true);
   if (preparation) return preparation;
  }
  if (encoder_pretraining_tests && !test_environment_value("MMLTK_RFDETR_ENCODER_PRETRAINING_DIR")) {
   const auto preparation = oracle({"--encoder-pretraining-only"}, true);
   if (preparation) return preparation;
  }
  if (upstream_tests) {
   if (!test_environment_value("MMLTK_RFDETR_UPSTREAM_ORACLE_DIR")) {
    const auto preparation = oracle({}, true);
    if (preparation) return preparation;
   }
   if (!test_environment_value("MMLTK_RFDETR_BASELINE_SESSION")) prepare_baseline_session();
  }
  acquire_mutation();
  std::string oracle_root, oracle_attempt;
  bool owns_oracle_attempt = false;
  if (const auto reference = test_environment_value("MMLTK_RFDETR_UPSTREAM_ORACLE_DIR"); (selected == "rfdetr" || selected == "all") && reference) {
   oracle_root = *reference;
   if (oracle_root.starts_with("/host/"))
    oracle_root.erase(0, 5);
   else if (oracle_root.starts_with("/workspace/"))
    oracle_root = repo + oracle_root.substr(10);
   oracle_root = existing(oracle_root);
   oracle_attempt = test_environment_value("MMLTK_RFDETR_ORACLE_ATTEMPT").value_or("");
   owns_oracle_attempt = oracle_attempt.empty();
   if (owns_oracle_attempt) {
    oracle_attempt = begin_oracle_attempt(oracle_root);
    test_environment.push_back("MMLTK_RFDETR_ORACLE_ATTEMPT=" + oracle_attempt);
   }
   require(matches(oracle_attempt, "[0-9]+-[0-9]+") && present(oracle_root + "/comparisons/" + oracle_attempt + "/verdict.json"), "unadmitted oracle comparison attempt");
   const auto attempt_record = support::json::parse(read_text(oracle_root + "/comparisons/" + oracle_attempt + "/verdict.json"));
   require(attempt_record.at("status") == "incomplete" && attempt_record.at("manifest_sha256") == get({"sha256sum", oracle_root + "/manifest.json"}).substr(0, 64),
    "oracle attempt was completed or its reference changed");
  }
  ensure_docker();
  cache_layout();
  ensure_build_image();
  if (test_config == "release") firefox_build_input();
  const auto graph = (compiler.cmake / test_config).string();
  const auto mounted_graph = workspace_path(graph);
  std::string inventory;
  if (selected == "all" || selected == "build")
   inventory = tool_shell(Command::audit_test_inventory) + " --compile-database " + shell_quote(mounted_graph + "/compile_commands.json") + " --repo-root /workspace --expected-targets " +
               shell_quote(joined(all_targets()));
  quiet_log("building cached " + selected + " test graph with " + std::to_string(jobs) + " workers");
  const auto directory = shell_quote(mounted_graph);
  const auto configure = test_config == "release" ? commands::configure_release
                                                  : tool_shell(Command::configure_cmake_graph) + " dev " + directory +
                                                     " -DBUILD_MMLTK_BROWSER_HOST=OFF -DBUILD_MMLTK_FIREFOX_RUNTIME=OFF "
                                                     "-DMMLTK_BUILD_JOBS=\"${MMLTK_JOBS}\" -DMMLTK_FIREFOX_CACHE_ROOT=\"${MMLTK_FIREFOX_CACHE_ROOT}\"\n";
  const std::string command = "set -euo pipefail\n" + configure + inventory + "\ncmake --build " + directory + " --parallel \"${MMLTK_JOBS}\" --target " + quoted(targets) + "\n" +
                              tool_shell(Command::check_toolchain_invariants) + " --repo-root /workspace --build-dir " + directory;
  const auto graph_start = std::chrono::steady_clock::now();
  must_toolchain(test_build_container, command);
  const auto graph_time = std::chrono::duration<double>(std::chrono::steady_clock::now() - graph_start);
  quiet_log(std::format("{} test graph ready in {:.2f} s", selected, graph_time.count()));
  if (cuda_vulkan) {
   ensure_validation_image();
   const int status = gpu_executable(graph + "/" + executables[0], arguments);
   release_mutation();
   return status;
  }
  const bool full_capture = selected == "all" && test_executable.empty() && arguments.empty() && !capture_rt && !capture_desktop && !debugger;
  support::json prerequisite;
  int first_failure = 0;
  if (full_capture) {
   try {
    prerequisite = support::capture_rt::capture_prerequisite();
    std::cout << "Capture prerequisite " << prerequisite.dump() << std::endl;
    if (prerequisite.contains("absence")) {
     std::cout << "Physical USB unavailable. Checking storage integrity and production capture assembly, bounds, lifecycle and failure handling. No camera admission.\n";
     test_environment.push_back("MMLTK_CAMERA_ABSENCE=" + prerequisite.at("absence").get<std::string>());
    } else {
     const auto camera = prerequisite.at("camera").get<std::string>();
     require(!test_environment_value("MMLTK_LIVE_CAMERA_PATH") || *test_environment_value("MMLTK_LIVE_CAMERA_PATH") == camera, "physical camera differs from selected device");
    }
   } catch (const std::exception& error) {
    std::cerr << "Camera prerequisite failed: " << error.what() << '\n';
    first_failure = 1;
   }
  }
  const auto measured_camera = [&] { return full_capture && prerequisite.contains("camera") && !prerequisite.contains("absence"); };
  const auto retain = [&](int status) {
   if (!first_failure) first_failure = status;
  };
  if (workspace) {
   if (!studio_directory.empty()) {
    image_name = image_id(image_name);
    require(matches(image_name, "sha256:[[:xdigit:]]{64}"), "studio parity requires an immutable packaged runtime");
    validation_image = "mmltk-wayland-validation:" + image_name.substr(7);
   }
   if (commands::workspace_uses_compositor(headless, arguments) || debugger) ensure_validation_image();
   if (!studio_directory.empty()) {
    validation_image = image_id(validation_image);
    require(matches(validation_image, "sha256:[[:xdigit:]]{64}"), "studio parity requires an immutable validation image");
   }
   const auto executable_path = mounted_graph + "/" + executables[0];
   test_environment.emplace_back(
    "MMLTK_REQUIRED_TEST_CASES=workspace_wayland_retained,workspace_wayland_workflows,workspace_wayland_dpi,workspace_wayland_terminal,"
    "workspace_wayland_probe_recovery,workspace_wayland_gdr,workspace_wayland_quiet,workspace_wayland_performance");
   quiet_log("running " + executables[0]);
   if (!studio_directory.empty())
    retain(studio_parity(executable_path));
   else
    retain(comparison_runtime.empty() ? workspace_program(executable_path, arguments).status : compare_wayland_runtime(executable_path));
   release_mutation();
   return first_failure;
  }
  TestResults results;
  // Raw device grants are container-wide. Never widen a grant to a different
  // process. Upstream comparisons also bracket each executable with hashes.
  if (executables.size() > 1 && oracle_attempt.empty() && !debugger && !capture_rt && !capture_desktop &&
      test_environment_value("MMLTK_DMA_RAW_TARGETS").value_or(env("MMLTK_DMA_RAW_TARGETS")).empty()) {
   retain(test_program(mounted_graph, {}, arguments, executables, &results));
   executables.clear();
  }
  for (const auto& executable_name : executables) {
   quiet_log("running " + executable_name);
   const bool oracle_target = !oracle_attempt.empty() && std::ranges::contains(oracle_targets, executable_name);
   support::json receipt;
   std::string receipt_path, executable_hash;
   const auto executable_path = graph + "/" + executable_name;
   if (oracle_target) {
    require(read_text(graph + "/CMakeCache.txt").find("BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER:BOOL=ON") != std::string::npos, "required upstream comparison cases are disabled in the native build");
    executable_hash = get({"sha256sum", executable_path}).substr(0, 64);
    receipt_path = oracle_root + "/comparisons/" + oracle_attempt + "/" + executable_name + ".json";
    receipt = {
     {"attempt", oracle_attempt}, {"status", "incomplete"}, {"manifest_sha256", get({"sha256sum", oracle_root + "/manifest.json"}).substr(0, 64)},
     {"required_cases", arguments.empty() || arguments == Args{"[upstream_oracle]", "--warn", "UnmatchedTestSpec"}}, {"arguments", arguments}, {"executable", executable_name},
     {"sha256", executable_hash}, {"build_image", image_id(build_image)}, {"configuration", test_config}, {"cmake_cache_sha256", get({"sha256sum", graph + "/CMakeCache.txt"}).substr(0, 64)},
     {"compile_commands_sha256", get({"sha256sum", graph + "/compile_commands.json"}).substr(0, 64)}
    };
    oracle_record(receipt_path, receipt);
   }
   const int status = test_program(mounted_graph, executable_name, arguments);
   if (oracle_target) {
    require(get({"sha256sum", executable_path}).substr(0, 64) == executable_hash, "native comparison executable changed while running");
    receipt["status"] = status ? "failed" : "passed";
    receipt["exit_status"] = status;
    oracle_record(receipt_path, receipt);
   }
   results.emplace(executable_name, status);
   if (!status) continue;
   retain(status);
   if (selected != "all") {
    if (owns_oracle_attempt) finish_oracle_attempt(oracle_root, oracle_attempt);
    release_mutation();
    return status;
   }
  }
  if (full_capture) {
   const auto program = [&](const char* test, const char* filter) { retain(test_program(mounted_graph, test, {filter})); };
   qualify_capture = true;
   capture_desktop = DesktopTransport::DesktopVramDma;
   program("mmltk_controller_live_tests", "[live_retained_physical]");
   capture_desktop.reset();
   qualify_capture = false;
   if (prerequisite.contains("absence")) {
    const auto passed = [&](const char* name) { return results.contains(name) && results.at(name) == 0; };
    const bool storage_passed = passed("mmltk_backend_data_tests"), capture_passed = passed("mmltk_backend_media_live_tests");
    const bool alternative = storage_passed && capture_passed;
    std::cout
     << support::
         json{{"prerequisite", prerequisite}, {"nvme_suite_passed", storage_passed}, {"capture_path_suite_passed", capture_passed}, {"absent_card_alternative_passed", alternative}, {"physical_usb_timing", nullptr}, {"camera_qualified", false}}
          .dump()
     << std::endl;
    if (!alternative) retain(1);
   }
   if (measured_camera()) {
    test_environment.push_back("MMLTK_LIVE_CAMERA_PATH=" + prerequisite.at("camera").get<std::string>());
    program("mmltk_backend_media_live_tests", "[camera_restart_physical]");
    capture_usb = CaptureTransport::UsbVramDma;
    capture_rt = qualify_capture = true;
    program("mmltk_backend_media_live_tests", "[usb_vram_physical]");
    program("mmltk_controller_live_tests", "[live_retained_physical]");
    capture_rt = qualify_capture = false;
    capture_usb.reset();
    test_environment.pop_back();
   }
  }
  if (owns_oracle_attempt) finish_oracle_attempt(oracle_root, oracle_attempt);
  release_mutation();
  if (selected == "all" && test_executable.empty() && arguments.empty()) {
   const auto browser_status = browser_tests({});
   if (!first_failure) first_failure = browser_status;
   int cleanup_status = 0;
   try {
    cleanup_status = cleanup_tool_tests({});
   } catch (const Exit& error) {
    cleanup_status = error.status;
    release_mutation();
   }
   if (!first_failure) first_failure = cleanup_status;
   quiet_log("running log query tooling fixture tests");
   int log_status = 0;
   try {
    log_status = log_tool(true, {});
   } catch (const Exit& error) { log_status = error.status; }
   if (!first_failure) first_failure = log_status;
   int compositor_status = 0;
   try {
    compositor_status = headless_tool_tests();
    if (!compositor_status) compositor_status = headless_tool_tests({}, Command::test_capture_isolation);
   } catch (const Exit& error) { compositor_status = error.status; }
   if (!first_failure) first_failure = compositor_status;
  }
  return first_failure;
 }
 void parse_tests(Args arguments) {
  test_args.clear();
  // An explicitly exported evidence directory must also reach the required
  // plain all/Wayland invocations. This never schedules reference generation.
  if (suite == "all" || suite == "rfdetr" || suite == "workspace-wayland")
   for (const char* name : {"MMLTK_RFDETR_ENCODER_PRETRAINING_DIR", "MMLTK_RFDETR_QUANTIZATION_DIR"})
    if (const char* supplied = std::getenv(name)) test_environment.push_back(std::string(name) + "=" + (*supplied ? host_path(supplied) : std::string{}));
  const auto inherited_variables = test_environment.size();
  for (std::size_t i = 0; i < arguments.size(); ++i) {
   const auto& argument = arguments[i];
   if (argument == "--") {
    append(test_args, tail(arguments, i + 1));
    break;
   }
   if (argument == "--gdb") {
    debugger = true;
    continue;
   }
   if (argument == "--studio-reference" || argument == "--studio-compare") {
    require(studio_directory.empty(), "use --studio-reference or --studio-compare exactly once");
    require(i + 1 < arguments.size() && !arguments[i + 1].empty() && !arguments[i + 1].starts_with('-'), argument + " requires DIR");
    studio_reference = argument == "--studio-reference";
    studio_directory = arguments[++i];
    continue;
   }
   if (argument == "--studio-smoke") {
    require(!studio_smoke, "use --studio-smoke once");
    studio_smoke = true;
    continue;
   }
   if (argument == "--studio-case") {
    require(i + 1 < arguments.size() && matches(arguments[i + 1], "[a-z0-9][a-z0-9.-]*"), "--studio-case requires a case name");
    const auto& name = arguments[++i];
    require(!std::ranges::contains(studio_cases, name), "duplicate --studio-case " + name);
    studio_cases.push_back(name);
    continue;
   }
   if (argument.starts_with("--studio-")) die("unknown studio option: " + argument);
   if (argument.starts_with("--compare-rfdetr-selection")) {
    require(!selection_crops && (argument == "--compare-rfdetr-selection=1" || argument == "--compare-rfdetr-selection=3"), "use --compare-rfdetr-selection=1|3 once");
    selection_crops = argument.back() - '0';
    continue;
   }
   if (argument == "--compare-runtime") {
    require(i + 1 < arguments.size(), "--compare-runtime requires sha256:IMAGE_ID");
    comparison_runtime = arguments[++i];
    require(matches(comparison_runtime, "sha256:[[:xdigit:]]{64}"), "expected an immutable local image ID for --compare-runtime");
    continue;
   }
   if (argument == "--resume-comparison") {
    require(comparison_resume.empty() && i + 1 < arguments.size(), "--resume-comparison requires one prior comparison directory");
    comparison_resume = arguments[++i];
    continue;
   }
   if (argument == "--headless-compositor") {
    headless = true;
    continue;
   }
   if (argument == "--with-upstream") {
    require(!encoder_pretraining_tests && !quantization_tests, "choose one --with-upstream preparation mode");
    upstream_tests = true;
    continue;
   }
   if (argument.starts_with("--with-upstream=")) {
    require(argument == "--with-upstream=encoder-pretraining" || argument == "--with-upstream=quantization", "unknown --with-upstream preparation mode");
    require(!upstream_tests && !encoder_pretraining_tests && !quantization_tests, "choose one --with-upstream preparation mode");
    quantization_tests = argument == "--with-upstream=quantization";
    encoder_pretraining_tests = !quantization_tests;
    continue;
   }
   if (argument == "--config" || argument == "--executable" || argument == "--env" || argument == "--gdb-command") {
    const std::string message = argument == "--config"       ? "--config requires release or dev"
                                : argument == "--executable" ? "--executable requires a target name"
                                 : argument == "--env"       ? "--env requires NAME or NAME=VALUE"
                                                             : "--gdb-command requires one GDB command";
    require(i + 1 < arguments.size(), message);
    const auto value = arguments[++i];
    if (argument == "--config") {
     test_config = value;
     test_config_explicit = true;
    } else if (argument == "--executable")
     test_executable = value;
    else if (argument == "--gdb-command") {
     debugger = true;
     debugger_commands.push_back(value);
    } else {
     const auto name = value.substr(0, value.find('='));
     require(matches(name, "[A-Za-z_][A-Za-z0-9_]*"), "invalid --env name '" + name + "'");
     require(std::ranges::none_of(cpu.bindings(), [&](const auto& binding) { return binding.first == name; }), "select MMLTK_CPU_TARGET in the wrapper environment before --test");
     test_environment.push_back(value);
    }
   } else
    test_args.push_back(argument);
  }
  require(test_config == "release" || test_config == "dev", "--config must be release or dev");
  require(!studio_smoke || studio_reference, "--studio-smoke requires --studio-reference DIR");
  require(studio_cases.empty() || (!studio_reference && !studio_directory.empty()), "--studio-case requires --studio-compare DIR");
  if (!studio_directory.empty()) {
   require(suite == "workspace-wayland" && headless && test_config == "release", "studio parity requires --test workspace-wayland --headless-compositor in release");
   require(comparison_runtime.empty() && comparison_resume.empty() && !selection_crops, "studio parity cannot be combined with --compare-runtime or other performance options");
   require(!capture_rt && !capture_desktop && !qualify_capture && !debugger && test_executable.empty() && test_args.empty(),
    "studio parity selects its own case without hardware overrides, debugger, executable or Catch2 filters");
   require(test_environment.size() == inherited_variables, "studio parity owns its input and launch environment and does not accept --env");
   test_environment.clear();
   auto path = fs::absolute(studio_directory).lexically_normal();
   if (!path.has_filename() && path != path.root_path()) path = path.parent_path();
   studio_directory = normalized(path);
   require(within(studio_directory, repo + "/build/validation", false) && path == fs::path(studio_directory), "studio parity DIR must be below this checkout's build/validation without symlinks");
   for (auto ancestor = path.parent_path(); ancestor != repo; ancestor = ancestor.parent_path())
    require(!fs::exists(ancestor / "manifest.sha256"), "cannot create studio evidence inside a sealed directory");
   if (studio_reference)
    require(!fs::exists(studio_directory), "studio reference already exists: " + studio_directory);
   else
    require(fs::is_regular_file(studio_directory + "/manifest.json") && fs::is_regular_file(studio_directory + "/manifest.sha256"), "missing sealed studio reference: " + studio_directory);
  }
  require(comparison_resume.empty() || (suite == "workspace-wayland" && headless && !comparison_runtime.empty() && !debugger && test_args.empty() && test_executable.empty()),
   "--resume-comparison requires workspace-wayland --headless-compositor --compare-runtime ID without a case filter or debugger");
  if (!comparison_runtime.empty()) {
   require(
    !capture_desktop || (*capture_desktop == DesktopTransport::DesktopVramDma && !capture_rt && !selection_crops), "desktop comparisons use --capture-desktop=DesktopVramDma as the single treatment");
   require(!capture_rt || test_environment_value("MMLTK_WAYLAND_SCREEN_DMA_RATE").value_or("").empty(), "select the camera scheduling or transport comparison independently from the desktop rate");
  }
  if (selection_crops) {
   require(suite == "workspace-wayland" && headless && !comparison_runtime.empty() && !debugger && test_args.empty() && test_executable.empty() && !capture_rt,
    "--compare-rfdetr-selection requires workspace-wayland --headless-compositor --compare-runtime ID alone");
   for (const auto* reserved : {"MMLTK_RFDETR_SELECTION_METHOD", "MMLTK_WAYLAND_SELECTION_CROPS", "MMLTK_WAYLAND_PERFORMANCE_RESULT"})
    require(!test_environment_value(reserved).has_value(), std::string("selector comparison owns --env ") + reserved);
  }
  if (suite == "tsan") jobs = std::min(jobs, 8L);
 }
 void parse() {
  const std::map<std::string, bool*> flags{
   {"--gui", &gui}, {"--build", &build}, {"--build-gui", &build_gui}, {"--generate-protocol", &protocol}, {"--generate-application-bindings", &bindings}, {"--export-shiftlut", &export_shiftlut},
   {"--update-gui-lock", &update_gui}, {"--update-firefox-lock", &update_firefox}, {"--tidy", &tidy}, {"--build-tools", &build_tools}, {"--tidy-tools", &tidy_tools}, {"--third_party", &third_party}
  };
  for (const auto& argument : original) {
   if (argument == "--qualify-capture") {
    qualify_capture = true;
    continue;
   }
   if (starts(argument, "--capture-desktop=")) {
    const auto name = std::string_view(argument).substr(std::string_view("--capture-desktop=").size());
    require(!capture_desktop, "--capture-desktop requires only one route");
    capture_desktop = reflection::try_enum_from_name<DesktopTransport>(name);
    require(capture_desktop.has_value(), "unsupported --capture-desktop route: " + std::string(name));
    continue;
   }
   if (argument == "--capture-usb") die("--capture-usb requires a route in the form --capture-usb=ROUTE");
   if (starts(argument, "--capture-usb=")) {
    const auto name = std::string_view(argument).substr(std::string_view("--capture-usb=").size());
    capture_usb = reflection::try_enum_from_name<CaptureTransport>(name);
    require(capture_usb && *capture_usb != CaptureTransport::V4l2 && *capture_usb != CaptureTransport::Auto, "unsupported --capture-usb route: " + std::string(name));
    capture_rt = true;
    continue;
   }
   if (argument == "--capture-rt" || starts(argument, "--capture-rt=")) {
    capture_rt = true;
    if (argument != "--capture-rt") {
     capture_node = argument.substr(13);
     require(matches(capture_node, "[0-9]+"), "--capture-rt=NODE requires a nonnegative NUMA node");
    }
    continue;
   }
   if (argument == "--prepare-gui-container") {
    gui = true;
    prepare_gui = true;
    continue;
   }
   if (const auto it = flags.find(argument); it != flags.end())
    *it->second = true;
   else
    passthrough.push_back(argument);
  }
  require(!third_party || tidy, "--third_party is only valid with --tidy");
  if (!passthrough.empty()) {
   const auto arg = passthrough[0];
   if (arg == "--test" || starts(arg, "--test=")) {
    test = true;
    if (arg == "--test") {
     require(passthrough.size() >= 2, "--test requires a suite name; use './mmltk --test list'");
     suite = passthrough[1];
     test_args = tail(passthrough, 2);
    } else {
     suite = arg.substr(7);
     require(!suite.empty(), "--test requires a suite name; use './mmltk --test list'");
     test_args = tail(passthrough);
    }
   } else if (arg == "--diagnose-gpu-environment") {
    diagnose_gpu = true;
    require(passthrough.size() <= 2, "--diagnose-gpu-environment accepts at most one existing image selection");
    gpu_image = passthrough.size() > 1 && !passthrough[1].empty() ? passthrough[1] : "runtime";
    passthrough.clear();
   } else if (arg == "--diagnose-nvidia-payload") {
    diagnose_nvidia = true;
    require(passthrough.size() >= 3, "--diagnose-nvidia-payload requires donor or development, followed by public header filenames");
    nvidia_args = tail(passthrough);
    passthrough.clear();
   } else if (arg == "--diagnose-io") {
    diagnose_io = true;
    require(passthrough.size() == 2, "--diagnose-io requires exactly one compiled-file path");
    io_path = passthrough[1];
    passthrough.clear();
   } else if (arg == "--raw-cpd" || arg == "--format-declarations" || arg == "--audit-includes") {
    declaration = true;
    declaration_operation = arg == "--raw-cpd" ? "raw" : arg == "--format-declarations" ? "format" : "includes";
    declaration_args = tail(passthrough);
    passthrough.clear();
   } else if (arg == "--cleanup-report" || starts(arg, "--cleanup-report=")) {
    cleanup_report = true;
    if (arg == "--cleanup-report") {
     require(passthrough.size() == 2, "--cleanup-report requires exactly one of cpp, frontend, tools, or all");
     cleanup_profile = passthrough[1];
    } else {
     require(passthrough.size() == 1, "--cleanup-report does not accept additional arguments");
     cleanup_profile = arg.substr(17);
     require(!cleanup_profile.empty(), "--cleanup-report requires cpp, frontend, tools, or all");
    }
    passthrough.clear();
   }
  }
  for (const auto& argument : passthrough) {
   require(argument != "--diagnose-io", "--diagnose-io must be the standalone operation before its compiled-file path");
   require(argument != "--diagnose-nvidia-payload", "--diagnose-nvidia-payload must be the standalone operation before its source and public header filenames");
   require(argument != "--cleanup-report" && !starts(argument, "--cleanup-report="), "--cleanup-report must be the standalone operation before its profile");
   require(argument != "--raw-cpd" && argument != "--format-declarations" && argument != "--audit-includes", "--raw-cpd, --format-declarations and --audit-includes must be standalone operations");
   for (const auto* standalone :
    {"--logs", "--gui-inspect", "--runtime-id", "--diagnose-gpu-environment", "--diagnose-gpu-program", "--diagnose-native-symbols", "--diagnose-rfdetr-upstream", "--diagnose-processes",
     "--diagnose-benchmark-image", "--diagnose-native-link", "--diagnose-usb"})
    if (argument == standalone)
     die(argument + (argument == "--diagnose-rfdetr-upstream" ? " must be first and standalone; use './mmltk " : " must be the standalone operation; use './mmltk ") + argument + " --help'");
  }
  if (test) parse_tests(test_args);
  const int count = build + build_gui + protocol + bindings + export_shiftlut + update_gui + update_firefox + tidy + tidy_tools + build_tools + test + cleanup_report + declaration + diagnose_io +
                    diagnose_nvidia + diagnose_gpu;
  require(
   count <= 1 && !(gui && (build || build_tools || tidy || tidy_tools || test || cleanup_report || declaration || diagnose_io || diagnose_nvidia || diagnose_gpu || export_shiftlut || update_firefox)),
   "--build, --build-tools, --tidy-tools, --build-gui, --generate-protocol, --generate-application-bindings, --export-shiftlut, --update-gui-lock, --update-firefox-lock, --test, --tidy, "
   "--cleanup-report, --diagnose-io, --diagnose-nvidia-payload, and --diagnose-gpu-environment are standalone");
 }

public:
 Wrapper(int argc, char** argv, std::optional<ContainerUser> bootstrap_user = {}) {
  original.assign(argv + 1, argv + argc);
  repo = support::repository_root(argv[0]).string();
  self = support::executable_path().string();
  host_workdir = env("PWD", fs::current_path().string());
  tools_image = env("MMLTK_TOOLS_IMAGE", "mmltk-tools:latest");
  image_name = env("MMLTK_IMAGE", "mmltk");
  validation_image = matches(image_name, "sha256:[[:xdigit:]]{64}") ? "mmltk-wayland-validation:" + image_name.substr(7) : image_name + "-wayland-validation";
  build_image = env("MMLTK_BUILD_IMAGE", "mmltk-build:latest");
  toolchain_image = env("MMLTK_TOOLCHAIN_BASE_IMAGE", "mmltk-toolchain-base:latest");
  gcc_image = env("MMLTK_GCC_IMAGE", "mmltk-gcc16:latest");
  payload_image = env("MMLTK_NVIDIA_PAYLOAD_IMAGE", "mmltk-nvidia-payload:latest");
  runtime_base = env("MMLTK_RUNTIME_BASE_IMAGE", "mmltk-runtime-base:latest");
  ubuntu_image = env("MMLTK_UBUNTU_IMAGE", "mmltk-ubuntu:latest");
  ort_image = env("MMLTK_ONNXRUNTIME_IMAGE", "mmltk-onnxruntime:latest");
  dependencies_image = env("MMLTK_DEPENDENCIES_IMAGE", "mmltk-dependencies:latest");
  analysis_image = env("MMLTK_ANALYSIS_IMAGE", image_name + "-analysis");
  auto requested_cache = env("MMLTK_CACHE_ROOT", repo + "/.cache");
  if (!starts(requested_cache, "/")) requested_cache = repo + "/" + requested_cache;
  cache = normalized(requested_cache);
  repository_cache = repo + "/.cache";
  buildkit = cache + "/buildkit";
  compiler = cpu.cache_paths(cache);
  require(compiler.compilation == cache || normalized(compiler.compilation) == compiler.compilation, "CPU build cache must not be redirected by a symbolic link");
  fingerprints = cache + "/image-fingerprints";
  locks = cache + "/locks";
  auto requested_stage = env("MMLTK_RELEASE_STAGE_ROOT", repo + "/build/release");
  if (!starts(requested_stage, "/")) requested_stage = repo + "/" + requested_stage;
  release_stage = normalized(requested_stage);
  quiet_gui = std::find(original.begin(), original.end(), "--gui") != original.end();
  const auto log_level = env("MMLTK_LOG_LEVEL");
  if (!env("MMLTK_GUI_TRACE_FILE").empty() || env("MMLTK_ANNOTATION_DIAGNOSTICS") == "1" || env("MMLTK_RUN_WORKSPACE_WAYLAND_INTEGRATION") == "1" ||
      (lower(log_level) != "off" && !(log_level + env("MMLTK_LOG_FILE") + env("MMLTK_LOG_DIR")).empty()))
   quiet_gui = false;
  require(access("/sys/devices/system/cpu/online", R_OK) == 0, "Linux online CPU list is unavailable");
  cpu_list = mmltk::tools::text::trim_newlines(read_text("/sys/devices/system/cpu/online"));
  require(matches(cpu_list, "[0-9]+(-[0-9]+)?(,[0-9]+(-[0-9]+)?)*"), "invalid Linux online CPU list: " + cpu_list);
  const auto job_count = get({"getconf", "_NPROCESSORS_ONLN"});
  require(matches(job_count, "[1-9][0-9]*"), "invalid online CPU count: " + job_count);
  jobs = std::stol(job_count);
  require(within(cache, repository_cache), "MMLTK_CACHE_ROOT must stay under " + repository_cache);
  require(within(release_stage, repo + "/build", false), "MMLTK_RELEASE_STAGE_ROOT must stay under " + repo + "/build");
  container_cache = workspace_path(cache);
  trace_file = env("MMLTK_BUILD_TRACE_FILE");
  ccache_stats = env("MMLTK_CCACHE_STATS_FILE");
  sccache_stats = env("MMLTK_FIREFOX_SCCACHE_STATS_FILE");
  const auto selected = bootstrap_user ? std::move(*bootstrap_user) : resolve_container_user([&](const Args& args) { return get(args); });
  uid = selected.uid;
  gid = selected.gid;
  if (getuid() == 0) {
   if (selected.target.empty())
    log("warning: running as root, no real user found (set MMLTK_USER to override)");
   else
    quiet_log("running as root, resolved container user to " + selected.target + " (" + user() + ")");
  }
  const auto hash = sha(repo).substr(0, 12);
  base_name = env("MMLTK_CONTAINER_NAME", "mmltk-" + hash);
  container_name = base_name + "-" + std::to_string(getpid());
  release_container = base_name + "-build-release";
  package_container = base_name + "-build-package";
  gui_container = base_name + "-build-gui";
  test_build_container = base_name + "-test-build";
  test_run_container = base_name + "-test-run";
  tidy_container = base_name + "-tidy";
  cleanup_container = base_name + "-cleanup-report";
  builder = env("MMLTK_BUILDX_BUILDER", base_name + "-buildx");
  wrapper_start = start_ticks(wrapper_pid);
 }
 int execute() {
  const auto initial = first(original);
  const auto arguments = tail(original);
  if (initial == "--runtime-id") {
   if (arguments == Args{"--help"} || arguments == Args{"-h"}) {
    std::cout << "Usage: ./mmltk --runtime-id\nPrint the immutable local image ID for MMLTK_IMAGE (default mmltk).\n";
    return 0;
   }
   require(arguments.empty(), "--runtime-id is standalone");
   const auto id = existing_diagnostic_image(image_name, "docker daemon is unavailable");
   require(matches(id, "sha256:[[:xdigit:]]{64}"), "runtime image has no immutable identity");
   std::cout << id << '\n';
   return 0;
  }
  if (initial == "kernel") {
   mode = "kernel";
   return kernel_maintenance(arguments);
  }
  if (initial == "--gpu-dma") {
   mode = "gpu-dma";
   return gpu_dma(arguments);
  }
  if (initial == "--logs") {
   mode = "logs";
   return log_tool(false, arguments);
  }
  if (initial == "--gui-inspect") {
   mode = "gui-inspect";
   return gui_inspect(arguments);
  }
  if (initial == "--diagnose-usb") {
   mode = "diagnose-usb";
   return usb_diagnostic(arguments);
  }
  if (initial == "--diagnose-gpu-program") {
   mode = "diagnose-gpu-program";
   return gpu_program(arguments);
  }
  if (initial == "--diagnose-native-symbols") {
   mode = "diagnose-native-symbols";
   return native_diagnostic(false, arguments);
  }
  if (initial == "--diagnose-processes") {
   mode = "diagnose-processes";
   return process_diagnostic(arguments);
  }
  if (initial == "--diagnose-benchmark-image") {
   mode = "diagnose-benchmark-image";
   return benchmark_image(arguments);
  }
  if (initial == "--diagnose-native-link") {
   mode = "diagnose-native-link";
   return native_diagnostic(true, arguments);
  }
  if (initial == "--diagnose-rfdetr-upstream") {
   mode = "diagnose-rfdetr-upstream";
   return oracle(arguments);
  }
  if (initial == "--exec") {
   if (arguments.empty() || first(arguments) == "--help" || first(arguments) == "-h") {
    std::cout << "Usage: ./mmltk --exec [--no-gpu] PROGRAM [ARGS...]\nRun a program from the runtime container, with normal mounts, user, runtime admission, and cleanup.\n"
                 "--no-gpu omits NVIDIA injection for diagnostics during driver maintenance.\n"
                 "PROGRAM is a container executable or PATH name; host path arguments use normal wrapper translation.\n";
    return arguments.empty() ? 2 : 0;
   }
   runtime_no_gpu = first(arguments) == "--no-gpu";
   const auto execution = runtime_no_gpu ? tail(arguments) : arguments;
   runtime_program = first(execution);
   require(!runtime_program.empty(), "--exec requires a container program");
   passthrough = tail(execution);
  } else
   parse();
  if (export_shiftlut) {
   require(passthrough.size() == 3, "--export-shiftlut requires --source PATH and --export-only or --verify-only");
   require(passthrough[0] == "--source", "ShiftLUT requires --source PATH");
   shiftlut_source = existing(passthrough[1]);
   require(fs::is_directory(shiftlut_source + "/LUT_test/LUTs/ShiftLUT_sr_s7_int"), "missing ShiftLUT s7 tables");
   shiftlut_operation = passthrough[2];
   require(shiftlut_operation == "--export-only" || shiftlut_operation == "--verify-only", "ShiftLUT requires --export-only or --verify-only");
   mode = "export-shiftlut";
   acquire_mutation();
   ensure_docker();
   cache_layout();
   ensure_build_image();
   quiet_log("ShiftLUT " + shiftlut_operation);
   must_toolchain(release_container + "-shiftlut-export", commands::shiftlut);
   release_mutation();
   return 0;
  }
  if (diagnose_gpu) {
   mode = "diagnose-gpu-environment";
   return gpu_environment(gpu_image);
  }
  if (diagnose_nvidia) {
   mode = "diagnose-nvidia-payload";
   return nvidia_diagnostic(nvidia_args);
  }
  if (diagnose_io) {
   mode = "diagnose-io";
   return io_diagnostic(io_path);
  }
  if (test) {
   mode = "test";
   if (suite != "list" && suite != "help" && suite != "-h" && suite != "--help") {
    prepare_logging(env("MMLTK_TEST_LOG_FILE"));
    log("test suite: " + suite);
   }
   return run_tests(suite, test_args);
  }
  if (declaration) {
   mode = "declaration-" + declaration_operation;
   return declaration_tool(declaration_operation, declaration_args);
  }
  if (cleanup_report) {
   if (cleanup_profile == "--help" || cleanup_profile == "-h") return support::dispatch::invoke({Command::generate_cleanup_json, {"--help"}});
   mode = "cleanup-report";
   cleanup_reports(cleanup_profile);
   return 0;
  }
  rewrite_args();
  if (build_tools) {
   if (passthrough == Args{"--help"} || passthrough == Args{"-h"}) {
    std::cout << "Usage: ./mmltk --build-tools\nBuild the standalone GCC 16.2/C++26 tools graph and publish ./mmltk (optimized standalone executable).\nUse --tidy-tools [--file PATH...] [--start-at "
                 "PATH] for native tools "
                 "analysis.\n";
    return 0;
   }
   require(passthrough.empty(), "--build-tools does not accept application arguments");
   mode = "build-tools";
   prepare_logging(env("MMLTK_BUILD_LOG_FILE"));
   acquire_mutation();
   prepare_tools(true);
   release_mutation();
   return 0;
  }
  if (tidy || tidy_tools) {
   mode = "tidy";
   run_tidy();
   return 0;
  }
  if (build) {
   require(passthrough.empty(), "--build does not accept application arguments");
   mode = "build";
   prepare_logging(env("MMLTK_BUILD_LOG_FILE"));
   run_build();
   return 0;
  }
  if (protocol || bindings) {
   const auto flag = bindings ? "--generate-application-bindings" : "--generate-protocol";
   require(passthrough.empty(), std::string(flag) + " does not accept application arguments");
   mode = bindings ? "generate-application-bindings" : "generate-protocol";
   generation(bindings);
   return 0;
  }
  if (update_gui || update_firefox) {
   const std::string owner = update_firefox ? "firefox" : "gui";
   require(passthrough.empty(), "--update-" + owner + "-lock does not accept application arguments");
   mode = "update-" + owner + "-lock";
   lock_update(update_firefox);
   return 0;
  }
  if (build_gui) {
   require(gui || passthrough.empty(), "--build-gui without --gui does not accept application arguments");
   mode = "build-gui";
   gui_build();
   if (!gui) return 0;
  }
  require(!capture_desktop || gui, "desktop capture requires --gui or --test workspace-wayland");
  require(!capture_rt || gui, "capture RT launch requires --gui or --test workspace-wayland");
  mode = gui ? "gui" : "raw";
  std::string studio_site;
  if (const char* selected = gui && !prepare_gui ? std::getenv("MMLTK_STUDIO_SITE") : nullptr) {
   fs::path site{selected};
   if (!site.has_filename()) site = site.parent_path();
   std::error_code error;
   require(site.is_absolute() && fs::canonical(site, error) == site && fs::is_directory(site, error), "MMLTK_STUDIO_SITE requires an existing absolute directory without symlinks or traversal");
   studio_site = "/host" + site.string();
  }
  acquire_runtime();
  if (gui && uid && !capture_rt && !capture_desktop && !qualify_capture && !prepare_gui) {
   try {
    ordinary_capture = capture_rt = support::dma::usb_supervision_available() && support::capture_rt::capture_card().has_value();
   } catch (const std::exception&) {
    // Native Auto exposes the concrete readiness refusal before admission.
   }
  }
  prepare_invocation(studio_site);
  if (prepare_gui) {
   release_runtime();
   return 0;
  }
  const auto invoke = [&] {
   auto args = execution_args;
   append(args, container_command);
   interrupted();
   return docker(args).status;
  };
  auto status = invoke();
  if (ordinary_capture) {
   bool unstarted = false;
   settle_local_capture(&unstarted);
   if (unstarted && status == mmltk::common::system::capture_admission_unavailable_exit) {
    interrupted();
    ordinary_capture = capture_rt = false;
    prepare_invocation(studio_site);
    status = invoke();
   }
  }
  release_runtime();
  return status;
 }
 int cancel(int signal_number) {
  cancelling = 1;
  if (signal_number == SIGTERM)
   log("wrapper pid=" + std::to_string(getpid()) + " received SIGTERM from sender_pid=" + std::to_string(pending_signal_sender) + " signal_code=" + std::to_string(pending_signal_code) +
       "; cancelling " + mode + " with status 143");
  try {
   settle_local_capture();
   if (!headless_cidfile.empty()) {
    const auto id = trim(read_optional(headless_cidfile));
    if (!id.empty()) run(timeout({"docker", "stop", "--time", "22", id}, 25), {.quiet = true});
   }
   if (gui && cleanup_armed && !capture_rt && !runtime_instance.id.empty())
    run(timeout({"docker", "exec", "-u", "0", runtime_instance.id, "/bin/sh", "-lc", std::string(commands::shutdown), "mmltk-gui-shutdown", signal_number == SIGINT ? "INT" : "TERM", "100"}, 15),
     {.quiet = true});
   if (active_docker > 0) {
    kill(active_docker, signal_number);
    if (!wait_pid(active_docker, 2000)) kill(active_docker, SIGTERM);
    if (!wait_pid(active_docker, 2000)) {
     kill(active_docker, SIGKILL);
     wait_pid(active_docker, 1000);
    }
   }
   const auto remaining = processes;
   for (const auto& child : remaining) stop_process(child.pid, child.start, getpid());
   for (const auto& child : remaining) { reap(child.pid); }
   processes.clear();
   active_docker = 0;
   terminate_builds();
  } catch (const std::exception& error) { log("shutdown failed: " + std::string(error.what())); }
  return 128 + signal_number;
 }
 int finish(int status) {
  if (done) return status;
  done = true;
  cancelling = 1;
  auto cleanup_failure = [&] {
   if (!status) status = 1;
  };
  try {
   settle_local_capture();
   terminate_builds();
   if (cleanup_armed) {
    cleanup_armed = false;
    const bool discover = runtime_instance.id.empty();
    if (discover) runtime_instance = selected_container(container_name, true);
    if (!runtime_instance.id.empty()) {
     const auto& id = runtime_instance.id;
     settle_capture(runtime_instance.capture_run);
     if (run(timeout({"docker", "rm", "-f", id}, discover ? 10 : 15), {.quiet = true}).status) run(timeout({"docker", "rm", "-f", id}, 5), {.quiet = true});
     const auto result = run(timeout({"docker", "container", "ls", "-a", "--filter", "id=" + id, "--format", "{{.ID}}"}, 5), {.capture = true, .stderr_quiet = true});
     if (result.status || !trim(result.out).empty()) {
      log("container cleanup did not complete within its bounded deadline");
      cleanup_failure();
     }
    }
   }
  } catch (const std::exception& error) {
   log("container cleanup failed: " + std::string(error.what()));
   cleanup_failure();
  } catch (const Exit&) { cleanup_failure(); }
  if (!headless_cidfile.empty()) {
   std::error_code ignored;
   fs::remove(headless_cidfile, ignored);
  }
  if (!log_pids.empty()) {
   std::cout.flush();
   std::cerr.flush();
   dup2(saved_stdout.value, STDOUT_FILENO);
   dup2(saved_stderr.value, STDERR_FILENO);
   saved_stdout.reset();
   saved_stderr.reset();
   for (const auto pid : log_pids) {
    int result = 0;
    pid_t waited;
    do { waited = waitpid(pid, &result, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0 || exit_status(result)) {
     log(mode + " log capture failed: " + operation_log);
     cleanup_failure();
    }
   }
   const auto terminal = mode + " exited with status " + std::to_string(status);
   log(terminal);
   try {
    Fd fd(open(operation_log.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC));
    write_fd(fd.value, "mmltk: " + terminal + "\n");
   } catch (...) {
    log("could not record terminal status in " + operation_log);
    cleanup_failure();
   }
  }
  for (const auto& path : {test_registration, runtime_registration})
   if (!path.empty()) {
    std::error_code error;
    fs::remove(path, error);
    if (error) {
     log("cannot remove owner registration '" + path + "': " + error.message());
     cleanup_failure();
    }
   }
  tools_stage_lock.reset();
  release_runtime();
  release_mutation();
  return status;
 }
};
}  // namespace
int main(int argc, char** argv) {
 try {
  auto bootstrap_user = consume_bootstrap_handoff();
  if (argc > 1 && std::string_view(argv[1]) == "--tool") return mmltk::tools::dispatch::entry(argc - 2, argv + 2);
  install_signals();
  Wrapper wrapper(argc, argv, std::move(bootstrap_user));
  int status = 0;
  try {
   status = wrapper.execute();
   interrupted();
  } catch (const Exit& error) { status = error.status; } catch (const Signal& signal) {
   status = wrapper.cancel(signal.number);
  } catch (const std::exception& error) {
   log(error.what());
   status = 1;
  }
  if (pending_signal && !cancelling) status = wrapper.cancel(pending_signal);
  return wrapper.finish(status);
 } catch (const Exit& error) { return error.status; } catch (const Signal& signal) {
  return 128 + signal.number;
 } catch (const std::exception& error) {
  log(error.what());
  return 1;
 }
}
