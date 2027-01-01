module;
#include <boost/multiprecision/cpp_int.hpp>
/// Read diagnostic artifacts, evaluate record queries and present related evidence across a run.
export module mmltk.tools.log_query;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.cpp_text;
export {
  /// Query structured events and plain transcripts through a common set of fields and comparisons.
  namespace mmltk::log_query {
  /// Represent parsed fields, typed query arguments and output cells with the tools' JSON type.
  using Json = mmltk::tools::json;
  /// Keep integer timestamps, differences and diagnostic counters exact beyond machine word size.
  using Big = boost::multiprecision::cpp_int;
  /// Resolve input artifacts and report their paths relative to the repository mount.
  namespace fs = std::filesystem;
  /// Mark an absent field with a discarded JSON value so an explicit null can still match.
  inline const Json MISSING = Json(Json::value_t::discarded);
  /// Maximum Unicode character count accepted before tokenization.
  inline constexpr std::size_t MAX_QUERY_LENGTH = 8192;
  /// Reject queries that exceed this token count even when their source fits the character limit.
  inline constexpr std::size_t MAX_QUERY_TOKENS = 512;
  /// Maximum combined nesting of parentheses and unary negations.
  inline constexpr std::size_t MAX_QUERY_DEPTH = 32;
  /// Default byte budget per physical line, including any trailing newline.
  inline constexpr std::size_t MAX_LINE_BYTES = 1024 * 1024;
  /// Default read ceiling in bytes for a standalone JSON document.
  inline constexpr std::size_t MAX_DOCUMENT_BYTES = 32 * 1024 * 1024;
  /// Default number of physical lines allowed in a joined diagnostic.
  inline constexpr std::size_t MAX_MESSAGE_LINES = 128;
  /// Default limit on Vulkan object details retained for one message.
  inline constexpr std::size_t MAX_VULKAN_OBJECTS = 64;
  /// Default bound for distinct keys retained in query summaries.
  inline constexpr std::size_t MAX_DISTINCT_KEYS = 10000;
  /// Maximum character count for a string in a triage snapshot before adding an ellipsis.
  inline constexpr std::size_t MAX_TRIAGE_TEXT = 2048;
  /// Cap pending lifecycle state so unmatched starts cannot consume unbounded memory.
  inline constexpr std::size_t MAX_TRIAGE_STATES = 256;
  /// Bound the event and owner distinctions retained in an identity chain.
  inline constexpr std::size_t MAX_TRIAGE_EVENTS = 64;
  /// Default sample budget for comparing pixel evidence across processing stages.
  inline constexpr std::size_t MAX_TRIAGE_PIXEL_SAMPLES = 16384;

  /// Report invalid query syntax, incompatible options or unusable input to the command boundary.
  struct QueryError : std::runtime_error {
    /// Accept a diagnostic string directly when rejecting a query.
    using runtime_error::runtime_error;
  };

  /// Test the absence sentinel. An explicit JSON null counts as present for this test.
  bool missing(const Json& value);
  /// Compare recursively, treating numeric representations by value and booleans as a distinct
  /// type.
  bool exact(const Json& left, const Json& right);
  /// Decode a quoted literal or infer a scalar from an unquoted token. Reject oversized integers
  /// and nonfinite numbers.
  Json scalar(std::string_view text, bool quoted = false);
  /// Read one complete JSON value. Reject malformed input or trailing non-whitespace.
  Json parse_json(std::string_view text);
  /// Serialize deterministically with sorted keys, exact large integers and null for absent fields.
  std::string encoded(const Json& value);
  /// Escape control characters for display. Pass no width to disable character truncation.
  std::string compact(const Json& value, std::optional<std::size_t> width = 180);
  /// Fold Unicode case and collapse whitespace for display-independent message searches.
  std::string normalized_text(std::string_view value);
  /// Prefer a literal object key, then traverse dotted keys and array indices. Return MISSING on
  /// failure.
  Json lookup(const Json& data, std::string_view name);
  /// Pick the first alias with a non-null, nonempty-string value. Return MISSING if none qualify.
  Json value_from(const Json& data, std::initializer_list<std::string_view> names);

  /// Own one logical log entry together with its source position, parsed payload and clock domain.
  struct Record {
    /// Repository-relative artifact label used for display and physical ordering.
    std::string source;
    /// One-based first physical line of the logical entry.
    std::size_t line = 1;
    /// Retain message text for bare searches, including text that could not be decoded as fields.
    std::string raw;
    /// Parsed event attributes used for nested lookup and normalized message search.
    Json data = Json::object();
    /// Identify the parser that recognized the entry, falling back to plain text.
    std::string format = "text";
    /// Describe malformed or truncated input while keeping the usable part searchable.
    std::string parse_error;
    /// Store run, context and position annotations independently of the event's own fields.
    Json metadata = Json::object();
    /// Name the time domain so unrelated clocks can be ordered separately.
    std::string clock = "none";
    /// Timestamp in nanoseconds when one can be recovered from the entry.
    std::optional<Big> time_ns;
    /// Create a blank entry at line one with no timestamp.
    Record() = default;
    /// Take ownership of the payload and derive the clock and timestamp from it and its source.
    Record(std::string source, std::size_t line, std::string raw, Json data, std::string format,
           std::string parse_error = {}, Json metadata = Json::object());
    /// Require a version-three training event with recognized role, phase and usable run and
    /// attempt IDs.
    bool training_record() const;
    /// Resolve synthetic fields, nested payload keys and unambiguous Vulkan handles. Return MISSING
    /// when absent.
    Json get(std::string_view name) const;
  };

  /// Join string values from the parsed payload and normalize whitespace and case for searching.
  std::string record_text(const Record& record);
  /// Parse one logical entry at a one-based source line. Flag a clipped input even if its prefix
  /// parses.
  Record parse_record(std::string source, std::size_t line, std::string raw,
                      bool truncated = false);
  /// Copy a bounded sample for retained evidence, marking metadata when raw text or fields were
  /// shortened.
  Record triage_snapshot(const Record& record);
  /// Split the event's lifecycle label into a family and a stage suffix for pairing work.
  std::pair<std::string, std::string> event_stage(const Record& record);
  /// Identify terminal evidence using the same lifecycle classification as the triage ranking.
  bool triage_terminal(const Record& record);
  /// Select the predicate or logical combination applied to a record.
  enum class QueryOp : std::uint8_t {
    /// Accept every record, including the result of parsing an empty query.
    All,
    /// Require all child predicates, stopping on the first failure.
    And,
    /// Accept the first successful alternative.
    Or,
    /// Invert the sole child predicate.
    Not,
    /// Search raw text and selected test, run and signal labels without regard to case.
    Text,
    /// Accept any normalized phrase found among the record's string values.
    Phrase,
    /// Require every normalized search fragment somewhere in the record's string values.
    Words,
    /// Accept a resolved field even when it explicitly contains null.
    Has,
    /// Require an existing field equal to the typed literal.
    Equal,
    /// Require an existing field that differs from the typed literal.
    Unequal,
    /// Search a field's text representation for a case-insensitive substring.
    Contains,
    /// Require a regular expression match in the selected field.
    Match,
    /// Require an existing field whose text fails the regular expression.
    NoMatch,
    /// Select numeric field values strictly above the threshold.
    Greater,
    /// Include the lower bound in the numeric range.
    AtLeast,
    /// Select numeric field values strictly below the threshold.
    Less,
    /// Include the upper bound in the numeric range.
    AtMost
  };

  /// Own an executable query tree. Leaf nodes carry literal operands and logical nodes contain
  /// subqueries.
  struct Expression {
    /// Predicate to evaluate, defaulting to unrestricted selection.
    QueryOp operation = QueryOp::All;
    /// Ordered operands such as a field name and its typed comparison value.
    Json arguments = Json::array();
    /// Subexpressions in evaluation order for logical combinations.
    std::vector<Expression> children;
    /// Evaluate with short-circuit logic. An absent field fails even negative comparisons.
    bool matches(const Record& record) const;
  };

  /// Tokenize bounded query text and parse it with conjunction binding more tightly than
  /// disjunction.
  class QueryParser {
  public:
    /// Capture tokens and reject invalid characters or excessive query length or token count.
    explicit QueryParser(std::string source);
    /// Consume the complete query, rejecting unused tokens. Empty input selects all records.
    Expression parse();

  private:
    /// Preserve literal spelling and distinguish quoted text from syntax during parsing.
    struct Token {
      /// Original token including delimiters for a quoted string.
      std::string text;
      /// Prevent quoted words from acting as operators or field names.
      bool quoted;
      /// Comparison predicate for recognized unquoted operators only.
      std::optional<QueryOp> comparison;
    };

    /// Own token text so parsing can continue after the input string is released.
    std::vector<Token> tokens_;
    /// Zero-based position of the next token to consume.
    std::size_t index_ = 0;
    /// Test the next unquoted word against a lowercase keyword without advancing.
    bool peek(std::string_view value) const;
    /// Consume one token or raise QueryError at the end of the input.
    Token take();
    /// Consume an expected keyword or delimiter and report its one-based position on mismatch.
    void require(std::string_view value);
    /// Parse alternatives separated by explicit OR operators at the current nesting depth.
    Expression parse_or(std::size_t depth);
    /// Treat adjacent terms and explicit AND operators as a conjunction.
    Expression parse_and(std::size_t depth);
    /// Parse a leaf, grouped expression or negation, checking depth, field names and literal types.
    Expression primary(std::size_t depth);
  };

  /// Search inputs, predicates and output budgets for one invocation. The command resolves
  /// mode-specific defaults.
  struct Options {
    /// Explicit files, directories or glob patterns to scan.
    std::vector<std::string> paths;
    /// Repeated identity specifications. Join field names with a plus sign for a composite key.
    std::vector<std::string> correlate;
    /// Capture family selectors for discovering related artifacts.
    std::vector<std::string> family;
    /// Columns requested for projected output. An empty list uses the standard rendering.
    std::vector<std::string> fields;
    /// Distinct fields for numeric summaries, up to 32 per query.
    std::vector<std::string> stats;
    /// Group results by this ordered tuple. By default report separate counts per owner and event.
    std::vector<std::string> group_by{"@owner", "@event"};
    /// Expression selecting the initial matching rows.
    std::string query;
    /// Scope predicate applied independently of the seed query.
    std::string where;
    /// Choose human summary, timeline or machine-readable JSON Lines output.
    std::string format = "summary";
    /// Choose time, file, capture or error-proximity order. Empty requests the mode default.
    std::string order;
    /// Restrict discovery to the requested capture or archive.
    std::string run;
    /// Locate a displayed failure by normalized phrase or words and focus the search on its run.
    std::optional<std::string> error;
    /// Override automatic evidence selection. When unset, eligible timeline queries enable it.
    std::optional<bool> auto_correlate;
    /// Require candidate errors in addition to the query expression.
    bool errors = false;
    /// Rank likely failures, related identities and incomplete work in a bounded report.
    bool triage = false;
    /// Constrain selection and correlation to recorded memory provenance.
    bool descriptor_lineage = false;
    /// Keep one row per group, preferring original records to context copies.
    bool representatives = false;
    /// Choose later keys when more rows match than can be retained.
    bool tail = false;
    /// Descend into subdirectories when expanding input directories.
    bool recursive = false;
    /// Include rotated captures during discovery.
    bool history = false;
    /// Report available runs without executing the record query.
    bool list_runs = false;
    /// Extend query matches to other scoped records in the same runs.
    bool related_run = false;
    /// Exit with status two if the scan observes malformed or truncated records.
    bool strict = false;
    /// Show usage before opening any inputs.
    bool help = false;
    /// Maximum selected starting records for triage, from one to twelve.
    int triage_anchors = 4;
    /// Limit the triage investigation to this many identities, from one to 64.
    int triage_identities = 12;
    /// Number of rounds for following additional identities, from zero to three.
    int triage_hops = 2;
    /// Minimum gap setting in milliseconds for reporting pauses in an identity chain.
    int triage_gap_ms = 1000;
    /// Time neighborhood in milliseconds for proximity evidence, from zero to 600000.
    int near_ms = 1000;
    /// Maximum adjacent records to retain on each side of a hit in one file.
    int context = 0;
    /// Limit ranked summary sections. Zero selects the mode default.
    int top = 0;
    /// Bound retained output rows or listed runs without limiting the input scan.
    int limit = 20;
    /// Restrict input to this many final physical lines per file. Zero scans the whole capture.
    int last_lines = 0;
    /// Duration of each statistics bucket in milliseconds. Zero disables time bucketing.
    int bucket_ms = 0;
  };

  /// Parse flags and positional inputs and enforce individual value limits. Reject unknown
  /// arguments.
  Options parse_options(const std::vector<std::string>& arguments);
  /// Split and trim a field list. Reject an empty list or an invalid field name.
  std::vector<std::string> field_names(std::string_view text, char separator = ',');
  /// Return the tuple of JSON-encoded scalar values only when every component is a usable, nonzero
  /// identity.
  std::optional<std::vector<std::string>> correlation_key(const Record&,
                                                          const std::vector<std::string>&);
  /// Form a sortable key for the requested order, using physical location to resolve ties.
  Json order_key(const Record&, std::string_view order);
  /// Identify an entry by repository path, one-based line and within-line part.
  Json physical_position(const Record&);
  /// Map a shared event and steady-clock time to capture metadata for joining transcript copies.
  using Anchors = std::map<std::string, Json>;

  /// Freeze the identity and byte extent of a source while allowing records to be read in multiple
  /// passes.
  struct LogFile {
    /// Canonical filesystem path opened for each pass.
    fs::path path;
    /// Repository-relative path retained on emitted records.
    std::string source;
    /// Device identifier checked on reopening to detect replacement.
    std::uint64_t device = 0;
    /// Inode captured with the device to distinguish rotations.
    std::uint64_t inode = 0;
    /// Original byte extent. A normal scan ignores later appends.
    std::uint64_t size = 0;
    /// Modification timestamp in nanoseconds used for capture ordering and change detection.
    Big modified_ns = 0;
    /// Capture family, role and run annotations merged into every emitted record.
    Json metadata = Json::object();
    /// Runs linked to this artifact by matching shared event timestamps.
    std::vector<std::string> linked_runs;
    /// Byte position at which a partial scan begins.
    std::uint64_t start_offset = 0;
    /// One-based physical line at the start offset, preserving original source positions.
    std::size_t first_line = 1;
    /// Resolve a regular file inside the repository root and capture its stat information. Reject
    /// paths outside the mount.
    static LogFile capture(const fs::path&, const fs::path& root);
    /// Select the last count physical lines while retaining original line numbers. Require a
    /// positive count.
    LogFile recent(std::size_t count) const;
    /// Visit logical records synchronously within the captured extent. Replacement or truncation
    /// fails the scan.
    /// @param unchanged Require stable size and modification time across the pass.
    /// @param anchors Shared events that identify a transcript's source run.
    /// @param line_hint Optional prefilter for line-based scans. Return true for every potentially
    /// relevant line.
    void records(const std::function<void(Record)>& visitor, bool unchanged = false,
                 const Anchors& anchors = {},
                 const std::function<bool(std::string_view)>& line_hint = {}) const;
  };

  /// Scope an ordered field tuple to one capture so reused identifiers stay separate across runs.
  struct Identity {
    /// Run label, falling back to the source path for uncatalogued records.
    std::string run;
    /// Ordered field names that distinguish the meaning of equal numeric values.
    std::vector<std::string> names;
    /// JSON-encoded components in field order, preserving differences between numbers and strings.
    std::vector<std::string> values;
    /// Compare run, field names and encoded values lexicographically for use as ordered keys.
    auto operator<=>(const Identity&) const = default;
    /// Render a compact field tuple and decoded values without the run prefix.
    std::string label() const;
  };

  /// Collect run-scoped strong keys from structured or typed evidence and any explicit field
  /// tuples.
  std::vector<Identity> strong_identities(
      const Record&, const std::vector<std::vector<std::string>>& explicit_fields = {});
  /// Pair contextual values with ranked identity candidates for automatic evidence selection.
  using AutoFacts =
      std::pair<std::map<std::string, std::string>, std::vector<std::pair<int, Identity>>>;
  /// Extract automatic join candidates and supporting facts used to disambiguate nearby events.
  AutoFacts auto_facts(const Record&);
  /// Require a seed and a compatible mode before enabling automatic timeline correlation.
  bool auto_correlate_enabled(const Options&);

  /// Carry a selected record, its inclusion reason and the ordering information used for bounded
  /// retention.
  struct Retained {
    /// Sort tuple chosen for the requested display order.
    Json key = Json::array();
    /// Owned copy of the selected entry, valid after its input pass ends.
    Record record;
    /// Display label explaining how the row entered the result.
    std::string reason;
    /// Prefer later keys when priority and distance tie.
    bool tail = false;
    /// Lower ranks survive first during error lookup, with a penalty for transcript copies.
    int priority = 0;
    /// Absolute proximity in nanoseconds for breaking error-lookup priority ties.
    Big distance = 0;
  };

  /// Project requested fields alongside physical source coordinates. Map missing values to JSON
  /// null.
  Json projected(const Record&, const std::vector<std::string>& names);
  /// Format one retained result according to the selected output mode and fields.
  std::string render_record(const Retained&, const Options&);
  /// Route a query to the supplied output and diagnostic streams. Exclude the program name from
  /// arguments.
  /// @param root Repository boundary for input paths. Leave empty to resolve it from the native
  /// source.
  /// @return Zero on success, one for no matching evidence or two for a query, input or strict-mode
  /// failure.
  int main(const std::vector<std::string>& arguments, const fs::path& root, std::ostream& output,
           std::ostream& diagnostics);
  }  // namespace mmltk::log_query
}

export namespace mmltk::log_query {
/// Run the command with standard streams and treat a closed output pipe as successful termination.
int entry(int argc, char** argv);
/// Dispatch log-query test cases and subprocess fixtures from the tools test runner.
int test_entry(int argc, char** argv);
}  // namespace mmltk::log_query
