#include "test_support/error_expectation_test_utils.hpp"
#include "frameworks/reflection/reflected_declarations.h"
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <inplace_vector>
#include <limits>
#include <meta>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <utility>
#include <catch2/catch_test_macros.hpp>
#include "test_support/gpu/cuda_test_utils.hpp"
#include <catch2/generators/catch_generators.hpp>
#include <cuda_runtime_api.h>
#include "mmltk/frameworks/reflection/materializer.h"
#include "frameworks/reflection/reflected_descriptors.h"
#include "frameworks/reflection/cli_declarations.h"
#include "support/cli_path.h"
#include "test_support/process/subprocess_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include "backend/data/tests/test_fixture.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_object_manifest.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/image/device_context.h"
#include "backend/imaging/explore/tests/explore_dataset_fixture.h"
#include <nlohmann/json.hpp>
#if defined(MMLTK_TEST_TORCH_RGB_RESIZE)
#include "backend/models/rfdetr/training/tests/encoder_training_fixture.h"
#endif
import mmltk.common.logging.mmltk_logging;

namespace {
namespace data = mmltk::backend::data;
namespace reflect = mmltk::frameworks::reflection;
namespace fixtures = mmltk::backend::data::testsupport;
thread_local bool g_count_cli_allocations = false;
thread_local std::size_t g_cli_allocation_count = 0U;
}  // namespace

[[gnu::noinline]] void* operator new(const std::size_t size) {
  if (g_count_cli_allocations)
    ++g_cli_allocation_count;
  if (void* const allocation = std::malloc(size == 0U ? 1U : size); allocation != nullptr)
    return allocation;
  throw std::bad_alloc();
}

[[gnu::noinline]] void* operator new[](const std::size_t size) {
  if (g_count_cli_allocations)
    ++g_cli_allocation_count;
  if (void* const allocation = std::malloc(size == 0U ? 1U : size); allocation != nullptr)
    return allocation;
  throw std::bad_alloc();
}

[[gnu::noinline]] void operator delete(void* const allocation) noexcept {
  std::free(allocation);
}

[[gnu::noinline]] void operator delete[](void* const allocation) noexcept {
  std::free(allocation);
}

[[gnu::noinline]] void operator delete(void* const allocation, std::size_t) noexcept {
  std::free(allocation);
}

[[gnu::noinline]] void operator delete[](void* const allocation, std::size_t) noexcept {
  std::free(allocation);
}

namespace {
using namespace mmltk::testsupport;
namespace fs = std::filesystem;
using Command = std::vector<std::string>;

SubprocessResult run_with_arguments(Command command, const Command& extra) {
  command.append_range(extra);
  return run_subprocess_capture_output(command);
}

SubprocessResult run_successful_command(const Command& command) {
  auto result = run_subprocess_capture_output(command);
  INFO(result.output_text);
  REQUIRE(result.exit_code == 0);
  return result;
}

std::vector<std::string> read_text_lines(const fs::path& path) {
  std::ifstream stream(path);
  REQUIRE((stream.is_open()));
  std::vector<std::string> lines;
  std::string line;
  while (std::getline(stream, line)) {
    lines.push_back(line);
  }
  return lines;
}

fs::path locate_repo_wrapper_path() {
  auto find_repo_wrapper = [](fs::path current, const fs::path& cli_path) -> fs::path {
    for (int depth = 0; depth < 8; ++depth) {
      const fs::path candidate = current / "mmltk";
      std::error_code error;
      if (fs::is_regular_file(candidate, error) && !error && candidate != cli_path &&
          fs::exists(current / "CMakeLists.txt") && fs::exists(current / "README.md")) {
        return candidate;
      }
      if (!current.has_parent_path() || current.parent_path() == current) {
        break;
      }
      current = current.parent_path();
    }
    return {};
  };
  const fs::path cli_path = mmltk_cli_path();
  if (const char* repo_root = std::getenv("MMLTK_REPO_ROOT");
      repo_root != nullptr && repo_root[0] != '\0') {
    const fs::path wrapper = find_repo_wrapper(fs::path(repo_root), cli_path);
    if (!wrapper.empty()) {
      return wrapper;
    }
  }
  {
    const fs::path wrapper = find_repo_wrapper(fs::current_path(), cli_path);
    if (!wrapper.empty()) {
      return wrapper;
    }
  }
  {
    const fs::path wrapper = find_repo_wrapper(cli_path.parent_path(), cli_path);
    if (!wrapper.empty()) {
      return wrapper;
    }
  }
  throw std::runtime_error("failed to locate repo-root mmltk wrapper");
}

fs::path write_fake_docker_script(const fs::path& root) {
  const fs::path bin_dir = root / "bin";
  const fs::path script_path = bin_dir / "docker";
  std::error_code error;
  fs::create_directories(bin_dir, error);
  REQUIRE((!error));
  std::ofstream stream(script_path, std::ios::trunc);
  REQUIRE((stream.is_open()));
  stream << "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            "state_dir=\"${MMLTK_FAKE_DOCKER_STATE:?}\"\n"
            "command=\"${1:-}\"\n"
            "shift || true\n"
            "case \"${command}\" in\n"
            "version)\n"
            "    exit 0\n"
            "    ;;\n"
            "image)\n"
            "    if [[ \"${1:-}\" == \"inspect\" ]]; then\n"
            "        if [[ \" ${*} \" == *\" --format \"* ]]; then\n"
            "            printf 'sha256:fake-image\\n'\n"
            "        fi\n"
            "        exit 0\n"
            "    fi\n"
            "    ;;\n"
            "container)\n"
            "    if [[ \"${1:-}\" == \"inspect\" ]]; then\n"
            "        exit 1\n"
            "    fi\n"
            // Cleanup re-checks for a surviving container by name after removal.
            // This fake never creates one, so an empty listing is the truthful
            // answer; falling through to the unrecognised-command arm instead
            // reads as a cleanup failure and fails the whole invocation.
            "    if [[ \"${1:-}\" == \"ls\" ]]; then\n"
            "        exit 0\n"
            "    fi\n"
            "    ;;\n"
            "run)\n"
            "    printf '%s\\n' \"$@\" > \"${state_dir}/run_args.txt\"\n"
            "    printf 'fake-container-id\\n'\n"
            "    exit 0\n"
            "    ;;\n"
            "exec)\n"
            "    count=0\n"
            "    if [[ -f \"${state_dir}/exec_count.txt\" ]]; then\n"
            "        count=\"$(cat \"${state_dir}/exec_count.txt\")\"\n"
            "    fi\n"
            "    count=$((count + 1))\n"
            "    printf '%s' \"${count}\" > \"${state_dir}/exec_count.txt\"\n"
            "    printf '%s\\n' \"$@\" > \"${state_dir}/exec_${count}_args.txt\"\n"
            "    case \" $* \" in\n"
            "        *\" wasm_ref=\"*) printf "
            "'/opt/mmltk/browser-app/mmltk_browser_app_bg.wasm\\n' ;;\n"
            "    esac\n"
            "    exit 0\n"
            "    ;;\n"
            "start|rm|inspect)\n"
            "    exit 0\n"
            "    ;;\n"
            "esac\n"
            "printf 'unexpected docker command: %s\\n' \"${command}\" >&2\n"
            "exit 1\n";
  stream.close();
  fs::permissions(script_path,
                  fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                  fs::perm_options::replace, error);
  REQUIRE((!error));
  return script_path;
}

std::string prepend_path_env(const fs::path& prefix_dir) {
  std::string value = prefix_dir.string();
  if (const char* current_path = std::getenv("PATH");
      current_path != nullptr && current_path[0] != '\0') {
    value += ":";
    value += current_path;
  }
  return value;
}

void require_lines(const Command& lines, std::initializer_list<std::string_view> expected) {
  for (const auto line : expected) {
    CAPTURE(line);
    REQUIRE(std::ranges::contains(lines, line));
  }
}

void assert_contains_substring(const Command& lines, std::string_view expected) {
  CAPTURE(expected);
  REQUIRE(std::ranges::any_of(lines, [&](const auto& line) { return line.contains(expected); }));
}
enum class ParserMode : std::uint8_t {
  Fast,
  FullTrace,
};

struct ParserNestedState {
  MMLTK_MINIMUM(int, 0) MMLTK_MAXIMUM(int, 10) int count = 0;
  bool operator==(const ParserNestedState&) const = default;
};

struct FlagRequest {
  bool enabled = false;
};
MMLTK_REFLECT_FIELDS(FlagRequest)

struct ParserRequest {
  ParserNestedState nested;
  MMLTK_MINIMUM(std::uint32_t, 1U)
  MMLTK_MAXIMUM(std::uint32_t, 4U) std::uint32_t unsigned_count = 1U;
  MMLTK_MINIMUM(double, 0.0) MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE double ratio = 0.5;
  MMLTK_MAX_BYTES(4U) std::string label;
  bool enabled = true;
  MMLTK_MAX_PATH_BYTES std::optional<fs::path> optional_path;
  MMLTK_MAX_ITEMS(2U) std::vector<int> values;
  ParserMode mode = ParserMode::Fast;
  int positional = 0;
  bool operator==(const ParserRequest&) const = default;
};
MMLTK_REFLECT_FIELDS(ParserNestedState)
MMLTK_REFLECT_FIELDS(ParserRequest)
MMLTK_REFLECT_ENUM(ParserMode)

struct InheritedCliBase {
  MMLTK_MINIMUM(std::int32_t, 1) MMLTK_MAXIMUM(std::int32_t, 9) std::int32_t inherited_limit = 4;
};

struct InheritedCliRequest final : InheritedCliBase {
  MMLTK_MINIMUM(double, 0.0) MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE double derived_ratio = 0.5;
  MMLTK_MAX_BYTES(8U) std::string boundary_owned;
};
MMLTK_REFLECT_FIELDS(InheritedCliBase)
MMLTK_REFLECT_FIELDS(InheritedCliRequest)
using Inherited = reflect::CliScope<InheritedCliRequest>;
using InheritedBase = reflect::CliScope<InheritedCliRequest, InheritedCliBase>;
inline constexpr std::array kInheritedCliOptions{
  MMLTK_CLI_OPTION(InheritedBase, inherited_limit, "Inherited bounded scalar", "Inherited"),
  MMLTK_CLI_OPTION(Inherited, derived_ratio, "Derived bounded scalar", "Inherited"),
};
inline constexpr std::array kInheritedCliExclusions{
  MMLTK_CLI_UNEXPOSED(Inherited, boundary_owned, "the embedding boundary owns this value"),
};
static_assert((reflect::audit_descriptors(kInheritedCliOptions, kInheritedCliExclusions), true));
using Parser = reflect::CliScope<ParserRequest>;
using ParserNested = Parser::within<&ParserRequest::nested>;
static_assert(Parser::name<&ParserRequest::optional_path>() == "--optional-path");
inline constexpr std::array kParserOptions{
  MMLTK_CLI_OPTION(ParserNested, count, "Bounded scalar", "Values", "-c", {}, false,
                   "MMLTK_REFLECTED_CLI_TEST_COUNT"),
  MMLTK_CLI_OPTION(Parser, unsigned_count, "Bounded unsigned scalar", "Values"),
  MMLTK_CLI_OPTION(Parser, ratio, "Bounded finite ratio", "Values"),
  MMLTK_CLI_OPTION(Parser, label, "Bounded text", "Values"),
  MMLTK_CLI_OPTION(Parser, enabled, "Boolean flag", "Values", {}, "--no-enabled"),
  MMLTK_CLI_NAMED(Parser, optional_path, "--path", "Optional path", "Values"),
  MMLTK_CLI_NAMED(Parser, values, "--value", "Repeatable value", "Values"),
  MMLTK_CLI_OPTION(Parser, mode, "Reflected enum", "Values"),
  reflect::positional<ParserRequest, Parser::path<&ParserRequest::positional>>(
      "input", "Positional integer", true),
};
static_assert((reflect::audit_descriptors(kParserOptions), true));
static_assert([] consteval {
  using Descriptor = reflect::OptionDescriptor<ParserRequest>;
  constexpr std::array spellings{&Descriptor::name, &Descriptor::alias, &Descriptor::negated_name};
  const auto diagnostic = [](const auto& options) consteval -> std::string_view {
    try {
      reflect::audit_descriptors(options);
      return {};
    } catch (const char* message) {
      return message;
    }
  };
  for (auto left : spellings) {
    for (auto right : spellings) {
      auto options = kParserOptions;
      options[0].*left = "--collision";
      options[1].*right = "--collision";
      if (diagnostic(options) != "duplicate command spelling")
        return false;
      options[1].terminal_member = options[0].terminal_member;
      if (diagnostic(options) != "multiple CLI descriptors own the same reflected member path")
        return false;
      if (left != right) {
        options[0].*right = "--collision";
        if (diagnostic(options) != "duplicate spelling within command descriptor")
          return false;
      }
    }
  }
  return true;
}());
static_assert(reflect::reflected_policies_are_valid<ParserRequest>());
static_assert(reflect::reflected_defaults_are_valid<ParserNestedState>());
static_assert(reflect::policy_of_member<&ParserRequest::ratio>().finite);
static_assert(reflect::policy_of_member<&ParserRequest::ratio>().minimum == 0.0L);
static_assert(reflect::policy_of_member<&ParserRequest::ratio>().maximum == 1.0L);

[[nodiscard]] auto parse_parser_request(const std::span<const std::string_view> arguments) {
  return reflect::parse<ParserRequest>(arguments, kParserOptions);
}

void require_log_created(const fs::path& log, const Command& command) {
  CAPTURE(command, log);
  run_successful_command(command);
  REQUIRE(fs::exists(log));
}

void require_invalid_log_level(const Command& command) {
  const auto result = run_subprocess_capture_output(command);
  INFO(result.output_text);
  REQUIRE(result.exit_code == 1);
  REQUIRE(result.stderr_text.contains("invalid MMLTK log level: banana"));
}

struct WrapperFixture {
  ScopedTempDir directory;
  const fs::path& root = directory.path();
  const fs::path state = root / "state";
  const fs::path wrapper = root / "mmltk";
  const fs::path logs = root / ".mmltk-data/logs";

