module;
#include "common/system/cpu_affinity.h"
#include "cleanup_profile.h"
// Native cleanup and raw declaration evidence.
#include <cerrno>
#include <cstdlib>
#include <unistd.h>
/// Produce inventory-backed duplication reports and detailed evidence for source review.
export module mmltk.tools.generate_cleanup_json;
import std;
import mmltk.tools.cpp_time;
import mmltk.tools.cpp_support;
import mmltk.tools.cpp_text;
import mmltk.tools.cleanup.cpd_patterns;
import mmltk.tools.cleanup.declaration_patterns;
import mmltk.tools.cleanup.review_patterns;
import mmltk.tools.cpp_locale;
import mmltk.tools.cpp_digest;
export {
  namespace mmltk::tools::cleanup {
  /// Carry source inventories, detector output and normalized cleanup findings.
  using Json = mmltk::tools::json;
  /// Read source contents for a repository path on demand.
  using SourceReader = std::function<std::string(const std::string&)>;
  /// Test inventory paths using the caller’s availability check.
  using PathAvailable = std::function<bool(const std::string&)>;
  /// Supply UTC report timestamps with millisecond precision.
  using Clock = std::function<std::string()>;
  /// Pair the first and last affected source line numbers.
  using Range = std::array<std::int64_t, 2>;
  /// Collect every affected line range under its source path.
  using RangesByFile = std::map<std::string, std::vector<Range>>;
  /// Associate inline suppression evidence with the file containing each marker.
  using Suppressions = std::map<std::string, Json>;
  /// Anchor cleanup paths to the application checkout.
  extern const std::filesystem::path REPO_ROOT;
  /// Describe the Git queries used to enumerate candidate inputs.
  extern const Json INVENTORY_COMMANDS;
  /// Select detector settings and exclusions by registered profile.
  extern const Json CLEANUP_PROFILES;
  /// Identify authored sources eligible for the broader audit.
  extern const Json AUTHORED_PROFILE;
  /// Determine the worker budget available to parallel detectors.
  std::size_t availableThreads();
  /// Describe accepted profile selections and detector thresholds.
  std::string usageText();
  /// Prepare a raw copy detector scan with the requested token minimum.
  Json rawCpdProfile(double minTokens = 12, std::string_view profileName = "cpp");
  /// Reject conflicting selectors and resolve the default cleanup profile.
  Json parseArgs(const std::vector<std::string>& args);
  /// Identify an authored source language or return no match.
  std::optional<std::string> authoredLanguage(std::string_view path);
  /// Check path and suffix eligibility before inventory exclusions are applied.
  bool profileIncludesPath(const Json& profile, std::string_view path);

  /// Override detector concurrency and the input file list.
  struct DetectorOptions {
    /// Request a specific detector worker count when supplied.
    std::optional<std::size_t> threads;
    /// Point the detector at a prepared list of source paths.
    std::optional<std::string> fileList;
  };

  /// Build detector command arguments using profile thresholds and optional overrides.
  Json detectorArguments(const Json& profile, const DetectorOptions& options = {});
  /// Collect Git inventory evidence before applying profile filters.
  Json collectInventoryInputs();
  /// Select available inputs and retain evidence of exclusion decisions.
  Json buildInventory(const Json& profile, const Json& inputs,
                      const PathAvailable& pathAvailable = {});
  /// Decode XML character references in a detector attribute.
  std::string decodeXmlAttribute(std::string_view value);
  /// Extract named attribute values from a detector XML tag.
  Json parseXmlAttributes(std::string_view tag);

  /// Configure path verification and per-file coverage reporting during XML parsing.
  struct ParseXmlOptions {
    /// Require detector output to account for the supplied source inventory.
    std::optional<std::vector<std::string>> expectedPaths{};
    /// Translate detector paths to the identities used by the inventory.
    std::function<std::string(const std::string&)> normalizePath{};
    /// Receive per-file coverage evidence while decoding the detector report.
    std::function<void(const std::string&, std::int64_t)> coverage{};
  };

  /// Parse detector XML and reject inconsistent file evidence.
  Json parseCpdXml(std::string_view xml, const ParseXmlOptions& options = {});

  /// Bind the bytes examined by the audit to their digest.
  struct SnapshotEntry {
    /// Retain the exact source used to verify reported spans.
    std::string source;
    /// Identify the captured contents independently of filesystem timestamps.
    std::string sha256;
  };

  /// Index captured bytes and digests by source path.
  using Snapshot = std::map<std::string, SnapshotEntry>;
  /// Read the selected sources and compute their content hashes.
  Snapshot sourceSnapshot(const std::vector<std::string>& paths);
  /// Abort if any audited file differs from its captured version.
  void requireUnchangedSources(const Snapshot& snapshot);
  /// Capture the requested paths before running the token detector.
  Json runCpd(const Json& profile, const std::vector<std::string>& paths);
  /// Run against captured inputs with an optional detector-specific source projection.
  Json runCpd(const Json& profile, const std::vector<std::string>& paths, const Snapshot& snapshot,
              const SourceReader& projection = {});
  /// Express detector paths relative to the requested checkout root.
  std::string repoRelativePath(std::string_view path,
                               std::string_view repoRoot = REPO_ROOT.native());
  /// Combine intersecting line intervals without counting overlaps twice.
  std::vector<Range> mergeOverlappingRanges(std::vector<Range> ranges);
  /// Find the deepest directory shared by the reported source paths.
  std::string commonDirectory(const std::vector<std::string>& paths);
  /// Build a grouped finding with lengths and per-file evidence.
  Json makeHit(std::int64_t lineCount, std::optional<std::int64_t> tokenCount,
               const RangesByFile& rangesByFile, bool mergeRanges);
  /// Validate detector occurrences against the scan and group structural matches.
  Json structuralHits(const Json& profile, const Json& duplications,
                      const std::vector<std::string>& scannedPaths,
                      std::string_view repoRoot = REPO_ROOT.native());
  /// Recover a match length from explicit counts or reported line bounds.
  std::int64_t duploLineCount(const Json& hit);
  /// Validate one side of a paired line detector match.
  Json duploOccurrence(const Json& hit, int side);
  /// Remove non-code contents before assessing executable duplication.
  std::string stripCommentsAndStrings(std::string_view source);
  /// Separate substantive repeated code from matches dominated by non-code text.
  Json filterDuploCandidates(const Json& profile, const Json& rawHits,
                             const SourceReader& sourceReader = {});
  /// Group validated line matches into concise file and range records.
  Json compactDuploHits(const Json& profile, const Json& rawHits,
                        const std::vector<std::string>& scannedPaths);
  /// Order findings consistently for comparison across cleanup runs.
  int compareHits(const Json& left, const Json& right);
  /// Aggregate counts and affected scope from normalized findings.
  Json summarize(const Json& hits);
  /// Read file-local cleanup markers and validate their syntax and ranges.
  Suppressions parseInlineSuppressions(std::string_view path, std::string_view source);
  /// Apply matching markers and retain detector-specific suppression evidence.
  Json applyInlineSuppressions(const Json& hits, const Suppressions& suppressions,
                               std::string_view detector);
  /// Reject any marker hiding distinct local starts from one detector.
  void requireAtomicSuppressionUse(const Json& suppressedOccurrences);
  /// Accept an array of line matches, treating blank or null output as empty.
  Json parseDuploJson(std::string_view text);
  /// Combine scan evidence and findings with an optional timestamp provider.
  Json buildReport(const Json& input, const Clock& clock = {});
  /// Emit concise review targets as indented JSON with a final newline.
  std::string serializeReport(const Json& report);
  /// Separate rejected candidates and diagnostics from actionable report targets.
  Json rejectionReport(const Json& previous, const Json& report, const Json& filteredCpd);
  /// Replace the destination atomically after completing the new file.
  void writeAtomic(const std::filesystem::path& path, std::string_view contents);

  /// Configure inventory acquisition and timestamping for an ordinary cleanup run.
  struct GenerateReportOptions {
    /// Override report time without changing detector evidence.
    Clock clock{};
    /// Provide an existing inventory instead of collecting fresh Git inputs.
    std::optional<Json> inventoryInputs{};
    /// Supply path checks while validating inventory entries.
    PathAvailable pathAvailable{};
  };

  /// Run the configured detectors and assemble their normalized evidence.
  Json generateReport(const Json& profile, const GenerateReportOptions& options = {});
  /// Join raw detector matches with classified source context.
  Json rawCpdReport(const Json& profile, const Json& files, const Json& cpd,
                    const SourceReader& sourceReader = {});

  /// Select optional review output and input providers for raw audits.
  struct GenerateRawCpdOptions {
    /// Request structural review alongside raw copy detector findings.
    bool review = false;
    /// Reuse supplied Git selection evidence for the raw audit.
    std::optional<Json> inventoryInputs{};
    /// Render review output whose return value must be a string.
    std::function<Json(const Json&)> renderMarkdown{};
  };

  /// Run a raw audit and publish its requested evidence files.
  Json generateRawCpd(const Json& profile, std::string_view output,
                      const GenerateRawCpdOptions& options = {});
  /// Dispatch the requested cleanup report and return the process status.
  int main(const std::vector<std::string>& args);
  }  // namespace mmltk::tools::cleanup
}

