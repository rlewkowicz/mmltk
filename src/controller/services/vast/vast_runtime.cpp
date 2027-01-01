#include "pch_linux.h"
#include "pch_std.h"
#include "common/io/scoped_fd.h"
#include "vast_client.h"
#include "vast_provider_owner.h"
#include "frameworks/process/subprocess_utils.h"
#include "frameworks/reflection/cli_declarations.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "pch_json.h"

namespace mmltk::controller::services {
namespace {
/// JSON representation used for provider payload conversion.
using json = nlohmann::json;
/// Interpreter name used by direct bridge calls without a configured path.
constexpr std::string_view kDefaultPythonExecutable = "python3";
/// Checkout-relative SDK bridge entry point used when no override is supplied.
constexpr std::string_view kDefaultBridgeScript = "src/controller/services/vast/vast_bridge.py";
/// One-minute execution budget for locally managed bridge calls.
constexpr std::chrono::milliseconds kVastBridgeExecutionTimeout{60'000};
/// Limit child output capture to 2 MiB per bridge invocation.
constexpr std::size_t kVastBridgeOutputCapacity = std::size_t{2U} * 1024U * 1024U;

/// Discard nonalphanumeric bytes and uppercase ASCII letters for hardware matching.
std::string normalize_gpu_name(std::string_view value) {
  std::string normalized;
  normalized.reserve(value.size());
  for (const char ch : value) {
    if (ch >= 'a' && ch <= 'z') {
      normalized.push_back(static_cast<char>(ch - ('a' - 'A')));
    } else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
      normalized.push_back(ch);
    }
  }
  return normalized;
}

/// Map normalized GPU text to a supported family or return empty.
std::optional<contracts::ProviderGpuFamily> classify_family(std::string_view gpu_name) {
  const std::string normalized = normalize_gpu_name(gpu_name);
  for (const auto family : frameworks::reflection::enum_entries<contracts::ProviderGpuFamily>()) {
    if (family.value == contracts::ProviderGpuFamily::LSeries) {
      if (normalized.starts_with("L4") || normalized.starts_with("L20") ||
          normalized.starts_with("L40"))
        return family.value;
    } else if (normalized.contains(family.name)) {
      return family.value;
    }
  }
  return std::nullopt;
}

/// Read a numeric field or zero when absent or nonnumeric.
double json_number_or_default(const json& value, const char* key) {
  const auto found = value.find(key);
  if (found == value.end() || !found->is_number()) {
    return 0.0;
  }
  return found->get<double>();
}

/// Read integers directly, round floating-point numbers and default missing or nonnumeric input to
/// zero.
int json_int_or_default(const json& value, const char* key) {
  const auto found = value.find(key);
  if (found == value.end() || !found->is_number_integer()) {
    if (found != value.end() && found->is_number()) {
      return static_cast<int>(std::lround(found->get<double>()));
    }
    return 0;
  }
  return found->get<int>();
}

/// Copy a string field or return empty for incompatible values.
std::string json_string_or_default(const json& value, const char* key) {
  const auto found = value.find(key);
  if (found == value.end() || !found->is_string()) {
    return {};
  }
  return found->get<std::string>();
}

/// Read an explicit boolean or default to false.
bool json_bool_or_default(const json& value, const char* key) {
  const auto found = value.find(key);
  if (found == value.end() || !found->is_boolean()) {
    return false;
  }
  return found->get<bool>();
}

/// Copy text without surrounding spaces, tabs or line terminators.
std::string trim_copy(std::string_view value) {
  const std::size_t start = value.find_first_not_of(" \t\r\n");
  if (start == std::string_view::npos) {
    return {};
  }
  const std::size_t end = value.find_last_not_of(" \t\r\n");
  return std::string(value.substr(start, end - start + 1U));
}

/// Decode nonempty JSON and include the operation context in errors.
json parse_json_payload(std::string_view payload, const std::string_view context) {
  const std::string trimmed = trim_copy(payload);
  if (trimmed.empty()) {
    throw std::runtime_error(std::string(context) + " is empty");
  }
  json parsed = json::parse(trimmed, nullptr, false);
  if (parsed.is_discarded()) {
    throw std::runtime_error(std::string(context) + " is not valid JSON");
  }
  return parsed;
}

/// Accept bare offer arrays or arrays stored under offers, rows or results.
std::vector<json> extract_offer_objects(const json& payload) {
  if (payload.is_array()) {
    return payload.get<std::vector<json>>();
  }
  if (payload.is_object()) {
    for (const char* key : {"offers", "rows", "results"}) {
      const auto found = payload.find(key);
      if (found != payload.end() && found->is_array()) {
        return found->get<std::vector<json>>();
      }
    }
  }
  throw std::runtime_error("Vast bridge returned an unexpected search-offers payload shape");
}

/// Request verified, rentable, unrented internal offers meeting the requested count with a minimum
/// of one GPU.
std::string build_vast_search_query(const int min_gpus) {
  return "rentable=True rented=False verified=True external=False num_gpus>=" +
         std::to_string(std::max(1, min_gpus));
}

/// Accept a list, wrapped instances array or a single instance object.
std::vector<json> extract_instance_objects(const json& payload) {
  if (payload.is_array()) {
    return payload.get<std::vector<json>>();
  }
  if (payload.is_object()) {
    if (const auto found = payload.find("instances"); found != payload.end() && found->is_array()) {
      return found->get<std::vector<json>>();
    }
    return {payload};
  }
  throw std::runtime_error("Vast bridge returned an unexpected instance payload shape");
}

/// Use the reflected member spelling unless the external protocol names it differently.
template <auto Member>
constexpr auto bridge_key = frameworks::reflection::materialized_member_name<Member>().data();
/// Read the marketplace offer identifier from the provider’s id field.
template <>
constexpr auto bridge_key<&VastRawOffer::offer_id> = "id";
/// Read the rented instance identifier from the provider’s id field.
template <>
constexpr auto bridge_key<&VastInstanceStateFields::instance_id> = "id";
/// Map the provider’s cur_state spelling to current lifecycle state.
template <>
constexpr auto bridge_key<&VastInstanceStateFields::current_state> = "cur_state";
/// Map status_msg to the public status explanation.
template <>
constexpr auto bridge_key<&VastInstanceStateFields::status_message> = "status_msg";
/// Read duration as the provider’s seconds value.
template <>
constexpr auto bridge_key<&VastInstanceStateFields::duration_seconds> = "duration";
/// Read the originating marketplace offer from ask_id.
template <>
constexpr auto bridge_key<&VastCreateInstanceResult::offer_id> = "ask_id";
/// Read the allocated instance identity from new_contract.
template <>
constexpr auto bridge_key<&VastCreateInstanceResult::instance_id> = "new_contract";

/// Populate a typed response by visiting declared fields and applying external key aliases.
template <class Record>
[[nodiscard]] Record read_bridge_record(const json& payload) {
  Record result{};
  frameworks::reflection::visit_record_fields<Record>([&]<class Field>(const auto&) {
    /// Declared member type choosing the corresponding JSON conversion.
    using Type = typename Field::member_type;
    constexpr auto key = bridge_key<Field::pointer>;
    auto& value = result.*Field::pointer;
    if constexpr (std::same_as<Type, int>)
      value = json_int_or_default(payload, key);
    else if constexpr (std::same_as<Type, double>)
      value = json_number_or_default(payload, key);
    else if constexpr (std::same_as<Type, std::string>)
      value = json_string_or_default(payload, key);
    else {
      static_assert(std::same_as<Type, bool>, "unsupported Vast response member");
      value = json_bool_or_default(payload, key);
    }
  });
  return result;
}

/// Decode one named launch option and reject incompatible field types.
template <class T>
void read_launch_option(const std::string& key, const json& value, T& destination) {
  const auto require = [&](bool valid, const char* expected) {
    if (!valid)
      throw std::runtime_error("Vast launch template `" + key + "` must be " + expected);
  };
  if constexpr (std::same_as<T, std::optional<double>>) {
    require(value.is_number(), "numeric");
    destination = value.get<double>();
  } else if constexpr (std::same_as<T, std::string>) {
    require(value.is_string(), "a string");
    destination = value.get<std::string>();
  } else if constexpr (std::same_as<T, bool>) {
    require(value.is_boolean(), "a boolean");
    destination = value.get<bool>();
  } else if constexpr (std::same_as<T, std::vector<std::string>>) {
    require(value.is_array(), "an array");
    destination.reserve(value.size());
    for (const auto& argument : value) {
      if (!argument.is_string())
        throw std::runtime_error("Vast launch template `" + key + "[]` entries must be strings");
      destination.push_back(argument.get<std::string>());
    }
  } else {
    static_assert(false, "unsupported Vast launch option type");
  }
}

/// Append a named text option only when its value is nonempty.
void append_bridge_option(std::vector<std::string>& args, const std::string_view name,
                          const std::string& value) {
  if (value.empty())
    return;
  args.emplace_back(name);
  args.emplace_back(value);
}

/// Append a numeric option only when a value was supplied.
void append_bridge_option(std::vector<std::string>& args, const std::string_view name,
                          const std::optional<double>& value) {
  if (!value)
    return;
  args.emplace_back(name);
  args.push_back(std::to_string(*value));
}

/// Append a switch only when the corresponding option is enabled.
void append_bridge_option(std::vector<std::string>& args, const std::string_view name,
                          const bool enabled) {
  if (enabled)
    args.emplace_back(name);
}

/// Reject remote calls without the configured account credential.
void require_vast_api_key(const VastBridgeConfig& config, const std::string_view context) {
  if (config.api_key.empty()) {
    throw std::runtime_error(std::string(context) + " requires --vast-api-key or VAST_API_KEY");
  }
}

/// Construct child environment entries for authentication and request timeout while retaining
/// unrelated variables.
mmltk::frameworks::process::ArgvBuffer bridge_environment(const VastBridgeConfig& config) {
  /// Process argument storage used to own environment strings through launch.
  namespace process = mmltk::frameworks::process;
  try {
    constexpr std::string_view key = "VAST_API_KEY=";
    constexpr std::string_view timeout = "MMLTK_VAST_HTTP_TIMEOUT_SECONDS=";
    std::vector<std::string> environment;
    for (char** item = environ; item && *item; ++item) {
      const std::string_view entry(*item);
      if (entry.starts_with(timeout) || (!config.api_key.empty() && entry.starts_with(key)))
        continue;
      environment.emplace_back(entry);
    }
    if (!config.api_key.empty())
      environment.emplace_back(key).append(config.api_key);
    environment.emplace_back(timeout).append(
        std::to_string(std::chrono::duration<double>(config.http_timeout).count()));
    return process::ArgvBuffer(std::move(environment));
  } catch (const std::bad_alloc&) {
    throw VastBridgeError(VastBridgeFailureKind::ChildSetup,
                          process::format_child_setup_failure(
                              {process::ChildSetupStage::SetEnvironment, ENOMEM}, "Vast bridge"));
  }
}

/// Capture bounded bridge output under cancellation and deadline controls and classify child
/// failures.
std::string run_vast_bridge_command(const VastBridgeConfig& config,
                                    const std::vector<std::string>& bridge_args,
                                    const VastBridgeInvocation& invocation) {
  if (!invocation.valid()) {
    throw VastBridgeError(VastBridgeFailureKind::Process,
                          "Vast bridge requires a nonzero deadline and cancellation fd");
  }
  if (config.http_timeout.count() <= 0) {
    throw VastBridgeError(VastBridgeFailureKind::Process,
                          "Vast bridge HTTP timeout must be nonzero");
  }
  std::vector<std::string> argv_strings;
  argv_strings.reserve(bridge_args.size() + 2U);
  argv_strings.push_back(config.python_executable.empty() ? std::string{kDefaultPythonExecutable}
                                                          : config.python_executable.string());
  argv_strings.push_back(config.bridge_script_path.empty() ? std::string{kDefaultBridgeScript}
                                                           : config.bridge_script_path.string());
  // CLEANUP-IGNORE: Different process protocols append their own arguments before using the shared owning ArgvBuffer; prefixes and launch contracts differ.
  argv_strings.insert(argv_strings.end(), bridge_args.begin(), bridge_args.end());
  const mmltk::frameworks::process::ArgvBuffer argv(std::move(argv_strings));
  const auto environment = bridge_environment(config);
  mmltk::frameworks::process::CapturedChildProcessResult captured;
  try {
    captured = mmltk::frameworks::process::run_captured_child_process(
        "Vast bridge", "failed to read Vast bridge output: ",
        mmltk::frameworks::process::captured_exec(
            [&](int) noexcept { ::execvpe(argv.program(), argv.data(), environment.data()); }),
        {}, invocation.deadline, invocation.cancellation_fd, true, kVastBridgeOutputCapacity);
  } catch (const mmltk::frameworks::process::CapturedChildAborted& error) {
    throw VastBridgeError(
        error.reason() == mmltk::frameworks::process::CapturedChildAbortReason::TimedOut
            ? VastBridgeFailureKind::TimedOut
            : VastBridgeFailureKind::Cancelled,
        error.what());
  } catch (const VastBridgeError&) {
    throw;
  } catch (const std::exception& error) {
    throw VastBridgeError(VastBridgeFailureKind::Process, error.what());
  }
  if (captured.setup_failure.has_value()) {
    throw VastBridgeError(VastBridgeFailureKind::ChildSetup,
                          mmltk::frameworks::process::format_child_setup_failure(
                              *captured.setup_failure, "Vast bridge"));
  }
  if (!WIFEXITED(captured.status) || WEXITSTATUS(captured.status) != 0) {
    const VastBridgeFailureKind failure =
        WIFEXITED(captured.status) && WEXITSTATUS(captured.status) == 65
            ? VastBridgeFailureKind::Parse
            : VastBridgeFailureKind::Api;
    throw VastBridgeError(failure,
                          captured.output.empty() ? "Vast bridge failed" : captured.output);
  }
  return trim_copy(captured.output);
}

/// Return the callback result while owning its cancellation descriptor for one default-duration
/// operation.
template <typename Result, typename Function>
Result with_local_vast_invocation(Function&& function) {
  const int descriptor = ::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK);
  if (descriptor < 0) {
    throw VastBridgeError(VastBridgeFailureKind::Process,
                          "failed to create Vast bridge cancellation eventfd");
  }
  mmltk::common::io::ScopedFd cancellation_fd(descriptor);
  return std::forward<Function>(function)(VastBridgeInvocation{
    .deadline = kVastBridgeExecutionTimeout,
    .cancellation_fd = cancellation_fd.get(),
  });
}

/// Run a result-free callback with privately managed invocation resources.
template <typename Function>
void with_local_vast_invocation(Function&& function) {
  with_local_vast_invocation<int>([&](const VastBridgeInvocation& invocation) {
    std::forward<Function>(function)(invocation);
    return 0;
  });
}

/// Preserve classified bridge failures and map other decoding exceptions to parse errors.
template <typename Function>
decltype(auto) classify_parse_failure(Function&& function) {
  try {
    return std::forward<Function>(function)();
  } catch (const VastBridgeError&) {
    throw;
  } catch (const std::exception& error) {
    throw VastBridgeError(VastBridgeFailureKind::Parse, error.what());
  }
}

/// Remove SDK polling notices and trim surrounding whitespace from returned logs.
std::string normalize_log_output(std::string_view payload) {
  std::istringstream input{std::string(payload)};
  std::string output;
  std::string line;
  while (std::getline(input, line)) {
    if (line.starts_with("waiting on logs for instance ")) {
      continue;
    }
    if (!output.empty()) {
      output.push_back('\n');
    }
    output += line;
  }
  return trim_copy(output);
}

/// Require a JSON object and translate an explicit false success flag into provider failure.
void expect_vast_action_success(std::string_view payload, const std::string_view context) {
  const json parsed = parse_json_payload(payload, context);
  if (!parsed.is_object()) {
    throw std::runtime_error(std::string(context) + " must be a JSON object");
  }
  if (const auto success = parsed.find("success");
      success != parsed.end() && success->is_boolean() && !success->get<bool>()) {
    const std::string message = json_string_or_default(parsed, "msg");
    throw VastBridgeError(VastBridgeFailureKind::Api,
                          std::string(context) + (message.empty() ? " failed" : ": " + message));
  }
}
}  // namespace

