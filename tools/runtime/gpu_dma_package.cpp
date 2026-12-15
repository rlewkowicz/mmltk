module;
#include <nlohmann/json.hpp>
#include <cerrno>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
export module mmltk.tools.gpu_dma_package;
import std;
import mmltk.tools.cpp_digest;
import mmltk.tools.cpp_support;

export namespace mmltk::tools::dma {
enum class Action { status, preflight, build, enroll, check, install, verify, trial, restore, qualify };
Action parse(std::string_view name) {
 template for (constexpr auto entry : std::define_static_array(std::meta::enumerators_of(^^Action))) {
  if (name == std::meta::identifier_of(entry)) return [:entry:];
 }
 throw ToolError("unknown --gpu-dma operation", 2);
}
json sources(const fs::path& root) {
 const auto lock = read_json(root / "platform/gpu-dma/sources.lock.json");
 if (lock.at("schema") != 2) throw ToolError("unsupported DMA package source format");
 FileHasher hash;
 for (const auto& [name, digest] : lock.at("input_sha256").items())
  if (hash(root / name) != digest) throw ToolError("GPU DMA source digest mismatch: " + name);
 return lock;
}
json candidate(const fs::path& root, bool preflight) {
 const auto lock = sources(root);
 json result{{"qualified", false}, {"raw_admitted", false}, {"prerequisites", json::array()}, {"enrolled", false}};
 if (preflight) {
  FileHasher hash;
  for (const auto& [name, digest] : lock.at("prerequisites").items()) {
   if (!fs::is_regular_file(name) || hash(name) != digest) throw ToolError("missing or different GPU DMA prerequisite: " + name);
   result["prerequisites"].push_back(name);
  }
 }
 const auto current = root / "build/gpu-dma/current";
 if (fs::is_regular_file(current)) {
  const auto directory = trim(read_text(current));
  if (!std::regex_match(directory, std::regex("[0-9a-f]{64}"))) throw ToolError("invalid GPU DMA package directory");
  const auto path = current.parent_path() / directory / "manifest.json";
  const auto record = read_json(path);
  FileHasher hash;
  for (const auto& [name, expected] : record.at("sources").items()) {
   if (name == "development" || name == "builder") continue;
   const fs::path relative(name);
   if (relative.is_absolute() || std::find(relative.begin(), relative.end(), fs::path("..")) != relative.end() ||
       hash(root / "platform/gpu-dma" / relative) != expected) throw ToolError("stale GPU DMA package source: " + name);
  }
  std::istringstream inventory(read_text(root / "platform/gpu-dma/package-files.txt"));
  std::size_t count = 2;
  for (std::string file; std::getline(inventory, file); ++count)
   if (!record.at("sources").contains(file)) throw ToolError("missing DMA source " + file);
  if (count != record.at("sources").size() || !record.at("sources").contains("builder") || !record.at("sources").contains("development"))
   throw ToolError("incomplete DMA source inventory");
  const auto& nccl=record.at("nccl");
  if (nccl.at("patch")!=lock.at("input_sha256").at("platform/gpu-dma/patches/nccl-distributed.patch") ||
      nccl.at("sources")!=lock.at("distributed_sha256") || nccl.at("sha256")==nccl.at("donor").at("sha256") ||
      nccl!=read_json(path.parent_path()/"development.json").at("nccl")) throw ToolError("stale distributed NCCL selection");
  result["nccl"]=nccl;
  result["manifest_sha256"] = hash(path);
 }
 return result;
}
json request(Action action, const fs::path& root, std::function<int()> fixture = {}) {
 const auto base = fs::path("/var/lib/mmltk-dma");
 const auto metadata = base / "enrolled";
 const bool bootstrap = action == Action::preflight || action == Action::status;
 if (!fs::exists(metadata)) {
  if (bootstrap) return candidate(root, action == Action::preflight);
  throw ToolError("GPU DMA package is not enrolled");
 }
 if (action == Action::build || (action == Action::qualify && !fixture) || action == Action::enroll) throw ToolError("not a setup action");
 const auto enrolled = trim(read_text(metadata));
 if (action != Action::restore && action != Action::status) {
  const auto current = candidate(root, action == Action::preflight);
  if (!current.contains("manifest_sha256") || current.at("manifest_sha256") != enrolled) throw ToolError("built and enrolled GPU DMA packages differ");
 }
 std::string name;
 template for (constexpr auto entry : std::define_static_array(std::meta::enumerators_of(^^Action))) {
  if (action == [:entry:]) name = std::meta::identifier_of(entry);
 }
 const auto nonce = trim(read_text("/proc/sys/kernel/random/uuid"));
 const auto boot = trim(read_text("/proc/sys/kernel/random/boot_id"));
 const auto packet = json{{"v", 1}, {"action", name}, {"nonce", nonce}, {"package", enrolled}, {"boot", boot}}.dump();
 const int channel = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
 if (channel < 0) throw std::system_error(errno, std::generic_category(), "GPU DMA helper socket");
 const auto close = [](const int* fd) noexcept { ::close(*fd); };
 const std::unique_ptr<const int, decltype(close)> guard(&channel, close);
 const timeval limit{600, 0};
 sockaddr_un address{.sun_family = AF_UNIX, .sun_path = "/run/mmltk-dma-helper.sock"};
 if (::setsockopt(channel, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) || ::setsockopt(channel, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) ||
     ::connect(channel, reinterpret_cast<const sockaddr*>(&address), sizeof(address)))
  throw std::system_error(errno, std::generic_category(), "connect GPU DMA helper");
 ucred peer{};
 socklen_t length = sizeof(peer);
 if (::getsockopt(channel, SOL_SOCKET, SO_PEERCRED, &peer, &length) || length != sizeof(peer) || peer.uid != 0)
  throw ToolError("unauthenticated GPU DMA helper");
 if (::send(channel, packet.data(), packet.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(packet.size()))
  throw std::system_error(errno, std::generic_category(), "GPU DMA helper request");
 std::array<char, 16384> bytes{};
 auto receive = [&]() {
 const auto count = ::recv(channel, bytes.data(), bytes.size(), MSG_TRUNC);
 if (count <= 0 || static_cast<std::size_t>(count) > bytes.size()) throw ToolError("GPU DMA helper lost or oversized reply, setup result uncertain");
 auto reply = json::parse(bytes.data(), bytes.data() + count);
 if (!reply.at("ok").get<bool>()) throw ToolError("GPU DMA setup refused: " + reply.at("error").get<std::string>());
 if (reply.at("boot") != boot || reply.at("package") != enrolled || reply.at("nonce") != nonce || reply.at("action") != name)
  throw ToolError("GPU DMA helper reply does not match this request");
 return reply;
 };
 auto send = [&](const std::string& bytes_to_send) {
  if (::send(channel, bytes_to_send.data(), bytes_to_send.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(bytes_to_send.size()))
   throw ToolError("DMA setup lost acknowledgment");
 };
 auto reply = receive();
 if (action == Action::check || bootstrap) return reply;
 if (!reply.at("authorized").get<bool>()) throw ToolError("missing DMA authorization");
 send(packet);
 if (action == Action::qualify) {
  if (!receive().at("running").get<bool>()) throw ToolError("fixture not authorized");
  const int status = fixture();
  auto outcome = json::parse(packet);
  outcome["outcome"] = status == 0 ? "passed" : (status == 124 ? "timeout" : "failed");
  send(outcome.dump());
 }
 reply = receive();
 if (!reply.contains("result")) throw ToolError("missing DMA result");
 send(packet);
 if (!receive().at("complete").get<bool>()) throw ToolError("unconfirmed DMA completion");
 return reply;
}
}  // namespace mmltk::tools::dma