  explicit WrapperFixture(const char* prefix) : directory(prefix) {
    std::error_code error;
    fs::create_directories(state, error);
    REQUIRE_FALSE(error);
    write_fake_docker_script(root);
    fs::create_directories(root / "tools");
    fs::create_symlink(locate_repo_wrapper_path().parent_path() / "build/tools/mmltk", wrapper);
  }

  Command invoke(Command command, const Command& environment, const Command& arguments,
                 const char* receipt) const {
    fs::remove(state / receipt);
    command.insert(command.end(),
                   {"PATH=" + prepend_path_env(root / "bin"),
                    "MMLTK_FAKE_DOCKER_STATE=" + state.string(), "MMLTK_DOCKER_CONTAINER=host",
                    "MMLTK_REPO_ROOT=" + root.string(), "MMLTK_IMAGE=fake-mmltk"});
    command.append_range(environment);
    command.push_back(wrapper.string());
    const auto result = run_with_arguments(std::move(command), arguments);
    INFO("wrapper stdout:\n" << result.stdout_text << "\nwrapper stderr:\n" << result.stderr_text);
    REQUIRE(result.exit_code == 0);
    return read_text_lines(state / receipt);
  }

  Command exec(const Command& environment, const Command& arguments) const {
    fs::remove(state / "exec_count.txt");
    fs::remove_all(root / ".mmltk-data");
    return invoke({"env", "-u", "MMLTK_LOG_LEVEL", "-u", "MMLTK_LOG_FILE", "-u", "MMLTK_LOG_DIR",
                   "-u", "MMLTK_CACHE_ROOT", "-u", "MMLTK_RELEASE_STAGE_ROOT"},
                  environment, arguments, "exec_1_args.txt");
  }

  void require_fallback(const Command& arguments, bool expected) const {
    REQUIRE(std::ranges::contains(arguments, "MMLTK_LOG_DIR=/host" + logs.string()) == expected);
    REQUIRE(fs::exists(logs) == expected);
  }
};

TEST_CASE("test_subprocess_capture_keeps_stdout_and_stderr_separate", "[core][cli][subprocess]") {
  const SubprocessResult result = run_subprocess_capture_output({
    "/bin/sh",
    "-c",
    "printf 'stdout-line\\n'; printf 'stderr-line\\n' >&2",
  });
  REQUIRE((result.exit_code == 0));
  REQUIRE((result.stdout_text == "stdout-line\n"));
  REQUIRE((result.stderr_text == "stderr-line\n"));
  REQUIRE((result.output_text.contains("stdout-line\n")));
  REQUIRE((result.output_text.contains("stderr-line\n")));
}
}  // namespace

TEST_CASE("CLI dataset export uses the shared class and annotation selection",
          "[core][cli][dataset_export]") {
  ScopedTempDir root{"cli-dataset-export"};
  const auto compiled = compile_explore_fixture(
      root.path(), "source", 3,
      {.source_width = 8, .source_height = 4, .compiled_width = 16, .compiled_height = 16},
      {.export_objects = true}, true);
  const auto output = root / "person-dataset";
  const std::vector<std::string> command{mmltk_cli_path(),  "export-dataset", "--compiled",
                                         compiled.string(), "--output",       output.string(),
                                         "--class",         "pose",           "--boxes",
                                         "--masks",         "--workers",      "2"};
  const auto result = run_subprocess_capture_output(command);
  INFO(result.stderr_text);
  REQUIRE(result.exit_code == 0);
  CHECK(result.stdout_text.contains("Exported 1 images"));
  const auto classes =
      nlohmann::json::parse(std::ifstream(output / "categories.json")).at("classes");
  REQUIRE(classes.size() == 1);
  CHECK(classes[0].at("name") == "pose");
  const auto records = read_text_lines(output / "train/000001.jsonl");
  REQUIRE(records.size() == 1);
  const auto annotation = nlohmann::json::parse(records[0]);
  CHECK(annotation.contains("bbox_xyxy"));
  CHECK(annotation.contains("mask_rle"));
  CHECK_FALSE(annotation.contains("keypoints"));
  CHECK(fs::exists(output / "train/000001.png"));
  CHECK_FALSE(fs::exists(output / "train/000002.png"));
  CHECK(run_subprocess_capture_output(command).exit_code != 0);
  CHECK(fs::exists(output / "train/000001.png"));
}

