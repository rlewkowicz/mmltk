#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>
#include <utility>
#include "bindings/application_bindings.h"
#include "bindings/workspace_abi_emitter.h"

namespace {
/// Stage one generated output beside its destination so unchanged files retain their timestamps.
class TemporaryOutput final {
public:
  /// Take responsibility for removing the supplied staging name.
  explicit TemporaryOutput(std::filesystem::path path) : path_(std::move(path)) {}

  /// Prevent two owners from retiring the same temporary file.
  TemporaryOutput(const TemporaryOutput&) = delete;
  /// Keep cleanup bound to the originally assigned path.
  TemporaryOutput& operator=(const TemporaryOutput&) = delete;

  /// Attempt to remove unpublished output without propagating filesystem errors.
  ~TemporaryOutput() {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  /// Truncate the staging file, invoke the writer and check the flushed stream. Throw the supplied
  /// diagnostic on open or write failure.
  template <class Emit>
  void Write(const char* open_error, const char* write_error, Emit emit) const {
    std::ofstream output(path_, std::ios::binary | std::ios::trunc);
    if (!output)
      throw std::runtime_error(open_error);
    emit(output);
    output.flush();
    if (!output)
      throw std::runtime_error(write_error);
  }

  /// Leave an identical regular file in place or rename the completed temporary file over it.
  void Publish(const std::filesystem::path& destination) {
    if (std::filesystem::is_regular_file(std::filesystem::symlink_status(destination)) &&
        Matches(destination))
      return;
    std::filesystem::rename(path_, destination);
    path_.clear();
  }

private:
  /// Compare size and full binary contents through EOF. Throw if either input cannot be read
  /// completely.
  [[nodiscard]] bool Matches(const std::filesystem::path& destination) const {
    auto remaining = std::filesystem::file_size(path_);
    if (std::filesystem::file_size(destination) != remaining)
      return false;
    std::ifstream generated(path_, std::ios::binary);
    std::ifstream existing(destination, std::ios::binary);
    if (!generated || !existing)
      throw std::runtime_error("cannot read generated binding output for comparison");
    std::array<char, 64U * 1024U> generated_bytes;
    std::array<char, generated_bytes.size()> existing_bytes;
    while (remaining) {
      const auto count =
          static_cast<std::streamsize>(std::min<std::uintmax_t>(remaining, generated_bytes.size()));
      generated.read(generated_bytes.data(), count);
      existing.read(existing_bytes.data(), count);
      if (generated.bad() || existing.bad() || generated.gcount() != count ||
          existing.gcount() != count)
        throw std::runtime_error("cannot compare complete generated binding output");
      if (!std::equal(generated_bytes.begin(), generated_bytes.begin() + count,
                      existing_bytes.begin()))
        return false;
      remaining -= static_cast<std::uintmax_t>(count);
    }
    const bool generated_end = generated.peek() == std::char_traits<char>::eof();
    const bool existing_end = existing.peek() == std::char_traits<char>::eof();
    if (generated.bad() || existing.bad())
      throw std::runtime_error("cannot finish generated binding output comparison");
    return generated_end && existing_end;
  }

  /// Staging pathname cleared after a successful rename.
  std::filesystem::path path_;
};
}  // namespace

/// Generate application bindings, protocol marker and graphics ABI at the three requested paths.
/// Stage all outputs before publishing and return failure on errors.
int main(const int argument_count, char* const* const arguments) {
  if (argument_count != 4 || std::any_of(arguments + 1, arguments + argument_count,
                                         [](const char* path) { return !path || !*path; }))
    return EXIT_FAILURE;
  try {
    const auto suffix = ".tmp." + std::to_string(::getpid());
    const std::filesystem::path graphics_destination(arguments[3]);
    std::filesystem::create_directories(graphics_destination.parent_path());
    TemporaryOutput graphics_temporary(graphics_destination.string() + suffix);
    const std::filesystem::path destination(arguments[1]);
    const std::filesystem::path protocol_marker_destination(arguments[2]);
    std::filesystem::create_directories(destination.parent_path());
    std::filesystem::create_directories(protocol_marker_destination.parent_path());
    TemporaryOutput temporary(destination.string() + suffix);
    TemporaryOutput protocol_marker_temporary(protocol_marker_destination.string() + suffix);
    std::string marker;
    temporary.Write("cannot open temporary Rust binding output",
                    "cannot write generated Rust bindings", [&](auto& output) {
                      marker = mmltk::controller::browser::emit_application_bindings(output);
                    });
    protocol_marker_temporary.Write("cannot open temporary protocol marker output",
                                    "cannot write generated protocol marker",
                                    [&](auto& output) { output << marker; });
    graphics_temporary.Write(
        "cannot open temporary graphics output", "cannot write generated graphics declarations",
        [](auto& output) {
          mmltk::controller::browser::ApplicationWorkspaceAbiEmitter(output).Emit();
        });
    graphics_temporary.Publish(graphics_destination);
    temporary.Publish(destination);
    protocol_marker_temporary.Publish(protocol_marker_destination);
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "application binding generation failed: %s\n", error.what());
    return EXIT_FAILURE;
  }
}
