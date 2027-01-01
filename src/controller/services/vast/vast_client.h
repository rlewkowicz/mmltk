#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <inplace_vector>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "common/concurrency/event_cancellation.h"
#include "controller/contracts/provider.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::services {
class VastProviderOwner;
class VastOperations;
struct VastProviderState;

/// Copyable handle sharing immutable configuration and operations directly without registry lookup.
class VastProviderClient final {
public:
  /// Create a disconnected handle with no registered provider.
  VastProviderClient() noexcept = default;
  /// Require shared provider state and an installed operation implementation.
  [[nodiscard]] bool valid() const noexcept;

  /// Test whether provider operations are available.
  [[nodiscard]] explicit operator bool() const noexcept { return valid(); }

  /// Check whether both handles refer to the same shared provider state.
  [[nodiscard]] bool operator==(const VastProviderClient&) const noexcept = default;

private:
  /// Retain the immutable configuration and operation implementation supplied by the owner.
  explicit VastProviderClient(std::shared_ptr<const VastProviderState> state) noexcept
      : state_(std::move(state)) {}

  /// Shared state keeping provider operations alive across client copies.
  std::shared_ptr<const VastProviderState> state_;
  friend class VastProviderOwner;
  friend class VastClient;
};

/// Provider offer fields before family classification and ranking.
struct VastRawOffer {
  /// Positive marketplace identifier used for instance creation.
  int offer_id = 0;
  /// Provider hardware description used to classify the GPU family.
  std::string gpu_name;
  /// Device count considered against the minimum request.
  int num_gpus = 0;
  /// Reported GPU memory value forwarded unchanged to the application’s GiB field.
  double gpu_ram = 0.0;
  /// Hourly asking price used as a lower-is-better ranking tie breaker.
  double dph = 0.0;
  /// Provider performance score used after performance per dollar.
  double dlperf = 0.0;
  /// Primary descending ranking score for compute value.
  double dlperf_usd = 0.0;
  /// Provider reliability score used before the final identifier tie break.
  double reliability = 0.0;
  /// Reported download bandwidth retained in provider units.
  double inet_down = 0.0;
  /// Available storage quantity retained in provider units.
  double disk_space = 0.0;
  /// Provider location text shown with the offer.
  std::string geolocation;
};
MMLTK_REFLECT_FIELDS(VastRawOffer)

/// Marketplace offer classified into a supported hardware family.
struct VastOfferSummary : VastRawOffer {
  /// Matched family used to filter the requested hardware set.
  mmltk::controller::contracts::ProviderGpuFamily family =
      mmltk::controller::contracts::ProviderGpuFamily::A100;
};

/// Python bridge launch details and HTTP request policy.
struct VastBridgeConfig {
  /// Interpreter path supplied to the bridge process launcher.
  std::filesystem::path python_executable;
  /// Location of the controller’s provider SDK entry point.
  std::filesystem::path bridge_script_path;
  /// Account credential passed to the child through its environment.
  std::string api_key;
  /// Positive HTTP timeout in milliseconds, defaulting to 20000 and converted to seconds for the
  /// SDK.
  std::chrono::milliseconds http_timeout{20'000};
};
/// Classifies provider, decoding and child execution failures.
enum class VastBridgeFailureKind : std::uint8_t {
  /// The bridge exceeded its execution deadline.
  TimedOut = 0U,
  /// The operation’s cancellation descriptor interrupted execution.
  Cancelled = 1U,
  /// The provider rejected a request or the bridge reported an API failure.
  Api = 2U,
  /// The response could not be decoded as expected.
  Parse = 3U,
  /// The child reported an error before executing the bridge.
  ChildSetup = 4U,
  /// The command runner or its required resources failed.
  Process = 5U,
  /// Sentinel marking the number of supported failure categories.
  Count = 6U,
};

/// Exception retaining the classified cause of a bridge operation failure.
class VastBridgeError final : public std::runtime_error {
public:
  /// Attach a failure category to the supplied explanation.
  VastBridgeError(VastBridgeFailureKind kind, const std::string& message);
  /// Return the retained category without parsing exception text.
  [[nodiscard]] VastBridgeFailureKind kind() const noexcept;

private:
  /// Classification recorded when the bridge error was constructed.
  VastBridgeFailureKind kind_ = VastBridgeFailureKind::Process;
};

/// Execution budget and cancellation observation borrowed for a single call.
struct VastBridgeInvocation {
  /// Positive relative execution limit in milliseconds.
  std::chrono::milliseconds deadline{0};
  /// Borrowed event descriptor kept valid throughout command execution.
  int cancellation_fd = -1;

