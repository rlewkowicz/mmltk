module;
// Native counterpart of format_declarations.test.mjs with controller and policy fixtures.
// Run from the repository root (REPO_ROOT); the existing text fixtures and real
// training declaration source are read directly without interpreter execution.
#include "cpp_test_macros.hpp"
export module mmltk.tools.tests.format_declarations_test;
import std;
import mmltk.tools.cleanup.cpd_patterns;
import mmltk.tools.cleanup.declaration_patterns;
import mmltk.tools.format_declarations;
import mmltk.tools.generate_cleanup_json;
import mmltk.tools.tests.cpp_test_support;
import mmltk.tools.cpp_support;
import mmltk.tools.cpp_text;

namespace formatter_test {
using Json = mmltk::tools::json;
using namespace mmltk::tools::declarations;
using mmltk::tools::cleanup::buildInventory;
using mmltk::tools::cleanup::CLEANUP_PROFILES;
using mmltk::tools::cleanup::detectorArguments;
using mmltk::tools::cleanup::parseArgs;
using mmltk::tools::cleanup::parseCpdXml;
using mmltk::tools::cleanup::rawCpdReport;
using mmltk::tools::cleanup::REPO_ROOT;
using mmltk::tools::cpd::SourceCoordinates;
using mmltk::tools::cpd::tokenizeCpp;
using mmltk::tools::formatter::declarationFormatReport;
using mmltk::tools::formatter::parseFormatArgs;
using namespace mmltk::tools::testing;

std::string fixture(std::string_view name) {
  return mmltk::tools::read_text(REPO_ROOT / "tools/tests/fixtures/declarations" /
                                 (std::string(name) + ".txt"));
}

const std::string& text(const Json& value) {
  return value.get_ref<const std::string&>();
}

using mmltk::tools::includes;

bool contains(std::string_view source, std::string_view value) {
  return source.find(value) != std::string_view::npos;
}

const std::string& sourcePath() {
  static const std::string value = "src/fixture.h";
  return value;
}

const std::string fieldInclude = "#include \"frameworks/reflection/declaration_annotations.h\"";
const std::string boundaryInclude = "#include \"controller/contracts/application_boundary.h\"";
const std::string surfaceInclude = "#include \"frameworks/reflection/reflected_declarations.h\"";

void registered_surface() {
  const std::string request = "struct Request { MMLTK_MAX_BYTES(64) std::string name; };\n";
  const auto source = surfaceInclude + "\n" + request;
  const auto result = formatDeclarationSource(sourcePath(), source);
  CHECK(result.at("output") == source);
  CHECK(result.at("candidates").front().at("header") == ANNOTATION_HEADER);
  const auto conditional = "#if ENABLED\n" + surfaceInclude + "\n#endif\n" + request;
  CHECK(text(formatDeclarationSource(sourcePath(), conditional).at("output"))
            .starts_with(fieldInclude + "\n"));
  const auto peer = "src/frameworks/reflection/peer.h";
  const auto direct = "#include \"declaration_annotations.h\"\n" + request;
  CHECK(formatDeclarationSource(peer, request).at("output") == direct);
  CHECK(!formatDeclarationSource(peer, direct).at("changed").get<bool>());
  CHECK(!formatDeclarationSource(peer, "#include \"reflected_declarations.h\"\n" + request)
             .at("changed")
             .get<bool>());
  CHECK(formatDeclarationSource(sourcePath(), direct).at("output") == fieldInclude + "\n" + direct);
  CHECK(formatDeclarationSource(ANNOTATION_HEADER, request).at("output") == request);
}

void preservation() {
  const auto canonical = fixture("canonical");
  const auto result = formatDeclarationSource(sourcePath(), canonical);
  CHECK(result.at("changed") == true);
  const auto& output = text(result.at("output"));
  for (const std::string_view expected : {
         "MMLTK_MAX_ITEMS(kTrainingSourceCapacity) std::vector<MetricSource> available",
         "MMLTK_MAX_ITEMS(kMaximumTrainingModels + 1U)",
         "MMLTK_MAX_BYTES(64) MMLTK_MIN_BYTES(1) std::string identity",
         "MMLTK_MAX_PATH_BYTES std::filesystem::path",
         "MMLTK_UNIT_DOUBLE double fraction = 0.5",
         "MMLTK_CATALOG(Catalog<int, float>)",
         "MMLTK_MAX_ITEMS(std::integral_constant<std::size_t, 2>::value)",
       })
    CHECK(contains(output, expected));
  const auto trailer = canonical.substr(canonical.find("// [[="));
  CHECK(output.ends_with(trailer));
  CHECK(contains(output, "identity = \"MMLTK_MAX_BYTES(99)\""));
  CHECK(contains(output, "bool operator==(const TrainingSourceCatalog&) const = default;"));
  CHECK(contains(output, "MMLTK_REFLECT_FIELDS(TrainingSourceCatalog)"));
  const auto header = output.find(fieldInclude);
  CHECK(header != std::string::npos);
  CHECK(output.find(fieldInclude, header + fieldInclude.size()) == std::string::npos);
}

void idempotence() {
  const auto canonical = fixture("canonical");
  const auto first = formatDeclarationSource(sourcePath(), canonical);
  const auto second = formatDeclarationSource(sourcePath(), text(first.at("output")));
  CHECK(second.at("output") == first.at("output"));
  CHECK(second.at("edits").size() == 0);
  CHECK(second.at("changed") == false);
  const auto& candidates = first.at("candidates");
  const auto available = std::find_if(candidates.begin(), candidates.end(), [](const auto& item) {
    return item.value("replacement", "") == "MMLTK_MAX_ITEMS(kTrainingSourceCapacity)";
  });
  CHECK(available != candidates.end());
  CHECK(available->at("context").at("owner") == "TrainingSourceCatalog");
  CHECK(available->at("context").at("member") == "available");
  CHECK(includes(available->at("categories"), "typed_limit"));
  const auto start = available->at("start_offset").get<std::size_t>();
  CHECK(available->at("text") ==
        canonical.substr(start, available->at("end_offset").get<std::size_t>() - start));
  CHECK(std::any_of(
      second.at("candidates").begin(), second.at("candidates").end(),
      [](const auto& item) { return includes(item.at("categories"), "shortened_annotation"); }));
}

void uncertain_declarations() {
  const auto ambiguous = fixture("ambiguous");
  const auto result = formatDeclarationSource(sourcePath(), ambiguous);
  CHECK(result.at("output") == ambiguous);
  CHECK(result.at("edits").size() == 0);
  auto annotations = Json::array();
  for (const auto& item : result.at("candidates")) {
    if (includes(item.at("categories"), "reflection_annotation"))
      annotations.push_back(item);
  }
  CHECK(annotations.size() == 7);
  CHECK(std::all_of(annotations.begin(), annotations.end(), [](const auto& item) {
    return item.at("disposition") == "manual" && !text(item.at("reason")).empty();
  }));
  for (const std::string_view reason : {"composition", "conditional", "comment"}) {
    CHECK(std::any_of(annotations.begin(), annotations.end(),
                      [&](const auto& item) { return contains(text(item.at("reason")), reason); }));
  }
}

void namespace_lookup() {
  const std::string declaration = "[[= ::policy::MaxBytes{8}]] std::string value;";
  for (const auto& source : std::vector<std::string>{
         declaration + "\nnamespace policy = ::mmltk::frameworks::reflection;",
         "namespace outer { namespace policy = ::mmltk::frameworks::reflection; }\n" + declaration,
         "namespace policy = ::mmltk::frameworks::reflection;\nstruct policy {};\n" + declaration,
         "namespace policy = mmltk::frameworks::reflection;\n" + declaration,
       })
    CHECK(formatDeclarationSource(sourcePath(), source).at("changed") == false);
  CHECK(
      formatDeclarationSource(
          sourcePath(), "namespace policy = ::mmltk::frameworks::reflection;\nnamespace owner {\n" +
                            declaration + "\n}")
          .at("changed") == true);
}

void relative_policies() {
  for (const std::string source : {
         "[[= mmltk::frameworks::reflection::MaxBytes{8}]] std::string value;\n",
         "namespace owner { namespace mmltk::frameworks::reflection { struct MaxBytes { int value; "
         "}; }\n"
         "[[= mmltk::frameworks::reflection::MaxBytes{8}]] std::string value; }\n",
         "namespace owner { namespace policy = mmltk::frameworks::reflection;\n[[= "
         "policy::MaxBytes{8}]] std::string value; }\n",
         "namespace policy = ::mmltk::frameworks::reflection;\nstruct Owner : ForeignBase { [[= "
         "policy::MaxBytes{8}]] std::string value; };\n",
       }) {
    const auto result = formatDeclarationSource(sourcePath(), source);
    CHECK(result.at("output") == source);
    CHECK(std::any_of(result.at("candidates").begin(), result.at("candidates").end(),
                      [](const auto& candidate) {
                        return contains(text(candidate.at("reason")), "not proven global");
                      }));
  }
  const std::string source =
      "namespace owner { namespace mmltk {}\n[[= ::mmltk::frameworks::reflection::MaxBytes{8}]] "
      "std::string value; }\n";
  CHECK(contains(text(formatDeclarationSource(sourcePath(), source).at("output")),
                 "MMLTK_MAX_BYTES(8)"));
}

void named_bounds() {
  const std::string source =
      "[[= "
      "::mmltk::frameworks::reflection::MaxBytes{mmltk::frameworks::reflection::kMaximumPathBytes}]"
      "] std::string value;\n";
  const auto result = formatDeclarationSource(sourcePath(), source);
  CHECK(contains(text(result.at("output")),
                 "MMLTK_MAX_BYTES(mmltk::frameworks::reflection::kMaximumPathBytes)"));
  CHECK(formatDeclarationSource(sourcePath(), text(result.at("output"))).at("changed") == false);
  auto global = source;
  global.replace(global.find("{mmltk"), 6, "{::mmltk");
  CHECK(contains(text(formatDeclarationSource(sourcePath(), global).at("output")),
                 "MMLTK_MAX_PATH_BYTES std::string value;"));
}

void macro_conflicts() {
  const std::string definition = "#define MMLTK_MAX_BYTES(...) other(__VA_ARGS__)\n";
  CHECK(conflictingMacros("src/conflict.h", definition) ==
        std::vector<std::string>{"MMLTK_MAX_BYTES"});
  CHECK(conflictingMacros(ANNOTATION_HEADER, definition).empty());
  const std::string annotation =
      "[[= ::mmltk::frameworks::reflection::MaxBytes{8}]] std::string value;\n";
  for (const auto& conflict : std::vector<std::string>{definition, "#undef MMLTK_MAX_BYTES\n"}) {
    const auto report =
        declarationFormatReport({"src/conflict.h", sourcePath()},
                                {{"src/conflict.h", conflict}, {sourcePath(), annotation}});
    CHECK(report.at("summary").at("rewrite") == 0);
    CHECK(report.at("macro_conflicts") == Json::array({"MMLTK_MAX_BYTES"}));
    const auto& files = report.at("files");
    const auto file = std::find_if(files.begin(), files.end(), [](const auto& item) {
      return item.at("path") == sourcePath();
    });
    CHECK(file != files.end());
    CHECK(contains(text(file->at("candidates").at(0).at("reason")), "conflicting"));
  }
}

std::string formatted_controller_source(std::string_view source) {
  auto result = formatDeclarationSource(sourcePath(), source);
  auto& output = result.at("output").get_ref<std::string&>();
  CHECK(contains(output, boundaryInclude));
  return std::move(output);
}

void controller_declarations() {
  const std::string source = R"fixture(#pragma once
                                  namespace boundary = ::mmltk::controller::contracts::reflection;
                                  namespace direct = ::mmltk::controller::contracts::reflection::direct;
                                  struct[[= ::boundary::Event{::boundary::EventDelivery::Critical}]] Changed final {};
                                  struct System {
                                   [[= ::mmltk::controller::contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] ns::Result Start(ns::Request) const noexcept;
                                   [[= ::direct::IntentEndpoint{}]] void Stop() noexcept;
                                   [[= ::boundary::direct::InteractionEndpoint{}]] void Input(Mouse);
                                   [[= ::direct::InteractionEndpoint{true}]] void Update(View);
                                   [[= ::direct::InteractionEndpoint{.replaceable = true}]] void Replace(View);
                                   [[= ::boundary::Snapshot{64U * 1024U}]] [[nodiscard]] ns::Snapshot snapshot() const;
                                   [[= ::boundary::Snapshot{::ns::kBudget}]] ns::Snapshot other() const;
                                  };
 )fixture";
  const auto output = formatted_controller_source(source);
  CHECK(!contains(output, fieldInclude));
  for (const std::string_view expected : {
         "struct MMLTK_EVENT(Critical) Changed final {};",
         "MMLTK_INTENT [[nodiscard]] ns::Result Start(ns::Request) const noexcept;",
         "MMLTK_INTENT void Stop() noexcept;",
         "MMLTK_INTERACTION() void Input(Mouse);",
         "MMLTK_INTERACTION(true) void Update(View);",
         "MMLTK_INTERACTION(.replaceable = true) void Replace(View);",
         "MMLTK_SNAPSHOT(64U * 1024U) [[nodiscard]] ns::Snapshot snapshot() const;",
         "MMLTK_SNAPSHOT(::ns::kBudget) ns::Snapshot other() const;",
       })
    CHECK(contains(output, expected));
  CHECK(formatDeclarationSource(sourcePath(), output).at("changed") == false);
  const auto manual = R"fixture(namespace boundary = ::mmltk::controller::contracts::reflection;
                           namespace shadow {
                           namespace boundary = ::foreign;
                           [[= boundary::direct::IntentEndpoint{}]] void Stop();
                           [[= ::boundary::direct::IntentEndpoint{/* keep */}]] void Halt();
                           [[= ::boundary::direct::InteractionEndpoint{2}]] void Narrow(Input);
                           [[= ::boundary::direct::InteractionEndpoint{.replaceable = choice}]] void Input(Mouse);
                           [[= ::boundary::Snapshot{}]] State empty();
                           [[= ::boundary::Snapshot{-1}]] State negative();
                           [[= ::boundary::Snapshot{1.5}]] State fractional();
                           [[= ::boundary::Snapshot{budget()}]] State called();
                           [[= ::mmltk::frameworks::reflection::Snapshot{64U}]] State foreign();
                           struct[[= ::boundary::Event{boundary::EventDelivery::Transient}]] Relative {};
                           struct[[= ::boundary::Event{::boundary::EventDelivery::Unknown}]] Unknown {};
                           }  // namespace shadow
 )fixture";
  CHECK(formatDeclarationSource(sourcePath(), manual).at("output") == manual);
}

