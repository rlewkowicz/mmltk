#pragma once
#include <meta>
#include <string>
#include <string_view>
#include "backend/data/loading/data_loading_options.h"
#include "frameworks/reflection/reflected_descriptors.h"
#include "frameworks/reflection/reflection_metadata.h"

/// Translate process arguments into application requests for the supported executables.
namespace mmltk::entrypoints {
/// Append the reflected source transfer choices to a command-specific help label at compile time.
[[nodiscard]] consteval std::string_view source_transfer_help(std::string_view description) {
  std::string help(description);
  std::string_view separator = " (";
  for (const auto entry : frameworks::reflection::enum_entries<backend::data::SourceTransfer>()) {
    help += separator;
    help += entry.name;
    separator = ", ";
  }
  help += ')';
  return std::define_static_string(help);
}

/// Bind the transfer option and its shorthand flag to the selected request member.
template <class Request, auto Access = &Request::source_transfer>
[[nodiscard]] consteval auto source_transfer_option() {
  /// Use the loader's own transfer values for both explicit and shorthand arguments.
  using backend::data::SourceTransfer;
  return frameworks::reflection::option_with_flag_alias<Request, Access, SourceTransfer::GdrCopy,
                                                        SourceTransfer::H2d>(
      "--source-transfer", source_transfer_help("Compiled inputs"), "Execution", "--gdrcopy");
}
}  // namespace mmltk::entrypoints