namespace {
TEST_CASE("test_reflected_cli_inheritance_preserves_identity_order_exclusions_and_presence",
          "[core][cli][reflected][inheritance]") {
  std::vector<std::string_view> declaration_order;
  reflect::visit_materialized_bases<InheritedCliRequest>([&]<class Base>() {
    reflect::visit_materialized_members<Base>([&]<class Declaration>(const auto& fact) {
      declaration_order.push_back(fact.member_name);
    });
  });
  reflect::visit_materialized_members<InheritedCliRequest>(
      [&]<class Declaration>(const auto& fact) { declaration_order.push_back(fact.member_name); });
  REQUIRE(((declaration_order ==
            std::vector<std::string_view>{"inherited_limit", "derived_ratio", "boundary_owned"})));
  REQUIRE((kInheritedCliOptions[0].name == "--inherited-limit"));
  REQUIRE((kInheritedCliOptions[1].name == "--derived-ratio"));
  constexpr auto inherited_identity =
      reflect::ReflectedMemberIdentity::from_path<InheritedCliRequest,
                                                  &InheritedCliBase::inherited_limit>();
  constexpr auto derived_identity =
      reflect::ReflectedMemberIdentity::from_path<InheritedCliRequest,
                                                  &InheritedCliRequest::derived_ratio>();
  constexpr auto inherited_index =
      reflect::unique_descriptor_index(kInheritedCliOptions, inherited_identity);
  constexpr auto derived_index =
      reflect::unique_descriptor_index(kInheritedCliOptions, derived_identity);
  REQUIRE((kInheritedCliOptions[0].terminal_member == inherited_identity));
  REQUIRE((kInheritedCliOptions[0].terminal_member.name() == "inherited_limit"));
  REQUIRE((kInheritedCliOptions[1].terminal_member == derived_identity));
  REQUIRE((kInheritedCliExclusions[0].identity ==
           reflect::ReflectedMemberIdentity::from_path<InheritedCliRequest,
                                                       &InheritedCliRequest::boundary_owned>()));
  const auto absent = reflect::parse<InheritedCliRequest>({}, kInheritedCliOptions);
  REQUIRE((absent));
  REQUIRE((absent->request.inherited_limit == 4));
  REQUIRE((absent->request.derived_ratio == 0.5));
  REQUIRE((!absent->presence.test(inherited_index)));
  REQUIRE((!absent->presence.test(derived_index)));
  const auto explicit_nondefault = reflect::parse<InheritedCliRequest>(
      std::array<std::string_view, 2U>{"--inherited-limit", "7"}, kInheritedCliOptions);
  REQUIRE((explicit_nondefault));
  REQUIRE((explicit_nondefault->request.inherited_limit == 7));
  REQUIRE((explicit_nondefault->presence.test(inherited_index)));
  REQUIRE((!explicit_nondefault->presence.test(derived_index)));
  const auto explicit_default = reflect::parse<InheritedCliRequest>(
      std::array<std::string_view, 2U>{"--inherited-limit", "4"}, kInheritedCliOptions);
  REQUIRE((explicit_default));
  REQUIRE((explicit_default->request.inherited_limit == 4));
  REQUIRE((explicit_default->presence.test(inherited_index)));
  REQUIRE((!explicit_default->presence.test(derived_index)));
}

TEST_CASE("test_reflected_cli_policy_boundaries_and_diagnostics", "[core][cli][reflected]") {
  struct Case {
    std::array<std::string_view, 3U> arguments;
    bool accepted;
    reflect::ParseErrorCode error;
  };

  constexpr std::array cases{
    Case{{"--count", "0", "1"}, true, reflect::ParseErrorCode::InvalidValue},
    Case{{"--count", "10", "1"}, true, reflect::ParseErrorCode::InvalidValue},
    Case{{"--count", "-1", "1"}, false, reflect::ParseErrorCode::InvalidValue},
    Case{{"--count", "11", "1"}, false, reflect::ParseErrorCode::InvalidValue},
    Case{{"--count", "999999999999999999999", "1"}, false, reflect::ParseErrorCode::InvalidInteger},
  };
  for (const auto& test : cases) {
    const auto parsed = parse_parser_request(test.arguments);
    REQUIRE((parsed.has_value() == test.accepted));
    if (!test.accepted)
      REQUIRE((parsed.error().code == test.error));
  }

  struct PolicyCase {
    std::vector<std::string_view> arguments;
    bool accepted;
  };

  const std::string maximum_path(reflect::kMaximumPathBytes, 'x');
  const std::string oversized_path(reflect::kMaximumPathBytes + 1U, 'x');
  const std::array policy_cases{
    PolicyCase{{"--unsigned-count", "1", "1"}, true},
    PolicyCase{{"--unsigned-count", "4", "1"}, true},
    PolicyCase{{"--unsigned-count", "0", "1"}, false},
    PolicyCase{{"--unsigned-count", "5", "1"}, false},
    PolicyCase{{"--unsigned-count", "999999999999999999999", "1"}, false},
    PolicyCase{{"--ratio", "0", "1"}, true},
    PolicyCase{{"--ratio", "1", "1"}, true},
    PolicyCase{{"--ratio", "-0.0001", "1"}, false},
    PolicyCase{{"--ratio", "1.0001", "1"}, false},
    PolicyCase{{"--ratio", "nan", "1"}, false},
    PolicyCase{{"--label", "1234", "1"}, true},
    PolicyCase{{"--label", "12345", "1"}, false},
    PolicyCase{{"--path", maximum_path, "1"}, true},
    PolicyCase{{"--path", oversized_path, "1"}, false},
    PolicyCase{{"--value", "1", "--value", "2", "1"}, true},
    PolicyCase{{"--value", "1", "--value", "2", "--value", "3", "1"}, false},
  };
  for (const auto& test : policy_cases) {
    CHECK(parse_parser_request(std::span<const std::string_view>{test.arguments}).has_value() ==
          test.accepted);
  }

  struct DirectPolicyCase {
    std::string_view name;
    void (*mutate)(ParserRequest&);
    bool accepted;
  };

  const std::array direct_policy_cases{
    DirectPolicyCase{"signed minimum", [](ParserRequest& value) { value.nested.count = 0; }, true},
    DirectPolicyCase{"signed maximum", [](ParserRequest& value) { value.nested.count = 10; }, true},
    DirectPolicyCase{"signed below", [](ParserRequest& value) { value.nested.count = -1; }, false},
    DirectPolicyCase{"signed above", [](ParserRequest& value) { value.nested.count = 11; }, false},
    DirectPolicyCase{"unsigned minimum", [](ParserRequest& value) { value.unsigned_count = 1U; },
                     true},
    DirectPolicyCase{"unsigned maximum", [](ParserRequest& value) { value.unsigned_count = 4U; },
                     true},
    DirectPolicyCase{"unsigned below", [](ParserRequest& value) { value.unsigned_count = 0U; },
                     false},
    DirectPolicyCase{"unsigned above", [](ParserRequest& value) { value.unsigned_count = 5U; },
                     false},
    DirectPolicyCase{"unsigned typed overflow",
                     [](ParserRequest& value) {
                       value.unsigned_count = std::numeric_limits<std::uint32_t>::max();
                     },
                     false},
    DirectPolicyCase{"float minimum", [](ParserRequest& value) { value.ratio = 0.0; }, true},
    DirectPolicyCase{"float maximum", [](ParserRequest& value) { value.ratio = 1.0; }, true},
    DirectPolicyCase{"float below", [](ParserRequest& value) { value.ratio = -0.0001; }, false},
    DirectPolicyCase{"float above", [](ParserRequest& value) { value.ratio = 1.0001; }, false},
    DirectPolicyCase{
      "float nonfinite",
      [](ParserRequest& value) { value.ratio = std::numeric_limits<double>::infinity(); }, false},
    DirectPolicyCase{"text maximum", [](ParserRequest& value) { value.label = "1234"; }, true},
    DirectPolicyCase{"text above", [](ParserRequest& value) { value.label = "12345"; }, false},
    DirectPolicyCase{"path maximum",
                     [](ParserRequest& value) {
                       value.optional_path = fs::path(std::string(reflect::kMaximumPathBytes, 'x'));
                     },
                     true},
    DirectPolicyCase{"path above",
                     [](ParserRequest& value) {
                       value.optional_path =
                           fs::path(std::string(reflect::kMaximumPathBytes + 1U, 'x'));
                     },
                     false},
    DirectPolicyCase{"container maximum", [](ParserRequest& value) { value.values = {1, 2}; },
                     true},
    DirectPolicyCase{"container above", [](ParserRequest& value) { value.values = {1, 2, 3}; },
                     false},
  };
  for (const auto& test : direct_policy_cases) {
    ParserRequest direct{};
    test.mutate(direct);
    CAPTURE(test.name);
    CHECK(!reflect::validate_reflected_fields(direct).has_value() == test.accepted);
  }
  ParserRequest full{};
  full.values = {1, 2};
  const auto before = full;
  const auto& repeatable = kParserOptions[6U];
  const auto invalid_full = repeatable.assign(full, "invalid", false, repeatable.constraint);
  check_error_code(invalid_full, reflect::ParseErrorCode::InvalidInteger);
  CHECK(std::string_view(invalid_full.error().what()) == "invalid integer");
  CHECK(full == before);
  const auto overflow_full = repeatable.assign(full, "3", false, repeatable.constraint);
  REQUIRE_FALSE(overflow_full);
  CHECK(std::string_view(overflow_full.error().what()) == "too many option values");
  CHECK(full == before);

  struct FixedRequest {
    std::inplace_vector<int, 1U> values{1};
  } fixed;

  reflect::FieldConstraint fixed_policy{.has_minimum = true, .minimum = 0.0L, .maximum_items = 1U};
  for (const auto& [text, message] : std::array{
         std::pair{"invalid", "invalid integer"},
         std::pair{"-1", "value violates field policy"},
         std::pair{"2", "too many option values"},
       }) {
    const auto result = reflect::assign_accessed<FixedRequest, &FixedRequest::values>(
        fixed, text, false, fixed_policy);
    REQUIRE_FALSE(result);
    CHECK(std::string_view(result.error().what()) == message);
    CHECK(fixed.values.size() == 1U);
    CHECK(fixed.values.front() == 1);
  }
  fixed_policy.maximum_items = 0U;
  const auto capacity = reflect::assign_accessed<FixedRequest, &FixedRequest::values>(
      fixed, "2", false, fixed_policy);
  REQUIRE_FALSE(capacity);
  CHECK(std::string_view(capacity.error().what()) == "option capacity exceeded");
  CHECK(fixed.values.size() == 1U);
  CHECK(fixed.values.front() == 1);
  full.optional_path = "/tmp/existing";
  const auto& optional = kParserOptions[5U];
  REQUIRE(optional.assign(full, "", false, optional.constraint));
  CHECK_FALSE(full.optional_path.has_value());
  const auto unknown = parse_parser_request(std::array<std::string_view, 2U>{"--unknown", "1"});
  REQUIRE((!unknown && unknown.error().code == reflect::ParseErrorCode::UnknownOption));
  const auto duplicate =
      parse_parser_request(std::array<std::string_view, 5U>{"--count", "1", "--count", "2", "3"});
  REQUIRE((!duplicate && duplicate.error().code == reflect::ParseErrorCode::DuplicateOption));
  const auto missing_value = parse_parser_request(std::array<std::string_view, 1U>{"--count"});
  REQUIRE((!missing_value && missing_value.error().code == reflect::ParseErrorCode::MissingValue));
  const auto missing_positional =
      parse_parser_request(std::array<std::string_view, 2U>{"--count", "1"});
  REQUIRE((!missing_positional &&
           missing_positional.error().code == reflect::ParseErrorCode::MissingRequired));
  const auto invalid_enum =
      parse_parser_request(std::array<std::string_view, 3U>{"--mode", "unknown", "1"});
  REQUIRE((!invalid_enum && invalid_enum.error().code == reflect::ParseErrorCode::InvalidValue));
  const auto nonfinite = reflect::parse_scalar<double>("nan");
  REQUIRE((!nonfinite && nonfinite.error().code == reflect::ParseErrorCode::InvalidFiniteNumber));
}

TEST_CASE("test_reflected_cli_optional_repeatable_negation_positionals_environment_and_roundtrip",
          "[core][cli][reflected]") {
  const auto parsed = parse_parser_request(std::array<std::string_view, 13U>{
    // CLEANUP-IGNORE: Literal valid and invalid CLI argument vectors are independent boundary inputs, not a repeated parser.
    "--no-enabled",
    "--path",
    "/tmp/image.png",
    "--value",
    "4",
    "--value",
    "5",
    "--mode",
    "full-trace",
    "--count=7",
    "--",
    "-9",
    "--not-an-option",
  });
  REQUIRE((!parsed && parsed.error().code == reflect::ParseErrorCode::UnknownOption));
  const auto valid = parse_parser_request(std::array<std::string_view, 12U>{
    "--no-enabled",
    "--path",
    "/tmp/image.png",
    "--value",
    "4",
    "--value",
    "5",
    "--mode",
    "full",
    "--count=7",
    "--",
    "-9",
  });
  REQUIRE((valid));
  REQUIRE((!valid->request.enabled));
  REQUIRE((valid->request.optional_path == fs::path("/tmp/image.png")));
  REQUIRE(((valid->request.values == std::vector<int>{4, 5})));
  REQUIRE((valid->request.mode == ParserMode::FullTrace));
  REQUIRE((valid->request.nested.count == 7));
  REQUIRE((valid->request.positional == -9));
  std::vector<std::string> emitted;
  reflect::emit(emitted, valid->request, kParserOptions);
  CHECK((emitted == std::vector<std::string>{"--count", "7", "--unsigned-count", "1", "--ratio",
                                             "0.5", "--no-enabled", "--path", "/tmp/image.png",
                                             "--value", "4", "--value", "5", "--mode", "full-trace",
                                             "--", "-9"}));
  std::vector<std::string_view> emitted_views;
  emitted_views.reserve(emitted.size());
  for (const auto& token : emitted)
    emitted_views.emplace_back(token);
  const auto roundtrip = reflect::parse<ParserRequest>(emitted_views, kParserOptions);
  REQUIRE((roundtrip));
  REQUIRE((roundtrip->request == valid->request));
  const auto capacity = parse_parser_request(std::array<std::string_view, 8U>{
    "--value",
    "1",
    "--value",
    "2",
    "--value",
    "3",
    "--",
    "0",
  });
  REQUIRE((!capacity && capacity.error().code == reflect::ParseErrorCode::InvalidValue));
  REQUIRE((::setenv("MMLTK_REFLECTED_CLI_TEST_COUNT", "6", 1) == 0));
  const auto environment = parse_parser_request(std::array<std::string_view, 1U>{"2"});
  const auto command_override =
      parse_parser_request(std::array<std::string_view, 3U>{"--count", "8", "2"});
  REQUIRE((::unsetenv("MMLTK_REFLECTED_CLI_TEST_COUNT") == 0));
  REQUIRE((environment && environment->request.nested.count == 6));
  REQUIRE((command_override && command_override->request.nested.count == 8));
  constexpr auto count_index = reflect::unique_descriptor_index(
      kParserOptions,
      reflect::ReflectedMemberIdentity::from_path<ParserRequest, &ParserRequest::nested,
                                                  &ParserNestedState::count>());
  CHECK_FALSE(environment->presence.test(count_index));
  CHECK(command_override->presence.test(count_index));
  const auto empty_optional =
      parse_parser_request(std::array<std::string_view, 3U>{"--path=", "--", "1"});
  REQUIRE((empty_optional && !empty_optional->request.optional_path.has_value()));
  const std::string help = reflect::help("test [options]", "Descriptor help", kParserOptions);
  CHECK(help ==
        "Descriptor help\nUsage: test [options]\nValues"
        "\n  --count, -c  Bounded scalar"
        "\n  --unsigned-count  Bounded unsigned scalar"
        "\n  --ratio  Bounded finite ratio"
        "\n  --label  Bounded text"
        "\n  --enabled, --no-enabled  Boolean flag"
        "\n  --path  Optional path"
        "\n  --value  Repeatable value"
        "\n  --mode  Reflected enum"
        "\nPositionals\n  input  Positional integer");
}

TEST_CASE("test_reflected_cli_scalar_success_has_no_parser_owned_allocation",
          "[core][cli][reflected][allocation]") {
  constexpr std::array<std::string_view, 6U> arguments{
    "--count", "4", "--enabled", "--mode", "fast", "1",
  };
  g_cli_allocation_count = 0U;
  g_count_cli_allocations = true;
  const auto parsed = parse_parser_request(arguments);
  const auto checked = reflect::parse_or_throw(arguments, kParserOptions);
  g_count_cli_allocations = false;
  REQUIRE((parsed));
  CHECK(checked.request == parsed->request);
  CHECK((checked.supplied<kParserOptions, ParserNested::path<&ParserNestedState::count>>()));
  CHECK_FALSE((checked.supplied<kParserOptions, &ParserRequest::label>()));
  REQUIRE((g_cli_allocation_count == 0U));
}

TEST_CASE("test_log_file_flag_creates_requested_log_file", "[core][cli][logging]") {
  const ScopedTempDir directory{"mmltk-log-file-flag"};
  const auto file = directory / "explicit.log";
  require_log_created(file, {mmltk_cli_path(), "--log-file", file.string(), "--help"});
  fs::remove(file);
  for (const std::string level_source : {"MMLTK_LOG_LEVEL=off", "MMLTK_LOG_LEVEL=debug"}) {
    CAPTURE(level_source);
    const auto disabled =
        run_successful_command({"env", level_source, mmltk_cli_path(), "--log-level=off",
                                "--log-file", file.string(), "--help"});
    REQUIRE(disabled.stderr_text.empty());
    REQUIRE_FALSE(fs::exists(file));
  }
}

TEST_CASE("test_log_dir_flag_creates_default_log_file", "[core][cli][logging]") {
  const ScopedTempDir directory{"mmltk-log-dir-flag"};
  require_log_created(directory / "mmltk.log",
                      {mmltk_cli_path(), "--log-dir", directory.path().string(), "--help"});
}

TEST_CASE("test_env_log_file_creates_requested_log_file", "[core][cli][logging]") {
  const ScopedTempDir directory{"mmltk-log-file-env"};
  const auto file = directory / "env.log";
  const auto setting = "MMLTK_LOG_FILE=" + file.string();
  require_log_created(file, {"env", setting, mmltk_cli_path(), "--help"});
  fs::remove(file);
  for (const bool override_off : {false, true}) {
    CAPTURE(override_off);
    Command arguments{"env", "MMLTK_LOG_LEVEL=off", setting, mmltk_cli_path(), "--help"};
    if (override_off)
      arguments.push_back("--log-level=info");
    run_successful_command(arguments);
    REQUIRE(fs::exists(file) == override_off);
  }
}

TEST_CASE("test_env_log_dir_creates_default_log_file", "[core][cli][logging]") {
  const ScopedTempDir directory{"mmltk-log-dir-env"};
  require_log_created(directory / "mmltk.log", {"env", "MMLTK_LOG_DIR=" + directory.path().string(),
                                                mmltk_cli_path(), "--help"});
}

TEST_CASE("test_invalid_log_level_flag_reports_error_on_stderr", "[core][cli][logging]") {
  require_invalid_log_level({mmltk_cli_path(), "--log-level", "banana", "--help"});
}

TEST_CASE("test_invalid_log_level_env_reports_error_on_stderr", "[core][cli][logging]") {
  require_invalid_log_level({"env", "MMLTK_LOG_LEVEL=banana", mmltk_cli_path(), "--help"});
}

TEST_CASE("test_wrapper_env_logging_overrides_are_forwarded_to_docker_exec",
          "[core][cli][logging][wrapper]") {
  const WrapperFixture fixture{"mmltk-wrapper-log-env"};
  const auto log_path = fixture.root / "wrapper.log";
  const auto log_dir = fixture.root / "logs";
  const auto exec_args =
      fixture.exec({"MMLTK_LOG_LEVEL=debug", "MMLTK_LOG_FILE=" + log_path.string(),
                    "MMLTK_LOG_DIR=" + log_dir.string()},
                   {"--help"});
  require_lines(exec_args,
                {"--env", "MMLTK_LOG_LEVEL=debug", "MMLTK_LOG_FILE=/host" + log_path.string(),
                 "MMLTK_LOG_DIR=/host" + log_dir.string(), "/opt/mmltk/bin/mmltk", "--help"});
  REQUIRE_FALSE(fs::exists(fixture.logs));
  for (const std::string level : {"", "info", "off", "OFF"}) {
    CAPTURE(level);
    const auto arguments =
        fixture.exec(level.empty() ? Command{} : Command{"MMLTK_LOG_LEVEL=" + level}, {"--help"});
    fixture.require_fallback(arguments, level == "info");
    if (level.empty()) {
      REQUIRE((std::none_of(arguments.begin(), arguments.end(), [](const auto& argument) {
        return argument.starts_with("MMLTK_LOG_");
      })));
    } else {
      require_lines(arguments, {"MMLTK_LOG_LEVEL=" + level});
    }
  }
}

TEST_CASE("test_wrapper_cli_logging_flags_are_forwarded_to_container_command",
          "[core][cli][logging][wrapper]") {
  const WrapperFixture fixture{"mmltk-wrapper-log-cli"};
  const auto log_path = fixture.root / "explicit.log";
  const auto log_dir = fixture.root / "logdir";
  const auto exec_args = fixture.exec({}, {"--log-level", "trace", "--log-file", log_path.string(),
                                           "--log-dir", log_dir.string(), "--help"});
  require_lines(exec_args,
                {"/opt/mmltk/bin/mmltk", "--log-level", "trace", "--log-file",
                 "/host" + log_path.string(), "--log-dir", "/host" + log_dir.string(), "--help"});

  struct LoggingCase {
    std::vector<std::string> environment;
    std::vector<std::string> arguments;
    bool fallback;
    bool invalid_level = false;
  };

  const std::vector<LoggingCase> cases{
    {{}, {"--log-level", "info"}, true},
    {{}, {"--log-level=debug"}, true},
    {{}, {"--log-level=off"}, false},
    {{"MMLTK_LOG_LEVEL=off"}, {"--log-level=info"}, true},
    {{"MMLTK_LOG_LEVEL=debug"}, {"--log-level=off"}, false},
    {{"MMLTK_LOG_LEVEL=off"}, {"--log-level=info", "--log-level="}, false},
    {{"MMLTK_LOG_LEVEL=info"}, {"--log-level=off", "--log-level="}, true},
    {{"MMLTK_LOG_LEVEL=info"}, {"--log-file", log_path.string()}, false},
    {{"MMLTK_LOG_LEVEL=info"}, {"--log-dir=" + log_dir.string()}, false},
    {{"MMLTK_LOG_FILE=" + log_path.string()}, {"--log-level=info"}, false},
    {{"MMLTK_LOG_DIR=" + log_dir.string()}, {"--log-level=info"}, false},
    {{}, {"--log-level=banana"}, false, true},
    {{"MMLTK_LOG_LEVEL=banana"}, {"--log-level=info"}, false, true},
    {{}, {"--log-level=banana", "--log-level=info"}, false, true},
    {{}, {"--log-level"}, false},
  };
  for (const auto& logging_case : cases) {
    CAPTURE(logging_case.environment, logging_case.arguments);
    const auto arguments = fixture.exec(logging_case.environment, logging_case.arguments);
    fixture.require_fallback(arguments, logging_case.fallback);
    if (logging_case.invalid_level) {
      REQUIRE((std::none_of(arguments.begin(), arguments.end(), [](const auto& argument) {
        return argument.starts_with("MMLTK_LOG_DIR=");
      })));
      for (const auto& entry : logging_case.environment)
        require_lines(arguments, {entry});
      REQUIRE((arguments.size() >= logging_case.arguments.size()));
      REQUIRE((std::equal(logging_case.arguments.rbegin(), logging_case.arguments.rend(),
                          arguments.rbegin())));
    }
  }
}

TEST_CASE("test_wrapper_gui_tmpfs_uses_target_uid_gid", "[core][cli][wrapper][gui]") {
  const WrapperFixture fixture{"mmltk-wrapper-gui-tmpfs"};
  const auto runtime_dir = fixture.root / "runtime";
  const auto wayland_socket_path = runtime_dir / "wayland-0";
  std::error_code error;
  fs::create_directories(runtime_dir, error);
  REQUIRE((!error));
  {
    std::ofstream stream(wayland_socket_path, std::ios::trunc);
    REQUIRE((stream.is_open()));
    stream << "fake-wayland-socket";
  }
  const auto run_args = fixture.invoke(
      {"env"},
      {"MMLTK_USER=root", "WAYLAND_DISPLAY=wayland-0", "XDG_RUNTIME_DIR=" + runtime_dir.string()},
      {"--prepare-gui-container"}, "run_args.txt");
  const std::string expected_tmpfs =
      "/tmp/mmltk-gui-runtime:rw,mode=700,uid=" + std::to_string(::getuid()) +
      ",gid=" + std::to_string(::getgid());
  require_lines(run_args, {"--tmpfs", expected_tmpfs});
  assert_contains_substring(run_args, "com.mmltk.runtime=");
  assert_contains_substring(run_args, "tmpfs=" + expected_tmpfs);
}
}  // namespace