namespace mmltk::tools::cleanup {
namespace {
/// Limit numeric input to integers exactly interoperable with JSON number consumers.
constexpr double maxSafeInteger = 9007199254740991.0;
/// List source extensions considered for native analysis.
const std::vector<std::string> cppSuffixes{".c",   ".cc",  ".cpp", declarations::CPP_MODULE_SUFFIX,
                                           ".cxx", ".c++", ".def", ".h",
                                           ".hh",  ".hpp", ".hxx", ".h++",
                                           ".ipp", ".inl", ".inc", ".tcc",
                                           ".tpp", ".txx", ".cu",  ".cuh"};
/// Exclude non-native directory trees from C++ path classification.
const std::vector<std::string> nonCppPrefixes{
  "third_party/rapidgzip/src/external/isa-l/crc/aarch64/",
  "third_party/rapidgzip/src/external/isa-l/igzip/aarch64/",
  "third_party/rapidgzip/src/external/isa-l/include/aarch64_multibinary.h",
  "third_party/rapidgzip/src/external/isa-l/include/riscv64_multibinary.h"};

/// Abort report production with a diagnostic for the caller.
[[noreturn]] void fail(std::string message) {
  throw ToolError(std::move(message));
}

/// Normalize Unicode whitespace at the edges of detector text.
using cpd::jsTrim;
/// Trim decoded source slices without changing internal offsets.
using text::trimUnits;

/// Fold ASCII letters for case-insensitive path classification.
std::string lowerAscii(std::string value) {
  for (auto& ch : value)
    if (ch >= 'A' && ch <= 'Z')
      ch = static_cast<char>(ch + ('a' - 'A'));
  return value;
}

/// Check a path against the configured prefix list.
bool startsAny(std::string_view value, const Json& prefixes) {
  return std::any_of(prefixes.begin(), prefixes.end(), [&](const Json& prefix) {
    return value.starts_with(prefix.get_ref<const std::string&>());
  });
}

/// Test exact membership in a JSON string collection.
bool containsString(const Json& values, std::string_view needle) {
  return std::any_of(values.begin(), values.end(), [&](const Json& value) {
    return value.is_string() && value.get_ref<const std::string&>() == needle;
  });
}

/// Combine ordered strings with one separator between values.
std::string joined(const std::vector<std::string>& values, std::string_view separator) {
  std::string result;
  for (const auto& value : values) {
    if (&value != &values.front())
      result += separator;
    result += value;
  }
  return result;
}

/// Copy a JSON list into an owned string sequence.
std::vector<std::string> strings(const Json& values) {
  return values.get<std::vector<std::string>>();
}

// Array.sort() uses UTF-16 lexical order; localeCompare() uses ICU collation.
// Keep these distinct for inventories and evidence ordering respectively.
/// Order paths by UTF-16 code units for deterministic reports.
bool lexicalLess(const std::string& a, const std::string& b) {
  return cpd::toUtf16(a) < cpd::toUtf16(b);
}

/// Render a numeric report value using interoperable decimal spelling.
double numberText(std::string_view value) {
  const auto trimmed = jsTrim(value);
  if (trimmed.empty())
    return 0;
  if (trimmed.size() > 2 && trimmed[0] == '0') {
    const char marker = static_cast<char>(trimmed[1] | 32);
    const int base = marker == 'x' ? 16 : marker == 'o' ? 8 : marker == 'b' ? 2 : 0;
    if (base != 0) {
      double result = 0;
      for (std::size_t i = 2; i < trimmed.size(); ++i) {
        const char ch = trimmed[i];
        const int digit = ch >= '0' && ch <= '9'   ? ch - '0'
                          : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                          : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10
                                                   : -1;
        if (digit < 0 || digit >= base)
          return std::numeric_limits<double>::quiet_NaN();
        result = result * base + digit;
      }
      return result;
    }
  }
  static const std::regex decimal(
      R"(^[+-]?(?:(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?|Infinity)$)");
  if (!std::regex_match(trimmed, decimal))
    return std::numeric_limits<double>::quiet_NaN();
  char* end = nullptr;
  const double result = std::strtod(trimmed.c_str(), &end);
  return end == trimmed.c_str() + trimmed.size() ? result
                                                 : std::numeric_limits<double>::quiet_NaN();
}

/// Convert a JSON scalar to the numeric form used in detector validation.
double number(const Json& value) {
  if (value.is_number())
    return value.get<double>();
  if (value.is_null())
    return 0;
  if (value.is_boolean())
    return value.get<bool>() ? 1 : 0;
  if (value.is_string())
    return numberText(value.get_ref<const std::string&>());
  if (value.is_array()) {
    if (value.empty())
      return 0;
    if (value.size() == 1)
      return value[0].is_null() ? 0 : number(value[0]);
  }
  return std::numeric_limits<double>::quiet_NaN();
}

/// Read a numeric property or return NaN when absent.
double fieldNumber(const Json& value, std::string_view key) {
  const auto found = value.find(std::string(key));
  return found == value.end() ? std::numeric_limits<double>::quiet_NaN() : number(*found);
}

/// Require an integral finite value inside the exact interoperability range.
bool safeInteger(double value) {
  return std::isfinite(value) && std::trunc(value) == value && std::abs(value) <= maxSafeInteger;
}

/// Check that a numeric field can be stored as a signed 64-bit integer.
bool representableInteger(double value) {
  return std::isfinite(value) && std::trunc(value) == value &&
         value >= static_cast<double>(std::numeric_limits<std::int64_t>::min()) &&
         value < -static_cast<double>(std::numeric_limits<std::int64_t>::min());
}

/// Read a textual field with a fallback for missing or null values.
std::string fieldString(const Json& value, std::string_view key, std::string fallback = {}) {
  const auto found = value.find(std::string(key));
  return found == value.end() || found->is_null() ? fallback : mmltk::tools::js_string(*found);
}

/// Resolve relative paths from the checkout and honor absolute inputs.
std::string absolutePath(std::string_view path) {
  return (REPO_ROOT / std::filesystem::path(path)).lexically_normal().string();
}

/// Append path text to the checkout even when it starts with a slash.
std::filesystem::path repositoryJoin(std::string_view path) {
  // Node path.join concatenates subsequent rooted components; path.resolve,
  // used for detector identities above, instead replaces the preceding root.
  return std::filesystem::path(REPO_ROOT.string() + '/' + std::string(path)).lexically_normal();
}

/// Recognize native extensions outside excluded directory prefixes.
bool isCppPath(std::string_view path) {
  const auto normalized = lowerAscii(std::string(path));
  return std::any_of(cppSuffixes.begin(), cppSuffixes.end(), [&](const std::string& suffix) {
    return normalized.ends_with(suffix) || normalized.ends_with(suffix + ".in");
  });
}

/// Define the product source population and native detector settings.
Json cppProfile() {
  auto suffixes = cppSuffixes;
  for (const auto& suffix : cppSuffixes)
    suffixes.push_back(suffix + ".in");
  return {
    {"purpose",
     "Exhaustive first-party tracked C/C++/CUDA textual and structural block-duplication cleanup"},
    {"includedDescription",
     "Git-tracked and untracked-unignored C/C++/CUDA source and header suffixes"},
    {"exclusionRules", {"third_party/"}},
    {"includedSuffixes", suffixes},
    {"includedPrefix", ""},
    {"excludedPrefixes", {"third_party/"}},
    {"detectorExcludedPrefixes", nonCppPrefixes},
    {"duplo",
     {{"binary", "/bin/duplo"},
      {"minLines", 6},
      {"flags", {"-ip"}},
      {"contentFilter",
       "comments and preprocessor-only lines excluded; multiline literal content retained"},
      {"filterNonCode", true}}},
    {"cpd",
     {{"binary", env("PMD_BIN", "pmd")},
      {"language", "cpp"},
      {"minTokens", 39},
      {"flags", {"--ignore-identifiers", "--ignore-literal-sequences"}}}},
    {"inventoryLabels",
     {{"all", "tracked_cpp_file_count"},
      {"deleted", "worktree_deleted_cpp_files"},
      {"missing", "missing_tracked_cpp_files"}}}};
}

/// Configure duplication analysis of standalone tools.
Json toolsProfile() {
  auto profile = cppProfile();
  profile["purpose"] =
      "Native tool and wrapper duplication cleanup for shared helpers, classes, and factories";
  profile["includedDescription"] =
      "Git-tracked and untracked-unignored native modules, sources, and headers under tools/, "
      "including the driver and fixtures";
  profile["includedPrefix"] = "tools/";
  profile["includedFiles"] = Json::array();
  profile["exclusionRules"] = {"worktree-deleted paths", "Git-ignored paths",
                               "third-party, build, target, dist, and generated output"};
  profile["detectorExcludedPrefixes"] = Json::array();
  profile["retainedGeneratedPaths"] = Json::array();
  profile["generatedOutputPatterns"] = {
    R"((^|\/)(?:third_party|build|target|dist|generated)(?:\/|$))"};
  profile["inventoryLabels"] = {{"all", "candidate_tools_file_count"},
                                {"deleted", "worktree_deleted_tools_files"},
                                {"missing", "missing_candidate_tools_files"}};
  return profile;
}

/// Select Iced Rust inputs and exclusions for frontend analysis.
Json frontendProfile() {
  return {{"purpose",
           "Exhaustive first-party Iced Rust textual and structural block-duplication cleanup"},
          {"includedDescription", "Git-tracked and untracked-unignored src/frontend/iced/**/*.rs"},
          {"exclusionRules",
           {"worktree-deleted paths", "Git-ignored paths",
            "build, target, dist, and generated output", "third_party"}},
          {"includedSuffixes", {".rs"}},
          {"includedPrefix", "src/frontend/iced/"},
          {"excludedPrefixes",
           {"third_party/", "build/", "src/frontend/iced/build/", "src/frontend/iced/target/",
            "src/frontend/iced/dist/", "src/frontend/iced/third_party/"}},
          {"detectorExcludedPrefixes", Json::array()},
          {"retainedGeneratedPaths", {"src/frontend/iced/src/generated.rs"}},
          {"generatedOutputPatterns",
           {R"((^|\/)(?:build|target|dist)(?:\/|$))", R"((^|\/)generated(?:\/|$))"}},
          {"duplo",
           {{"binary", "/bin/duplo"},
            {"minLines", 9},
            {"flags", Json::array()},
            {"contentFilter", "none"},
            {"filterNonCode", false}}},
          {"cpd",
           {{"binary", env("PMD_BIN", "pmd")},
            {"language", "rust"},
            {"minTokens", 75},
            {"flags", Json::array()}}},
          {"inventoryLabels",
           {{"all", "candidate_rust_file_count"},
            {"deleted", "worktree_deleted_rust_files"},
            {"missing", "missing_candidate_rust_files"}}}};
}

/// Resolve the detector configuration belonging to a registered profile.
Json profile_settings(CleanupProfile profile) {
  switch (profile) {
    case CleanupProfile::cpp:
      return cppProfile();
    case CleanupProfile::frontend:
      return frontendProfile();
    case CleanupProfile::tools:
      return toolsProfile();
  }
  throw std::logic_error("invalid cleanup profile");
}

/// Execute an inventory or detector command and collect its output.
ProcessResult runCommand(const std::string& command, const std::vector<std::string>& arguments,
                         std::string input = {}, const std::vector<int>& accepted = {},
                         const std::filesystem::path& directory = REPO_ROOT) {
  std::vector<std::string> argv{command};
  argv.insert(argv.end(), arguments.begin(), arguments.end());
  RunOptions options;
  options.cwd = directory;
  options.input = std::move(input);
  auto result = capture(argv, std::move(options));
  if (result.exit_code != 0 &&
      std::find(accepted.begin(), accepted.end(), result.exit_code) == accepted.end())
    fail(command + " exited with status " +
         (result.signal ? std::string("null") : std::to_string(result.exit_code)) + "\n" +
         result.err);
  return result;
}
}  // namespace

const std::filesystem::path REPO_ROOT = std::filesystem::current_path();
const Json INVENTORY_COMMANDS{
  {"tracked", {"git", "ls-files", "-z"}},
  {"untracked", {"git", "ls-files", "--others", "--exclude-standard", "-z"}},
  {"deleted", {"git", "ls-files", "--deleted", "-z"}}};
const Json CLEANUP_PROFILES = [] {
  Json result = Json::object();
  for (const auto entry : profiles) {
    const std::string name(entry.name);
    Json profile{{"name", name},
                 {"selector", profile_selector(entry.value)},
                 {"output", "cleanup/" + name + "-code-deduplication.json"}};
    profile.update(profile_settings(entry.value));
    result[name] = std::move(profile);
  }
  return result;
}();
const Json AUTHORED_PROFILE{
  {"name", "authored"},
  {"excludedPrefixes", {"third_party/"}},
  {"retainedGeneratedPaths", CLEANUP_PROFILES["frontend"]["retainedGeneratedPaths"]},
  {"generatedOutputPatterns",
   {R"(^(?:cleanup|output|outputs|compiled)(?:\/|$))",
    R"((^|\/)(?:third_party|build|target|dist|generated|__pycache__|node_modules|\.cache|\.git)(?:\/|$))"}}};

std::size_t availableThreads() {
  const long configured = ::sysconf(_SC_NPROCESSORS_CONF);
  const auto count = configured > 0 ? static_cast<std::size_t>(configured) : std::size_t{1024};
  try {
    mmltk::common::system::CpuAffinity mask(count);
    if (!mask.try_capture()) {
      const auto permitted = mask.count();
      if (permitted > 0)
        return permitted;
    }
  } catch (const std::bad_alloc&) {
  }
  return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}

std::string usageText() {
  return "Usage:\n"
         "  ./mmltk --cleanup-report cpp|frontend|tools|all\n\n"
         "  cpp       C/C++/CUDA with Duplo at 6 lines and C++ CPD at 39 tokens\n"
         "  frontend  Iced Rust and authored Studio sources with Duplo at 9 lines and CPD at 75 "
         "tokens\n"
         "            The separate studio section covers .studio.html, embedded styles and .scss,\n"
         "            with HTML and CSS CPD plus the Studio parser's component comparisons.\n"
         "  tools     Native modules, sources, headers, driver and fixtures with C++ settings\n"
         "  all       Run all three profiles\n\n"
         "Targets go to cleanup/*-code-deduplication.json. Inventories and raw diagnostics go to "
         "cleanup/rejected.json.\n\n"
         "  --raw-cpd [--tools|--src] [--review] [--min-tokens N] [--output PATH]\n"
         "            [--duplo-lines N] [--ignore-identifiers]  Standalone unfiltered C++ CPD "
         "(default 12 tokens)\n"
         "  --src audits all native files under src/ at 49 tokens and 4 lines by default.\n"
         "  --duplo-lines sets the line threshold and enables Duplo in other raw modes.\n"
         "  --ignore-identifiers normalizes names for CPD only.\n"
         "  ./mmltk --raw-cpd --src --min-tokens 49 --duplo-lines 4 --output "
         "build/validation/engine-audit/4-49/raw.json\n"
         "  ./mmltk --raw-cpd --src --min-tokens 49 --ignore-identifiers --output "
         "build/validation/engine-audit/4-49/renamed.json\n"
         "  Raw mode retains every match, ignores no literal sequences/blocks or inline "
         "suppressions,\n"
         "  and reports original source spans separately from declaration classification.\n"
         "  --review adds authored-file triage and unreviewed lexical families, plus a Markdown "
         "sibling.\n"
         "  --raw-cpd --tools keeps evidence and review within the tool inventory "
         "(cleanup/tools-raw.json or tools-review.json).\n"
         "  -h, --help  Show this help";
}

Json rawCpdProfile(double minTokens, std::string_view profileName) {
  if (!safeInteger(minTokens) || minTokens < 2)
    fail("--min-tokens must be an integer >= 2");
  auto profile = CLEANUP_PROFILES.at(std::string(profileName));
  if (profile.at("cpd").at("language") != "cpp")
    fail("raw CPD requires a C++ profile");
  profile["cpd"]["minTokens"] = static_cast<std::int64_t>(minTokens);
  profile["cpd"]["raw"] = true;
  profile["cpd"]["flags"] = {"--skip-blocks-pattern", ""};
  return profile;
}

Json parseArgs(const std::vector<std::string>& args) {
  if (args.size() == 2 && args[0] == "--raw-cpd" && (args[1] == "--help" || args[1] == "-h"))
    return {{"kind", "help"}};
  if (!args.empty() && args[0] == "--raw-cpd") {
    double minTokens = 12;
    std::optional<std::string> output;
    std::optional<std::int64_t> duploLines;
    std::set<std::string> seen;
    for (std::size_t index = 1; index < args.size(); ++index) {
      const auto& option = args[index];
      if (!seen.insert(option).second)
        fail("duplicate --raw-cpd option: " + option);
      if (option == "--tools" || option == "--src" || option == "--review" ||
          option == "--ignore-identifiers")
        continue;
      if (option != "--min-tokens" && option != "--duplo-lines" && option != "--output")
        fail("unknown --raw-cpd option: " + option);
      if (index + 1 >= args.size() || args[index + 1].empty() || args[index + 1].starts_with("--"))
        fail("missing value for " + option);
      const auto& value = args[++index];
      if (option == "--min-tokens")
        minTokens = numberText(value);
      else if (option == "--duplo-lines") {
        const double lines = numberText(value);
        if (!safeInteger(lines) || lines < 1 || lines > std::numeric_limits<int>::max())
          fail("--duplo-lines must be a positive integer in range");
        duploLines = static_cast<std::int64_t>(lines);
      } else
        output = value;
    }
    const bool tools = seen.contains("--tools"), src = seen.contains("--src"),
               review = seen.contains("--review");
    if (src && tools)
      fail("--src and --tools select different inventories");
    if (src && !seen.contains("--min-tokens"))
      minTokens = 49;
    auto profile = rawCpdProfile(minTokens, tools ? "tools" : "cpp");
    if (src) {
      profile["nativeAudit"] = true;
      profile["includedPrefix"] = "src/";
      for (const auto* suffix : declarations::NATIVE_MODULE_SUFFIXES) {
        if (containsString(profile.at("includedSuffixes"), suffix))
          continue;
        profile["includedSuffixes"].push_back(suffix);
        profile["includedSuffixes"].push_back(std::string(suffix) + ".in");
      }
      profile["excludedPrefixes"] = Json::array();
      profile["detectorExcludedPrefixes"] = Json::array();
      if (!duploLines)
        duploLines = 4;
    }
    if (seen.contains("--ignore-identifiers"))
      profile["cpd"]["flags"].push_back("--ignore-identifiers");
    if (duploLines) {
      auto& duplo = profile["duplo"];
      duplo["raw"] = true;
      duplo["minLines"] = *duploLines;
      duplo["flags"] = Json::array();
      duplo["filterNonCode"] = false;
      duplo["contentFilter"] = "none";
    }
    const auto stem = tools ? "cleanup/tools-" : src ? "cleanup/src-" : "cleanup/declarations-";
    return {{"kind", "raw-cpd"},
            {"profile", std::move(profile)},
            {"review", review},
            {"output", output.value_or(std::string(stem) + (review ? "review.json" : "raw.json"))}};
  }
  if (args.size() > 1)
    fail("expected zero arguments or exactly one of --cpp, --frontend, and --tools");
  if (!args.empty() && (args[0] == "--help" || args[0] == "-h"))
    return {{"kind", "help"}};
  for (const auto entry : profiles)
    if (args.empty() ? entry.value == CleanupProfile::cpp
                     : args[0] == profile_selector(entry.value))
      return {{"kind", "profile"}, {"profile", CLEANUP_PROFILES.at(std::string(entry.name))}};
  fail("unknown argument: " + args[0]);
}

std::optional<std::string> authoredLanguage(std::string_view path) {
  if (isCppPath(path))
    return "cpp";
  if (path == "mmltk" || path.ends_with(".sh") || path.ends_with(".bash"))
    return "shell";
  const auto slash = path.rfind('/');
  const auto name = path.substr(slash == std::string_view::npos ? 0 : slash + 1);
  if (name == "CMakeLists.txt" || (name.size() > 6 && name.ends_with(".cmake")) ||
      (name.size() > 9 && name.ends_with(".cmake.in")))
    return "cmake";
  if (name == "Dockerfile" || (name.starts_with("Dockerfile.") && name.size() > 11))
    return "dockerfile";
  static const std::map<std::string_view, std::string_view> languages{
    {"rs", "rust"},        {"js", "javascript"}, {"mjs", "javascript"}, {"cjs", "javascript"},
    {"jsx", "javascript"}, {"ts", "typescript"}, {"tsx", "typescript"}, {"py", "python"},
    {"html", "html"},      {"css", "css"},       {"scss", "css"}};
  const auto dot = path.rfind('.');
  const auto suffix = path.substr(dot == std::string_view::npos ? 0 : dot + 1);
  const auto found = languages.find(suffix);
  return found == languages.end() ? std::nullopt : std::optional<std::string>(found->second);
}

bool profileIncludesPath(const Json& profile, std::string_view path) {
  if (profile.at("name") == "authored")
    return authoredLanguage(path).has_value();
  if (!path.starts_with(profile.at("includedPrefix").get_ref<const std::string&>()) &&
      !(profile.contains("includedFiles") && containsString(profile.at("includedFiles"), path)))
    return false;
  if (profile.at("cpd").at("language") == "cpp" && !profile.value("nativeAudit", false))
    return isCppPath(path);
  const auto candidate =
      profile.at("name") == "studio" ? std::string(path) : lowerAscii(std::string(path));
  const auto& suffixes = profile.at("includedSuffixes");
  return std::any_of(suffixes.begin(), suffixes.end(), [&](const Json& suffix) {
    return candidate.ends_with(suffix.get_ref<const std::string&>());
  });
}

Json detectorArguments(const Json& profile, const DetectorOptions& options) {
  Json duplo = {"-j", std::to_string(options.threads.value_or(availableThreads())), "-ml",
                mmltk::tools::js_string(profile.at("duplo").at("minLines"))};
  for (const auto& flag : profile.at("duplo").at("flags"))
    duplo.push_back(flag);
  for (const auto* arg : {"-json", "-", "-"})
    duplo.push_back(arg);
  Json cpd = {"cpd",
              "--file-list",
              options.fileList.value_or("<temporary-file-list>"),
              "--language",
              profile.at("cpd").at("language"),
              "--minimum-tokens",
              mmltk::tools::js_string(profile.at("cpd").at("minTokens"))};
  for (const auto& flag : profile.at("cpd").at("flags"))
    cpd.push_back(flag);
  for (const auto* arg : {"--format", "xml", "--no-fail-on-violation"})
    cpd.push_back(arg);
  return {{"duplo", std::move(duplo)}, {"cpd", std::move(cpd)}};
}

Json collectInventoryInputs() {
  Json inputs = Json::object();
  for (const auto& item : INVENTORY_COMMANDS.items()) {
    auto argv = strings(item.value());
    auto executable = argv.front();
    argv.erase(argv.begin());
    inputs[item.key()] = split(runCommand(executable, argv).out, '\0', false);
  }
  return inputs;
}

Json buildInventory(const Json& profile, const Json& inputs, const PathAvailable& pathAvailable) {
  const auto tracked = strings(inputs.at("tracked"));
  const auto untracked = strings(inputs.at("untracked"));
  const auto deleted = strings(inputs.at("deleted"));
  const std::unordered_set<std::string> deletedSet(deleted.begin(), deleted.end());
  std::unordered_set<std::string> seen;
  std::vector<std::string> candidates;
  std::size_t trackedCount = 0, untrackedCount = 0;
  auto add = [&](const std::vector<std::string>& paths, std::size_t& count) {
    for (const auto& path : paths)
      if (profileIncludesPath(profile, path)) {
        ++count;
        if (!deletedSet.contains(path) && seen.insert(path).second)
          candidates.push_back(path);
      }
  };
  add(tracked, trackedCount);
  add(untracked, untrackedCount);
  std::sort(candidates.begin(), candidates.end(), lexicalLess);
  std::vector<std::regex> generatedPatterns;
  if (profile.contains("generatedOutputPatterns"))
    for (const auto& pattern : profile.at("generatedOutputPatterns"))
      generatedPatterns.emplace_back(pattern.get<std::string>());
  std::vector<std::string> byPrefix, generated, scanned, newlines, unavailable, deletedFiles;
  for (const auto& path : candidates) {
    if (startsAny(path, profile.at("excludedPrefixes"))) {
      byPrefix.push_back(path);
      continue;
    }
    const bool retained = profile.contains("retainedGeneratedPaths") &&
                          containsString(profile.at("retainedGeneratedPaths"), path);
    if (!retained &&
        std::any_of(generatedPatterns.begin(), generatedPatterns.end(),
                    [&](const auto& pattern) { return std::regex_search(path, pattern); })) {
      generated.push_back(path);
      continue;
    }
    scanned.push_back(path);
    if (path.find('\n') != std::string::npos)
      newlines.push_back(path);
  }
  if (!newlines.empty())
    fail("Duplo/CPD file lists cannot represent these paths:\n" + joined(newlines, "\n"));
  for (const auto& path : scanned) {
    const bool available = pathAvailable ? pathAvailable(path)
                                         : std::filesystem::is_regular_file(repositoryJoin(path));
    if (!available)
      unavailable.push_back(path);
  }
  const auto name = profile.at("name").get<std::string>();
  if (!unavailable.empty())
    fail(name + " inventory paths are unavailable:\n" + joined(unavailable, "\n"));
  if (byPrefix.size() + generated.size() + scanned.size() != candidates.size())
    fail(name + " inventory is incomplete");
  for (const auto& path : deletedSet)
    if (profileIncludesPath(profile, path))
      deletedFiles.push_back(path);
  std::sort(deletedFiles.begin(), deletedFiles.end(), lexicalLess);
  return {{"candidates", candidates},
          {"excludedByPrefix", byPrefix},
          {"excludedGeneratedOutput", generated},
          {"scannedFiles", scanned},
          {"deletedFiles", deletedFiles},
          {"trackedCandidateCount", trackedCount},
          {"untrackedCandidateCount", untrackedCount}};
}

namespace {
/// Walk physical native inputs and reject unrepresentable file-list entries.
std::vector<std::string> nativePaths(const Json& profile) {
  std::vector<std::string> paths;
  for (const auto& entry :
       fs::recursive_directory_iterator(profile.at("includedPrefix").get<std::string>())) {
    const auto path = entry.path().generic_string();
    if (!profileIncludesPath(profile, path))
      continue;
    if (!entry.is_regular_file()) {
      if (entry.is_directory())
        continue;
      fail("unavailable native audit path: " + path);
    }
    if (path.find_first_of("\r\n") != std::string::npos)
      fail("Duplo/CPD file lists cannot represent this native path: " + path);
    paths.push_back(path);
  }
  std::sort(paths.begin(), paths.end(), lexicalLess);
  return paths;
}

/// Reconcile Git evidence with physical sources and reject missing paths.
void completeNativeInventory(const Json& profile, Json& files) {
  const auto physical = nativePaths(profile);
  const auto git = strings(files.at("scannedFiles"));
  std::vector<std::string> missing, additional;
  std::set_difference(git.begin(), git.end(), physical.begin(), physical.end(),
                      std::back_inserter(missing), lexicalLess);
  if (!missing.empty())
    fail("native source tree is missing inventory paths:\n" + joined(missing, "\n"));
  std::set_difference(physical.begin(), physical.end(), git.begin(), git.end(),
                      std::back_inserter(additional), lexicalLess);
  files["physicalOnly"] = additional;
  files["scannedFiles"] = physical;
}

/// Identify supported named references in XML attribute text.
bool entityName(std::string_view name) {
  const auto normalized = lowerAscii(std::string(name));
  if (normalized == "lt" || normalized == "gt" || normalized == "amp" || normalized == "quot" ||
      normalized == "apos")
    return true;
  if (!normalized.starts_with('#'))
    return false;
  const bool hexadecimal = normalized.starts_with("#x");
  const auto digits = std::string_view(normalized).substr(hexadecimal ? 2 : 1);
  return !digits.empty() && std::all_of(digits.begin(), digits.end(), [&](char ch) {
    return (ch >= '0' && ch <= '9') || (hexadecimal && ch >= 'a' && ch <= 'f');
  });
}

/// Locate the closing boundary of an XML character reference.
std::optional<std::size_t> entityEnd(std::string_view text, std::size_t start) {
  const auto end = text.find(';', start + 1);
  if (end == std::string_view::npos || !entityName(text.substr(start + 1, end - start - 1)))
    return {};
  return end + 1;
}

/// Append a decoded character to the UTF-8 attribute buffer.
void appendCodePoint(std::string& text, std::uint32_t point) {
  if (point > 0x10ffff)
    fail("CPD returned an invalid XML character reference");
  if (point <= 0xffff) {
    const char16_t unit = static_cast<char16_t>(point);
    text += cpd::fromUtf16(std::u16string_view(&unit, 1));
  } else {
    point -= 0x10000;
    const char16_t units[]{static_cast<char16_t>(0xd800 + (point >> 10)),
                           static_cast<char16_t>(0xdc00 + (point & 0x3ff))};
    text += cpd::fromUtf16(std::u16string_view(units, 2));
  }
}

/// Advance over insignificant XML spacing.
std::size_t skipWhitespace(std::string_view text, std::size_t cursor) {
  while (cursor < text.size()) {
    const auto ch = static_cast<unsigned char>(text[cursor]);
    if (ch < 0x80) {
      if (!text::whitespace(ch))
        break;
      ++cursor;
      continue;
    }
    const auto length = ch < 0xe0 ? 2U : ch < 0xf0 ? 3U : 4U;
    if (cursor + length > text.size())
      break;
    const auto units = cpd::toUtf16(text.substr(cursor, length));
    if (units.size() != 1 || !text::whitespace(units[0]))
      break;
    cursor += length;
  }
  return cursor;
}

/// Check an XML element name at the current input position.
bool tagStarts(std::string_view text, std::size_t offset, std::string_view tag) {
  return text.substr(offset).starts_with(tag) &&
         (offset + tag.size() == text.size() || !text::word(text[offset + tag.size()]));
}

/// Isolate embedded source fragments before inspecting report structure.
std::string fragmentPlaceholders(std::string_view body) {
  std::string result;
  std::size_t copied = 0, search = 0;
  while (true) {
    const auto start = body.find("<codefragment>", search);
    if (start == std::string_view::npos)
      break;
    auto cursor = start + std::string_view("<codefragment>").size();
    bool valid = false;
    while (cursor < body.size()) {
      if (body.substr(cursor).starts_with("</codefragment>")) {
        cursor += std::string_view("</codefragment>").size();
        valid = true;
        break;
      }
      if (body.substr(cursor).starts_with("<![CDATA[")) {
        const auto close = body.find("]]>", cursor + 9);
        if (close == std::string_view::npos)
          break;
        cursor = close + 3;
      } else if (body[cursor] == '<')
        break;
      else if (body[cursor] == '&') {
        const auto end = entityEnd(body, cursor);
        if (!end)
          break;
        cursor = *end;
      } else
        ++cursor;
    }
    if (valid) {
      result.append(body.substr(copied, start - copied));
      result += "<codefragment/>";
      copied = cursor;
      search = cursor;
    } else
      search = start + 1;
  }
  result.append(body.substr(copied));
  return result;
}

/// Validate the detector document envelope and recover its body.
std::string cpdDocument(std::string_view xml) {
  std::string document = jsTrim(xml);
  if (document.starts_with("<?xml") && skipWhitespace(document, 5) > 5) {
    const auto firstQuestion = document.find('?', 5);
    if (firstQuestion != std::string::npos && document.substr(firstQuestion, 2) == "?>")
      document.erase(0, skipWhitespace(document, firstQuestion + 2));
  }
  if (!tagStarts(document, 0, "<pmd-cpd"))
    fail("CPD returned an incomplete or unrelated XML document");
  const auto open = document.find('>', 8);
  if (open == std::string::npos)
    fail("CPD returned an incomplete or unrelated XML document");
  const bool selfClosing = open > 0 && document[open - 1] == '/';
  std::string_view attributes(document.data() + 8, open - 8 - (selfClosing ? 1 : 0));
  parseXmlAttributes(attributes);
  std::string body;
  if (selfClosing) {
    if (open + 1 != document.size())
      fail("CPD returned an incomplete or unrelated XML document");
  } else {
    constexpr std::string_view close = "</pmd-cpd>";
    if (!document.ends_with(close) || document.size() < open + 1 + close.size())
      fail("CPD returned an incomplete or unrelated XML document");
    body = fragmentPlaceholders(
        std::string_view(document).substr(open + 1, document.size() - open - 1 - close.size()));
  }
  static const std::regex errorTag(R"(<(?:error|processing[-_]?error)\b)", std::regex::icase);
  if (std::regex_search(body, errorTag)) {
    const auto units = cpd::toUtf16(body);
    fail("CPD reported incomplete source coverage: " +
         cpd::fromUtf16(std::u16string_view(units).substr(0, 1000)));
  }
  return body;
}

// Reads the exact restricted tag syntax used by PMD's XML writer. This is not
// an XML document loader: DTDs, external entities, and arbitrary markup are
// never resolved or accepted.
/// Require a self-closing XML record before reading its attributes.
Json selfClosingAttributes(std::string_view text, std::size_t& cursor, std::string_view tag) {
  const auto end = text.find('>', cursor + tag.size());
  if (end == std::string_view::npos || end == 0 || text[end - 1] != '/')
    fail("CPD returned malformed or unexpected XML content");
  const auto begin = cursor + tag.size();
  const auto fields = parseXmlAttributes(text.substr(begin, end - begin - 1));
  cursor = end + 1;
  return fields;
}

/// Translate reported file spellings to comparable inventory paths.
std::string normalizeCpdPath(const std::string& path, const ParseXmlOptions& options) {
  return options.normalizePath ? options.normalizePath(path) : path;
}

/// Reject malformed byte sequences before interpreting source coordinates.
bool validUtf8(std::string_view text) {
  for (std::size_t index = 0; index < text.size();) {
    const auto lead = static_cast<unsigned char>(text[index++]);
    if (lead < 0x80)
      continue;
    unsigned length = 0;
    std::uint32_t point = 0;
    if (lead >= 0xc2 && lead <= 0xdf) {
      length = 1;
      point = lead & 0x1f;
    } else if (lead >= 0xe0 && lead <= 0xef) {
      length = 2;
      point = lead & 0x0f;
    } else if (lead >= 0xf0 && lead <= 0xf4) {
      length = 3;
      point = lead & 0x07;
    } else
      return false;
    if (index + length > text.size())
      return false;
    for (unsigned part = 0; part < length; ++part) {
      const auto ch = static_cast<unsigned char>(text[index++]);
      if ((ch & 0xc0) != 0x80)
        return false;
      point = (point << 6) | (ch & 0x3f);
    }
    if ((length == 1 && point < 0x80) || (length == 2 && point < 0x800) ||
        (length == 3 && point < 0x10000) || (point >= 0xd800 && point <= 0xdfff) ||
        point > 0x10ffff)
      return false;
  }
  return true;
}

/// Hash source bytes for snapshot and audit comparisons.
std::string sha256(std::string_view bytes) {
  return mmltk::tools::sha256({reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()},
                              "cannot calculate source SHA-256");
}

/// Neutralize detector suppression comments and Rust lexer ambiguities without shifting spans.
std::string unsuppressedCpdSource(std::string_view path, const std::string& source) {
  const bool rustEscapes = path.ends_with(".rs") && source.find(R"(\\")") != std::string::npos;
  if (!rustEscapes && source.find("CPD-OFF") == std::string::npos &&
      source.find("CPD-ON") == std::string::npos)
    return source;
  auto units = cpd::toUtf16(source);
  std::vector<std::size_t> trailingEscapes;
  for (const auto& comment : cpd::sourceComments(path, source, &trailingEscapes)) {
    for (auto position = comment.offset; position < comment.end; ++position) {
      const auto tail = std::u16string_view(units).substr(position, comment.end - position);
      if (tail.starts_with(u"CPD-OFF") || tail.starts_with(u"CPD-ON"))
        units[position + 2] = u'X';
    }
  }
  // PMD 7.26 RustLexer STRING_LITERAL can consume a closing quote
  // after a terminal escaped backslash. Encode only that escape in the
  // detector copy. Rust reserves \~ so distinct valid tokens stay distinct.
  // Byte, UTF-16 and line offsets are unchanged. Evidence uses the original.
  for (auto offset : trailingEscapes)
    units[offset] = u'~';
  return cpd::fromUtf16(units);
}

/// Remove detector-specific excluded prefixes from eligible inputs.
std::vector<std::string> detectorPaths(const Json& profile, const std::vector<std::string>& paths) {
  std::vector<std::string> result;
  for (const auto& path : paths)
    if (!startsAny(path, profile.at("detectorExcludedPrefixes")))
      result.push_back(path);
  return result;
}

/// Launch the line detector with the profile’s file selection.
Json runDuplo(const Json& profile, const std::vector<std::string>& paths,
              const Snapshot* snapshot = nullptr) {
  const auto arguments = detectorArguments(profile).at("duplo");
  if (paths.empty())
    return {{"hits", Json::array()}, {"arguments", arguments}, {"status", 0}, {"stderr", ""}};
  // Preserve the original paths and suffixes for Duplo's line parser. Only the
  // separate PMD projection neutralizes suppression comments.
  std::optional<TemporaryDirectory> copies;
  if (snapshot) {
    copies.emplace("duplo-source-");
    for (const auto& path : paths) {
      const auto copy = copies->path() / path;
      fs::create_directories(copy.parent_path());
      write_text(copy, snapshot->at(path).source);
    }
  }
  const auto result =
      runCommand(profile.at("duplo").at("binary").get<std::string>(), strings(arguments),
                 joined(paths, "\n"), {1}, copies ? copies->path() : REPO_ROOT);
  const auto stderr = jsTrim(result.err);
  if (snapshot && (!stderr.empty() || result.out.find_first_not_of(" \t\r\n") == std::string::npos))
    fail("incomplete Duplo scan, status " + std::to_string(result.exit_code) + ": " + stderr);
  for (std::size_t line = 0; line < stderr.size();) {
    const auto start = skipWhitespace(stderr, line);
    const auto prefix = lowerAscii(stderr.substr(start, 6));
    if (prefix.starts_with("error:") || prefix.starts_with("fatal:"))
      fail("Duplo reported a scan failure:\n" + stderr);
    const auto end = stderr.find('\n', line);
    if (end == std::string::npos)
      break;
    line = end + 1;
  }
  auto hits = parseDuploJson(result.out);
  if (snapshot && result.exit_code == 1 && hits.empty())
    fail("Duplo exited with status 1 without reporting a match");
  return {{"hits", std::move(hits)},
          {"arguments", arguments},
          {"status", result.exit_code},
          {"stderr", stderr}};
}
}  // namespace

std::string decodeXmlAttribute(std::string_view value) {
  std::string output;
  for (std::size_t index = 0; index < value.size();) {
    if (value[index] != '&') {
      output += value[index++];
      continue;
    }
    const auto end = entityEnd(value, index);
    if (!end) {
      output += value[index++];
      continue;
    }
    const auto name = lowerAscii(std::string(value.substr(index + 1, *end - index - 2)));
    if (name == "lt")
      output += '<';
    else if (name == "gt")
      output += '>';
    else if (name == "amp")
      output += '&';
    else if (name == "quot")
      output += '"';
    else if (name == "apos")
      output += '\'';
    else {
      const bool hexadecimal = name.starts_with("#x");
      std::uint32_t point = 0;
      for (const auto ch : std::string_view(name).substr(hexadecimal ? 2 : 1)) {
        const unsigned digit = ch <= '9' ? ch - '0' : ch - 'a' + 10;
        point = point * (hexadecimal ? 16 : 10) + digit;
        if (point > 0x10ffff)
          fail("CPD returned an invalid XML character reference");
      }
      appendCodePoint(output, point);
    }
    index = *end;
  }
  return output;
}

Json parseXmlAttributes(std::string_view tag) {
  Json result = Json::object();
  std::size_t cursor = 0;
  while (cursor < tag.size()) {
    const auto start = skipWhitespace(tag, cursor);
    if (start == tag.size())
      break;
    if (start == cursor)
      fail("CPD returned malformed XML attributes");
    cursor = start;
    while (cursor < tag.size() &&
           (text::word(tag[cursor]) || tag[cursor] == ':' || tag[cursor] == '-'))
      ++cursor;
    if (cursor == start || cursor + 1 >= tag.size() || tag[cursor] != '=' ||
        (tag[cursor + 1] != '"' && tag[cursor + 1] != '\''))
      fail("CPD returned malformed XML attributes");
    const std::string name(tag.substr(start, cursor - start));
    const char quote = tag[++cursor];
    const auto valueStart = ++cursor;
    while (cursor < tag.size() && tag[cursor] != quote && tag[cursor] != '<')
      ++cursor;
    if (cursor == tag.size() || tag[cursor] != quote)
      fail("CPD returned malformed XML attributes");
    const auto value = tag.substr(valueStart, cursor - valueStart);
    if (result.contains(name))
      fail("CPD returned invalid XML attributes");
    for (std::size_t index = 0; index < value.size(); ++index)
      if (value[index] == '&' && !entityEnd(value, index))
        fail("CPD returned invalid XML attributes");
    result[name] = decodeXmlAttribute(value);
    ++cursor;
  }
  return result;
}

Json parseCpdXml(std::string_view xml, const ParseXmlOptions& options) {
  const auto body = cpdDocument(xml);
  Json duplications = Json::array();
  std::vector<std::string> coverage;
  std::unordered_set<std::string> covered;
  for (std::size_t cursor = 0; (cursor = skipWhitespace(body, cursor)) < body.size();) {
    if (tagStarts(body, cursor, "<duplication")) {
      const auto headerEnd = body.find('>', cursor + 12);
      const auto end =
          body.find("</duplication>", headerEnd == std::string::npos ? body.size() : headerEnd + 1);
      if (headerEnd == std::string::npos || end == std::string::npos)
        fail("CPD returned malformed or unexpected XML content");
      const auto fields =
          parseXmlAttributes(std::string_view(body).substr(cursor + 12, headerEnd - cursor - 12));
      const double lineCount = fieldNumber(fields, "lines"),
                   tokenCount = fieldNumber(fields, "tokens");
      if (!safeInteger(lineCount) || !safeInteger(tokenCount) || lineCount <= 0 || tokenCount <= 0)
        fail("CPD returned an invalid duplication header");
      const auto contents = std::string_view(body).substr(headerEnd + 1, end - headerEnd - 1);
      Json occurrences = Json::array();
      bool fragment = false;
      for (std::size_t offset = 0; (offset = skipWhitespace(contents, offset)) < contents.size();) {
        if (tagStarts(contents, offset, "<file")) {
          const auto attributes = selfClosingAttributes(contents, offset, "<file");
          const double start = fieldNumber(attributes, "line"),
                       finish = fieldNumber(attributes, "endline");
          if (!attributes.contains("path") ||
              attributes.at("path").get_ref<const std::string&>().empty() || !safeInteger(start) ||
              !safeInteger(finish) || start < 1 || finish < start)
            fail("CPD returned an invalid source range or column");
          Json occurrence{
            {"path", normalizeCpdPath(attributes.at("path").get<std::string>(), options)},
            {"start", static_cast<std::int64_t>(start)},
            {"end", static_cast<std::int64_t>(finish)}};
          for (const auto& [field, output] :
               {std::pair{"column", "column"}, std::pair{"endcolumn", "endColumn"}}) {
            if (!attributes.contains(field))
              continue;
            const auto column = fieldNumber(attributes, field);
            if (!safeInteger(column) || column < 1)
              fail("CPD returned an invalid source range or column");
            occurrence[output] = static_cast<std::int64_t>(column);
          }
          occurrences.push_back(std::move(occurrence));
        } else if (!fragment && contents.substr(offset).starts_with("<codefragment/>")) {
          fragment = true;
          offset += std::string_view("<codefragment/>").size();
        } else
          fail("CPD returned an incomplete duplication record");
      }
      if (occurrences.size() < 2)
        fail("CPD returned an incomplete duplication record");
      std::unordered_set<std::string> coordinates;
      for (const auto& occurrence : occurrences)
        if (!coordinates.insert(occurrence.dump()).second)
          fail("CPD returned duplicate occurrence coordinates");
      duplications.push_back({{"lineCount", static_cast<std::int64_t>(lineCount)},
                              {"tokenCount", static_cast<std::int64_t>(tokenCount)},
                              {"occurrences", std::move(occurrences)}});
      cursor = end + std::string_view("</duplication>").size();
    } else if (tagStarts(body, cursor, "<file")) {
      const auto fields = selfClosingAttributes(body, cursor, "<file");
      const double count = fieldNumber(fields, "totalNumberOfTokens");
      if (!fields.contains("path") || fields.at("path").get_ref<const std::string&>().empty() ||
          !safeInteger(count) || count < 0)
        fail("CPD returned invalid source coverage");
      const auto path = normalizeCpdPath(fields.at("path").get<std::string>(), options);
      if (!covered.insert(path).second)
        fail("CPD returned duplicate source coverage: " + path);
      if (options.coverage)
        options.coverage(path, static_cast<std::int64_t>(count));
      coverage.push_back(path);
    } else
      fail("CPD returned malformed or unexpected XML content");
  }
  if (options.expectedPaths) {
    const std::unordered_set<std::string> expected(options.expectedPaths->begin(),
                                                   options.expectedPaths->end());
    std::vector<std::string> missing, unexpected;
    std::unordered_set<std::string> encountered;
    for (const auto& path : *options.expectedPaths)
      if (encountered.insert(path).second && !covered.contains(path) && missing.size() < 12)
        missing.push_back(path);
    for (const auto& path : coverage)
      if (!expected.contains(path) && unexpected.size() < 12)
        unexpected.push_back(path);
    if (!missing.empty() || !unexpected.empty())
      fail("CPD reported incomplete inventory coverage (" + std::to_string(covered.size()) + "/" +
           std::to_string(expected.size()) + "); missing: " + joined(missing, ", ") +
           "; unexpected: " + joined(unexpected, ", "));
    for (const auto& match : duplications)
      for (const auto& occurrence : match.at("occurrences")) {
        const auto path = occurrence.at("path").get<std::string>();
        if (!expected.contains(path))
          fail("CPD returned an out-of-inventory path: " + path);
      }
  }
  return duplications;
}

Snapshot sourceSnapshot(const std::vector<std::string>& paths) {
  Snapshot snapshot;
  for (const auto& path : paths) {
    auto source = read_text(path);
    if (!validUtf8(source))
      fail("source is not valid UTF-8: " + path);
    auto hash = sha256(source);
    snapshot.insert_or_assign(path, SnapshotEntry{std::move(source), std::move(hash)});
  }
  return snapshot;
}

void requireUnchangedSources(const Snapshot& snapshot) {
  for (const auto& [path, entry] : snapshot) {
    if (!std::filesystem::exists(path) || sha256(read_text(path)) != entry.sha256)
      fail("source changed during analysis: " + path);
  }
}

namespace {
/// Resolve token detector coordinates against borrowed snapshot contents.
class CpdSources {
public:
  /// Register source bytes whose snapshot must outlive this index.
  void add(std::string path, const SnapshotEntry& source) {
    files[std::move(path)].source = source.source;
  }