  /// Require a positive timeout and a nonnegative cancellation descriptor.
  [[nodiscard]] bool valid() const noexcept { return deadline.count() > 0 && cancellation_fd >= 0; }
};

/// Provider-reported instance identity, state and connection information.
struct VastInstanceStateFields {
  /// Positive contract identifier returned by the provider.
  int instance_id = 0;
  /// Reported actual operating status of the allocation.
  std::string actual_status;
  /// Current lifecycle state reported by the provider.
  std::string current_state;
  /// Expected next transition when supplied by the provider.
  std::string next_state;
  /// Requested target status independent of observed progress.
  std::string intended_status;
  /// Provider identity of the running container image.
  std::string image_uuid;
  /// Instance label limited to 128 bytes and used to match a creation attempt.
  std::string label;
  /// GPU count assigned to this instance.
  int num_gpus = 0;
  /// Reported hardware model for the allocated devices.
  std::string gpu_name;
  /// Provider endpoint for remote shell access.
  std::string ssh_host;
  /// Nonnegative remote shell port, defaulting to zero when omitted.
  int ssh_port = 0;
  /// Externally visible address assigned to the instance.
  std::string public_ipaddr;
  /// Provider explanation of the current lifecycle condition.
  std::string status_message;
  /// Provider-issued notebook access credential when present.
  std::string jupyter_token;
  /// Textual port mapping supplied by the bridge.
  std::string ports;
  /// Finite provider-reported instance duration in seconds.
  double duration_seconds = 0.0;
};
MMLTK_REFLECT_FIELDS(VastInstanceStateFields)

/// Bridge configuration plus marketplace filtering and result limits.
struct VastQueryConfig : VastBridgeConfig {
  /// Smallest acceptable GPU count for one offer.
  int min_gpus = 4;
  /// Maximum number of ranked matches returned.
  std::size_t result_limit = 2;
};

/// Typed provider options parsed from a launch template and forwarded to instance creation.
struct VastLaunchTemplateOptions {
  /// Optional finite nonnegative provider bid.
  std::optional<double> bid_price;
  /// Optional finite nonnegative storage request in provider units.
  std::optional<double> disk;
  /// Provider user option for the launched container.
  std::string user;
  /// Registry login option passed through to the provider.
  std::string login;
  /// Leave blank to use the application’s launch token or supply that exact token.
  std::string label;
  /// Startup script option forwarded to the provider.
  std::string onstart;
  /// Startup command text passed separately from the script option.
  std::string onstart_cmd;
  /// Override for the container’s default entry point.
  std::string entrypoint;
  /// Request a provider launch with shell access.
  bool ssh = false;
  /// Request notebook service at launch.
  bool jupyter = false;
  /// Request direct instance connectivity.
  bool direct = false;
  /// Working directory supplied for notebook startup.
  std::string jupyter_dir;
  /// Select the Lab interface for notebook sessions.
  bool jupyter_lab = false;
  /// Request a UTF-8 locale in the container.
  bool lang_utf8 = false;
  /// Request Python UTF-8 mode in the container.
  bool python_utf8 = false;
  /// Additional provider-specific launch configuration.
  std::string extra;
  /// Environment specification supplied to the provider.
  std::string env;
  /// Ordered container arguments appended after named options, limited to 64 entries of at most 4
  /// KiB each by the service.
  std::vector<std::string> args;
  /// Pass the provider’s force option during creation.
  bool force = false;
  /// Request cancellation when the selected resources become unavailable.
  bool cancel_unavail = false;
  /// Existing provider template identifier accepted as standalone input.
  std::string template_hash;
};
MMLTK_REFLECT_FIELDS(VastLaunchTemplateOptions)

/// Result linking an allocation request to its resulting provider contract.
struct VastCreateInstanceResult {
  /// A contract was successfully allocated for the requested offer.
  bool success = false;
  /// Marketplace identifier that must match the create request.
  int offer_id = 0;
  /// Positive new contract identifier on success, otherwise zero.
  int instance_id = 0;
  /// Optional credential returned for the newly allocated instance.
  std::string instance_api_key;
};
MMLTK_REFLECT_FIELDS(VastCreateInstanceResult)

/// Current instance facts with the underlying provider machine identity.
struct VastInstanceInfo : VastInstanceStateFields {
  /// Physical host identifier distinct from the rented contract.
  int machine_id = 0;
};
MMLTK_REFLECT_FIELDS(VastInstanceInfo)
/// Decode a bare or wrapped offer array, defaulting missing fields and throwing on invalid JSON or
/// an unsupported envelope.
std::vector<VastRawOffer> parse_vast_offer_payload(std::string_view payload);
/// Accept empty defaults, a template identifier or typed JSON options with price as a bid alias,
/// rejecting unknown keys and incompatible types.
VastLaunchTemplateOptions parse_vast_launch_template(std::string_view template_text);
/// Require successful allocation of a positive contract ID and raise a classified API error on
/// provider refusal.
VastCreateInstanceResult parse_vast_create_instance_payload(std::string_view payload);
/// Decode one object and require a positive provider identity.
VastInstanceInfo parse_vast_instance_payload(std::string_view payload);
/// Decode an inventory or singleton response and omit entries without positive identifiers.
std::vector<VastInstanceInfo> parse_vast_instances_payload(std::string_view payload);
/// Filter by GPU count and family, then prefer higher value and performance, lower price, higher
/// reliability and lower offer ID before limiting.
std::vector<VastOfferSummary> rank_vast_offers(
    const std::vector<VastRawOffer>& offers,
    const std::vector<mmltk::controller::contracts::ProviderGpuFamily>& selected_families,
    std::size_t result_limit, int min_gpus);
/// Create an instance using a private cancellation descriptor and the default bridge deadline.
VastCreateInstanceResult create_vast_instance(const VastBridgeConfig& config, int offer_id,
                                              std::string_view image,
                                              const VastLaunchTemplateOptions& options = {});
/// Submit a positive offer and nonempty image with template options under the supplied cancellation
/// and deadline policy.
VastCreateInstanceResult create_vast_instance(const VastBridgeConfig& config, int offer_id,
                                              std::string_view image,
                                              const VastLaunchTemplateOptions& options,
                                              const VastBridgeInvocation& invocation);
/// Read one allocation using the default bounded bridge invocation.
VastInstanceInfo show_vast_instance(const VastBridgeConfig& config, int instance_id);
/// Fetch a provider record under the supplied deadline and cancellation descriptor.
VastInstanceInfo show_vast_instance(const VastBridgeConfig& config, int instance_id,
                                    const VastBridgeInvocation& invocation);
/// Read provider inventory using the default bounded invocation.
std::vector<VastInstanceInfo> show_vast_instances(const VastBridgeConfig& config);
/// Fetch and decode provider inventory under the supplied execution budget.
std::vector<VastInstanceInfo> show_vast_instances(const VastBridgeConfig& config,
                                                  const VastBridgeInvocation& invocation);
/// Retrieve normalized instance logs with an optional tail length in lines.
std::string fetch_vast_instance_logs(const VastBridgeConfig& config, int instance_id,
                                     std::optional<std::size_t> tail_lines = std::nullopt);
/// Fetch logs under caller cancellation and strip provider polling notices.
std::string fetch_vast_instance_logs(const VastBridgeConfig& config, int instance_id,
                                     std::optional<std::size_t> tail_lines,
                                     const VastBridgeInvocation& invocation);
/// Request startup of an existing instance and throw on explicit provider rejection.
void start_vast_instance(const VastBridgeConfig& config, int instance_id,
                         const VastBridgeInvocation& invocation);
/// Request shutdown of an existing instance and throw on explicit provider rejection.
void stop_vast_instance(const VastBridgeConfig& config, int instance_id,
                        const VastBridgeInvocation& invocation);
/// Search and rank selected GPU families using the default bridge deadline.
std::vector<VastOfferSummary> query_vast_offers(
    const VastQueryConfig& config,
    const std::vector<mmltk::controller::contracts::ProviderGpuFamily>& selected_families);
/// Run a cancellable marketplace search and reject an empty hardware selection.
std::vector<VastOfferSummary> query_vast_offers(
    const VastQueryConfig& config,
    const std::vector<mmltk::controller::contracts::ProviderGpuFamily>& selected_families,
    const VastBridgeInvocation& invocation);
}  // namespace mmltk::controller::services

