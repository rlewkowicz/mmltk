#pragma once
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>

namespace mmltk::common::io {
/// Identify the failed I/O stage so callers can supply operation-specific diagnostics.
enum class JsonWriteStage : std::uint8_t {
  /// The append destination or temporary output could not be opened.
  kOpen = 0,
  /// The encoded length was unrepresentable or writing or closing the stream failed.
  kFlush = 1,
  /// The temporary file could not replace its destination.
  kRename = 2,
};
/// Append a compact JSON value and newline. Return the failed I/O stage or no value after a
/// successful close. The caller supplies the error policy.
[[nodiscard]] std::optional<JsonWriteStage> append_json_line(const std::filesystem::path& path,
                                                             const nlohmann::json& payload);
/// Write pre-encoded bytes and a newline to the fixed .tmp sibling, then rename it over the
/// destination. Callers must serialize writes to the same path. Pre-encode before entering an
/// allocation-free publication step.
[[nodiscard]] std::optional<JsonWriteStage> write_json_text_file_atomic(
    const std::filesystem::path& path, std::string_view encoded);
/// Serialize with two-space indentation by default. Callers must serialize access to the shared
/// .tmp sibling. Encoding can throw and I/O errors return the failed stage.
[[nodiscard]] std::optional<JsonWriteStage> write_json_file_atomic(
    const std::filesystem::path& path, const nlohmann::json& payload, int indent = 2);
/// Return a static lowercase diagnostic label or unknown for an unrecognized stage.
[[nodiscard]] const char* to_string(JsonWriteStage stage) noexcept;
/// Throw a runtime error with stage, operation and path only when a failure was reported.
void throw_on_json_write_failure(std::optional<JsonWriteStage> failure,
                                 const std::filesystem::path& path, std::string_view operation);
}  // namespace mmltk::common::io