  /// Borrow lazily decoded coordinates or fail for an unknown path.
  const cpd::SourceCoordinates& at(const std::string& path) {
    const auto found = files.find(path);
    if (found == files.end())
      fail("CPD returned an out-of-inventory path: " + path);
    auto& [source, coordinates] = found->second;
    if (!coordinates)
      coordinates.emplace(source);
    return *coordinates;
  }

private:
  /// Retain a source view and its optional decoded line index.
  struct File {
    /// Reference captured bytes without duplicating the snapshot.
    std::string_view source;
    /// Materialize line starts only when a match needs verification.
    std::optional<cpd::SourceCoordinates> coordinates;
  };

  /// Index detector-visible paths for bounded source lookup.
  std::unordered_map<std::string, File> files;
};

// The HTML and CSS lexers include whitespace tokens, including a trailing
// newline whose exclusive end is past the final character of its line. Bound
// both ends against PMD's LF-normalized input, retain the original evidence,
// and map the non-whitespace extent back to the source for ordinary checks.
/// Map whitespace-bearing Studio matches back to authored source spans.
class StudioCoordinates {
public:
  /// Own projected source until coordinate checks require decoding.
  explicit StudioCoordinates(std::string source) : projection(std::move(source)) {}

  /// Validate both endpoints and discard surrounding lexer whitespace.
  void trim(Json& occurrence) {
    if (const auto* source = std::get_if<std::string>(&projection))
      projection.emplace<cpd::SourceCoordinates>(text::decode_utf8(*source, true));
    const auto& coordinates = std::get<cpd::SourceCoordinates>(projection);
    const auto& [units, lines] = coordinates;
    auto offset = [&](const char* row, const char* column) {
      const auto line = occurrence.at(row).get<std::size_t>();
      const auto position = lines.at(line - 1) + occurrence.at(column).get<std::size_t>() - 1;
      if (position > (line < lines.size() ? lines[line] : units.size()))
        fail("CPD returned an out-of-range Studio coordinate: " + occurrence.dump());
      return position;
    };
    const auto first = offset("start", "column"), last = offset("end", "endColumn");
    if (last <= first)
      fail("CPD returned an empty or reversed Studio match: " + occurrence.dump());
    const auto original = std::u16string_view(units).substr(first, last - first);
    const auto trimmed = trimUnits(original);
    if (trimmed.size() == original.size())
      return;
    if (trimmed.empty())
      fail("CPD returned an empty Studio match: " + occurrence.dump());
    const auto begin = static_cast<std::size_t>(trimmed.data() - units.data()),
               end = begin + trimmed.size();
    const auto startLine = coordinates.lineAt(begin), endLine = coordinates.lineAt(end - 1);
    occurrence["detector_range"] = {occurrence.at("start"), occurrence.at("column"),
                                    occurrence.at("end"), occurrence.at("endColumn")};
    occurrence["start"] = startLine;
    occurrence["column"] = begin - lines[startLine - 1] + 1;
    occurrence["end"] = endLine;
    occurrence["endColumn"] = end - lines[endLine - 1] + 1;
  }

private:
  /// Replace the original detector buffer with decoded coordinates on first use.
  std::variant<std::string, cpd::SourceCoordinates> projection;
};
}  // namespace

Json runCpd(const Json& profile, const std::vector<std::string>& paths) {
  return runCpd(profile, paths, sourceSnapshot(paths));
}

Json runCpd(const Json& profile, const std::vector<std::string>& paths, const Snapshot& snapshot,
            const SourceReader& projection) {
  const auto lexable = detectorPaths(profile, paths);
  if (lexable.empty())
    return {{"duplications", Json::array()},
            {"arguments", detectorArguments(profile).at("cpd")},
            {"excludedLexerCount", paths.size()},
            {"status", 0},
            {"stderr", ""}};
  std::map<std::string, std::string> originalPaths;
  CpdSources originals;
  std::unordered_map<std::string, StudioCoordinates> projections;
  ParseXmlOptions parser;
  parser.expectedPaths.emplace().reserve(lexable.size());
  ProcessResult result;
  Json arguments;
  {
    TemporaryDirectory temporary("cpd-file-list-");
    const auto fileList = temporary.path() / "files.txt";
    DetectorOptions options;
    options.fileList = fileList.string();
    arguments = detectorArguments(profile, options).at("cpd");
    std::vector<std::string> inputs;
    const auto language = profile.at("cpd").at("language").get<std::string>();
    const std::string suffix = language == "rust" ? ".rs" : "." + language;
    for (std::size_t i = 0; i < lexable.size(); ++i) {
      const auto& path = lexable[i];
      const auto copy = temporary.path() / (std::to_string(i) + suffix);
      const auto& entry = snapshot.at(path);
      auto contents = projection ? projection(path) : unsuppressedCpdSource(path, entry.source);
      write_text(copy, contents);
      const auto& absolute = originalPaths.emplace(copy.string(), absolutePath(path)).first->second;
      parser.expectedPaths->push_back(absolute);
      originals.add(absolute, entry);
      if (projection)
        projections.try_emplace(absolute, std::move(contents));
      inputs.push_back(copy.string());
    }
    write_text(fileList, joined(inputs, "\n") + "\n");
    const auto binary = profile.at("cpd").at("binary").get<std::string>();
    // capture preserves the diagnostic stderr on nonzero exits. Missing exec
    // is reported separately, as with spawn's ENOENT result in the script.
    std::vector<std::string> argv{binary};
    const auto detectorArgs = strings(arguments);
    argv.insert(argv.end(), detectorArgs.begin(), detectorArgs.end());
    RunOptions launch;
    launch.cwd = REPO_ROOT;
    launch.input = "";
    result = capture(argv, launch);
    if (result.exec_errno == ENOENT)
      fail(binary + " is not installed; install PMD 7.7.0+ or set PMD_BIN");
    if (result.exit_code != 0)
      fail(binary + " exited with status " +
           (result.signal ? std::string("null") : std::to_string(result.exit_code)) + "\n" +
           result.err);
  }
  const auto stderr = jsTrim(result.err);
  static const std::regex failure(R"(\b(?:error|fatal|\w*exception)\b)", std::regex::icase);
  if (std::regex_search(stderr, failure))
    fail("CPD could not lex a " + profile.at("name").get<std::string>() +
         " source outside the configured exclusions:\n" + stderr);
  Json coverage = Json::array();
  if (profile.at("name") == "studio" || profile.value("nativeAudit", false))
    parser.coverage = [&](const std::string& path, std::int64_t count) {
      coverage.push_back({{"path", repoRelativePath(path)}, {"tokens", count}});
    };
  parser.normalizePath = [&](const std::string& path) {
    const auto found = originalPaths.find(path);
    if (found == originalPaths.end())
      fail("CPD returned an unlisted detector input: " + path);
    return found->second;
  };
  auto duplications = parseCpdXml(result.out, parser);
  for (auto& match : duplications)
    for (auto& occurrence : match.at("occurrences")) {
      const auto& path = occurrence.at("path").get_ref<const std::string&>();
      const auto& original = originals.at(path);
      if (projection)
        projections.at(path).trim(occurrence);
      original.range(occurrence);
    }
  requireUnchangedSources(snapshot);
  Json report{{"duplications", std::move(duplications)},
              {"arguments", arguments},
              {"excludedLexerCount", paths.size() - lexable.size()},
              {"status", result.exit_code},
              {"stderr", stderr}};
  if (!coverage.empty())
    report["coverage"] = std::move(coverage);
  return report;
}

std::string repoRelativePath(std::string_view path, std::string_view repoRoot) {
  const auto prefix = std::string(repoRoot) + '/';
  if (path.starts_with(prefix))
    return std::string(path.substr(prefix.size()));
  if (!path.starts_with('/'))
    return std::string(path);
  fail("CPD returned a path outside the repository: " + std::string(path));
}

std::vector<Range> mergeOverlappingRanges(std::vector<Range> ranges) {
  std::sort(ranges.begin(), ranges.end());
  std::vector<Range> merged;
  for (const auto& range : ranges) {
    if (!merged.empty() && range[0] <= merged.back()[1])
      merged.back()[1] = std::max(merged.back()[1], range[1]);
    else
      merged.push_back(range);
  }
  return merged;
}

std::string commonDirectory(const std::vector<std::string>& paths) {
  std::vector<std::string> common;
  bool first = true;
  for (const auto& path : paths) {
    const auto directory = std::filesystem::path(path).parent_path().generic_string();
    auto parts =
        directory.empty() || directory == "." ? std::vector<std::string>{} : split(directory, '/');
    if (first) {
      common = std::move(parts);
      first = false;
      continue;
    }
    std::size_t count = 0;
    while (count < std::min(common.size(), parts.size()) && common[count] == parts[count])
      ++count;
    common.resize(count);
  }
  return joined(common, "/");
}

Json makeHit(std::int64_t lineCount, std::optional<std::int64_t> tokenCount,
             const RangesByFile& rangesByFile, bool mergeRanges) {
  Json files = Json::array();
  std::size_t count = 0;
  for (const auto& [path, ranges] : rangesByFile) {
    auto sorted = ranges;
    if (mergeRanges)
      sorted = mergeOverlappingRanges(std::move(sorted));
    else
      std::sort(sorted.begin(), sorted.end());
    count += sorted.size();
    files.push_back({{"path", path}, {"lines", sorted}});
  }
  std::stable_sort(files.begin(), files.end(), [](const Json& a, const Json& b) {
    return locale_compare(a.at("path").get_ref<const std::string&>(),
                          b.at("path").get_ref<const std::string&>()) < 0;
  });
  std::vector<std::string> paths;
  for (const auto& file : files)
    paths.push_back(file.at("path").get<std::string>());
  const auto shared = commonDirectory(paths);
  const bool crossFile = files.size() > 1;
  Json result{{"kind", crossFile ? "cross-file" : "within-file"}, {"line_count", lineCount}};
  if (tokenCount)
    result["token_count"] = *tokenCount;
  result["file_count"] = files.size();
  result["occurrence_count"] = count;
  if (crossFile) {
    result["highest_shared_directory"] = shared.empty() ? "." : shared;
    result["shared_code_directory"] = shared.empty() ? "shared" : shared;
  }
  result["files"] = std::move(files);
  return result;
}

Json structuralHits(const Json& profile, const Json& duplications,
                    const std::vector<std::string>& scannedPaths, std::string_view repoRoot) {
  const std::unordered_set<std::string> scanned(scannedPaths.begin(), scannedPaths.end());
  Json hits = Json::array();
  for (const auto& duplication : duplications) {
    RangesByFile ranges;
    for (const auto& occurrence : duplication.at("occurrences")) {
      const auto path =
          repoRelativePath(occurrence.at("path").get_ref<const std::string&>(), repoRoot);
      if (!scanned.contains(path) || !profileIncludesPath(profile, path))
        fail("CPD returned a path outside its scope: " + path);
      ranges[path].push_back(
          {occurrence.at("start").get<std::int64_t>(), occurrence.at("end").get<std::int64_t>()});
    }
    std::optional<std::int64_t> tokens;
    if (duplication.contains("tokenCount"))
      tokens = duplication.at("tokenCount").get<std::int64_t>();
    // Two complete fragments can share a physical line of markup or CSS.
    auto hit = makeHit(duplication.at("lineCount").get<std::int64_t>(), tokens, ranges,
                       profile.at("name") != "studio");
    if (duplication.contains("patterns"))
      hit["patterns"] = duplication.at("patterns");
    if (hit.at("occurrence_count").get<std::size_t>() >= 2)
      hits.push_back(std::move(hit));
  }
  return hits;
}

std::int64_t duploLineCount(const Json& hit) {
  const double explicitCount = fieldNumber(hit, "LineCount");
  if (representableInteger(explicitCount) && explicitCount > 0)
    return static_cast<std::int64_t>(explicitCount);
  const double start = fieldNumber(hit, "StartLineNumber1"),
               end = fieldNumber(hit, "EndLineNumber1");
  return representableInteger(start) && representableInteger(end) && end >= start &&
                 representableInteger(end - start + 1)
             ? static_cast<std::int64_t>(end - start + 1)
             : 0;
}

Json duploOccurrence(const Json& hit, int side) {
  const auto suffix = std::to_string(side);
  const auto path = fieldString(hit, "SourceFile" + suffix);
  const double start = fieldNumber(hit, "StartLineNumber" + suffix),
               end = fieldNumber(hit, "EndLineNumber" + suffix);
  if (path.empty() || !representableInteger(start) || !representableInteger(end) || start < 1 ||
      end < start)
    fail("Duplo returned an invalid source range: " + hit.dump());
  return {{"path", path},
          {"start", static_cast<std::int64_t>(start)},
          {"end", static_cast<std::int64_t>(end)}};
}

std::string stripCommentsAndStrings(std::string_view source) {
  const auto units = cpd::toUtf16(source);
  std::u16string result;
  std::size_t index = 0;
  auto at = [&](std::size_t offset) {
    return offset < units.size() ? units[offset] : char16_t{};
  };
  static const std::regex rawPrefix(R"((?:^|[^A-Za-z0-9_])(?:u8|[uUL])?R$)");
  while (index < units.size()) {
    const auto current = at(index), next = at(index + 1);
    if (current == u'/' && next == u'/') {
      while (index < units.size() && at(index) != u'\n')
        ++index;
    } else if (current == u'/' && next == u'*') {
      index += 2;
      while (index < units.size() && !(at(index) == u'*' && at(index + 1) == u'/')) {
        if (at(index) == u'\n')
          result += u'\n';
        ++index;
      }
      index = std::min(units.size(), index + 2);
    } else if (current == u'"' &&
               std::regex_search(cpd::fromUtf16(std::u16string_view(result).substr(
                                     result.size() > 3 ? result.size() - 3 : 0)),
                                 rawPrefix)) {
      ++index;
      std::u16string delimiter;
      while (index < units.size() && at(index) != u'(')
        delimiter += at(index++);
      if (index < units.size())
        ++index;
      const auto closer = std::u16string(u")") + delimiter + u'"';
      const auto end = units.find(closer, index);
      const auto limit = end == std::u16string::npos ? units.size() : end;
      result.append(static_cast<std::size_t>(
                        std::count(units.begin() + static_cast<std::ptrdiff_t>(index),
                                   units.begin() + static_cast<std::ptrdiff_t>(limit), u'\n')),
                    u'\n');
      index = end == std::u16string::npos ? units.size() : end + closer.size();
      result += u' ';
    } else if (current == u'"' || current == u'\'') {
      ++index;
      while (index < units.size() && at(index) != current && at(index) != u'\n') {
        if (at(index) == u'\\')
          ++index;
        ++index;
      }
      if (index < units.size() && at(index) == current)
        ++index;
      result += u' ';
    } else {
      result += current;
      ++index;
    }
  }
  return cpd::fromUtf16(result);
}

Json filterDuploCandidates(const Json& profile, const Json& rawHits,
                           const SourceReader& sourceReader) {
  if (!profile.at("duplo").at("filterNonCode").get<bool>())
    return {{"hits", rawHits}, {"filteredCount", 0}};
  const SourceReader reader =
      sourceReader
          ? sourceReader
          : SourceReader([](const std::string& path) { return read_text(repositoryJoin(path)); });

  /// Cache code and literal evidence while checking line detector matches.
  struct Lines {
    /// Store per-line text after removing non-code content.
    std::vector<std::string> code;
    /// Track line positions containing literals for candidate classification.
    std::set<std::size_t> literals;
  };

  std::map<std::string, Lines> cache;
  auto codeCount = [&](const Json& occurrence, bool literal = false) {
    const auto path = occurrence.at("path").get<std::string>();
    auto entry = cache.find(path);
    if (entry == cache.end()) {
      const auto source = reader(path);
      const auto units = cpd::toUtf16(source);
      Lines lines{split(stripCommentsAndStrings(source), '\n'), {}};
      std::size_t offset = 0, line = 0;
      for (const auto& token : cpd::tokenizeCpp(std::u16string_view(units), true)) {
        while (offset < token.offset)
          if (units[offset++] == u'\n')
            ++line;
        const bool multiline =
            token.kind == "literal" && token.text.find('\n') != std::string::npos;
        while (offset < token.end) {
          if (multiline && !text::whitespace(units[offset]))
            lines.literals.insert(line);
          if (units[offset++] == u'\n')
            ++line;
        }
      }
      entry = cache.emplace(path, std::move(lines)).first;
    }
    const auto& lines = entry->second.code;
    std::int64_t count = 0;
    const auto end = std::min<std::int64_t>(occurrence.at("end").get<std::int64_t>(),
                                            static_cast<std::int64_t>(lines.size()));
    for (auto index = occurrence.at("start").get<std::int64_t>() - 1; index < end; ++index) {
      const auto line = jsTrim(lines[static_cast<std::size_t>(index)]);
      if (literal ? entry->second.literals.contains(static_cast<std::size_t>(index))
                  : !line.empty() && !line.starts_with('#'))
        ++count;
    }
    return count;
  };
  Json hits = Json::array(), embedded = Json::array(), nonCodeRejected = Json::array();
  const auto minimum = profile.at("duplo").at("minLines").get<std::int64_t>();
  for (const auto& hit : rawHits) {
    const std::array<Json, 2> occurrences{duploOccurrence(hit, 1), duploOccurrence(hit, 2)};
    if (codeCount(occurrences[0]) >= minimum && codeCount(occurrences[1]) >= minimum)
      hits.push_back(hit);
    else if (codeCount(occurrences[0], true) >= minimum &&
             codeCount(occurrences[1], true) >= minimum)
      embedded.push_back(hit);
    else
      nonCodeRejected.push_back(
          {{"occurrences", occurrences},
           {"reason", "insufficient authored code or multiline literal content"}});
  }
  const auto filteredCount = nonCodeRejected.size();
  if (profile.at("cpd").at("language") != "cpp")
    return {{"hits", hits}, {"filteredCount", filteredCount}};
  Json candidates = Json::array();
  for (std::size_t index = 0; index < hits.size(); ++index)
    candidates.push_back(
        {{"sourceHitIndex", index},
         {"lineCount", duploLineCount(hits[index])},
         {"occurrences", {duploOccurrence(hits[index], 1), duploOccurrence(hits[index], 2)}}});
  cpd::FilterOptions options;
  options.sourceReader = reader;
  options.consolidate = false;
  auto contextual = cpd::filterCpdCandidates(candidates, options);
  std::set<std::size_t> retained;
  for (const auto& hit : contextual.at("duplications"))
    retained.insert(hit.at("sourceHitIndex").get<std::size_t>());
  Json selected = Json::array();
  for (std::size_t index = 0; index < hits.size(); ++index)
    if (retained.contains(index))
      selected.push_back(hits[index]);
  for (const auto& hit : embedded)
    selected.push_back(hit);
  auto rejected = contextual.at("filtered");
  for (auto& hit : rejected)
    hit.erase("sourceHitIndex");
  return {{"hits", std::move(selected)},
          {"filteredCount", filteredCount},
          {"nonCodeRejected", std::move(nonCodeRejected)},
          {"contextRejected", std::move(rejected)}};
}

namespace {
/// Identify equivalent paired line findings for consolidation.
std::string duploDuplicateKey(const Json& hit) {
  if (hit.contains("Lines") && hit.at("Lines").is_array() && !hit.at("Lines").empty()) {
    std::vector<std::string> lines;
    for (const auto& line : hit.at("Lines"))
      lines.push_back(line.is_null() ? "" : mmltk::tools::js_string(line));
    return std::to_string(duploLineCount(hit)) + '\0' + joined(lines, "\n");
  }
  std::vector<std::string> fields{"locations", std::to_string(duploLineCount(hit))};
  for (const auto* key : {"SourceFile1", "StartLineNumber1", "EndLineNumber1", "SourceFile2",
                          "StartLineNumber2", "EndLineNumber2"})
    fields.push_back(fieldString(hit, key));
  return joined(fields, std::string_view("\0", 1));
}

/// Return the relative ordering of two comparison values.
template <class T>
int comparison(const T& a, const T& b) {
  return a < b ? -1 : a > b ? 1 : 0;
}

/// Apply the common finding order before publishing results.
void sortHits(Json& hits) {
  std::stable_sort(hits.begin(), hits.end(),
                   [](const auto& a, const auto& b) { return compareHits(a, b) < 0; });
}
}  // namespace

Json compactDuploHits(const Json& profile, const Json& rawHits,
                      const std::vector<std::string>& scannedPaths) {
  const std::unordered_set<std::string> scanned(scannedPaths.begin(), scannedPaths.end());

  /// Accumulate related line matches across the scanned files.
  struct Group {
    /// Retain the repeated line count used for this group.
    std::int64_t lineCount = 0;
    /// Collect matching intervals by source path.
    RangesByFile ranges;
    /// Track source positions already represented by the group.
    std::set<std::string> coordinates;
  };

  std::map<std::string, std::size_t> groupIndex;
  std::vector<Group> groups;
  for (const auto& hit : rawHits) {
    const std::array<Json, 2> occurrences{duploOccurrence(hit, 1), duploOccurrence(hit, 2)};
    for (const auto& occurrence : occurrences) {
      const auto path = occurrence.at("path").get<std::string>();
      if (!scanned.contains(path) || !profileIncludesPath(profile, path))
        fail("Duplo returned a path outside its scope: " + path);
    }
    const auto key = duploDuplicateKey(hit);
    const auto [found, inserted] = groupIndex.emplace(key, groups.size());
    if (inserted)
      groups.emplace_back();
    auto& group = groups[found->second];
    group.lineCount = std::max(group.lineCount, duploLineCount(hit));
    for (const auto& occurrence : occurrences) {
      const auto path = occurrence.at("path").get<std::string>();
      const auto start = occurrence.at("start").get<std::int64_t>(),
                 end = occurrence.at("end").get<std::int64_t>();
      const auto identity = path + '\0' + std::to_string(start) + '\0' + std::to_string(end);
      if (group.coordinates.insert(identity).second)
        group.ranges[path].push_back({start, end});
    }
  }
  Json result = Json::array();
  for (const auto& group : groups)
    result.push_back(makeHit(group.lineCount, {}, group.ranges, false));
  return result;
}

int compareHits(const Json& left, const Json& right) {
  if (left.at("kind") != right.at("kind"))
    return left.at("kind") == "cross-file" ? -1 : 1;
  for (const auto* field : {"file_count", "occurrence_count", "line_count"}) {
    const int order =
        comparison(right.at(field).get<std::int64_t>(), left.at(field).get<std::int64_t>());
    if (order)
      return order;
  }
  const int paths = locale_compare(left.at("files")[0].at("path").get_ref<const std::string&>(),
                                   right.at("files")[0].at("path").get_ref<const std::string&>());
  if (paths)
    return paths;
  return comparison(left.at("files")[0].at("lines")[0][0].get<std::int64_t>(),
                    right.at("files")[0].at("lines")[0][0].get<std::int64_t>());
}

Json summarize(const Json& hits) {
  std::set<std::string> files;
  std::size_t cross = 0, within = 0;
  for (const auto& hit : hits) {
    for (const auto& file : hit.at("files"))
      files.insert(file.at("path").get<std::string>());
    if (hit.at("kind") == "cross-file")
      ++cross;
    if (hit.at("kind") == "within-file")
      ++within;
  }
  return {{"hit_count", hits.size()},
          {"cross_file_hits", cross},
          {"within_file_hits", within},
          {"affected_file_count", files.size()}};
}

Suppressions parseInlineSuppressions(std::string_view path, std::string_view source) {
  const auto lines = split(source, '\n');
  const auto [units, starts] = cpd::SourceCoordinates(source);
  Json suppressions = Json::array();
  std::optional<Json> open;
  std::size_t line = 0;
  auto marker = [](std::u16string_view comment,
                   std::u16string_view prefix) -> std::optional<std::string> {
    if (!comment.starts_with(u"//"))
      return {};
    comment = trimUnits(comment.substr(2));
    if (!comment.starts_with(prefix))
      return {};
    comment.remove_prefix(prefix.size());
    // The original marker expression's dot does not span a line terminator.
    const auto reason = trimUnits(comment);
    if (reason.empty() || reason.find_first_of(u"\r\n\u2028\u2029") != std::u16string_view::npos)
      return {};
    return cpd::fromUtf16(reason);
  };
  auto terminator = [](std::u16string_view comment, std::u16string_view prefix) {
    comment = trimUnits(comment.substr(2));
    if (!comment.starts_with(prefix))
      return false;
    if (comment.size() == prefix.size())
      return true;
    const auto next = comment[prefix.size()];
    return !text::word(next);
  };
  const auto location = [&](std::size_t number) {
    return std::string(path) + ':' + std::to_string(number);
  };
  for (const auto& comment : cpd::sourceComments(path, source)) {
    if (!comment.text.starts_with("//"))
      continue;
    while (line + 1 < starts.size() && starts[line + 1] <= comment.offset)
      ++line;
    const auto text = cpd::toUtf16(comment.text);
    if (const auto reason = marker(text, u"CLEANUP-IGNORE:")) {
      const auto prefix =
          trimUnits(std::u16string_view(units).substr(starts[line], comment.offset - starts[line]));
      auto target = line + 1;
      if (prefix.empty()) {
        auto index = line + 1;
        while (index < lines.size()) {
          const auto candidate = jsTrim(lines[index]);
          if (!candidate.empty() && !candidate.starts_with("//"))
            break;
          ++index;
        }
        target = index + 1;
      }
      suppressions.push_back({{"kind", "single"},
                              {"detectors", {"duplo", "cpd"}},
                              {"marker_line", line + 1},
                              {"start_line", target},
                              {"end_line", target},
                              {"reason", *reason}});
      continue;
    }
    auto reason = marker(text, u"CLEANUP-OFF:");
    std::string family = "CLEANUP";
    if (!reason) {
      reason = marker(text, u"CPD-OFF:");
      family = "CPD";
    }
    if (reason) {
      if (open)
        fail("nested cleanup suppression at " + location(line + 1));
      open = Json{
        {"family", family},
        {"detectors", family == "CPD" ? Json::array({"cpd"}) : Json::array({"duplo", "cpd"})},
        {"marker_line", line + 1},
        {"reason", *reason}};
      continue;
    }
    const bool cleanupOn = terminator(text, u"CLEANUP-ON"), cpdOn = terminator(text, u"CPD-ON");
    if (cleanupOn || cpdOn) {
      if (!open || open->at("family") != (cleanupOn ? "CLEANUP" : "CPD"))
        fail("unmatched cleanup suppression terminator at " + location(line + 1));
      suppressions.push_back({{"kind", "range"},
                              {"detectors", open->at("detectors")},
                              {"marker_line", open->at("marker_line")},
                              {"start_line", open->at("marker_line")},
                              {"end_line", line + 1},
                              {"reason", open->at("reason")}});
      open.reset();
    }
  }
  if (open)
    fail("unterminated cleanup suppression at " +
         location(open->at("marker_line").get<std::size_t>()));
  std::stable_sort(suppressions.begin(), suppressions.end(), [](const Json& a, const Json& b) {
    return a.at("start_line") < b.at("start_line") ||
           (a.at("start_line") == b.at("start_line") && a.at("end_line") < b.at("end_line"));
  });
  for (std::size_t index = 1; index < suppressions.size(); ++index)
    if (suppressions[index].at("start_line") <= suppressions[index - 1].at("end_line"))
      fail("overlapping atomic cleanup suppressions at " +
           location(suppressions[index].at("marker_line").get<std::size_t>()));
  Suppressions result;
  if (!suppressions.empty())
    result.emplace(std::string(path), std::move(suppressions));
  return result;
}

Json applyInlineSuppressions(const Json& hits, const Suppressions& suppressions,
                             std::string_view detector) {
  Json remaining = Json::array(), suppressed = Json::array();
  for (const auto& hit : hits) {
    RangesByFile ranges;
    std::size_t occurrences = 0;
    for (const auto& file : hit.at("files")) {
      const auto path = file.at("path").get<std::string>();
      const auto candidates = suppressions.find(path);
      for (const auto& range : file.at("lines")) {
        const auto start = range[0].get<std::int64_t>(), end = range[1].get<std::int64_t>();
        const Json* suppression = nullptr;
        if (candidates != suppressions.end())
          for (const auto& candidate : candidates->second) {
            if (!containsString(candidate.at("detectors"), detector))
              continue;
            if ((candidate.at("kind") == "single" && candidate.at("start_line") == start) ||
                (candidate.at("kind") == "range" &&
                 candidate.at("start_line").get<std::int64_t>() <= start &&
                 end <= candidate.at("end_line").get<std::int64_t>())) {
              suppression = &candidate;
              break;
            }
          }
        if (!suppression) {
          ranges[path].push_back({start, end});
          ++occurrences;
        } else
          suppressed.push_back(
              {{"detector", detector},
               {"path", path},
               {"lines", range},
               {"marker_line", suppression->at("marker_line")},
               {"suppression_kind", suppression->at("kind")},
               {"suppression_lines", {suppression->at("start_line"), suppression->at("end_line")}},
               {"reason", suppression->at("reason")}});
      }
    }
    if (occurrences >= 2) {
      std::optional<std::int64_t> tokens;
      if (hit.contains("token_count"))
        tokens = hit.at("token_count").get<std::int64_t>();
      auto retained = makeHit(hit.at("line_count").get<std::int64_t>(), tokens, ranges, false);
      if (hit.contains("patterns"))
        retained["patterns"] = hit.at("patterns");
      remaining.push_back(std::move(retained));
    }
  }
  return {{"hits", std::move(remaining)}, {"suppressed", std::move(suppressed)}};
}

void requireAtomicSuppressionUse(const Json& suppressedOccurrences) {
  std::map<std::string, std::set<std::int64_t>> uses;
  for (const auto& occurrence : suppressedOccurrences) {
    const auto detector = occurrence.at("detector").get<std::string>(),
               path = occurrence.at("path").get<std::string>();
    const auto marker = mmltk::tools::js_string(occurrence.at("marker_line"));
    auto& starts = uses[detector + '\0' + path + '\0' + marker];
    starts.insert(occurrence.at("lines")[0].get<std::int64_t>());
    if (starts.size() > 1)
      fail("cleanup suppression at " + path + ':' + marker + " hides multiple local " + detector +
           " starts; split it into atomic inline suppressions");
  }
}

Json parseDuploJson(std::string_view text) {
  // JSON.parse does not admit a BOM before a value (even though XML does).
  // nlohmann's parser otherwise accepts a leading UTF-8 BOM automatically.
  if (text.starts_with("\xef\xbb\xbf") && !jsTrim(text).empty())
    fail("Duplo returned invalid JSON: unexpected byte order mark");
  auto hits = jsTrim(text).empty() ? Json::array() : Json::parse(text);
  if (hits.is_null())
    hits = Json::array();
  if (!hits.is_array())
    fail("Duplo JSON output is not an array");
  return hits;
}

namespace {
/// Describe selected files and exclusions for the report’s scan scope.
Json scopeMetadata(const Json& profile, const Json& files) {
  const Json commands{{"tracked", INVENTORY_COMMANDS.at("tracked")},
                      {"untracked_unignored", INVENTORY_COMMANDS.at("untracked")},
                      {"worktree_deleted", INVENTORY_COMMANDS.at("deleted")}};
  if (profile.at("name") == "cpp") {
    return {{"tracked_file_source", INVENTORY_COMMANDS.at("tracked")},
            {"included_suffixes", profile.at("includedSuffixes")},
            {"excluded_path_prefixes", profile.at("excludedPrefixes")},
            {"tracked_cpp_file_count", files.at("candidates").size()},
            {"excluded_third_party_file_count", files.at("excludedByPrefix").size()},
            {"scanned_file_count", files.at("scannedFiles").size()},
            {"worktree_deleted_cpp_files", files.at("deletedFiles")},
            {"missing_tracked_cpp_files", Json::array()},
            {"inventory_commands", commands},
            {"tracked_candidate_file_count", files.at("trackedCandidateCount")},
            {"untracked_unignored_candidate_file_count", files.at("untrackedCandidateCount")},
            {"excluded_generated_output_files", Json::array()}};
  }
  Json result{{"inventory_commands", commands},
              {"inclusion_rule", profile.at("includedDescription")},
              {"exclusion_rules", profile.at("exclusionRules")},
              {"excluded_path_prefixes", profile.at("excludedPrefixes")},
              {"tracked_candidate_file_count", files.at("trackedCandidateCount")},
              {"untracked_unignored_candidate_file_count", files.at("untrackedCandidateCount")},
              {"worktree_deleted_candidate_file_count", files.at("deletedFiles").size()},
              {"excluded_by_prefix_file_count", files.at("excludedByPrefix").size()},
              {"excluded_generated_output_file_count", files.at("excludedGeneratedOutput").size()},
              {"excluded_generated_output_files", files.at("excludedGeneratedOutput")},
              {"scanned_file_count", files.at("scannedFiles").size()}};
  result[profile.at("inventoryLabels").at("deleted").get<std::string>()] = files.at("deletedFiles");
  result[profile.at("inventoryLabels").at("missing").get<std::string>()] = Json::array();
  result["included_prefix"] = profile.at("includedPrefix");
  if (profile.contains("includedFiles"))
    result["included_files"] = profile.at("includedFiles");
  result["included_suffixes"] = profile.at("includedSuffixes");
  result["retained_generated_paths"] = profile.at("retainedGeneratedPaths");
  result["generated_output_exclusion_patterns"] = profile.at("generatedOutputPatterns");
  result["excluded_by_prefix_files"] = files.at("excludedByPrefix");
  result[profile.at("inventoryLabels").at("all").get<std::string>()] =
      files.at("candidates").size();
  return result;
}

/// Express operation duration in seconds for diagnostic evidence.
std::string elapsedSeconds(std::chrono::steady_clock::time_point start) {
  const auto elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  std::ostringstream formatted;
  formatted << std::fixed << std::setprecision(1) << elapsed;
  return formatted.str();
}
}  // namespace

Json buildReport(const Json& input, const Clock& clock) {
  const auto& profile = input.at("profile");
  const auto& duplo = input.at("duplo");
  const auto& cpd = input.at("cpd");
  const auto& codeOnly = input.at("codeOnlyDuplo");
  Json duploReport{{"binary", profile.at("duplo").at("binary")},
                   {"arguments", duplo.at("arguments")},
                   {"min_lines", profile.at("duplo").at("minLines")},
                   {"content_filter", profile.at("duplo").at("contentFilter")},
                   {"non_code_hits_filtered", codeOnly.at("filteredCount")},
                   {"non_code_rejected", codeOnly.value("nonCodeRejected", Json::array())},
                   {"context_filter_rejected", codeOnly.value("contextRejected", Json::array())},
                   {"threads", input.value("threads", Json(availableThreads()))},
                   {"status", duplo.at("status")},
                   {"stderr", duplo.at("stderr")}};
  if (duplo.contains("hits"))
    duploReport["raw_hits"] = duplo.at("hits");
  Json cpdReport{{"binary", profile.at("cpd").at("binary")},
                 {"arguments", cpd.at("arguments")},
                 {"language", profile.at("cpd").at("language")},
                 {"min_tokens", profile.at("cpd").at("minTokens")},
                 {"flags", profile.at("cpd").at("flags")}};
  if (profile.at("cpd").at("language") == "cpp") {
    cpdReport["excluded_non_cpp_prefixes"] = profile.at("detectorExcludedPrefixes");
    cpdReport["excluded_non_cpp_file_count"] = cpd.at("excludedLexerCount");
  } else {
    cpdReport["excluded_lexer_prefixes"] = profile.at("detectorExcludedPrefixes");
    cpdReport["excluded_lexer_file_count"] = cpd.at("excludedLexerCount");
  }
  cpdReport["status"] = cpd.at("status");
  cpdReport["stderr"] = cpd.at("stderr");
  return {{"generated_at",
           clock ? clock()
                 : utc_timestamp(TimestampFormat::javascript, "cannot format cleanup report time")},
          {"profile", profile.at("name")},
          {"purpose", profile.at("purpose")},
          {"scope", scopeMetadata(profile, input.at("files"))},
          {"duplo", std::move(duploReport)},
          {"cpd", std::move(cpdReport)},
          {"hit_order",
           {"cross-file before within-file", "higher file count", "higher occurrence count",
            "higher line count"}},
          {"summary", summarize(input.at("hits"))},
          {"structural_summary", summarize(input.at("structuralHitsAfterSuppression"))},
          {"inline_duplication_suppression",
           {{"markers",
             {"// CLEANUP-IGNORE: <false-positive reason>",
              "// CLEANUP-OFF: <false-positive reason> ... // CLEANUP-ON",
              "// CPD-OFF: <false-positive reason> ... // CPD-ON"}},
            {"policy",
             "Inline and atomic: one comment targets one occurrence, and one bounded range "
             "encloses exactly one multi-line occurrence."},
            {"suppressed_duplo_occurrences", input.at("duploSuppression").at("suppressed")},
            {"suppressed_cpd_occurrences", input.at("cpdSuppression").at("suppressed")}}},
          {"hits", input.at("hits")},
          {"structural_hits", input.at("structuralHitsAfterSuppression")}};
}

namespace {
/// Project full findings to the concise locations and sizes needed for review.
Json targets(const Json& report) {
  Json result{{"hits", Json::array()}, {"structural_hits", Json::array()}};
  for (const auto* kind : {"hits", "structural_hits"})
    for (const auto& hit : report.at(kind)) {
      Json concise = Json::object();
      if (hit.contains("token_count"))
        concise["token_count"] = hit.at("token_count");
      else
        concise["line_count"] = hit.at("line_count");
      if (hit.contains("patterns"))
        concise["patterns"] = hit.at("patterns");
      if (hit.contains("language"))
        concise["language"] = hit.at("language");
      concise["files"] = hit.at("files");
      result[kind].push_back(std::move(concise));
    }
  if (report.contains("component_hits"))
    result["component_hits"] = report.at("component_hits");
  return result;
}
}  // namespace

std::string serializeReport(const Json& report) {
  auto result = targets(report);
  if (report.contains("studio"))
    result["studio"] = targets(report.at("studio"));
  return json_dump(result, 2) + '\n';
}

Json rejectionReport(const Json& previous, const Json& report, const Json& filteredCpd) {
  auto diagnostics = report;
  diagnostics.erase("hits");
  diagnostics.erase("structural_hits");
  if (auto studio = diagnostics.find("studio"); studio != diagnostics.end())
    for (const auto* key : {"hits", "structural_hits", "component_hits"})
      studio->erase(key);
  Json rejected = Json::array();
  for (const auto& duplication : filteredCpd.at("filtered")) {
    auto occurrences = duplication.at("occurrences");
    for (auto& occurrence : occurrences)
      occurrence["path"] = repoRelativePath(occurrence.at("path").get_ref<const std::string&>());
    Json entry{{"reason", duplication.at("reason")}};
    if (duplication.contains("tokenCount"))
      entry["token_count"] = duplication.at("tokenCount");
    entry["occurrences"] = std::move(occurrences);
    rejected.push_back(std::move(entry));
  }
  diagnostics["cpd_candidate_filter"] = {{"enabled", report.at("cpd").at("language") == "cpp"},
                                         {"maximum_tokens", nullptr},
                                         {"indexed_files", filteredCpd.at("indexedFiles")},
                                         {"rejected", std::move(rejected)}};
  Json result = previous.is_object() ? previous : Json::object();
  result[report.at("profile").get<std::string>()] = std::move(diagnostics);
  return result;
}

void writeAtomic(const std::filesystem::path& path, std::string_view contents) {
  const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
  std::filesystem::create_directories(parent);
  std::string pattern = (parent / ".cleanup-XXXXXX").string();
  if (!::mkdtemp(pattern.data()))
    throw std::system_error(errno, std::generic_category(), "mkdtemp cleanup publication");

  /// Reclaim temporary detector inputs when leaving scope.
  struct RemoveDirectory {
    /// Identify the scratch tree owned by this cleanup guard.
    std::filesystem::path path;

    /// Attempt to remove the owned directory during unwinding.
    ~RemoveDirectory() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } remove{pattern};

  const auto temporary = remove.path / path.filename();
  write_text(temporary, contents);
  std::filesystem::rename(temporary, path);
}

namespace {
/// Derive Studio detector settings from shared frontend exclusions.
Json studioProfile(const Json& frontend) {
  auto profile = AUTHORED_PROFILE;
  profile["includedPrefix"] = "";
  profile["name"] = "studio";
  profile["includedDescription"] =
      "First-party tracked and untracked-unignored Studio templates, embedded styles and SCSS";
  profile["includedSuffixes"] = {".studio.html", ".scss"};
  profile["exclusionRules"] = frontend.at("exclusionRules");
  profile["retainedGeneratedPaths"] = Json::array();
  profile["inventoryLabels"] = {{"all", "candidate_studio_file_count"},
                                {"deleted", "worktree_deleted_studio_files"},
                                {"missing", "missing_candidate_studio_files"}};
  for (const auto* field : {"duplo", "cpd", "detectorExcludedPrefixes"})
    profile[field] = frontend.at(field);
  profile["duplo"]["contentFilter"] =
      "authored lines excluding comments, blank lines, closing tags and block delimiters";
  return profile;
}

/// Evaluate authored Studio inputs and attach language-specific evidence.
Json analyzeStudio(const Json& profile, const Json& files, const Snapshot& snapshot) {
  const auto paths = strings(files.at("scannedFiles"));
  std::string input;
  for (const auto& path : paths) {
    const auto& source = snapshot.at(path).source;
    input += std::to_string(source.size()) + " " + path + '\n';
    input += source;
  }
  const std::vector<std::string> args{
    "run", "--quiet",  "--locked", "--manifest-path", "studio-compiler/Cargo.toml",
    "--",  "--cleanup"};
  const auto result =
      runCommand("cargo", args, std::move(input), {}, REPO_ROOT / "src/frontend/iced");
  auto report = Json::parse(result.out);
  auto& inventory = report.at("inventory");
  if (!inventory.is_array() || inventory.size() != paths.size() ||
      !report.at("component_hits").is_array())
    fail("Studio parser returned incomplete coverage");
  std::map<std::string, std::string> sheets;
  std::map<std::string, std::vector<std::int64_t>> meaningful;
  std::vector<std::string> markup, styles;
  for (std::size_t index = 0; index < paths.size(); ++index) {
    const auto& path = paths[index];
    auto& entry = inventory.at(index);
    const auto& source = snapshot.at(path);
    const bool isTemplate = path.ends_with(".studio.html");
    if (entry.at("path") != path || entry.at("bytes") != source.source.size() ||
        entry.at("template") != isTemplate || !entry.at("styles").is_array())
      fail("Studio parser inventory mismatch for " + path);
    if (isTemplate)
      markup.push_back(path);
    if (!entry.at("styles").empty()) {
      styles.push_back(path);
      sheets.emplace(path, std::move(entry.at("css").get_ref<std::string&>()));
    } else if (!isTemplate)
      fail("Studio parser omitted stylesheet " + path);
    entry.erase("css");
    entry["sha256"] = source.sha256;
    auto lines = entry.at("meaningful_lines").get<std::vector<std::int64_t>>();
    entry["meaningful_lines"] = lines.size();
    meaningful.emplace(path, std::move(lines));
  }
  report["scope"] = scopeMetadata(profile, files);
  report["scope"]["template_count"] = markup.size();
  report["scope"]["stylesheet_count"] = styles.size();
  report["scope"]["embedded_style_count"] = styles.size() - (paths.size() - markup.size());
  report["parser"] = {{"program", "mmltk-studio-compiler"},
                      {"arguments", args},
                      {"status", result.exit_code},
                      {"stderr", result.err},
                      {"columns", "one-based Unicode scalars, end exclusive"}};
  const auto executable =
      std::filesystem::path(env("CARGO_TARGET_DIR")) / "debug/mmltk-studio-compiler";
  if (std::filesystem::is_regular_file(executable))
    report["parser"]["executable_sha256"] = FileHasher{}(executable);
  report["component_count"] = report.at("component_hits").size();
  auto duplo = runDuplo(profile, paths);
  Json retained = Json::array(), rejected = Json::array();
  const auto minimum = profile.at("duplo").at("minLines").get<std::int64_t>();
  for (const auto& hit : duplo.at("hits")) {
    bool keep = true;
    Json counts = Json::array();
    for (const auto side : {1, 2}) {
      const auto occurrence = duploOccurrence(hit, side);
      const auto& lines = meaningful.at(occurrence.at("path").get_ref<const std::string&>());
      const auto count =
          std::upper_bound(lines.begin(), lines.end(), occurrence.at("end").get<std::int64_t>()) -
          std::lower_bound(lines.begin(), lines.end(), occurrence.at("start").get<std::int64_t>());
      counts.push_back(count);
      if (count < minimum)
        keep = false;
    }
    if (keep)
      retained.push_back(hit);
    else
      rejected.push_back(
          {{"hit", hit}, {"meaningful_lines", counts}, {"reason", "insufficient authored lines"}});
  }
  report["hits"] = compactDuploHits(profile, retained, paths);
  sortHits(report.at("hits"));
  report["summary"] = summarize(report.at("hits"));
  Json raw = std::move(duplo.at("hits"));
  duplo.erase("hits");
  duplo["raw_hits"] = std::move(raw);
  duplo["non_code_rejected"] = std::move(rejected);
  duplo["configuration"] = profile.at("duplo");
  report["duplo"] = std::move(duplo);
  Json matches = Json::array();
  auto scan = [&](const std::string& language, const std::vector<std::string>& sources,
                  const SourceReader& projection) {
    auto detector = profile;
    detector["cpd"]["language"] = language;
    auto cpdResult = runCpd(detector, sources, snapshot, projection);
    auto groups = structuralHits(detector, cpdResult.at("duplications"), sources);
    for (auto& hit : groups) {
      hit["language"] = language;
      matches.push_back(std::move(hit));
    }
    for (auto& group : cpdResult.at("duplications"))
      for (auto& occurrence : group.at("occurrences"))
        occurrence["path"] = repoRelativePath(occurrence.at("path").get_ref<const std::string&>());
    cpdResult["configuration"] = detector.at("cpd");
    report["cpd"][language] = std::move(cpdResult);
  };
  scan("html", markup, [&](const std::string& path) { return snapshot.at(path).source; });
  scan("css", styles, [&](const std::string& path) { return sheets.at(path); });
  sortHits(matches);
  report["structural_summary"] = summarize(matches);
  report["structural_hits"] = std::move(matches);
  return report;
}

/// Identify the native producer responsible for reusable audit data.
Json nativeProducer() {
  const auto executable = executable_path();
  FileHasher digest;
  Json result{{"executable", executable.string()},
              {"executable_sha256", digest(executable)},
              {"module", "mmltk.tools.generate_cleanup_json"},
              {"source", "tools/cleanup/generate_cleanup_json.cpp"}};
  const auto inputs = executable.parent_path() / ".inputs.sha256";
  if (std::filesystem::is_regular_file(inputs))
    result["tools_inputs_sha256"] = trim(read_text(inputs));
  return result;
}
}  // namespace

Json generateReport(const Json& profile, const GenerateReportOptions& options) {
  const auto started = std::chrono::steady_clock::now();
  const auto inputs = options.inventoryInputs ? *options.inventoryInputs : collectInventoryInputs();
  const auto files = buildInventory(profile, inputs, options.pathAvailable);
  const auto paths = strings(files.at("scannedFiles"));
  const auto snapshot = sourceSnapshot(paths);
  const auto duploPaths = detectorPaths(profile, paths);
  const auto externalStarted = std::chrono::steady_clock::now();
  Snapshot studioSnapshot;
  std::future<Json> studio;
  if (profile.at("name") == "frontend") {
    auto settings = studioProfile(profile);
    auto modules = buildInventory(settings, inputs, options.pathAvailable);
    studioSnapshot = sourceSnapshot(strings(modules.at("scannedFiles")));
    studio = std::async(std::launch::async, [settings = std::move(settings),
                                             modules = std::move(modules), &studioSnapshot] {
      return analyzeStudio(settings, modules, studioSnapshot);
    });
  }
  // Both detector processes run concurrently. Future destruction joins even
  // when CPD rejects coverage, so no process outlives this analysis invocation.
  auto duploFuture = std::async(std::launch::async, [&] { return runDuplo(profile, duploPaths); });
  const auto cpdResult = runCpd(profile, paths, snapshot);
  const auto duplo = duploFuture.get();
  auto authored = studio.valid() ? studio.get() : Json(nullptr);
  const auto externalSeconds = elapsedSeconds(externalStarted);
  const SourceReader relativeReader = [&](const std::string& path) {
    return snapshot.at(path).source;
  };
  std::map<std::string, const SnapshotEntry*> absoluteSources;
  for (const auto& [path, entry] : snapshot)
    absoluteSources.emplace(absolutePath(path), &entry);
  const auto codeOnly = filterDuploCandidates(profile, duplo.at("hits"), relativeReader);
  auto rawDuplo = compactDuploHits(profile, codeOnly.at("hits"), paths);
  sortHits(rawDuplo);
  Json filteredCpd;
  if (profile.at("cpd").at("language") == "cpp") {
    cpd::FilterOptions filter;
    filter.sourceReader = [&](const std::string& path) {
      return absoluteSources.at(path)->source;
    };
    filteredCpd = cpd::filterCpdCandidates(cpdResult.at("duplications"), filter);
  } else
    filteredCpd = {{"duplications", cpdResult.at("duplications")},
                   {"filtered", Json::array()},
                   {"reasons", Json::object()},
                   {"indexedFiles", 0}};
  auto rawCpd = structuralHits(profile, filteredCpd.at("duplications"), paths);
  sortHits(rawCpd);
  Suppressions suppressions;
  for (const auto& path : paths) {
    auto parsed = parseInlineSuppressions(path, snapshot.at(path).source);
    suppressions.merge(parsed);
  }
  auto duploSuppression = applyInlineSuppressions(rawDuplo, suppressions, "duplo");
  auto cpdSuppression = applyInlineSuppressions(rawCpd, suppressions, "cpd");
  auto suppressed = duploSuppression.at("suppressed");
  for (const auto& occurrence : cpdSuppression.at("suppressed"))
    suppressed.push_back(occurrence);
  requireAtomicSuppressionUse(suppressed);
  sortHits(duploSuppression["hits"]);
  sortHits(cpdSuppression["hits"]);
  const Json input{{"profile", profile},
                   {"files", files},
                   {"duplo", duplo},
                   {"cpd", cpdResult},
                   {"codeOnlyDuplo", codeOnly},
                   {"hits", duploSuppression.at("hits")},
                   {"structuralHitsAfterSuppression", cpdSuppression.at("hits")},
                   {"duploSuppression", duploSuppression},
                   {"cpdSuppression", cpdSuppression}};
  auto report = buildReport(input, options.clock);
  if (!authored.is_null())
    report["studio"] = std::move(authored);
  report["producer"] = nativeProducer();
  const auto output = profile.at("output").get<std::string>();
  const auto outputPath = repositoryJoin(output);
  const auto rejectedPath = outputPath.parent_path() / "rejected.json";
  const auto previous =
      std::filesystem::exists(rejectedPath) ? read_json(rejectedPath) : Json::object();
  const auto rejectedContents = json_dump(rejectionReport(previous, report, filteredCpd), 2) + '\n';
  const auto contents = serializeReport(report);
  requireUnchangedSources(snapshot);
  requireUnchangedSources(studioSnapshot);
  writeAtomic(rejectedPath, rejectedContents);
  writeAtomic(outputPath, contents);
  std::cout << "wrote " << output << '\n';
  if (profile.at("name") == "cpp") {
    std::cout << "scanned " << paths.size() << " tracked C/C++/CUDA files\n"
              << "excluded " << files.at("excludedByPrefix").size()
              << " tracked third-party files\n";
  } else {
    std::cout << "scanned " << paths.size()
              << (profile.at("cpd").at("language") == "cpp" ? " native tool and wrapper files\n"
                                                            : " Iced Rust files\n")
              << "excluded "
              << files.at("excludedByPrefix").size() + files.at("excludedGeneratedOutput").size()
              << " out-of-scope files\n";
  }
  std::cout << "Duplo: " << report.at("summary").at("cross_file_hits") << " cross-file and "
            << report.at("summary").at("within_file_hits") << " within-file groups\n"
            << "CPD: " << report.at("structural_summary").at("cross_file_hits")
            << " cross-file and " << report.at("structural_summary").at("within_file_hits")
            << " within-file groups\n";
  if (profile.at("cpd").at("language") == "cpp")
    std::cout << "CPD candidate filter: " << filteredCpd.at("filtered").size()
              << " rejected; details in cleanup/rejected.json\n";
  if (const auto it = report.find("studio"); it != report.end()) {
    const auto& scope = it->at("scope");
    std::cout << "Studio scanned " << scope.at("template_count") << " templates and "
              << scope.at("stylesheet_count") << " stylesheets ("
              << scope.at("embedded_style_count") << " embedded). Duplo found "
              << it->at("summary").at("hit_count") << " groups, CPD found "
              << it->at("structural_summary").at("hit_count") << " and the Studio parser found "
              << it->at("component_count") << ".\n";
  }
  std::cout << "timing: detectors " << externalSeconds << "s, total " << elapsedSeconds(started)
            << "s\n";
  return report;
}

namespace {
/// Invalidate cached data when the audit representation changes.
constexpr int auditSchema = 1;

// The checksum binds a complete serialized value to its lookup key, including
// the producer. A copied, edited or truncated record is a miss. No report,
// coordinate verification or review verdict is ever a cache input.
/// Cache intermediate native analysis independently of review decisions.
class AuditCache {
public:
  /// Select a cache beside the report and bind it to the producer.
  AuditCache(const fs::path& output, const Json& producer)
      : root(output.parent_path() / ".native-audit"),
        producerKey(sha256(Json::array({auditSchema, producer}).dump())) {}

