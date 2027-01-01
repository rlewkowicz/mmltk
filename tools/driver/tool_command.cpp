/// Define native tool identities and encode invocations for process or direct dispatch.
export module mmltk.tools.tool_command;
import std;
import mmltk.tools.cpp_support;

/// Translate typed commands into stable external names and argument lists.
export namespace mmltk::tools::command {
/// Associate a command with its logical program name for help and diagnostics.
struct ProgramName {
  /// Borrow the program name from compiler-provided static storage.
  const char* value;

  /// Persist a supplied program spelling for compile-time reflection.
  consteval explicit ProgramName(std::string_view name) : value(std::define_static_string(name)) {}
};
/// Select a native tool independently of its external command spelling.
enum class Command {
  /// Analyze include ownership against compilation contexts.
  audit_includes[[= ProgramName{"audit_includes.mjs"}]],
  /// Supervise an isolated capture run and its resources.
  capture_isolation[[= ProgramName{"capture_isolation"}]],
  /// Exercise capture isolation and teardown fixtures.
  test_capture_isolation[[= ProgramName{"test_capture_isolation"}]],
  /// Compare registered test coverage against tracked source files.
  audit_test_inventory[[= ProgramName{"audit_test_inventory.py"}]],
  /// Summarize retained build timings and compiler traces.
  build_time_trace[[= ProgramName{"build_time_trace.sh"}]],
  /// Require zero exact and near-duplicate Rust code groups from cargo-dupes.
  check_cargo_dupes[[= ProgramName{"check_cargo_dupes.sh"}]],
  /// Verify compiler and build graph requirements before analysis.
  check_toolchain_invariants[[= ProgramName{"check_toolchain_invariants.py"}]],
  /// Collect compiler traces from a configured build.
  collect_time_traces[[= ProgramName{"collect_time_traces.sh"}]],
  /// Configure a named product build graph from wrapper inputs.
  configure_cmake_graph[[= ProgramName{"configure_cmake_graph.sh"}]],
  /// Inspect benchmark image and annotation geometry.
  diagnose_benchmark_image[[= ProgramName{"diagnose_benchmark_image.py"}]],
  /// Report storage and GPU capabilities for a compiled dataset.
  diagnose_dataset_io[[= ProgramName{"diagnose_dataset_io.py"}]],
  /// Prepare dataset inputs for DMA workflows.
  prepare_dma_dataset[[= ProgramName{"prepare_dma_dataset"}]],
  /// Inspect DMA package requests and device prerequisites.
  diagnose_gpu_dma[[= ProgramName{"diagnose_gpu_dma"}]],
  /// Describe the selected image’s graphics and compute environment.
  diagnose_gpu_environment[[= ProgramName{"diagnose_gpu_environment.py"}]],
  /// Inspect USB video topology and negotiated links.
  diagnose_usb[[= ProgramName{"diagnose_usb"}]],
  /// Replay a generated native link with isolated outputs.
  diagnose_native_link[[= ProgramName{"diagnose_native_link.py"}]],
  /// Apply one requested action to a selected native process.
  diagnose_native_process[[= ProgramName{"diagnose_native_process.py"}]],
  /// Inspect symbols or resolve addresses in native artifacts.
  diagnose_native_symbols[[= ProgramName{"diagnose_native_symbols.py"}]],
  /// Compare development header availability with the pinned payload.
  diagnose_nvidia_payload[[= ProgramName{"diagnose_nvidia_payload.py"}]],
  /// Check, preview or apply supported annotation rewrites.
  format_declarations[[= ProgramName{"format_declarations.mjs"}]],
  /// Generate selected duplication findings and source evidence.
  generate_cleanup_json[[= ProgramName{"generate_cleanup_json.mjs"}]],
  /// Run a workload in an isolated Wayland compositor.
  headless_compositor[[= ProgramName{"headless_compositor"}]],
  /// Query structured logs and correlate related events.
  log_query[[= ProgramName{"log_query.py"}]],
  /// Inspect the live graphical application through its diagnostic interface.
  gui_inspect[[= ProgramName{"gui_inspect"}]],
  /// Launch the compiler while respecting module dependencies.
  module_safe_compiler_launcher[[= ProgramName{"module_safe_compiler_launcher.sh"}]],
  /// Schedule native test workers and publish ordered completion evidence.
  native_test_batch[[= ProgramName{"native_test_batch"}]],
  /// Run the configured sequence of action plan sessions.
  run_codex_actionplan[[= ProgramName{"run_codex_actionplan.sh"}]],
  /// Coordinate formatting and static analysis for a selected graph.
  run_static_analysis[[= ProgramName{"run_static_analysis.sh"}]],
  /// Record timing evidence around a child command.
  run_traced_command[[= ProgramName{"run_traced_command.sh"}]],
  /// Run the configured source comment maintenance tool.
  run_uncomment[[= ProgramName{"run_uncomment.sh"}]],
  /// Inspect or validate packaged runtime artifacts.
  runtime_package[[= ProgramName{"runtime_package"}]],
  /// Exercise include attribution and replacement fixtures.
  test_audit_includes[[= ProgramName{"audit_includes.test"}]],
  /// Check declaration formatter decisions in isolated fixtures.
  test_format_declarations[[= ProgramName{"format_declarations.test"}]],
  /// Verify duplication report generation with controlled detector inputs.
  test_generate_cleanup_json[[= ProgramName{"generate_cleanup_json.test"}]],
  /// Check structural review grouping and candidate evidence.
  test_review_candidates[[= ProgramName{"review_candidates.test"}]],
  /// Exercise compositor lifecycle and failure handling in isolation.
  test_headless_compositor[[= ProgramName{"test_headless_compositor"}]],
  /// Check structured log parsing and query behavior.
  test_log_query[[= ProgramName{"test_log_query"}]],
};

/// Pair a typed tool choice with its two external spellings.
struct Descriptor {
  /// Identify the implementation selected for dispatch.
  Command command;
  /// Expose the hyphenated name accepted after the tool selector.
  std::string_view name;
  /// Supply the default logical program name passed to the entrypoint.
  std::string_view program;
};
}  // namespace mmltk::tools::command