TEST_CASE("wrapper exec preserves the container program and forwards translated arguments",
          "[core][cli][wrapper][container_exec]") {
  const WrapperFixture fixture{"mmltk-wrapper-exec"};
  const auto script = fixture.root / "merge.py";
  std::ofstream{script};
  const auto arguments = fixture.exec(
      {}, {"--exec", "/usr/bin/python3", script.string(), "--build", "literal argument"});
  REQUIRE_FALSE(std::ranges::contains(arguments, std::string_view{"/opt/mmltk/bin/mmltk"}));
  const std::vector<std::string> expected{"/usr/bin/python3", "/host" + script.string(), "--build",
                                          "literal argument"};
  REQUIRE(arguments.size() >= expected.size());
  CHECK(std::equal(expected.rbegin(), expected.rend(), arguments.rbegin()));
}

TEST_CASE("Boolean aliases preserve canonical polarity and emission", "[cli][reflection]") {
  constexpr std::array descriptors{
    reflect::option_with_flag_alias<FlagRequest, &FlagRequest::enabled, false, true>(
        "--enabled", "Enable feature", "Feature", "--disabled")};

  struct Case {
    std::string_view token;
    bool enabled;
  };

  for (const auto& item : std::array{
         Case{"--enabled", true},
         Case{"--enabled=true", true},
         Case{"--enabled=false", false},
         Case{"--disabled", false},
         Case{"--disabled=true", false},
         Case{"--disabled=false", true},
       }) {
    CAPTURE(item.token);
    const auto parsed = reflect::parse_or_throw(std::array{item.token}, descriptors);
    CHECK(parsed.presence.test(0));
    CHECK(parsed.request.enabled == item.enabled);
    std::vector<std::string> emitted;
    reflect::emit(emitted, parsed.request, descriptors);
    if (item.enabled)
      CHECK(emitted == std::vector<std::string>{"--enabled"});
    else
      CHECK(emitted.empty());
    const std::vector<std::string_view> arguments{emitted.begin(), emitted.end()};
    CHECK(reflect::parse_or_throw(arguments, descriptors).request.enabled == item.enabled);
  }
  const auto duplicate = reflect::parse<FlagRequest>(
      std::array<std::string_view, 2>{"--enabled", "--disabled"}, descriptors);
  check_error_code(duplicate, reflect::ParseErrorCode::DuplicateOption);
}

