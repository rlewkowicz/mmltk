#pragma once
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <meta>
#include <ostream>
#include <string>
#include <string_view>
#include "binding_writer.h"
#include "controller/browser/schema/application_schema.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller::browser {
/// Check whether a method returns its owning system's native snapshot type.
template <class System, class Signature>
inline constexpr bool returns_system_snapshot = std::same_as<
    typename Signature::native_result_type,
    typename application_schema_detail::SystemSnapshotDescriptor<System>::native_result_type>;
/// Share a reply case only for systems with multiple snapshot endpoints alongside other reply
/// types.
template <class System>
inline constexpr bool group_snapshot_replies = [] consteval {
  std::size_t snapshots = 0U;
  bool other = false;
  template for (constexpr auto method :
                application_schema_detail::system_methods<System>.endpoints) {
    if constexpr (!application_schema_detail::is_interaction_method<method>()) {
      if constexpr (returns_system_snapshot<System,
                                            application_schema_detail::MethodSignature<method>>)
        ++snapshots;
      else
        other = true;
    }
  }
  return snapshots > 1U && other;
}();

/// Generate typed Rust routing, decoders and per-system projection traits from the composition.
template <class Composition>
void emit_application_outer_routing(ApplicationBindingWriter& writer) {
  /// Source of reflected systems, endpoints and events in declaration order.
  using Schema = ApplicationSchema<Composition>;
  auto& output = writer.output();
  // Accumulate source sections in declaration order. Only the owner-specific
  // event and reply cases need to be joined back to their systems.
  ApplicationBindingSection systems, system_ids, decoded_systems, snapshots, snapshot_kinds,
      snapshot_systems, decoded_snapshots, dispatch_snapshots;
  std::size_t snapshot_count = 0U;
  Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
    /// Resolve the payload type carried by the system's snapshot variant.
    using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
    const auto name = rust_identifier(SystemCell::name, true);
    const auto symbol = "SYSTEM_" + name;
    const auto source = "system " + std::string(SystemCell::name);
    writer.define("module", symbol, source);
    output << "pub const " << symbol << ": u64 = " << SystemCell::stable_id << ";\n";
    systems << "    " << name << ",\n";
    system_ids << "    ApplicationSystem::" << name << " => " << SystemCell::stable_id << ",\n";
    decoded_systems << "    " << SystemCell::stable_id << " => Some(ApplicationSystem::" << name
                    << "),\n";
    writer.define("enum ApplicationSnapshot", name, source);
    snapshots << "    " << name << '(' << rust_type<typename Descriptor::result_type>() << "),\n";
    snapshot_kinds << "    ApplicationSnapshot::" << name << "(_) => " << snapshot_count++ << ",\n";
    snapshot_systems << "    ApplicationSnapshot::" << name << "(_) => ApplicationSystem::" << name
                     << ",\n";
    decoded_snapshots << "    " << SystemCell::stable_id << " => Ok(ApplicationSnapshot::" << name
                      << "(FromApplicationValue::from_application_transport_value(value)?)),\n";
    dispatch_snapshots << "    ApplicationSnapshot::" << name << "(value) => target.project_"
                       << rust_identifier(SystemCell::name, false) << "_snapshot(value),\n";
  });

  /// Collect owner-specific cases while traversing the flat route declarations.
  struct OwnerCases {
    /// Accumulated local variants for the owner and routing family.
    std::string variants;
    /// Snapshot reply cases available for projection into the owning system.
    std::string snapshots;
    /// Remain true until a reply type distinct from this system's snapshot occurs.
    bool all_snapshots = true;
    /// Suppress duplicate local entries for endpoints sharing a snapshot case.
    bool emitted_group = false;
  };

  std::map<std::string, OwnerCases> owner_cases;
  const auto emit_case = [&](std::ostream& cases, const std::string& family,
                             const std::string& owner, const std::string& local,
                             const std::string& type, const std::string& source,
                             bool grouped = false) {
    const auto name = owner + local;
    const auto scoped = owner + family;
    writer.define("enum " + family, name, source);
    cases << "    " << name << '(' << type << "),\n";
    auto& target = owner_cases[scoped];
    if (grouped && target.emitted_group)
      return;
    const std::string_view variant =
        grouped ? std::string_view("Snapshot") : std::string_view(local);
    writer.define("enum " + scoped, variant, source);
    target.variants += "    " + std::string(variant) + "(" +
                       (grouped ? "ApplicationIntentEndpoint, " : "") + type + "),\n";
    if (grouped)
      target.emitted_group = true;
  };
  ApplicationBindingSection endpoints, endpoint_ids, intents, decoded_intents, intent_ids,
      intent_systems, interaction_systems, requests, replies, reply_endpoints, decoded_replies,
      dispatch_replies;
  writer.define("module request", "Intent", "generated application request trait");
  Schema::VisitEndpoints([&]<class Endpoint>() {
    const auto system = Endpoint::system_cell::name;
    const auto owner = rust_identifier(system, true);
    const auto local = rust_identifier(Endpoint::name, true);
    const auto symbol = "ENDPOINT_" + owner + '_' + local;
    const auto source = "endpoint " + std::string(system) + "." + std::string(Endpoint::name);
    const auto name = owner + local;
    writer.define("module", symbol, source);
    writer.define("enum ApplicationEndpoint", name, source);
    output << "pub const " << symbol << ": u64 = " << Endpoint::stable_id << ";\n";
    endpoints << "    " << name << ",\n";
    endpoint_ids << "    ApplicationEndpoint::" << name << " => " << Endpoint::stable_id << ",\n";
    if constexpr (Endpoint::interaction) {
      interaction_systems << "    " << Endpoint::stable_id
                          << " => Some(ApplicationSystem::" << owner << "),\n";
    } else {
      intents << "    " << name << ",\n";
      decoded_intents << "    " << Endpoint::stable_id
                      << " => Some(ApplicationIntentEndpoint::" << name << "),\n";
      intent_ids << "    ApplicationIntentEndpoint::" << name << " => " << Endpoint::stable_id
                 << ",\n";
      intent_systems << "    ApplicationIntentEndpoint::" << name
                     << " => ApplicationSystem::" << owner << ",\n";
      // Bind each one-shot request to its canonical record encoder.
      writer.define("module request", name, source);
      requests << "    pub struct " << name;
      if constexpr (Endpoint::signature::has_request)
        requests << "(pub super::" << rust_type<typename Endpoint::request_type>() << ")";
      requests << ";\n    impl sealed::Sealed for " << name << " {}\n"
               << "    impl Intent for " << name << " {\n"
               << "        const ENDPOINT: super::ApplicationIntentEndpoint = "
                  "super::ApplicationIntentEndpoint::"
               << name << ";\n"
               << "        fn encode(self, correlation: u64) -> super::EncodedApplicationIntent { "
                  "super::"
               << application_encoder_name<Endpoint>() << "(correlation"
               << (Endpoint::signature::has_request ? ", self.0" : "") << ") }\n    }\n";
      /// Declaring system used to classify replies by their native result type.
      using System = typename Endpoint::system_type;
      constexpr bool snapshot = returns_system_snapshot<System, typename Endpoint::signature>;
      constexpr bool grouped = snapshot && group_snapshot_replies<System>;
      emit_case(replies, "ApplicationReply", owner, local,
                rust_type<typename Endpoint::result_type>(), source, grouped);
      auto& cases = owner_cases[owner + "ApplicationReply"];
      if constexpr (!snapshot)
        cases.all_snapshots = false;
      else if constexpr (!grouped)
        cases.snapshots += "    Self::" + local + "(snapshot) => snapshot,\n";
      reply_endpoints << "    ApplicationReply::" << name
                      << "(_) => ApplicationIntentEndpoint::" << name << ",\n";
      decoded_replies << "    " << Endpoint::stable_id << " => Ok(ApplicationReply::" << name
                      << "(FromApplicationValue::from_application_transport_value(value)?)),\n";
      dispatch_replies << "    ApplicationReply::" << name << "(value) => target.project_"
                       << rust_identifier(system, false) << "_reply(correlation, " << owner
                       << "ApplicationReply::";
      if constexpr (grouped)
        dispatch_replies << "Snapshot(ApplicationIntentEndpoint::" << name << ", ";
      else
        dispatch_replies << local << '(';
      dispatch_replies << "value)),\n";
    }
  });
  ApplicationBindingSection events, event_systems, decoded_events, event_deliveries,
      dispatch_events;
  Schema::VisitEvents([&]<class Identity, class Event>(const auto& metadata) {
    const auto system = Identity::system_cell::name;
    const auto owner = rust_identifier(system, true);
    const auto local = rust_identifier(
        mmltk::frameworks::serialization::reflected_schema_type_name<Event>(), true);
    const auto symbol = "EVENT_" + owner + '_' + local;
    const auto source = "event " + std::string(system) + "." + native_source<Event>();
    const auto name = owner + local;
    writer.define("module", symbol, source);
    output << "pub const " << symbol << ": u64 = " << Identity::event_id << ";\n";
    emit_case(events, "ApplicationEvent", owner, local, rust_type<Event>(), source);
    event_systems << "    ApplicationEvent::" << name << "(_) => ApplicationSystem::" << owner
                  << ",\n";
    decoded_events << "    (" << Identity::system_id << ", " << Identity::event_id
                   << ") => Ok(ApplicationEvent::" << name
                   << "(FromApplicationValue::from_application_transport_value(value)?)),\n";
    event_deliveries << "    (" << Identity::system_id << ", " << Identity::event_id
                     << ") => Some(EventDelivery::"
                     << mmltk::frameworks::reflection::enum_name(metadata.delivery) << "),\n";
    dispatch_events << "    ApplicationEvent::" << name << "(value) => target.project_"
                    << rust_identifier(system, false) << "_event(" << owner
                    << "ApplicationEvent::" << local << "(value)),\n";
  });
  for (const std::string_view symbol : {"ApplicationSystem",
                                        "ApplicationEndpoint",
                                        "ApplicationIntentEndpoint",
                                        "EncodedApplicationIntent",
                                        "application_system_stable_id",
                                        "application_system_from_stable_id",
                                        "application_endpoint_stable_id",
                                        "application_intent_endpoint_stable_id",
                                        "decode_application_intent_endpoint",
                                        "application_intent_system",
                                        "application_interaction_system",
                                        "application_reply_endpoint",
                                        "ApplicationSnapshot",
                                        "ApplicationEvent",
                                        "ApplicationReply",
                                        "APPLICATION_SNAPSHOT_COUNT",
                                        "application_snapshot_kind",
                                        "application_snapshot_system",
                                        "application_event_system",
                                        "application_snapshots_unique",
                                        "application_bootstrap_complete",
                                        "decode_application_snapshot",
                                        "decode_application_event",
                                        "application_event_delivery",
                                        "decode_application_reply",
                                        "dispatch_application_snapshot",
                                        "dispatch_application_event",
                                        "dispatch_application_reply",
                                        "ApplicationProjection",
                                        "request"}) {
    writer.define("module", symbol, "generated application outer routing");
  }
  output
      << "\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum ApplicationSystem {\n"
      << systems.view()
      << "}\npub const fn application_system_stable_id(system: ApplicationSystem) -> u64 { match "
         "system {\n"
      << system_ids.view()
      << "} }\npub const fn application_system_from_stable_id(stable_id: u64) -> "
         "Option<ApplicationSystem> { match stable_id {\n"
      << decoded_systems.view()
      << "    _ => None, } }\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum "
         "ApplicationEndpoint {\n"
      << endpoints.view()
      << "}\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum ApplicationIntentEndpoint {\n"
      << intents.view()
      << "}\npub const fn application_endpoint_stable_id(endpoint: ApplicationEndpoint) -> u64 { "
         "match endpoint {\n"
      << endpoint_ids.view()
      << "} }\npub const fn decode_application_intent_endpoint(stable_id: u64) -> "
         "Option<ApplicationIntentEndpoint> { match stable_id {\n"
      << decoded_intents.view()
      << "    _ => None, } }\npub const fn application_intent_endpoint_stable_id(endpoint: "
         "ApplicationIntentEndpoint) -> u64 { match endpoint {\n"
      << intent_ids.view()
      << "} }\npub const fn application_intent_system(endpoint: ApplicationIntentEndpoint) -> "
         "ApplicationSystem { match endpoint {\n"
      << intent_systems.view()
      << "} }\npub const fn application_interaction_system(stable_id: u64) -> "
         "Option<ApplicationSystem> { match stable_id {\n"
      << interaction_systems.view()
      << "    _ => None, } }\n#[derive(Debug, Clone, PartialEq)]\npub struct "
         "EncodedApplicationIntent { pub endpoint: ApplicationIntentEndpoint, pub record: Intent "
         "}\n"
         "pub mod request {\n"
         "    mod sealed { pub trait Sealed {} }\n"
         "    pub trait Intent: sealed::Sealed {\n"
         "        const ENDPOINT: super::ApplicationIntentEndpoint;\n"
         "        fn encode(self, correlation: u64) -> super::EncodedApplicationIntent;\n"
         "    }\n"
      << requests.view()
      << "}\n\n#[derive(Debug, Clone, PartialEq)]\npub enum ApplicationSnapshot {\n"
      << snapshots.view() << "}\npub const APPLICATION_SNAPSHOT_COUNT: usize = " << snapshot_count
      << ";\npub const fn application_snapshot_kind(value: &ApplicationSnapshot) -> usize { match "
         "value {\n"
      << snapshot_kinds.view()
      << "} }\npub const fn application_snapshot_system(value: &ApplicationSnapshot) -> "
         "ApplicationSystem { match value {\n"
      << snapshot_systems.view()
      << "} }\npub fn application_snapshots_unique(values: &[ApplicationSnapshot]) -> bool {\n"
         "    let mut seen = [false; APPLICATION_SNAPSHOT_COUNT];\n"
         "    for value in values { let kind = application_snapshot_kind(value); if "
         "std::mem::replace(&mut seen[kind], true) { return false; } }\n"
         "    true\n}\npub fn application_bootstrap_complete(values: &[ApplicationSnapshot]) -> "
         "bool {\n"
         "    values.len() == APPLICATION_SNAPSHOT_COUNT && application_snapshots_unique(values)\n"
         "}\n#[derive(Debug, Clone, PartialEq)]\npub enum ApplicationEvent {\n"
      << events.view()
      << "}\npub const fn application_event_system(value: &ApplicationEvent) -> ApplicationSystem "
         "{ match value {\n"
      << event_systems.view()
      << "} }\n#[derive(Debug, Clone, PartialEq)]\npub enum ApplicationReply {\n"
      << replies.view()
      << "}\npub const fn application_reply_endpoint(reply: &ApplicationReply) -> "
         "ApplicationIntentEndpoint { match reply {\n"
      << reply_endpoints.view()
      << "} }\n\npub fn decode_application_snapshot(system_id: u64, value: Value) -> "
         "Result<ApplicationSnapshot, String> { match system_id {\n"
      << decoded_snapshots.view()
      << "    _ => Err(\"unknown application snapshot\".into()), } }\n"
         "pub fn decode_application_event(system_id: u64, event_id: u64, value: Value) -> "
         "Result<ApplicationEvent, String> { match (system_id, event_id) {\n"
      << decoded_events.view()
      << "    _ => Err(\"unknown application event\".into()), } }\n"
         "pub fn application_event_delivery(system_id: u64, event_id: u64) -> "
         "Option<EventDelivery> { match (system_id, event_id) {\n"
      << event_deliveries.view()
      << "    _ => None, } }\npub fn decode_application_reply(endpoint_id: u64, value: Value) -> "
         "Result<ApplicationReply, String> { match endpoint_id {\n"
      << decoded_replies.view() << "    _ => Err(\"unknown application reply\".into()), } }\n\n";
  ApplicationBindingSection traits;
  Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
    /// Resolve the snapshot type required by the owner's generated projection trait.
    using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
    const auto owner = rust_identifier(SystemCell::name, true);
    const auto method = rust_identifier(SystemCell::name, false);
    const auto trait = owner + "ApplicationProjection";
    const auto source = "system " + std::string(SystemCell::name) + " static projection";
    for (const auto& type : {owner + "ApplicationEvent", owner + "ApplicationReply"}) {
      writer.define("module", type, source);
      const auto& cases = owner_cases[type];
      output << "pub enum " << type << " {\n" << cases.variants << "}\n";
      if (cases.all_snapshots && !cases.snapshots.empty()) {
        writer.define("impl " + type, "into_snapshot", source);
        output << "impl " << type << " { pub fn into_snapshot(self) -> "
               << rust_type<typename Descriptor::result_type>() << " { match self {\n"
               << cases.snapshots << "} } }\n";
      }
    }
    writer.define("module", trait, source);
    output << "pub trait " << trait << "<Error> {\n"
           << "    fn project_" << method
           << "_snapshot(&mut self, value: " << rust_type<typename Descriptor::result_type>()
           << ") -> Result<(), Error>;\n"
           << "    fn project_" << method << "_event(&mut self, event: " << owner
           << "ApplicationEvent) -> Result<(), Error>;\n"
           << "    fn project_" << method << "_reply(&mut self, correlation: u64, reply: " << owner
           << "ApplicationReply) -> Result<(), Error>;\n"
           << "}\n";
    if (!traits.view().empty())
      traits << " + ";
    traits << trait << "<Error>";
  });
  output << "pub trait ApplicationProjection<Error>: " << traits.view()
         << " {}\nimpl<T, Error> ApplicationProjection<Error> for T where T: " << traits.view()
         << " {}\npub fn dispatch_application_snapshot<T, Error>(target: &mut T, snapshot: "
            "ApplicationSnapshot) -> Result<(), Error> where T: ApplicationProjection<Error> { "
            "match snapshot {\n"
         << dispatch_snapshots.view()
         << "} }\npub fn dispatch_application_event<T, Error>(target: &mut T, event: "
            "ApplicationEvent) -> Result<(), Error> where T: ApplicationProjection<Error> { match "
            "event {\n"
         << dispatch_events.view()
         << "} }\npub fn dispatch_application_reply<T, Error>(target: &mut T, correlation: u64, "
            "reply: ApplicationReply) -> Result<(), Error> where T: ApplicationProjection<Error> { "
            "match reply {\n"
         << dispatch_replies.view() << "} }\n";
}
}  // namespace mmltk::controller::browser
