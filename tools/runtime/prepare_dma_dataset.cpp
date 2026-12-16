module;
#include <cerrno>
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <unistd.h>
#include "src/common/system/dma_storage.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
export module mmltk.tools.prepare_dma_dataset;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.cpp_linux;
export namespace mmltk::tools::dma {
std::string shard_destination(const fs::path& path) {
 if (path.empty() || path != fs::canonical(path) || path == path.root_path()) throw ToolError("tensor destination is missing or aliased");
 struct stat status{};
 if (::lstat(path.c_str(), &status)) throw std::system_error(errno, std::generic_category(), "inspect tensor destination");
 if (path.parent_path() == "/dev" && std::regex_match(path.filename().string(), std::regex("mmltk-nvme-[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}")) && S_ISCHR(status.st_mode) &&
     status.st_uid == ::getuid() && !::access(path.c_str(), R_OK | W_OK))
  return path.string();
 if (!S_ISDIR(status.st_mode) || path == "/dev" || path.string().starts_with("/dev/") || ::access(path.c_str(), R_OK | W_OK | X_OK))
  throw ToolError("expected a writable tensor directory or enrolled partition endpoint");
 return "/host" + path.string();
}
using Arguments = std::vector<std::string>;
bool compiler_role(const Arguments& passthrough) {
 std::size_t position = 0;
 const auto command = [&]() -> std::string_view {
  while (position < passthrough.size()) {
   const std::string_view argument = passthrough[position++];
   const auto equal = argument.find('=');
   const auto name = argument.substr(0, equal);
   if (name != "--log-file" && name != "--log-dir" && name != "--log-level") return argument;
   if (equal == std::string_view::npos && position < passthrough.size()) ++position;
  }
  return {};
 };
 const auto root = command();
 return (root == "compile" || root == "migrate" || (root == "rfdetr" && command() == "compile"));
}
bool project_destination(const Arguments& input, std::size_t& index, const fs::path& host_workdir, bool compilation_container, Arguments& raw_endpoints, Arguments& rewritten) {
 const auto shard = [&](std::string value) {
  if (!compilation_container || value.empty()) throw ToolError("shard destinations require a compilation command and a path");
  if (value.starts_with("/host/")) value.erase(0, 5);
  const auto destination = shard_destination(fs::path(host_workdir) / value);
  if (destination.starts_with("/dev/") && std::ranges::find(raw_endpoints, destination) == raw_endpoints.end()) raw_endpoints.push_back(destination);
  return destination;
 };
 const auto& arg = input[index];
 if (arg == "--shard-destination") {
  if (++index == input.size()) throw ToolError("missing shard destination");
  rewritten.push_back(arg);
  rewritten.push_back(shard(input[index]));
 } else if (arg.starts_with("--shard-destination=")) {
  rewritten.push_back("--shard-destination=" + shard(arg.substr(arg.find('=') + 1)));
 } else
  return false;
 return true;
}
json volume_row(const common::system::DmaVolume& volume) {
 json row = json::object();
 frameworks::reflection::visit_materialized_members<common::system::DmaVolume>([&]<class Declaration>(const auto& field) { row[std::string(field.member_name)] = volume.*Declaration::pointer; });
 return row;
}
json dataset_profile(const fs::path& repo) {
 json results = json::array();
 for (const auto& volume : common::system::inspect_dma_storage(repo / "platform/gpu-dma/storage-layout.json", false)) results.push_back(volume_row(volume));
 return results;
}
json optional_profile(const fs::path& repo) {
 try {
  return dataset_profile(repo);
 } catch (const std::exception&) { return json::array(); }
}
}  // namespace mmltk::tools::dma
export int mmltk_tool_prepare_dma_dataset(int argc, char** argv) {
 using namespace mmltk::tools;
 try {
  if (argc != 2) throw ToolError("expected checkout", 2);
  std::cout << dma::dataset_profile(argv[1]).dump() << '\n';
  return 0;
 } catch (const std::exception& error) {
  std::cerr << "tensor storage inspection failed: " << error.what() << '\n';
  return 1;
 }
}