void unit_triples() {
  const std::string source = R"fixture(namespace p = ::mmltk::frameworks::reflection;
                                  struct Request {
                                   [[= ::p::Minimum<float>{0.0F}]][[= ::p::Maximum<float>{1.0F}]][[= ::p::Finite{}]] float threshold = 0.25F;
                                   MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE MMLTK_PRESENTATION(::p::PresentationKind::UnitInterval) float second = 1.0F;
                                   [[= ::p::Minimum<float>{0.0F}]] MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float third{};
                                   [[= ::p::Minimum<double>{0.0}]][[= ::p::Finite{}]] double learning_rate = 2.0;
                                   MMLTK_MINIMUM(double, 0.0) [[= ::p::Finite{}]] MMLTK_PRESENTATION(::p::PresentationKind::Norm) double norm{};
                                   [[= ::p::Minimum<double>{0.0}]] MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE double momentum = 0.9;
                                   [[= ::p::Minimum<double>{0.0}]] double standalone = 3.0;
                                   MMLTK_INTENT void Stop();
                                  };
 )fixture";
  const auto output = formatted_controller_source(source);
  CHECK(contains(output, fieldInclude));
  CHECK(contains(output, "MMLTK_UNIT_FLOAT float threshold = 0.25F;"));
  CHECK(contains(output,
                 "MMLTK_UNIT_FLOAT MMLTK_PRESENTATION(::p::PresentationKind::UnitInterval) float "
                 "second = 1.0F;"));
  CHECK(contains(output, "MMLTK_UNIT_FLOAT float third{};"));
  CHECK(contains(output, "MMLTK_NONNEGATIVE_DOUBLE double learning_rate = 2.0;"));
  CHECK(contains(
      output,
      "MMLTK_NONNEGATIVE_DOUBLE MMLTK_PRESENTATION(::p::PresentationKind::Norm) double norm{};"));
  CHECK(contains(output, "MMLTK_UNIT_DOUBLE double momentum = 0.9;"));
  CHECK(contains(output, "MMLTK_MINIMUM(double, 0.0) double standalone = 3.0;"));
  CHECK(formatDeclarationSource(sourcePath(), output).at("changed") == false);
  const std::string manual = R"fixture(namespace p = ::mmltk::frameworks::reflection;
                                  [[= ::p::Minimum<float>{0.0F}]][[= ::p::Maximum<float>{1.0F}]] float partial;
                                  [[= ::p::Minimum<float>{0.0F}]][[= ::p::Maximum<float>{0.5F}]][[= ::p::Finite{}]] float different;
                                  [[= ::p::Minimum<float>{0.0F}]] /* preserve */[[= ::p::Maximum<float>{1.0F}]][[= ::p::Finite{}]] float comment;
                                  MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) MMLTK_FINITE float integers;
                                  MMLTK_FINITE MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) float ordered;
                                  MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE double wider;
                                  [[= ::p::Minimum<float>{0.0F}]][[= ::p::Maximum<float>{1.0F}]][[= ::p::Finite{}]] double mismatch;
                                  [[= ::p::Minimum<double>{0.0}]] MMLTK_FINITE float narrow;
                                  MMLTK_MINIMUM(double, 0.0) MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE float wrong_width;
                                  [[= ::p::Minimum<double>{0.0}]] MMLTK_FINITE MMLTK_MAXIMUM(double, 1.0) double reordered;
                                  MMLTK_MINIMUM(double, 0.0) MMLTK_FINITE[[= ::p::Finite{}]] double extra;
                                  MMLTK_MINIMUM(double, 0.0) MMLTK_PRESENTATION(::p::PresentationKind::Norm) MMLTK_FINITE double separated;
                                  [[= ::p::Minimum<double>{0.0}]] /* keep */ MMLTK_FINITE double attached;
                                  [[= ::p::Minimum<double>{0.0}]] MMLTK_MAXIMUM(double, 2.0) MMLTK_FINITE double wider_range;
                                  [[= ::p::Minimum<double>{0}]] MMLTK_FINITE double integer_min;
                                  [[= ::p::UnitDouble{}]] double synthetic;
                                  [[= ::p::NonnegativeDouble{}]] double synthetic_pair;
 )fixture";
  const auto included = fieldInclude + "\n";
  CHECK(formatDeclarationSource(sourcePath(), included + manual).at("output") == included + manual);
  const auto frozen =
      included +
      "MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float value;\n"
      "MMLTK_MINIMUM(double, 0.0) MMLTK_FINITE double rate;\n"
      "MMLTK_MINIMUM(double, 0.0) MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE double decay;\n";
  CHECK(formatDeclarationSource("src/backend/models/rfdetr/training/detail/training_identity_v1.h",
                                frozen)
            .at("output") == frozen);
}

