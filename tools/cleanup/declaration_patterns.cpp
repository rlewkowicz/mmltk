/// Determine which reflected declarations can be shortened without changing their meaning. Leave
/// uncertain name lookup and preprocessing for manual review.
export module mmltk.tools.cleanup.declaration_patterns;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.cleanup.cpd_patterns;
import mmltk.tools.cpp_text;
export {
  /// Share declaration classification and source coordinates across formatting and cleanup.
  namespace mmltk::tools::declarations {
  /// Carry occurrence evidence and suggested edits in report records.
  using Json = mmltk::tools::json;
  /// Locate the owner of reusable field annotation macros.
  inline constexpr std::string_view ANNOTATION_HEADER =
      "src/frameworks/reflection/declaration_annotations.h";
  /// Locate controller annotations used at application boundaries.
  inline constexpr std::string_view APPLICATION_BOUNDARY =
      "src/controller/contracts/application_boundary.h";
  /// Recognize the header exposing reflected declarations together.
  inline constexpr std::string_view DECLARATION_SURFACE =
      "src/frameworks/reflection/reflected_declarations.h";

  /// Borrow a local or include-root spelling from a repository path.
  constexpr std::string_view includeSpelling(std::string_view header,
                                             std::string_view source = {}) {
    const auto directory = source.substr(0, source.rfind('/') + 1);
    if (!directory.empty() && header.starts_with(directory))
      return header.substr(directory.size());
    return header.starts_with("src/") ? header.substr(4) : header;
  }

  /// Identify the primary extension for named C++ module units.
  inline constexpr auto CPP_MODULE_SUFFIX = ".cppm";
  /// Recognize alternative module file extensions during source selection.
  inline constexpr std::array NATIVE_MODULE_SUFFIXES{CPP_MODULE_SUFFIX, ".ixx",  ".ccm",
                                                     ".cxxm",           ".c++m", ".mpp"};
  /// Check a path against the known module suffixes.
  bool modulePath(std::string_view path);

  /// Provide context from the wider inventory when examining one file.
  struct Options {
    /// Block shorthand affected by competing definitions or undefinitions.
    std::set<std::string> macroConflicts;
  };

  /// Bundle declaration findings with their sensitivity to external macros.
  struct Classification {
    /// List classified occurrences for subsequent review or formatting.
    Json candidates = Json::array();
    /// Require reclassification when the inventory’s conflicting macro set changes.
    bool dependsOnMacroConflicts = false;
  };

  /// Attach checked source offsets and original text to a reported occurrence.
  Json sourceOccurrence(std::string_view path, std::string_view source, const Json& occurrence);
  /// Enrich a match using an existing decoded line index.
  Json sourceOccurrence(std::string_view path, const cpd::SourceCoordinates& coordinates,
                        Json occurrence);

  /// Describe a logical preprocessing line and any identifiable include operand.
  struct Directive {
    /// First UTF-16 offset of the directive.
    std::size_t start;
    /// Logical directive boundary after accounting for continued lines.
    std::size_t end;
    /// Directive keyword used to track branches and includes.
    std::string name;
    /// Keep the operand text for attribution and conflict checks.
    std::string argument;
    /// Distinguish quoted, angle and macro include forms.
    std::string_view spelling;
    /// First code unit eligible for an operand-only replacement.
    std::size_t operandStart = 0;
    /// Exclusive boundary preserving text after the include operand.
    std::size_t operandEnd = 0;

    /// Recognize a directive that begins a nested conditional.
    bool opensConditional() const { return name == "if" || name == "ifdef" || name == "ifndef"; }

    /// Recognize an alternative branch at the current conditional depth.
    bool changesBranch() const {
      return name == "else" || name == "elif" || name == "elifdef" || name == "elifndef";
    }
  };

  /// Collect directives from decoded source without misreading literal contents.
  std::vector<Directive> preprocessorRegions(std::u16string_view source,
                                             std::span<const cpd::Token> tokens);
  /// Detect module declarations outside preprocessor regions.
  bool declaresModule(std::u16string_view source, std::span<const cpd::Token> tokens,
                      std::span<const Directive> regions);
  /// Find annotation names defined or undefined outside their owners.
  std::vector<std::string> conflictingMacros(std::string_view path, std::string_view source);
  /// Combine conflicts across files before proposing shorthand replacements.
  std::set<std::string> inventoryMacroConflicts(const std::map<std::string, std::string>& sources);
  /// Find the invocation boundary when matching delimiters are available.
  std::optional<std::size_t> invocationEnd(const cpd::SourceIndex& index, std::size_t start);
  /// Identify supported declaration forms and record dependencies on macro visibility.
  Classification classifyDeclarations(std::string_view path, std::string_view source,
                                      const Options& options = {});
  /// Report safe substitutions, required includes and candidates needing manual review.
  Json formatDeclarationSource(std::string_view path, std::string_view source,
                               const Options& options = {});
  }  // namespace mmltk::tools::declarations
}

namespace mmltk::tools::declarations {
bool modulePath(std::string_view path) {
  const auto endsWith = [&](std::string_view suffix) {
    return std::ranges::ends_with(path, suffix, {}, [](char ch) {
      return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
    });
  };
  if (endsWith(".in"))
    path.remove_suffix(3);
  return std::ranges::any_of(NATIVE_MODULE_SUFFIXES, endsWith);
}

namespace {
/// Resolve common field policies in the reflection framework.
constexpr std::string_view policyNamespace = "mmltk::frameworks::reflection";
/// Identify annotations owned by the controller contract boundary.
constexpr std::string_view boundaryNamespace = "mmltk::controller::contracts::reflection";
/// Identify endpoint annotations declared in the direct contract namespace.
constexpr std::string_view directNamespace = "mmltk::controller::contracts::reflection::direct";
/// Borrow a contiguous token range from a live source index.
using Tokens = std::span<const cpd::Token>;
/// Match a candidate spelling against permitted language alternatives.
using text::oneOf;
/// Apply shared identifier rules while parsing annotation operands.
using text::word;

/// Describe an annotation’s canonical owner and legal shorter forms.
struct Policy {
  /// Associate a specialized shorthand with its qualifying constant.
  struct Alternate {
    /// Select the alternate macro when its argument constraint matches.
    std::string_view macro;
    /// Require the named constant when the alternate has one.
    std::string_view constant;
  };

  /// Match the annotation’s unqualified type name.
  std::string_view name;
  /// Emit this shorthand for a supported direct substitution.
  std::string_view macro;
  /// Flag bounds whose rewrite depends on the declared numeric type.
  bool typedLimit = false;
  /// Identify the namespace required for unambiguous lookup.
  std::string_view scope = policyNamespace;
  /// Retain specialized spellings for recognized constants or annotation variants.
  std::array<Alternate, 2> alternates{};

