#include "vast_provider_owner.h"
#include "pch_std.h"

namespace mmltk::controller::services {
namespace {
/// Limit each configured interpreter and bridge script path to 4 KiB.
constexpr std::size_t kProviderFieldCapacity = 4U * 1024U;
/// Accept at most 512 bytes in the configured provider account key.
constexpr std::size_t kProviderApiKeyCapacity = 512U;

/// Production transport delegating provider operations to the Python bridge.
class RuntimeVastOperations final : public VastOperations {
public:
  /// Run a bounded search using selected GPU families.
  std::vector<VastOfferSummary> query(
      const VastQueryConfig& config,
      const std::vector<mmltk::controller::contracts::ProviderGpuFamily>& families,
      const VastBridgeInvocation& invocation) const override {
    return query_vast_offers(config, families, invocation);
  }

  /// Dispatch typed creation options to the bridge, restoring the requested offer ID when the
  /// provider returns zero.
  VastCreateInstanceResult create(const VastBridgeConfig& config, const int offer,
                                  const std::string_view image,
                                  const VastLaunchTemplateOptions& options,
                                  const VastBridgeInvocation& invocation) const override {
    VastCreateInstanceResult result =
        create_vast_instance(config, offer, image, options, invocation);
    if (result.offer_id == 0)
      result.offer_id = offer;
    return result;
  }

  /// Request provider startup under the invocation’s cancellation policy.
  void start(const VastBridgeConfig& config, const int instance,
             const VastBridgeInvocation& invocation) const override {
    start_vast_instance(config, instance, invocation);
  }

  /// Request provider shutdown within the invocation’s execution budget.
  void stop(const VastBridgeConfig& config, const int instance,
            const VastBridgeInvocation& invocation) const override {
    stop_vast_instance(config, instance, invocation);
  }

  /// Retrieve one provider contract by identifier.
  VastInstanceInfo show(const VastBridgeConfig& config, const int instance,
                        const VastBridgeInvocation& invocation) const override {
    return show_vast_instance(config, instance, invocation);
  }

  /// Retrieve the provider’s current allocation list.
  std::vector<VastInstanceInfo> inventory(const VastBridgeConfig& config,
                                          const VastBridgeInvocation& invocation) const override {
    return show_vast_instances(config, invocation);
  }

  /// Fetch normalized log text with optional line-count restriction.
  std::string logs(const VastBridgeConfig& config, const int instance,
                   const std::optional<std::size_t> tail,
                   const VastBridgeInvocation& invocation) const override {
    return fetch_vast_instance_logs(config, instance, tail, invocation);
  }
};

/// Reject empty or oversized credentials and paths and nonpositive HTTP timeout.
void validate_config(const VastBridgeConfig& config) {
  if (config.api_key.empty() || config.api_key.size() > kProviderApiKeyCapacity ||
      config.python_executable.empty() || config.bridge_script_path.empty() ||
      config.python_executable.native().size() > kProviderFieldCapacity ||
      config.bridge_script_path.native().size() > kProviderFieldCapacity ||
      config.http_timeout <= std::chrono::milliseconds::zero()) {
    throw std::invalid_argument("invalid Vast bridge configuration");
  }
}
}  // namespace

VastProviderOwner::VastProviderOwner(std::optional<VastBridgeConfig> config) {
  if (config)
    register_owner(std::move(*config), std::make_shared<RuntimeVastOperations>());
}

VastProviderOwner::VastProviderOwner(VastBridgeConfig config) {
  register_owner(std::move(config), std::make_shared<RuntimeVastOperations>());
}

VastProviderOwner::VastProviderOwner(VastBridgeConfig config,
                                     std::unique_ptr<const VastOperations> operations) {
  register_owner(std::move(config), std::shared_ptr<const VastOperations>{std::move(operations)});
}

void VastProviderOwner::register_owner(VastBridgeConfig config,
                                       std::shared_ptr<const VastOperations> operations) {
  validate_config(config);
  if (!operations)
    throw std::invalid_argument("Vast provider operations are unavailable");
  client_ = VastProviderClient{std::make_shared<const VastProviderState>(
      VastProviderState{.config = std::move(config), .operations = std::move(operations)})};
}

VastProviderClient VastProviderOwner::client() const noexcept {
  return client_;
}

bool VastProviderClient::valid() const noexcept {
  return state_ && state_->operations;
}
}  // namespace mmltk::controller::services