void manualAnnotation(std::string_view path, std::string_view source, std::string_view reason) {
  const auto result = formatDeclarationSource(path, source);
  CHECK(result.at("candidates") == classifyDeclarations(path, source).candidates);
  CHECK(result.at("changed") == false);
  CHECK(text(result.at("output")) == source);
  CHECK(result.at("edits").empty());
  CHECK(std::ranges::any_of(result.at("candidates"), [&](const Json& candidate) {
    return includes(candidate.at("categories"), "reflection_annotation") &&
           candidate.at("disposition") == "manual" &&
           contains(text(candidate.at("reason")), reason);
  }));
}

void controller_conflicts() {
  for (const std::string name :
       {"MMLTK_INTENT", "MMLTK_INTERACTION", "MMLTK_SNAPSHOT", "MMLTK_EVENT", "MMLTK_UNIT_FLOAT",
        "MMLTK_UNIT_DOUBLE", "MMLTK_NONNEGATIVE_DOUBLE"}) {
    const bool field = name == "MMLTK_UNIT_FLOAT" || name.ends_with("_DOUBLE");
    const auto definition = "#define " + name + " other\n";
    CHECK(conflictingMacros(field ? ANNOTATION_HEADER : APPLICATION_BOUNDARY, definition).empty());
    CHECK(conflictingMacros(field ? APPLICATION_BOUNDARY : ANNOTATION_HEADER, definition) ==
          std::vector{name});
    CHECK(conflictingMacros("src/conflict.h", "#undef " + name + "\n") == std::vector{name});
    CHECK(conflictingMacros("src/conflict.h", "#define /* owner */ " + name + " replaced\n") ==
          std::vector{name});
    const auto owner = field ? ANNOTATION_HEADER : APPLICATION_BOUNDARY;
    CHECK(
        conflictingMacros(owner, "# /* legal */ define /* owner */ " + name + " other\n").empty());
    CHECK(conflictingMacros(owner, "# /* legal */ undef /* owner */ " + name + "\n") ==
          std::vector{name});
  }
  const std::string endpoint =
      "[[= ::mmltk::controller::contracts::reflection::direct::IntentEndpoint{}]] void Stop();\n";
  const auto included = boundaryInclude + "\n";
  for (const std::string conflict : {
         "# /* legal */ undef MMLTK_INTENT\n",
         "# /* legal */ define MMLTK_INTENT [[maybe_unused]]\n",
         "# /* first\n second */ de\\\nfine /* name */ MMLTK_IN\\\nTENT [[maybe_unused]]\n",
         "#un\\\r\ndef MMLTK_\\\r\nINTENT\r\n",
       }) {
    manualAnnotation(sourcePath(), included + conflict + endpoint, "conflicting");
    const auto report = declarationFormatReport(
        {"src/conflict.h", sourcePath()},
        {{"src/conflict.h", conflict}, {sourcePath(), endpoint + "MMLTK_INTENT void Quit();\n"}},
        {{"files", {sourcePath()}}});
    CHECK(report.at("macro_conflicts") == Json::array({"MMLTK_INTENT"}));
    CHECK(report.at("inventory") == Json::array({sourcePath()}));
    CHECK(report.at("changed_files").empty());
    CHECK(report.at("files").front().at("edits").empty());
    CHECK(report.at("summary").at("rewrite") == 0);
  }
  for (const auto& [macro, source] : std::map<std::string, std::string>{
         {"MMLTK_UNIT_FLOAT",
          "MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float limit;"},
         {"MMLTK_UNIT_DOUBLE",
          "MMLTK_MINIMUM(double, 0.0) MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE double limit;"},
         {"MMLTK_NONNEGATIVE_DOUBLE", "MMLTK_MINIMUM(double, 0.0) MMLTK_FINITE double limit;"},
       }) {
    const auto shortened =
        macro + (macro == "MMLTK_UNIT_FLOAT" ? " float limit;" : " double limit;");
    if (macro == "MMLTK_NONNEGATIVE_DOUBLE")
      CHECK(
          text(
              formatDeclarationSource(sourcePath(), "#undef MMLTK_MAXIMUM\n" + source).at("output"))
              .ends_with(shortened));
    for (const auto& name :
         std::vector<std::string>{macro, "MMLTK_MINIMUM", "MMLTK_MAXIMUM", "MMLTK_FINITE"}) {
      if (macro == "MMLTK_NONNEGATIVE_DOUBLE" && name == "MMLTK_MAXIMUM")
        continue;
      const auto conflict = "#undef " + name + "\n";
      manualAnnotation(sourcePath(), conflict + shortened, "conflicting");
      const auto report = declarationFormatReport(
          {"src/conflict.h", sourcePath()}, {{"src/conflict.h", conflict}, {sourcePath(), source}},
          {{"files", {sourcePath()}}});
      CHECK(report.at("macro_conflicts") == Json::array({name}));
      CHECK(report.at("changed_files").empty());
      CHECK(report.at("summary").at("rewrite") == 0);
    }
  }
  for (const auto& [raw, spelling] : std::map<std::string, std::string>{
         {"MaxBytes{::mmltk::frameworks::reflection::kMaximumNameBytes}", "MMLTK_MAX_NAME_BYTES"},
         {"MaxBytes{::mmltk::frameworks::reflection::kMaximumPathBytes}", "MMLTK_MAX_PATH_BYTES"},
         {"Minimum{42U}", "MMLTK_MINIMUM_VALUE(42U)"},
       }) {
    const auto source = "[[= ::mmltk::frameworks::reflection::" + raw + "]] int value;\n";
    const auto shortened = spelling + " int value;\n";
    const auto formatted = formatDeclarationSource(sourcePath(), source);
    CHECK(text(formatted.at("output")).ends_with(shortened));
    const auto name = spelling.substr(0, spelling.find('('));
    const auto conflict = "#undef " + name + "\n";
    CHECK(conflictingMacros(ANNOTATION_HEADER, "#define " + name + " other\n").empty());
    manualAnnotation(sourcePath(), conflict + source, "conflicting");
    manualAnnotation(sourcePath(), conflict + shortened, "conflicting");
  }
}