namespace mmltk::controller::services {
/// Accept up to 64 instances per inventory response.
inline constexpr std::size_t kVastInventoryCapacity = 64U;
/// Retain the final 64 KiB of instance log output.
inline constexpr std::size_t kVastLogCapacity = std::size_t{64U} * 1024U;
/// Limit an explicit log tail to 10000 lines.
inline constexpr std::size_t kVastLogTailLineLimit = 10'000U;
/// Allow up to 128 bytes for the instance creation label.
inline constexpr std::size_t kVastLaunchTokenCapacity = 128U;
/// Limit the container image reference to 4 KiB.
inline constexpr std::size_t kVastImageCapacity = std::size_t{4U} * 1024U;
/// Allow up to 4 KiB per provider text field before applying narrower field limits.
inline constexpr std::size_t kVastFieldCapacity = std::size_t{4U} * 1024U;
/// Limit the returned instance credential to 512 bytes.
inline constexpr std::size_t kVastApiKeyCapacity = 512U;
/// Share 16 KiB among launch template strings, the effective instance label and container
/// arguments.
inline constexpr std::size_t kVastTemplateCapacity = std::size_t{16U} * 1024U;
/// Allow up to 4 KiB per container startup argument.
inline constexpr std::size_t kVastTemplateArgumentCapacity = std::size_t{4U} * 1024U;
/// Permit at most 64 container arguments following the named options.
inline constexpr std::size_t kVastTemplateArgumentCount = 64U;
/// Separates provider cancellation from other service cancellation domains. A duplicated event
/// descriptor connects the worker’s one-shot token to cancellation without retaining the system.
struct VastCancellationTag;
/// System-owned source paired with a one-shot operation token.
using VastCancellationSource =
    mmltk::common::concurrency::EventCancellationSource<VastCancellationTag, true>;
/// Observe cancellation through a duplicated event descriptor without retaining system state.
using VastCancellationToken =
    mmltk::common::concurrency::EventCancellationToken<VastCancellationTag>;
/// Ranked offers held within the application’s fixed result capacity.
using VastOffers =
    std::inplace_vector<VastOfferSummary, mmltk::controller::contracts::kProviderOfferCapacity>;
/// Validated provider records held in bounded inline storage.
using VastInventory = std::inplace_vector<VastInstanceInfo, kVastInventoryCapacity>;

/// Evidence needed to resolve a mutation whose outcome is uncertain.
struct VastReconciliationRequest final {
  /// Requested change whose external outcome should be checked.
  mmltk::controller::contracts::ProviderMutation mutation =
      mmltk::controller::contracts::ProviderMutation::Create;
  /// Positive instance for start or stop, zero for creation.
  int instance_id = 0;
  /// Nonempty bounded label used only to locate a creation.
  std::string launch_token;

