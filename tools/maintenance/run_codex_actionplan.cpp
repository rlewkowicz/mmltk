module;
// Native counterpart of run_codex_actionplan.sh. Requires cpp_support.hpp and
// the existing third_party/json/include headers; invokes only the Codex CLI.
#include <cerrno>
/// Launch repeated repository planning sessions and stream completed agent messages.
export module mmltk.tools.run_codex_actionplan;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.cpp_text;

namespace {
/// Use shared subprocess handling and error reporting for session execution.
namespace support = mmltk::tools;
/// Decode structured session records before selecting visible messages.
using support::json;
// This is literal program data, never an instruction to source-processing tools.
/// Supply the fixed repository maintenance request to each planning session.
constexpr std::string_view prompt =
    R"PROMPT(If the current actionplan.md is not complete, exit. If the current actionplan.md is complete, create a new one. We need to focus on folder organization. We have ./inlcude which has some includes, but then src has scattered includes as well. The cmake files are massive and monolithic. The application systems must keep ordinary domain classes and infrastructure boundaries modular instead of accumulating capabilities in one folder. Broadly, the number one goal is compilation time, and parallelism of compilation. The secondary goal is code organization and structure. src/rfdetr for example has cuda functionality and drawing that could be used for other non existent models. We don't want a spaghetti mess of code reaching across the code base. Broadly where can we have better interface demarcation, better organization, better modularity. Where are there sprawling duplicated classes, functions, templates across the code base that could be consolidated into into central frameworks to reduce boiler plate for future model modules. Where can we make model layers agnostic and reusable? ../ultralytics has examples of folder organization for multiple models and layers. It's python, but it can be used for organizational reference. ../obs-studio is a world class, compiled language implementation same with ../godot, and ../krita. With strong modularity and organization. Use these references and try to come up with features and phases that could benefit this repository. If you created a new actionplan.md, execute it. If the code base is well organized, free of massive "god files" (some might be ok), exit.)PROMPT";

/// Buffer incomplete event records while filtering a session’s output.
class AgentMessages {
public:
  /// Process arbitrary chunks with LF, CRLF or bare carriage-return separators.
  void append(std::string_view chunk) {
    // Retain only the current record. CRLF and bare CR are accepted just
    // like readline, including when the separator spans stream chunks.
    for (const char byte : chunk) {
      if (byte == '\n' && after_cr_) {
        after_cr_ = false;
        continue;
      }
      after_cr_ = byte == '\r';
      if (byte == '\n' || byte == '\r') {
        render();
        pending_.clear();
      } else {
        pending_ += byte;
      }
    }
  }

  /// Flush a final event even when the stream lacks a newline.
  void finish() {
    if (!pending_.empty())
      render();
    pending_.clear();
  }

private:
  /// Print completed agent text and ignore unrelated or malformed events.
  void render() const {
    const auto event = json::parse(pending_, nullptr, false);
    if (!event.is_object())
      return;
    const auto type = event.find("type");
    if (type == event.end() || *type != "item.completed")
      return;
    const auto item = event.find("item");
    if (item == event.end() || !item->is_object())
      return;
    const auto item_type = item->find("type");
    if (item_type == item->end() || *item_type != "agent_message")
      return;
    const auto text = item->find("text");
    std::cout << (text == item->end() ? "undefined" : mmltk::tools::js_string(*text)) << '\n';
    std::cout.flush();
    if (!std::cout)
      throw support::ToolError("cannot write agent message to stdout");
  }

  /// Own only the bytes of the unfinished event.
  std::string pending_;
  /// Remember a carriage return across adjacent chunks to suppress a second separator.
  bool after_cr_ = false;
};

/// Accept a signed run count and treat an empty argument as zero.
long long run_count(const char* argument) {
  const std::string text = support::trim(argument);
  if (text.empty())
    return 0;
  char* end = nullptr;
  errno = 0;
  const long long count = std::strtoll(text.c_str(), &end, 0);
  if (errno == ERANGE || end == text.c_str() || *end != '\0')
    throw support::ToolError("run count must be a signed integer");
  return count;
}
}  // namespace

/// Run the requested sessions from the checkout and report their outcome.
export int mmltk_tool_run_codex_actionplan(int argc, char** argv) {
  return mmltk::tools::tool_exit(
      [&]() -> int {
        const long long runs = run_count(argc > 1 ? argv[1] : "");
        const auto root = support::repository_root(argv[0], __FILE__);
        const std::vector<std::string> command{"codex",
                                               "--sandbox",
                                               "danger-full-access",
                                               "--ask-for-approval",
                                               "never",
                                               "exec",
                                               "--json",
                                               "--color",
                                               "never",
                                               "--skip-git-repo-check",
                                               "--cd",
                                               root.string(),
                                               std::string(prompt)};
        for (long long completed = 0; completed < runs; ++completed) {
          const long long current = completed + 1;
          std::cerr << "codex actionplan run " << current << '/' << runs << '\n';
          AgentMessages messages;
          support::RunOptions options;
          options.merge_stderr = true;
          options.stdout_sink = [&](std::string_view chunk) {
            messages.append(chunk);
          };
          const auto result = support::run(command, options);
          messages.finish();
          if (result.exit_code != 0) {
            std::cerr << "codex actionplan run " << current << '/' << runs << " failed (exit "
                      << result.exit_code << ")\n";
            return result.exit_code;
          }
          std::cerr << "codex actionplan run " << current << " of " << runs << " done\n";
        }
        return 0;
      },
      "run_codex_actionplan");
}