VastBridgeError::VastBridgeError(const VastBridgeFailureKind kind, const std::string& message)
    : std::runtime_error(message), kind_(kind) {
}

VastBridgeFailureKind VastBridgeError::kind() const noexcept {
  return kind_;
}

std::vector<VastRawOffer> parse_vast_offer_payload(std::string_view payload) {
  const json parsed = parse_json_payload(payload, "Vast offer payload");
  const std::vector<json> offer_objects = extract_offer_objects(parsed);
  std::vector<VastRawOffer> offers;
  offers.reserve(offer_objects.size());
  for (const json& item : offer_objects)
    offers.push_back(read_bridge_record<VastRawOffer>(item));
  return offers;
}

VastLaunchTemplateOptions parse_vast_launch_template(std::string_view template_text) {
  VastLaunchTemplateOptions options;
  const std::string trimmed = trim_copy(template_text);
  if (trimmed.empty()) {
    return options;
  }
  if (!trimmed.starts_with('{')) {
    options.template_hash = trimmed;
    return options;
  }
  const json parsed = parse_json_payload(trimmed, "Vast launch template");
  if (!parsed.is_object()) {
    throw std::runtime_error("Vast launch template must be a JSON object");
  }
  static constexpr std::string_view price_alias = "price";
  for (auto it = parsed.begin(); it != parsed.end(); ++it) {
    const std::string& key = it.key();
    const std::string_view name = key == price_alias
                                      ? frameworks::reflection::materialized_member_name<
                                            &VastLaunchTemplateOptions::bid_price>()
                                      : std::string_view{key};
    bool matched = false;
    frameworks::reflection::visit_record_fields<VastLaunchTemplateOptions>(
        [&]<class Field>(const auto& fact) {
          static_assert(
              frameworks::reflection::materialized_member_name<Field::pointer>() != price_alias,
              "Vast launch field conflicts with the price alias");
          if (matched || name != fact.member_name)
            return;
          read_launch_option(key, *it, options.*Field::pointer);
          matched = true;
        });
    if (!matched)
      throw std::runtime_error("unsupported Vast launch template field: " + key);
  }
  return options;
}

