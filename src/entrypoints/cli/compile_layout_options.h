#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/frameworks/reflection/cli_declarations.h"
namespace mmltk::entrypoints::cli {
template <class Request, std::size_t N>
consteval auto with_compile_layout(const std::array<frameworks::reflection::OptionDescriptor<Request>, N>& command) {
 using Layout = typename frameworks::reflection::CliScope<Request>::template within<&Request::layout>;
 constexpr std::array storage{
  MMLTK_CLI_OPTION(Layout, format, "Compiled format (Legacy12 or Tensor13)", "Storage"), MMLTK_CLI_OPTION(Layout, backend, "Tensor storage (File or explicitly admitted RawRegion)", "Storage"),
  MMLTK_CLI_OPTION(Layout, shards, "Physical shard count across all logical splits", "Storage"),
  MMLTK_CLI_NAMED(Layout, destinations, "--shard-destination", "Repeat once per independent tensor volume", "Storage"),
  MMLTK_CLI_OPTION(Layout, byte_budget, "Maximum complete tensor object in bytes", "Storage")
 };
 std::array<frameworks::reflection::OptionDescriptor<Request>, N + storage.size()> result{};
 std::ranges::copy(command, result.begin());
 std::ranges::copy(storage, result.begin() + N);
 return result;
}
}  // namespace mmltk::entrypoints::cli