void unconditional_includes() {
  const std::string source =
      "#pragma once\r\n#if ENABLE\r\n" + fieldInclude +
      "\r\n#endif\r\n[[= ::mmltk::frameworks::reflection::MaxBytes{8}]] std::string value;\r\n";
  const auto result = formatDeclarationSource(sourcePath(), source);
  CHECK(
      text(result.at("output")).starts_with("#pragma once\r\n" + fieldInclude + "\r\n#if ENABLE"));
  CHECK(formatDeclarationSource(sourcePath(), text(result.at("output"))).at("changed") == false);
  for (const std::string suffix :
       {".cppm", ".CPPM", ".ixx", ".IxX", ".ccm", ".CXXM", ".c++M", ".mpp"}) {
    for (const auto* ending : {"", ".in", ".In"}) {
      const auto path = "src/fixture" + suffix + ending;
      manualAnnotation(path, source, "module");
      manualAnnotation(path, "MMLTK_MAX_BYTES(8) std::string value;\nMMLTK_INTENT void Stop();\n",
                       "module");
    }
  }
}

void formatted(const std::string& source, const std::string& expected) {
  const auto result = formatDeclarationSource(sourcePath(), source);
  CHECK(result.at("candidates") == classifyDeclarations(sourcePath(), source).candidates);
  CHECK(result.at("output") == expected);
  CHECK(formatDeclarationSource(sourcePath(), expected).at("edits").empty());
}