VastCreateInstanceResult parse_vast_create_instance_payload(std::string_view payload) {
  const json parsed = parse_json_payload(payload, "Vast create-instance payload");
  if (!parsed.is_object()) {
    throw std::runtime_error("Vast create-instance payload must be a JSON object");
  }
  auto result = read_bridge_record<VastCreateInstanceResult>(parsed);
  if (!result.success) {
    const std::string message = json_string_or_default(parsed, "msg");
    throw VastBridgeError(VastBridgeFailureKind::Api,
                          message.empty() ? "Vast create-instance request failed" : message);
  }
  if (result.instance_id <= 0) {
    throw std::runtime_error("Vast create-instance payload is missing `new_contract`");
  }
  return result;
}

VastInstanceInfo parse_vast_instance_payload(std::string_view payload) {
  const json parsed = parse_json_payload(payload, "Vast instance payload");
  if (!parsed.is_object()) {
    throw std::runtime_error("Vast instance payload must be a JSON object");
  }
  const VastInstanceInfo instance = read_bridge_record<VastInstanceInfo>(parsed);
  if (instance.instance_id <= 0) {
    throw std::runtime_error("Vast instance payload is missing `id`");
  }
  return instance;
}

std::vector<VastInstanceInfo> parse_vast_instances_payload(std::string_view payload) {
  const json parsed = parse_json_payload(payload, "Vast instances payload");
  const std::vector<json> instance_objects = extract_instance_objects(parsed);
  std::vector<VastInstanceInfo> instances;
  instances.reserve(instance_objects.size());
  for (const json& item : instance_objects) {
    VastInstanceInfo instance = read_bridge_record<VastInstanceInfo>(item);
    if (instance.instance_id > 0) {
      instances.push_back(std::move(instance));
    }
  }
  return instances;
}

