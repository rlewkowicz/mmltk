module;
#include <nlohmann/json.hpp>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
/// Provide shared Linux process execution, file operations and reporting for native tools.
export module mmltk.tools.cpp_support;
import std;
import mmltk.tools.cpp_text;
export {
  namespace mmltk::tools {
  /// Use standard paths to resolve checkout roots and temporary resources.
  namespace fs = std::filesystem;
  /// Preserve insertion order in structured tool reports.
  using json = nlohmann::ordered_json;

  /// Associate a diagnostic message with an explicit command exit code.
  class ToolError : public std::runtime_error {
  public:
    /// Retain the message and default unspecified failures to status one.
    explicit ToolError(std::string message, int status = 1)
        : std::runtime_error(std::move(message)), status(status) {}

    /// Return this code when translating the error at a command boundary.
    int status;
  };

  /// Report standard exceptions and preserve any explicit tool error status.
  template <class Work, class Report>
    requires std::invocable<Report, const char*>
  int tool_exit(Work work, Report report) {
    try {
      return work();
    } catch (const ToolError& error) {
      report(error.what());
      return error.status;
    } catch (const std::exception& error) {
      report(error.what());
      return 1;
    }
  }

  /// Prefix error messages on stderr with the supplied component name.
  template <class Work>
  int tool_exit(Work work, std::string_view component) {
    return tool_exit(work, [component](const char* message) {
      std::cerr << component << ": " << message << '\n';
    });
  }

  /// Distinguish an unset environment variable from a present empty value.
  inline std::optional<std::string> optional_env(std::string_view name) {
    const std::string key(name);
    if (const char* value = std::getenv(key.c_str()))
      return std::string(value);
    return std::nullopt;
  }

  /// Return a copied environment value or the fallback when absent.
  inline std::string env(std::string_view name, std::string_view fallback = {}) {
    const auto value = optional_env(name);
    return value ? *value : std::string(fallback);
  }

  /// Map environment names to owned string values for child execution.
  using Environment = std::map<std::string, std::string>;

  /// Copy the current process environment into a name-indexed snapshot.
  inline Environment current_environment() {
    Environment result;
    for (char** item = ::environ; item && *item; ++item) {
      const std::string_view value(*item);
      const auto equal = value.find('=');
      if (equal != std::string_view::npos)
        result.emplace(value.substr(0, equal), value.substr(equal + 1));
    }
    return result;
  }

  /// Own the strings and pointer array used to launch a child.
  template <class Error = ToolError>
  class CommandEnvironment {
  public:
    /// Optionally inherit existing variables, apply removals and validate explicit overrides.
    explicit CommandEnvironment(const Environment& overrides,
                                const std::vector<std::string>& unset = {}, bool inherit = true) {
      if (inherit)
        for (char** entry = ::environ; entry && *entry; ++entry) {
          const std::string_view item(*entry);
          const std::string name(item.substr(0, item.find('=')));
          if (!overrides.contains(name) &&
              std::find(unset.begin(), unset.end(), name) == unset.end())
            values_.emplace_back(item);
        }
      for (const auto& [name, value] : overrides) {
        if (name.empty() || name.find('=') != std::string::npos ||
            name.find('\0') != std::string::npos || value.find('\0') != std::string::npos)
          throw Error("invalid command environment entry");
        values_.push_back(name + '=' + value);
      }
      pointers_.reserve(values_.size() + 1);
      for (auto& value : values_)
        pointers_.push_back(value.data());
      pointers_.push_back(nullptr);
    }

    /// Prevent copying pointers that refer to another environment’s storage.
    CommandEnvironment(const CommandEnvironment&) = delete;
    /// Keep the backing strings fixed for the lifetime of exported pointers.
    CommandEnvironment& operator=(const CommandEnvironment&) = delete;

    /// Borrow the null-terminated environment array until this owner expires.
    char* const* data() const { return pointers_.data(); }

  private:
    /// Retain complete name and value assignments for the child.
    std::vector<std::string> values_;
    /// Point into owned assignments with a trailing null sentinel.
    std::vector<char*> pointers_;
  };

  /// Restore one process environment variable when the owner leaves scope.
  class ScopedEnvironment {
  public:
    /// Remember the current value or absence without changing it.
    explicit ScopedEnvironment(std::string name)
        : name_(std::move(name)), previous_(optional_env(name_)) {}

    /// Install a replacement after saving the original, throwing on failure.
    ScopedEnvironment(std::string name, const std::string& value)
        : ScopedEnvironment(std::move(name)) {
      if (::setenv(name_.c_str(), value.c_str(), 1) != 0)
        throw std::system_error(errno, std::generic_category(), "setenv " + name_);
    }

    /// Keep responsibility for restoring a variable with one scope.
    ScopedEnvironment(const ScopedEnvironment&) = delete;
    /// Prevent an active restoration record from being overwritten.
    ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;

    /// Attempt to reinstate the previous value or unset the variable.
    ~ScopedEnvironment() {
      if (previous_)
        ::setenv(name_.c_str(), previous_->c_str(), 1);
      else
        ::unsetenv(name_.c_str());
    }

  private:
    /// Retain the selected variable’s name independently of the caller.
    std::string name_;
    /// Preserve absence separately from an explicitly empty previous value.
    std::optional<std::string> previous_;
  };

  /// Test a lexical path prefix by components, accepting the root itself.
  inline bool path_within(const fs::path& path, const fs::path& root) {
    auto part = path.begin();
    for (const auto& component : root) {
      if (part == path.end() || *part != component)
        return false;
      ++part;
    }
    return true;
  }

  /// Report false for missing paths or filesystem status errors.
  inline bool regular_file(const fs::path& path) {
    std::error_code error;
    return fs::is_regular_file(path, error);
  }

  /// Test exact membership in an iterable range.
  template <class Range, class Value>
  bool includes(const Range& range, const Value& value) {
    return std::find(range.begin(), range.end(), value) != range.end();
  }

  /// Preserve discovery order by appending only previously unseen values.
  template <class T>
  void append_unique(std::vector<T>& values, std::type_identity_t<T> value) {
    if (!includes(values, value))
      values.push_back(std::move(value));
  }

  /// Report bytes transferred even when a later read fails.
  struct ReadResult {
    /// Count bytes successfully stored in the destination span.
    std::size_t size;
    /// Retain errno on failure or zero on completion or EOF.
    int error;
  };

  /// Fill a bounded buffer through interruptions and report partial reads without throwing.
  inline ReadResult read_into(int fd, std::span<char> buffer) noexcept {
    std::size_t used = 0;
    while (used < buffer.size()) {
      const auto count = ::read(fd, buffer.data() + used, buffer.size() - used);
      if (count < 0 && errno == EINTR)
        continue;
      if (count < 0)
        return {used, errno};
      if (count == 0)
        break;
      used += static_cast<std::size_t>(count);
    }
    return {used, 0};
  }

  /// Retry partial writes and return zero or the first system error.
  inline int try_write_all(int fd, std::string_view bytes) noexcept {
    while (!bytes.empty()) {
      const auto count = ::write(fd, bytes.data(), bytes.size());
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        return count < 0 ? errno : EIO;
      bytes.remove_prefix(static_cast<std::size_t>(count));
    }
    return 0;
  }

  /// Write every byte or throw with the caller’s diagnostic context.
  inline void write_all(int fd, std::string_view bytes, const std::string& context) {
    if (const int error = try_write_all(fd, bytes))
      throw std::system_error(error, std::generic_category(), context);
  }

  /// Copy text without leading or trailing ASCII whitespace.
  inline std::string trim(std::string_view value) {
    constexpr std::string_view whitespace = " \t\r\n\f\v";
    const auto first = value.find_first_not_of(whitespace);
    if (first == std::string_view::npos)
      return {};
    return std::string(value.substr(first, value.find_last_not_of(whitespace) - first + 1));
  }

  /// Split by a literal delimiter, retaining empty fields by default.
  inline std::vector<std::string> split(std::string_view value, char separator,
                                        bool keep_empty = true) {
    std::vector<std::string> result;
    std::size_t start = 0;
    while (true) {
      const auto end = value.find(separator, start);
      const auto part = value.substr(start, end == std::string_view::npos ? end : end - start);
      if (keep_empty || !part.empty())
        result.emplace_back(part);
      if (end == std::string_view::npos)
        break;
      start = end + 1;
    }
    return result;
  }

  /// Split LF or CRLF text without adding a terminal empty line.
  inline std::vector<std::string> lines(std::string_view value) {
    if (value.empty())
      return {};
    auto result = split(value, '\n');
    if (value.back() == '\n')
      result.pop_back();
    for (auto& line : result)
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
    return result;
  }

  /// Try executable search paths in order while preserving permission denial evidence.
  template <class Attempt>
  int search_executable(std::string_view path, std::string_view command, Attempt&& attempt) {
    int error = ENOENT;
    bool denied = false;
    for (const auto& directory : split(path, ':')) {
      error = attempt(fs::path(directory) / command);
      if (!error)
        break;
      if (error == EACCES)
        denied = true;
      else if (error != ENOENT && error != ENOTDIR)
        break;
    }
    return (error == ENOENT || error == ENOTDIR) && denied ? EACCES : error;
  }

  /// Normalize separators and dot components without resolving parent segments or links.
  inline fs::path lexical_path(std::string_view value, std::string_view empty = ".",
                               bool double_root = true) {
    std::string result;
    if (double_root && value.starts_with("//") && !value.starts_with("///"))
      result = "//";
    else if (value.starts_with('/'))
      result = "/";
    for (const auto& part : split(value, '/', false)) {
      if (part == ".")
        continue;
      if (!result.empty() && result.back() != '/')
        result += '/';
      result += part;
    }
    return result.empty() ? fs::path(empty) : fs::path(result);
  }

  /// Read all file bytes unchanged and throw on open or read failure.
  inline std::string read_text(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
      throw ToolError("cannot read " + path.string());
    std::string result{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    if (stream.bad())
      throw ToolError("read failed: " + path.string());
    return result;
  }

  /// Truncate the destination and report open, write or close failures.
  inline void write_text(const fs::path& path, std::string_view text) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
      throw ToolError("cannot write " + path.string());
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    stream.close();
    if (!stream)
      throw ToolError("write failed: " + path.string());
  }

  /// Read and parse one JSON document from a required file.
  inline json read_json(const fs::path& path) {
    return json::parse(read_text(path));
  }

  /// Convert JSON values using JavaScript string interpolation conventions.
  inline std::string js_string(const json& value) {
    if (value.is_string())
      return value.get<std::string>();
    if (value.is_object())
      return "[object Object]";
    if (value.is_array()) {
      std::string result;
      bool first = true;
      for (const auto& element : value) {
        if (!first)
          result += ',';
        first = false;
        if (!element.is_null())
          result += js_string(element);
      }
      return result;
    }
    return value.dump();
  }

  // JavaScript's non-Unicode lexical rules can retain an isolated UTF-16
  // surrogate as a token. Such internal strings use WTF-8; JSON.stringify emits
  // the corresponding \u escape. Normal UTF-8 takes nlohmann's ordinary path.
  /// Serialize JSON with optional indentation and escape isolated UTF-16 surrogates.
  inline std::string json_dump(const json& value, int indent = -1) {
    try {
      return value.dump(indent);
    } catch (const json::type_error& error) {
      if (error.id != 316)
        throw;
    }
    const auto quote = [](std::string_view text) {
      std::string result = "\"";
      std::size_t start = 0;
      const auto append_valid = [&](std::string_view part) {
        const auto escaped = json(std::string(part)).dump();
        result.append(escaped, 1, escaped.size() - 2);
      };
      constexpr char hex[] = "0123456789abcdef";
      for (std::size_t index = 0; index + 2 < text.size(); ++index) {
        const auto first = static_cast<unsigned char>(text[index]);
        const auto second = static_cast<unsigned char>(text[index + 1]);
        const auto third = static_cast<unsigned char>(text[index + 2]);
        if (first != 0xed || second < 0xa0 || second > 0xbf || third < 0x80 || third > 0xbf)
          continue;
        append_valid(text.substr(start, index - start));
        const unsigned code = ((first & 0x0fU) << 12) | ((second & 0x3fU) << 6) | (third & 0x3fU);
        result += "\\u";
        for (int shift = 12; shift >= 0; shift -= 4)
          result += hex[(code >> shift) & 0x0fU];
        index += 2;
        start = index + 1;
      }
      append_valid(text.substr(start));
      result += '"';
      return result;
    };
    const auto render = [&](const auto& self, const json& node, std::size_t depth) -> std::string {
      if (node.is_string())
        return quote(node.get_ref<const std::string&>());
      if (!node.is_array() && !node.is_object())
        return node.dump();
      const bool object = node.is_object();
      std::string result(1, object ? '{' : '[');
      if (!node.empty()) {
        bool first = true;
        for (auto iterator = node.begin(); iterator != node.end(); ++iterator) {
          if (!first)
            result += ',';
          first = false;
          if (indent >= 0) {
            result += '\n';
            result.append((depth + 1) * static_cast<std::size_t>(indent), ' ');
          }
          if (object) {
            result += quote(iterator.key());
            result += indent >= 0 ? ": " : ":";
          }
          result += self(self, iterator.value(), depth + 1);
        }
        if (indent >= 0) {
          result += '\n';
          result.append(depth * static_cast<std::size_t>(indent), ' ');
        }
      }
      result += object ? '}' : ']';
      return result;
    };
    return render(render, value, 0);
  }

  /// Write a formatted JSON document with a final newline.
  inline void write_json(const fs::path& path, const json& value, int indent = 2) {
    write_text(path, json_dump(value, indent) + "\n");
  }

  /// Preserve a single argument through POSIX shell interpretation.
  inline std::string shell_quote(std::string_view value) {
    std::string result("'");
    for (const char ch : value) {
      if (ch == '\'')
        result += "'\\''";
      else
        result += ch;
    }
    result += '\'';
    return result;
  }

  /// Split quoted compilation commands without executing expansions or treating hashes as comments.
  inline std::vector<std::string> shell_words(std::string_view command) {
    std::vector<std::string> arguments;
    std::string word;
    char quote = '\0';
    bool started = false;
    for (std::size_t index = 0; index < command.size(); ++index) {
      const char ch = command[index];
      if (quote == '\'') {
        if (ch == '\'')
          quote = '\0';
        else
          word += ch;
      } else if (ch == '\\') {
        if (++index == command.size())
          throw ToolError("No escaped character in compile command");
        const char escaped = command[index];
        if (quote == '"' && escaped != '"' && escaped != '\\')
          word += '\\';
        word += escaped;
        started = true;
      } else if (quote == '"') {
        if (ch == '"')
          quote = '\0';
        else
          word += ch;
      } else if (ch == '\'' || ch == '"') {
        quote = ch;
        started = true;
      } else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
        if (started)
          arguments.push_back(std::exchange(word, {}));
        started = false;
      } else {
        word += ch;
        started = true;
      }
    }
    if (quote)
      throw ToolError("No closing quotation in compile command");
    if (started)
      arguments.push_back(std::move(word));
    return arguments;
  }

  /// Read the current executable path from Linux procfs without truncation.
  inline fs::path executable_path() {
    std::vector<char> buffer(256);
    while (true) {
      const auto count = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
      if (count < 0)
        throw std::system_error(errno, std::generic_category(), "readlink /proc/self/exe");
      if (static_cast<std::size_t>(count) < buffer.size())
        return std::string(buffer.data(), static_cast<std::size_t>(count));
      buffer.resize(buffer.size() * 2);
    }
  }

  /// Search candidate ancestors for a checkout containing the wrapper and tools.
  inline fs::path repository_root(std::string_view argv0, std::string_view source_file = {}) {
    std::vector<fs::path> candidates;
    if (!source_file.empty())
      candidates.emplace_back(fs::absolute(fs::path(source_file)).parent_path());
    if (!argv0.empty())
      candidates.emplace_back(fs::absolute(fs::path(argv0)).parent_path());
    candidates.push_back(executable_path().parent_path());
    candidates.push_back(fs::current_path());
    for (auto candidate : candidates) {
      candidate = fs::weakly_canonical(candidate);
      while (!candidate.empty()) {
        if (fs::exists(candidate / "mmltk") && fs::is_directory(candidate / "tools"))
          return candidate;
        const auto parent = candidate.parent_path();
        if (parent == candidate)
          break;
        candidate = parent;
      }
    }
    throw ToolError("cannot locate repository containing mmltk and tools");
  }

  /// Own one Linux file descriptor with explicit transfer and release.
  class FileDescriptor {
  public:
    /// Adopt a descriptor or start empty with minus one.
    explicit FileDescriptor(int fd = -1) noexcept : fd_(fd) {}

    /// Take ownership of a valid descriptor or throw the current OS error.
    static FileDescriptor checked(int fd) {
      if (fd < 0)
        throw std::runtime_error(std::strerror(errno));
      return FileDescriptor(fd);
    }

    /// Close any still-owned descriptor when leaving scope.
    ~FileDescriptor() { reset(); }

    /// Prohibit copies that would duplicate responsibility for closing a descriptor.
    FileDescriptor(const FileDescriptor&) = delete;
    /// Prevent sharing an owned descriptor through copy assignment.
    FileDescriptor& operator=(const FileDescriptor&) = delete;

    /// Transfer descriptor ownership and leave the previous owner empty.
    FileDescriptor(FileDescriptor&& other) noexcept : fd_(other.release()) {}

    /// Close the previous descriptor before accepting transferred ownership.
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
      if (this != &other)
        reset(other.release());
      return *this;
    }

    /// Borrow the descriptor number without changing its lifetime.
    int get() const noexcept { return fd_; }

    /// Return the descriptor and relinquish responsibility for closing it.
    int release() noexcept { return std::exchange(fd_, -1); }

    /// Close any current descriptor and optionally adopt a replacement.
    void reset(int fd = -1) noexcept {
      if (fd_ >= 0)
        ::close(fd_);
      fd_ = fd;
    }

  private:
    /// Store the owned descriptor or minus one for an empty owner.
    int fd_;
  };

  /// Borrow the next whitespace-delimited word and advance the input view.
  inline std::string_view take_word(std::string_view& remaining) noexcept {
    constexpr std::string_view whitespace = " \t\r\n\v\f";
    const auto first = remaining.find_first_not_of(whitespace);
    if (first == remaining.npos)
      return {};
    remaining.remove_prefix(first);
    const auto word = remaining.substr(0, remaining.find_first_of(whitespace));
    remaining.remove_prefix(word.size());
    return word;
  }

  /// Borrow process state fields following a possibly parenthesized task name.
  struct ProcStat {
    /// Reference the process state token in the original stat record.
    std::string_view state;
    /// Retain the unparsed remainder for selective field extraction.
    std::string_view fields;

    /// Find the final task-name delimiter and optionally require a following space.
    static std::optional<ProcStat> parse(std::string_view record,
                                         bool require_space = false) noexcept {
      const auto end = record.rfind(')');
      if (end == record.npos)
        return {};
      record.remove_prefix(end + 1);
      if (require_space && !record.starts_with(' '))
        return {};
      const auto state = take_word(record);
      return ProcStat{state, record};
    }
  };

  /// Pair a numeric PID with its start ticks to distinguish reused identifiers.
  struct ProcessIdentity {
    /// Identify the observed Linux process.
    pid_t pid;
    /// Retain decimal process start ticks relative to system boot.
    std::string start;

    /// Combine PID and start time for process-specific resource names.
    std::string tag() const { return std::to_string(pid) + "-" + start; }

    /// Prefix capture leases with the owning process identity.
    std::string capture_prefix() const { return "capture-" + tag() + "-"; }

    /// Serialize one newline-terminated owner record with an optional lease.
    std::string registration(std::string_view lease = {}) const {
      auto text = std::to_string(pid) + " " + start;
      if (!lease.empty())
        text.append(" ").append(lease);
      return text + '\n';
    }

    /// Reject invalid positive PIDs and nondecimal start timestamps.
    static std::optional<ProcessIdentity> parse(std::string_view pid, std::string_view start) {
      if (pid.empty() || pid.front() == '0' || start.empty() ||
          start.find_first_not_of("0123456789") != start.npos)
        return {};
      pid_t number{};
      const auto result = std::from_chars(pid.data(), pid.data() + pid.size(), number);
      if (result.ptr != pid.data() + pid.size() || number <= 0 || result.ec != std::errc{})
        return {};
      return ProcessIdentity{number, std::string(start)};
    }
  };

  /// Describe a registered process and any attributable capture lease.
  struct OwnerRecord {
    /// Keep verified PID and start fields together during cleanup.
    ProcessIdentity owner;
    /// Retain a matching capture token or empty when none is attributable.
    std::string lease;

    /// Accept a valid owner and retain only an unambiguous matching lease.
    static std::optional<OwnerRecord> parse(std::string_view text) {
      const auto pid = take_word(text);
      auto identity = ProcessIdentity::parse(pid, take_word(text));
      if (!identity)
        return {};
      const auto token = take_word(text);
      OwnerRecord result{std::move(*identity), {}};
      if (!token.empty() && take_word(text).empty() &&
          token.starts_with(result.owner.capture_prefix()))
        result.lease = token;
      return result;
    }
  };

  /// Configure child execution, I/O collection, deadlines and cancellation.
  struct RunOptions {
    /// Select the working directory or inherit the caller’s when empty.
    fs::path cwd;
    /// Override named variables in the launched process.
    std::map<std::string, std::string> env;
    /// Omit specified inherited variables before applying explicit overrides.
    std::vector<std::string> unset_env;
    /// Supply stdin bytes through temporary storage, including deliberately empty input.
    std::optional<std::string> input;
    /// Retain standard output bytes in the returned process result.
    bool capture_stdout = false;
    /// Collect separate diagnostic bytes when stderr is independently routed.
    bool capture_stderr = false;
    /// Route stderr to the same destination as stdout.
    bool merge_stderr = false;
    /// Place the child in a separate process group for coordinated termination.
    bool new_process_group = false;
    /// Specify the optional command deadline in milliseconds.
    std::optional<std::chrono::milliseconds> timeout;
    /// Consume transient stdout chunks during execution.
    std::function<void(std::string_view)> stdout_sink;
    /// Consume transient diagnostic chunks when stderr remains separate.
    std::function<void(std::string_view)> stderr_sink;
    /// Borrow a level-triggered cancellation descriptor. Keep it readable until all command owners
    /// settle. The runner never drains it.
    int cancel_fd = -1;
    /// Choose the cancellation signal on demand, defaulting to SIGTERM.
    std::function<int()> cancel_signal;
  };

  /// Map negative signal results to the shell convention of 128 plus signal.
  inline int shell_status(int returncode) noexcept {
    return returncode < 0 ? 128 - returncode : returncode;
  }

  /// Retain both process and shell interpretations of a wait result.
  struct WaitStatus {
    /// Represent exit codes, negative signals or an absent terminal event.
    std::optional<int> returncode;
    /// Identify the terminating signal or zero for ordinary exit.
    int signal;
    /// Provide a shell-compatible status including the selected unknown-event fallback.
    int shell_code;
  };
  /// Select handling for wait records without a terminal result.
  enum class UnknownWait {
    /// Report an unrecognized wait status as ordinary failure.
    failure,
    /// Recover a shell result from the signal bits of an unknown status.
    signal_bits
  };

  /// Decode kernel wait status into optional return code and termination information.
  inline WaitStatus wait_status(int status, UnknownWait unknown = UnknownWait::failure) noexcept {
    if (WIFEXITED(status))
      return {WEXITSTATUS(status), 0, WEXITSTATUS(status)};
    if (WIFSIGNALED(status)) {
      const int signal = WTERMSIG(status);
      return {-signal, signal, shell_status(-signal)};
    }
    return {std::nullopt, 0, unknown == UnknownWait::signal_bits ? 128 + WTERMSIG(status) : 1};
  }

  /// Return captured data and completion evidence even when a command fails.
  struct ProcessResult {
    /// Report the shell exit code, including launch and signal failures.
    int exit_code = 0;
    /// Hold captured stdout bytes, including any merged diagnostics.
    std::string out;
    /// Hold independently captured standard error bytes.
    std::string err;
    /// Indicate whether the command exceeded its configured deadline.
    bool timed_out = false;
    /// Record signal termination or a cancellation observed before launch.
    int signal = 0;
    /// Preserve the launch error number independently of shell status.
    int exec_errno = 0;
    /// Distinguish a requested cancellation from a deadline expiry.
    bool cancelled = false;
  };

  /// Prepare validated process inputs and own temporary spawn resources.
  namespace detail {
  /// Move command descriptors above standard streams to prevent redirection collisions.
  inline FileDescriptor command_descriptor(int fd) {
    FileDescriptor owned(fd);
    if (fd >= 0 && fd <= STDERR_FILENO) {
      const int replacement = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
      if (replacement < 0)
        throw std::system_error(errno, std::generic_category(), "fcntl command descriptor");
      owned.reset(replacement);
    }
    return owned;
  }

  /// Create owned close-on-exec pipe ends outside the standard descriptor range.
  inline std::pair<FileDescriptor, FileDescriptor> pipe() {
    int descriptors[2];
    if (::pipe2(descriptors, O_CLOEXEC) != 0)
      throw std::system_error(errno, std::generic_category(), "pipe2");
    FileDescriptor read_end(descriptors[0]), write_end(descriptors[1]);
    auto safe_read = command_descriptor(read_end.release());
    auto safe_write = command_descriptor(write_end.release());
    return {std::move(safe_read), std::move(safe_write)};
  }

  /// Enable nonblocking I/O while retaining the descriptor’s other flags.
  inline void nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
      throw std::system_error(errno, std::generic_category(), "fcntl");
  }

  /// Translate a nonzero spawn API result into a labeled system error.
  inline void spawn_check(int error, const char* operation) {
    if (error)
      throw std::system_error(error, std::generic_category(), operation);
  }

  /// Borrow argument storage in a terminated vector and reject empty commands or embedded NULs.
  template <class Error = ToolError>
  inline std::vector<char*> argument_pointers(const std::vector<std::string>& args) {
    if (args.empty() || args.front().empty())
      throw Error("empty command");
    std::vector<char*> result;
    result.reserve(args.size() + 1);
    for (const auto& arg : args) {
      if (arg.find('\0') != std::string::npos)
        throw Error("NUL byte in command argument");
      result.push_back(const_cast<char*>(arg.c_str()));
    }
    result.push_back(nullptr);
    return result;
  }

  /// Manage the ordered descriptor operations applied during process creation.
  class SpawnActions {
  public:
    /// Expose initialized file actions to the native spawn API.
    posix_spawn_file_actions_t value;

    /// Initialize the action list or report a spawn setup failure.
    SpawnActions() { spawn_check(::posix_spawn_file_actions_init(&value), "spawn actions init"); }

    /// Destroy the file action list when configuration is complete.
    ~SpawnActions() { ::posix_spawn_file_actions_destroy(&value); }

    /// Disallow copying resource-backed spawn file actions.
    SpawnActions(const SpawnActions&) = delete;
    /// Prevent assignment from replacing an initialized action list.
    SpawnActions& operator=(const SpawnActions&) = delete;
  };

  /// Manage the child’s native process creation attributes.
  class SpawnAttributes {
  public:
    /// Expose process attributes to the spawn call and its configuration functions.
    posix_spawnattr_t value;

    /// Initialize spawn attributes before setting process group or signal options.
    SpawnAttributes() { spawn_check(::posix_spawnattr_init(&value), "spawn attributes init"); }

    /// Release native attribute storage after process creation.
    ~SpawnAttributes() { ::posix_spawnattr_destroy(&value); }

    /// Keep ownership of native spawn attributes unique.
    SpawnAttributes(const SpawnAttributes&) = delete;
    /// Disallow assignment over live spawn attribute storage.
    SpawnAttributes& operator=(const SpawnAttributes&) = delete;
  };
  }  // namespace detail

  /// Launch a command, drain requested streams and reap it under optional cancellation and
  /// deadlines.
  ProcessResult run(const std::vector<std::string>& args, const RunOptions& options = {}) {
    auto pointers = detail::argument_pointers(args);
    const auto cancellation_signal = [&] {
      const int signal = options.cancel_signal ? options.cancel_signal() : SIGTERM;
      if (signal <= 0 || signal >= NSIG)
        throw ToolError("invalid command cancellation signal");
      return signal;
    };
    if (options.cancel_fd >= 0) {
      pollfd event{options.cancel_fd, POLLIN, 0};
      int ready;
      do {
        ready = ::poll(&event, 1, 0);
      } while (ready < 0 && errno == EINTR);
      if (ready < 0)
        throw std::system_error(errno, std::generic_category(), "poll cancellation");
      if (ready) {
        ProcessResult result;
        result.cancelled = true;
        result.signal = cancellation_signal();
        result.exit_code = 128 + result.signal;
        return result;
      }
    }
    auto output = options.capture_stdout || options.stdout_sink
                      ? detail::pipe()
                      : std::pair<FileDescriptor, FileDescriptor>{};
    auto errors = (options.capture_stderr || options.stderr_sink) && !options.merge_stderr
                      ? detail::pipe()
                      : std::pair<FileDescriptor, FileDescriptor>{};
    // An anonymous file avoids stdin pipe deadlock and SIGPIPE if a command
    // exits without consuming input; output remains streamed through poll.
    FileDescriptor input;
    if (options.input) {
      std::string pattern = (fs::temp_directory_path() / "mmltk-input-XXXXXX").string();
      input.reset(::mkstemp(pattern.data()));
      if (input.get() < 0)
        throw std::system_error(errno, std::generic_category(), "mkstemp stdin");
      ::unlink(pattern.c_str());
      input = detail::command_descriptor(input.release());
      if (::fcntl(input.get(), F_SETFD, FD_CLOEXEC) < 0)
        throw std::system_error(errno, std::generic_category(), "fcntl stdin");
      write_all(input.get(), *options.input, "write stdin");
      if (::lseek(input.get(), 0, SEEK_SET) < 0)
        throw std::system_error(errno, std::generic_category(), "rewind stdin");
    }
    const bool group =
        options.new_process_group || options.timeout.has_value() || options.cancel_fd >= 0;
    detail::SpawnActions actions;
    detail::SpawnAttributes attributes;
    const auto duplicate = [&](int source, int destination) {
      if (source >= 0)
        detail::spawn_check(::posix_spawn_file_actions_adddup2(&actions.value, source, destination),
                            "spawn dup2");
    };
    duplicate(input.get(), STDIN_FILENO);
    duplicate(output.second.get(), STDOUT_FILENO);
    duplicate(options.merge_stderr ? STDOUT_FILENO : errors.second.get(), STDERR_FILENO);
    for (const int fd : {input.get(), output.first.get(), output.second.get(), errors.first.get(),
                         errors.second.get()})
      if (fd >= 0)
        detail::spawn_check(::posix_spawn_file_actions_addclose(&actions.value, fd), "spawn close");
    if (!options.cwd.empty())
      detail::spawn_check(
          ::posix_spawn_file_actions_addchdir_np(&actions.value, options.cwd.c_str()),
          "spawn chdir");
    if (group) {
      detail::spawn_check(::posix_spawnattr_setpgroup(&attributes.value, 0), "spawn process group");
      detail::spawn_check(::posix_spawnattr_setflags(&attributes.value, POSIX_SPAWN_SETPGROUP),
                          "spawn flags");
    }
    // Construct child environment before spawning; never mutate the parent's
    // environment or allocate in a forked copy of a multithreaded process.
    CommandEnvironment environment(options.env, options.unset_env);
    pid_t pid = -1;
    int spawn_error = 0;
    const bool path_changed = options.env.contains("PATH") ||
                              std::find(options.unset_env.begin(), options.unset_env.end(),
                                        "PATH") != options.unset_env.end();
    if (path_changed && args.front().find('/') == std::string::npos) {
      std::string search_path;
      if (const auto found = options.env.find("PATH"); found != options.env.end())
        search_path = found->second;
      else {
        const auto length = ::confstr(_CS_PATH, nullptr, 0);
        if (length) {
          search_path.resize(length);
          ::confstr(_CS_PATH, search_path.data(), length);
          search_path.pop_back();
        }
      }
      const auto cwd = options.cwd.empty() ? fs::current_path() : fs::absolute(options.cwd);
      spawn_error = search_executable(search_path, args.front(), [&](fs::path candidate) {
        if (candidate.is_relative())
          candidate = cwd / candidate;
        return ::posix_spawn(&pid, candidate.c_str(), &actions.value, &attributes.value,
                             pointers.data(), environment.data());
      });
    } else {
      spawn_error = ::posix_spawnp(&pid, pointers.front(), &actions.value, &attributes.value,
                                   pointers.data(), environment.data());
    }
    if (spawn_error) {
      ProcessResult result;
      result.exec_errno = spawn_error;
      result.exit_code = spawn_error == ENOENT ? 127 : 126;
      const std::string message = args.front() + ": " + std::strerror(spawn_error) + "\n";
      const bool captured = options.merge_stderr ? options.capture_stdout : options.capture_stderr;
      const auto& sink = options.merge_stderr ? options.stdout_sink : options.stderr_sink;
      if (captured)
        (options.merge_stderr ? result.out : result.err) = message;
      if (sink)
        sink(message);
      if (!captured && !sink) {
        const int fd = options.merge_stderr ? STDOUT_FILENO : STDERR_FILENO;
        try_write_all(fd, message);
      }
      return result;
    }
    output.second.reset();
    errors.second.reset();
    input.reset();

    /// Ensure exceptions cannot abandon an unreaped command.
    struct ChildGuard {
      /// Identify the spawned child retained for exceptional cleanup.
      pid_t pid;
      /// Select process-group cleanup when the child owns a separate group.
      bool group;
      /// Prevent duplicate cleanup once the child has been collected.
      bool waited = false;

      /// Terminate outstanding work and wait for the owned child during unwinding.
      ~ChildGuard() {
        if (!waited) {
          ::kill(group ? -pid : pid, SIGKILL);
          while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
          }
        }
      }
    } child{pid, group};

    FileDescriptor child_event;
    if (options.timeout || options.cancel_fd >= 0) {
      child_event.reset(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0)));
      if (child_event.get() < 0)
        throw std::system_error(errno, std::generic_category(), "pidfd_open");
    }
    ProcessResult result;
    const auto cancel = [&] {
      if (!result.cancelled) {
        result.cancelled = true;
        ::kill(group ? -pid : pid, cancellation_signal());
      }
    };
    const auto deadline = options.timeout ? std::chrono::steady_clock::now() + *options.timeout
                                          : std::chrono::steady_clock::time_point::max();
    const auto wait_timeout = [&] {
      return options.timeout && !result.timed_out
                 ? static_cast<int>(
                       std::clamp<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 deadline - std::chrono::steady_clock::now())
                                                 .count(),
                                             0, INT_MAX))
                 : -1;
    };
    for (const int fd : {output.first.get(), errors.first.get()})
      if (fd >= 0)
        detail::nonblocking(fd);
    auto drain = [](FileDescriptor& fd, std::string& target, bool retain,
                    const std::function<void(std::string_view)>& sink) {
      std::array<char, 16384> buffer{};
      while (fd.get() >= 0) {
        const auto count = ::read(fd.get(), buffer.data(), buffer.size());
        if (count > 0) {
          const std::string_view chunk(buffer.data(), static_cast<std::size_t>(count));
          if (retain)
            target.append(chunk);
          if (sink)
            sink(chunk);
          // Return to poll between chunks so a continuous output stream
          // cannot starve the other stream, cancellation, or deadlines.
          return;
        } else if (count == 0)
          fd.reset();
        else if (errno == EINTR)
          continue;
        else if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        else
          throw std::system_error(errno, std::generic_category(), "read command output");
      }
    };
    while (output.first.get() >= 0 || errors.first.get() >= 0) {
      const auto now = std::chrono::steady_clock::now();
      if (!result.timed_out && now >= deadline) {
        result.timed_out = true;
        ::kill(group ? -pid : pid, SIGKILL);
      }
      std::array<pollfd, 3> fds{{{output.first.get(), POLLIN, 0},
                                 {errors.first.get(), POLLIN, 0},
                                 {result.cancelled ? -1 : options.cancel_fd, POLLIN, 0}}};
      const int wait_ms = wait_timeout();
      if (::poll(fds.data(), fds.size(), wait_ms) < 0) {
        if (errno == EINTR)
          continue;
        throw std::system_error(errno, std::generic_category(), "poll command output");
      }
      if (fds[2].revents)
        cancel();
      if (fds[0].revents)
        drain(output.first, result.out, options.capture_stdout, options.stdout_sink);
      if (fds[1].revents)
        drain(errors.first, result.err, options.capture_stderr, options.stderr_sink);
    }
    int status = 0;
    if (child_event.get() >= 0) {
      // Wait on the child's kernel event, including when output is inherited
      // or when a child closes its pipes before it exits.
      while (true) {
        const int wait_ms = wait_timeout();
        std::array<pollfd, 2> events{
          {{child_event.get(), POLLIN, 0}, {result.cancelled ? -1 : options.cancel_fd, POLLIN, 0}}};
        const int ready = ::poll(events.data(), events.size(), wait_ms);
        if (ready < 0 && errno == EINTR)
          continue;
        if (ready < 0)
          throw std::system_error(errno, std::generic_category(), "poll child");
        if (events[1].revents)
          cancel();
        if (events[0].revents)
          break;
        if (!result.timed_out && std::chrono::steady_clock::now() >= deadline) {
          result.timed_out = true;
          ::kill(group ? -pid : pid, SIGKILL);
        }
      }
    }
    while (::waitpid(pid, &status, 0) < 0) {
      if (errno != EINTR)
        throw std::system_error(errno, std::generic_category(), "waitpid");
    }
    child.waited = true;
    const auto child_status = wait_status(status);
    result.exit_code = child_status.shell_code;
    result.signal = child_status.signal;
    return result;
  }

  /// Run a command with both output streams selected for capture.
  inline ProcessResult capture(const std::vector<std::string>& args, RunOptions options = {}) {
    options.capture_stdout = true;
    options.capture_stderr = true;
    return run(args, options);
  }

  /// Replace this process using inherited streams. Invalid options or launch failures throw.
  /// Applied changes to the working directory, group or environment remain on failure.
  [[noreturn]] inline void exec(const std::vector<std::string>& args,
                                const RunOptions& options = {}) {
    if (options.input || options.capture_stdout || options.capture_stderr || options.merge_stderr ||
        options.timeout || options.stdout_sink || options.stderr_sink || options.cancel_fd >= 0)
      throw ToolError("exec requires inherited standard streams and no timeout");
    auto pointers = detail::argument_pointers(args);
    if (options.new_process_group && ::setpgid(0, 0) != 0)
      throw std::system_error(errno, std::generic_category(), "setpgid");
    if (!options.cwd.empty())
      fs::current_path(options.cwd);
    for (const auto& name : options.unset_env)
      if (::unsetenv(name.c_str()) != 0)
        throw std::system_error(errno, std::generic_category(), "unsetenv");
    for (const auto& [name, value] : options.env)
      if (::setenv(name.c_str(), value.c_str(), 1) != 0)
        throw std::system_error(errno, std::generic_category(), "setenv");
    ::execvp(pointers.front(), pointers.data());
    const int saved_errno = errno;
    throw ToolError(args.front() + ": " + std::strerror(saved_errno),
                    saved_errno == ENOENT ? 127 : 126);
  }

  /// Own a uniquely created temporary tree until explicit release.
  class TemporaryDirectory {
  public:
    /// Create a private directory under the temporary root or an absolute prefix.
    explicit TemporaryDirectory(std::string_view prefix = "mmltk-") {
      fs::path pattern_path(std::string(prefix) + "XXXXXX");
      if (!pattern_path.is_absolute())
        pattern_path = fs::temp_directory_path() / pattern_path;
      std::string pattern = pattern_path.string();
      if (!::mkdtemp(pattern.data()))
        throw std::system_error(errno, std::generic_category(), "mkdtemp");
      path_ = pattern;
    }

    /// Attempt recursive removal unless ownership has been released.
    ~TemporaryDirectory() {
      if (!path_.empty()) {
        std::error_code error;
        fs::remove_all(path_, error);
      }
    }

    /// Prevent two owners from deleting the same temporary tree.
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    /// Protect an existing cleanup obligation from copy assignment.
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    /// Borrow the directory path while this owner retains it.
    const fs::path& path() const noexcept { return path_; }

    /// Transfer the path and responsibility for eventual cleanup to the caller.
    fs::path release() noexcept { return std::exchange(path_, {}); }

  private:
    /// Keep the temporary directory name until released or destroyed.
    fs::path path_;
  };
  }  // namespace mmltk::tools
}