void source_boundaries() {
  const std::string raw = "[[= ::mmltk::frameworks::reflection::MaxBytes{8}]] std::string value;\n";
  const std::string shortened = "MMLTK_MAX_BYTES(8) std::string value;\n";
  const std::string method = "MMLTK_INTENT void Stop();\n";
  const auto field = fieldInclude + "\n";
  const auto boundary = boundaryInclude + "\n";
  const auto surface = surfaceInclude + "\n";
  const std::string frozen = "src/backend/models/rfdetr/training/detail/training_identity_v1.h";
  manualAnnotation(frozen, raw, "frozen");
  manualAnnotation(frozen, shortened, "frozen");
  for (const std::string prefix : {
         "module;\n#include <vector>\n",
         "module mmltk.fixture;\n",
         "export /* owner */ module fixture:types;\n",
         "module fixture:detail;\n",
         "module :private;\n",
         "#include <vector>\nexport module fixture;\n",
         "module \\\nfixture;\n",
         "module\\\r\n fixture;\r\n",
         "mod\\\nule;\n",
         "export mo\\\r\ndule fixture:part;\r\n",
         "ex\\\nport m\\\no\\\r\ndule \\\r\nfixture;\r\n",
       }) {
    manualAnnotation("src/fixture.cpp", prefix + raw, "module");
    manualAnnotation("src/fixture.cc", prefix + method, "module");
  }
  const std::string banner = "// module; 😀\n/* export module example; */\n";
  const std::string ordinary =
      "#define EXAMPLE export module fixture;\nconst char* label = R\"(module fragment;)\";\nint "
      "module;\n";
  formatted(banner + ordinary + raw, banner + field + ordinary + shortened);
  const std::string split =
      "#define EXAMPLE mo\\\ndule fixture;\nconst auto label = R\"(mod\\\nule;)\";\nmodule\\\nName "
      "item;\n";
  formatted(split + raw, field + split + shortened);
  const std::string lead = banner + "#pragma once /* keep */\n";
  const std::string nested = "namespace detail {\n" + field + boundary + "}\n";
  formatted(lead + nested + raw + method, lead + boundary + field + nested + shortened + method);
  formatted(lead + "/* existing\n header */ #include <vector>\n" + raw,
            lead + field + "/* existing\n header */ #include <vector>\n" + shortened);
  formatted(lead + raw + field + shortened, lead + field + shortened + field + shortened);
  formatted(method + boundary, boundary + method + boundary);
  formatted(surface + raw + method, boundary + surface + shortened + method);
  formatted("int earlier;\n" + field + raw, "int earlier;\n" + field + shortened);
  formatted("namespace owner {\n" + surface + raw + "}\n",
            field + "namespace owner {\n" + surface + shortened + "}\n");
  const auto uncertain = "namespace nested {\n#if GLOBAL\n}\n#endif\n" + field +
                         "#if GLOBAL\nnamespace nested {\n#endif\n}\n";
  formatted(lead + uncertain + raw, lead + field + uncertain + shortened);
  formatted(lead + uncertain + shortened, lead + field + uncertain + shortened);
  const std::string balanced =
      "#if FIRST\nnamespace a {}\n#elifdef SECOND\nnamespace b {\n#if INNER\nstruct C "
      "{};\n#endif\n}\n#else\nint n;\n#endif\n";
  formatted(balanced + field + raw, balanced + field + shortened);
}

void spliced_comments() {
  const std::string comment =
      "// 😀 \\\r\n#undef MMLTK_INTENT \\\n[[= ::mmltk::frameworks::reflection::MaxBytes{8}]] "
      "\\\r\n"
      "MMLTK_MAX_NAME_BYTES \\\nmodule; \\\r\n" +
      boundaryInclude + "\r\n";
  const std::string method = "MMLTK_INTENT void Stop();\r\n";
  const auto source = comment + method;
  const auto tokens = tokenizeCpp(source, true);
  CHECK(tokens.front().kind == "comment");
  CHECK(tokens.front().text == comment.substr(0, comment.size() - 1));
  CHECK(tokenizeCpp(source).front().offset == SourceCoordinates(comment).units.size());
  CHECK(conflictingMacros(sourcePath(), source).empty());
  const auto result = formatDeclarationSource(sourcePath(), source);
  CHECK(result.at("output") == comment + boundaryInclude + "\r\n" + method);
  CHECK(result.at("candidates") == classifyDeclarations(sourcePath(), source).candidates);
  CHECK(result.at("candidates").front().at("start_offset") ==
        SourceCoordinates(comment).units.size());
  CHECK(result.at("candidates").front().at("start") == 7);
  CHECK(formatDeclarationSource(sourcePath(), text(result.at("output"))).at("edits").empty());
  const auto rust =
      mmltk::tools::cpd::sourceComments("fixture.rs", "// example\\\nlet value = 1;\n");
  CHECK(rust.size() == 1);
  CHECK(rust.front().text == "// example\\");
}

