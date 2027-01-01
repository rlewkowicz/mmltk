#pragma once
#include <array>
#include <optional>
#include <span>
#include <string_view>
#include "backend/data/loading/data_loading_options.h"
#include "controller/shell/application_shell.h"
#include "entrypoints/source_transfer_options.h"
#include "frameworks/reflection/cli_declarations.h"
#include "frameworks/reflection/reflected_descriptors.h"
#include "frameworks/reflection/reflected_field_policy.h"

/// Configure and run the native host for the browser workspace.
namespace mmltk::entrypoints::desktop {
/// Use the shell's presentation settings directly as the command-line destination.
using BrowserPresentationConfig =
    mmltk::controller::shell::ApplicationShellConfig::PresentationConfig;

/// Execution settings parsed before the shell takes ownership of presentation and source loading.
struct BrowserRuntimeConfig final {
  /// GPU and locality selection forwarded to the application shell.
  BrowserPresentationConfig presentation{};
  /// Optional transfer policy for compiled inputs. Absence leaves selection to the application.
  std::optional<mmltk::backend::data::SourceTransfer> source_transfer{};
};
MMLTK_REFLECT_FIELDS(BrowserRuntimeConfig)
/// Bind reflected execution flags to the nested presentation settings.
using BrowserPresentation = mmltk::frameworks::reflection::CliScope<BrowserRuntimeConfig>::within<
    &BrowserRuntimeConfig::presentation>;
/// Options accepted by the native desktop host after process-wide flags have been removed.
inline constexpr std::array kBrowserExecutionOptions{
  MMLTK_CLI_NAMED(BrowserPresentation, cuda_device_index, "--device-id",
                  "CUDA-visible visual device", "Execution", "--gpu"),
  MMLTK_CLI_OPTION(BrowserPresentation, numa_node,
                   "GPU-local NUMA node (-1 selects automatic locality)", "Execution"),
  source_transfer_option<BrowserRuntimeConfig>()};

/// Parse the execution request or throw when an argument cannot be bound to a supported option.
[[nodiscard]] inline BrowserRuntimeConfig parse_browser_runtime_options(
    std::span<const std::string_view> arguments) {
  return mmltk::frameworks::reflection::parse_or_throw(arguments, kBrowserExecutionOptions).request;
}
}  // namespace mmltk::entrypoints::desktop