  /// Distinguish cached artifact kinds and their complete input identities.
  std::string key(std::string_view kind, const Json& inputs) const {
    return std::string(kind) + "-" + sha256(Json::array({producerKey, inputs}).dump());
  }

  /// Return a validated cached object or null for missing or corrupt records.
  Json read(const std::string& key) const {
    const auto path = root / key;
    if (!regular_file(path))
      return nullptr;
    const auto record = read_text(path);
    if (record.size() < 66 || record[64] != '\n')
      return nullptr;
    const auto payload = std::string_view(record).substr(65);
    if (checksum(key, payload) != std::string_view(record).substr(0, 64))
      return nullptr;
    auto parsed = Json::parse(payload, nullptr, false);
    if (!parsed.is_object())
      return nullptr;
    return parsed;
  }

  /// Queue a checksummed result without immediately replacing stored evidence.
  void stage(const std::string& key, const Json& result) {
    auto payload = json_dump(result);
    payload.insert(0, checksum(key, payload) + '\n');
    pending.emplace_back(root / key, std::move(payload));
  }

  /// Atomically write each queued record to its final path.
  void publish() const {
    for (const auto& [path, contents] : pending)
      writeAtomic(path, contents);
  }

private:
  /// Bind the payload digest to the requested cache key.
  static std::string checksum(std::string_view key, std::string_view payload) {
    Sha256 digest;
    digest.field(key);
    digest.append(payload);
    return digest.finish();
  }