void declaration_categories() {
  const auto result = classifyDeclarations(
      sourcePath(), fixture("canonical") +
                        "\n[[nodiscard]] __device__ __forceinline__ float convert(int n) { return "
                        "static_cast<float>(n); }\n" +
                        "template<class T> void declared(T value);\nauto x = option<Root, "
                        "member_path<&Root::inner, &Inner::value>>(name, help);\n");
  std::set<std::string> categories;
  CHECK(result.dependsOnMacroConflicts);
  for (const auto& item : result.candidates) {
    for (const auto& category : item.at("categories"))
      categories.insert(text(category));
  }
  for (const std::string kind :
       {"reflection_annotation", "typed_limit", "adjacent_annotation_composition",
        "registration_macro", "defaulted_equality", "optional_declaration",
        "collection_declaration", "attribute_qualifier", "cast", "nested_descriptor",
        "template_declaration"}) {
    require(categories.contains(kind), kind);
  }
}

void tokenizer_ranges() {
  const std::string source = "R\"x([[= fake{}]] /* literal */)x\" /* comment */ [[= actual{}]]";
  const auto tokens = tokenizeCpp(source, true);
  for (const auto& token : tokens)
    CHECK(source.substr(token.offset, token.end - token.offset) == token.text);
  CHECK(std::count_if(tokens.begin(), tokens.end(),
                      [](const auto& token) { return token.kind == "literal"; }) == 1);
  CHECK(std::count_if(tokens.begin(), tokens.end(),
                      [](const auto& token) { return token.kind == "comment"; }) == 1);
}

void raw_cpd_evidence() {
  const std::string source =
      "// CLEANUP-IGNORE: still raw\n[[= p::MaxBytes{8}]] std::string a;\n[[= p::MaxBytes{8}]] "
      "std::string b;\n";
  const auto parsed = parseCpdXml(
      "<pmd-cpd><duplication lines=\"1\" tokens=\"12\"><file line=\"2\" endline=\"2\" column=\"1\" "
      "endcolumn=\"20\" path=\"src/fixture.h\"/><file line=\"3\" endline=\"3\" column=\"1\" "
      "endcolumn=\"20\" "
      "path=\"src/fixture.h\"/></duplication></pmd-cpd>");
  const auto selection = parseArgs({"--raw-cpd", "--min-tokens", "12"});
  const auto report =
      rawCpdReport(selection.at("profile"), {{"scannedFiles", Json::array({sourcePath()})}},
                   {{"duplications", parsed}, {"status", 0}, {"stderr", ""}},
                   [&](const std::string&) { return source; });
  CHECK(report.at("raw_matches").size() == 1);
  CHECK(report.at("raw_matches").at(0).at("occurrences").size() == 2);
  CHECK(report.at("raw_matches").at(0).at("occurrences").at(0).at("text") ==
        source.substr(source.find('\n') + 1, 19));
  CHECK(report.at("detector").at("inline_suppressions") == false);
  CHECK(report.at("detector").at("sequence_skipping") == false);
  CHECK(std::all_of(report.at("classified_context").begin(), report.at("classified_context").end(),
                    [](const auto& item) { return item.at("disposition") != "rewrite"; }));
  const auto options = detectorArguments(selection.at("profile")).at("cpd");
  for (const std::string_view flag : {"--ignore-identifiers", "--ignore-literal-sequences",
                                      "--skip-sequences", "--ignore-literals"})
    CHECK(!includes(options, flag));
  const auto skip = std::find(options.begin(), options.end(), Json("--skip-blocks-pattern"));
  CHECK(skip != options.end() && std::next(skip) != options.end());
  CHECK(*std::next(skip) == "");
  CHECK(CLEANUP_PROFILES.at("cpp").at("cpd").at("minTokens") == 39);
  throws(
      [&] {
        rawCpdReport(selection.at("profile"), {{"scannedFiles", Json::array({sourcePath()})}},
                     {{"duplications", parsed}, {"status", 5}, {"stderr", "cannot lex file"}});
      },
      "status 5", ErrorMatch::substring);
}

void raw_ordering() {
  const std::string source = "one(\"😀\");\r\ntwo();";
  const std::string peer = "src/other.h";
  const auto selection = parseArgs({"--raw-cpd"});
  const auto occurrence = [](int start) {
    return Json{{"path", (REPO_ROOT / sourcePath()).string()}, {"start", start}, {"end", start}};
  };
  const Json other{{"path", (REPO_ROOT / peer).string()}, {"start", 1}, {"end", 1}};
  const auto matches = Json::array({
    {{"tokenCount", 12},
     {"lineCount", 1},
     {"occurrences", Json::array({occurrence(2), occurrence(1)})}},
    {{"tokenCount", 13},
     {"lineCount", 1},
     {"occurrences", Json::array({other, occurrence(1), occurrence(2)})}},
  });
  const auto report = [&](const Json& duplications) {
    return rawCpdReport(
        selection.at("profile"), {{"scannedFiles", Json::array({sourcePath(), peer})}},
        {{"duplications", duplications}, {"status", 0}, {"stderr", ""}},
        [&](const std::string& path) { return path == peer ? "three();" : source; });
  };
  auto reversed = matches;
  std::reverse(reversed.begin(), reversed.end());
  for (auto& match : reversed)
    std::reverse(match.at("occurrences").begin(), match.at("occurrences").end());
  const auto raw = report(matches);
  CHECK(raw == report(reversed));
  const auto& ordered = raw.at("raw_matches");
  CHECK(ordered.size() == 2);
  const auto& same = ordered.at(0).at("occurrences");
  CHECK(same.size() == 2);
  CHECK(same.at(0).at("text") == "one(\"😀\");\r\n");
  CHECK(same.at(0).at("start_offset") == 0);
  CHECK(same.at(0).at("end_offset") == 12);
  CHECK(same.at(1).at("text") == "two();");
  CHECK(same.at(1).at("start_offset") == 12);
  CHECK(same.at(1).at("end_offset") == 18);
  const auto& cross = ordered.at(1).at("occurrences");
  CHECK(cross.size() == 3);
  CHECK(cross.at(0) == same.at(0));
  CHECK(cross.at(1) == same.at(1));
  CHECK(cross.at(2).at("path") == peer);
  CHECK(cross.at(2).at("text") == "three();");
  auto invalid = matches;
  invalid.at(0).at("occurrences").at(0)["column"] = 99;
  invalid.at(0).at("occurrences").at(1)["endColumn"] = 7;
  throws([&] { report(invalid); }, "invalid source span: " + sourcePath() + ":1:1-1:7",
         ErrorMatch::substring);
}