std::vector<VastOfferSummary> rank_vast_offers(
    const std::vector<VastRawOffer>& offers,
    const std::vector<mmltk::controller::contracts::ProviderGpuFamily>& selected_families,
    const std::size_t result_limit, const int min_gpus) {
  std::vector<VastOfferSummary> filtered;
  filtered.reserve(offers.size());
  for (const VastRawOffer& offer : offers) {
    if (offer.num_gpus < min_gpus) {
      continue;
    }
    const auto family = classify_family(offer.gpu_name);
    if (!family.has_value()) {
      continue;
    }
    if (std::ranges::find(selected_families, *family) == selected_families.end()) {
      continue;
    }
    VastOfferSummary summary;
    static_cast<VastRawOffer&>(summary) = offer;
    summary.family = *family;
    filtered.push_back(std::move(summary));
  }
  std::ranges::sort(filtered, [](const VastOfferSummary& lhs, const VastOfferSummary& rhs) {
    if (lhs.dlperf_usd != rhs.dlperf_usd) {
      return lhs.dlperf_usd > rhs.dlperf_usd;
    }
    if (lhs.dlperf != rhs.dlperf) {
      return lhs.dlperf > rhs.dlperf;
    }
    if (lhs.dph != rhs.dph) {
      return lhs.dph < rhs.dph;
    }
    if (lhs.reliability != rhs.reliability) {
      return lhs.reliability > rhs.reliability;
    }
    return lhs.offer_id < rhs.offer_id;
  });
  if (filtered.size() > result_limit) {
    filtered.resize(result_limit);
  }
  return filtered;
}