  /// Directory holding cached analysis records near the report.
  fs::path root;
  /// Digest combining the audit schema and producer metadata.
  std::string producerKey;
  /// Retain serialized records until publication is authorized.
  std::vector<std::pair<fs::path, std::string>> pending;
};

/// Describe the detector inputs that determine whether results are reusable.
Json detectorIdentity(const Json& profile, const std::string& name) {
  const auto binary = profile.at(name).at("binary").get<std::string>();
  fs::path executable;
  const auto locate = [&](const fs::path& candidate) {
    if (::access(candidate.c_str(), X_OK) != 0)
      return errno;
    if (!regular_file(candidate))
      return EACCES;
    executable = fs::canonical(candidate);
    return 0;
  };
  const auto error =
      binary.contains('/') ? locate(binary) : search_executable(env("PATH"), binary, locate);
  if (error)
    throw std::system_error(error, std::generic_category(), "cannot resolve " + binary);
  // Duplo prints its version in the help banner, exiting with status 1.
  const auto version =
      name == "duplo" ? runCommand(binary, {"--help"}, {}, {1}) : runCommand(binary, {"--version"});
  const auto banner = version.out + '\n' + version.err;
  std::smatch match;
  if (!std::regex_search(banner, match,
                         std::regex(name == "duplo" ? R"(\bDuplo\s+(\S+))" : R"(\bPMD\s+(\S+))")))
    fail("cannot determine version of " + binary);
  FileHasher hash;
  Json identity{{"binary", binary},
                {"executable", executable.string()},
                {"executable_sha256", hash(executable)},
                {"version", match[1].str()},
                {"language", profile.at("cpd").at("language")},
                {"arguments", detectorArguments(profile).at(name)}};
  // The PMD executable is a launcher. Include the implementation and language
  // jars in the detector signature even if the advertised version is unchanged.
  const auto libraries = executable.parent_path().parent_path() / "lib";
  if (name == "cpd" && executable.parent_path().filename() == "bin" &&
      fs::is_directory(libraries)) {
    std::map<std::string, std::string> jars;
    for (const auto& entry : fs::directory_iterator(libraries))
      if (entry.path().extension() == ".jar")
        jars.emplace(entry.path().filename().string(), hash(entry.path()));
    identity["libraries_sha256"] = sha256(Json(jars).dump());
  }
  identity["signature"] = sha256(identity.dump());
  return identity;
}

/// Collect declaration classifications and their cache reuse count.
struct RawClassifications {
  /// Retain classified source occurrences for raw review.
  Json candidates = Json::array();
  /// Count classifications obtained from previous compatible analyses.
  std::size_t reused = 0;
};

/// Classify snapshot sources with shared macro conflicts and optional cache reuse.
RawClassifications classifyRawSources(const std::vector<std::string>& paths,
                                      const Snapshot& snapshot, AuditCache* cache) {
  /// Pair one file’s classification data with its storage identity.
  struct File {
    /// Identify this source’s reusable classification inputs.
    std::string key;
    /// Hold cached or freshly computed declaration evidence.
    Json record;
  };

  std::vector<File> files;
  files.reserve(paths.size());
  declarations::Options classification;
  Sha256 definitions;
  for (const auto& path : paths) {
    const auto& source = snapshot.at(path);
    auto& file = files.emplace_back();
    if (cache) {
      file.key = cache->key("declarations", Json::array({"cpp", path, source.sha256}));
      file.record = cache->read(file.key);
    }
    if (file.record.is_null())
      file.record["conflicts"] = declarations::conflictingMacros(path, source.source);
    if (!file.record.at("conflicts").empty()) {
      definitions.field(path);
      definitions.field(source.sha256);
      for (const auto& name : file.record.at("conflicts"))
        classification.macroConflicts.insert(name.get<std::string>());
    }
  }
  const auto dependencies = definitions.finish();
  RawClassifications classified;
  for (std::size_t index = 0; index < paths.size(); ++index) {
    const auto& path = paths[index];
    auto& [key, record] = files[index];
    if (!record.contains("candidates") ||
        (record.contains("definitions") && record.at("definitions") != dependencies)) {
      auto analysis =
          declarations::classifyDeclarations(path, snapshot.at(path).source, classification);
      record["candidates"] = std::move(analysis.candidates);
      if (cache) {
        if (analysis.dependsOnMacroConflicts)
          record["definitions"] = dependencies;
        cache->stage(key, record);
      }
    } else
      ++classified.reused;
    for (auto& candidate : record.at("candidates"))
      classified.candidates.push_back(std::move(candidate));
  }
  return classified;
}

/// Fail the raw audit when the token detector reports an unsuccessful run.
void requireRawCpdSuccess(const Json& cpdResult) {
  if (cpdResult.at("status") != 0)
    fail("CPD raw scan exited with status " + mmltk::tools::js_string(cpdResult.at("status")) +
         '\n' + cpdResult.at("stderr").get<std::string>());
}

/// Combine raw detector evidence, source identities and classification results.
Json buildRawReport(const Json& profile, const std::vector<std::string>& paths,
                    const Json& cpdResult, const Snapshot& snapshot, Json classified) {
  CpdSources sources;
  for (const auto& path : paths)
    sources.add(path, snapshot.at(path));
  auto matches = cpdResult.at("duplications");
  auto compareOccurrence = [](const Json& a, const Json& b) {
    const auto paths = locale_compare(a.at("path").get_ref<const std::string&>(),
                                      b.at("path").get_ref<const std::string&>(), true);
    if (paths)
      return paths;
    for (const auto& [field, fallback] : {std::pair{"start", 0}, std::pair{"column", 1},
                                          std::pair{"end", 0}, std::pair{"endColumn", 0}}) {
      const auto value = comparison(a.value(field, std::int64_t{fallback}),
                                    b.value(field, std::int64_t{fallback}));
      if (value)
        return value;
    }
    return 0;
  };
  for (auto& match : matches)
    std::stable_sort(match["occurrences"].begin(), match["occurrences"].end(),
                     [&](const Json& a, const Json& b) { return compareOccurrence(a, b) < 0; });
  std::stable_sort(matches.begin(), matches.end(), [](const Json& a, const Json& b) {
    const auto& left = a.at("occurrences")[0];
    const auto& right = b.at("occurrences")[0];
    const auto paths = locale_compare(left.at("path").get_ref<const std::string&>(),
                                      right.at("path").get_ref<const std::string&>(), true);
    if (paths)
      return paths < 0;
    const auto starts =
        comparison(left.at("start").get<std::int64_t>(), right.at("start").get<std::int64_t>());
    if (starts)
      return starts < 0;
    const auto columns =
        comparison(left.value("column", std::int64_t{1}), right.value("column", std::int64_t{1}));
    if (columns)
      return columns < 0;
    const auto tokens =
        comparison(a.at("tokenCount").get<std::int64_t>(), b.at("tokenCount").get<std::int64_t>());
    if (tokens)
      return tokens < 0;
    return locale_compare(json_dump(a), json_dump(b), true) < 0;
  });
  Json rawMatches = Json::array();
  for (auto& match : matches) {
    auto& occurrences = match.at("occurrences");
    for (auto& occurrence : occurrences) {
      const auto path = repoRelativePath(occurrence.at("path").get_ref<const std::string&>());
      occurrence = declarations::sourceOccurrence(path, sources.at(path), std::move(occurrence));
    }
    rawMatches.push_back({{"id", rawMatches.size() + 1},
                          {"token_count", match.at("tokenCount")},
                          {"line_count", match.at("lineCount")},
                          {"occurrences", std::move(occurrences)}});
  }
  const auto classifiedCount = classified.size();
  return {{"format", 1},
          {"purpose",
           "Unfiltered CPD evidence and independent declaration context; not a "
           "behavior-duplication verdict"},
          {"inventory", paths},
          {"detector",
           {{"binary", profile.at("cpd").at("binary")},
            {"arguments", detectorArguments(profile).at("cpd")},
            {"min_tokens", profile.at("cpd").at("minTokens")},
            {"status", cpdResult.at("status")},
            {"stderr", cpdResult.at("stderr")},
            {"context_filter", false},
            {"inline_suppressions", false},
            {"sequence_skipping", false}}},
          {"raw_matches", std::move(rawMatches)},
          {"classified_context", std::move(classified)},
          {"summary",
           {{"files", paths.size()},
            {"raw_matches", cpdResult.at("duplications").size()},
            {"classified_candidates", classifiedCount}}}};
}

/// Verify line detector excerpts against the original source.
class DuploSource {
public:
  /// Decode source coordinates and exclude a trailing empty sentinel row.
  explicit DuploSource(std::string_view source)
      : coordinates(source),
        rows(coordinates.lines.size() -
             (coordinates.lines.back() == coordinates.units.size() ? 1 : 0)) {}

