#pragma once
#include "common/types/container_utils.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include "backend/data/compiler/compile_output_options.h"
#include "common/system/dma_storage.h"
#include "frameworks/reflection/cli_declarations.h"

namespace mmltk::entrypoints::cli {

/// Append common storage options to a command whose request embeds a compile layout.
template <class Request, std::size_t N>
consteval auto with_compile_layout(
    const std::array<frameworks::reflection::OptionDescriptor<Request>, N>& command) {
  /// Resolve shard settings against the request's nested layout.
  using Layout =
      typename frameworks::reflection::CliScope<Request>::template within<&Request::layout>;
  constexpr std::array storage{
    MMLTK_CLI_OPTION(Layout, format, "Compiled format (Legacy12 or Tensor13)", "Storage"),
    MMLTK_CLI_OPTION(Layout, backend, "Tensor storage (File or explicitly admitted RawRegion)",
                     "Storage"),
    MMLTK_CLI_OPTION(Layout, shards,
                     "Physical shards across all logical splits (defaults to the local file "
                     "profile when destinations are omitted)",
                     "Storage"),
    MMLTK_CLI_NAMED(Layout, destinations, "--shard-destination",
                    "Repeat once per independent tensor volume", "Storage"),
    MMLTK_CLI_OPTION(Layout, byte_budget, "Maximum complete tensor object in bytes", "Storage")};
  return common::join_arrays(command, storage);
}

/// Combine the shared resize and storage controls with the compiler's command-specific options.
template <class Request, std::size_t N>
consteval auto compile_options(
    const std::array<frameworks::reflection::OptionDescriptor<Request>, N>& command) {
  /// Bind resize controls directly to the outer compile request.
  using Compile = frameworks::reflection::CliScope<Request>;
  return with_compile_layout(std::apply(
      [](const auto&... options) {
        return std::array{
          MMLTK_CLI_OPTION(Compile, resize_method,
                           "RGB resampling: Native, TorchBilinear or TorchBilinearAntialias",
                           "Dataset"),
          MMLTK_CLI_OPTION(Compile, resize_mode, "Image geometry: Stretch or Letterbox", "Dataset"),
          MMLTK_CLI_OPTION(Compile, perceptual_downscale, "Perceptual shrinking", "Dataset"),
          options...};
      },
      command));
}

/// Parse compile or migration arguments and preserve explicit option presence. File-backed
/// Tensor13 defaults to the projected volume count when neither shards nor destinations are given.
/// Width alone requests a square image.
/// @returns The adjusted request and its original presence flags.
template <const auto& Options>
[[nodiscard]] auto parse_compile_layout(std::span<const std::string_view> arguments) {
  /// Use the same argument parser that supplies explicit member presence.
  namespace reflection = frameworks::reflection;
  /// Select storage defaults using the compiler's format and backend types.
  namespace data = backend::data;
  auto parsed = reflection::parse_or_throw(arguments, Options);
  /// Root type for testing whether nested storage or optional image dimensions were supplied.
  using Request = decltype(parsed.request);
  auto& layout = parsed.request.layout;
  if (layout.format == data::CompileFormat::Tensor13 &&
      layout.backend == data::CompileBackend::File && layout.destinations.empty() &&
      !parsed.template supplied<
          Options,
          reflection::member_path<&Request::layout, &data::CompileOutputOptions::shards>>())
    layout.shards =
        static_cast<std::uint32_t>(common::system::projected_dma_storage().volumes.size());
  if constexpr (requires {
                  &Request::target_width;
                  &Request::target_height;
                }) {
    if (parsed.template supplied<Options, &Request::target_width>() &&
        !parsed.template supplied<Options, &Request::target_height>())
      parsed.request.target_height = parsed.request.target_width;
  }
  return parsed;
}
}  // namespace mmltk::entrypoints::cli
