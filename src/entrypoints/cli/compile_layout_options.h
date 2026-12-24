#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/common/system/dma_storage.h"
#include "src/frameworks/reflection/cli_declarations.h"
namespace mmltk::entrypoints::cli {
template <class Request, std::size_t N>
consteval auto with_compile_layout(const std::array<frameworks::reflection::OptionDescriptor<Request>, N>& command) {
 using Layout = typename frameworks::reflection::CliScope<Request>::template within<&Request::layout>;
 constexpr std::array storage{
  MMLTK_CLI_OPTION(Layout, format, "Compiled format (Legacy12 or Tensor13)", "Storage"), MMLTK_CLI_OPTION(Layout, backend, "Tensor storage (File or explicitly admitted RawRegion)", "Storage"),
  MMLTK_CLI_OPTION(Layout, shards, "Physical shards across all logical splits (defaults to the local file profile when destinations are omitted)", "Storage"),
  MMLTK_CLI_NAMED(Layout, destinations, "--shard-destination", "Repeat once per independent tensor volume", "Storage"),
  MMLTK_CLI_OPTION(Layout, byte_budget, "Maximum complete tensor object in bytes", "Storage")
 };
 std::array<frameworks::reflection::OptionDescriptor<Request>, N + storage.size()> result{};
 std::ranges::copy(command, result.begin());
 std::ranges::copy(storage, result.begin() + N);
 return result;
}
template <class Request, const auto& Options>
[[nodiscard]] frameworks::reflection::ParsedCommand<Request> parse_compile_layout(std::span<const std::string_view> arguments) {
 namespace reflection = frameworks::reflection;
 namespace data = backend::data;
 auto parsed = reflection::parse<Request>(arguments, Options);
 if (!parsed) throw parsed.error();
 constexpr auto count = reflection::unique_descriptor_index(Options, reflection::accessor_member_identity<Request, reflection::member_path<&Request::layout, &data::CompileOutputOptions::shards>>());
 auto& layout = parsed->request.layout;
 if (layout.format == data::CompileFormat::Tensor13 && layout.backend == data::CompileBackend::File && layout.destinations.empty() && !parsed->presence.test(count))
  layout.shards = static_cast<std::uint32_t>(common::system::projected_dma_storage().volumes.size());
 return std::move(*parsed);
}
}  // namespace mmltk::entrypoints::cli
