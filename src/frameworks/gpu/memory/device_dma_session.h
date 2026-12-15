#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::frameworks::gpu {
class DeviceDmaPool;
class DeviceDmaChild final {
public:
 DeviceDmaChild() noexcept;
 DeviceDmaChild(const DeviceDmaChild&) = delete;
 DeviceDmaChild& operator=(const DeviceDmaChild&) = delete;
 DeviceDmaChild(DeviceDmaChild&&) noexcept;
 DeviceDmaChild& operator=(DeviceDmaChild&&) noexcept;
 ~DeviceDmaChild();
 [[nodiscard]] int descriptor() const noexcept;
 void Attach(int pid);
private:
 friend class DeviceDmaSession;
 struct State;
 std::unique_ptr<State> state_;
};

// Immutable membership. A nested launcher forwards the same allocation and
// shared range control. No process-local pointers cross the exec boundary.
class DeviceDmaSession final {
public:
 explicit DeviceDmaSession(std::string_view inherited = {});
 // One process lifetime for standalone users. An exec borrower installs
 // its invitation before any workflow can ask for a device.
 [[nodiscard]] static DeviceDmaSession& Application(std::string_view inherited = {});
 ~DeviceDmaSession() noexcept;
 DeviceDmaSession(const DeviceDmaSession&) = delete;
 DeviceDmaSession& operator=(const DeviceDmaSession&) = delete;
 [[nodiscard]] std::vector<DmaCapability> devices() const;
 [[nodiscard]] DeviceDmaPool* Find(int device) const noexcept;
 [[nodiscard]] DeviceDmaChild PrepareChild(std::vector<std::string>& argv) const;
 static constexpr std::string_view kInheritance = "--dma-parent=";
private:
 common::io::ScopedFd parent_;
 std::uint64_t incarnation_{};
 std::vector<DmaCapability> facts_;
 std::vector<std::shared_ptr<DeviceDmaPool>> pools_;
 std::jthread watch_parent_;
};
}  // namespace mmltk::frameworks::gpu