TEST_CASE("negative reflected flags preserve canonical defaults and round trip polarity",
          "[cli][reflection]") {
  constexpr std::array descriptors{reflect::negative_flag<ParserRequest, &ParserRequest::enabled>(
      "--disable", "Disable the canonical boolean")};
  for (const bool enabled : {false, true}) {
    ParserRequest request{};
    request.enabled = enabled;
    std::vector<std::string> emitted;
    reflect::emit(emitted, request, descriptors);
    CHECK(emitted.size() == (enabled ? 0U : 1U));
    std::vector<std::string_view> arguments{emitted.begin(), emitted.end()};
    const auto parsed = reflect::parse<ParserRequest>(arguments, descriptors);
    REQUIRE(parsed);
    CHECK(parsed->request.enabled == enabled);
  }
  const std::array<std::string_view, 1> false_flag{"--disable=false"};
  const auto parsed = reflect::parse<ParserRequest>(false_flag, descriptors);
  REQUIRE(parsed);
  CHECK(parsed->request.enabled);
}

namespace {
TEST_CASE("test_rfdetr_info_forwards_explicit_logging_options", "[core][cli][logging][rfdetr]") {
  const ScopedTempDir root("mmltk_rfdetr_info_logging");
  const auto missing = root / "missing.onnx";
  const auto file = root / "explicit.log";
  const auto directory = root / "directory";

  struct LoggingCase {
    std::vector<std::string> environment;
    std::vector<std::string> options;
    fs::path sink;
    bool enabled = false;
  };

  const std::vector<LoggingCase> cases{
    {{}, {}, {}, false},
    {{}, {"--log-level=off", "--log-file=" + file.string()}, file, false},
    {{"MMLTK_LOG_LEVEL=debug"}, {"--log-level", "off", "--log-file", file.string()}, file, false},
    {{"MMLTK_LOG_LEVEL=off"}, {"--log-level", "info", "--log-file", file.string()}, file, true},
    {{}, {"--log-file=" + file.string()}, file, true},
    {{},
     {"--log-file=ignored.log", "--log-file", file.string(), "--log-level=debug", "--log-level",
      "info"},
     file,
     true},
    {{},
     {"--log-dir=ignored-directory", "--log-dir", directory.string(), "--log-level", "info"},
     directory / "mmltk-rfdetr-onnx-info.log",
     true},
    {{},
     {"--log-level=off", "--log-level=info", "--log-dir=" + directory.string()},
     directory / "mmltk-rfdetr-onnx-info.log",
     true},
    {{"MMLTK_LOG_LEVEL=off"},
     {"--log-level=info", "--log-level=", "--log-file=" + file.string()},
     file,
     false},
  };
  for (const auto& entry : cases) {
    fs::remove(file);
    fs::remove_all(directory);
    std::vector<std::string> command{
      "env", "-u", "MMLTK_LOG_LEVEL", "-u", "MMLTK_LOG_FILE", "-u", "MMLTK_LOG_DIR"};
    command.insert(command.end(), entry.environment.begin(), entry.environment.end());
    command.push_back(mmltk_cli_path());
    command.insert(command.end(), entry.options.begin(), entry.options.end());
    command.insert(command.end(), {"rfdetr", "info", "--onnx", missing.string()});
    const auto result = run_subprocess_capture_output(command);
    INFO("exit status=" << result.exit_code << "\n" << result.output_text);
    CHECK(result.exit_code == 1);
    CHECK(result.stdout_text.empty());
    CHECK(result.stderr_text.contains("mmltk rfdetr onnx info error:"));
    CHECK(result.stderr_text.contains("missing.onnx"));
    CHECK(result.stderr_text.size() <= 1024U);
    CHECK(result.stderr_text.find("fatal: ", result.stderr_text.find("fatal: ") + 1U) ==
          std::string::npos);
    if (!entry.enabled) {
      if (!entry.sink.empty())
        CHECK_FALSE(fs::exists(entry.sink));
    } else {
      REQUIRE(fs::exists(entry.sink));
      const auto lines = read_text_lines(entry.sink);
      assert_contains_substring(lines, "[rfdetr.onnx_info]");
      assert_contains_substring(lines, "mmltk rfdetr onnx info error:");
      assert_contains_substring(lines, "missing.onnx");
    }
  }
}
}  // namespace

TEST_CASE("CLI help follows canonical command names and preserves failure destinations",
          "[core][cli][reflected]") {
  const auto root = run_subprocess_capture_output({mmltk_cli_path(), "-h"});
  REQUIRE(root.exit_code == 0);
  CHECK(root.stdout_text.contains(
      "\n  bench  Benchmark a compiled dataset\n  info  Inspect compiled metadata\n"));
  const auto bench =
      run_subprocess_capture_output({mmltk_cli_path(), "bench", "--unknown", "--help"});
  REQUIRE(bench.exit_code == 0);
  CHECK(bench.stdout_text.starts_with(
      "Benchmark streaming throughput\nUsage: mmltk bench [options]\n"));
  CHECK(bench.stdout_text.contains("--compiled, compiled  Compiled dataset binary"));
  const auto unknown = run_subprocess_capture_output({mmltk_cli_path(), "not-a-command", "-h"});
  CHECK(unknown.exit_code == 1);
  CHECK(unknown.stderr_text.contains("unknown command: not-a-command"));
#if defined(MMLTK_TEST_TORCH_RGB_RESIZE)
  for (const auto* spelling : {"evaluate", "eval", "val"}) {
    const auto nested =
        run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", spelling, "--invalid", "-h"});
    REQUIRE(nested.exit_code == 0);
    CHECK(nested.stdout_text.starts_with(
        "Evaluate an RF-DETR model\nUsage: mmltk rfdetr evaluate [options]\n"));
    CHECK(nested.stdout_text.find("--weights") < nested.stdout_text.find("--onnx"));
    CHECK(nested.stdout_text.find("--onnx") < nested.stdout_text.find("--tensorrt"));
    CHECK(nested.stdout_text.contains("--progress, --no-progress  Render progress"));
  }
  const auto nested =
      run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "not-a-command", "--help"});
  CHECK(nested.exit_code == 1);
  CHECK(nested.stderr_text.contains("mmltk rfdetr unknown command"));
