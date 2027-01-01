export module mmltk.tools.tests.cpp_test_support;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.tool_command;
export {
  namespace mmltk::tools::testing {
  struct Case {
    std::string_view name;
    void (*run)();
  };

  template <class Cases>
  int list_cases(const Cases& cases) {
    for (const auto& test : cases)
      std::cout << test.name << '\n';
    return 0;
  }
  enum class EmptySelection {
    Diagnose,
    ReportZero,
    Silent
  };
  enum class CaseOutput {
    Summary,
    Pass,
    LogQuery
  };

  template <CaseOutput output = CaseOutput::Summary, class Cases, class Select>
  int run_selected_cases(const Cases& cases, Select select, EmptySelection empty) {
    constexpr bool query = output == CaseOutput::LogQuery;
    std::size_t selected = 0, failed = 0;
    for (const auto& test : cases) {
      if (!select(test))
        continue;
      ++selected;
      const auto fail = [&](const char* message) {
        ++failed;
        std::cerr << (query ? "[ FAILED ] " : "FAIL ") << test.name << ": " << message << '\n';
      };
      try {
        test.run();
        if constexpr (output != CaseOutput::Summary)
          std::cout << (query ? "[ OK ] " : "PASS ") << test.name << '\n';
      } catch (const std::exception& error) {
        fail(error.what());
      } catch (...) {
        if constexpr (query)
          fail("unknown exception");
        else
          throw;
      }
    }
    if (!selected) {
      if (empty == EmptySelection::ReportZero) {
        std::cout << "0 cases selected\n";
        return 0;
      }
      if (empty == EmptySelection::Diagnose)
        std::cerr << (query ? "No matching log-query cases\n" : "No matching tool cases\n");
      return 2;
    }
    if constexpr (query)
      std::cout << selected << " cases, " << failed << " failures\n";
    else
      std::cout << selected - failed << '/' << selected << " cases passed\n";
    return failed == 0 ? 0 : 1;
  }

  int run_cases(std::span<const Case> cases, int argc, char** argv) {
    const bool pattern = argc == 3 && std::string_view(argv[1]) == "--test-name-pattern";
    if (argc > 2 && !pattern)
      throw std::runtime_error("expected a case filter or --test-name-pattern PATTERN");
    const std::string_view filter = pattern ? argv[2] : argc > 1 ? argv[1] : "";
    const auto expression = pattern ? std::optional<std::regex>(std::string(filter)) : std::nullopt;
    const bool list = filter == "--list-tests";
    if (list)
      return list_cases(cases);
    const auto select = [&](const Case& test) {
      const auto name = test.name;
      return expression ? std::regex_search(name.begin(), name.end(), *expression)
                        : name.find(filter) != std::string_view::npos;
    };
    return run_selected_cases(cases, select,
                              pattern ? EmptySelection::ReportZero : EmptySelection::Diagnose);
  }

  // Fixtures for programs that accept only an executable path (PMD/Duplo) keep
  // their logical argv[0] while entering the selected native suite in a child.
  void write_fixture_program(const fs::path& path, command::Command selected) {
    write_text(path, "#!/bin/sh\nexec " +
                         command::shell_invocation(selected, {}, path.filename().string()) +
                         " \"$@\"\n");
    fs::permissions(path, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                              fs::perms::others_read | fs::perms::others_exec);
  }

  template <class Error = std::runtime_error>
  void require(bool condition, std::string_view expression,
               std::source_location location = std::source_location::current()) {
    if (!condition)
      throw Error("line " + std::to_string(location.line()) + ": " + std::string(expression));
  }
  enum class ErrorMatch {
    regex,
    substring
  };

  bool matches_error(std::string_view message, std::string_view pattern, ErrorMatch mode) {
    if (pattern.empty())
      return true;
    if (mode == ErrorMatch::substring)
      return message.contains(pattern);
    return std::regex_search(message.begin(), message.end(), std::regex(std::string(pattern)));
  }

  template <class Expected = std::exception, class Failure = std::runtime_error, class Operation>
  void throws(Operation&& operation, std::string_view pattern = {},
              ErrorMatch mode = ErrorMatch::regex,
              std::source_location location = std::source_location::current()) {
    try {
      operation();
    } catch (const Expected& error) {
      if (!matches_error(error.what(), pattern, mode))
        require<Failure>(false,
                         "unexpected error: " + std::string(error.what()) +
                             ", expected: " + std::string(pattern),
                         location);
      return;
    }
    require<Failure>(false,
                     pattern.empty() ? "expected an exception"
                                     : "expected an exception: " + std::string(pattern),
                     location);
  }

  json operator""_fixture(const char* source, std::size_t length) {
    return json::parse(std::string_view(source, length));
  }

  std::vector<std::string> detector_paths(const std::vector<std::string>& args) {
    const auto option = std::find(args.begin(), args.end(), "--file-list");
    if (option == args.end() || std::next(option) == args.end())
      throw std::runtime_error("missing file list");
    std::ifstream list(*std::next(option));
    if (!list)
      throw std::runtime_error("cannot read detector file list");
    std::vector<std::string> result;
    std::string path;
    while (std::getline(list, path))
      if (!path.empty())
        result.push_back(path);
    return result;
  }
  }  // namespace mmltk::tools::testing
}