  /// Require a known mutation and exactly its applicable identity form.
  [[nodiscard]] bool valid() const noexcept {
    if (!frameworks::reflection::enum_contains(mutation))
      return false;
    if (mutation == mmltk::controller::contracts::ProviderMutation::Create) {
      return instance_id == 0 && !launch_token.empty() &&
             launch_token.size() <= kVastLaunchTokenCapacity;
    }
    return instance_id > 0 && launch_token.empty();
  }
};

/// Result of checking provider state without repeating an external change.
struct VastReconciliation final {
  /// Whether evidence supports, contradicts or cannot resolve the requested change.
  contracts::ProviderReconciliationDisposition disposition =
      contracts::ProviderReconciliationDisposition::Inconclusive;
  /// Matching provider record when identified unambiguously.
  std::optional<VastInstanceInfo> instance;
};

/// Invocation-local evidence that a mutation reached the provider boundary. Only the client marks
/// it, after validation and cancellation checks and immediately before invoking the provider.
class VastEffectAttempt final {
public:
  /// Start with no external operation attempted.
  VastEffectAttempt() noexcept = default;
  /// Prevent duplicating the proof across invocations.
  VastEffectAttempt(const VastEffectAttempt&) = delete;
  /// Disallow overwriting evidence from another attempt.
  VastEffectAttempt& operator=(const VastEffectAttempt&) = delete;
  /// Keep attempt identity stable throughout the provider call.
  VastEffectAttempt(VastEffectAttempt&&) = delete;
  /// Prevent transferring a previous invocation’s result.
  VastEffectAttempt& operator=(VastEffectAttempt&&) = delete;