namespace mmltk::tools::command {
/// Derive command descriptors from enum identifiers and program annotations.
consteval auto descriptors() {
  static constexpr auto values = std::define_static_array(std::meta::enumerators_of(^^Command));
  std::array<Descriptor, values.size()> result{};
  std::size_t index = 0;
  template for (constexpr auto value : values) {
    constexpr auto annotations = std::define_static_array(std::meta::annotations_of(value));
    static_assert(annotations.size() == 1);
    constexpr auto program = std::meta::extract<ProgramName>(annotations[0]);
    auto spelling = std::string(std::meta::identifier_of(value));
    std::replace(spelling.begin(), spelling.end(), '_', '-');
    result[index++] = {[:value:], std::define_static_string(spelling), program.value};
  }
  return result;
}
}  // namespace mmltk::tools::command

export namespace mmltk::tools::command {
/// Retain the complete declaration-ordered command table in static storage.
inline constexpr auto commands = descriptors();

/// Return the command-line spelling indexed by the selected command.
constexpr std::string_view name(Command selected) {
  return commands.at(static_cast<std::size_t>(selected)).name;
}

/// Identify test commands that require the separate fixture executable.
constexpr bool fixture(Command selected) {
  return name(selected).starts_with("test-");
}

/// Return the default program spelling for diagnostics and usage.
constexpr std::string_view program(Command selected) {
  return commands.at(static_cast<std::size_t>(selected)).program;
}

/// Resolve an exact registered command or return no selection.
inline std::optional<Command> parse(std::string_view spelling) {
  for (const auto& item : commands)
    if (item.name == spelling)
      return item.command;
  return std::nullopt;
}

/// Dispatch a compile-time command tag and reject unknown enum values.
template <class Visitor>
int visit(Command selected, Visitor&& visitor) {
  template for (constexpr auto descriptor : commands) {
    if (selected == descriptor.command)
      return visitor(std::integral_constant<Command, descriptor.command>{});
  }
  throw ToolError("invalid native tool command", 2);
}

/// Append native tool selection, optional program override and delimited arguments.
inline void append_invocation(std::vector<std::string>& result, Command selected,
                              const std::vector<std::string>& arguments = {},
                              std::string_view argv0 = {}) {
  result.emplace_back("--tool");
  result.emplace_back(name(selected));
  if (!argv0.empty()) {
    result.emplace_back("--argv0");
    result.emplace_back(argv0);
  }
  result.emplace_back("--");
  result.insert(result.end(), arguments.begin(), arguments.end());
}

/// Construct an invocation using the current executable unless explicitly overridden.
inline std::vector<std::string> self_invocation(Command selected,
                                                const std::vector<std::string>& arguments = {},
                                                std::string_view argv0 = {},
                                                std::string_view executable = {}) {
  std::vector<std::string> result;
  result.reserve((argv0.empty() ? 4U : 6U) + arguments.size());
  result.emplace_back(executable.empty() ? executable_path().string() : std::string(executable));
  append_invocation(result, selected, arguments, argv0);
  return result;
}

/// Quote each argument independently for shell execution of a native tool.
inline std::string shell_invocation(Command selected,
                                    const std::vector<std::string>& arguments = {},
                                    std::string_view argv0 = {}, std::string_view executable = {}) {
  std::string result;
  for (const auto& argument : self_invocation(selected, arguments, argv0, executable)) {
    if (!result.empty())
      result += ' ';
    result += shell_quote(argument);
  }
  return result;
}

/// Own the selected command and its logical argument vector.
struct Invocation {
  /// Retain the resolved implementation identity for dispatch.
  Command selected;
  /// Store argument words excluding the program name.
  std::vector<std::string> arguments;
  /// Override the default program name only when nonempty.
  std::optional<std::string> logical_name = {};

