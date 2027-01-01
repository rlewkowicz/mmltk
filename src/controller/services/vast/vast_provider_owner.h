#pragma once
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "vast_client.h"

namespace mmltk::controller::services {
/// Single injectable interface for provider I/O under caller-supplied cancellation and deadlines.
class VastOperations {
public:
  /// Allow implementations to release transport resources through the interface.
  virtual ~VastOperations() = default;
  /// Search for offers using the supplied GPU families and query constraints.
  [[nodiscard]] virtual std::vector<VastOfferSummary> query(
      const VastQueryConfig&, const std::vector<mmltk::controller::contracts::ProviderGpuFamily>&,
      const VastBridgeInvocation&) const = 0;
  /// Request an allocation with the selected image and borrowed launch options.
  [[nodiscard]] virtual VastCreateInstanceResult create(const VastBridgeConfig&, int,
                                                        std::string_view,
                                                        const VastLaunchTemplateOptions&,
                                                        const VastBridgeInvocation&) const = 0;
  /// Request activation of an existing contract.
  virtual void start(const VastBridgeConfig&, int, const VastBridgeInvocation&) const = 0;
  /// Request suspension of an existing contract.
  virtual void stop(const VastBridgeConfig&, int, const VastBridgeInvocation&) const = 0;
  /// Read current state for the requested instance identifier.
  [[nodiscard]] virtual VastInstanceInfo show(const VastBridgeConfig&, int,
                                              const VastBridgeInvocation&) const = 0;
  /// List allocations visible to the configured account.
  [[nodiscard]] virtual std::vector<VastInstanceInfo> inventory(
      const VastBridgeConfig&, const VastBridgeInvocation&) const = 0;
  /// Read instance output with an optional trailing line count.
  [[nodiscard]] virtual std::string logs(const VastBridgeConfig&, int, std::optional<std::size_t>,
                                         const VastBridgeInvocation&) const = 0;
};

/// Immutable provider configuration and implementation shared by issued handles.
struct VastProviderState final {
  /// Validated bridge launch and account settings.
  VastBridgeConfig config;
  /// Shared I/O implementation retained through all client calls.
  std::shared_ptr<const VastOperations> operations;
};

/// Creates validated immutable provider state shared directly with clients.
class VastProviderOwner final {
public:
  /// Start without a configured provider.
  VastProviderOwner() noexcept = default;
  /// Install production operations only when configuration is present.
  explicit VastProviderOwner(std::optional<VastBridgeConfig> config);
  /// Validate configuration and bind the production bridge.
  explicit VastProviderOwner(VastBridgeConfig config);
  /// Take ownership of an injected transport and reject a missing implementation.
  VastProviderOwner(VastBridgeConfig config, std::unique_ptr<const VastOperations> operations);
  /// Release this reference while outstanding client copies retain provider state.
  ~VastProviderOwner() noexcept = default;
  /// Issue copyable handles instead of copying registration ownership.
  VastProviderOwner(const VastProviderOwner&) = delete;
  /// Disallow replacing the installed provider by copying another owner.
  VastProviderOwner& operator=(const VastProviderOwner&) = delete;
  /// Keep the configuration owner stable after construction.
  VastProviderOwner(VastProviderOwner&&) = delete;
  /// Prevent transferring an existing registration by assignment.
  VastProviderOwner& operator=(VastProviderOwner&&) = delete;
  /// Return a copyable handle sharing the configured state, or empty when unconfigured.
  [[nodiscard]] VastProviderClient client() const noexcept;

private:
  /// Validate configuration and operations before publishing immutable shared state.
  void register_owner(VastBridgeConfig config, std::shared_ptr<const VastOperations> operations);
  /// Handle retained by the owner and copied to consumers.
  VastProviderClient client_{};
};
}  // namespace mmltk::controller::services