  /// Select the header that supplies this policy’s macro.
  constexpr std::string_view header() const {
    return scope == policyNamespace ? ANNOTATION_HEADER : APPLICATION_BOUNDARY;
  }
};

/// List individual annotation policies understood by the source classifier.
constexpr Policy policies[]{
  {"MaxBytes",
   "MMLTK_MAX_BYTES",
   true,
   policyNamespace,
   {{{"MMLTK_MAX_PATH_BYTES", "kMaximumPathBytes"},
     {"MMLTK_MAX_NAME_BYTES", "kMaximumNameBytes"}}}},
  {"MinBytes", "MMLTK_MIN_BYTES", true},
  {"MaxItems", "MMLTK_MAX_ITEMS", true},
  {"Minimum", "MMLTK_MINIMUM", true, policyNamespace, {{{"MMLTK_MINIMUM_VALUE", {}}}}},
  {"Maximum", "MMLTK_MAXIMUM", true},
  {"Finite", "MMLTK_FINITE"},
  {"RuntimeDestination", "MMLTK_RUNTIME_DESTINATION"},
  {"Presentation", "MMLTK_PRESENTATION"},
  {"CatalogProvider", "MMLTK_CATALOG"},
  {"IntentEndpoint", "MMLTK_INTENT", false, directNamespace},
  {"InteractionEndpoint", "MMLTK_INTERACTION", false, directNamespace},
  {"Snapshot", "MMLTK_SNAPSHOT", false, boundaryNamespace},
  {"Event", "MMLTK_EVENT", false, boundaryNamespace},
};

/// Find a policy by type name or return null.
constexpr const Policy* namedPolicy(std::string_view name) {
  for (const auto& policy : policies)
    if (policy.name == name)
      return &policy;
  return nullptr;
}

// Compositions are macros only. Raw lookup accepts the constituent policies.
/// Specify one required component of a combined numeric annotation.
struct Bound {
  /// Borrow the individual policy from the static definitions.
  const Policy* policy;
  /// Require this argument spelling for an exact bound match.
  std::string_view arguments;
};

/// Describe a shorthand valid for a specific type and combination of bounds.
struct Composition {
  /// Supply the shorthand’s annotation and ownership metadata.
  Policy policy;
  /// Require the exact declared member type before combining bounds.
  std::string_view member;
  /// Borrow the complete set of bounds the shorthand represents.
  std::span<const Bound> parts;
};

/// Require a finite value when matching combined numeric policies.
constexpr Bound finite{namedPolicy("Finite"), {}};
/// Represent the inclusive zero lower bound for doubles.
constexpr Bound doubleMinimum{namedPolicy("Minimum"), "(double, 0.0)"};
/// Require finite single-precision values in the closed unit interval.
constexpr Bound floatUnit[]{
  {namedPolicy("Minimum"), "(float, 0.0F)"}, {namedPolicy("Maximum"), "(float, 1.0F)"}, finite};
/// Require finite double-precision values in the closed unit interval.
constexpr Bound doubleUnit[]{doubleMinimum, {namedPolicy("Maximum"), "(double, 1.0)"}, finite};
/// Combine a zero lower bound with double-precision finiteness.
constexpr Bound doubleNonnegative[]{doubleMinimum, finite};
/// Enumerate supported combinations without accepting partial bound matches.
constexpr Composition compositions[]{
  {{"UnitFloat", "MMLTK_UNIT_FLOAT", true}, "float", floatUnit},
  {{"UnitDouble", "MMLTK_UNIT_DOUBLE", true}, "double", doubleUnit},
  {{"NonnegativeDouble", "MMLTK_NONNEGATIVE_DOUBLE", true}, "double", doubleNonnegative},
};

/// Look up a combined policy by shorthand or return null.
const Composition* compositionFor(std::string_view macro) {
  for (const auto& composition : compositions)
    if (composition.policy.macro == macro)
      return &composition;
  return nullptr;
}

/// Resolve ordinary, alternate and composed annotation macros.
const Policy* macroPolicy(std::string_view macro) {
  if (!macro.starts_with("MMLTK_"))
    return nullptr;
  for (const auto& policy : policies)
    if (policy.macro == macro ||
        std::ranges::contains(policy.alternates, macro, &Policy::Alternate::macro))
      return &policy;
  if (const auto* composition = compositionFor(macro))
    return &composition->policy;
  return nullptr;
}

/// Check the requested macro and all constituent policies for conflicting definitions.
bool hasConflict(const std::set<std::string>& conflicts, std::string_view macro) {
  if (conflicts.empty())
    return false;
  if (conflicts.contains(std::string(macro)))
    return true;
  const auto* composition = compositionFor(macro);
  return composition && std::ranges::any_of(composition->parts, [&](const Bound& part) {
           return conflicts.contains(std::string(part.policy->macro));
         });
}

/// Explain why competing preprocessing directives prevent a safe rewrite.
constexpr std::string_view conflictReason =
    "conflicting annotation macro definition or undefinition";

/// Validate a simple identifier before interpreting qualified annotation names.
bool identifier(std::string_view text) {
  if (text.empty() || !((text.front() >= 'a' && text.front() <= 'z') ||
                        (text.front() >= 'A' && text.front() <= 'Z') || text.front() == '_'))
    return false;
  return std::all_of(text.begin(), text.end(), [](unsigned char value) { return word(value); });
}

/// Use the common whitespace rules when scanning preprocessing operands.
using mmltk::tools::text::whitespace;

/// Decode a half-open UTF-16 source span to UTF-8.
std::string slice(std::u16string_view source, std::size_t start, std::size_t end) {
  start = std::min(start, source.size());
  end = std::clamp(end, start, source.size());
  return cpd::fromUtf16(source.substr(start, end - start));
}

/// Remove surrounding whitespace before converting an operand to UTF-8.
std::string trim(std::u16string_view source) {
  return cpd::fromUtf16(text::trimUnits(source));
}

/// Borrow a token spelling or return empty for missing lookahead.
std::string_view tokenText(Tokens tokens, std::size_t position) {
  return position < tokens.size() ? std::string_view(tokens[position].text) : std::string_view{};
}

/// Concatenate token spellings without intervening source whitespace.
std::string spelling(Tokens tokens) {
  std::string result;
  for (const auto& token : tokens)
    result += token.text;
  return result;
}

/// Replace block comments in macro operands with separating whitespace.
std::string macroInclude(std::u16string_view argument) {
  if (!argument.contains(u"/*"))
    return cpd::fromUtf16(argument);
  std::u16string clean;
  for (const auto& token : cpd::tokenizeCpp(argument, true)) {
    if (token.kind == "comment" && token.text.starts_with("/*"))
      clean += u' ';
    else
      clean += argument.substr(token.offset, token.end - token.offset);
  }
  return trim(clean);
}

/// Parse one logical directive and retain original operand coordinates.
Directive readDirective(std::u16string_view source, std::size_t start) {
  Directive region{start, start, {}, {}, {}};
  std::u16string logical;
  // Recognition sees spliced text. Each endpoint maps back to the original
  // UTF-16 source, including when the splice is inside the operand.
  std::vector<cpd::LineSplice> splices;
  const auto appendLine = [&] {
    auto from = region.end;
    const auto first = splices.size();
    region.end = cpd::cppLineEnd(source, from, &splices);
    for (auto i = first; i < splices.size(); ++i) {
      logical += source.substr(from, splices[i].start - from);
      from = splices[i].end;
    }
    logical += source.substr(from, region.end - from);
  };
  const auto physical = [&](std::size_t offset) {
    offset += start;
    for (const auto& splice : splices) {
      if (splice.start > offset)
        break;
      offset += splice.end - splice.start;
    }
    return offset;
  };
  appendLine();
  std::size_t cursor = 1;
  const auto skipTrivia = [&] {
    for (;;) {
      while (cursor < logical.size() && whitespace(logical[cursor]))
        ++cursor;
      if (!std::u16string_view(logical).substr(cursor).starts_with(u"/*"))
        return;
      cursor += 2;
      for (;;) {
        const auto close = logical.find(u"*/", cursor);
        if (close != std::u16string::npos) {
          cursor = close + 2;
          break;
        }
        cursor = logical.size();
        if (region.end == source.size())
          return;
        ++region.end;
        logical += u'\n';
        appendLine();
      }
    }
  };
  const auto nextWord = [&] {
    skipTrivia();
    const auto begin = cursor;
    while (cursor < logical.size() && word(logical[cursor]))
      ++cursor;
    return slice(logical, begin, cursor);
  };
  region.name = nextWord();
  if (oneOf(region.name, {"define", "undef", "pragma"})) {
    region.argument = nextWord();
    skipTrivia();
    return region;
  }
  if (!oneOf(region.name, {"include", "include_next"}))
    return region;
  skipTrivia();
  const auto first = cursor;
  const auto argument = [&] {
    return text::trimUnits(std::u16string_view(logical).substr(first));
  };
  if (argument().find_first_of(u"\r\n\u2028\u2029") != std::u16string_view::npos)
    return region;
  if (cursor < logical.size() && (logical[cursor] == u'<' || logical[cursor] == u'"')) {
    const bool angle = logical[cursor] == u'<';
    const auto close = logical.find(angle ? u'>' : u'"', first + 1);
    if (close != std::u16string::npos && close > first + 1) {
      cursor = close + 1;
      skipTrivia();
      if (cursor == logical.size() ||
          std::u16string_view(logical).substr(cursor).starts_with(u"//")) {
        region.argument = slice(logical, first + 1, close);
        region.spelling = angle ? "angle" : "quote";
        region.operandStart = physical(first);
        region.operandEnd = physical(close) + 1;
        return region;
      }
    }
  }
  region.argument = macroInclude(argument());
  region.spelling = "macro";
  return region;
}
}  // namespace

std::vector<Directive> preprocessorRegions(std::u16string_view source,
                                           std::span<const cpd::Token> tokens) {
  std::vector<Directive> regions;
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    const auto& token = tokens[index];
    if (token.text != "#" || (!regions.empty() && token.offset < regions.back().end))
      continue;
    const auto priorNewline =
        token.offset == 0 ? std::u16string_view::npos : source.rfind(u'\n', token.offset - 1);
    const auto startOfLine = priorNewline == std::u16string_view::npos ? 0 : priorNewline + 1;
    if (index != 0 && tokens[index - 1].end > startOfLine)
      continue;
    regions.push_back(readDirective(source, token.offset));
  }
  return regions;
}

