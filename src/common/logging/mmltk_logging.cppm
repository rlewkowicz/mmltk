module;
#include <spdlog/spdlog.h>
#include <concepts>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
/// Configure process logging and defer diagnostic work until a message can be emitted.
export module mmltk.common.logging.mmltk_logging;

/// Gate native diagnostics by severity while keeping fatal failures visible on stderr.
export namespace mmltk::common::logging {
/// Logging options explicitly supplied by a caller. Unset fields retain the base configuration.
struct CliOverrides {
  /// Minimum severity. An explicit off disables logging even with a destination.
  std::optional<spdlog::level::level_enum> level{};
  /// Exact output file, taking precedence over the log directory.
  std::optional<std::filesystem::path> log_file{};
  /// Directory for the application-named log when no file is specified.
  std::optional<std::filesystem::path> log_dir{};
};

/// Parsed logging choices and the original arguments still needed by the application.
struct CliArguments {
  /// Last parsed value of each logging option.
  CliOverrides overrides;
  /// Whole nonlogging arguments after argv[0]. Keep the caller's argument storage alive.
  std::vector<std::string_view> retained;
  /// Original argv index of a trailing logging option with no value.
  std::optional<int> unpaired_index;
};

/// Process logging policy applied when initializing the root logger and its sinks.
struct LoggingConfig {
  /// Required logger identity when enabled. Also supplies the default log filename.
  std::string app_name;
  /// When omitted, a destination enables debug in Dev and info in other configurations.
  std::optional<spdlog::level::level_enum> level{};
  /// Explicit log file. Relative paths resolve from the installation prefix.
  std::optional<std::filesystem::path> log_file{};
  /// Base directory for the sanitized application filename. Defaults to .mmltk-data/logs
  /// under the installation prefix. A file setting takes precedence.
  std::optional<std::filesystem::path> log_dir{};

  /// Check whether the level or destination requests logging before opening any sinks.
  [[nodiscard]] bool enabled() const noexcept {
    return level ? *level != spdlog::level::off : log_file.has_value() || log_dir.has_value();
  }
};

/// Make a disabled configuration with the supplied application identity.
[[nodiscard]] LoggingConfig default_config(std::string app_name);
/// Read nonempty MMLTK_LOG_LEVEL, MMLTK_LOG_FILE and MMLTK_LOG_DIR values.
/// An unknown severity raises an error.
[[nodiscard]] LoggingConfig config_from_env(std::string app_name);
/// Extract logging options in either --name=value or --name value form.
/// Return a borrowed view of other arguments and flag a final option missing its value.
[[nodiscard]] CliArguments scan_cli_arguments(int argc, char* const* argv);
/// Append explicitly set logging options as self-contained arguments for a child process.
void append_logging_arguments(std::vector<std::string>& arguments, const CliOverrides& overrides);
/// Replace only fields present in the overrides, preserving the application's identity.
[[nodiscard]] LoggingConfig merge(LoggingConfig config, const CliOverrides& overrides);
/// Replace the process loggers and install stderr and rotating file sinks when enabled.
/// The file rotates on open and at 10 MiB with five backups. Sink setup errors propagate.
void initialize(const LoggingConfig& config);
/// Read the active severity threshold without acquiring the logger registry lock.
[[nodiscard]] spdlog::level::level_enum level();

/// Check the current threshold before collecting or formatting optional diagnostics.
[[nodiscard]] inline bool enabled(const spdlog::level::level_enum candidate) {
  const auto active = level();
  return active != spdlog::level::off && candidate >= active;
}

/// Report a terminal failure from ordinary code. Signal handlers need a signal-safe path.
/// Write at most 1024 bytes to stderr once and attempt a separate enabled file record.
/// Preserve errno, the thread mask and pending SIGPIPE. All views are borrowed.
/// @param diagnostic_logger Optional file record identity limited to the first 160 bytes.
/// An empty value selects the application identity.
void report_fatal(std::string_view component, std::string_view detail,
                  std::optional<int> status = std::nullopt,
                  std::string_view diagnostic_logger = {}) noexcept;
/// Flush the root and registered loggers when diagnostics are active.
void flush();
/// Change the threshold for all loggers. If the root is absent, initialize from the environment
/// with the requested threshold.
void set_level(spdlog::level::level_enum new_level);
}  // namespace mmltk::common::logging