void multiline_evidence() {
  const std::string source = "// 😀\r\n [[= x{\r\n  4}]]\r\nafter";
  const SourceCoordinates coordinates(source);
  const auto result = sourceOccurrence(sourcePath(), coordinates,
                                       {{"start", 2}, {"end", 3}, {"column", 2}, {"endColumn", 7}});
  CHECK(result.at("text") == "[[= x{\r\n  4}]]");
  CHECK(result.at("start_offset") == 8);
  CHECK(result.at("end_offset") == 22);
  CHECK(sourceOccurrence(sourcePath(), coordinates, {{"start", 4}, {"end", 4}}).at("text") ==
        "after");
  const auto classification = classifyDeclarations(sourcePath(), source);
  CHECK(classification.candidates.front().at("text") == result.at("text"));
  CHECK(classification.candidates.front().at("start_offset") == result.at("start_offset"));
  CHECK(classification.candidates.front().at("end_offset") == result.at("end_offset"));
}

void formatter_inventory() {
  const auto files = buildInventory(CLEANUP_PROFILES.at("cpp"),
                                    {{"tracked", Json::array({"src/a.h", "third_party/vendor.h"})},
                                     {"untracked", Json::array({"src/b.cpp"})},
                                     {"deleted", Json::array()}},
                                    [](const std::string&) { return true; });
  CHECK(files.at("scannedFiles") == Json::array({"src/a.h", "src/b.cpp"}));
  const auto inventory = files.at("scannedFiles").get<std::vector<std::string>>();
  std::map<std::string, std::string> sources;
  for (const auto& path : inventory)
    sources.emplace(path, "");
  throws(
      [&] {
        declarationFormatReport(inventory, sources, {{"files", Json::array({"../outside.h"})}});
      },
      "inventory", ErrorMatch::substring);
  const auto options =
      parseFormatArgs({"preview", "--file", "src/a.h", "--report", "cleanup/preview.json"});
  CHECK(options.at("mode") == "preview");
  CHECK(options.at("files") == Json::array({"src/a.h"}));
  for (const auto& args : std::vector<std::vector<std::string>>{
         {}, {"invalid"}, {"fix", "--file"}, {"check", "--report", "a", "--report", "b"}}) {
    throws([&] { parseFormatArgs(args); });
  }
}

void deterministic_reports() {
  const auto canonical = fixture("canonical");
  const std::vector<std::string> inventory{sourcePath()};
  const std::map<std::string, std::string> sources{{sourcePath(), canonical}};
  const auto report = declarationFormatReport(inventory, sources);
  CHECK(report == declarationFormatReport(inventory, sources));
  CHECK(report.at("changed_files") == Json::array({sourcePath()}));
  CHECK(report.at("files").at(0).at("before") == canonical);
  const std::map<std::string, std::string> fixedSources{
    {sourcePath(), text(report.at("files").at(0).at("after"))}};
  CHECK(declarationFormatReport(inventory, fixedSources).at("changed_files") == Json::array());
}

void real_training_declarations() {
  const std::string path = "src/backend/models/rfdetr/contract/training_metrics.h";
  const auto source = mmltk::tools::read_text(REPO_ROOT / path);
  const auto classification = classifyDeclarations(path, source);
  CHECK(classification.dependsOnMacroConflicts);
  const auto& candidates = classification.candidates;
  const Json expected{
    {"TrainingSourceCatalog", {{"available", "MaxItems"}}},
    {"TrainingSources",
     {{"observations", "MaxItems"}, {"failures", "MaxItems"}, {"distributions", "MaxItems"}}},
    {"TrainingRun",
     {{"run_id", "MaxBytes"},
      {"attempt_id", "MaxBytes"},
      {"checkpoint_attempt_id", "MaxBytes"},
      {"source_checkpoint_attempt_id", "MaxBytes"},
      {"original_weights", "MaxBytes"},
      {"original_class_descriptor", "MaxBytes"}}},
  };
  for (const auto& ownerItem : expected.items()) {
    const auto& owner = ownerItem.key();
    for (const auto& memberItem : ownerItem.value().items()) {
      const auto& member = memberItem.key();
      auto matches = Json::array();
      for (const auto& candidate : candidates) {
        if (candidate.at("context").at("owner") == owner &&
            candidate.at("context").at("member") == member &&
            candidate.value("policy", Json()) == memberItem.value())
          matches.push_back(candidate);
      }
      require(matches.size() == 1, owner + "." + member);
      CHECK(includes(matches.at(0).at("categories"), "typed_limit"));
      CHECK(text(matches.at(0).at("text")).starts_with("MMLTK_"));
    }
  }
  CHECK(std::any_of(candidates.begin(), candidates.end(), [](const auto& candidate) {
    return candidate.at("context").at("owner") == "TrainingSources" &&
           contains(text(candidate.at("text")), "kMaximumTrainingModels + 1U");
  }));
  CHECK(formatDeclarationSource(path, source).at("changed") == false);
}

void ctad_bounds() {
  const std::string source =
      "[[= ::mmltk::frameworks::reflection::Minimum{std::uint64_t{1U}}]] std::uint64_t identity = "
      "0;\n";
  const auto result = formatDeclarationSource(sourcePath(), source);
  CHECK(contains(text(result.at("output")),
                 "MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t identity = 0;"));
  CHECK(formatDeclarationSource(sourcePath(), text(result.at("output"))).at("changed") == false);
}

