#include "src/frameworks/reflection/reflected_declarations.h"
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
#include <catch2/generators/catch_generators.hpp>
#include <cuda_runtime_api.h>
#include "mmltk/frameworks/reflection/materializer.h"
#include "src/frameworks/reflection/reflected_descriptors.h"
#include "src/frameworks/reflection/cli_declarations.h"
#include "src/entrypoints/cli/tests/support/cli_path.h"
#include "src/test_support/subprocess_test_utils.hpp"
#include "src/test_support/filesystem_test_utils.hpp"
#include "src/backend/data/tests/test_fixture.h"
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/backend/imaging/explore/tests/explore_dataset_fixture.h"
#include <nlohmann/json.hpp>
#if defined(MMLTK_TEST_TORCH_RGB_RESIZE)
#include "src/backend/models/rfdetr/training/tests/encoder_training_fixture.h"
#endif
namespace {
thread_local bool g_count_cli_allocations = false;
thread_local std::size_t g_cli_allocation_count = 0U;
}  // namespace
[[gnu::noinline]] void* operator new(const std::size_t size) {
 if (g_count_cli_allocations) ++g_cli_allocation_count;
 if (void* const allocation = std::malloc(size == 0U ? 1U : size); allocation != nullptr) return allocation;
 throw std::bad_alloc();
}
[[gnu::noinline]] void* operator new[](const std::size_t size) {
 if (g_count_cli_allocations) ++g_cli_allocation_count;
 if (void* const allocation = std::malloc(size == 0U ? 1U : size); allocation != nullptr) return allocation;
 throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* const allocation) noexcept { std::free(allocation); }