VastCreateInstanceResult create_vast_instance(const VastBridgeConfig& config, const int offer_id,
                                              const std::string_view image,
                                              const VastLaunchTemplateOptions& options) {
  return with_local_vast_invocation<VastCreateInstanceResult>(
      [&](const VastBridgeInvocation& invocation) {
        return create_vast_instance(config, offer_id, image, options, invocation);
      });
}

VastCreateInstanceResult create_vast_instance(const VastBridgeConfig& config, const int offer_id,
                                              const std::string_view image,
                                              const VastLaunchTemplateOptions& options,
                                              const VastBridgeInvocation& invocation) {
  require_vast_api_key(config, "remote Vast instance creation");
  if (offer_id <= 0) {
    throw std::runtime_error("remote Vast instance creation requires a positive offer id");
  }
  if (image.empty()) {
    throw std::runtime_error("remote Vast instance creation requires a container image");
  }
  std::vector<std::string> bridge_args{
    "create-instance",
    std::to_string(offer_id),
    "--image",
    std::string(image),
  };
  /// Derive named CLI options from the reflected launch template declarations.
  using Scope = frameworks::reflection::CliScope<VastLaunchTemplateOptions>;
  frameworks::reflection::visit_record_fields<VastLaunchTemplateOptions>(
      [&]<class Field>(const auto&) {
        if constexpr (std::same_as<typename Field::member_type, std::vector<std::string>>) {
          static_assert(Field::pointer == &VastLaunchTemplateOptions::args,
                        "only the trailing Vast --args option accepts an argument list");
        } else {
          append_bridge_option(bridge_args, Scope::name<Field::pointer>(), options.*Field::pointer);
        }
      });
  if (!options.args.empty()) {
    bridge_args.emplace_back(Scope::name<&VastLaunchTemplateOptions::args>());
    bridge_args.insert(bridge_args.end(), options.args.begin(), options.args.end());
  }
  const std::string output = run_vast_bridge_command(config, bridge_args, invocation);
  return classify_parse_failure([&] { return parse_vast_create_instance_payload(output); });
}