bool declaresModule(std::u16string_view source, std::span<const cpd::Token> tokens,
                    std::span<const Directive> regions) {
  // Only join word fragments when removing the splice leaves no intervening
  // whitespace or comment. Keep the original tokens for all reported spans.
  std::vector<cpd::LineSplice> splices;
  const auto skipSplices = [&](std::size_t& next, std::size_t adjacent) {
    while (tokenText(tokens, next) == "\\") {
      const auto start = tokens[next].offset;
      const auto limit = next + 1 < tokens.size() ? tokens[next + 1].offset : source.size();
      splices.clear();
      cpd::cppLineEnd(source.substr(0, limit), start, &splices);
      if (splices.empty() || splices.front().start != start)
        break;
      if (adjacent == start)
        adjacent = splices.front().end;
      ++next;
    }
    return adjacent;
  };
  bool declarationStart = true;
  std::string joined;
  for (std::size_t i = 0; i < tokens.size();) {
    if (tokens[i].text == "\\")
      skipSplices(i, tokens[i].offset);
    if (i == tokens.size())
      break;
    const auto& token = tokens[i++];
    while (!regions.empty() && regions.front().end <= token.offset)
      regions = regions.subspan(1);
    if (!regions.empty() && regions.front().start <= token.offset)
      continue;
    std::string_view name = token.text;
    if (declarationStart && token.kind == "code" && tokenText(tokens, i) == "\\" &&
        identifier(name)) {
      joined = name;
      auto adjacent = skipSplices(i, token.end);
      while (i < tokens.size() && tokens[i].offset == adjacent && tokens[i].kind == "code" &&
             word(tokens[i].text.front())) {
        const auto& part = tokens[i++];
        joined += part.text;
        adjacent = skipSplices(i, part.end);
      }
      name = joined;
    }
    if (declarationStart && token.kind == "code" && name == "module") {
      const auto next = tokenText(tokens, i);
      if (next == ";" || next == ":" || identifier(next))
        return true;
    }
    declarationStart = oneOf(name, {";", "}", "export"});
  }
  return false;
}

namespace {
/// Track preprocessing constraints that affect declaration rewriting and header placement.
struct Preprocessing {
  /// Mark a half-open interval whose active branch may vary.
  struct Span {
    /// First code unit subject to conditional interpretation.
    std::size_t start;
    /// First code unit outside this conditional region.
    std::size_t end;
  };