#endif
}

TEST_CASE("RF-DETR help exposes independent augmentation and compiler resampling controls",
          "[core][cli][rfdetr][perceptual]") {
  for (const auto command : {"train", "compile"}) {
    const auto result =
        run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", command, "--help"});
    REQUIRE(result.exit_code == 0);
    if (std::string_view(command) == "train") {
      CHECK(
          result.stdout_text.contains("\nOptimization\n  --batch-size  Global microbatch image "
                                      "count\n  --val-batch-size  Validation batch size\n"));
      CHECK(result.stdout_text.contains("--gpu-augment"));
      CHECK(result.stdout_text.contains("--aug-perceptual-downscale"));
    } else {
      CHECK(result.stdout_text.contains("--perceptual-downscale"));
      CHECK(result.stdout_text.contains("--resize-mode"));
      CHECK(result.stdout_text.contains("--resize-method"));
    }
  }
}

TEST_CASE("CLI resize method admission covers prediction recompile and both compile surfaces",
          "[core][cli][rfdetr][torch_resize]") {
  for (const auto& prefix : std::vector<std::vector<std::string>>{
         {"compile"}, {"rfdetr", "compile"}, {"rfdetr", "predict"}, {"rfdetr", "validate"}}) {
#if !defined(MMLTK_TEST_TORCH_RGB_RESIZE)
    if (prefix.front() == "rfdetr")
      continue;
#endif
    std::vector<std::string> command{mmltk_cli_path()};
    command.insert(command.end(), prefix.begin(), prefix.end());
    command.push_back("--help");
    const auto help = run_subprocess_capture_output(command);
    REQUIRE(help.exit_code == 0);
    CHECK(help.stdout_text.contains("--resize-method"));
    command.pop_back();
    command.insert(command.end(), {"--resize-method", "not-a-resize-method"});
    const auto invalid = run_subprocess_capture_output(command);
    CHECK(invalid.exit_code != 0);
    CHECK(invalid.stderr_text.contains("resize-method"));
  }
}

