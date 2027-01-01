#pragma once
#include "common/io/scoped_fd.h"
#include "controller/subsystems/explore/explore_acceptance_gate.h"
#include "test_support/async/async_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <sys/socket.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <utility>

namespace mmltk::controller::visual_test_support {
using ExploreCommand = ExploreAcceptanceGate::ControlCommand;

class AcceptanceGateFixture final {
public:
  explicit AcceptanceGateFixture(const int transport)
      : AcceptanceGateFixture(OpenSockets(transport)) {}

  [[nodiscard]] ExploreAcceptanceGate& gate() noexcept { return *gate_; }

  [[nodiscard]] std::shared_ptr<ExploreAcceptanceGate> shared_gate() const { return gate_; }

  [[nodiscard]] mmltk::common::io::ScopedFd& commands() noexcept { return commands_; }

  void Send(ExploreCommand command) {
    REQUIRE(::send(commands_.get(), &command, sizeof(command), MSG_NOSIGNAL) == sizeof(command));
  }

  [[nodiscard]] ExploreAcceptanceGate::WaitResult AwaitInitialRelease(std::uint64_t generation) {
    auto initial = mmltk::testsupport::launch_async(
        [this, generation] { return gate_->AwaitInitialRelease(generation); });
    return Await(initial);
  }

  template <class T>
  T Await(std::future<T>& result) {
    const auto status = result.wait_for(std::chrono::seconds{2});
    if (status != std::future_status::ready)
      gate_->Stop();
    REQUIRE(status == std::future_status::ready);
    return result.get();
  }

private:
  using Sockets = std::array<mmltk::common::io::ScopedFd, 2U>;

  [[nodiscard]] static Sockets OpenSockets(const int transport) {
    std::array<int, 2U> sockets{};
    REQUIRE(::socketpair(AF_UNIX, transport | SOCK_CLOEXEC, 0, sockets.data()) == 0);
    return {mmltk::common::io::ScopedFd{sockets[0]}, mmltk::common::io::ScopedFd{sockets[1]}};
  }

  explicit AcceptanceGateFixture(Sockets sockets)
      : commands_(std::move(sockets[0])),
        gate_(std::make_shared<ExploreAcceptanceGate>(sockets[1].release())) {}

  mmltk::common::io::ScopedFd commands_;
  std::shared_ptr<ExploreAcceptanceGate> gate_;
};
}  // namespace mmltk::controller::visual_test_support