  /// Keep parsed directives in source order.
  std::vector<Directive> regions;
  /// Collect ranges where unconditional rewrites would be unsafe.
  std::vector<Span> conditional;
  /// Index directives that supply headers outside conditional branches.
  std::vector<std::size_t> globalIncludes;
  /// Offset for inserting a missing owner include without displacing the preamble.
  std::size_t insertion = 0;
  /// Disable ordinary header edits for files recognized as modules.
  bool module = false;
};

/// Check whether any ordered region intersects the supplied tokens.
bool overlaps(const auto& regions, Tokens range) {
  const auto region = std::ranges::upper_bound(regions, range.front().offset, {},
                                               [](const auto& item) { return item.end; });
  return region != regions.end() && region->start < range.back().end;
}

/// Analyze directives, conditional spans and available global includes once per source.
Preprocessing preprocessing(std::string_view path, const cpd::SourceIndex& index) {
  const std::u16string_view source = index.coordinates.units;
  const Tokens tokens = index.tokens;
  Preprocessing result;
  result.regions = preprocessorRegions(source, tokens);
  result.module = modulePath(path) || declaresModule(source, tokens, result.regions);
  // Keep the BOM and standalone introductory comments ahead of the include
  // block. A physical line can start inside a block comment, so use its
  // beginning only when everything up to the first token is whitespace.
  result.insertion = source.starts_with(u'\ufeff') ? 1 : 0;
  const auto beforeLine = [&](std::size_t offset) {
    const auto start =
        std::max(result.insertion, index.coordinates.lines[index.coordinates.lineAt(offset) - 1]);
    if (std::ranges::all_of(source.substr(start, offset - start), whitespace))
      result.insertion = start;
  };
  if (!tokens.empty())
    beforeLine(tokens.front().offset);
  std::size_t start = 0, next = 0, nesting = 0;
  std::vector<std::size_t> conditionalScopes;
  bool preamble = true, scopeKnown = true;
  for (std::size_t i = 0; i < result.regions.size(); ++i) {
    const auto& region = result.regions[i];
    while (next < tokens.size() && tokens[next].offset < region.start) {
      preamble = false;
      const auto& token = tokens[next++];
      if (oneOf(token.text, {"{", "[", "("}))
        ++nesting;
      if (oneOf(token.text, {"}", "]", ")"})) {
        if (!conditionalScopes.empty() && nesting <= conditionalScopes.back())
          scopeKnown = false;
        if (nesting)
          --nesting;
      }
    }
    while (next < tokens.size() && tokens[next].offset < region.end)
      ++next;
    if (scopeKnown && conditionalScopes.empty() && nesting == 0) {
      if (preamble && region.name == "pragma" && region.argument == "once")
        result.insertion = std::min(source.size(), region.end + 1);
      if (region.name == "include") {
        if (preamble && result.globalIncludes.empty())
          beforeLine(region.start);
        result.globalIncludes.push_back(i);
      }
    }
    if (region.opensConditional()) {
      if (conditionalScopes.empty())
        start = region.start;
      conditionalScopes.push_back(nesting);
    } else if (!conditionalScopes.empty() && (region.changesBranch() || region.name == "endif")) {
      // Each arm must independently restore its entering scope. Braces in a
      // different arm or a later conditional cannot prove an include global.
      if (nesting != conditionalScopes.back())
        scopeKnown = false;
      if (region.name == "endif") {
        conditionalScopes.pop_back();
        if (conditionalScopes.empty())
          result.conditional.push_back({start, region.end});
      }
    }
  }
  if (!conditionalScopes.empty())
    result.conditional.push_back({start, source.size()});
  return result;
}

/// Find competing macro changes among the parsed directives.
std::vector<std::string> conflicts(std::string_view path, std::span<const Directive> regions) {
  std::vector<std::string> result;
  for (const auto& region : regions) {
    if (!oneOf(region.name, {"define", "undef"}))
      continue;
    const auto& name = region.argument;
    if (const auto* policy = macroPolicy(name);
        policy && (region.name == "undef" || path != policy->header()))
      result.push_back(name);
  }
  return result;
}

/// Track a namespace alias and the interval where it can resolve.
struct Alias {
  /// Preserve the qualified namespace named by the alias.
  std::string target;
  /// Indicate whether the alias can participate in global lookup.
  bool global = false;
  /// First offset where this binding is visible.
  std::size_t start = 0;
  /// Exclusive visibility boundary, unbounded for an open-ended alias.
  std::size_t end = std::numeric_limits<std::size_t>::max();
};

/// Collect all bindings per spelling to expose shadowing and ambiguity.
using Aliases = std::map<std::string, std::vector<Alias>>;

/// Discover namespace aliases relevant to policy lookup outside unsafe regions.
Aliases policyAliases(const cpd::SourceIndex& index, const Preprocessing& preprocessing) {
  const Tokens tokens = index.tokens;
  Aliases aliases;
  std::vector<std::size_t> scopes;
  for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
    while (!scopes.empty() && scopes.back() < i)
      scopes.pop_back();
    const auto pair = index.pairs.find(i);
    if (tokens[i].text == "{" && pair != index.pairs.end() && pair->second > i)
      scopes.push_back(pair->second);
    if (tokens[i].text != "namespace" || tokenText(tokens, i + 2) != "=" ||
        overlaps(preprocessing.regions, tokens.subspan(i, 1)) ||
        overlaps(preprocessing.conditional, tokens.subspan(i, 1)))
      continue;
    auto end = i + 3;
    while (end < tokens.size() && tokens[end].text != ";")
      ++end;
    if (end == tokens.size())
      continue;
    aliases[tokens[i + 1].text].push_back(
        {spelling(tokens.subspan(i + 3, end - i - 3)), scopes.empty(), tokens[end].end,
         scopes.empty() ? std::numeric_limits<std::size_t>::max() : tokens[scopes.back()].offset});
  }
  for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
    if (oneOf(tokens[i].text, {"class", "struct", "using", "typename"}) ||
        (tokens[i].text == "namespace" && tokenText(tokens, i + 2) != "=")) {
      if (auto found = aliases.find(tokens[i + 1].text); found != aliases.end())
        found->second.clear();
    }
  }
  return aliases;
}

/// Resolve a qualified policy spelling using visible, unambiguous aliases.
std::string canonicalName(Tokens tokens, const Aliases& aliases) {
  if (tokens.empty() || tokens.size() % 2 != 0)
    return {};
  for (std::size_t index = 0; index < tokens.size(); index += 2)
    if (tokens[index].text != "::" || !identifier(tokens[index + 1].text))
      return {};
  const auto qualified = spelling(tokens);
  const auto name = qualified.substr(2);
  if (name.starts_with(std::string(policyNamespace) + "::") ||
      name.starts_with(std::string(boundaryNamespace) + "::"))
    return name;
  const auto split = name.find("::");
  if (split == std::string::npos || split == 0)
    return {};
  const auto found = aliases.find(name.substr(0, split));
  if (found == aliases.end())
    return {};
  const Alias* visible = nullptr;
  for (const auto& alias : found->second)
    if (alias.global && alias.start <= tokens.front().offset && tokens.front().offset < alias.end)
      visible = &alias;
  if (visible == nullptr || !visible->target.starts_with("::"))
    return {};
  const auto target = visible->target.substr(2);
  if (!oneOf(target, {policyNamespace, boundaryNamespace, directNamespace}))
    return {};
  return target + name.substr(split);
}

/// Accept simple positive integer budgets, named constants and their products.
bool snapshotBudget(Tokens values) {
  if (values.empty())
    return false;
  for (std::size_t i = 0; i < values.size();) {
    const std::string_view first = values[i].text;
    if (!first.empty() && first.front() >= '1' && first.front() <= '9') {
      const auto suffix = first.find_first_not_of("0123456789");
      if (suffix != std::string_view::npos &&
          !oneOf(first.substr(suffix), {"U", "UL", "ULL", "u", "ul", "ull"}))
        return false;
      ++i;
    } else {
      if (first == "::")
        ++i;
      if (!identifier(tokenText(values, i)) || oneOf(tokenText(values, i), {"true", "false"}))
        return false;
      ++i;
      while (tokenText(values, i) == "::" && identifier(tokenText(values, i + 1)))
        i += 2;
    }
    if (i == values.size())
      return true;
    if (values[i++].text != "*")
      return false;
  }
  return false;
}

/// Record the proposed substitution or its reason for manual review.
struct Rewrite {
  /// Explain which constraint prevents an automatic edit.
  std::string reason;
  /// Hold the safe shorthand text when substitution is possible.
  std::string replacement;
  /// Borrow the recognized policy for subsequent composition and header checks.
  const Policy* policy = nullptr;
};