TEST_CASE("CLI fatal boundaries remain visible with logging off or unavailable",
          "[core][cli][logging]") {
  const ScopedTempDir root{"mmltk-cli-fatal"};
  const std::vector<std::vector<std::string>> cases{
    {"--log-level=off", "unknown-command"},
    {"--log-level=off", "rfdetr", "unknown-command"},
    {"--log-level=off", "rfdetr", "train", "--unknown-option"},
    {"--log-level=info", "--log-file=" + root.path().string(), "--help"}};
  for (const auto& arguments : cases) {
    std::vector<std::string> command{
      "env",           "-u", "MMLTK_LOG_LEVEL", "-u", "MMLTK_LOG_FILE", "-u", "MMLTK_LOG_DIR",
      mmltk_cli_path()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    const auto result = run_subprocess_capture_output(command);
    INFO(result.output_text);
    CHECK(result.exit_code == 1);
    CHECK(result.stderr_text.starts_with("fatal: mmltk"));
    CHECK(result.stderr_text.size() <= 1024U);
    CHECK(result.stderr_text.find("fatal: ", 1U) == std::string::npos);
  }
}

TEST_CASE("RF-DETR fatal file diagnostics retain their named owner", "[core][cli][logging]") {
  const ScopedTempDir root{"mmltk-rfdetr-fatal-name"};
  const auto log = root / "fatal.log";
  const auto result = run_subprocess_capture_output({mmltk_cli_path(), "--log-level=info",
                                                     "--log-file=" + log.string(), "rfdetr",
                                                     "train", "--unknown-option"});
  CHECK(result.exit_code == 1);
  CHECK(result.stderr_text.contains("fatal: "));
  CHECK(result.stderr_text.find("fatal: ", result.stderr_text.find("fatal: ") + 1U) ==
        std::string::npos);
  assert_contains_substring(read_text_lines(log), "[rfdetr.cli]");
}

TEST_CASE("CLI compilation persists default and explicit resize geometry",
          "[core][cli][rfdetr][data][torch_resize]") {
  using mmltk::backend::imaging::resample::ImageResizeMode;
  const auto method = GENERATE("Native", "TorchBilinear", "TorchBilinearAntialias");
  const ScopedTempDir root{"mmltk-cli-resize"};
  fixtures::create_synthetic_dataset({root.path().string(), "train", 64, 32, 1, 1, 0, true});
  fs::copy(root / "dataset/train", root / "dataset/val", fs::copy_options::recursive);
  for (const bool rfdetr : {false, true}) {
#if !defined(MMLTK_TEST_TORCH_RGB_RESIZE)
    if (rfdetr)
      continue;
#endif
    for (const bool letterbox : {false, true}) {
      const auto output = root / (std::string(rfdetr ? "rfdetr" : "generic") +
                                  (letterbox ? "-letterbox" : "-default"));
      std::vector<std::string> command{mmltk_cli_path()};
      if (rfdetr)
        command.emplace_back("rfdetr");
      command.insert(command.end(), {"compile", "--source-dir", (root / "dataset").string(),
                                     "--output-dir", output.string(), "--workers", "1", "--gpu=0"});
      if (rfdetr)
        command.insert(command.end(), {"--resolution", "32"});
      else
        command.insert(command.end(), {"--split", "train", "--width", "32", "--height", "32"});
      if (letterbox)
        command.insert(command.end(), {"--resize-mode", "Letterbox"});
      if (std::string_view(method) != "Native")
        command.insert(command.end(), {"--resize-method", method});
      const auto result = run_subprocess_capture_output(command);
      INFO(result.output_text);
#if !defined(MMLTK_TEST_TORCH_RGB_RESIZE)
      if (std::string_view(method) != "Native") {
        CHECK(result.exit_code != 0);
        CHECK(result.stderr_text.contains(
            "Torch RGB resampling requires a build with the pinned Torch payload"));
        continue;
      }
#endif
      REQUIRE(result.exit_code == 0);
      for (const auto* split : {"train", "val"}) {
        if (!rfdetr && std::string_view(split) == "val")
          continue;
        const auto compiled = data::CompiledDataset::open(output / (std::string(split) + ".bin"));
        CHECK(compiled.header().resize_mode ==
              (letterbox ? ImageResizeMode::Letterbox : ImageResizeMode::Stretch));
        const auto geometry = compiled.geometry(0U);
        CHECK(geometry.resized_width == 32U);
        CHECK(geometry.resized_height == (letterbox ? 16U : 32U));
        CHECK(geometry.offset_y == (letterbox ? 8U : 0U));
      }
    }
  }
}

TEST_CASE("Compile and migration distinguish physical tensor shards from logical splits",
          "[core][cli][dma_format]") {
  const ScopedTempDir root{"mmltk-cli-tensor"};
  const fixtures::FixtureSpec spec{
    .root_dir = (root / "source").string(), .num_images = 3, .background_images = 1};
  fixtures::create_compiled_fixture(spec, false);
  const auto volume = root / "volume";
  fs::create_directory(volume);
  for (const bool migrate : {false, true}) {
    const auto target = root / (migrate ? "copy" : "compiled");
    std::vector<std::string> command{
      mmltk_cli_path(),
      migrate ? "migrate" : "compile",
      "--source-dir",
      migrate ? fixtures::compiled_dir(spec) : fixtures::dataset_dir(spec),
      "--output-dir",
      target.string(),
      "--format",
      "Tensor13",
      "--backend",
      "File",
      "--shards",
      "1",
      "--shard-destination",
      volume.string()};
    if (!migrate)
      command.insert(command.end(), {"--split", "train", "--width", "65", "--workers", "1"});
    const auto result = run_successful_command(command);
    INFO(result.output_text);
    if (migrate)
      CHECK(result.stdout_text.contains("Published 3 images in 3 slots"));
    const auto path = target / "train.bin";
    REQUIRE(data::CompiledDataset::open(path).header().version == data::kTensorVersion);
    const auto info =
        run_subprocess_capture_output({mmltk_cli_path(), "info", "--compiled", path.string()});
    REQUIRE(info.exit_code == 0);
    CHECK(info.stdout_text.contains("Tensor v13"));
    auto duplicate = command;
    duplicate.insert(duplicate.begin() + 1, {"--log-level=info"});
    duplicate.insert(duplicate.end(), {"--shard-destination=" + volume.string()});
    REQUIRE(run_subprocess_capture_output(duplicate).exit_code != 0);
    command.insert(command.end(), {"--byte-budget", "1"});
    REQUIRE(run_subprocess_capture_output(command).exit_code != 0);
    REQUIRE(data::CompiledDataset::open(path).eligible_count() == 3);
  }
  REQUIRE(data::CompiledDataset::open(fixtures::compiled_bin_path(spec)).header().version ==
          data::FORMAT_VERSION);
}

TEST_CASE("Project publishes both filtered splits at each learning profile resolution",
          "[core][cli][data]") {
  const ScopedTempDir root{"cli-projection"};
  const auto source = fixtures::projection_source(root.path());
  for (const auto& profile : mmltk::backend::models::rfdetr::learning_profiles().profiles) {
    const auto output = root / "compiled-xbox" / profile.key;
    const auto result =
        run_successful_command({mmltk_cli_path(), "project", "--profile", std::string(profile.key),
                                "--source", source.string(), "--output", output.string()});
    CHECK(result.stdout_text.contains("2 images, 3 instances, 3 masks"));
    for (const auto* name : {"train.bin", "val.bin"}) {
      const auto path = output / name;
      const auto split = data::CompiledDataset::open(path);
      CHECK(std::ranges::equal(split.class_names(), profile.classes));
      CHECK(split.header().image_width == profile.preset().resolution);
      CHECK(split.header().image_height == profile.preset().resolution);
      const auto info =
          run_successful_command({mmltk_cli_path(), "info", "--compiled", path.string()});
      CHECK(info.stdout_text.contains("Projected v14"));
      CHECK(info.stdout_text.contains("Images: 2"));
      CHECK(info.stdout_text.contains("Instances: 3"));
    }
  }
}

TEST_CASE("generic compile uses square width fallback and preserves explicit height",
          "[core][cli][data]") {
  const ScopedTempDir root{"mmltk-cli-dimensions"};
  fixtures::create_synthetic_dataset({root.path().string(), "train", 64, 32, 1, 1, 0, true});
  for (const bool explicit_height : {false, true}) {
    const auto output = root / (explicit_height ? "rectangle" : "square");
    std::vector<std::string> command{mmltk_cli_path(), "compile",
                                     "--source-dir",   (root / "dataset").string(),
                                     "--output-dir",   output.string(),
                                     "--split",        "train",
                                     "--width",        "32",
                                     "--workers",      "1"};
    if (explicit_height)
      command.insert(command.end(), {"--height", "16"});
    const auto result = run_successful_command(command);
    INFO(result.output_text);
    const auto compiled = data::CompiledDataset::open(output / "train.bin");
    CHECK(compiled.header().image_width == 32U);
    CHECK(compiled.header().image_height == (explicit_height ? 16U : 32U));
    CHECK(compiled.geometry(0U).resized_width == 32U);
    CHECK(compiled.geometry(0U).resized_height == (explicit_height ? 16U : 32U));
  }
}

TEST_CASE("CLI benchmark uses the selected GPU and rejects unavailable devices",
          "[core][cli][data][gpu]") {
  const ScopedTempDir root{"mmltk-cli-gpu"};
  const fixtures::FixtureSpec fixture{.root_dir = root.path().string(),
                                      .width = 16,
                                      .height = 16,
                                      .num_images = 1,
                                      .background_images = 0};
  fixtures::create_synthetic_dataset(fixture);
  fixtures::compile_existing_fixture(fixture);
  const int count = mmltk::testsupport::checked_cuda_device_count();
  REQUIRE(count > 0);
  for (int device = 0; device <= count; ++device) {
    const auto result = run_subprocess_capture_output(
        {mmltk_cli_path(), "bench", "--compiled", fixtures::compiled_bin_path(fixture),
         "--batch-size", "1", "--epochs", "1", "--gpu", std::to_string(device)});
    INFO(result.output_text);
    if (device == count) {
      CHECK(result.exit_code != 0);
      CHECK(result.stderr_text.contains("resolve actual CUDA-visible device"));
    } else {
      CHECK(result.exit_code == 0);
      CHECK(result.stdout_text.contains("gpu=" + std::to_string(device)));
      CHECK(result.stdout_text.contains("Epoch 0: 1 images"));
      CHECK(result.stdout_text.contains("requested=Auto actual=H2d"));
      CHECK(result.stdout_text.contains("final_output_bytes=3072"));
    }
  }
}

TEST_CASE("CLI compiled benchmark rejects strict DMA on legacy data before consumer work",
          "[core][cli][data][gpu]") {
  const ScopedTempDir root{"cli-bench-selection"};
  const fixtures::FixtureSpec fixture{.root_dir = root.path().string(),
                                      .width = 16,
                                      .height = 16,
                                      .num_images = 1,
                                      .background_images = 0};
  fixtures::create_compiled_fixture(fixture, false);
  const auto bench = [&](std::string option) {
    return run_subprocess_capture_output({mmltk_cli_path(), "bench", "--compiled",
                                          fixtures::compiled_bin_path(fixture), "--epochs=1",
                                          std::move(option)});
  };
  const auto strict = bench("--source-transfer=DmaRequired");
  CHECK(strict.exit_code != 0);
  CHECK(strict.stderr_text.contains("required disk DMA unavailable"));
  CHECK_FALSE(strict.stdout_text.contains("Epoch 0"));
  for (const char* spelling : {"--gdrcopy=false", "--source-transfer=H2d"}) {
    const auto comparison = bench(spelling);
    CHECK(comparison.exit_code == 0);
    CHECK(comparison.stdout_text.contains("requested=H2d actual=H2d"));
  }
}

TEST_CASE("CLI compiled benchmark reports observed physical ingress",
          "[core][cli][dma_consumers]") {
  const ScopedTempDir root{"cli-bench-physical"};
  const fixtures::FixtureSpec fixture{.root_dir = root.path().string(),
                                      .width = 64,
                                      .height = 64,
                                      .num_images = 12,
                                      .background_images = 2};
  fixtures::create_compiled_fixture(fixture, false);
  const auto check = [&](bool raw) {
    fixtures::PhysicalTargets targets(raw, root.path());
    const auto path = targets.publish(fixtures::compiled_bin_path(fixture), root / "published");
    const auto source = data::CompiledDataset::open(path);
    auto& pool = fixtures::qualified_dma_pool(source);
    for (const char* choice : {"H2d", "DmaRequired", "Auto"}) {
      const auto run = run_subprocess_capture_output(
          {mmltk_cli_path(), "bench", "--compiled", path.string(), "--epochs=1", "--batch-size=3",
           "--gpu=" + std::to_string(pool.context().device()),
           std::string("--source-transfer=") + choice});
      INFO(run.output_text);
      REQUIRE(run.exit_code == 0);
      REQUIRE(run.stdout_text.contains("Epoch 0: 12 images"));
      if (std::string_view(choice) == "H2d")
        CHECK(run.stdout_text.contains("source_route=H2d cumulative_host_bytes=589824"));
      else {
        CHECK(run.stdout_text.contains(raw ? "source_route=raw cumulative_host_bytes=0"
                                           : "source_route=file cumulative_host_bytes=0"));
        CHECK_FALSE(run.stdout_text.contains("physical_requests=0 "));
      }
    }
  };
  SECTION("authorized file") {
    check(false);
  }
  SECTION("enrolled raw") {
    check(true);
  }
}

TEST_CASE(
    "CLI migration defaults to the verified physical file profile and refuses changed volumes",
    "[core][cli][dma_file]") {
  const ScopedTempDir root{"cli-profile"};
  const fixtures::PhysicalTargets targets(false, root.path());
  const auto* selection = std::getenv("MMLTK_DMA_STORAGE_LAYOUT");
  REQUIRE(selection);
  auto profile = nlohmann::json::parse(std::ifstream(selection));
  auto& disks = profile.at("devices");
  REQUIRE(disks.size() == targets.layout.shards);
  for (std::size_t i = 0; i < disks.size(); ++i) {
    const auto& scratch = targets.layout.destinations[i];
    REQUIRE(scratch.starts_with("/host/"));
    disks[i]["compile_directory"] = scratch.substr(5);
  }
  const fixtures::FixtureSpec fixture{
    .root_dir = (root / "source").string(), .num_images = 8, .background_images = 1};
  fixtures::create_compiled_fixture(fixture, false);
  const auto local = root / "layout.json";
  const auto published = root / "compiled";
  const std::vector<std::string> migrate{"env",
                                         "MMLTK_DMA_STORAGE_LAYOUT=" + local.string(),
                                         mmltk_cli_path(),
                                         "migrate",
                                         "--source-dir",
                                         fixtures::compiled_dir(fixture),
                                         "--output-dir",
                                         published.string(),
                                         "--byte-budget",
                                         std::to_string(targets.layout.byte_budget)};
  std::ofstream(local) << profile;
  run_successful_command(migrate);
  const auto object = data::tensor::Object::open(published / "train.bin");
  const auto& manifest = object->manifest();
  REQUIRE(manifest.members.size() == disks.size());
  for (std::size_t i = 0; i < disks.size(); ++i) {
    CHECK(manifest.paths.at(i).parent_path() == targets.layout.destinations[i]);
    CHECK(data::tensor::uuid_text(manifest.members[i].filesystem) ==
          disks[i].at("filesystem_uuid").get<std::string>());
  }
  auto excess = migrate;
  excess.push_back("--shards=" + std::to_string(disks.size() + 1));
  CHECK(run_subprocess_capture_output(excess).exit_code != 0);
  for (const auto* field : {"serial", "filesystem_uuid"}) {
    auto changed = profile;
    changed.at("devices").front()[field] = "";
    std::ofstream(local) << changed;
    CHECK(run_subprocess_capture_output(migrate).exit_code != 0);
  }
  object->require_unchanged();
}

TEST_CASE("CLI GPU selection preserves training request exclusivity", "[core][cli][rfdetr][gpu]") {
  for (const auto option : {"--device-ids", "--request-json"}) {
    const auto result =
        run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", "--gpu=1", option,
                                       std::string_view(option) == "--device-ids" ? "0,1" : "{}"});
    INFO(result.output_text);
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.contains(
        std::string_view(option) == "--device-ids" ? "accepts only one of" : "mutually exclusive"));
  }
}

TEST_CASE("CLI training distinguishes physical selection and paired worker order",
          "[core][cli][dma_distributed]") {
  const auto result =
      run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", "--device-ids=0,1",
                                     "--worker-devices=0,1,0,1", "--transport=CudaStore"});
  INFO(result.output_text);
  CHECK(result.exit_code != 0);
  CHECK(result.stderr_text.contains("worker devices"));
}

TEST_CASE("CLI rejects invalid resize modes through ordinary option parsing",
          "[core][cli][rfdetr][data]") {
  for (auto command : std::vector<std::vector<std::string>>{
         {"compile"}, {"rfdetr", "compile"}, {"rfdetr", "validate"}}) {
    command.insert(command.begin(), mmltk_cli_path());
    command.insert(command.end(), {"--resize-mode", "InvalidResizeMode"});
    const auto result = run_subprocess_capture_output(command);
    CHECK(result.exit_code != 0);
    CHECK(result.output_text.contains("resize-mode"));
    CHECK(result.output_text.contains("invalid enum value"));
  }
}