namespace mmltk::common::logging {
/// Take a shared reference to the current root under the registry lock, or null when absent.
[[nodiscard]] std::shared_ptr<spdlog::logger> root_logger();
/// Find or create a named logger sharing the root's sinks. An empty name selects the root.
/// Return null if no root is installed.
[[nodiscard]] std::shared_ptr<spdlog::logger> logger(std::string_view name);
}  // namespace mmltk::common::logging

export namespace mmltk::common::logging {
/// Invoke the callback synchronously with the root only when the severity is enabled.
/// Do expensive preparation inside the callback. Exceptions propagate to the caller.
template <typename Emit>
  requires std::invocable<Emit, spdlog::logger&>
inline void log_if_enabled(const spdlog::level::level_enum candidate, Emit&& emit) {
  if (!enabled(candidate)) {
    return;
  }
  auto current = root_logger();
  if (current != nullptr) {
    std::invoke(std::forward<Emit>(emit), *current);
  }
}

/// Resolve the named logger only after checking severity and invoke the callback synchronously.
/// A disabled level or missing logger skips the callback. Exceptions propagate.
template <typename Emit>
  requires std::invocable<Emit, spdlog::logger&>
inline void log_if_enabled(const std::string_view name, const spdlog::level::level_enum candidate,
                           Emit&& emit) {
  if (!enabled(candidate)) {
    return;
  }
  auto current = logger(name);
  if (current != nullptr) {
    std::invoke(std::forward<Emit>(emit), *current);
  }
}

/// Attempt a named diagnostic without propagating logger or callback failures to the operation.
template <typename Emit>
  requires std::invocable<Emit, spdlog::logger&>
inline void observe(const std::string_view name, const spdlog::level::level_enum candidate,
                    Emit&& emit) noexcept {
  try {
    log_if_enabled(name, candidate, std::forward<Emit>(emit));
  } catch (...) {
  }
}

/// Defer detailed trace collection until the root accepts trace messages.
template <typename Emit>
inline void trace(Emit&& emit) {
  log_if_enabled(spdlog::level::trace, std::forward<Emit>(emit));
}

/// Run diagnostic preparation only when the root accepts debug messages.
template <typename Emit>
inline void debug(Emit&& emit) {
  log_if_enabled(spdlog::level::debug, std::forward<Emit>(emit));
}

/// Report routine progress through the root when info is enabled.
template <typename Emit>
inline void info(Emit&& emit) {
  log_if_enabled(spdlog::level::info, std::forward<Emit>(emit));
}

/// Report routine progress under a component name when info is enabled.
template <typename Emit>
inline void info(const std::string_view name, Emit&& emit) {
  log_if_enabled(name, spdlog::level::info, std::forward<Emit>(emit));
}

/// Report a recoverable condition through the root when warnings are enabled.
template <typename Emit>
inline void warn(Emit&& emit) {
  log_if_enabled(spdlog::level::warn, std::forward<Emit>(emit));
}

/// Report an error through the root when error logging is enabled.
template <typename Emit>
inline void error(Emit&& emit) {
  log_if_enabled(spdlog::level::err, std::forward<Emit>(emit));
}

/// Report an error under a component name when error logging is enabled.
template <typename Emit>
inline void error(const std::string_view name, Emit&& emit) {
  log_if_enabled(name, spdlog::level::err, std::forward<Emit>(emit));
}

/// Emit a gated critical diagnostic. Use report_fatal for unconditional terminal visibility.
template <typename Emit>
inline void critical(Emit&& emit) {
  log_if_enabled(spdlog::level::critical, std::forward<Emit>(emit));
}
}  // namespace mmltk::common::logging