  /// Record excerpt hashes and alternative locations for unconfirmed ranges.
  Json verify(Json location, const std::vector<std::u16string>& expected) const {
    const auto first = location.at("start").get<std::size_t>() - 1,
               end = location.at("end").get<std::size_t>();
    if (end <= rows) {
      const auto startOffset = coordinates.lines[first], endOffset = offset(end);
      location["start_offset"] = startOffset;
      location["end_offset"] = endOffset;
      location["excerpt_sha256"] = sha256(cpd::fromUtf16(
          std::u16string_view(coordinates.units).substr(startOffset, endOffset - startOffset)));
      if (match(first, end, expected)) {
        location["verification"] = "ordered-in-range";
        return location;
      }
    } else {
      location["excerpt_sha256"] = nullptr;
      location["verification"] = "out-of-range";
      return location;
    }
    const auto width = std::max(end - first, expected.size() + 4);
    Json alternatives = Json::array();
    for (std::size_t row = 0; row < rows; ++row) {
      if (line(row) != expected.front())
        continue;
      const auto last = match(row, std::min(row + width, rows), expected);
      if (last)
        alternatives.push_back({row + 1, last});
    }
    location["verification"] = alternatives.empty()       ? "unconfirmed"
                               : alternatives.size() == 1 ? "unique-elsewhere"
                                                          : "ambiguous";
    location["candidate_ranges"] = std::move(alternatives);
    return location;
  }

private:
  /// Convert a zero-based row to its offset, using EOF past the last row.
  std::size_t offset(std::size_t row) const {
    return row < rows ? coordinates.lines[row] : coordinates.units.size();
  }