  // Compiler launchers deliberately replace argv[0] before exec, so each call
  // owns mutable argv storage. The caller selects the concrete entrypoint and
  // retains its process role, including exec and signal setup.
  // Use self_invocation for resource-owning commands; a direct call runs in
  // the caller's existing process.
  /// Invoke an entrypoint in this process with fresh mutable arguments. Use a separate process when
  /// the command assumes ownership of process resources.
  int call(int (*entrypoint)(int, char**)) const {
    std::vector<std::string> storage;
    storage.reserve(arguments.size() + 1);
    storage.emplace_back(logical_name && !logical_name->empty() ? std::string_view(*logical_name)
                                                                : program(selected));
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    auto pointers = tools::detail::argument_pointers(storage);
    return entrypoint(static_cast<int>(storage.size()), pointers.data());
  }
};

/// Validate the native command protocol and translate dispatch failures to exit codes. The first
/// argument selects the command following the wrapper option.
template <class Dispatcher>
int run_entry(int argc, char** argv, Dispatcher&& dispatch) {
  return mmltk::tools::tool_exit(
      [&]() -> int {
        if (argc == 0)
          throw ToolError("--tool requires a native command", 2);
        const auto selected = parse(argv[0]);
        if (!selected)
          throw ToolError("unknown native tool command: " + std::string(argv[0]), 2);
        int first = 1;
        std::optional<std::string> logical_name;
        if (first < argc && std::string_view(argv[first]) == "--argv0") {
          if (++first == argc)
            throw ToolError("--argv0 requires a logical program name", 2);
          logical_name = argv[first++];
        }
        if (first < argc && std::string_view(argv[first]) == "--")
          ++first;
        return dispatch(
            Invocation{*selected, {argv + first, argv + argc}, std::move(logical_name)});
      },
      "mmltk tool");
}
}  // namespace mmltk::tools::command