TEST_CASE("Global logging preserves borrowed arguments and explicit worker file names",
          "[core][cli][logging]") {
  namespace logging = mmltk::common::logging;
  for (const std::string file : {"model.rank-0.log", "model.rank-1.log"}) {
    std::array<std::string, 12> words{"mmltk",    "--log-level=debug",        "--log-file",
                                      "ignored",  "literal argument",         "--log-dir",
                                      "--option", "--log-file=" + file,       "--log-level",
                                      "info",     "--log-file-other=literal", "--log-dir"};
    std::array<char*, words.size()> argv{};
    for (std::size_t i = 0; i < words.size(); ++i)
      argv[i] = words[i].data();
    const auto parsed = logging::scan_cli_arguments(static_cast<int>(argv.size()), argv.data());
    REQUIRE(parsed.retained.size() == 2U);
    CHECK(parsed.retained[0].data() == argv[4]);
    CHECK(parsed.retained[1] == "--log-file-other=literal");
    CHECK(parsed.unpaired_index == 11);
    std::vector<std::string> emitted;
    logging::append_logging_arguments(emitted, parsed.overrides);
    CHECK((emitted == std::vector<std::string>{"--log-level=info", "--log-file=" + file,
                                               "--log-dir=--option"}));
  }
}

TEST_CASE("CLI and Catch ignore unpaired logging flags and keep literal case admission",
          "[core][cli][logging]") {
  const auto help =
      run_successful_command({mmltk_cli_path(), "--log-level", "off", "--help", "--log-file"});
  CHECK_FALSE(help.stdout_text.empty());
  const auto executable = fs::read_symlink("/proc/self/exe").string();
  const std::string selected = "test_subprocess_capture_keeps_stdout_and_stderr_separate";
  const auto filtered = [&](const std::string& required) {
    return Command{"env",      "MMLTK_REQUIRED_TEST_CASES=" + required,
                   executable, "--log-level=off",
                   selected,   "--log-file",
                   "--help",   "--log-dir"};
  };
  const auto result =
      run_successful_command(filtered("test_log_file_flag_creates_requested_log_file"));
  INFO(result.output_text);
  CHECK(result.stderr_text.contains("[ RUN      ] " + selected));
  CHECK_FALSE(
      result.stderr_text.contains("[ RUN      ] test_log_file_flag_creates_requested_log_file"));
  const auto missing = run_subprocess_capture_output(filtered("unknown_required_case"));
  CHECK(missing.exit_code == 1);
  CHECK(missing.stderr_text.contains("missing required test case 'unknown_required_case'"));
}

TEST_CASE("CLI logging admission precedes root and RF-DETR help and dispatch",
          "[core][cli][logging]") {
  for (const std::vector<std::string>& arguments : std::vector<std::vector<std::string>>{
         {"--help"}, {"rfdetr", "--help"}, {"rfdetr", "info", "--help"}, {"unknown-command"}}) {
    for (const bool environment : {false, true}) {
      std::vector<std::string> command{
        "env", "-u", "MMLTK_LOG_LEVEL", "-u", "MMLTK_LOG_FILE", "-u", "MMLTK_LOG_DIR"};
      if (environment)
        command.emplace_back("MMLTK_LOG_LEVEL=banana");
      command.push_back(mmltk_cli_path());
      command.emplace_back(environment ? "--log-level=off" : "--log-level=banana");
      const auto result = run_with_arguments(std::move(command), arguments);
      CHECK(result.exit_code == 1);
      CHECK(result.stdout_text.empty());
      CHECK(result.stderr_text.contains("invalid MMLTK log level: banana"));
      CHECK(result.stderr_text.find("fatal: ", result.stderr_text.find("fatal: ") + 1U) ==
            std::string::npos);
    }
  }
}

TEST_CASE("CLI prediction source finalization preserves empty and conflicting source rejection",
          "[core][cli][rfdetr]") {
  const ScopedTempDir root{"mmltk-cli-predict-sources"};
  const auto image = (root / "子目录" / "image café.png").string();
  const std::vector<std::vector<std::string>> sources{
    {},
    {"--compiled", (root / "dataset.bin").string(), "--image", image, "--image=" + image},
  };
  for (const auto& source : sources) {
    const auto result = run_with_arguments(
        {mmltk_cli_path(), "--log-level=off", "rfdetr", "predict", "--onnx",
         (root / "model.onnx").string(), "--output", (root / "result.json").string()},
        source);
    CHECK(result.exit_code == 1);
    CHECK(result.stderr_text.contains("rfdetr predict requires exactly one source"));
    CHECK_FALSE(fs::exists(root / "result.json"));
  }
}

TEST_CASE("scoped CLI spellings aliases booleans and emission gates retain factory semantics",
          "[core][cli][reflected]") {
  const auto alias =
      parse_parser_request(std::array<std::string_view, 4>{"-c", "4", "--enabled=false", "1"});
  REQUIRE(alias);
  CHECK(alias->request.nested.count == 4);
  CHECK_FALSE(alias->request.enabled);
  const auto inverted =
      parse_parser_request(std::array<std::string_view, 2>{"--no-enabled=false", "1"});
  REQUIRE(inverted);
  CHECK(inverted->request.enabled);
  for (const std::string_view token : {"--enabled=", "--no-enabled=wrong"}) {
    const auto refused = parse_parser_request(std::array{token});
    check_error_code(refused, reflect::ParseErrorCode::InvalidBoolean);
    CHECK(refused.error().token == token.substr(token.find('=') + 1));
    CHECK(std::string_view(refused.error().what()) == "invalid boolean");
  }
  constexpr auto plain = MMLTK_CLI_OPTION(Parser, enabled, "Boolean");
  CHECK(plain.name == "--enabled");
  CHECK(plain.negated_name.empty());
  constexpr std::array gated{reflect::option<ParserRequest, Parser::path<&ParserRequest::label>,
                                             +[](const ParserRequest& request) noexcept {
                                               return request.enabled;
                                             }>("--label", "Text")};
  ParserRequest request;
  request.label = "text";
  request.enabled = false;
  std::vector<std::string> emitted;
  reflect::emit(emitted, request, gated);
  CHECK(emitted.empty());
  request.enabled = true;
  reflect::emit(emitted, request, gated);
  CHECK((emitted == std::vector<std::string>{"--label", "text"}));
}

TEST_CASE("scoped required options accept environment defaults and enforce presence capacity",
          "[core][cli][reflected]") {
  constexpr std::array required{MMLTK_CLI_NAMED(ParserNested, count, "--required", "Required count",
                                                "Values", "-r", {}, true,
                                                "MMLTK_CLI_TEST_REQUIRED")};
  REQUIRE(::unsetenv("MMLTK_CLI_TEST_REQUIRED") == 0);
  const auto missing = reflect::parse<ParserRequest>({}, required);
  check_error_code(missing, reflect::ParseErrorCode::MissingRequired);
  REQUIRE(::setenv("MMLTK_CLI_TEST_REQUIRED", "5", 1) == 0);
  const auto environment = reflect::parse<ParserRequest>({}, required);
  const auto override =
      reflect::parse<ParserRequest>(std::array<std::string_view, 2>{"-r", "3"}, required);
  REQUIRE(::unsetenv("MMLTK_CLI_TEST_REQUIRED") == 0);
  REQUIRE(environment);
  REQUIRE(override);
  CHECK(environment->request.nested.count == 5);
  CHECK_FALSE(environment->presence.test(0U));
  CHECK(override->request.nested.count == 3);
  CHECK(override->presence.test(0U));
  static_assert(reflect::kMaximumCommandOptions == 128U);
  reflect::PresenceSet presence;
  presence.set(127U);
  CHECK(presence.test(127U));
  std::array<reflect::OptionDescriptor<ParserRequest>, 129U> excessive{};
  const auto rejected = reflect::parse<ParserRequest>({}, excessive);
  check_error_code(rejected, reflect::ParseErrorCode::InvalidValue);
  CHECK(std::string_view(rejected.error().what()) == "command descriptor capacity exceeded");
}
#if defined(MMLTK_TEST_TORCH_RGB_RESIZE)
TEST_CASE("Train CLI exposes inference-only validation", "[core][cli][rfdetr]") {
  const auto help = run_successful_command({mmltk_cli_path(), "rfdetr", "train", "--help"});
  for (const auto* flag : {"--validation-loss", "--no-validation-loss"}) {
    CHECK_FALSE(help.stdout_text.contains(flag));
    const auto removed = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", flag});
    CHECK(removed.exit_code != 0);
    CHECK(removed.stderr_text.contains("unknown option"));
  }
}

TEST_CASE("CLI rejects ambiguous scratch sources before acquisition",
          "[core][cli][rfdetr][encoder_pretraining]") {
  for (const auto& extra : std::vector<std::vector<std::string>>{
         {"--preset", "unknown"},
         {"--preset", "rf-detr-atto", "--weights", "/missing/detector.pt"},
         {"--preset", "rf-detr-atto", "--resume", "/missing/session.json"},
         {"--preset", "rf-detr-atto", "--class-layout", "/missing/classes.json"}}) {
    const auto result = run_with_arguments(
        {mmltk_cli_path(), "rfdetr", "train", "--from-scratch", "--train-compiled", "train.bin",
         "--val-compiled", "val.bin", "--output-dir", "output"},
        extra);
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.contains("fatal:"));
    CHECK(result.stderr_text.contains("from-scratch"));
    CHECK_FALSE(result.stderr_text.contains("checksum"));
  }
}

TEST_CASE(
    "CLI reuses admitted encoder bytes and resumes their emitted session after source removal",
    "[core][cli][rfdetr][encoder_pretraining][gpu]") {
  namespace r = mmltk::backend::models::rfdetr;
  const auto evidence = r::testsupport::encoder_training_evidence();
  if (!evidence)
    SKIP("real scratch CLI requires explicit MMLTK_RFDETR_ENCODER_PRETRAINING_DIR");
  const ScopedTempDir root("cli-scratch");
  auto request = r::testsupport::encoder_training_request(root.path(), *evidence);
  const auto invoke = [&] {
    return run_successful_command({mmltk_cli_path(), "rfdetr", "train", "--request-json",
                                   r::encode_train_request_json(request)});
  };
  const auto fresh = invoke();
  INFO(fresh.output_text);
  const auto session = request.output_dir / "session.json";
  REQUIRE(fs::is_regular_file(session));
  fs::remove(request.encoder_weights_path);
  r::normalize_train_resume_request(request, session);
  request.output_dir = root / "resumed";
  request.epochs = 2;
  const auto resumed = invoke();
  INFO(resumed.output_text);
  REQUIRE(fs::is_regular_file(request.output_dir / "session.json"));
}
#endif