VastInstanceInfo show_vast_instance(const VastBridgeConfig& config, const int instance_id) {
  return with_local_vast_invocation<VastInstanceInfo>([&](const VastBridgeInvocation& invocation) {
    return show_vast_instance(config, instance_id, invocation);
  });
}

VastInstanceInfo show_vast_instance(const VastBridgeConfig& config, const int instance_id,
                                    const VastBridgeInvocation& invocation) {
  require_vast_api_key(config, "remote Vast instance lookup");
  if (instance_id <= 0) {
    throw std::runtime_error("remote Vast instance lookup requires a positive instance id");
  }
  const std::string output =
      run_vast_bridge_command(config, {"show-instance", std::to_string(instance_id)}, invocation);
  return classify_parse_failure([&] { return parse_vast_instance_payload(output); });
}

std::vector<VastInstanceInfo> show_vast_instances(const VastBridgeConfig& config) {
  return with_local_vast_invocation<std::vector<VastInstanceInfo>>(
      [&](const VastBridgeInvocation& invocation) {
        return show_vast_instances(config, invocation);
      });
}

std::vector<VastInstanceInfo> show_vast_instances(const VastBridgeConfig& config,
                                                  const VastBridgeInvocation& invocation) {
  require_vast_api_key(config, "remote Vast instance listing");
  const std::string output = run_vast_bridge_command(config, {"show-instances"}, invocation);
  return classify_parse_failure([&] { return parse_vast_instances_payload(output); });
}