/// Evaluate one annotation against supported syntax and macro visibility.
Rewrite annotationRewrite(Tokens tokens, std::u16string_view source, const Aliases& aliases) {
  const auto braceIt = std::find_if(tokens.begin(), tokens.end(),
                                    [](const auto& token) { return token.text == "{"; });
  if (braceIt == tokens.end() || tokens.back().text != "}")
    return {"annotation expression is not a known policy construction", {}, {}};
  const auto brace = static_cast<std::size_t>(braceIt - tokens.begin());
  int depth = 0;
  auto close = brace;
  for (; close < tokens.size(); ++close) {
    if (tokens[close].text == "{")
      ++depth;
    if (tokens[close].text == "}" && --depth == 0)
      break;
  }
  if (close != tokens.size() - 1)
    return {"annotation contains unfamiliar expressions or composition", {}, {}};
  const auto head = tokens.first(brace);
  const auto values = tokens.subspan(brace + 1, tokens.size() - brace - 2);
  const auto angleIt =
      std::find_if(head.begin(), head.end(), [](const auto& token) { return token.text == "<"; });
  const auto angle = static_cast<std::size_t>(angleIt - head.begin());
  const bool templated = angle < head.size();
  const auto name = canonicalName(head.first(angle), aliases);
  const auto separator = name.rfind("::");
  const auto* policy = separator == std::string::npos
                           ? nullptr
                           : namedPolicy(std::string_view(name).substr(separator + 2));
  if (!policy || std::string_view(name).substr(0, separator) != policy->scope)
    return {
      "policy lookup is not proven global or is outside the annotation spelling surface", {}, {}};
  const std::string macro(policy->macro);
  const auto value =
      values.empty() ? std::string{} : slice(source, values.front().offset, values.back().end);
  if (policy->header() == APPLICATION_BOUNDARY) {
    if (templated)
      return {"controller tags have no template arguments", {}, policy};
    if (policy->name == "IntentEndpoint" && values.empty())
      return {{}, macro, policy};
    if (policy->name == "InteractionEndpoint") {
      if (values.empty())
        return {{}, macro + "()", policy};
      if ((values.size() == 1 ||
           (values.size() == 4 && spelling(values.first(3)) == ".replaceable=")) &&
          oneOf(values.back().text, {"true", "false"}))
        return {{}, macro + "(" + value + ")", policy};
    }
    if (policy->name == "Snapshot" && snapshotBudget(values))
      return {{}, macro + "(" + value + ")", policy};
    if (policy->name == "Event" && !values.empty() &&
        oneOf(values.back().text, {"Transient", "Critical", "LatestState"}) &&
        canonicalName(values, aliases) ==
            std::string(boundaryNamespace) + "::EventDelivery::" + values.back().text)
      return {{}, macro + "(" + values.back().text + ")", policy};
    return {"controller annotation requires an exact delivery, budget or initializer", {}, policy};
  }
  const auto typeTokens = templated && angle + 1 < head.size()
                              ? head.subspan(angle + 1, head.size() - angle - 2)
                              : Tokens{};
  const auto type =
      templated && head.back().text.ends_with('>')
          ? trim(source.substr(head[angle].end, head.back().end - 1 - head[angle].end))
          : std::string{};
  if (templated && !oneOf(head.back().text, {">", ">>"}))
    return {"complex template closure requires manual review", {}, {}};
  if (oneOf(policy->name, {"Minimum", "Maximum"})) {
    if (type.empty() && !value.empty() && !policy->alternates.front().macro.empty())
      return {{}, std::string(policy->alternates.front().macro) + "(" + value + ")", policy};
    if (type.empty() || value.empty() ||
        std::any_of(typeTokens.begin(), typeTokens.end(),
                    [](const auto& token) { return token.text == ","; }))
      return {
        "typed bound requires one visible type argument; use a scoped type alias for template "
        "commas",
        {},
        {}};
    return {{}, macro + "(" + type + ", " + value + ")", policy};
  }
  if (oneOf(policy->name, {"Presentation", "CatalogProvider"})) {
    if (type.empty() || !value.empty())
      return {"unfamiliar templated policy construction", {}, {}};
    return {{}, macro + "(" + type + ")", policy};
  }
  if (!type.empty())
    return {"unfamiliar policy template arguments", {}, {}};
  if (oneOf(policy->name, {"Finite", "RuntimeDestination"})) {
    if (!value.empty())
      return {"marker policy has unfamiliar initialization", {}, {}};
    return {{}, macro, policy};
  }
  if (value.empty())
    return {"bound policy has no explicit value", {}, {}};
  if (policy->name == "MaxBytes") {
    const auto bound = canonicalName(values, aliases);
    for (const auto& alternate : policy->alternates)
      if (bound == std::string(policy->scope) + "::" + std::string(alternate.constant))
        return {{}, std::string(alternate.macro), policy};
  }
  return {{}, macro + "(" + value + ")", policy};
}

/// Retain original text and one-based coordinates for a UTF-16 interval.
Json sourceSpan(std::string_view path, const cpd::SourceCoordinates& coordinates, std::size_t start,
                std::size_t end) {
  const auto& lines = coordinates.lines;
  const auto startLine = coordinates.lineAt(start);
  const auto endLine = coordinates.lineAt(end > start ? end - 1 : start);
  return {{"path", path},
          {"start", startLine},
          {"end", endLine},
          {"column", start - lines[startLine - 1] + 1},
          {"endColumn", end - lines[endLine - 1] + 1},
          {"start_offset", start},
          {"end_offset", end},
          {"text", slice(coordinates.units, start, end)}};
}
}  // namespace

Json sourceOccurrence(std::string_view path, const cpd::SourceCoordinates& coordinates,
                      Json occurrence) {
  occurrence["path"] = path;
  const auto [start, end] = coordinates.range(occurrence);
  occurrence["start_offset"] = start;
  occurrence["end_offset"] = end;
  occurrence["text"] = slice(coordinates.units, start, end);
  return occurrence;
}

Json sourceOccurrence(std::string_view path, std::string_view source, const Json& occurrence) {
  return sourceOccurrence(path, cpd::SourceCoordinates(source), occurrence);
}

std::vector<std::string> conflictingMacros(std::string_view path, std::string_view source) {
  const auto text = cpd::toUtf16(source);
  return conflicts(path, preprocessorRegions(text, cpd::tokenizeCpp(std::u16string_view(text))));
}

std::set<std::string> inventoryMacroConflicts(const std::map<std::string, std::string>& sources) {
  std::set<std::string> result;
  for (const auto& [path, source] : sources) {
    const auto names = conflictingMacros(path, source);
    result.insert(names.begin(), names.end());
  }
  return result;
}

