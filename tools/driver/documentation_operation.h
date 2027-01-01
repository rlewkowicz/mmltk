#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <string>
#include <string_view>

namespace mmltk::tools {
/// Place a command description independently of the operation's position in the usage line.
struct DocumentationHelp {
  /// One-based position in the list below the usage line.
  std::size_t row;
  /// One line of help in static storage, without the command name or a trailing newline.
  const char* text;

  /// Copy the description into storage suitable for a reflected annotation.
  consteval DocumentationHelp(std::size_t position, std::string_view description)
      : row(position), text(std::define_static_string(description)) {}
};

/// Exact, case-sensitive arguments admitted after --docs, in usage order.
enum class DocumentationOperation : std::uint8_t {
  /// Use existing symbol records and exclude the result from indexing by search engines.
  preview[[= DocumentationHelp{
    6, "Render guides and available reference records without re-extracting"}]],
  /// Audit sources using the prepared compilation databases.
  inventory[
      [= DocumentationHelp{7, "Audit the production source inventory without a compiler run"}]],
  /// Regenerate the local site even when some declarations lack contracts.
  build[[= DocumentationHelp{8, "Extract all languages, render and index the site"}]],
  /// Compare the last extraction and rendered reference against the expected inventory.
  coverage[[= DocumentationHelp{9, "Report omissions in the last generated reference"}]],
  /// Require the optimized site to pass validation before publication.
  check[
      [= DocumentationHelp{10, "Build and require complete coverage and working internal links"}]],
  /// Expose the existing site on host loopback only, without rebuilding.
  serve[[= DocumentationHelp{11, "Serve the most recent site on http://127.0.0.1:8080/"}]],
  /// Run host preflight, release checks and visual inspection before updating Pages.
  publish[[= DocumentationHelp{12, "Check, publish and pin the Pages submodule from clean main"}]],
  /// Regenerate dependency resolutions for the Rust site renderer.
  lock[[= DocumentationHelp{13, "Refresh the site generator Cargo.lock"}]],
  /// Prepare the compiler image without launching a documentation container.
  compiler[[= DocumentationHelp{1, "Prepare the pinned MrDocs compiler in advance"}]],
  /// Exercise the rendered site and the isolated release fixture.
  inspect[[= DocumentationHelp{4, "Capture and inspect the rendered site on desktop and mobile"}]],
  /// Replace the preview's symbol input with the script and platform extraction.
  scripts[[= DocumentationHelp{
    3, "Preview script and platform reference pages without compiling the application"}]],
  /// Apply Cargo formatting to the renderer crate.
  fmt[[= DocumentationHelp{5, "Format the documentation generator"}]],
  /// Prepare native extraction and configure the build graphs used by the inventory.
  adapter[[= DocumentationHelp{
    2, "Build the GCC extractor and prepare auxiliary compilation databases"}]],
};

/// Publish the argument names and values for exact parsing and command serialization.
MMLTK_REFLECT_ENUM(DocumentationOperation)

/// Complete --docs help in static storage. Require a unique, nonempty row per operation.
inline constexpr std::string_view documentation_help =
    frameworks::reflection::materialize<DocumentationOperation>(
        []<class Operation, class Input>() consteval {
          constexpr auto entries = frameworks::reflection::enum_entries<Operation>();
          std::array<std::string, entries.size()> rows{};
          std::string help = "Usage: ./mmltk --docs ";
          std::size_t index = 0;
          template for (constexpr auto item : Input::enumerators) {
            constexpr auto description =
                frameworks::reflection::reflected_annotation<item, DocumentationHelp>();
            static_assert(description.row > 0 && description.row <= entries.size());
            auto& row = rows[description.row - 1];
            if (!row.empty() || !*description.text)
              throw "duplicate documentation help row or missing description";
            if (index)
              help += '|';
            const auto name = entries[index++].name;
            help += name;
            row = "  ";
            row += name;
            row.append(name.size() < 12 ? 12 - name.size() : 1, ' ');
            row += description.text;
            row += '\n';
          }
          help += '\n';
          for (const auto& row : rows)
            help += row;
          return std::define_static_string(help);
        });
}  // namespace mmltk::tools