[[gnu::noinline]] void operator delete[](void* const allocation) noexcept { std::free(allocation); }
[[gnu::noinline]] void operator delete(void* const allocation, std::size_t) noexcept { std::free(allocation); }
[[gnu::noinline]] void operator delete[](void* const allocation, std::size_t) noexcept { std::free(allocation); }
namespace {
using namespace mmltk::testsupport;
namespace fs = std::filesystem;
SubprocessResult run_successful_command(const std::vector<std::string>& command) {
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
 while (std::getline(stream, line)) { lines.push_back(line); }
 return lines;
}
fs::path locate_repo_wrapper_path() {
 auto find_repo_wrapper = [](fs::path current, const fs::path& cli_path) -> fs::path {
  for (int depth = 0; depth < 8; ++depth) {
   const fs::path candidate = current / "mmltk";
   std::error_code error;
   if (fs::is_regular_file(candidate, error) && !error && candidate != cli_path && fs::exists(current / "CMakeLists.txt") && fs::exists(current / "README.md")) { return candidate; }
   if (!current.has_parent_path() || current.parent_path() == current) { break; }
   current = current.parent_path();
  }
  return {};
 };
 const fs::path cli_path = mmltk_cli_path();
 if (const char* repo_root = std::getenv("MMLTK_REPO_ROOT"); repo_root != nullptr && repo_root[0] != '\0') {
  const fs::path wrapper = find_repo_wrapper(fs::path(repo_root), cli_path);
  if (!wrapper.empty()) { return wrapper; }
 }
 {
  const fs::path wrapper = find_repo_wrapper(fs::current_path(), cli_path);
  if (!wrapper.empty()) { return wrapper; }
 }
 {
  const fs::path wrapper = find_repo_wrapper(cli_path.parent_path(), cli_path);
  if (!wrapper.empty()) { return wrapper; }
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
           "        *\" wasm_ref=\"*) printf '/opt/mmltk/browser-app/mmltk_browser_app_bg.wasm\\n' ;;\n"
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
 fs::permissions(script_path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec, fs::perm_options::replace, error);
 REQUIRE((!error));
 return script_path;
}
std::string prepend_path_env(const fs::path& prefix_dir) {
 std::string value = prefix_dir.string();
 if (const char* current_path = std::getenv("PATH"); current_path != nullptr && current_path[0] != '\0') {
  value += ":";
  value += current_path;
 }
 return value;
}
void assert_contains_line(const std::vector<std::string>& lines, const std::string& expected) { REQUIRE((std::find(lines.begin(), lines.end(), expected) != lines.end())); }
void assert_contains_substring(const std::vector<std::string>& lines, const std::string& expected) {
 const auto match = std::find_if(lines.begin(), lines.end(), [&](const std::string& line) { return line.find(expected) != std::string::npos; });
 REQUIRE((match != lines.end()));
}
enum class ParserMode : std::uint8_t {
 Fast,
 FullTrace,
};
struct ParserNestedState {
 MMLTK_MINIMUM(int, 0) MMLTK_MAXIMUM(int, 10) int count = 0;
 bool operator==(const ParserNestedState&) const = default;
};
struct ParserRequest {
 ParserNestedState nested;
 MMLTK_MINIMUM(std::uint32_t, 1U) MMLTK_MAXIMUM(std::uint32_t, 4U) std::uint32_t unsigned_count = 1U;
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
using Inherited = mmltk::frameworks::reflection::CliScope<InheritedCliRequest>;
using InheritedBase = mmltk::frameworks::reflection::CliScope<InheritedCliRequest, InheritedCliBase>;
inline constexpr std::array kInheritedCliOptions{
 MMLTK_CLI_OPTION(InheritedBase, inherited_limit, "Inherited bounded scalar", "Inherited"),
 MMLTK_CLI_OPTION(Inherited, derived_ratio, "Derived bounded scalar", "Inherited"),
};
inline constexpr std::array kInheritedCliExclusions{
 mmltk::frameworks::reflection::unexposed<InheritedCliRequest, &InheritedCliRequest::boundary_owned>("the embedding boundary owns this value"),
};
static_assert((mmltk::frameworks::reflection::audit_descriptors(kInheritedCliOptions, kInheritedCliExclusions), true));
using Parser = mmltk::frameworks::reflection::CliScope<ParserRequest>;
using ParserNested = Parser::within<&ParserRequest::nested>;
static_assert(Parser::name<&ParserRequest::optional_path>() == "--optional-path");
inline constexpr std::array kParserOptions{
 MMLTK_CLI_OPTION(ParserNested, count, "Bounded scalar", "Values", "-c", {}, false, "MMLTK_REFLECTED_CLI_TEST_COUNT"),
 MMLTK_CLI_OPTION(Parser, unsigned_count, "Bounded unsigned scalar", "Values"),
 MMLTK_CLI_OPTION(Parser, ratio, "Bounded finite ratio", "Values"),
 MMLTK_CLI_OPTION(Parser, label, "Bounded text", "Values"),
 MMLTK_CLI_OPTION(Parser, enabled, "Boolean flag", "Values", {}, "--no-enabled"),
 MMLTK_CLI_NAMED(Parser, optional_path, "--path", "Optional path", "Values"),
 MMLTK_CLI_NAMED(Parser, values, "--value", "Repeatable value", "Values"),
 MMLTK_CLI_OPTION(Parser, mode, "Reflected enum", "Values"),
 mmltk::frameworks::reflection::positional<ParserRequest, Parser::path<&ParserRequest::positional>>("input", "Positional integer", true),
};
static_assert((mmltk::frameworks::reflection::audit_descriptors(kParserOptions), true));
static_assert(mmltk::frameworks::reflection::reflected_policies_are_valid<ParserRequest>());
static_assert(mmltk::frameworks::reflection::reflected_defaults_are_valid<ParserNestedState>());
static_assert(mmltk::frameworks::reflection::policy_of_member<&ParserRequest::ratio>().finite);
static_assert(mmltk::frameworks::reflection::policy_of_member<&ParserRequest::ratio>().minimum == 0.0L);
static_assert(mmltk::frameworks::reflection::policy_of_member<&ParserRequest::ratio>().maximum == 1.0L);
[[nodiscard]] auto parse_parser_request(const std::span<const std::string_view> arguments) { return mmltk::frameworks::reflection::parse<ParserRequest>(arguments, kParserOptions); }
void test_reflected_cli_inheritance_preserves_identity_order_exclusions_and_presence() {
 std::vector<std::string_view> declaration_order;
 mmltk::frameworks::reflection::visit_materialized_bases<InheritedCliRequest>(
  [&]<class Base>() { mmltk::frameworks::reflection::visit_materialized_members<Base>([&]<class Declaration>(const auto& fact) { declaration_order.push_back(fact.member_name); }); });
 mmltk::frameworks::reflection::visit_materialized_members<InheritedCliRequest>([&]<class Declaration>(const auto& fact) { declaration_order.push_back(fact.member_name); });
 REQUIRE(((declaration_order == std::vector<std::string_view>{"inherited_limit", "derived_ratio", "boundary_owned"})));
 REQUIRE((kInheritedCliOptions[0].name == "--inherited-limit"));
 REQUIRE((kInheritedCliOptions[1].name == "--derived-ratio"));
 constexpr auto inherited_identity = mmltk::frameworks::reflection::ReflectedMemberIdentity::from_path<InheritedCliRequest, &InheritedCliBase::inherited_limit>();
 constexpr auto derived_identity = mmltk::frameworks::reflection::ReflectedMemberIdentity::from_path<InheritedCliRequest, &InheritedCliRequest::derived_ratio>();
 constexpr auto inherited_index = mmltk::frameworks::reflection::unique_descriptor_index(kInheritedCliOptions, inherited_identity);
 constexpr auto derived_index = mmltk::frameworks::reflection::unique_descriptor_index(kInheritedCliOptions, derived_identity);
 REQUIRE((kInheritedCliOptions[0].terminal_member == inherited_identity));
 REQUIRE((kInheritedCliOptions[0].terminal_member.name() == "inherited_limit"));
 REQUIRE((kInheritedCliOptions[1].terminal_member == derived_identity));
 REQUIRE((kInheritedCliExclusions[0].identity == mmltk::frameworks::reflection::ReflectedMemberIdentity::from_path<InheritedCliRequest, &InheritedCliRequest::boundary_owned>()));
 const auto absent = mmltk::frameworks::reflection::parse<InheritedCliRequest>({}, kInheritedCliOptions);
 REQUIRE((absent));
 REQUIRE((absent->request.inherited_limit == 4));
 REQUIRE((absent->request.derived_ratio == 0.5));
 REQUIRE((!absent->presence.test(inherited_index)));
 REQUIRE((!absent->presence.test(derived_index)));
 const auto explicit_nondefault = mmltk::frameworks::reflection::parse<InheritedCliRequest>(std::array<std::string_view, 2U>{"--inherited-limit", "7"}, kInheritedCliOptions);
 REQUIRE((explicit_nondefault));
 REQUIRE((explicit_nondefault->request.inherited_limit == 7));
 REQUIRE((explicit_nondefault->presence.test(inherited_index)));
 REQUIRE((!explicit_nondefault->presence.test(derived_index)));
 const auto explicit_default = mmltk::frameworks::reflection::parse<InheritedCliRequest>(std::array<std::string_view, 2U>{"--inherited-limit", "4"}, kInheritedCliOptions);
 REQUIRE((explicit_default));
 REQUIRE((explicit_default->request.inherited_limit == 4));
 REQUIRE((explicit_default->presence.test(inherited_index)));
 REQUIRE((!explicit_default->presence.test(derived_index)));
}
void test_reflected_cli_policy_boundaries_and_diagnostics() {
 struct Case {
  std::array<std::string_view, 3U> arguments;
  bool accepted;
  mmltk::frameworks::reflection::ParseErrorCode error;
 };
 constexpr std::array cases{
  Case{{"--count", "0", "1"}, true, mmltk::frameworks::reflection::ParseErrorCode::InvalidValue},
  Case{{"--count", "10", "1"}, true, mmltk::frameworks::reflection::ParseErrorCode::InvalidValue},
  Case{{"--count", "-1", "1"}, false, mmltk::frameworks::reflection::ParseErrorCode::InvalidValue},
  Case{{"--count", "11", "1"}, false, mmltk::frameworks::reflection::ParseErrorCode::InvalidValue},
  Case{{"--count", "999999999999999999999", "1"}, false, mmltk::frameworks::reflection::ParseErrorCode::InvalidInteger},
 };
 for (const auto& test : cases) {
  const auto parsed = parse_parser_request(test.arguments);
  REQUIRE((parsed.has_value() == test.accepted));
  if (!test.accepted) REQUIRE((parsed.error().code == test.error));
 }
 struct PolicyCase {
  std::vector<std::string_view> arguments;
  bool accepted;
 };
 const std::string maximum_path(mmltk::frameworks::reflection::kMaximumPathBytes, 'x');
 const std::string oversized_path(mmltk::frameworks::reflection::kMaximumPathBytes + 1U, 'x');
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
 for (const auto& test : policy_cases) { CHECK(parse_parser_request(std::span<const std::string_view>{test.arguments}).has_value() == test.accepted); }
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
  DirectPolicyCase{"unsigned minimum", [](ParserRequest& value) { value.unsigned_count = 1U; }, true},
  DirectPolicyCase{"unsigned maximum", [](ParserRequest& value) { value.unsigned_count = 4U; }, true},
  DirectPolicyCase{"unsigned below", [](ParserRequest& value) { value.unsigned_count = 0U; }, false},
  DirectPolicyCase{"unsigned above", [](ParserRequest& value) { value.unsigned_count = 5U; }, false},
  DirectPolicyCase{"unsigned typed overflow", [](ParserRequest& value) { value.unsigned_count = std::numeric_limits<std::uint32_t>::max(); }, false},
  DirectPolicyCase{"float minimum", [](ParserRequest& value) { value.ratio = 0.0; }, true},
  DirectPolicyCase{"float maximum", [](ParserRequest& value) { value.ratio = 1.0; }, true},
  DirectPolicyCase{"float below", [](ParserRequest& value) { value.ratio = -0.0001; }, false},
  DirectPolicyCase{"float above", [](ParserRequest& value) { value.ratio = 1.0001; }, false},
  DirectPolicyCase{"float nonfinite", [](ParserRequest& value) { value.ratio = std::numeric_limits<double>::infinity(); }, false},
  DirectPolicyCase{"text maximum", [](ParserRequest& value) { value.label = "1234"; }, true},
  DirectPolicyCase{"text above", [](ParserRequest& value) { value.label = "12345"; }, false},
  DirectPolicyCase{"path maximum", [](ParserRequest& value) { value.optional_path = fs::path(std::string(mmltk::frameworks::reflection::kMaximumPathBytes, 'x')); }, true},
  DirectPolicyCase{"path above", [](ParserRequest& value) { value.optional_path = fs::path(std::string(mmltk::frameworks::reflection::kMaximumPathBytes + 1U, 'x')); }, false},
  DirectPolicyCase{"container maximum", [](ParserRequest& value) { value.values = {1, 2}; }, true},
  DirectPolicyCase{"container above", [](ParserRequest& value) { value.values = {1, 2, 3}; }, false},
 };
 for (const auto& test : direct_policy_cases) {
  ParserRequest direct{};
  test.mutate(direct);
  CAPTURE(test.name);
  CHECK(!mmltk::frameworks::reflection::validate_reflected_fields(direct).has_value() == test.accepted);
 }
 ParserRequest full{};
 full.values = {1, 2};
 const auto before = full;
 const auto& repeatable = kParserOptions[6U];
 const auto invalid_full = repeatable.assign(full, "invalid", false, repeatable.constraint);
 REQUIRE_FALSE(invalid_full);
 CHECK(invalid_full.error().code == mmltk::frameworks::reflection::ParseErrorCode::InvalidInteger);
 CHECK(std::string_view(invalid_full.error().what()) == "invalid integer");
 CHECK(full == before);
 const auto overflow_full = repeatable.assign(full, "3", false, repeatable.constraint);
 REQUIRE_FALSE(overflow_full);
 CHECK(std::string_view(overflow_full.error().what()) == "too many option values");
 CHECK(full == before);
 struct FixedRequest {
  std::inplace_vector<int, 1U> values{1};
 } fixed;
 namespace reflection = mmltk::frameworks::reflection;
 reflection::FieldConstraint fixed_policy{.has_minimum = true, .minimum = 0.0L, .maximum_items = 1U};
 for (const auto& [text, message] : std::array{
       std::pair{"invalid", "invalid integer"},
       std::pair{"-1", "value violates field policy"},
       std::pair{"2", "too many option values"},
      }) {
  const auto result = reflection::assign_accessed<FixedRequest, &FixedRequest::values>(fixed, text, false, fixed_policy);
  REQUIRE_FALSE(result);
  CHECK(std::string_view(result.error().what()) == message);
  CHECK(fixed.values.size() == 1U);
  CHECK(fixed.values.front() == 1);
 }
 fixed_policy.maximum_items = 0U;
 const auto capacity = reflection::assign_accessed<FixedRequest, &FixedRequest::values>(fixed, "2", false, fixed_policy);
 REQUIRE_FALSE(capacity);
 CHECK(std::string_view(capacity.error().what()) == "option capacity exceeded");
 CHECK(fixed.values.size() == 1U);
 CHECK(fixed.values.front() == 1);
 full.optional_path = "/tmp/existing";
 const auto& optional = kParserOptions[5U];
 REQUIRE(optional.assign(full, "", false, optional.constraint));
 CHECK_FALSE(full.optional_path.has_value());
 const auto unknown = parse_parser_request(std::array<std::string_view, 2U>{"--unknown", "1"});
 REQUIRE((!unknown && unknown.error().code == mmltk::frameworks::reflection::ParseErrorCode::UnknownOption));
 const auto duplicate = parse_parser_request(std::array<std::string_view, 5U>{"--count", "1", "--count", "2", "3"});
 REQUIRE((!duplicate && duplicate.error().code == mmltk::frameworks::reflection::ParseErrorCode::DuplicateOption));
 const auto missing_value = parse_parser_request(std::array<std::string_view, 1U>{"--count"});
 REQUIRE((!missing_value && missing_value.error().code == mmltk::frameworks::reflection::ParseErrorCode::MissingValue));
 const auto missing_positional = parse_parser_request(std::array<std::string_view, 2U>{"--count", "1"});
 REQUIRE((!missing_positional && missing_positional.error().code == mmltk::frameworks::reflection::ParseErrorCode::MissingRequired));
 const auto invalid_enum = parse_parser_request(std::array<std::string_view, 3U>{"--mode", "unknown", "1"});
 REQUIRE((!invalid_enum && invalid_enum.error().code == mmltk::frameworks::reflection::ParseErrorCode::InvalidValue));
 const auto nonfinite = mmltk::frameworks::reflection::parse_scalar<double>("nan");
 REQUIRE((!nonfinite && nonfinite.error().code == mmltk::frameworks::reflection::ParseErrorCode::InvalidFiniteNumber));
}
void test_reflected_cli_optional_repeatable_negation_positionals_environment_and_roundtrip() {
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
 REQUIRE((!parsed && parsed.error().code == mmltk::frameworks::reflection::ParseErrorCode::UnknownOption));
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
 mmltk::frameworks::reflection::emit(emitted, valid->request, kParserOptions);
 CHECK((
  emitted ==
  std::vector<std::string>{"--count", "7", "--unsigned-count", "1", "--ratio", "0.5", "--no-enabled", "--path", "/tmp/image.png", "--value", "4", "--value", "5", "--mode", "full-trace", "--", "-9"}));
 std::vector<std::string_view> emitted_views;
 emitted_views.reserve(emitted.size());
 for (const auto& token : emitted) emitted_views.emplace_back(token);
 const auto roundtrip = mmltk::frameworks::reflection::parse<ParserRequest>(emitted_views, kParserOptions);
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
 REQUIRE((!capacity && capacity.error().code == mmltk::frameworks::reflection::ParseErrorCode::InvalidValue));
 REQUIRE((::setenv("MMLTK_REFLECTED_CLI_TEST_COUNT", "6", 1) == 0));
 const auto environment = parse_parser_request(std::array<std::string_view, 1U>{"2"});
 const auto command_override = parse_parser_request(std::array<std::string_view, 3U>{"--count", "8", "2"});
 REQUIRE((::unsetenv("MMLTK_REFLECTED_CLI_TEST_COUNT") == 0));
 REQUIRE((environment && environment->request.nested.count == 6));
 REQUIRE((command_override && command_override->request.nested.count == 8));
 constexpr auto count_index = mmltk::frameworks::reflection::unique_descriptor_index(
  kParserOptions, mmltk::frameworks::reflection::ReflectedMemberIdentity::from_path<ParserRequest, &ParserRequest::nested, &ParserNestedState::count>());
 CHECK_FALSE(environment->presence.test(count_index));
 CHECK(command_override->presence.test(count_index));
 const auto empty_optional = parse_parser_request(std::array<std::string_view, 3U>{"--path=", "--", "1"});
 REQUIRE((empty_optional && !empty_optional->request.optional_path.has_value()));
 const std::string help = mmltk::frameworks::reflection::help("test [options]", "Descriptor help", kParserOptions);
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
void test_reflected_cli_scalar_success_has_no_parser_owned_allocation() {
 constexpr std::array<std::string_view, 6U> arguments{
  "--count",
  "4",
  "--enabled",
  "--mode",
  "fast",
  "1",
 };
 g_cli_allocation_count = 0U;
 g_count_cli_allocations = true;
 const auto parsed = parse_parser_request(arguments);
 g_count_cli_allocations = false;
 REQUIRE((parsed));
 REQUIRE((g_cli_allocation_count == 0U));
}
void test_subprocess_capture_keeps_stdout_and_stderr_separate() {
 const SubprocessResult result = run_subprocess_capture_output({
  "/bin/sh",
  "-c",
  "printf 'stdout-line\\n'; printf 'stderr-line\\n' >&2",
 });
 REQUIRE((result.exit_code == 0));
 REQUIRE((result.stdout_text == "stdout-line\n"));
 REQUIRE((result.stderr_text == "stderr-line\n"));
 REQUIRE((result.output_text.find("stdout-line\n") != std::string::npos));
 REQUIRE((result.output_text.find("stderr-line\n") != std::string::npos));
}
void test_rfdetr_info_forwards_explicit_logging_options() {
 const ScopedTempDir root("mmltk_rfdetr_info_logging");
 const auto missing = root.path() / "missing.onnx";
 const auto file = root.path() / "explicit.log";
 const auto directory = root.path() / "directory";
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
  {{}, {"--log-file=ignored.log", "--log-file", file.string(), "--log-level=debug", "--log-level", "info"}, file, true},
  {{}, {"--log-dir=ignored-directory", "--log-dir", directory.string(), "--log-level", "info"}, directory / "mmltk-rfdetr-onnx-info.log", true},
  {{}, {"--log-level=off", "--log-level=info", "--log-dir=" + directory.string()}, directory / "mmltk-rfdetr-onnx-info.log", true},
  {{"MMLTK_LOG_LEVEL=off"}, {"--log-level=info", "--log-level=", "--log-file=" + file.string()}, file, false},
 };
 for (const auto& entry : cases) {
  fs::remove(file);
  fs::remove_all(directory);
  std::vector<std::string> command{"env", "-u", "MMLTK_LOG_LEVEL", "-u", "MMLTK_LOG_FILE", "-u", "MMLTK_LOG_DIR"};
  command.insert(command.end(), entry.environment.begin(), entry.environment.end());
  command.push_back(mmltk_cli_path());
  command.insert(command.end(), entry.options.begin(), entry.options.end());
  command.insert(command.end(), {"rfdetr", "info", "--onnx", missing.string()});
  const auto result = run_subprocess_capture_output(command);
  INFO("exit status=" << result.exit_code << "\n" << result.output_text);
  CHECK(result.exit_code == 1);
  CHECK(result.stdout_text.empty());
  CHECK(result.stderr_text.find("mmltk rfdetr onnx info error:") != std::string::npos);
  CHECK(result.stderr_text.find("missing.onnx") != std::string::npos);
  CHECK(result.stderr_text.size() <= 1024U);
  CHECK(result.stderr_text.find("fatal: ", result.stderr_text.find("fatal: ") + 1U) == std::string::npos);
  if (!entry.enabled) {
   if (!entry.sink.empty()) CHECK_FALSE(fs::exists(entry.sink));
  } else {
   REQUIRE(fs::exists(entry.sink));
   const auto lines = read_text_lines(entry.sink);
   assert_contains_substring(lines, "[rfdetr.onnx_info]");
   assert_contains_substring(lines, "mmltk rfdetr onnx info error:");
   assert_contains_substring(lines, "missing.onnx");
  }
 }
}
void test_log_file_flag_creates_requested_log_file() {
 const ScopedTempDir directory{"mmltk-log-file-flag"};
 const fs::path& temp_dir = directory.path();
 const fs::path log_path = temp_dir / "explicit.log";
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "--log-file",
  log_path.string(),
  "--help",
 });
 // CLEANUP-IGNORE: Flag and environment logging scenarios independently check the created log and remove it before their distinct override cases.
 REQUIRE((result.exit_code == 0));
 REQUIRE((fs::exists(log_path)));
 fs::remove(log_path);
 for (const std::string level_source : {"MMLTK_LOG_LEVEL=off", "MMLTK_LOG_LEVEL=debug"}) {
  const SubprocessResult disabled = run_subprocess_capture_output({
   "env",
   level_source,
   mmltk_cli_path(),
   "--log-level=off",
   "--log-file",
   log_path.string(),
   "--help",
  });
  REQUIRE((disabled.exit_code == 0));
  REQUIRE((disabled.stderr_text.empty()));
  REQUIRE((!fs::exists(log_path)));
 }
}
void test_log_dir_flag_creates_default_log_file() {
 const ScopedTempDir directory{"mmltk-log-dir-flag"};
 const fs::path& temp_dir = directory.path();
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "--log-dir",
  temp_dir.string(),
  "--help",
 });
 // CLEANUP-IGNORE: The flag and default-log scenarios independently assert process success and the externally created log path.
 REQUIRE((result.exit_code == 0));
 REQUIRE((fs::exists(temp_dir / "mmltk.log")));
}
void test_env_log_file_creates_requested_log_file() {
 const ScopedTempDir directory{"mmltk-log-file-env"};
 const fs::path& temp_dir = directory.path();
 const fs::path log_path = temp_dir / "env.log";
 const SubprocessResult result = run_subprocess_capture_output({
  "env",
  "MMLTK_LOG_FILE=" + log_path.string(),
  mmltk_cli_path(),
  "--help",
 });
 // CLEANUP-IGNORE: Flag and environment logging scenarios independently check the created log and remove it before their distinct override cases.
 REQUIRE((result.exit_code == 0));
 REQUIRE((fs::exists(log_path)));
 fs::remove(log_path);
 for (const bool override_off : {false, true}) {
  std::vector<std::string> arguments{
   "env",
   "MMLTK_LOG_LEVEL=off",
   "MMLTK_LOG_FILE=" + log_path.string(),
   mmltk_cli_path(),
   "--help",
  };
  if (override_off) arguments.push_back("--log-level=info");
  const SubprocessResult overridden = run_subprocess_capture_output(arguments);
  REQUIRE((overridden.exit_code == 0));
  REQUIRE((fs::exists(log_path) == override_off));
 }
}
void test_env_log_dir_creates_default_log_file() {
 const ScopedTempDir directory{"mmltk-log-dir-env"};
 const fs::path& temp_dir = directory.path();
 const SubprocessResult result = run_subprocess_capture_output({
  "env",
  "MMLTK_LOG_DIR=" + temp_dir.string(),
  mmltk_cli_path(),
  "--help",
 });
 // CLEANUP-IGNORE: The flag and default-log scenarios independently assert process success and the externally created log path.
 REQUIRE((result.exit_code == 0));
 REQUIRE((fs::exists(temp_dir / "mmltk.log")));
}
void test_invalid_log_level_flag_reports_error_on_stderr() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "--log-level",
  "banana",
  "--help",
 });
 // CLEANUP-IGNORE: Independent flag and environment inputs require the same public invalid-log-level error.
 REQUIRE((result.exit_code == 1));
 REQUIRE((result.stderr_text.find("invalid MMLTK log level: banana") != std::string::npos));
}
void test_invalid_log_level_env_reports_error_on_stderr() {
 const SubprocessResult result = run_subprocess_capture_output({
  "env",
  "MMLTK_LOG_LEVEL=banana",
  mmltk_cli_path(),
  "--help",
 });
 // CLEANUP-IGNORE: Independent flag and environment inputs require the same public invalid-log-level error.
 REQUIRE((result.exit_code == 1));
 REQUIRE((result.stderr_text.find("invalid MMLTK log level: banana") != std::string::npos));
}
void prepare_fake_docker_state(const fs::path& temp_dir, const fs::path& state_dir) {
 std::error_code error;
 fs::create_directories(state_dir, error);
 REQUIRE((!error));
 write_fake_docker_script(temp_dir);
 const fs::path wrapper = locate_repo_wrapper_path();
 fs::create_directories(temp_dir / "tools");
 fs::create_symlink(wrapper.parent_path() / "build/tools/mmltk", temp_dir / "mmltk");
}
std::vector<std::string> capture_wrapper_logging_arguments(
 const fs::path& temp_dir, const fs::path& state_dir, const std::vector<std::string>& environment, const std::vector<std::string>& arguments) {
 fs::remove(state_dir / "exec_count.txt");
 fs::remove_all(temp_dir / ".mmltk-data");
 std::vector<std::string> command{
  "env",
  "-u",
  "MMLTK_LOG_LEVEL",
  "-u",
  "MMLTK_LOG_FILE",
  "-u",
  "MMLTK_LOG_DIR",
  "-u",
  "MMLTK_CACHE_ROOT",
  "-u",
  "MMLTK_RELEASE_STAGE_ROOT",
  "PATH=" + prepend_path_env(temp_dir / "bin"),
  "MMLTK_FAKE_DOCKER_STATE=" + state_dir.string(),
  "MMLTK_DOCKER_CONTAINER=host",
  "MMLTK_REPO_ROOT=" + temp_dir.string(),
  "MMLTK_IMAGE=fake-mmltk",
 };
 command.insert(command.end(), environment.begin(), environment.end());
 command.push_back((temp_dir / "mmltk").string());
 command.insert(command.end(), arguments.begin(), arguments.end());
 const SubprocessResult result = run_subprocess_capture_output(command);
 INFO("wrapper stdout:\n" << result.stdout_text << "\nwrapper stderr:\n" << result.stderr_text);
 REQUIRE((result.exit_code == 0));
 return read_text_lines(state_dir / "exec_1_args.txt");
}
void test_wrapper_env_logging_overrides_are_forwarded_to_docker_exec() {
 const ScopedTempDir directory{"mmltk-wrapper-log-env"};
 // CLEANUP-IGNORE: These temporary-directory and state-path bindings belong to independent wrapper environment, argument, and GUI-mount fixtures.
 const fs::path& temp_dir = directory.path();
 const fs::path state_dir = temp_dir / "state";
 const fs::path log_path = temp_dir / "wrapper.log";
 const fs::path log_dir = temp_dir / "logs";
 prepare_fake_docker_state(temp_dir, state_dir);
 const auto exec_args = capture_wrapper_logging_arguments(temp_dir, state_dir, {"MMLTK_LOG_LEVEL=debug", "MMLTK_LOG_FILE=" + log_path.string(), "MMLTK_LOG_DIR=" + log_dir.string()}, {"--help"});
 assert_contains_line(exec_args, "--env");
 assert_contains_line(exec_args, "MMLTK_LOG_LEVEL=debug");
 assert_contains_line(exec_args, "MMLTK_LOG_FILE=/host" + log_path.string());
 assert_contains_line(exec_args, "MMLTK_LOG_DIR=/host" + log_dir.string());
 assert_contains_line(exec_args, "/opt/mmltk/bin/mmltk");
 assert_contains_line(exec_args, "--help");
 REQUIRE((!fs::exists(temp_dir / ".mmltk-data/logs")));
 const std::string fallback = "MMLTK_LOG_DIR=/host" + (temp_dir / ".mmltk-data/logs").string();
 for (const std::string level : {"", "info", "off", "OFF"}) {
  const auto arguments = capture_wrapper_logging_arguments(temp_dir, state_dir, level.empty() ? std::vector<std::string>{} : std::vector<std::string>{"MMLTK_LOG_LEVEL=" + level}, {"--help"});
  REQUIRE(((std::find(arguments.begin(), arguments.end(), fallback) != arguments.end()) == (level == "info")));
  REQUIRE((fs::exists(temp_dir / ".mmltk-data/logs") == (level == "info")));
  if (level.empty()) {
   REQUIRE((std::none_of(arguments.begin(), arguments.end(), [](const auto& argument) { return argument.starts_with("MMLTK_LOG_"); })));
  } else {
   assert_contains_line(arguments, "MMLTK_LOG_LEVEL=" + level);
  }
 }
}
void test_wrapper_cli_logging_flags_are_forwarded_to_container_command() {
 const ScopedTempDir directory{"mmltk-wrapper-log-cli"};
 // CLEANUP-IGNORE: These temporary-directory and state-path bindings belong to independent wrapper environment, argument, and GUI-mount fixtures.
 const fs::path& temp_dir = directory.path();
 const fs::path state_dir = temp_dir / "state";
 const fs::path log_path = temp_dir / "explicit.log";
 const fs::path log_dir = temp_dir / "logdir";
 prepare_fake_docker_state(temp_dir, state_dir);
 const auto exec_args = capture_wrapper_logging_arguments(temp_dir, state_dir, {}, {"--log-level", "trace", "--log-file", log_path.string(), "--log-dir", log_dir.string(), "--help"});
 assert_contains_line(exec_args, "/opt/mmltk/bin/mmltk");
 assert_contains_line(exec_args, "--log-level");
 assert_contains_line(exec_args, "trace");
 assert_contains_line(exec_args, "--log-file");
 assert_contains_line(exec_args, "/host" + log_path.string());
 assert_contains_line(exec_args, "--log-dir");
 assert_contains_line(exec_args, "/host" + log_dir.string());
 assert_contains_line(exec_args, "--help");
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
 const std::string fallback = "MMLTK_LOG_DIR=/host" + (temp_dir / ".mmltk-data/logs").string();
 for (const auto& logging_case : cases) {
  const auto arguments = capture_wrapper_logging_arguments(temp_dir, state_dir, logging_case.environment, logging_case.arguments);
  REQUIRE(((std::find(arguments.begin(), arguments.end(), fallback) != arguments.end()) == logging_case.fallback));
  REQUIRE((fs::exists(temp_dir / ".mmltk-data/logs") == logging_case.fallback));
  if (logging_case.invalid_level) {
   REQUIRE((std::none_of(arguments.begin(), arguments.end(), [](const auto& argument) { return argument.starts_with("MMLTK_LOG_DIR="); })));
   for (const auto& entry : logging_case.environment) assert_contains_line(arguments, entry);
   REQUIRE((arguments.size() >= logging_case.arguments.size()));
   REQUIRE((std::equal(logging_case.arguments.rbegin(), logging_case.arguments.rend(), arguments.rbegin())));
  }
 }
}
void test_wrapper_gui_tmpfs_uses_target_uid_gid() {
 const ScopedTempDir directory{"mmltk-wrapper-gui-tmpfs"};
 // CLEANUP-IGNORE: These temporary-directory and state-path bindings belong to independent wrapper environment, argument, and GUI-mount fixtures.
 const fs::path& temp_dir = directory.path();
 const fs::path state_dir = temp_dir / "state";
 const fs::path runtime_dir = temp_dir / "runtime";
 const fs::path wayland_socket_path = runtime_dir / "wayland-0";
 std::error_code error;
 fs::create_directories(state_dir, error);
 REQUIRE((!error));
 fs::create_directories(runtime_dir, error);
 REQUIRE((!error));
 {
  std::ofstream stream(wayland_socket_path, std::ios::trunc);
  REQUIRE((stream.is_open()));
  stream << "fake-wayland-socket";
 }
 prepare_fake_docker_state(temp_dir, state_dir);
 const SubprocessResult result = run_subprocess_capture_output({
  "env",
  "PATH=" + prepend_path_env(temp_dir / "bin"),
  "MMLTK_FAKE_DOCKER_STATE=" + state_dir.string(),
  "MMLTK_DOCKER_CONTAINER=host",
  "MMLTK_REPO_ROOT=" + temp_dir.string(),
  "MMLTK_IMAGE=fake-mmltk",
  "MMLTK_USER=root",
  "WAYLAND_DISPLAY=wayland-0",
  "XDG_RUNTIME_DIR=" + runtime_dir.string(),
  (temp_dir / "mmltk").string(),
  "--prepare-gui-container",
 });
 INFO("wrapper stdout:\n" << result.stdout_text << "\nwrapper stderr:\n" << result.stderr_text);
 REQUIRE((result.exit_code == 0));
 const std::vector<std::string> run_args = read_text_lines(state_dir / "run_args.txt");
 const std::string expected_tmpfs = "/tmp/mmltk-gui-runtime:rw,mode=700,uid=" + std::to_string(::getuid()) + ",gid=" + std::to_string(::getgid());
 assert_contains_line(run_args, "--tmpfs");
 assert_contains_line(run_args, expected_tmpfs);
 assert_contains_substring(run_args, "com.mmltk.runtime=");
 assert_contains_substring(run_args, "tmpfs=" + expected_tmpfs);
}
}  // namespace
TEST_CASE("test_subprocess_capture_keeps_stdout_and_stderr_separate", "[core][cli][subprocess]") { test_subprocess_capture_keeps_stdout_and_stderr_separate(); }
TEST_CASE("CLI dataset export uses the shared class and annotation selection", "[core][cli][dataset_export]") {
 ScopedTempDir root{"cli-dataset-export"};
 const auto compiled = compile_explore_fixture(root.path(), "source", 3, {.source_width = 8, .source_height = 4, .compiled_width = 16, .compiled_height = 16}, {.export_objects = true}, true);
 const auto output = root.path() / "person-dataset";
 const std::vector<std::string> command{mmltk_cli_path(), "export-dataset", "--compiled", compiled.string(), "--output", output.string(), "--class", "pose", "--boxes", "--masks", "--workers", "2"};
 const auto result = run_subprocess_capture_output(command);
 INFO(result.stderr_text);
 REQUIRE(result.exit_code == 0);
 CHECK(result.stdout_text.find("Exported 1 images") != std::string::npos);
 const auto classes = nlohmann::json::parse(std::ifstream(output / "categories.json")).at("classes");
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
TEST_CASE("test_reflected_cli_inheritance_preserves_identity_order_exclusions_and_presence", "[core][cli][reflected][inheritance]") {
 test_reflected_cli_inheritance_preserves_identity_order_exclusions_and_presence();
}
TEST_CASE("test_reflected_cli_policy_boundaries_and_diagnostics", "[core][cli][reflected]") { test_reflected_cli_policy_boundaries_and_diagnostics(); }
TEST_CASE("test_reflected_cli_optional_repeatable_negation_positionals_environment_and_roundtrip", "[core][cli][reflected]") {
 test_reflected_cli_optional_repeatable_negation_positionals_environment_and_roundtrip();
}
TEST_CASE("test_reflected_cli_scalar_success_has_no_parser_owned_allocation", "[core][cli][reflected][allocation]") { test_reflected_cli_scalar_success_has_no_parser_owned_allocation(); }
TEST_CASE("test_log_file_flag_creates_requested_log_file", "[core][cli][logging]") { test_log_file_flag_creates_requested_log_file(); }
TEST_CASE("test_log_dir_flag_creates_default_log_file", "[core][cli][logging]") { test_log_dir_flag_creates_default_log_file(); }
TEST_CASE("test_env_log_file_creates_requested_log_file", "[core][cli][logging]") { test_env_log_file_creates_requested_log_file(); }
TEST_CASE("test_env_log_dir_creates_default_log_file", "[core][cli][logging]") { test_env_log_dir_creates_default_log_file(); }
TEST_CASE("test_invalid_log_level_flag_reports_error_on_stderr", "[core][cli][logging]") { test_invalid_log_level_flag_reports_error_on_stderr(); }
TEST_CASE("test_invalid_log_level_env_reports_error_on_stderr", "[core][cli][logging]") { test_invalid_log_level_env_reports_error_on_stderr(); }
TEST_CASE("test_wrapper_env_logging_overrides_are_forwarded_to_docker_exec", "[core][cli][logging][wrapper]") { test_wrapper_env_logging_overrides_are_forwarded_to_docker_exec(); }
TEST_CASE("test_wrapper_cli_logging_flags_are_forwarded_to_container_command", "[core][cli][logging][wrapper]") { test_wrapper_cli_logging_flags_are_forwarded_to_container_command(); }
TEST_CASE("test_wrapper_gui_tmpfs_uses_target_uid_gid", "[core][cli][wrapper][gui]") { test_wrapper_gui_tmpfs_uses_target_uid_gid(); }
TEST_CASE("wrapper exec preserves the container program and forwards translated arguments", "[core][cli][wrapper][container_exec]") {
 const ScopedTempDir root{"mmltk-wrapper-exec"};
 const auto state = root.path() / "state";
 prepare_fake_docker_state(root.path(), state);
 const auto script = root.path() / "merge.py";
 std::ofstream(script) << "pass\n";
 const auto arguments = capture_wrapper_logging_arguments(root.path(), state, {}, {"--exec", "/usr/bin/python3", script.string(), "--build", "literal argument"});
 REQUIRE(std::find(arguments.begin(), arguments.end(), "/opt/mmltk/bin/mmltk") == arguments.end());
 const std::vector<std::string> expected{"/usr/bin/python3", "/host" + script.string(), "--build", "literal argument"};
 REQUIRE(arguments.size() >= expected.size());
 CHECK(std::equal(expected.rbegin(), expected.rend(), arguments.rbegin()));
}
TEST_CASE("negative reflected flags preserve canonical defaults and round trip polarity", "[cli][reflection]") {
 namespace reflection = mmltk::frameworks::reflection;
 constexpr std::array descriptors{reflection::negative_flag<ParserRequest, &ParserRequest::enabled>("--disable", "Disable the canonical boolean")};
 for (const bool enabled : {false, true}) {
  ParserRequest request{};
  request.enabled = enabled;
  std::vector<std::string> emitted;
  reflection::emit(emitted, request, descriptors);
  CHECK(emitted.size() == (enabled ? 0U : 1U));
  std::vector<std::string_view> arguments{emitted.begin(), emitted.end()};
  const auto parsed = reflection::parse<ParserRequest>(arguments, descriptors);
  REQUIRE(parsed);
  CHECK(parsed->request.enabled == enabled);
 }
 const std::array<std::string_view, 1> false_flag{"--disable=false"};
 const auto parsed = reflection::parse<ParserRequest>(false_flag, descriptors);
 REQUIRE(parsed);
 CHECK(parsed->request.enabled);
}
TEST_CASE("test_rfdetr_info_forwards_explicit_logging_options", "[core][cli][logging][rfdetr]") { test_rfdetr_info_forwards_explicit_logging_options(); }
TEST_CASE("RF-DETR help exposes independent augmentation and compiler resampling controls", "[core][cli][rfdetr][perceptual]") {
 for (const auto command : {"train", "compile"}) {
  const auto result = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", command, "--help"});
  REQUIRE(result.exit_code == 0);
  if (std::string_view(command) == "train") {
   CHECK(result.stdout_text.find("--gpu-augment") != std::string::npos);
   CHECK(result.stdout_text.find("--aug-perceptual-downscale") != std::string::npos);
  } else {
   CHECK(result.stdout_text.find("--perceptual-downscale") != std::string::npos);
   CHECK(result.stdout_text.find("--resize-mode") != std::string::npos);
   CHECK(result.stdout_text.find("--resize-method") != std::string::npos);
  }
 }
}
TEST_CASE("CLI resize method admission covers prediction recompile and both compile surfaces", "[core][cli][rfdetr][torch_resize]") {
 for (const auto& prefix : std::vector<std::vector<std::string>>{{"compile"}, {"rfdetr", "compile"}, {"rfdetr", "predict"}, {"rfdetr", "validate"}}) {
#if !defined(MMLTK_TEST_TORCH_RGB_RESIZE)
  if (prefix.front() == "rfdetr") continue;
#endif
  std::vector<std::string> command{mmltk_cli_path()};
  command.insert(command.end(), prefix.begin(), prefix.end());
  command.push_back("--help");
  const auto help = run_subprocess_capture_output(command);
  REQUIRE(help.exit_code == 0);
  CHECK(help.stdout_text.find("--resize-method") != std::string::npos);
  command.pop_back();
  command.insert(command.end(), {"--resize-method", "not-a-resize-method"});
  const auto invalid = run_subprocess_capture_output(command);
  CHECK(invalid.exit_code != 0);
  CHECK(invalid.stderr_text.find("resize-method") != std::string::npos);
 }
}
TEST_CASE("CLI fatal boundaries remain visible with logging off or unavailable", "[core][cli][logging]") {
 const ScopedTempDir root{"mmltk-cli-fatal"};
 const std::vector<std::vector<std::string>> cases{
  {"--log-level=off", "unknown-command"}, {"--log-level=off", "rfdetr", "unknown-command"}, {"--log-level=off", "rfdetr", "train", "--unknown-option"},
  {"--log-level=info", "--log-file=" + root.path().string(), "--help"}
 };
 for (const auto& arguments : cases) {
  std::vector<std::string> command{"env", "-u", "MMLTK_LOG_LEVEL", "-u", "MMLTK_LOG_FILE", "-u", "MMLTK_LOG_DIR", mmltk_cli_path()};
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
 const auto log = root.path() / "fatal.log";
 const auto result = run_subprocess_capture_output({mmltk_cli_path(), "--log-level=info", "--log-file=" + log.string(), "rfdetr", "train", "--unknown-option"});
 CHECK(result.exit_code == 1);
 CHECK(result.stderr_text.find("fatal: ") != std::string::npos);
 CHECK(result.stderr_text.find("fatal: ", result.stderr_text.find("fatal: ") + 1U) == std::string::npos);
 assert_contains_substring(read_text_lines(log), "[rfdetr.cli]");
}
TEST_CASE("CLI compilation persists default and explicit resize geometry", "[core][cli][rfdetr][data][torch_resize]") {
 namespace data = mmltk::backend::data;
 using mmltk::backend::imaging::resample::ImageResizeMode;
 const auto method = GENERATE("Native", "TorchBilinear", "TorchBilinearAntialias");
 const ScopedTempDir root{"mmltk-cli-resize"};
 data::testsupport::create_synthetic_dataset({root.path().string(), "train", 64, 32, 1, 1, 0, true});
 fs::copy(root.path() / "dataset/train", root.path() / "dataset/val", fs::copy_options::recursive);
 for (const bool rfdetr : {false, true}) {
#if !defined(MMLTK_TEST_TORCH_RGB_RESIZE)
  if (rfdetr) continue;
#endif
  for (const bool letterbox : {false, true}) {
   const auto output = root.path() / (std::string(rfdetr ? "rfdetr" : "generic") + (letterbox ? "-letterbox" : "-default"));
   std::vector<std::string> command{mmltk_cli_path()};
   if (rfdetr) command.emplace_back("rfdetr");
   command.insert(command.end(), {"compile", "--source-dir", (root.path() / "dataset").string(), "--output-dir", output.string(), "--workers", "1", "--gpu=0"});
   if (rfdetr)
    command.insert(command.end(), {"--resolution", "32"});
   else
    command.insert(command.end(), {"--split", "train", "--width", "32", "--height", "32"});
   if (letterbox) command.insert(command.end(), {"--resize-mode", "Letterbox"});
   if (std::string_view(method) != "Native") command.insert(command.end(), {"--resize-method", method});
   const auto result = run_subprocess_capture_output(command);
   INFO(result.output_text);
#if !defined(MMLTK_TEST_TORCH_RGB_RESIZE)
   if (std::string_view(method) != "Native") {
    CHECK(result.exit_code != 0);
    CHECK(result.stderr_text.find("Torch RGB resampling requires a build with the pinned Torch payload") != std::string::npos);
    continue;
   }
#endif
   REQUIRE(result.exit_code == 0);
   for (const auto* split : {"train", "val"}) {
    if (!rfdetr && std::string_view(split) == "val") continue;
    const auto compiled = data::CompiledDataset::open(output / (std::string(split) + ".bin"));
    CHECK(compiled.header().resize_mode == (letterbox ? ImageResizeMode::Letterbox : ImageResizeMode::Stretch));
    const auto geometry = compiled.geometry(0U);
    CHECK(geometry.resized_width == 32U);
    CHECK(geometry.resized_height == (letterbox ? 16U : 32U));
    CHECK(geometry.offset_y == (letterbox ? 8U : 0U));
   }
  }
 }
}
TEST_CASE("Compile and migration distinguish physical tensor shards from logical splits", "[core][cli][dma_format]") {
 namespace data = mmltk::backend::data;
 const ScopedTempDir root{"mmltk-cli-tensor"};
 const data::testsupport::FixtureSpec spec{.root_dir = (root.path() / "source").string(), .num_images = 3, .background_images = 1};
 data::testsupport::create_compiled_fixture(spec, false);
 const auto volume = root.path() / "volume";
 fs::create_directory(volume);
 for (const bool migrate : {false, true}) {
  const auto target = root.path() / (migrate ? "copy" : "compiled");
  std::vector<std::string> command{
   mmltk_cli_path(), migrate ? "migrate" : "compile", "--source-dir", migrate ? data::testsupport::compiled_dir(spec) : data::testsupport::dataset_dir(spec), "--output-dir", target.string(),
   "--format", "Tensor13", "--backend", "File", "--shards", "1", "--shard-destination", volume.string()
  };
  if (!migrate) command.insert(command.end(), {"--split", "train", "--width", "65", "--workers", "1"});
  const auto result = run_successful_command(command);
  INFO(result.output_text);
  if (migrate) CHECK(result.stdout_text.contains("Published 3 images in 3 slots"));
  const auto path = target / "train.bin";
  REQUIRE(data::CompiledDataset::open(path).header().version == data::kTensorVersion);
  const auto info = run_subprocess_capture_output({mmltk_cli_path(), "info", "--compiled", path.string()});
  REQUIRE(info.exit_code == 0);
  CHECK(info.stdout_text.find("Tensor v13") != std::string::npos);
  auto duplicate = command;
  duplicate.insert(duplicate.begin() + 1, {"--log-level=info"});
  duplicate.insert(duplicate.end(), {"--shard-destination=" + volume.string()});
  REQUIRE(run_subprocess_capture_output(duplicate).exit_code != 0);
  command.insert(command.end(), {"--byte-budget", "1"});
  REQUIRE(run_subprocess_capture_output(command).exit_code != 0);
  REQUIRE(data::CompiledDataset::open(path).eligible_count() == 3);
 }
 REQUIRE(data::CompiledDataset::open(data::testsupport::compiled_bin_path(spec)).header().version == data::FORMAT_VERSION);
}
TEST_CASE("generic compile uses square width fallback and preserves explicit height", "[core][cli][data]") {
 namespace data = mmltk::backend::data;
 const ScopedTempDir root{"mmltk-cli-dimensions"};
 data::testsupport::create_synthetic_dataset({root.path().string(), "train", 64, 32, 1, 1, 0, true});
 for (const bool explicit_height : {false, true}) {
  const auto output = root.path() / (explicit_height ? "rectangle" : "square");
  std::vector<std::string> command{
   mmltk_cli_path(), "compile", "--source-dir", (root.path() / "dataset").string(), "--output-dir", output.string(), "--split", "train", "--width", "32", "--workers", "1"
  };
  if (explicit_height) command.insert(command.end(), {"--height", "16"});
  const auto result = run_successful_command(command);
  INFO(result.output_text);
  const auto compiled = data::CompiledDataset::open(output / "train.bin");
  CHECK(compiled.header().image_width == 32U);
  CHECK(compiled.header().image_height == (explicit_height ? 16U : 32U));
  CHECK(compiled.geometry(0U).resized_width == 32U);
  CHECK(compiled.geometry(0U).resized_height == (explicit_height ? 16U : 32U));
 }
}
TEST_CASE("CLI benchmark uses the selected GPU and rejects unavailable devices", "[core][cli][data][gpu]") {
 namespace fixtures = mmltk::backend::data::testsupport;
 const ScopedTempDir root{"mmltk-cli-gpu"};
 const fixtures::FixtureSpec fixture{.root_dir = root.path().string(), .width = 16, .height = 16, .num_images = 1, .background_images = 0};
 fixtures::create_synthetic_dataset(fixture);
 fixtures::compile_existing_fixture(fixture);
 int count = 0;
 REQUIRE(cudaGetDeviceCount(&count) == cudaSuccess);
 REQUIRE(count > 0);
 for (int device = 0; device <= count; ++device) {
  const auto result =
   run_subprocess_capture_output({mmltk_cli_path(), "bench", "--compiled", fixtures::compiled_bin_path(fixture), "--batch-size", "1", "--epochs", "1", "--gpu", std::to_string(device)});
  INFO(result.output_text);
  if (device == count) {
   CHECK(result.exit_code != 0);
   CHECK(result.stderr_text.find("resolve actual CUDA-visible device") != std::string::npos);
  } else {
   CHECK(result.exit_code == 0);
   CHECK(result.stdout_text.find("gpu=" + std::to_string(device)) != std::string::npos);
   CHECK(result.stdout_text.find("Epoch 0: 1 images") != std::string::npos);
   CHECK(result.stdout_text.find("requested=Auto actual=H2d") != std::string::npos);
   CHECK(result.stdout_text.find("final_output_bytes=3072") != std::string::npos);
  }
 }
}
TEST_CASE("CLI compiled benchmark rejects strict DMA on legacy data before consumer work", "[core][cli][data][gpu]") {
 namespace fixtures = mmltk::backend::data::testsupport;
 const ScopedTempDir root{"cli-bench-selection"};
 const fixtures::FixtureSpec fixture{.root_dir = root.path().string(), .width = 16, .height = 16, .num_images = 1, .background_images = 0};
 fixtures::create_compiled_fixture(fixture, false);
 const auto bench = [&](std::string option) { return run_subprocess_capture_output({mmltk_cli_path(), "bench", "--compiled", fixtures::compiled_bin_path(fixture), "--epochs=1", std::move(option)}); };
 const auto strict = bench("--source-transfer=DmaRequired");
 CHECK(strict.exit_code != 0);
 CHECK(strict.stderr_text.find("required disk DMA unavailable") != std::string::npos);
 CHECK(strict.stdout_text.find("Epoch 0") == std::string::npos);
 for (const char* spelling : {"--gdrcopy=false", "--source-transfer=H2d"}) {
  const auto comparison = bench(spelling);
  CHECK(comparison.exit_code == 0);
  CHECK(comparison.stdout_text.find("requested=H2d actual=H2d") != std::string::npos);
 }
}
TEST_CASE("CLI compiled benchmark reports observed physical ingress", "[core][cli][dma_consumers]") {
 namespace fixtures = mmltk::backend::data::testsupport;
 const ScopedTempDir root{"cli-bench-physical"};
 const fixtures::FixtureSpec fixture{.root_dir = root.path().string(), .width = 64, .height = 64, .num_images = 12, .background_images = 2};
 fixtures::create_compiled_fixture(fixture, false);
 const auto check = [&](bool raw) {
  fixtures::PhysicalTargets targets(raw, root.path());
  const auto path = targets.publish(fixtures::compiled_bin_path(fixture), root.path() / "published");
  const auto source = mmltk::backend::data::CompiledDataset::open(path);
  auto& pool = fixtures::qualified_dma_pool(source);
  for (const char* choice : {"H2d", "DmaRequired", "Auto"}) {
   const auto run = run_subprocess_capture_output(
    {mmltk_cli_path(), "bench", "--compiled", path.string(), "--epochs=1", "--batch-size=3", "--gpu=" + std::to_string(pool.context().device()), std::string("--source-transfer=") + choice});
   INFO(run.output_text);
   REQUIRE(run.exit_code == 0);
   REQUIRE(run.stdout_text.contains("Epoch 0: 12 images"));
   if (std::string_view(choice) == "H2d")
    CHECK(run.stdout_text.contains("source_route=H2d cumulative_host_bytes=589824"));
   else {
    CHECK(run.stdout_text.contains(raw ? "source_route=raw cumulative_host_bytes=0" : "source_route=file cumulative_host_bytes=0"));
    CHECK_FALSE(run.stdout_text.contains("physical_requests=0 "));
   }
  }
 };
 SECTION("authorized file") { check(false); }
 SECTION("enrolled raw") { check(true); }
}
TEST_CASE("CLI migration defaults to the verified physical file profile and refuses changed volumes", "[core][cli][dma_file]") {
 namespace data = mmltk::backend::data;
 const ScopedTempDir root{"cli-profile"};
 const data::testsupport::PhysicalTargets targets(false, root.path());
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
 const data::testsupport::FixtureSpec fixture{.root_dir = (root.path() / "source").string(), .num_images = 8, .background_images = 1};
 data::testsupport::create_compiled_fixture(fixture, false);
 const auto local = root.path() / "layout.json";
 const auto published = root.path() / "compiled";
 const std::vector<std::string> migrate{
  "env", "MMLTK_DMA_STORAGE_LAYOUT=" + local.string(), mmltk_cli_path(), "migrate", "--source-dir", data::testsupport::compiled_dir(fixture), "--output-dir", published.string(), "--byte-budget",
  std::to_string(targets.layout.byte_budget)
 };
 std::ofstream(local) << profile;
 run_successful_command(migrate);
 const auto object = data::tensor::Object::open(published / "train.bin");
 const auto& manifest = object->manifest();
 REQUIRE(manifest.members.size() == disks.size());
 for (std::size_t i = 0; i < disks.size(); ++i) {
  CHECK(manifest.paths.at(i).parent_path() == targets.layout.destinations[i]);
  CHECK(data::tensor::uuid_text(manifest.members[i].filesystem) == disks[i].at("filesystem_uuid").get<std::string>());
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
  const auto result = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", "--gpu=1", option, std::string_view(option) == "--device-ids" ? "0,1" : "{}"});
  INFO(result.output_text);
  CHECK(result.exit_code != 0);
  CHECK(result.stderr_text.find(std::string_view(option) == "--device-ids" ? "accepts only one of" : "mutually exclusive") != std::string::npos);
 }
}
TEST_CASE("CLI training distinguishes physical selection and paired worker order", "[core][cli][dma_distributed]") {
 const auto result = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", "--device-ids=0,1", "--worker-devices=0,1,0,1", "--transport=CudaStore"});
 INFO(result.output_text);
 CHECK(result.exit_code != 0);
 CHECK(result.stderr_text.contains("worker devices"));
}
TEST_CASE("CLI rejects invalid resize modes through ordinary option parsing", "[core][cli][rfdetr][data]") {
 for (auto command : std::vector<std::vector<std::string>>{{"compile"}, {"rfdetr", "compile"}, {"rfdetr", "validate"}}) {
  command.insert(command.begin(), mmltk_cli_path());
  command.insert(command.end(), {"--resize-mode", "InvalidResizeMode"});
  const auto result = run_subprocess_capture_output(command);
  CHECK(result.exit_code != 0);
  CHECK(result.output_text.find("resize-mode") != std::string::npos);
  CHECK(result.output_text.find("invalid enum value") != std::string::npos);
 }
}
TEST_CASE("CLI logging admission precedes root and RF-DETR help and dispatch", "[core][cli][logging]") {
 for (const std::vector<std::string>& arguments : std::vector<std::vector<std::string>>{{"--help"}, {"rfdetr", "--help"}, {"rfdetr", "info", "--help"}, {"unknown-command"}}) {
  for (const bool environment : {false, true}) {
   std::vector<std::string> command{"env", "-u", "MMLTK_LOG_LEVEL", "-u", "MMLTK_LOG_FILE", "-u", "MMLTK_LOG_DIR"};
   if (environment) command.emplace_back("MMLTK_LOG_LEVEL=banana");
   command.push_back(mmltk_cli_path());
   command.emplace_back(environment ? "--log-level=off" : "--log-level=banana");
   // CLEANUP-IGNORE: Distinct CLI admission failures append different argument sets and independently require rejection before checking their own diagnostics.
   command.insert(command.end(), arguments.begin(), arguments.end());
   const auto result = run_subprocess_capture_output(command);
   CHECK(result.exit_code == 1);
   CHECK(result.stdout_text.empty());
   CHECK(result.stderr_text.find("invalid MMLTK log level: banana") != std::string::npos);
   CHECK(result.stderr_text.find("fatal: ", result.stderr_text.find("fatal: ") + 1U) == std::string::npos);
  }
 }
}
TEST_CASE("CLI prediction source finalization preserves empty and conflicting source rejection", "[core][cli][rfdetr]") {
 const ScopedTempDir root{"mmltk-cli-predict-sources"};
 const auto image = (root.path() / "子目录" / "image café.png").string();
 const std::vector<std::vector<std::string>> sources{
  {},
  {"--compiled", (root.path() / "dataset.bin").string(), "--image", image, "--image=" + image},
 };
 for (const auto& source : sources) {
  std::vector<std::string> command{mmltk_cli_path(), "--log-level=off", "rfdetr", "predict", "--onnx", (root.path() / "model.onnx").string(), "--output", (root.path() / "result.json").string()};
  // CLEANUP-IGNORE: Distinct CLI admission failures append different argument sets and independently require rejection before checking their own diagnostics.
  command.insert(command.end(), source.begin(), source.end());
  const auto result = run_subprocess_capture_output(command);
  CHECK(result.exit_code == 1);
  CHECK(result.stderr_text.find("rfdetr predict requires exactly one source") != std::string::npos);
  CHECK_FALSE(fs::exists(root.path() / "result.json"));
 }
}
TEST_CASE("scoped CLI spellings aliases booleans and emission gates retain factory semantics", "[core][cli][reflected]") {
 namespace reflection = mmltk::frameworks::reflection;
 const auto alias = parse_parser_request(std::array<std::string_view, 4>{"-c", "4", "--enabled=false", "1"});
 REQUIRE(alias);
 CHECK(alias->request.nested.count == 4);
 CHECK_FALSE(alias->request.enabled);
 const auto inverted = parse_parser_request(std::array<std::string_view, 2>{"--no-enabled=false", "1"});
 REQUIRE(inverted);
 CHECK(inverted->request.enabled);
 constexpr auto plain = MMLTK_CLI_OPTION(Parser, enabled, "Boolean");
 CHECK(plain.name == "--enabled");
 CHECK(plain.negated_name.empty());
 constexpr std::array gated{reflection::option<ParserRequest, Parser::path<&ParserRequest::label>, +[](const ParserRequest& request) noexcept { return request.enabled; }>("--label", "Text")};
 ParserRequest request;
 request.label = "text";
 request.enabled = false;
 std::vector<std::string> emitted;
 reflection::emit(emitted, request, gated);
 CHECK(emitted.empty());
 request.enabled = true;
 reflection::emit(emitted, request, gated);
 CHECK((emitted == std::vector<std::string>{"--label", "text"}));
}
TEST_CASE("scoped required options accept environment defaults and enforce presence capacity", "[core][cli][reflected]") {
 namespace reflection = mmltk::frameworks::reflection;
 constexpr std::array required{MMLTK_CLI_NAMED(ParserNested, count, "--required", "Required count", "Values", "-r", {}, true, "MMLTK_CLI_TEST_REQUIRED")};
 REQUIRE(::unsetenv("MMLTK_CLI_TEST_REQUIRED") == 0);
 const auto missing = reflection::parse<ParserRequest>({}, required);
 REQUIRE_FALSE(missing);
 CHECK(missing.error().code == reflection::ParseErrorCode::MissingRequired);
 REQUIRE(::setenv("MMLTK_CLI_TEST_REQUIRED", "5", 1) == 0);
 const auto environment = reflection::parse<ParserRequest>({}, required);
 const auto override = reflection::parse<ParserRequest>(std::array<std::string_view, 2>{"-r", "3"}, required);
 REQUIRE(::unsetenv("MMLTK_CLI_TEST_REQUIRED") == 0);
 REQUIRE(environment);
 REQUIRE(override);
 CHECK(environment->request.nested.count == 5);
 CHECK_FALSE(environment->presence.test(0U));
 CHECK(override->request.nested.count == 3);
 CHECK(override->presence.test(0U));
 static_assert(reflection::kMaximumCommandOptions == 128U);
 reflection::PresenceSet presence;
 presence.set(127U);
 CHECK(presence.test(127U));
 std::array<reflection::OptionDescriptor<ParserRequest>, 129U> excessive{};
 const auto rejected = reflection::parse<ParserRequest>({}, excessive);
 REQUIRE_FALSE(rejected);
 CHECK(rejected.error().code == reflection::ParseErrorCode::InvalidValue);
 CHECK(std::string_view(rejected.error().what()) == "command descriptor capacity exceeded");
}
#if defined(MMLTK_TEST_TORCH_RGB_RESIZE)
TEST_CASE("Train CLI exposes inference-only validation", "[core][cli][rfdetr]") {
 const auto help = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", "--help"});
 REQUIRE(help.exit_code == 0);
 for (const auto* flag : {"--validation-loss", "--no-validation-loss"}) {
  CHECK(help.stdout_text.find(flag) == std::string::npos);
  const auto removed = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", flag});
  CHECK(removed.exit_code != 0);
  CHECK(removed.stderr_text.find("unknown option") != std::string::npos);
 }
}
TEST_CASE("CLI rejects ambiguous scratch sources before acquisition", "[core][cli][rfdetr][encoder_pretraining]") {
 for (const auto& extra : std::vector<std::vector<std::string>>{
       {"--preset", "unknown"}, {"--preset", "rf-detr-atto", "--weights", "/missing/detector.pt"}, {"--preset", "rf-detr-atto", "--resume", "/missing/session.json"},
       {"--preset", "rf-detr-atto", "--class-layout", "/missing/classes.json"}
      }) {
  std::vector<std::string> arguments{mmltk_cli_path(), "rfdetr", "train", "--from-scratch", "--train-compiled", "train.bin", "--val-compiled", "val.bin", "--output-dir", "output"};
  // CLEANUP-OFF: Existing vector and subprocess APIs serve independent CLI admission and fatal-reporting cases.
  arguments.insert(arguments.end(), extra.begin(), extra.end());
  const auto result = run_subprocess_capture_output(arguments);
  // CLEANUP-ON
  CHECK(result.exit_code != 0);
  CHECK(result.stderr_text.find("fatal:") != std::string::npos);
  CHECK(result.stderr_text.find("from-scratch") != std::string::npos);
  CHECK(result.stderr_text.find("checksum") == std::string::npos);
 }
}
TEST_CASE("CLI reuses admitted encoder bytes and resumes their emitted session after source removal", "[core][cli][rfdetr][encoder_pretraining][gpu]") {
 namespace r = mmltk::backend::models::rfdetr;
 const auto evidence = r::testsupport::encoder_training_evidence();
 if (!evidence) SKIP("real scratch CLI requires explicit MMLTK_RFDETR_ENCODER_PRETRAINING_DIR");
 const ScopedTempDir root("cli-scratch");
 auto request = r::testsupport::encoder_training_request(root.path(), *evidence);
 const auto invoke = [&] { return run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", "--request-json", r::encode_train_request_json(request)}); };
 const auto fresh = invoke();
 INFO(fresh.output_text);
 REQUIRE(fresh.exit_code == 0);
 const auto session = request.output_dir / "session.json";
 REQUIRE(fs::is_regular_file(session));
 fs::remove(request.encoder_weights_path);
 r::normalize_train_resume_request(request, session);
 request.output_dir = root.path() / "resumed";
 request.epochs = 2;
 const auto resumed = invoke();
 INFO(resumed.output_text);
 REQUIRE(resumed.exit_code == 0);
 REQUIRE(fs::is_regular_file(request.output_dir / "session.json"));
}
#endif