namespace {
/// Return the stopping token and remaining template delimiter balance.
struct AngleSpan {
  /// First token beyond the scanned template argument sequence.
  std::size_t end;
  /// Remaining angle depth, with zero indicating a balanced sequence.
  int depth;
};

/// Scan nested template arguments within a limit, optionally skipping paired groups.
AngleSpan scanAngles(const cpd::SourceIndex& index, std::size_t open, std::size_t limit,
                     bool stop_on_underflow = true, bool skip_groups = false) {
  int depth = 1;
  auto end = open + 1;
  for (; end < limit && (stop_on_underflow ? depth > 0 : depth != 0); ++end) {
    if (skip_groups) {
      const auto close = index.pairs.find(end);
      if (close != index.pairs.end() && close->second > end) {
        end = close->second;
        continue;
      }
    }
    if (index.tokens[end].text == "<")
      ++depth;
    else if (oneOf(index.tokens[end].text, {">", ">>"}))
      depth -= static_cast<int>(index.tokens[end].text.size());
  }
  return {end, depth};
}
}  // namespace

std::optional<std::size_t> invocationEnd(const cpd::SourceIndex& index, std::size_t start) {
  const Tokens tokens = index.tokens;
  if (start >= tokens.size())
    return std::nullopt;
  const auto limit = start + std::min<std::size_t>(tokens.size() - start, 2048);
  auto next = start + 1;
  if (tokenText(tokens, next) == "<") {
    const auto span = scanAngles(index, next, limit, true, true);
    if (span.depth != 0)
      return std::nullopt;
    next = span.end;
  }
  if (tokenText(tokens, next) != "(")
    return std::nullopt;
  const auto close = index.pairs.find(next);
  if (close != index.pairs.end() && close->second > next && close->second < limit)
    return close->second + 1;
  return std::nullopt;
}

