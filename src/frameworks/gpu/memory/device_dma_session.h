#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <stop_token>
#include <vector>
#include "common/io/scoped_fd.h"
#include "dma_capability.h"

namespace mmltk::frameworks::gpu {
class DeviceDmaPool;

/// Reports whether the borrower relinquished mappings and where the retirement protocol failed.
struct DeviceDmaRetirement final {
  /// Confirms verified settlement of the exchange, also true for an empty child.
  bool released{};
  // Static operation label. The shared status belongs to a pool and can
  // originate in any process using it.
  /// Static label of the first failed protocol operation.
  std::string_view failed_operation{};
  /// System error from control transport, zero when no such error was captured.
  int error_number{};
  /// Device status observed through pool control shared across processes.
  std::uint32_t shared_error{};
  /// Formats operation and available error codes or returns empty after successful release.
  [[nodiscard]] std::string DescribeFailure() const;
};

/// Owns supervision of one launched borrower and its offered DMA resources.
class DeviceDmaChild final {
public:
  /// Creates an unattached child without descriptors or supervision.
  DeviceDmaChild() noexcept;
  /// Prevents duplicate supervision of a child exchange.
  DeviceDmaChild(const DeviceDmaChild&) = delete;
  /// Disallows copying control sockets and borrower retirement ownership.
  DeviceDmaChild& operator=(const DeviceDmaChild&) = delete;
  /// Transfers the supervised exchange without restarting its thread.
  DeviceDmaChild(DeviceDmaChild&&) noexcept;
  /// Retires existing supervision state before accepting another exchange.
  DeviceDmaChild& operator=(DeviceDmaChild&&) noexcept;
  /// Joins active supervision before releasing the offered pool references.
  ~DeviceDmaChild();
  /// Borrows the child endpoint before attachment, returning negative one when absent.
  [[nodiscard]] int descriptor() const noexcept;
  /// Borrows the failure event descriptor or returns negative one for an empty child.
  [[nodiscard]] int failure_fd() const noexcept;
  /// Starts authenticated supervision for a positive launched PID and closes the local child
  /// endpoint.
  void Attach(int pid);
  /// Latches cooperative cancellation while leaving live grants valid until borrower retirement.
  void RequestStop() noexcept;
  /// After reaping the child, joins supervision and returns the physical settlement outcome.
  [[nodiscard]] DeviceDmaRetirement Retired() noexcept;

private:
  friend class DeviceDmaSession;
  struct State;
  /// Owns the stable exchange state referenced by the supervision thread.
  std::unique_ptr<State> state_;
};

// Immutable membership. A nested launcher forwards the same allocation and
// shared range control. No process-local pointers cross the exec boundary.
/// Maintains a fixed process set of source pools and forwards the same backing to nested workers.
class DeviceDmaSession final {
public:
  /// Discovers local pools or imports a validated parent invitation and starts monitoring its
  /// channel.
  explicit DeviceDmaSession(std::string_view inherited = {});
  /// Returns the process-wide session and accepts inheritance only on its first use.
  [[nodiscard]] static DeviceDmaSession& Application(std::string_view inherited = {});
  /// Shuts down monitoring and retires the process's pool references.
  ~DeviceDmaSession() noexcept;
  /// Ends monitoring and relinquishes pools after consumers exit, acknowledging only proven
  /// borrower settlement.
  void Shutdown() noexcept;
  /// Keeps one process owner for each invitation and pool set.
  DeviceDmaSession(const DeviceDmaSession&) = delete;
  /// Disallows replacement of live session membership through copying.
  DeviceDmaSession& operator=(const DeviceDmaSession&) = delete;

  /// Reports whether a parent control channel is currently installed.
  [[nodiscard]] bool borrowed() const noexcept { return parent_.get() >= 0; }

  /// Returns device capability snapshots refreshed from active pools.
  [[nodiscard]] std::vector<DmaCapability> devices() const;
  /// Borrows the pool for an ordinal or returns null if the device was not admitted.
  [[nodiscard]] DeviceDmaPool* Find(int device) const noexcept;
  /// Inserts a child invitation into nonempty arguments and retains rechecked pools and optional
  /// channels.
  [[nodiscard]] DeviceDmaChild PrepareChild(std::vector<std::string>& argv,
                                            common::io::ScopedFd adjacent = {},
                                            common::io::ScopedFd result = {}) const;
  /// Transfers ownership of the optional adjacent worker channel to the caller.
  [[nodiscard]] common::io::ScopedFd TakeLocalChannel() noexcept;

  /// Borrows the result channel descriptor, negative when none was supplied.
  [[nodiscard]] int result_descriptor() const noexcept { return result_.get(); }

  /// Signals cooperative shutdown requested by the parent.
  [[nodiscard]] std::stop_token parent_stop() const noexcept { return stop_.get_token(); }

  /// Signals loss or corruption of the parent channel and associated pool revocation.
  [[nodiscard]] std::stop_token parent_loss() const noexcept { return lost_.get_token(); }

  /// Command-line prefix introducing an inherited descriptor and invitation identifier.
  static constexpr std::string_view kInheritance = "--dma-parent=";

private:
  /// Control endpoint of the process that supplied these pools.
  common::io::ScopedFd parent_;
  /// Optional local channel available for one ownership transfer.
  common::io::ScopedFd adjacent_;
  /// Retained descriptor for forwarding workflow results to the parent.
  common::io::ScopedFd result_;
  /// Publishes validated stop commands without revoking the session.
  std::stop_source stop_;
  /// Distinguishes parent disappearance from an orderly stop request.
  std::stop_source lost_;
  /// Correlates parent control packets and the borrower's retirement receipts.
  std::uint64_t incarnation_{};
  /// Preserves offer membership after the local channel has been taken.
  bool has_adjacent_{};
  /// Stores discovery and refusal details indexed by local device ordinal.
  std::vector<DmaCapability> facts_;
  /// Owns admitted source pools with the common disk budget owner first.
  std::vector<std::shared_ptr<DeviceDmaPool>> pools_;
  /// Receives parent commands and quarantines aliases on unexpected channel loss.
  std::jthread watch_parent_;
};
}  // namespace mmltk::frameworks::gpu