  /// Check whether an external effect may have occurred even if the call failed.
  [[nodiscard]] bool started() const noexcept { return started_; }

private:
  friend class VastClient;

  /// Mark immediately before invoking provider operations after resolution, validation and
  /// cancellation checks.
  void MarkStarted() noexcept { started_ = true; }

  /// Monotonic indication that the mutation reached provider dispatch.
  bool started_ = false;
};

/// Owns typed query, mutation, reconciliation and log behavior while callers schedule workflows.
class VastClient final {
public:
  /// Retain the supplied provider capability for subsequent operations.
  explicit VastClient(VastProviderClient provider) noexcept : provider_(provider) {}

  /// Submit validated GPU preferences and reject malformed, duplicate or excessive offers returned
  /// by the provider.
  [[nodiscard]] VastOffers query(
      const mmltk::controller::contracts::ProviderPreferences& preferences,
      const VastCancellationToken& cancellation) const;
  /// Mark the attempt immediately before dispatching a labeled creation, then verify the returned
  /// offer, allocation and credential bounds.
  [[nodiscard]] VastCreateInstanceResult create(
      int offer_id, const mmltk::controller::contracts::ProviderPreferences& preferences,
      std::string_view launch_token, VastEffectAttempt& attempt,
      const VastCancellationToken& cancellation) const;
  /// Start or stop an identified instance after validation and cancellation checks, recording any
  /// attempt.
  void mutate(mmltk::controller::contracts::ProviderMutation mutation, int instance_id,
              VastEffectAttempt& attempt, const VastCancellationToken& cancellation) const;
  /// Resolve creation by unique label, treating multiple matches as inconclusive, or scan instance
  /// status text with the requested state taking precedence.
  [[nodiscard]] VastReconciliation reconcile(const VastReconciliationRequest& request,
                                             const VastCancellationToken& cancellation) const;
  /// Fetch a positive instance identifier and verify the response belongs to it.
  [[nodiscard]] VastInstanceInfo instance(int instance_id,
                                          const VastCancellationToken& cancellation) const;
  /// Return validated provider inventory or throw when service capacity is exceeded.
  [[nodiscard]] VastInventory instances(const VastCancellationToken& cancellation) const;
  /// Keep the final 64 KiB of instance logs and reject a requested tail outside 1 to 10000 lines.
  [[nodiscard]] std::string logs(int instance_id, std::optional<std::size_t> tail,
                                 const VastCancellationToken& cancellation) const;

private:
  /// Borrow configured provider state or throw if the client is unavailable.
  [[nodiscard]] const VastProviderState& ResolveProvider() const;
  /// Retained immutable handle shared with the provider owner.
  VastProviderClient provider_{};
};

/// Project offers to a normalized application result and translate conversion problems into bounded
/// failure details.
[[nodiscard]] mmltk::controller::contracts::ProviderQueryResult materialize_provider_query_result(
    std::span<const VastOfferSummary> offers);
}  // namespace mmltk::controller::services
