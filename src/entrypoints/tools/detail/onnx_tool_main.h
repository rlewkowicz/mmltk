#pragma once
#include <filesystem>
#include <string_view>

/// Shared process handling for standalone model-file operations.
namespace mmltk::entrypoints::tools {
/// Borrow the command-specific usage and logging labels for a single tool invocation.
struct OnnxToolMainConfig final {
  /// Help text also reported when the number of positional arguments is invalid.
  std::string_view usage;
  /// Application label used when configuring process-wide logging.
  std::string_view application_name;
  /// Log identity shared by the model utility and its fatal error handler.
  std::string_view logger_name;
  /// Prefix distinguishing this tool's terminal failure reports.
  std::string_view error_prefix;
};

/// Synchronous operation receiving the sole model path after argument validation.
using OnnxToolOperation = void (*)(const std::filesystem::path&);
/// Handle help and logging flags, require one model file and translate operation failures into an
/// exit status.
int run_onnx_tool_main(int argc, char** argv, const OnnxToolMainConfig& config,
                       OnnxToolOperation operation);
}  // namespace mmltk::entrypoints::tools