std::string fetch_vast_instance_logs(const VastBridgeConfig& config, const int instance_id,
                                     const std::optional<std::size_t> tail_lines) {
  return with_local_vast_invocation<std::string>([&](const VastBridgeInvocation& invocation) {
    return fetch_vast_instance_logs(config, instance_id, tail_lines, invocation);
  });
}

std::string fetch_vast_instance_logs(const VastBridgeConfig& config, const int instance_id,
                                     const std::optional<std::size_t> tail_lines,
                                     const VastBridgeInvocation& invocation) {
  require_vast_api_key(config, "remote Vast log retrieval");
  if (instance_id <= 0) {
    throw std::runtime_error("remote Vast log retrieval requires a positive instance id");
  }
  std::vector<std::string> bridge_args{
    "logs",
    std::to_string(instance_id),
  };
  if (tail_lines.has_value()) {
    bridge_args.emplace_back("--tail");
    bridge_args.push_back(std::to_string(*tail_lines));
  }
  const std::string output = run_vast_bridge_command(config, bridge_args, invocation);
  return classify_parse_failure([&] {
    const json parsed = parse_json_payload(output, "Vast logs payload");
    if (!parsed.is_object()) {
      throw std::runtime_error("Vast logs payload must be a JSON object");
    }
    return normalize_log_output(json_string_or_default(parsed, "logs"));
  });
}

/// Pairs a provider lifecycle command with operation and response error contexts.
struct VastInstanceActionSpec {
  /// Description used when reporting an invalid action request.
  std::string_view context;
  /// Bridge subcommand selecting the requested lifecycle change.
  std::string_view command;
  /// Response context used when decoding provider acknowledgement.
  std::string_view payload;
};

/// Bridge command and diagnostics for activating an existing instance.
inline constexpr VastInstanceActionSpec kVastStartInstance{
  "remote Vast instance start", "start-instance", "Vast start-instance payload"};
/// Bridge command and diagnostics for suspending an existing instance.
inline constexpr VastInstanceActionSpec kVastStopInstance{
  "remote Vast instance stop", "stop-instance", "Vast stop-instance payload"};

/// Validate the target and credentials, run the selected command and check its acknowledgement.
void mutate_vast_instance(const VastBridgeConfig& config, const int instance_id,
                          const VastBridgeInvocation& invocation,
                          const VastInstanceActionSpec& action) {
  require_vast_api_key(config, action.context);
  if (instance_id <= 0) {
    throw std::runtime_error(std::string(action.context) + " requires a positive instance id");
  }
  const std::string output = run_vast_bridge_command(
      config, {std::string(action.command), std::to_string(instance_id)}, invocation);
  classify_parse_failure([&] { expect_vast_action_success(output, action.payload); });
}

void start_vast_instance(const VastBridgeConfig& config, const int instance_id,
                         const VastBridgeInvocation& invocation) {
  mutate_vast_instance(config, instance_id, invocation, kVastStartInstance);
}

void stop_vast_instance(const VastBridgeConfig& config, const int instance_id,
                        const VastBridgeInvocation& invocation) {
  mutate_vast_instance(config, instance_id, invocation, kVastStopInstance);
}

std::vector<VastOfferSummary> query_vast_offers(
    const VastQueryConfig& config,
    const std::vector<mmltk::controller::contracts::ProviderGpuFamily>& selected_families) {
  return with_local_vast_invocation<std::vector<VastOfferSummary>>(
      [&](const VastBridgeInvocation& invocation) {
        return query_vast_offers(config, selected_families, invocation);
      });
}

std::vector<VastOfferSummary> query_vast_offers(
    const VastQueryConfig& config,
    const std::vector<mmltk::controller::contracts::ProviderGpuFamily>& selected_families,
    const VastBridgeInvocation& invocation) {
  require_vast_api_key(config, "remote Vast query");
  if (selected_families.empty()) {
    throw std::runtime_error("remote Vast query requires at least one selected GPU family");
  }
  const std::string output = run_vast_bridge_command(
      config,
      {
        "search-offers",
        "--query",
        build_vast_search_query(config.min_gpus),
        "--limit",
        std::to_string(std::max<std::size_t>(32, config.result_limit * 16U)),
        "--order",
        "dlperf_usd-",
      },
      invocation);
  return classify_parse_failure([&] {
    return rank_vast_offers(parse_vast_offer_payload(output), selected_families,
                            config.result_limit, config.min_gpus);
  });
}
}  // namespace mmltk::controller::services