  /// Borrow a trimmed UTF-16 source line for evidence matching.
  std::u16string_view line(std::size_t row) const {
    const auto start = coordinates.lines[row];
    return trimUnits(std::u16string_view(coordinates.units).substr(start, offset(row + 1) - start));
  }

  /// Find expected lines in order and return the offset just past the last matched row, or zero.
  std::size_t match(std::size_t row, std::size_t end,
                    const std::vector<std::u16string>& expected) const {
    std::size_t next = 0;
    for (; row < end; ++row)
      if (line(row) == expected[next] && ++next == expected.size())
        return row + 1;
    return 0;
  }

  /// Own decoded text and row starts throughout verification.
  cpd::SourceCoordinates coordinates;
  /// Count physical rows available for validating detector positions.
  std::size_t rows;
};

/// Index raw audit locations against the captured source versions.
Json auditIndex(const Json& report, const Snapshot& snapshot) {
  Json index = Json::array();
  std::map<std::string, DuploSource> sources;
  std::unordered_map<std::string, std::size_t> seen;
  auto add = [&](std::string_view kind, std::size_t ordinal, const Json& content, Json locations) {
    Json identity = Json::array({kind, content});
    for (auto& location : locations) {
      const auto& path = location.at("path").get_ref<const std::string&>();
      identity.push_back({path, location.at("excerpt_sha256")});
      location["owner"] = fs::path(path).parent_path().generic_string();
    }
    const auto key = sha256(identity.dump());
    const auto [entry, unique] = seen.emplace(key, index.size());
    if (!unique)
      index.at(entry->second)["unique_review_key"] = false;
    const auto table = kind == "D" ? "duplo/hits/" : "raw_matches/";
    index.push_back({{"id", std::string(kind) + std::to_string(ordinal)},
                     {"review_key", key},
                     {"unique_review_key", unique},
                     {"verdict", "unreviewed"},
                     {"evidence", std::string("/") + table + std::to_string(ordinal - 1)},
                     {"locations", std::move(locations)}});
  };
  for (const auto& hit : report.at("duplo").at("hits")) {
    const auto& lines = hit.at("Lines");
    if (!lines.is_array() || lines.empty() || hit.at("LineCount") != lines.size())
      fail("Duplo returned an incomplete line sequence");
    std::vector<std::u16string> expected;
    expected.reserve(lines.size());
    for (const auto& line : lines)
      expected.emplace_back(trimUnits(cpd::toUtf16(line.get_ref<const std::string&>())));
    Json locations = Json::array();
    for (const int side : {1, 2}) {
      auto location = duploOccurrence(hit, side);
      const auto& path = location.at("path").get_ref<const std::string&>();
      if (!snapshot.contains(path))
        fail("Duplo returned an out-of-inventory path: " + path);
      const auto source = sources.try_emplace(path, snapshot.at(path).source).first;
      locations.push_back(source->second.verify(std::move(location), expected));
    }
    add("D", index.size() + 1, lines, std::move(locations));
  }
  const bool normalized =
      containsString(report.at("detector").at("arguments"), "--ignore-identifiers");
  for (const auto& match : report.at("raw_matches")) {
    Json locations = Json::array();
    for (auto location : match.at("occurrences")) {
      location["excerpt_sha256"] = sha256(location.at("text").get_ref<const std::string&>());
      location.erase("text");
      location["verification"] = "source-span";
      locations.push_back(std::move(location));
    }
    add(normalized ? "N" : "C", match.at("id").get<std::size_t>(), match.at("token_count"),
        std::move(locations));
  }
  return index;
}
}  // namespace

Json rawCpdReport(const Json& profile, const Json& files, const Json& cpdResult,
                  const SourceReader& sourceReader) {
  requireRawCpdSuccess(cpdResult);
  Snapshot snapshot;
  const auto paths = strings(files.at("scannedFiles"));
  for (const auto& path : paths)
    snapshot[path].source = sourceReader ? sourceReader(path) : read_text(path);
  return buildRawReport(profile, paths, cpdResult, snapshot,
                        classifyRawSources(paths, snapshot, nullptr).candidates);
}

Json generateRawCpd(const Json& profile, std::string_view output,
                    const GenerateRawCpdOptions& options) {
  if (!output.ends_with(".json"))
    fail("raw CPD output must be a .json report path");
  const auto inputs = options.inventoryInputs ? *options.inventoryInputs : collectInventoryInputs();
  auto files = buildInventory(profile, inputs);
  const bool audit = profile.value("nativeAudit", false);
  if (audit)
    completeNativeInventory(profile, files);
  const auto& reviewProfile = profile.at("includedPrefix").get_ref<const std::string&>().empty()
                                  ? AUTHORED_PROFILE
                                  : profile;
  const auto paths = strings(files.at("scannedFiles"));
  const auto authored = !options.review ? std::vector<std::string>{}
                        : audit ? paths
                                : strings(buildInventory(reviewProfile, inputs).at("scannedFiles"));
  std::vector<std::string> all = paths;
  std::set<std::string> included(all.begin(), all.end());
  for (const auto& path : authored)
    if (included.insert(path).second)
      all.push_back(path);
  const auto snapshot = sourceSnapshot(all);
  const auto producer = nativeProducer();
  std::optional<AuditCache> cache;
  Json manifest, cpdIdentity, duploIdentity, result, evidence;
  std::string cpdKey, duploKey;
  if (audit) {
    cache.emplace(output, producer);
    Json sources = Json::array();
    for (const auto& path : paths) {
      const auto& entry = snapshot.at(path);
      sources.push_back({{"path", path}, {"sha256", entry.sha256}, {"bytes", entry.source.size()}});
    }
    const auto digest = sha256(sources.dump());
    manifest = {{"schema", auditSchema},
                {"sources", std::move(sources)},
                {"inventory_sha256", digest},
                {"physical_only", files.at("physicalOnly")}};
    auto lookup = [&](const std::string& name, Json& identity, std::string& key) {
      identity = detectorIdentity(profile, name);
      key = cache->key(name, Json::array({digest, identity.at("signature")}));
      auto cached = cache->read(key);
      manifest["reused"][name] = !cached.is_null();
      if (!cached.is_null())
        key.clear();
      return cached;
    };
    result = lookup("cpd", cpdIdentity, cpdKey);
    evidence = lookup("duplo", duploIdentity, duploKey);
  }
  std::future<Json> duplo;
  if (profile.at("duplo").value("raw", false) && evidence.is_null())
    duplo = std::async(std::launch::async,
                       [&] { return runDuplo(profile, paths, audit ? &snapshot : nullptr); });
  if (result.is_null())
    result = runCpd(profile, paths, snapshot);
  requireRawCpdSuccess(result);
  auto classified = classifyRawSources(paths, snapshot, cache ? &*cache : nullptr);
  auto report = buildRawReport(profile, paths, result, snapshot, std::move(classified.candidates));
  report["producer"] = producer;
  if (duplo.valid())
    evidence = duplo.get();
  if (audit) {
    if (result.at("excludedLexerCount") != 0 ||
        (!paths.empty() && result.at("coverage").size() != paths.size()))
      fail("incomplete native CPD coverage");
    if (evidence.at("arguments") != duploIdentity.at("arguments"))
      fail("Duplo arguments changed during analysis");
    // Strip only the ephemeral file-list pathname from the recorded invocation.
    if (!paths.empty())
      result.at("arguments").at(2) = "<temporary-file-list>";
    if (result.at("arguments") != cpdIdentity.at("arguments"))
      fail("CPD arguments changed during analysis");
    manifest["reused"]["classifications"] = classified.reused;
    if (!cpdKey.empty())
      cache->stage(cpdKey, result);
    if (!duploKey.empty())
      cache->stage(duploKey, evidence);
    report["detector"].update(cpdIdentity);
    report["detector"]["coverage"] = result.value("coverage", Json::array());
    evidence.update(duploIdentity);
    report["audit"] = std::move(manifest);
  }
  if (!evidence.is_null()) {
    evidence["binary"] = profile.at("duplo").at("binary");
    evidence["min_lines"] = profile.at("duplo").at("minLines");
    evidence["context_filter"] = false;
    evidence["inline_suppressions"] = false;
    report["summary"]["duplo_pairs"] = evidence.at("hits").size();
    report["duplo"] = std::move(evidence);
  }
  if (audit) {
    report["audit_index"] = auditIndex(report, snapshot);
    report["summary"]["indexed_results"] = report.at("audit_index").size();
  }
  if (options.review) {
    Json reviewFiles = Json::array();
    for (const auto& path : authored) {
      const auto& entry = snapshot.at(path);
      reviewFiles.push_back({{"path", path},
                             {"language", audit ? "cpp" : *authoredLanguage(path)},
                             {"source", entry.source},
                             {"sha256", entry.sha256}});
    }
    report["review"] = review::buildReview(reviewFiles, report);
  }
  const auto contents = json_dump(report, 2) + '\n';
  Json markdown = nullptr;
  if (options.review)
    markdown = options.renderMarkdown ? options.renderMarkdown(report.at("review"))
                                      : Json(review::renderReviewMarkdown(report.at("review")));
  if (options.review && !markdown.is_string())
    fail("review renderer did not produce Markdown text");
  if (audit) {
    const auto current = nativePaths(profile);
    if (paths != current) {
      std::vector<std::string> changes;
      std::set_symmetric_difference(paths.begin(), paths.end(), current.begin(), current.end(),
                                    std::back_inserter(changes), lexicalLess);
      fail("native source inventory changed during analysis:\n" + joined(changes, "\n"));
    }
  }
  requireUnchangedSources(snapshot);
  writeAtomic(std::filesystem::path(output), contents);
  if (options.review)
    writeAtomic(std::string(output.substr(0, output.size() - 5)) + ".md",
                markdown.get_ref<const std::string&>());
  if (cache)
    cache->publish();
  std::cout << "wrote " << output << ": " << report.at("summary").at("files") << " files, "
            << report.at("summary").at("raw_matches") << " raw CPD groups, "
            << report.at("summary").at("classified_candidates") << " source candidates\n";
  return report;
}

int main(const std::vector<std::string>& args) {
  try {
    const auto selection = parseArgs(args);
    if (selection.at("kind") == "help")
      std::cout << usageText() << '\n';
    else if (selection.at("kind") == "raw-cpd") {
      GenerateRawCpdOptions options;
      options.review = selection.at("review").get<bool>();
      generateRawCpd(selection.at("profile"), selection.at("output").get_ref<const std::string&>(),
                     options);
    } else
      generateReport(selection.at("profile"));
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "generate_cleanup_json: " << error.what() << '\n';
    return 1;
  }
}
}  // namespace mmltk::tools::cleanup

/// Forward the native invocation to cleanup dispatch and preserve its status.
export int mmltk_tool_generate_cleanup_json(int argc, char** argv) {
  return mmltk::tools::cleanup::main(std::vector<std::string>(argv + 1, argv + argc));
}