namespace {
/// Identify annotation candidates and assess substitutions in their lexical scopes.
Classification classify(std::string_view path, const cpd::SourceIndex& index,
                        const Preprocessing& preprocessingInfo, const Options& options) {
  const std::u16string_view textSource = index.coordinates.units;
  const Tokens tokens = index.tokens;
  const auto& lines = index.coordinates.lines;
  const auto aliases = index.balanced ? policyAliases(index, preprocessingInfo) : Aliases{};
  auto localConflicts = options.macroConflicts;
  const auto local = conflicts(path, preprocessingInfo.regions);
  localConflicts.insert(local.begin(), local.end());
  Classification classification;
  auto& candidates = classification.candidates;

  /// Retain one annotation while checking adjacent numeric policies.
  struct Annotation {
    /// Index of the first token in this annotation.
    std::size_t start;
    /// Exclusive token boundary for grouping consecutive annotations.
    std::size_t end;
    /// Keep the initial rewrite decision for later scope checks.
    Rewrite rewrite;
    /// Identify an annotation already expressed with a macro.
    bool shortened;
  };

  /// Associate an enclosing name with its lexical boundary.
  struct Scope {
    /// Expire the containing scope when traversal reaches this token.
    std::size_t end;
    /// Report the owning scope alongside declaration evidence.
    Json name;
  };

  std::vector<Annotation> annotations;
  std::vector<Scope> scopes;
  std::vector<Json> declarationOwners;
  declarationOwners.reserve(tokens.size());
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    while (!scopes.empty() && scopes.back().end <= i)
      scopes.pop_back();
    const auto pair = index.pairs.find(i);
    if (tokens[i].text == "{" && pair != index.pairs.end() && pair->second > i) {
      std::string_view name;
      if (i > 0) {
        const auto previous = tokens[i - 1].text == "=" ? (i >= 2 ? i - 2 : tokens.size()) : i - 1;
        name = tokenText(tokens, previous);
      }
      scopes.push_back({pair->second, identifier(name) ? Json(name)
                                      : scopes.empty() ? Json(nullptr)
                                                       : scopes.back().name});
    }
    declarationOwners.push_back(scopes.empty() ? Json(nullptr) : scopes.back().name);
  }
  const auto tokenEnd = [&](std::size_t position) {
    const auto pair = index.pairs.find(position);
    return pair != index.pairs.end() && pair->second > position ? pair->second : position;
  };
  const auto context = [&](std::size_t start, std::size_t end) -> Json {
    auto finish = end;
    while (finish < tokens.size() && finish - end < 150 && !oneOf(tokens[finish].text, {";", "}"}))
      ++finish;
    auto declarationEnd = end;
    while (declarationEnd < finish) {
      if (macroPolicy(tokens[declarationEnd].text)) {
        ++declarationEnd;
        if (tokenText(tokens, declarationEnd) == "(")
          declarationEnd = tokenEnd(declarationEnd) + 1;
      } else if (tokenText(tokens, declarationEnd) == "[" &&
                 tokenText(tokens, declarationEnd + 1) == "[") {
        declarationEnd = tokenEnd(declarationEnd) + 1;
      } else if (oneOf(tokens[declarationEnd].text, {"=", "{", "("})) {
        break;
      } else {
        ++declarationEnd;
      }
    }
    const bool record = start != 0 && oneOf(tokens[start - 1].text, {"struct", "class"});
    const auto member = record                 ? tokenText(tokens, end)
                        : declarationEnd > end ? tokenText(tokens, declarationEnd - 1)
                                               : std::string_view{};
    const auto startLine =
        std::max<std::size_t>(1, index.coordinates.lineAt(tokens[start].offset) - 1);
    const auto endLine =
        std::min(lines.size(), index.coordinates.lineAt(tokens[std::max(start, end - 1)].end) + 1);
    Json owner = declarationOwners[start];
    if (index.recordOwners[start] >= 0)
      owner = index.records[static_cast<std::size_t>(index.recordOwners[start])].name;
    else if (index.owners[start] >= 0)
      owner = index.functions[static_cast<std::size_t>(index.owners[start])].name;
    return {{"owner", owner},
            {"member", identifier(member) ? Json(member) : Json(nullptr)},
            {"start", startLine},
            {"end", endLine},
            {"text", slice(textSource, lines[startLine - 1],
                           endLine < lines.size() ? lines[endLine] : textSource.size())}};
  };
  const auto add = [&](std::size_t start, std::size_t end, Json categories,
                       std::string_view disposition, std::string_view reason,
                       const Json& extra = Json::object()) {
    if (end <= start)
      return;
    auto candidate = sourceSpan(path, index.coordinates, tokens[start].offset, tokens[end - 1].end);
    candidate["categories"] = std::move(categories);
    candidate["context"] = context(start, end);
    candidate["disposition"] = disposition;
    candidate["reason"] = reason;
    candidate.update(extra);
    candidates.push_back(std::move(candidate));
  };
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    const auto& text = tokens[i].text;
    if (tokens[i].kind != "code" || overlaps(preprocessingInfo.regions, tokens.subspan(i, 1)))
      continue;
    const auto* shortened = macroPolicy(text);
    if (shortened ||
        (text == "[" && tokenText(tokens, i + 1) == "[" && tokenText(tokens, i + 2) == "=")) {
      classification.dependsOnMacroConflicts = true;
      std::size_t end = i + 1;
      Rewrite result;
      if (shortened) {
        if (tokenText(tokens, end) == "(")
          end = tokenEnd(end) + 1;
        result.policy = shortened;
        if (hasConflict(localConflicts, text))
          result.reason = conflictReason;
      } else {
        const auto close = tokenEnd(i);
        if (close <= i + 3 || tokens[close - 1].text != "]") {
          add(i, std::min(i + 4, tokens.size()), {"reflection_annotation"}, "manual",
              "unbalanced annotation syntax");
          continue;
        }
        end = close + 1;
        result = annotationRewrite(tokens.subspan(i + 3, close - i - 4), textSource, aliases);
        const auto macro =
            std::string_view(result.replacement).substr(0, result.replacement.find('('));
        if (hasConflict(localConflicts, macro))
          result.reason = conflictReason;
      }
      const auto span = tokens.subspan(i, end - i);
      if (preprocessingInfo.module)
        result.reason = "module authoring requires manual dependency placement";
      else if (!index.balanced)
        result.reason = "unbalanced syntax requires manual lookup";
      else if (overlaps(preprocessingInfo.conditional, span))
        result.reason = "conditional preprocessing requires manual lookup";
      else if (overlaps(preprocessingInfo.regions, span))
        result.reason = "preprocessing directive inside annotation requires manual lookup";
      annotations.push_back({i, end, std::move(result), shortened != nullptr});
      i = end - 1;
      continue;
    }
    if (text == "template" && tokenText(tokens, i + 1) == "<") {
      const auto end = scanAngles(index, i + 1, tokens.size(), false).end;
      add(i, end, {"template_declaration"}, "manual",
          "template constraints and specialization ownership need semantic review");
    }
    if (oneOf(text, {"MMLTK_REFLECT_FIELDS", "MMLTK_REFLECT_ENUM"})) {
      const auto end = tokenText(tokens, i + 1) == "(" ? tokenEnd(i + 1) + 1 : i + 1;
      add(i, end, {"registration_macro"}, "retained",
          "canonical declaration-local ADL materialization; shortening would hide the boundary");
      i = end - 1;
      continue;
    }
    if (text == "operator" && tokenText(tokens, i + 1) == "==") {
      auto end = i + 2;
      bool defaulted = false;
      while (end < tokens.size() && !oneOf(tokens[end].text, {";", "{"})) {
        defaulted = defaulted || tokens[end].text == "default";
        ++end;
      }
      if (defaulted)
        add(i, std::min(end + 1, tokens.size()), {"defaulted_equality"}, "retained",
            "ordinary equality keeps qualifiers, visibility and diagnostics explicit");
      continue;
    }
    if (text == "[" && tokenText(tokens, i + 1) == "[") {
      auto end = tokenEnd(i) + 1;
      if (tokenText(tokens, end) == "__device__" && tokenText(tokens, end + 1) == "__forceinline__")
        end += 2;
      add(i, end, {"attribute_qualifier"}, "manual",
          "standard attributes remain explicit; repeated CUDA qualifier groups can use a local "
          "valid macro");
      i = end - 1;
      continue;
    }
    if (oneOf(text, {"static_cast", "reinterpret_cast"})) {
      auto end = i + 1;
      while (end < tokens.size() && end < i + 40 && tokens[end].text != "(")
        ++end;
      if (tokenText(tokens, end) == "(")
        add(i, tokenEnd(end) + 1, {"cast"}, "manual",
            "conversion semantics, evaluation and alignment need an owner-level decision");
      continue;
    }
    if (text == "std" && tokenText(tokens, i + 1) == "::" &&
        oneOf(tokenText(tokens, i + 2),
              {"optional", "vector", "array", "span", "inplace_vector"})) {
      auto end = i + 3;
      if (tokenText(tokens, end) == "<") {
        end = scanAngles(index, end, tokens.size()).end;
      }
      Json categories = {tokens[i + 2].text == "optional" ? "optional_declaration"
                                                          : "collection_declaration"};
      if (end - i > 12)
        categories.push_back("long_type");
      add(i, end, std::move(categories), "retained",
          "standard vocabulary preserves ownership and optionality without a parallel alias "
          "system");
      continue;
    }
    if (identifier(text) && tokenText(tokens, i + 1) == "::" &&
        (i == 0 || tokens[i - 1].text != "::")) {
      auto end = i + 1;
      std::size_t depth = 0;
      while (tokenText(tokens, end) == "::" && identifier(tokenText(tokens, end + 1))) {
        end += 2;
        ++depth;
      }
      if (depth >= 2)
        add(i, end, {"qualified_name"}, "manual",
            "use a meaningful scoped using declaration only after checking owner and lookup");
    }
    if ((oneOf(text, {"option", "custom_option", "negative_flag", "option_with_item_policy",
                      "unexposed"}) &&
         tokenText(tokens, i + 1) == "<") ||
        oneOf(text, {"MMLTK_CLI_OPTION", "MMLTK_CLI_NAMED", "MMLTK_CLI_UNEXPOSED"})) {
      const auto end = invocationEnd(index, i);
      add(i, end.value_or(i + 1),
          {oneOf(text, {"unexposed", "MMLTK_CLI_UNEXPOSED"}) ? "descriptor_exclusion"
                                                             : "nested_descriptor"},
          "manual",
          end ? "complete lexical binding; preserve every option identity and policy"
              : "incomplete or over-limit binding requires manual inspection",
          {{"complete", end.has_value()}});
    }
  }
  // Treat each contiguous annotation run as a unit. Never rewrite only
  // part of an ambiguous construction or move a comment between its policies.
  const auto emit = [&](const Annotation& annotation, bool composition, std::string_view reason) {
    const auto& [start, end, rewrite, shortened] = annotation;
    Json categories = {"reflection_annotation"};
    if (rewrite.policy && rewrite.policy->typedLimit)
      categories.push_back("typed_limit");
    if (composition)
      categories.push_back("adjacent_annotation_composition");
    if (shortened)
      categories.push_back("shortened_annotation");
    Json extra = Json::object();
    if (rewrite.policy) {
      extra["policy"] = rewrite.policy->name;
      extra["header"] = rewrite.policy->header();
    }
    if (!rewrite.reason.empty())
      reason = rewrite.reason;
    if (!reason.empty()) {
      add(start, end, std::move(categories), "manual", reason, extra);
    } else if (shortened) {
      add(start, end, std::move(categories), "retained",
          "already uses the canonical syntax-only spelling", extra);
    } else {
      extra["replacement"] = rewrite.replacement;
      add(start, end, std::move(categories), "rewrite",
          "canonical typed construction; macro expands to the same annotation expression", extra);
    }
  };
  for (std::size_t i = 0; i < annotations.size();) {
    auto end = i + 1;
    while (end < annotations.size() && annotations[end - 1].end == annotations[end].start)
      ++end;
    const auto startToken = annotations[i].start;
    const auto endToken = annotations[end - 1].end;
    const auto span = std::u16string_view(textSource)
                          .substr(tokens[startToken].offset,
                                  tokens[endToken - 1].end - tokens[startToken].offset);
    std::string_view reason;
    if (span.find(u'/') != std::u16string_view::npos &&
        std::ranges::any_of(cpd::tokenizeCpp(span, true),
                            [](const auto& token) { return token.kind == "comment"; }))
      reason = "comment inside annotation composition must retain its source attachment";
    const auto member = tokenText(tokens, endToken);
    std::size_t firstBound = end;
    std::size_t bounds = 0;
    const Composition* shortened = nullptr;
    bool floatBound = false;
    bool doubleBound = false;
    for (auto j = i; j < end; ++j) {
      const auto& item = annotations[j];
      if (reason.empty() && !item.rewrite.reason.empty())
        reason = "adjacent composition contains an unfamiliar or ambiguous annotation";
      if (!item.rewrite.policy)
        continue;
      if (const auto* existing = compositionFor(item.rewrite.policy->macro)) {
        if (reason.empty() && shortened)
          reason = "multiple shortened numeric policies";
        shortened = existing;
      } else if (std::ranges::any_of(compositions, [&](const Composition& value) {
                   return std::ranges::contains(value.parts, item.rewrite.policy, &Bound::policy);
                 })) {
        const auto expression = tokens.subspan(item.start, item.end - item.start);
        for (const auto& token : expression) {
          floatBound = floatBound || token.text == "float";
          doubleBound = doubleBound || token.text == "double";
        }
        firstBound = std::min(firstBound, j);
        ++bounds;
      }
    }
    if (reason.empty() && path.ends_with("/training_identity_v1.h"))
      reason = "frozen training identity retains its own policies";
    if (reason.empty() && shortened && (shortened->member != member || bounds))
      reason = "shortened numeric policy requires its exact member type and no additional bounds";
    const Composition* matched = nullptr;
    if (reason.empty() && bounds != 0 &&
        (member == "float" || member == "double" || floatBound || doubleBound)) {
      const auto exact = [&](const Composition& candidate) {
        if (member != candidate.member || bounds != candidate.parts.size())
          return false;
        for (std::size_t part = 0; part < bounds; ++part) {
          const auto& item = annotations[firstBound + part];
          const auto& bound = candidate.parts[part];
          if (item.rewrite.policy != bound.policy)
            return false;
          const auto expected = std::string(bound.policy->macro) + std::string(bound.arguments);
          if (!item.shortened) {
            if (item.rewrite.replacement != expected)
              return false;
          } else {
            const auto actual = tokens.subspan(item.start, item.end - item.start);
            if (!std::ranges::equal(actual, cpd::tokenizeCpp(expected), {}, &cpd::Token::text,
                                    &cpd::Token::text))
              return false;
          }
        }
        return true;
      };
      if (const auto found = std::ranges::find_if(compositions, exact);
          found != std::end(compositions)) {
        matched = found;
        if (hasConflict(localConflicts, matched->policy.macro))
          reason = conflictReason;
      } else if (member == "float" || floatBound) {
        reason = "float policies do not form the exact ordered unit interval triple";
      } else if (bounds > 1 || (doubleBound && member != "double")) {
        reason = "double policies do not form an exact ordered numeric composition";
      }
    }
    for (auto j = i; j < end; ++j) {
      if (reason.empty() && matched && j == firstBound) {
        emit({annotations[j].start,
              annotations[j + bounds - 1].end,
              {{}, std::string(matched->policy.macro), &matched->policy},
              false},
             true, {});
        j += bounds - 1;
      } else {
        emit(annotations[j], end - i > 1, reason);
      }
    }
    i = end;
  }
  for (const auto& fn : index.functions)
    if (fn.open > fn.start && !overlaps(preprocessingInfo.regions, tokens.subspan(fn.start, 1)))
      add(fn.start, fn.open, {"function_signature"}, "retained",
          "ordinary function signature retains access, qualifiers and exception behavior");
  std::stable_sort(candidates.begin(), candidates.end(), [](const Json& a, const Json& b) {
    return a["start_offset"] != b["start_offset"] ? a["start_offset"] < b["start_offset"]
                                                  : a["end_offset"] < b["end_offset"];
  });
  return classification;
}
}  // namespace

