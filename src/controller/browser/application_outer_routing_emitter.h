#pragma once
#include <concepts>
#include <cstddef>
#include <map>
#include <meta>
#include <ostream>
#include <string>
#include <string_view>
#include "src/controller/browser/application_schema.h"
namespace mmltk::controller::browser {
template <class Writer>
concept ApplicationOuterRoutingWriter = requires(Writer& writer, std::string_view text) {
 { writer.output() } -> std::same_as<std::ostream&>;
 writer.reserve(text, text, text);
 { writer.identifier(text, true) } -> std::same_as<std::string>;
 { writer.template rust_type<void>() } -> std::same_as<std::string>;
 { writer.template native_source<void>() } -> std::same_as<std::string>;
};
template <class Endpoint, ApplicationOuterRoutingWriter Writer>
[[nodiscard]] std::string application_encoder_name(Writer& writer) {
 return "encode_" + writer.identifier(Endpoint::system_cell::name, false) + "_" + writer.identifier(Endpoint::name, false);
}
template <class Composition, ApplicationOuterRoutingWriter Writer>
void emit_application_outer_routing(Writer& writer) {
 using Schema = ApplicationSchema<Composition>;
 auto& output = writer.output();
 const auto variant = [&writer](const std::string_view system, const std::string_view member = {}) {
  auto value = writer.identifier(system, true);
  if (!member.empty()) value += writer.identifier(member, true);
  return value;
 };
 const auto system_trait = [&writer](const std::string_view system) { return writer.identifier(system, true) + "ApplicationProjection"; };
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
  const auto symbol = "SYSTEM_" + writer.identifier(SystemCell::name, true);
  writer.reserve("module", symbol, "system " + std::string(SystemCell::name));
  output << "pub const " << symbol << ": u64 = " << SystemCell::stable_id << ";\n";
 });
 Schema::VisitEndpoints([&]<class Endpoint>() {
  const auto symbol = "ENDPOINT_" + writer.identifier(Endpoint::system_cell::name, true) + '_' + writer.identifier(Endpoint::name, true);
  writer.reserve("module", symbol, "endpoint " + std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name));
  output << "pub const " << symbol << ": u64 = " << Endpoint::stable_id << ";\n";
 });
 Schema::VisitEvents([&]<class Identity, class Event>(const auto&) {
  const auto event_name = mmltk::frameworks::serialization::reflected_schema_type_name<Event>();
  const auto symbol = "EVENT_" + writer.identifier(Identity::system_cell::name, true) + '_' + writer.identifier(event_name, true);
  writer.reserve("module", symbol, "event " + std::string(Identity::system_cell::name) + "." + writer.template native_source<Event>());
  output << "pub const " << symbol << ": u64 = " << Identity::event_id << ";\n";
 });
 for (const std::string_view symbol :
  {"ApplicationSystem", "ApplicationEndpoint", "ApplicationIntentEndpoint", "EncodedApplicationIntent", "application_system_stable_id", "application_system_from_stable_id",
   "application_endpoint_stable_id", "application_intent_endpoint_stable_id", "decode_application_intent_endpoint", "application_intent_system", "application_interaction_system",
   "application_reply_endpoint", "ApplicationSnapshot", "ApplicationEvent", "ApplicationReply", "APPLICATION_SNAPSHOT_COUNT", "application_snapshot_kind", "application_snapshot_system",
   "application_event_system", "application_bootstrap_complete", "decode_application_snapshot", "decode_application_event", "application_event_delivery", "decode_application_reply",
   "dispatch_application_snapshot", "dispatch_application_event", "dispatch_application_reply", "ApplicationProjection", "request"}) {
  writer.reserve("module", symbol, "generated application outer routing");
 }
 output << "\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum ApplicationSystem {\n";
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() { output << "    " << variant(SystemCell::name) << ",\n"; });
 output << "}\npub const fn application_system_stable_id(system: ApplicationSystem) -> u64 { match system {\n";
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() { output << "    ApplicationSystem::" << variant(SystemCell::name) << " => " << SystemCell::stable_id << ",\n"; });
 output << "} }\npub const fn application_system_from_stable_id(stable_id: u64) -> Option<ApplicationSystem> { "
           "match stable_id {\n";
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() { output << "    " << SystemCell::stable_id << " => Some(ApplicationSystem::" << variant(SystemCell::name) << "),\n"; });
 output << "    _ => None, } }\n"
           "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum ApplicationEndpoint {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() { output << "    " << variant(Endpoint::system_cell::name, Endpoint::name) << ",\n"; });
 output << "}\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum ApplicationIntentEndpoint {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction) output << "    " << variant(Endpoint::system_cell::name, Endpoint::name) << ",\n";
 });
 output << "}\npub const fn application_endpoint_stable_id(endpoint: ApplicationEndpoint) -> u64 { match endpoint {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() { output << "    ApplicationEndpoint::" << variant(Endpoint::system_cell::name, Endpoint::name) << " => " << Endpoint::stable_id << ",\n"; });
 output << "} }\npub const fn decode_application_intent_endpoint(stable_id: u64) "
           "-> Option<ApplicationIntentEndpoint> { match stable_id {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction) output << "    " << Endpoint::stable_id << " => Some(ApplicationIntentEndpoint::" << variant(Endpoint::system_cell::name, Endpoint::name) << "),\n";
 });
 output << "    _ => None, } }\npub const fn application_intent_endpoint_stable_id("
           "endpoint: ApplicationIntentEndpoint) -> u64 { match endpoint {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction) output << "    ApplicationIntentEndpoint::" << variant(Endpoint::system_cell::name, Endpoint::name) << " => " << Endpoint::stable_id << ",\n";
 });
 output << "} }\npub const fn application_intent_system(endpoint: ApplicationIntentEndpoint) "
           "-> ApplicationSystem { match endpoint {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction)
   output << "    ApplicationIntentEndpoint::" << variant(Endpoint::system_cell::name, Endpoint::name) << " => ApplicationSystem::" << variant(Endpoint::system_cell::name) << ",\n";
 });
 output << "} }\npub const fn application_interaction_system(stable_id: u64) -> Option<ApplicationSystem> { match stable_id {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (Endpoint::interaction) output << "    " << Endpoint::stable_id << " => Some(ApplicationSystem::" << variant(Endpoint::system_cell::name) << "),\n";
 });
 output << "    _ => None, } }\n#[derive(Debug, Clone, PartialEq)]\npub struct EncodedApplicationIntent { "
           "pub endpoint: ApplicationIntentEndpoint, pub record: Intent }\n";
 // Keep each request as small as its payload. Only these generated operations
 // can bind an endpoint to a one-shot call to its canonical record encoder.
 output << "pub mod request {\n"
           "    mod sealed { pub trait Sealed {} }\n"
           "    pub trait Intent: sealed::Sealed {\n"
           "        const ENDPOINT: super::ApplicationIntentEndpoint;\n"
           "        fn encode(self, correlation: u64) -> super::EncodedApplicationIntent;\n"
           "    }\n";
 writer.reserve("module request", "Intent", "generated application request trait");
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction) {
   const auto name = variant(Endpoint::system_cell::name, Endpoint::name);
   writer.reserve("module request", name, "endpoint " + std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name));
   output << "    pub struct " << name;
   if constexpr (Endpoint::signature::has_request) output << "(pub super::" << writer.template rust_type<typename Endpoint::request_type>() << ")";
   output << ";\n    impl sealed::Sealed for " << name << " {}\n"
          << "    impl Intent for " << name << " {\n"
          << "        const ENDPOINT: super::ApplicationIntentEndpoint = super::ApplicationIntentEndpoint::" << name << ";\n"
          << "        fn encode(self, correlation: u64) -> super::EncodedApplicationIntent { super::" << application_encoder_name<Endpoint>(writer) << "(correlation"
          << (Endpoint::signature::has_request ? ", self.0" : "") << ") }\n    }\n";
  }
 });
 output << "}\n";
 output << "\n#[derive(Debug, Clone, PartialEq)]\npub enum ApplicationSnapshot {\n";
 std::size_t snapshot_count = 0U;
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
  using Signature = SystemMethodSignature<decltype(&[:Snapshot:])>;
  const auto name = variant(SystemCell::name);
  writer.reserve("enum ApplicationSnapshot", name, "system " + std::string(SystemCell::name));
  output << "    " << name << '(' << writer.template rust_type<typename Signature::result_type>() << "),\n";
  ++snapshot_count;
 });
 output << "}\npub const APPLICATION_SNAPSHOT_COUNT: usize = " << snapshot_count << ";\npub const fn application_snapshot_kind(value: &ApplicationSnapshot) -> usize { match value {\n";
 std::size_t snapshot_kind = 0U;
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() { output << "    ApplicationSnapshot::" << variant(SystemCell::name) << "(_) => " << snapshot_kind++ << ",\n"; });
 output << "} }\npub const fn application_snapshot_system(value: &ApplicationSnapshot) -> ApplicationSystem { "
           "match value {\n";
 Schema::VisitSystems(
  [&]<class SystemCell, std::meta::info Snapshot>() { output << "    ApplicationSnapshot::" << variant(SystemCell::name) << "(_) => ApplicationSystem::" << variant(SystemCell::name) << ",\n"; });
 output << "} }\npub fn application_bootstrap_complete(values: &[ApplicationSnapshot]) -> bool {\n"
           "    if values.len() != APPLICATION_SNAPSHOT_COUNT { return false; }\n"
           "    let mut seen = [false; APPLICATION_SNAPSHOT_COUNT];\n"
           "    for value in values { let kind = application_snapshot_kind(value); "
           "if std::mem::replace(&mut seen[kind], true) { return false; } }\n"
           "    seen.into_iter().all(|present| present)\n"
           "}\n#[derive(Debug, Clone, PartialEq)]\npub enum ApplicationEvent {\n";
 // Derive the outer wire case and the owner's exhaustive cases together.
 // Group only emitted source text, without a second schema or per-system scans.
 std::map<std::string, std::string> owner_cases;
 const auto emit_case = [&](const std::string_view family, const std::string_view system, const std::string_view member, const std::string& type, const std::string& source) {
  const auto scope = "enum " + std::string(family);
  const auto name = variant(system, member);
  const auto owner = variant(system) + std::string(family);
  const auto local = writer.identifier(member, true);
  writer.reserve(scope, name, source);
  writer.reserve("enum " + owner, local, source);
  output << "    " << name << '(' << type << "),\n";
  owner_cases[owner] += "    " + local + "(" + type + "),\n";
 };
 Schema::VisitEvents([&]<class Identity, class Event>(const auto&) {
  emit_case("ApplicationEvent", Identity::system_cell::name, mmltk::frameworks::serialization::reflected_schema_type_name<Event>(), writer.template rust_type<Event>(),
   "event " + std::string(Identity::system_cell::name) + "." + writer.template native_source<Event>());
 });
 output << "}\npub const fn application_event_system(value: &ApplicationEvent) -> ApplicationSystem { "
           "match value {\n";
 Schema::VisitEvents([&]<class Identity, class Event>(const auto&) {
  output << "    ApplicationEvent::" << variant(Identity::system_cell::name, mmltk::frameworks::serialization::reflected_schema_type_name<Event>())
         << "(_) => ApplicationSystem::" << variant(Identity::system_cell::name) << ",\n";
 });
 output << "} }\n#[derive(Debug, Clone, PartialEq)]\npub enum ApplicationReply {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction) {
   emit_case("ApplicationReply", Endpoint::system_cell::name, Endpoint::name, writer.template rust_type<typename Endpoint::result_type>(),
    "endpoint " + std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name));
  }
 });
 output << "}\npub const fn application_reply_endpoint(reply: &ApplicationReply) -> ApplicationIntentEndpoint { "
           "match reply {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction)
   output << "    ApplicationReply::" << variant(Endpoint::system_cell::name, Endpoint::name) << "(_) => ApplicationIntentEndpoint::" << variant(Endpoint::system_cell::name, Endpoint::name) << ",\n";
 });
 output << "} }\n\npub fn decode_application_snapshot(system_id: u64, value: Value) "
           "-> Result<ApplicationSnapshot, String> { match system_id {\n";
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
  output << "    " << SystemCell::stable_id << " => Ok(ApplicationSnapshot::" << variant(SystemCell::name) << "(FromApplicationValue::from_application_transport_value(value)?)),\n";
 });
 output << "    _ => Err(\"unknown application snapshot\".into()), } }\n"
           "pub fn decode_application_event(system_id: u64, event_id: u64, value: Value) "
           "-> Result<ApplicationEvent, String> { match (system_id, event_id) {\n";
 Schema::VisitEvents([&]<class Identity, class Event>(const auto&) {
  output << "    (" << Identity::system_id << ", " << Identity::event_id
         << ") => Ok(ApplicationEvent::" << variant(Identity::system_cell::name, mmltk::frameworks::serialization::reflected_schema_type_name<Event>())
         << "(FromApplicationValue::from_application_transport_value(value)?)),\n";
 });
 output << "    _ => Err(\"unknown application event\".into()), } }\n"
           "pub fn application_event_delivery(system_id: u64, event_id: u64) -> Option<EventDelivery> { "
           "match (system_id, event_id) {\n";
 Schema::VisitEvents([&]<class Identity, class Event>(const mmltk::controller::contracts::reflection::Event metadata) {
  output << "    (" << Identity::system_id << ", " << Identity::event_id << ") => Some(EventDelivery::" << mmltk::frameworks::reflection::enum_name(metadata.delivery) << "),\n";
 });
 output << "    _ => None, } }\npub fn decode_application_reply(endpoint_id: u64, value: Value) "
           "-> Result<ApplicationReply, String> { match endpoint_id {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction)
   output << "    " << Endpoint::stable_id << " => Ok(ApplicationReply::" << variant(Endpoint::system_cell::name, Endpoint::name)
          << "(FromApplicationValue::from_application_transport_value(value)?)),\n";
 });
 output << "    _ => Err(\"unknown application reply\".into()), } }\n\n";
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
  using Signature = SystemMethodSignature<decltype(&[:Snapshot:])>;
  const auto trait = system_trait(SystemCell::name);
  const auto owner = variant(SystemCell::name);
  for (const auto& type : {owner + "ApplicationEvent", owner + "ApplicationReply"}) {
   writer.reserve("module", type, "system " + std::string(SystemCell::name) + " static projection");
   output << "pub enum " << type << " {\n" << owner_cases[type] << "}\n";
  }
  writer.reserve("module", trait, "system " + std::string(SystemCell::name) + " static projection");
  output << "pub trait " << trait << "<Error> {\n"
         << "    fn project_" << writer.identifier(SystemCell::name, false) << "_snapshot(&mut self, value: " << writer.template rust_type<typename Signature::result_type>()
         << ") -> Result<(), Error>;\n"
         << "    fn project_" << writer.identifier(SystemCell::name, false) << "_event(&mut self, event: " << owner << "ApplicationEvent);\n"
         << "    fn project_" << writer.identifier(SystemCell::name, false) << "_reply(&mut self, correlation: u64, reply: " << owner << "ApplicationReply);\n"
         << "}\n";
 });
 output << "pub trait ApplicationProjection<Error>: ";
 bool first = true;
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
  if (!first) output << " + ";
  first = false;
  output << system_trait(SystemCell::name) << "<Error>";
 });
 output << " {}\nimpl<T, Error> ApplicationProjection<Error> for T where T: ";
 first = true;
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
  if (!first) output << " + ";
  first = false;
  output << system_trait(SystemCell::name) << "<Error>";
 });
 output << " {}\npub fn dispatch_application_snapshot<T, Error>(target: &mut T, snapshot: ApplicationSnapshot) "
           "-> Result<(), Error> where T: ApplicationProjection<Error> { match snapshot {\n";
 Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
  output << "    ApplicationSnapshot::" << variant(SystemCell::name) << "(value) => target.project_" << writer.identifier(SystemCell::name, false) << "_snapshot(value),\n";
 });
 output << "} }\npub fn dispatch_application_event<T, Error>(target: &mut T, event: ApplicationEvent) "
           "where T: ApplicationProjection<Error> { match event {\n";
 Schema::VisitEvents([&]<class Identity, class Event>(const auto&) {
  const auto system = Identity::system_cell::name;
  const auto event = mmltk::frameworks::serialization::reflected_schema_type_name<Event>();
  output << "    ApplicationEvent::" << variant(system, event) << "(value) => target.project_" << writer.identifier(system, false) << "_event(" << variant(system)
         << "ApplicationEvent::" << writer.identifier(event, true) << "(value)),\n";
 });
 output << "} }\npub fn dispatch_application_reply<T, Error>(target: &mut T, correlation: u64, "
           "reply: ApplicationReply) where T: ApplicationProjection<Error> { match reply {\n";
 Schema::VisitEndpoints([&]<class Endpoint>() {
  if constexpr (!Endpoint::interaction) {
   const auto system = Endpoint::system_cell::name;
   output << "    ApplicationReply::" << variant(system, Endpoint::name) << "(value) => target.project_" << writer.identifier(system, false) << "_reply(correlation, " << variant(system)
          << "ApplicationReply::" << writer.identifier(Endpoint::name, true) << "(value)),\n";
  }
 });
 output << "} }\n";
}
}  // namespace mmltk::controller::browser
