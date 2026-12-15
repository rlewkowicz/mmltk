module;
#include <cerrno>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
export module mmltk.tools.prepare_dma_dataset;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.cpp_linux;

export namespace mmltk::tools::dma {
std::string shard_destination(const fs::path& path) {
 if (path.empty() || path!=fs::canonical(path) || path==path.root_path()) throw ToolError("tensor destination is missing or aliased");
 struct stat status{};
 if (::lstat(path.c_str(),&status)) throw std::system_error(errno,std::generic_category(),"inspect tensor destination");
 if (path.parent_path()=="/dev" && std::regex_match(path.filename().string(),std::regex("mmltk-nvme-[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}")) &&
     S_ISCHR(status.st_mode) && status.st_uid==::getuid() && !::access(path.c_str(),R_OK|W_OK))
  return path.string();
 if (!S_ISDIR(status.st_mode) || path=="/dev" || path.string().starts_with("/dev/") || ::access(path.c_str(),R_OK|W_OK|X_OK))
  throw ToolError("expected a writable tensor directory or enrolled partition endpoint");
 return "/host"+path.string();
}
using Arguments=std::vector<std::string>;
bool compiler_role(const Arguments& passthrough) {
  std::size_t position=0;
  const auto command=[&]() -> std::string_view {
   while (position<passthrough.size()) {
    const std::string_view argument=passthrough[position++];
    const auto equal=argument.find('=');
    const auto name=argument.substr(0,equal);
    if (name!="--log-file" && name!="--log-dir" && name!="--log-level") return argument;
    if (equal==std::string_view::npos && position<passthrough.size()) ++position;
   }
   return {};
  };
  const auto root=command();
  return (root=="compile" || root=="migrate" || (root=="rfdetr" && command()=="compile"));
}
bool project_destination(const Arguments& input,std::size_t& index,const fs::path& host_workdir,bool compilation_container,Arguments& raw_endpoints,Arguments& rewritten) {
  const auto shard=[&](std::string value) {
   if (!compilation_container || value.empty()) throw ToolError("shard destinations require a compilation command and a path");
   if (value.starts_with("/host/")) value.erase(0,5);
   const auto destination=shard_destination(fs::path(host_workdir)/value);
   if (destination.starts_with("/dev/") && std::ranges::find(raw_endpoints,destination)==raw_endpoints.end()) raw_endpoints.push_back(destination);
   return destination;
  };
 const auto& arg=input[index];
 if (arg=="--shard-destination") {
  if (++index==input.size()) throw ToolError("missing shard destination");
  rewritten.push_back(arg);
  rewritten.push_back(shard(input[index]));
 } else if (arg.starts_with("--shard-destination=")) {
  rewritten.push_back("--shard-destination="+shard(arg.substr(arg.find('=')+1)));
 } else return false;
 return true;
}
json dataset_profile(const fs::path& repo) {
 const auto profile=read_json(repo/"platform/gpu-dma/storage-layout.json");
 json results=json::array();
 std::set<dev_t> volumes;
 for (const auto& drive:profile.at("devices")) {
  const fs::path directory=drive.at("compile_directory").get<std::string>();
  const auto target=shard_destination(directory);
  FileDescriptor file(::open(directory.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW));
  struct { unsigned char size,bytes[16]; } uuid{};
  struct stat identity{};
  struct statvfs usage{};
  if (file.get()<0 || ::fstat(file.get(),&identity) || ::fstatvfs(file.get(),&usage) ||
      ::ioctl(file.get(),_IOR(0x15,0,decltype(uuid)),&uuid) || uuid.size!=16 || !volumes.insert(identity.st_dev).second)
   throw ToolError("missing or duplicate tensor volume "+directory.string());
  std::string observed;
  for (unsigned i=0;i<16;++i) {
   if (i==4 || i==6 || i==8 || i==10) observed+='-';
   observed+=std::format("{:02x}",uuid.bytes[i]);
  }
  if (observed!=drive.at("filesystem_uuid")) throw ToolError("incorrect tensor filesystem at "+directory.string());
  results.push_back({{"directory",target},{"uuid",observed},{"available",usage.f_frsize*usage.f_bavail}});
 }
 return results;
}
json optional_profile(const fs::path& repo) {
 try { return dataset_profile(repo); }
 catch (const std::exception&) { return json::array(); }
}
}  // namespace mmltk::tools::dma

export int mmltk_tool_prepare_dma_dataset(int argc,char** argv) {
 using namespace mmltk::tools;
 try {
  if (argc!=2) throw ToolError("expected checkout",2);
  std::cout<<dma::dataset_profile(argv[1]).dump()<<'\n';
  return 0;
 } catch (const std::exception& error) {
  std::cerr<<"tensor storage inspection failed: "<<error.what()<<'\n';
  return 1;
 }
}