Classification classifyDeclarations(std::string_view path, std::string_view source,
                                    const Options& options) {
  const cpd::SourceIndex index(source);
  return classify(path, index, preprocessing(path, index), options);
}

Json formatDeclarationSource(std::string_view path, std::string_view source,
                             const Options& options) {
  const cpd::SourceIndex index(source);
  const std::u16string_view text = index.coordinates.units;
  const auto preprocessingInfo = preprocessing(path, index);
  Json result;
  result["candidates"] = classify(path, index, preprocessingInfo, options).candidates;
  Json edits = Json::array();
  std::map<std::string_view, std::size_t> required;
  for (const auto& candidate : result["candidates"]) {
    if (candidate["disposition"] == "manual" || !candidate.contains("header"))
      continue;
    const auto start = candidate["start_offset"].get<std::size_t>();
    // Candidates are in source order. Keep the first use for each owner.
    required.try_emplace(candidate["header"].get_ref<const std::string&>(), start);
    if (candidate["disposition"] == "rewrite") {
      const auto end = candidate["end_offset"].get<std::size_t>();
      auto replacement = candidate["replacement"].get<std::string>();
      if (start != 0 && word(text[start - 1]))
        replacement.insert(0, 1, ' ');
      if (end < text.size() && !whitespace(text[end]))
        replacement += ' ';
      edits.push_back({{"start", start},
                       {"end", end},
                       {"replacement", replacement},
                       {"reason", candidate["reason"]}});
    }
  }
  required.erase(path);
  for (const auto i : preprocessingInfo.globalIncludes) {
    if (required.empty())
      break;
    const auto& region = preprocessingInfo.regions[i];
    if (!oneOf(region.spelling, {"angle", "quote"}))
      continue;
    const auto matches = [&](std::string_view header) {
      return region.argument == includeSpelling(header) ||
             (region.spelling == "quote" && region.argument == includeSpelling(header, path));
    };
    std::erase_if(required, [&](const auto& owner) {
      return region.end <= owner.second &&
             (matches(owner.first) ||
              (owner.first == ANNOTATION_HEADER && matches(DECLARATION_SURFACE)));
    });
  }
  for (const auto& header : std::views::keys(required)) {
    const auto offset = preprocessingInfo.insertion;
    const auto newline = source.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
    edits.push_back({{"start", offset},
                     {"end", offset},
                     {"replacement",
                      "#include \"" + std::string(includeSpelling(header, path)) + "\"" + newline},
                     {"reason", "direct self-contained annotation dependency"}});
  }
  std::stable_sort(edits.begin(), edits.end(), [](const Json& a, const Json& b) {
    return a["start"] != b["start"] ? a["start"] < b["start"] : a["end"] < b["end"];
  });
  std::string output;
  output.reserve(source.size());
  std::size_t cursor = 0;
  for (const auto& edit : edits) {
    const auto start = edit["start"].get<std::size_t>();
    if (start < cursor)
      throw std::runtime_error("overlapping declaration edits in " + std::string(path));
    output += slice(text, cursor, start);
    output += edit["replacement"].get<std::string>();
    cursor = edit["end"].get<std::size_t>();
  }
  output += slice(text, cursor, text.size());
  result["edits"] = std::move(edits);
  result["output"] = output;
  result["changed"] = output != source;
  return result;
}
}  // namespace mmltk::tools::declarations