void continued_preprocessing() {
  const std::string source =
      "/* lead */ #define EXAMPLE \\\n [[= ::mmltk::frameworks::reflection::MaxBytes{8}]]\n"
      "/* multi\n line */ #if ENABLE\n[[= ::mmltk::frameworks::reflection::MaxBytes{8}]] "
      "std::string value;\n#endif\n";
  CHECK(formatDeclarationSource(sourcePath(), source).at("output") == source);
  const std::string conditional =
      "# /* legal */ i\\\r\nf ENABLE\r\n"
      "[[= ::mmltk::controller::contracts::reflection::direct::IntentEndpoint{}]] void Stop();\r\n"
      "MMLTK_INTERACTION() void Input();\r\n"
      "# /* legal */ en\\\r\ndif\r\n";
  manualAnnotation(sourcePath(), conditional, "conditional");
  const std::string pragma = "# /* lead */ pr\\\r\nagma /* policy */ once /* keep\r\n this */\r\n";
  const std::string method = "MMLTK_INTENT void Start();\r\n";
  const auto safe = formatDeclarationSource(sourcePath(), pragma + conditional + method);
  CHECK(safe.at("output") == pragma + boundaryInclude + "\r\n" + conditional + method);
  CHECK(formatDeclarationSource(sourcePath(), text(safe.at("output"))).at("edits").empty());
  const auto direct =
      "# /* legal */ incl\\\r\nude /* owner */ \"controller/contracts/application_boundary.h\" /* "
      "keep */\r\n" +
      method;
  CHECK(formatDeclarationSource(sourcePath(), direct).at("output") == direct);
  const std::string adjacent = "[[= ::mmltk::frameworks::reflection::MinBytes{1}]] ";
  const std::string endpoint =
      "[[= ::mmltk::controller::contracts::reflection::direct::IntentEndpoint{}]] void Start();\n";
  const auto owner = boundaryInclude + "\n";
  for (const std::string value :
       {"\n#if LARGE\n64\n#else\n8\n#endif\n", "\n#define LIMIT 8\nLIMIT\n"}) {
    for (const auto& annotation : {"[[= ::mmltk::frameworks::reflection::MaxBytes{" + value + "}]]",
                                   "MMLTK_MAX_BYTES(" + value + ")"}) {
      const auto declaration = annotation + " std::string value;\n";
      manualAnnotation(sourcePath(), declaration, "preprocessing");
      const auto candidate = classifyDeclarations(sourcePath(), declaration).candidates.front();
      CHECK(candidate.at("text") == annotation);
      CHECK(candidate.at("disposition") == "manual");
      formatted(adjacent + declaration + endpoint,
                owner + adjacent + declaration + "MMLTK_INTENT void Start();\n");
    }
  }
}

void shortened_dependency() {
  const std::string source = "#pragma once\nMMLTK_MAX_BYTES(4) std::string value;\n";
  const auto result = formatDeclarationSource(sourcePath(), source);
  CHECK(result.at("edits").size() == 1);
  CHECK(contains(text(result.at("output")), fieldInclude));
  CHECK(text(result.at("output")).ends_with("MMLTK_MAX_BYTES(4) std::string value;\n"));
  CHECK(formatDeclarationSource(sourcePath(), text(result.at("output"))).at("changed") == false);
}

void conditional_aliases() {
  const std::string declaration = "[[= policy::MaxBytes{8}]] std::string value;\n";
  for (const std::string prefix :
       {"#define ALIAS namespace policy = mmltk::frameworks::reflection;\n",
        "#if ENABLE\nnamespace policy = mmltk::frameworks::reflection;\n#endif\n"}) {
    CHECK(formatDeclarationSource(sourcePath(), prefix + declaration).at("changed") == false);
  }
}

constexpr mmltk::tools::testing::Case cases[]{
  {"declaration formatter uses the registered authoring surface without adding a narrow include",
   registered_surface},
  {"declaration formatter preserves defaults, comments, literals and preprocessing", preservation},
  {"declaration formatting is idempotent and keeps declaration identity visible", idempotence},
  {"uncertain declarations stay byte-identical with concrete manual reasons",
   uncertain_declarations},
  {"namespace lookup requires a visible global alias with absolute spelling and no competing type",
   namespace_lookup},
  {"relative policies and aliases remain manual under namespace or inherited shadowing",
   relative_policies},
  {"named bounds retain relative lookup while only proven global bounds use a shorthand",
   named_bounds},
  {"macro definitions and undefinitions block automatic rewrites across inventory",
   macro_conflicts},
  {"controller tags preserve event ownership, qualifiers, void methods and literal interaction "
   "policies",
   controller_declarations},
  {"only complete ordered unit float triples collapse without changing attached policies",
   unit_triples},
  {"controller and unit macro conflicts respect each individual owning header",
   controller_conflicts},
  {"direct annotation includes are unconditional and preserve CRLF", unconditional_includes},
  {"annotation placement respects module declarations, namespaces and the first use of each "
   "dependency",
   source_boundaries},
  {"spliced C++ comments retain physical coordinates and hide directives and annotations",
   spliced_comments},
  {"declaration categories do not depend on namespace depth", declaration_categories},
  {"shared tokenizer retains literal and comment source ranges without interpreting their contents",
   tokenizer_ranges},
  {"raw short CPD uses existing XML parser and retains exact evidence separately from context",
   raw_cpd_evidence},
  {"raw evidence ordering is deterministic without inventing or coalescing matches", raw_ordering},
  {"multiline source evidence uses exclusive CPD end columns and exact offsets",
   multiline_evidence},
  {"formatter inventory reuses CPD exclusions and never accepts paths outside it",
   formatter_inventory},
  {"formatter reports deterministic original edits in both repeated previews",
   deterministic_reports},
  {"real training declarations retain shared policy structure and every distinct member",
   real_training_declarations},
  {"CTAD bounds preserve their original construction and deduced policy type", ctad_bounds},
  {"preprocessing after comments and in continued definitions stays byte-identical",
   continued_preprocessing},
  {"already shortened authoring acquires its direct dependency exactly once", shortened_dependency},
  {"preprocessed or conditional aliases never authorize an outside rewrite", conditional_aliases},
};
}  // namespace formatter_test

export int mmltk_tool_format_declarations_test(int argc, char** argv) {
  return mmltk::tools::testing::run_cases(formatter_test::cases, argc, argv);
}
