#include "dma_setup.h"
#include <array>
#include <cerrno>
#include <cstddef>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <system_error>
#include <unistd.h>
#include "common/io/scoped_fd.h"

namespace mmltk::common::system {
nlohmann::json transact_dma_setup(const DmaSetupExchange& request) {
  /// Represent the request identity, helper acknowledgments and optional capture evidence as JSON
  /// packets.
  using nlohmann::json;
  const auto action = request.action;
  const auto name = frameworks::reflection::enum_name(action);
  const bool application = !request.session.empty();
  const bool readonly =
      action == DmaAction::check || action == DmaAction::status || action == DmaAction::preflight;
  if (name.empty() || action == DmaAction::build || action == DmaAction::enroll ||
      (action == DmaAction::capture && (!application || !request.capture)) ||
      (action == DmaAction::qualify && !request.fixture) ||
      (application && action != DmaAction::check && action != DmaAction::install &&
       action != DmaAction::verify && action != DmaAction::restore && action != DmaAction::capture))
    throw std::invalid_argument("invalid DMA setup action");
  const auto scalar = [](const char* path) {
    std::ifstream input(path);
    std::string value;
    if (!(input >> value))
      throw std::runtime_error(std::string("GPU DMA identity unavailable at ") + path);
    return value;
  };
  const auto nonce = scalar("/proc/sys/kernel/random/uuid");
  const auto boot = scalar("/proc/sys/kernel/random/boot_id");
  const auto enrolled =
      scalar(application ? "/host/var/lib/mmltk-dma/enrolled" : "/var/lib/mmltk-dma/enrolled");
  if (enrolled.size() != 64 || (!request.package.empty() && enrolled != request.package))
    throw std::runtime_error("GPU DMA enrollment changed");
  json identity{{"v", 2},
                {"action", name},
                {"nonce", nonce},
                {"package", enrolled},
                {"boot", boot},
                {"session", request.session},
                {"selection", request.selection}};
  std::string physical;
  if (action == DmaAction::capture) {
    physical = request.capture();
    if (physical.empty() || physical.size() > 16384)
      throw std::runtime_error("invalid capture evidence");
    identity["route"] = json::parse(physical).at("identity").at("route");
  }
  const auto packet = identity.dump();
  if (packet.size() > 512)
    throw std::runtime_error("GPU DMA setup request exceeds protocol limit");
  io::ScopedFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  const int channel = fd.get();
  if (channel < 0)
    throw std::system_error(errno, std::generic_category(), "GPU DMA helper socket");
  std::stop_callback cancel(request.stop, [channel] { ::shutdown(channel, SHUT_RDWR); });
  const timeval limit{600, 0};
  sockaddr_un address{.sun_family = AF_UNIX, .sun_path = {}};
  const auto* path = application ? "/host/run/mmltk-dma-helper.sock" : "/run/mmltk-dma-helper.sock";
  std::char_traits<char>::copy(address.sun_path, path, std::char_traits<char>::length(path) + 1);
  if (::setsockopt(channel, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) ||
      ::setsockopt(channel, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) ||
      ::connect(channel, reinterpret_cast<const sockaddr*>(&address), sizeof(address)))
    throw std::system_error(errno, std::generic_category(), "connect GPU DMA helper");
  ucred peer{};
  socklen_t length = sizeof(peer);
  if (::getsockopt(channel, SOL_SOCKET, SO_PEERCRED, &peer, &length) || length != sizeof(peer) ||
      peer.uid != 0)
    throw std::runtime_error("unauthenticated GPU DMA helper");
  const auto send = [&](const std::string& bytes) {
    if (request.stop.stop_requested() || ::send(channel, bytes.data(), bytes.size(),
                                                MSG_NOSIGNAL) != static_cast<ssize_t>(bytes.size()))
      throw std::runtime_error("DMA setup lost acknowledgment");
  };
  const auto receive = [&] {
    std::array<char, 16384> bytes{};
    const auto count = ::recv(channel, bytes.data(), bytes.size(), MSG_TRUNC);
    if (count <= 0 || static_cast<std::size_t>(count) > bytes.size())
      throw std::runtime_error("GPU DMA helper lost or oversized reply");
    auto reply = json::parse(bytes.data(), bytes.data() + count);
    for (const auto& [key, value] : identity.items())
      if (reply.at(key) != value)
        throw std::runtime_error("GPU DMA helper reply does not match this request");
    if (!reply.at("ok").get<bool>()) {
      const auto error = reply.at("error").get<std::string>();
      if (reply.value("denied", false))
        throw DmaSetupDenied(error);
      throw std::runtime_error("GPU DMA setup refused: " + error);
    }
    return reply;
  };
  send(packet);
  auto reply = receive();
  if (readonly) {
    if (!reply.at("result").is_object())
      throw std::runtime_error("missing setup inspection");
    return reply;
  }
  if (!reply.at("authorized").get<bool>())
    throw std::runtime_error("missing DMA authorization");
  if (request.authorized)
    request.authorized();
  send(packet);
  try {
    if (action == DmaAction::capture) {
      if (request.capture() != physical)
        throw std::runtime_error("capture changed during authorization");
      send(physical);
    } else if (action == DmaAction::qualify) {
      if (!receive().at("running").get<bool>())
        throw std::runtime_error("fixture not authorized");
      const int status = request.fixture();
      auto outcome = identity;
      outcome["outcome"] = status == 0 ? "passed" : (status == 124 ? "timeout" : "failed");
      send(outcome.dump());
    }
    reply = receive();
    if (!reply.at("result").is_object())
      throw std::runtime_error("missing DMA result");
    if (action == DmaAction::capture &&
        (reply.at("result").at("evidence") != json::parse(physical) ||
         request.capture() != physical))
      throw std::runtime_error("capture evidence changed");
    send(packet);
    if (!receive().at("complete").get<bool>())
      throw std::runtime_error("unconfirmed DMA completion");
    if (action == DmaAction::capture) {
      if (request.capture() != physical)
        throw std::runtime_error("capture changed before final confirmation");
      send(packet);
      // Wait for the helper to finish removing the pending marker. EOF
      // alone proves nothing. Settings checks the exact trusted receipt.
      char unexpected{};
      ssize_t count;
      do {
        count = ::recv(channel, &unexpected, 1, MSG_TRUNC);
      } while (count < 0 && errno == EINTR);
      if (count != 0 || request.stop.stop_requested())
        throw std::runtime_error("capture confirmation interrupted");
    }
    return reply;
  } catch (const std::exception& error) {
    throw DmaSetupUncertain(std::string("Check durable state before retry. ") + error.what());
  }
}
}  // namespace mmltk::common::system
