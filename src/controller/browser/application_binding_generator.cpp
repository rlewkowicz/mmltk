#include "src/backend/data/loading/data_loading_options.h"
#include "src/backend/imaging/image_assist_settings.h"
#include "src/backend/media/live/live_capture_geometry.h"
#include "src/backend/media/live/live_detection_policy.h"
#include "src/backend/models/rfdetr/contract/training_metrics.h"
#include "src/backend/media/capture/capture_selection.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/contracts/application_systems.h"
#include "src/controller/contracts/model.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/contracts/workflows.h"
#include "src/controller/subsystems/live/live_system.h"
#include "src/controller/subsystems/annotation/annotation_system.h"
#include "src/controller/contracts/workflow_output.h"
#include "src/controller/contracts/source_selection.h"
#include "src/controller/contracts/workspace_input.h"
#include "src/controller/browser/application_outer_routing_emitter.h"
#include "src/controller/browser/application_visual_projection_emitter.h"
#include "src/controller/browser/application_schema.h"
#include "src/controller/browser/application_settings_access_emitter.h"
#include "src/controller/browser/application_workspace_abi_emitter.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unistd.h>
#include <vector>
#include "src/frameworks/serialization/serialization.h"
namespace {
using mmltk::controller::ApplicationSystems;
namespace schema = mmltk::controller::browser::application_schema_detail;
namespace reflect = ::mmltk::frameworks::reflection;
[[nodiscard]] std::string browser_protocol_marker() { return "MMLTK_HOST_API_PROTOCOL_" + std::to_string(mmltk::controller::browser::kBrowserProtocolVersion); }
void emit_rust_value(std::ostream& output, const mmltk::controller::browser::wire::Value& value) {
 using Value = mmltk::controller::browser::wire::Value;
 std::visit([&]<class Storage>(const Storage& storage) {
  using Type = std::remove_cvref_t<Storage>;
  if constexpr (std::same_as<Type, std::monostate>) {
   output << "Value::Null";
  } else if constexpr (std::same_as<Type, bool>) {
   output << (storage ? "Value::Bool(true)" : "Value::Bool(false)");
  } else if constexpr (std::same_as<Type, std::int64_t>) {
   output << "Value::Signed(" << storage << ')';
  } else if constexpr (std::same_as<Type, std::uint64_t>) {
   output << "Value::Unsigned(" << storage << ')';
  } else if constexpr (std::same_as<Type, double>) {
   output << "Value::Float(" << std::showpoint << storage << std::noshowpoint << ')';
  } else if constexpr (std::same_as<Type, std::string>) {
   output << "Value::Text(" << std::quoted(storage) << ".into())";
  } else if constexpr (std::same_as<Type, Value::Bytes>) {
   output << "Value::Bytes(vec![";
   for (const std::byte byte : storage) output << static_cast<unsigned int>(std::to_integer<std::uint8_t>(byte)) << ',';
   output << "])";
  } else if constexpr (std::same_as<Type, Value::Array>) {
   output << "Value::Array(vec![";
   for (const auto& item : storage) {
    emit_rust_value(output, item);
    output << ',';
   }
   output << "])";
  } else {
   output << "Value::Object(vec![";
   for (const auto& [name, item] : storage) {
    output << '(' << std::quoted(name) << ".into(),";
    emit_rust_value(output, item);
    output << "),";
   }
   output << "])";
  }
 }, value.storage);
}
[[nodiscard]] std::string rust_identifier(std::string_view source, const bool upper) {
 if (const auto separator = source.rfind("::"); separator != std::string_view::npos) source.remove_prefix(separator + 2U);
 std::string result;
 bool capitalize = upper;
 for (const unsigned char byte : source) {
  if (!std::isalnum(byte)) {
   capitalize = upper;
   continue;
  }
  char character = static_cast<char>(byte);
  if (capitalize) character = static_cast<char>(std::toupper(byte));
  result.push_back(character);
  capitalize = false;
 }
 if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front()))) result.insert(result.begin(), '_');
 static constexpr std::array keywords{
  "as",
  "async",
  "await",
  "become",
  "box",
  "break",
  "const",
  "continue",
  "crate",
  "do",
  "dyn",
  "else",
  "enum",
  "extern",
  "false",
  "final",
  "fn",
  "for",
  "gen",
  "if",
  "impl",
  "in",
  "let",
  "loop",
  "macro",
  "match",
  "mod",
  "move",
  "mut",
  "override",
  "priv",
  "pub",
  "ref",
  "return",
  "self",
  "Self",
  "static",
  "struct",
  "super",
  "trait",
  "true",
  "try",
  "type",
  "typeof",
  "unsafe",
  "unsized",
  "use",
  "virtual",
  "where",
  "while",
  "yield",
 };
 if (std::ranges::find(keywords, result) != keywords.end()) result.push_back('_');
 return result;
}
[[nodiscard]] std::string rust_relation_identifier(std::string_view source) {
 auto result = rust_identifier(source, false);
 std::ranges::transform(result, result.begin(), [](unsigned char byte) { return static_cast<char>(std::tolower(byte)); });
 return result;
}
// CLEANUP-IGNORE: Constant and type identifiers share only namespace stripping; casing and keyword policies are distinct.
[[nodiscard]] std::string rust_constant_identifier(std::string_view source) {
 if (const auto separator = source.rfind("::"); separator != std::string_view::npos) source.remove_prefix(separator + 2U);
 std::string result;
 for (std::size_t index = 0U; index < source.size(); ++index) {
  const unsigned char byte = source[index];
  if (!std::isalnum(byte)) {
   if (!result.empty() && result.back() != '_') result.push_back('_');
   continue;
  }
  if (std::isupper(byte) && !result.empty() && result.back() != '_' && index != 0U && std::islower(static_cast<unsigned char>(source[index - 1U]))) result.push_back('_');
  result.push_back(static_cast<char>(std::toupper(byte)));
 }
 if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front()))) result.insert(result.begin(), '_');
 return result;
}
void emit_rust_field_access(std::ostream& output, std::string_view path, bool leading_dot = true) {
 while (!path.empty()) {
  const std::size_t separator = path.find('.');
  if (leading_dot) output << '.';
  leading_dot = true;
  output << rust_identifier(path.substr(0U, separator), false);
  if (separator == std::string_view::npos) return;
  path.remove_prefix(separator + 1U);
 }
}
class ProjectedSymbolRegistry final {
public:
 bool Reserve(const std::string_view name_space, const std::string_view symbol, const std::string_view source) {
  const std::string key = std::string(name_space) + '\n' + std::string(symbol);
  const auto [entry, inserted] = symbols_.emplace(key, std::string(source));
  if (inserted) return true;
  if (entry->second == source) return false;
  throw std::logic_error("Rust symbol collision in " + std::string(name_space) + " for `" + std::string(symbol) + "` between `" + entry->second + "` and `" + std::string(source) + "`");
 }

private:
 std::map<std::string, std::string> symbols_;
};
template <class Type>
concept NamedVariant = requires(Type value) {
 typename Type::variant_type;
 value.value;
} && schema::Variant<typename Type::variant_type>::value && std::same_as<std::remove_cvref_t<decltype(std::declval<Type>().value)>, typename Type::variant_type>;
template <class Value>
[[nodiscard]] std::string rust_type() {
 using Type = std::remove_cvref_t<Value>;
 static_assert(schema::runtime_boundary_projectable<Type>() || schema::catalog_boundary_projectable<Type>(), "Rust spelling requested for a type outside the canonical application schema categories");
 if constexpr (std::same_as<Type, void>)
  return "()";
 else if constexpr (std::same_as<Type, bool>)
  return "bool";
 else if constexpr (std::same_as<Type, float>)
  return "f32";
 else if constexpr (std::same_as<Type, double>)
  return "f64";
 else if constexpr (std::same_as<Type, std::string> || std::same_as<Type, std::filesystem::path>)
  return "String";
 else if constexpr (std::same_as<Type, std::string_view>)
  return "Cow<'static, str>";
 else if constexpr (std::same_as<Type, std::byte> || std::same_as<Type, std::uint8_t>)
  return "u8";
 else if constexpr (std::same_as<Type, std::uint16_t>)
  return "u16";
 else if constexpr (std::same_as<Type, std::uint32_t>)
  return "u32";
 else if constexpr (std::same_as<Type, std::uint64_t>)
  return "u64";
 else if constexpr (std::same_as<Type, std::int8_t> || std::same_as<Type, char>)
  return "i8";
 else if constexpr (std::same_as<Type, std::int16_t>)
  return "i16";
 else if constexpr (std::same_as<Type, std::int32_t>)
  return "i32";
 else if constexpr (std::same_as<Type, std::int64_t>)
  return "i64";
 else if constexpr (std::same_as<Type, mmltk::controller::browser::wire::Value> || std::same_as<Type, mmltk::frameworks::serialization::wire::FlatValue>)
  return "Value";
 else if constexpr (schema::Optional<Type>::value)
  return "Option<" + rust_type<typename schema::Optional<Type>::value_type>() + ">";
 else if constexpr (schema::ByteSequence<Type>::value) {
  if constexpr (schema::ByteSequence<Type>::extent == 0U)
   return "crate::application_codec::ByteBuffer";
  else
   return "crate::application_codec::ByteArray<" + std::to_string(schema::ByteSequence<Type>::extent) + ">";
 } else if constexpr (schema::Sequence<Type>::value) {
  using Element = typename schema::Sequence<Type>::value_type;
  if constexpr (schema::Sequence<Type>::extent != 0U && requires { std::tuple_size<Type>::value; })
   return "[" + rust_type<Element>() + "; " + std::to_string(schema::Sequence<Type>::extent) + "]";
  else
   return "Vec<" + rust_type<Element>() + ">";
 } else if constexpr (NamedVariant<Type>) {
  return rust_identifier(mmltk::frameworks::serialization::reflected_schema_type_name<Type>(), true);
 } else if constexpr (schema::Variant<Type>::value) {
  std::string result;
  schema::Variant<Type>::Visit([&]<class Alternative>() {
   if (!result.empty()) result += "Or";
   result += rust_type<Alternative>();
  });
  return result + "Variant";
 } else
  return rust_identifier(mmltk::frameworks::serialization::reflected_schema_type_name<Type>(), true);
}
class BindingOuterRoutingWriter final {
public:
 BindingOuterRoutingWriter(std::ostream& output, ProjectedSymbolRegistry& symbols) : output_(output), symbols_(symbols) {}
 [[nodiscard]] std::ostream& output() const noexcept { return output_; }
 void reserve(const std::string_view name_space, const std::string_view symbol, const std::string_view source) { symbols_.Reserve(name_space, symbol, source); }
 [[nodiscard]] std::string identifier(const std::string_view source, const bool upper) const { return rust_identifier(source, upper); }
 template <class Type>
 [[nodiscard]] std::string rust_type() const {
  return ::rust_type<Type>();
 }
 template <class Type>
 [[nodiscard]] std::string native_source() const {
  return std::string(std::meta::display_string_of(^^Type));
 }

private:
 std::ostream& output_;
 ProjectedSymbolRegistry& symbols_;
};
void emit_rust_float_literal(std::ostream& output, const long double value) {
 const double projected = static_cast<double>(value);
 if (!std::isfinite(projected)) throw std::logic_error("generated Rust floating constraint must be finite");
 const std::ios_base::fmtflags prior_flags = output.flags();
 const std::streamsize prior_precision = output.precision();
 output << std::setprecision(std::numeric_limits<double>::max_digits10) << std::showpoint << projected << std::noshowpoint;
 output.flags(prior_flags);
 output.precision(prior_precision);
}
template <class Value>
void emit_catalog_value(std::ostream& output, const Value& value) {
 using Type = std::remove_cvref_t<Value>;
 static_assert(schema::catalog_boundary_projectable<Type>(), "catalog value is outside the canonical static catalog category");
 if constexpr (std::same_as<Type, bool>) {
  output << (value ? "true" : "false");
 } else if constexpr (std::is_enum_v<Type>) {
  output << rust_type<Type>() << "::" << rust_identifier(reflect::enum_name(value), true);
 } else if constexpr (std::same_as<Type, std::string_view>) {
  output << "Cow::Borrowed(" << std::quoted(value) << ')';
 } else if constexpr (std::is_floating_point_v<Type>) {
  emit_rust_float_literal(output, value);
  if constexpr (std::same_as<Type, float>) output << "f32";
 } else if constexpr (std::is_integral_v<Type>) {
  if constexpr (std::is_signed_v<Type>)
   output << static_cast<std::int64_t>(value);
  else
   output << static_cast<std::uint64_t>(value);
 } else if constexpr (schema::Optional<Type>::value) {
  if (value) {
   output << "Some(";
   emit_catalog_value(output, *value);
   output << ')';
  } else {
   output << "None";
  }
 } else if constexpr (schema::Sequence<Type>::value) {
  output << '[';
  for (const auto& item : value) {
   emit_catalog_value(output, item);
   output << ',';
  }
  output << ']';
 } else if constexpr (schema::ReflectedObject<Type>) {
  output << rust_type<Type>() << " { ";
  mmltk::controller::browser::ApplicationSchema<ApplicationSystems>::template VisitFields<Type>([&]<class Owner, class Declaration>(const auto& fact) {
   output << rust_identifier(fact.member_name, false) << ": ";
   emit_catalog_value(output, value.*Declaration::pointer);
   output << ", ";
  });
  output << '}';
 } else {
  static_assert(!sizeof(Type), "unsupported reflected catalog row field type");
 }
}
class BindingEmitter final {
 using Schema = mmltk::controller::browser::ApplicationSchema<ApplicationSystems>;
 using Settings = typename Schema::settings_type;

public:
 explicit BindingEmitter(std::ostream& output) : output_(output) {
  for (const std::string_view symbol : {"Cow", "Value", "IntoApplicationValue", "FromApplicationValue", "object", "take_field", "take_optional_field", "application_value_within_limits"})
   symbols_.Reserve("module", symbol, "codec foundation");
 }
 void Emit() {
  namespace cbor = mmltk::frameworks::serialization;
  using namespace mmltk::controller::browser;
  constexpr auto bootstrap_bound = cbor::reflected_structural_cbor_bytes<std::variant<Bootstrap>>(Schema::BootstrapPayloadBudget());
  static_assert(bootstrap_bound <= kMaxRecordWireBytes, "bootstrap exceeds aggregate record admission ceiling");
  const auto fingerprint = mmltk::controller::browser::application_schema_fingerprint<ApplicationSystems>().words;
  symbols_.Reserve("module", "BROWSER_PROTOCOL_VERSION", "canonical protocol version");
  symbols_.Reserve("module", "SCHEMA_FINGERPRINT", "canonical application fingerprint");
  output_ << "// Generated from the canonical reflected C++ application schema. Do not edit.\n"
             "use std::borrow::Cow;\n"
             "use crate::application_codec::{application_value_within_limits, object, take_field, "
             "take_optional_field, FromApplicationValue, IntoApplicationValue, Value};\n"
             "\n"
             "pub const BROWSER_PROTOCOL_VERSION: u64 = "
          << mmltk::controller::browser::kBrowserProtocolVersion << ";\npub const MAX_RECORD_WIRE_BYTES: usize = " << mmltk::controller::browser::kMaxRecordWireBytes
          << ";\npub const MAX_OUTPUT_VALUE_BYTES: usize = " << kMaxOutputValueBytes << ";\npub const MAX_OUTPUT_VALUE_ITEMS: usize = " << kMaxOutputValueItems
          << ";\npub const MAX_BOOTSTRAP_WIRE_BYTES: usize = " << bootstrap_bound << ";\npub const SYSTEM_EVENT_FIELD_COUNT: usize = " << cbor::reflected_cbor_member_count<SystemEvent>()
          << ";\npub const MAX_INTENT_VALUE_BYTES: usize = " << mmltk::controller::browser::kMaxIntentValueBytes
          << ";\npub const MAX_INTENT_VALUE_ITEMS: usize = " << mmltk::controller::browser::kMaxIntentValueItems
          << ";\npub const MAX_INTENT_VALUE_DEPTH: usize = " << mmltk::controller::browser::kMaxIntentValueDepth
          << ";\npub const MAX_SNAPSHOT_COUNT: usize = " << mmltk::controller::browser::kMaxSnapshotCount
          << ";\npub const MAX_ERROR_DETAIL_BYTES: usize = " << mmltk::controller::browser::kMaxErrorDetailBytes
          << ";\npub const MAX_INTENT_FIELDS: usize = " << mmltk::controller::browser::kMaxIntentFields
          << ";\n#[used]\n#[unsafe(no_mangle)]\n"
             "pub static MMLTK_HOST_API_PROTOCOL_MARKER: &[u8] = b"
          << std::quoted(browser_protocol_marker()) << ";\npub const SCHEMA_FINGERPRINT: [u64; 2] = [" << fingerprint[0] << ", " << fingerprint[1] << "];\n\n";
  symbols_.Reserve("module", "EXPLORE_VISIBLE_ITEM_CAPACITY", "canonical Explore visible constraint");
  output_ << "pub const EXPLORE_VISIBLE_ITEM_CAPACITY: u32 = " << reflect::policy_of_member<&mmltk::controller::ExploreOrderFacts::visible_indices>().maximum_items << ";\n";
  EmitType<mmltk::controller::contracts::ApplicationErrorCategory>();
  EmitType<mmltk::controller::contracts::reflection::EventDelivery>();
  VisitBoundaryTypes();
  EmitType<mmltk::controller::browser::WorkspaceImageMetadata>();
  EmitImageMetadata();
  mmltk::controller::browser::ApplicationWorkspaceAbiEmitter(output_).EmitApplicationSampling();
  EmitType<mmltk::controller::contracts::AnnotationPointerTarget>();
  EmitRecordPreflight();
  EmitType<mmltk::controller::contracts::ModelSettingsProjection>();
  EmitType<mmltk::controller::contracts::ModelArtifactDialog>();
  EmitMetadata();
  EmitIdentitiesAndApplicationEnums();
  EmitSnapshotDefaults();
  Schema::VisitEndpoints([&]<class Endpoint>() {
   if constexpr (Endpoint::interaction) EmitCompactType<typename Endpoint::request_type>();
  });
  EmitClientRecord<IntentField>();
  EmitClientRecord<Intent>();
  EmitClientRecord<Interaction>();
  EmitInteractionEnvelope();
  EmitEndpoints();
  symbols_.Reserve("module", "default_workspace_mouse", "canonical workspace mouse defaults");
  output_ << "pub fn default_workspace_mouse() -> WorkspaceMouse { ";
  emit_catalog_value(output_, mmltk::controller::WorkspaceMouse{});
  output_ << " }\n";
  for (const bool retained : {false, true}) {
   output_ << "pub fn encode_workspace_mouse"
           << (retained ? "_into(mouse: &WorkspaceMouse, scratch: &mut Vec<u8>, output: &mut Vec<u8>) -> Result<(), "
                        : "(mouse: WorkspaceMouse) -> Result<crate::protocol::client_records::ScheduledInteraction, ")
           << "crate::protocol::ProtocolError> { match mouse.source {\n";
   Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    std::size_t count = 0U;
    Schema::VisitEndpoints([&]<class Endpoint>() {
     if constexpr (Endpoint::interaction && std::same_as<typename Endpoint::system_cell, Cell> && std::same_as<typename Endpoint::request_type, mmltk::controller::WorkspaceMouse>) {
      ++count;
      output_ << "PresentationSourceKind::" << rust_identifier(reflect::enum_name(Projection::kind), true) << " => encode_" << rust_identifier(Cell::name, false) << "_"
              << rust_identifier(Endpoint::name, false) << (retained ? "_into(mouse, scratch, output),\n" : "(mouse),\n");
     }
    });
    if (count != 1U) throw std::logic_error("Each workspace source must declare exactly one canonical mouse endpoint");
   });
   output_ << "_ => Err(crate::protocol::ProtocolError(\"Workspace source is unavailable\".into())), } }\n";
  }
  symbols_.Reserve("module", "workspace_mouse_endpoint", "canonical workspace input observation endpoint");
  output_ << "pub fn workspace_mouse_endpoint(source: PresentationSourceKind) -> Option<u64> { match source {\n";
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
   Schema::VisitEndpoints([&]<class Endpoint>() {
    if constexpr (Endpoint::interaction && std::same_as<typename Endpoint::system_cell, Cell> && std::same_as<typename Endpoint::request_type, mmltk::controller::WorkspaceMouse>) {
     output_ << "PresentationSourceKind::" << rust_identifier(reflect::enum_name(Projection::kind), true) << " => Some(" << Endpoint::stable_id << "),\n";
    }
   });
  });
  output_ << "_ => None, } }\n";
  EmitRequestDefaults();
  EmitDefaults();
  std::set<mmltk::controller::contracts::FeatureId> execution_owners;
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const auto& fact) {
   if (fact.execution_input) {
    if (fact.workflows.count != 1U) throw std::logic_error("execution input must belong to one workflow: " + std::string(fact.path));
    execution_owners.insert(fact.workflows.workflows[0]);
   }
   using Storage = typename Declaration::member_type;
   if constexpr (mmltk::controller::contracts::settings_vocabulary::editable_optional_record_v<Storage>) EmitAuthoringDefault<typename Storage::value_type>();
  });
  EmitSettingsHelpers(execution_owners);
  EmitSettingsAccessors(EmitSettingsRelations());
  ReserveGeneratedStruct("WorkflowSettingsField", "reflected workflow settings field", {"value", "constraint", "edit"});
  output_ << "pub struct WorkflowSettingsField<T, V = T> { pub value: V, pub constraint: SettingsLeafConstraint, "
             "pub edit: fn(&mut GuiSettingsState, T) -> SettingsChange }\n";
  EmitPredictionSourceBinding();
  EmitWorkflowSettingsBinding<mmltk::backend::media::capture::CaptureSelection>("CaptureBinding", "capture_binding", DraftAccess::Copy);
  symbols_.Reserve("module", "CLEAN_CAPTURE_ORDERS", "validated capture channel orders");
  output_ << "pub const CLEAN_CAPTURE_ORDERS: &[SourceChannels] = &[";
  for (const auto& order : reflect::enum_entries<mmltk::frameworks::gpu::SourceChannels>())
   if (mmltk::backend::media::capture::CaptureSelection{.clean_order = order.value}.valid_order()) output_ << "SourceChannels::" << rust_identifier(order.name, true) << ",";
  output_ << "];\n";
  EmitWorkflowSettingsBinding<mmltk::backend::data::DataLoadingOptions>("DataLoadingBinding", "data_loading_binding", DraftAccess::Copy);
  EmitWorkflowSettingsBinding<mmltk::controller::contracts::WorkflowOutputSelection>("WorkflowOutputBinding", "workflow_output_binding", DraftAccess::BorrowOptional);
  namespace rf = mmltk::backend::models::rfdetr;
  EmitWorkflowSettingsBinding<rf::OptionalDeploymentRequest>("DeploymentEnabledBinding", "deployment_enabled_binding", DraftAccess::Copy);
  EmitWorkflowSettingsBinding<rf::DeploymentBuild>("DeploymentBuildBinding", "deployment_build_binding", DraftAccess::Copy);
  EmitWorkflowSettingsBinding<rf::DeploymentCalibration>("CalibrationBinding", "calibration_binding", DraftAccess::Copy);
  EmitCatalogs();
  EmitExactMemberProjection<mmltk::backend::models::rfdetr::TrainingMetricSourceRelation>("metric_source");
  EmitExactMemberProjection<mmltk::backend::media::live::LiveSpatialBindingRelation>("spatial_binding");
  EmitScalarProjection<mmltk::backend::models::rfdetr::TrainingScalars>();
  EmitScalarProjection<mmltk::backend::models::rfdetr::MetricSummary>();
 }

private:
 template <class Value>
 void EmitType() {
  using Type = std::remove_cvref_t<Value>;
  if constexpr (schema::Optional<Type>::value) {
   EmitType<typename schema::Optional<Type>::value_type>();
  } else if constexpr (schema::ByteSequence<Type>::value) {
   return;
  } else if constexpr (schema::Sequence<Type>::value) {
   EmitType<typename schema::Sequence<Type>::value_type>();
  } else if constexpr (std::is_enum_v<Type>) {
   const auto name = rust_type<Type>();
   if (!ReserveType<Type>(name)) return;
   output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\npub enum " << name << " {\n";
   for (const auto entry : reflect::enum_entries<Type>()) {
    const auto variant = rust_identifier(entry.name, true);
    symbols_.Reserve("enum " + name, variant, NativeSource<Type>() + "::" + std::string(entry.name));
    output_ << "    " << variant << ",\n";
   }
   output_ << "}\nimpl IntoApplicationValue for " << name << " { fn into_application_value(self) -> Value { Value::Text(match self {\n";
   for (const auto entry : reflect::enum_entries<Type>()) output_ << "    Self::" << rust_identifier(entry.name, true) << " => \"" << entry.name << "\",\n";
   output_ << "}.into()) } }\nimpl FromApplicationValue for " << name << " { fn from_application_value(value: Value) -> Result<Self, String> { match value {\n";
   for (const auto entry : reflect::enum_entries<Type>()) output_ << "    Value::Text(value) if value == \"" << entry.name << "\" => Ok(Self::" << rust_identifier(entry.name, true) << "),\n";
   output_ << "    _ => Err(\"invalid enum symbol\".into()), } } }\n\n";
   const auto inventory = rust_constant_identifier(name) + "_VALUES";
   symbols_.Reserve("module", inventory, NativeSource<Type>() + " enum inventory");
   output_ << "pub const " << inventory << ": &[" << name << "] = &[\n";
   for (const auto entry : reflect::enum_entries<Type>()) output_ << "    " << name << "::" << rust_identifier(entry.name, true) << ",\n";
   output_ << "];\n\n";
  } else if constexpr (NamedVariant<Type>) {
   EmitVariant<Type, typename Type::variant_type>(true);
  } else if constexpr (schema::Variant<Type>::value) {
   EmitVariant<Type, Type>(false);
  } else if constexpr (schema::ReflectedObject<Type> && !std::same_as<Type, std::string> && !std::same_as<Type, std::filesystem::path>) {
   static_assert(schema::valid_fixed_text_shape<Type>(), "fixed-text boundary declaration is invalid");
   const auto name = rust_type<Type>();
   if (!ReserveType<Type>(name)) return;
   VisitRustFields<Type>([&]<class Field, class>(const auto&, const std::string&) { EmitType<Field>(); });
   if constexpr (reflect::kOpaqueRelationStorage<Type>) {
    std::size_t field_count = 0U;
    std::string member_name;
    std::string storage_type;
    std::uint64_t maximum = 0U;
    VisitRustFields<Type>([&]<class Field, class>(const auto& fact, const std::string&) {
     static_assert(std::unsigned_integral<Field>, "opaque relation storage must use an unsigned integral field");
     ++field_count;
     member_name = fact.member_name;
     storage_type = rust_type<Field>();
     if (!fact.constraint.has_maximum || fact.constraint.maximum < static_cast<long double>(std::numeric_limits<Field>::min()) ||
         fact.constraint.maximum > static_cast<long double>(std::numeric_limits<Field>::max()))
      throw std::logic_error("opaque relation storage requires an integral maximum");
     maximum = static_cast<std::uint64_t>(fact.constraint.maximum);
    });
    if (field_count != 1U) throw std::logic_error("opaque relation storage must contain exactly one field");
    output_ << "#[derive(Debug, Clone, PartialEq)]\npub struct " << name << "(" << storage_type << ");\nimpl IntoApplicationValue for " << name
            << " { fn into_application_value(self) -> Value { Value::Object(vec!["
               "(\""
            << member_name
            << "\".into(), self.0.into_application_value())]) } }\n"
               "impl FromApplicationValue for "
            << name
            << " { fn from_application_value(value: Value) -> Result<Self, String> { "
               "let mut fields = object(value)?; let storage: "
            << storage_type << " = FromApplicationValue::from_application_value(take_field(&mut fields, \"" << member_name << "\")?)?; if storage > " << maximum
            << " { return Err(\"field above maximum\".into()) } "
               "if !fields.is_empty() { return Err(\"unknown object field\".into()) } "
               "Ok(Self(storage)) } }\n\n";
    CollectMetadata<Type>(name);
    return;
   }
   output_ << "#[derive(Debug, Clone, PartialEq)]\npub struct " << name << " {\n";
   std::size_t output_field_count = 0U;
   VisitRustFields<Type>([&]<class Field, class>(const auto& fact, const std::string& member) {
    symbols_.Reserve("struct " + name, member, NativeSource<Type>() + "." + std::string(fact.member_name));
    output_ << "    pub " << member << ": " << rust_type<Field>() << ",\n";
    ++output_field_count;
   });
   output_ << "}\n";
   if constexpr (std::same_as<Type, decltype(mmltk::controller::LiveCatalogPage::schema)>) {
    symbols_.Reserve("impl " + name, "append_page", NativeSource<Type>() + " paged catalog columns");
    output_ << "impl " << name << " { pub fn append_page(&mut self, page: Self) {\n";
    VisitRustFields<Type>([&]<class Field, class>(const auto&, const std::string& member) {
     static_assert(schema::Sequence<Field>::value, "paged schema columns must be sequences");
     output_ << "self." << member << ".extend(page." << member << ");\n";
    });
    output_ << "} }\n";
   }
   if constexpr (reflect::fixed_text_annotation_count<Type>() == 1U) {
    constexpr auto policy = reflect::fixed_text_policy_of<Type>();
    output_ << "impl TryFrom<&str> for " << name << " { type Error = String; fn try_from(value: &str) -> Result<Self, Self::Error> {\n"
            << "if value.is_empty() { return Err(\"fixed text must not be empty\".into()) }\n"
            << "if value.len() > " << policy.capacity << " { return Err(\"fixed text capacity exceeded\".into()) }\n";
    if constexpr (policy.characters == reflect::FixedTextCharacterPolicy::PrintableAscii)
     output_ << "if !value.bytes().all(|byte| (0x20..0x7f).contains(&byte)) "
                "{ return Err(\"fixed text contains a non-printable character\".into()) }\n";
    output_ << "let mut bytes = [0_u8; " << policy.capacity
            << "]; bytes[..value.len()].copy_from_slice(value.as_bytes());\n"
               "let size = value.len().try_into().map_err(|_| \"fixed text size overflow\".to_owned())?;\n"
               "Ok(Self { bytes: crate::application_codec::ByteArray(bytes), size }) } }\n";
   }
   output_ << "impl IntoApplicationValue for " << name << " {\n";
   for (const bool transport : {false, true}) {
    const auto method = transport ? "into_application_transport_value" : "into_application_value";
    output_ << "fn " << method << "(self) -> Value { Value::" << (transport ? "Array" : "Object") << "(vec![\n";
    VisitRustFields<Type>([&]<class, class>(const auto& fact, const std::string& member) {
     if (!transport) output_ << "(\"" << fact.member_name << "\".into(), ";
     output_ << "self." << member << '.' << method << "()" << (transport ? "" : ")") << ",\n";
    });
    output_ << "]) }\n";
   }
   output_ << "}\nimpl FromApplicationValue for " << name << " {\n";
   for (const bool transport : {false, true}) {
    const auto method = transport ? "from_application_transport_value" : "from_application_value";
    output_ << "fn " << method << "(value: Value) -> Result<Self, String> { ";
    if (transport)
     output_ << "let mut fields = crate::application_codec::transport_fields(value, " << output_field_count << ")?;\n";
    else
     output_ << "let mut fields = object(value)?;\n";
    VisitRustFields<Type>([&]<class Field, class>(const auto& fact, const std::string& member) {
     output_ << "let " << member << ": " << rust_type<Field>() << " = FromApplicationValue::" << method << "(";
     if (transport)
      output_ << "fields.next().ok_or(\"missing positional field\")?";
     else if constexpr (schema::Optional<Field>::value)
      output_ << "take_optional_field(&mut fields, \"" << fact.member_name << "\")";
     else
      output_ << "take_field(&mut fields, \"" << fact.member_name << "\")?";
     output_ << ").map_err(|error| format!(\"" << name << "." << fact.member_name << ": {error}\"))?;\n";
     EmitConstraint<Field>(member, fact.constraint);
    });
    if (!transport) output_ << "if !fields.is_empty() { return Err(\"unknown object field\".into()) }\n";
    if constexpr (reflect::fixed_text_annotation_count<Type>() == 1U) {
     constexpr auto policy = reflect::fixed_text_policy_of<Type>();
     output_ << "let fixed_size: usize = size.try_into().map_err(|_| \"fixed text size overflow\")?;\n"
                "if fixed_size == 0 || fixed_size > "
             << policy.capacity << " { return Err(format!(\"invalid fixed text size: " << name << ".size={fixed_size}, expected 1..=" << policy.capacity
             << "\")) }\n"
                "if bytes.0[fixed_size..].iter().any(|byte| *byte != 0) "
                "{ return Err(\"fixed text tail is not canonical\".into()) }\n";
     if constexpr (policy.characters == reflect::FixedTextCharacterPolicy::PrintableAscii)
      output_ << "if bytes.0[..fixed_size].iter().any(|byte| !(0x20..0x7f).contains(byte)) "
                 "{ return Err(\"invalid fixed text character\".into()) }\n";
    }
    output_ << "Ok(Self {\n";
    VisitRustFields<Type>([&]<class, class>(const auto&, const std::string& member) { output_ << "    " << member << ",\n"; });
    output_ << "}) }\n";
   }
   output_ << "}\n\n";
   CollectMetadata<Type>(name);
  } else if constexpr (!Builtin<Type>) {
   throw std::logic_error("unsupported reachable application boundary type at `" + NativeSource<Type>() + "`");
  }
 }
 template <class Type, class Variant>
 void EmitVariant(const bool wrapped) {
  const auto name = rust_type<Type>();
  if (!ReserveType<Type>(name)) return;
  schema::Variant<Variant>::Visit([&]<class Alternative>() { EmitType<Alternative>(); });
  output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum " << name << " {\n";
  schema::Variant<Variant>::Visit([&]<class Alternative>() {
   const auto source = mmltk::frameworks::serialization::reflected_schema_type_name<Alternative>();
   const auto variant = rust_identifier(source, true);
   symbols_.Reserve("enum " + name, variant, NativeSource<Alternative>());
   output_ << "    " << variant << '(' << rust_type<Alternative>() << "),\n";
  });
  output_ << "}\nimpl IntoApplicationValue for " << name << " {\n";
  for (const bool transport : {false, true}) {
   const auto method = transport ? "into_application_transport_value" : "into_application_value";
   output_ << "fn " << method << "(self) -> Value { ";
   if (wrapped) output_ << "let value = ";
   output_ << "match self {\n";
   schema::Variant<Variant>::Visit([&]<class Alternative>() {
    const auto source = mmltk::frameworks::serialization::reflected_schema_type_name<Alternative>();
    output_ << "    Self::" << rust_identifier(source, true) << "(value) => Value::Object(vec![(\"kind\".into(), Value::Text(\"" << source << "\".into())), (\"payload\".into(), value." << method
            << "())]),\n";
   });
   output_ << '}';
   if (wrapped) output_ << (transport ? "; Value::Array(vec![value])" : "; Value::Object(vec![(\"value\".into(), value)])");
   output_ << " }\n";
  }
  output_ << "}\nimpl FromApplicationValue for " << name << " {\n";
  for (const bool transport : {false, true}) {
   const auto method = transport ? "from_application_transport_value" : "from_application_value";
   output_ << "fn " << method << "(value: Value) -> Result<Self, String> { ";
   if (wrapped && transport)
    output_ << "let mut wrapper = crate::application_codec::transport_fields(value, 1)?; "
               "let mut fields = object(wrapper.next().ok_or(\"missing variant field\")?)?; ";
   else if (wrapped)
    output_ << "let mut wrapper = object(value)?; "
               "let mut fields = object(take_field(&mut wrapper, \"value\")?)?; "
               "if !wrapper.is_empty() { return Err(\"unknown named variant field\".into()) } ";
   else
    output_ << "let mut fields = object(value)?; ";
   output_ << "let kind = take_field(&mut fields, \"kind\")?; "
              "let Value::Text(name) = kind else { return Err(\"variant kind must be text\".into()) }; "
              "let value = take_field(&mut fields, \"payload\")?; "
              "if !fields.is_empty() { return Err(\"unknown variant field\".into()) } "
              "match name.as_str() {\n";
   schema::Variant<Variant>::Visit([&]<class Alternative>() {
    const auto source = mmltk::frameworks::serialization::reflected_schema_type_name<Alternative>();
    output_ << "    \"" << source << "\" => Ok(Self::" << rust_identifier(source, true) << "(FromApplicationValue::" << method << "(value)?)),\n";
   });
   output_ << "    _ => Err(\"unknown variant\".into()), } }\n";
  }
  output_ << "}\n\n";
 }
 template <class Type>
 static constexpr bool Builtin = schema::runtime_scalar_projectable<Type>() || std::same_as<Type, std::string_view>;
 template <class Type>
 [[nodiscard]] static std::string NativeSource() {
  return std::string(std::meta::display_string_of(^^Type));
 }
 template <class Type>
 bool ReserveType(const std::string& name) {
  return symbols_.Reserve("module", name, NativeSource<Type>());
 }
 template <class Type, class Visitor>
 void VisitRustFields(Visitor&& visitor) {
  Schema::template VisitFields<Type>([&]<class Owner, class Declaration>(const auto& fact) {
   using Field = typename Declaration::member_type;
   visitor.template operator()<Field, Declaration>(fact, rust_identifier(fact.member_name, false));
  });
 }
 void ReserveGeneratedStruct(const std::string_view name, const std::string_view source, const std::initializer_list<std::string_view> fields) {
  symbols_.Reserve("module", name, source);
  for (const auto field : fields) symbols_.Reserve("struct " + std::string(name), field, std::string(source) + "." + std::string(field));
 }
 static void EmitOptionalFloat(std::ostream& output, const bool present, const long double value) {
  if (!present) {
   output << "None";
   return;
  }
  output << "Some(";
  emit_rust_float_literal(output, value);
  output << ')';
 }
 static void EmitConstraintBounds(std::ostream& output, const reflect::FieldConstraint& constraint) {
  output << "finite: " << (constraint.finite ? "true" : "false") << ", minimum: ";
  EmitOptionalFloat(output, constraint.has_minimum, constraint.minimum);
  output << ", maximum: ";
  EmitOptionalFloat(output, constraint.has_maximum, constraint.maximum);
 }
 static void EmitCompactConstraintFields(std::ostream& output, const reflect::FieldConstraint& constraint) {
  EmitConstraintBounds(output, constraint);
  output << ", min_bytes: " << constraint.minimum_bytes << ", max_bytes: " << constraint.maximum_bytes << ", max_items: " << constraint.maximum_items;
 }
 void EmitConstraintFields(const reflect::FieldConstraint& constraint) {
  EmitConstraintBounds(output_, constraint);
  output_ << ", minimum_bytes: " << constraint.minimum_bytes << ", maximum_bytes: " << constraint.maximum_bytes << ", maximum_items: " << constraint.maximum_items;
 }
 template <class Field>
 void EmitConstraint(const std::string& member, const reflect::FieldConstraint constraint) {
  using Type = std::remove_cvref_t<Field>;
  if (constraint == reflect::FieldConstraint{}) return;
  if constexpr (schema::Optional<Type>::value) {
   output_ << "if let Some(present) = &" << member << " {\n";
   EmitConstraint<typename schema::Optional<Type>::value_type>("(*present)", constraint);
   output_ << "}\n";
  } else {
   if (constraint.finite) output_ << "if !" << member << ".is_finite() { return Err(\"non-finite field " << member << "\".into()) }\n";
   if (constraint.has_minimum) {
    output_ << "if " << member << " < ";
    emit_rust_float_literal(output_, constraint.minimum);
    output_ << " as _ { return Err(\"field below minimum\".into()) }\n";
   }
   if (constraint.has_maximum) {
    output_ << "if " << member << " > ";
    emit_rust_float_literal(output_, constraint.maximum);
    output_ << " as _ { return Err(\"field above maximum\".into()) }\n";
   }
   if constexpr (std::same_as<Type, mmltk::frameworks::serialization::wire::FlatValue> || std::same_as<Type, mmltk::frameworks::serialization::wire::Value>) {
    if (constraint.maximum_bytes != 0U || constraint.maximum_items != 0U)
     output_ << "if !application_value_within_limits(&" << member << ", " << constraint.maximum_bytes << ", " << constraint.maximum_items
             << ", MAX_INTENT_VALUE_DEPTH, 0) { return Err(\"dynamic field capacity exceeded\".into()) }\n";
   } else if constexpr (std::same_as<Type, std::string> || std::same_as<Type, std::filesystem::path>) {
    if (constraint.minimum_bytes != 0U) output_ << "if " << member << ".len() < " << constraint.minimum_bytes << " { return Err(\"field byte minimum not met\".into()) }\n";
    if (constraint.maximum_bytes != 0U) output_ << "if " << member << ".len() > " << constraint.maximum_bytes << " { return Err(\"field byte capacity exceeded\".into()) }\n";
   } else if constexpr (schema::Sequence<Type>::value) {
    if (constraint.maximum_items != 0U) output_ << "if " << member << ".len() > " << constraint.maximum_items << " { return Err(\"field item capacity exceeded\".into()) }\n";
   }
  }
 }
 void VisitBoundaryTypes() {
  EmitType<mmltk::controller::VisualCleanContentIdentity>();
  EmitType<mmltk::controller::contracts::FeatureId>();
  EmitType<mmltk::controller::contracts::reflection::OperationStateSemantic>();
  EmitType<mmltk::controller::contracts::reflection::ProgressFieldSemantic>();
  EmitType<mmltk::controller::contracts::FileDialogMode>();
  Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
   using Signature = mmltk::controller::browser::SystemMethodSignature<decltype(&[:Snapshot:])>;
   EmitType<typename Signature::result_type>();
   EmitSnapshotFieldComparison<typename Signature::result_type>();
   if constexpr (requires { typename SystemCell::type::progress_type; }) { EmitRecordProjection<typename Signature::result_type, typename SystemCell::type::progress_type>(true, true); }
  });
  Schema::VisitEndpoints([&]<class Endpoint>() {
   if constexpr (Endpoint::signature::has_request) EmitType<typename Endpoint::request_type>();
   if constexpr (!std::is_void_v<typename Endpoint::result_type>) EmitType<typename Endpoint::result_type>();
  });
  Schema::VisitEvents([&]<class Identity, class Event>(const auto&) { EmitType<Event>(); });
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto&) { EmitCatalogDependencies<Row>(); });
 }
 template <class Type>
 void EmitSnapshotFieldComparison() {
  const auto name = rust_type<Type>();
  if (!symbols_.Reserve("impl " + name, "visit_differing_fields", NativeSource<Type>() + " snapshot field comparison")) return;
  output_ << "impl " << name << " {\n    pub fn visit_differing_fields(&self, other: &Self, mut visitor: impl FnMut(&'static str)) {\n";
  VisitRustFields<Type>([&]<class, class>(const auto&, const std::string& member) { output_ << "        if self." << member << " != other." << member << " { visitor(\"" << member << "\"); }\n"; });
  output_ << "    }\n}\n\n";
 }
 template <class Type>
 void CollectMetadata(const std::string& name) {
  std::string feature_scope;
  std::string progress_work = "None";
  template for (constexpr auto reflected : reflect::reflected_annotations<^^Type>()) {
   using Annotation = std::remove_cvref_t<typename[:std::meta::type_of(reflected):]>;
   const Annotation annotation = std::meta::extract<Annotation>(reflected);
   if constexpr (mmltk::controller::contracts::reflection::is_feature_scope_annotation<Annotation>) {
    if (!feature_scope.empty()) throw std::logic_error("reachable type has duplicate feature scopes");
    std::set<mmltk::controller::contracts::FeatureId> unique;
    for (const auto feature : annotation.values) {
     if (!mmltk::controller::contracts::valid_feature(feature) || !unique.insert(feature).second) throw std::logic_error("reachable type has invalid feature scope");
     if (!feature_scope.empty()) feature_scope += ", ";
     feature_scope += "FeatureId::" + rust_identifier(reflect::enum_name(feature), true);
    }
   } else if constexpr (mmltk::controller::contracts::reflection::is_operation_progress_annotation<Annotation>) {
    using Work = typename Annotation::work_type;
    progress_work = "Some(\"" + std::string(mmltk::frameworks::serialization::reflected_schema_type_name<Work>()) + "\")";
   }
  }
  std::ostringstream type_row;
  type_row << "ReflectedTypeFact { name: \"" << name << "\", feature_scope: &[" << feature_scope << "], progress_work: " << progress_work << " },\n";
  type_facts_.push_back(std::move(type_row).str());
  Schema::template VisitFields<Type>([&]<class Owner, class Declaration>(const auto& fact) {
   std::string operation_state = "None";
   std::string progress = "None";
   std::string catalog = "None";
   Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
    using A = std::remove_cvref_t<Annotation>;
    if constexpr (std::same_as<A, mmltk::controller::contracts::reflection::OperationStateField>) {
     operation_state = "Some(OperationStateSemantic::" + rust_identifier(reflect::enum_name(annotation.semantic), true) + ")";
    } else if constexpr (std::same_as<A, mmltk::controller::contracts::reflection::ProgressField>) {
     progress = "Some(ProgressFieldSemantic::" + rust_identifier(reflect::enum_name(annotation.semantic), true) + ")";
    } else if constexpr (reflect::is_catalog_provider_annotation<A>) {
     using Provider = typename A::provider_type;
     if (catalog != "None") throw std::logic_error("reachable field has duplicate catalog providers");
     catalog = "Some(\"" + std::string(reflect::type_name<Provider>()) + "\")";
    }
   });
   std::ostringstream row;
   row << "ReflectedFieldFact { owner: \"" << name << "\", declaration_owner: \"" << mmltk::frameworks::serialization::reflected_schema_type_name<Owner>() << "\", name: \"" << fact.member_name
       << "\", ";
   EmitCompactConstraintFields(row, fact.constraint);
   row << ", presentation: \"" << reflect::enum_name(fact.presentation) << "\", operation_state: " << operation_state << ", progress: " << progress << ", catalog_provider: " << catalog << " },\n";
   field_facts_.push_back(std::move(row).str());
  });
 }
 void EmitMetadata() {
  ReserveGeneratedStruct("ReflectedTypeFact", "generated reflected type metadata", {"name", "feature_scope", "progress_work"});
  symbols_.Reserve("module", "REFLECTED_TYPE_FACTS", "generated reflected type metadata");
  ReserveGeneratedStruct("ReflectedFieldFact", "generated reflected field metadata",
   {"owner", "declaration_owner", "name", "finite", "minimum", "maximum", "min_bytes", "max_bytes", "max_items", "presentation", "operation_state", "progress", "catalog_provider"});
  symbols_.Reserve("module", "REFLECTED_FIELD_FACTS", "generated reflected field metadata");
  output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n"
             "pub struct ReflectedTypeFact { pub name: &'static str, "
             "pub feature_scope: &'static [FeatureId], "
             "pub progress_work: Option<&'static str> }\n"
             "pub static REFLECTED_TYPE_FACTS: &[ReflectedTypeFact] = &[\n";
  for (const auto& row : type_facts_) output_ << row;
  output_ << "];\n#[derive(Debug, Clone, Copy, PartialEq)]\n"
             "pub struct ReflectedFieldFact { pub owner: &'static str, pub declaration_owner: &'static str, "
             "pub name: &'static str, pub finite: bool, "
             "pub minimum: Option<f64>, pub maximum: Option<f64>, "
             "pub min_bytes: usize, pub max_bytes: usize, pub max_items: usize, "
             "pub presentation: &'static str, "
             "pub operation_state: Option<OperationStateSemantic>, "
             "pub progress: Option<ProgressFieldSemantic>, "
             "pub catalog_provider: Option<&'static str> }\n"
             "pub static REFLECTED_FIELD_FACTS: &[ReflectedFieldFact] = &[\n";
  for (const auto& row : field_facts_) output_ << row;
  output_ << "];\n";
  EmitModelSelection();
 }
 template <class Root, auto Path>
 static std::string RustMemberPath() {
  constexpr auto path = reflect::reflected_member_path<Root, Path>();
  std::ostringstream output;
  emit_rust_field_access(output, path.view(), false);
  return std::move(output).str();
 }
 template <class Relation>
 void EmitExactMemberProjection(std::string_view method) {
  using Source = typename Relation::source_type;
  using Destination = typename Relation::destination_type;
  const auto record = rust_type<Source>();
  const auto result = rust_type<Destination>();
  symbols_.Reserve("impl " + record, std::string(method), NativeSource<Destination>() + " exact member projection");
  output_ << "impl " << record << " { pub fn " << method << "(&self) -> " << result << " { " << result << " {\n";
  Relation::VisitMembers([&]<class Entry>() {
   static_assert(std::same_as<typename Entry::transform, reflect::ExactMemberTransform>);
   using Field = reflect::accessor_value_t<Source, Entry::source>;
   output_ << RustMemberPath<Destination, Entry::destination>() << ": self." << RustMemberPath<Source, Entry::source>();
   if constexpr (!std::is_enum_v<Field> && !std::is_arithmetic_v<Field>) output_ << ".clone()";
   output_ << ",\n";
  });
  output_ << "} } }\n";
 }
 template <auto Destination>
 static consteval bool ModelFieldHasConstant() {
  bool constant = false;
  constexpr auto identity = reflect::accessor_member_identity<mmltk::controller::contracts::ModelSelectionKey, Destination>();
  mmltk::controller::contracts::ModelSelectionRelation::VisitRows([&]<class Row>(const auto&) {
   Row::key_relation::VisitMembers([&]<class Entry>() {
    if constexpr (requires { Entry::value; }) constant = constant || identity == reflect::accessor_member_identity<mmltk::controller::contracts::ModelSelectionKey, Entry::destination>();
   });
  });
  return constant;
 }
 template <class Relation>
 void EmitModelKeyFields(const bool declaration) {
  Relation::key_relation::VisitMembers([&]<class Entry>() {
   const auto member = RustMemberPath<mmltk::controller::contracts::ModelSelectionKey, Entry::destination>();
   constexpr bool optional = ModelFieldHasConstant<Entry::destination>();
   if (declaration) {
    symbols_.Reserve("struct ModelSelectionFields", member, "model selection destination " + member);
    output_ << "pub " << member << (optional ? ": Option<u64>,\n" : ": u64,\n");
   } else if constexpr (requires { Entry::value; }) {
    output_ << member << ": None,\n";
   } else {
    constexpr auto path = reflect::reflected_member_path<Settings, Entry::source>();
    output_ << member << ": " << (optional ? "Some(" : "") << mmltk::controller::browser::application_settings_field_stable_id(path.view()) << (optional ? ")" : "") << ",\n";
   }
  });
 }
 template <class Entry>
 void EmitModelKeyValue(const std::string_view root, const std::string_view prefix = {}) {
  if constexpr (requires { Entry::value; }) {
   emit_catalog_value(output_, Entry::value);
  } else {
   const auto path = RustMemberPath<Settings, Entry::source>();
   if (!path.starts_with(prefix)) throw std::logic_error("model selection field is outside its owning settings");
   output_ << root << std::string_view(path).substr(prefix.size());
   if constexpr (std::same_as<typename Entry::transform, mmltk::controller::contracts::ModelSelectionResolutionTransform>) {
    output_ << " as u32";
   } else {
    static_assert(std::same_as<typename Entry::transform, mmltk::controller::contracts::ModelSelectionTextTransform> || std::same_as<typename Entry::transform, reflect::ExactMemberTransform>);
    output_ << ".clone()";
   }
  }
 }
 template <class Predicate>
 void EmitFeatureApplicability(std::string_view scope, std::string_view function, std::string_view source, Predicate allowed) {
  symbols_.Reserve(scope, function, source);
  output_ << "pub const fn " << function << "(workflow: FeatureId) -> bool { match workflow {\n";
  for (const auto entry : reflect::enum_entries<mmltk::controller::contracts::FeatureId>())
   output_ << "FeatureId::" << rust_identifier(entry.name, true) << " => " << (allowed(entry.value) ? "true" : "false") << ",\n";
  output_ << "} }\n";
 }
 void EmitModelSelection() {
  using namespace mmltk::controller::contracts;
  const auto support = [&](std::string_view function, auto allowed) { EmitFeatureApplicability("module", function, "model selection applicability", allowed); };
  constexpr auto preparation = reflection::reflected_workflow_policy<ModelSelectionRequest>();
  static_assert(preparation.valid());
  support("model_selection_supported", model_selection_workflow_supported);
  support(
   "model_browse_supported", [](FeatureId workflow) { return std::ranges::any_of(kModelSelectionCompatibility, [&](const auto& row) { return row.workflow == workflow && row.custom_allowed; }); });
  support("model_preparation_supported", [&](FeatureId workflow) { return preparation.allows(workflow); });
  symbols_.Reserve("module", "ModelSelectionFields", "canonical model key settings identities");
  output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub struct ModelSelectionFields {\n";
  EmitModelKeyFields<TrainWeightsModelSelection>(true);
  output_ << "}\nimpl ModelSelectionFields { pub fn all(&self) -> impl Iterator<Item = u64> + '_ { [";
  TrainWeightsModelSelection::key_relation::VisitMembers([&]<class Entry>() {
   constexpr bool optional = ModelFieldHasConstant<Entry::destination>();
   output_ << (optional ? "" : "Some(") << "self." << RustMemberPath<ModelSelectionKey, Entry::destination>() << (optional ? "" : ")") << ',';
  });
  output_ << "].into_iter().flatten() } }\n";
  ReserveGeneratedStruct("ModelArtifactDialogFact", "canonical model artifact dialogs", {"target", "stable_field_id", "key_fields", "field_path", "dialog"});
  symbols_.Reserve("module", "MODEL_ARTIFACT_DIALOGS", "canonical model artifact dialogs");
  output_ << "#[derive(Debug, Clone, PartialEq)]\n"
             "pub struct ModelArtifactDialogFact { pub target: ModelArtifactTarget, "
             "pub stable_field_id: u64, pub key_fields: ModelSelectionFields, "
             "pub field_path: &'static str, pub dialog: ModelArtifactDialog }\n"
             "pub static MODEL_ARTIFACT_DIALOGS: &[ModelArtifactDialogFact] = &[\n";
  ModelSelectionRelation::VisitRows([&]<class Relation>(const auto& row) {
   constexpr auto path = reflect::reflected_member_path<Settings, Relation::artifact>();
   const auto stable_id = mmltk::controller::browser::application_settings_field_stable_id(path.view());
   output_ << "ModelArtifactDialogFact { target: ModelArtifactTarget { stableid: " << stable_id << ", workflow: FeatureId::" << rust_identifier(reflect::enum_name(row.workflow), true)
           << ", input: ModelArtifactInputKind::" << rust_identifier(reflect::enum_name(row.input), true) << " }, stable_field_id: " << stable_id << ", key_fields: ModelSelectionFields {";
   EmitModelKeyFields<Relation>(false);
   output_ << "}, field_path: " << std::quoted(path.view()) << ", dialog: ";
   emit_catalog_value(output_, ModelArtifactDialog{row.dialog_title, row.dialog_filter, row.dialog_pattern});
   output_ << " },\n";
  });
  output_ << "];\n";
  symbols_.Reserve("module", "project_model_settings", "canonical model selection projection");
  output_ << "pub fn project_model_settings(settings: &GuiSettingsState, workflow: FeatureId) -> Option<ModelSettingsProjection> {\n"
             "let mut result: Option<ModelSettingsProjection> = None;\n";
  ModelSelectionRelation::VisitRows([&]<class Relation>(const auto& row) {
   output_ << "if workflow == FeatureId::" << rust_identifier(reflect::enum_name(row.workflow), true) << " ";
   output_ << " {\nif result.is_none() { result = Some(ModelSettingsProjection { key: ModelSelectionKey {\n";
   output_ << RustMemberPath<ModelSelectionKey, Relation::workflow_destination>() << ": FeatureId::" << rust_identifier(reflect::enum_name(Relation::workflow), true) << ",\n";
   Relation::key_relation::VisitMembers([&]<class Entry>() {
    output_ << RustMemberPath<ModelSelectionKey, Entry::destination>() << ": ";
    EmitModelKeyValue<Entry>("settings.");
    output_ << ",\n";
   });
   output_ << "}, inspectiondevice: None, artifact: String::new(), compatible: false";
   output_ << " }); }\nif settings." << RustMemberPath<Settings, Relation::input>() << " == ModelArtifactInputKind::" << rust_identifier(reflect::enum_name(row.input), true)
           << " { let projection = result.as_mut().unwrap();\n";
   Relation::artifact_relation::VisitMembers(
    [&]<class Entry>() { output_ << "projection." << RustMemberPath<ModelSettingsProjection, Entry::destination>() << " = settings." << RustMemberPath<Settings, Entry::source>() << ".clone();\n"; });
   if constexpr (requires { Relation::inspection_device; }) output_ << "projection.inspectiondevice = Some(settings." << RustMemberPath<Settings, Relation::inspection_device>() << ");\n";
   output_ << "projection.compatible = match projection.key.source { ModelSelectionSource::Canonical => " << (row.canonical_allowed ? "true" : "false") << ", ModelSelectionSource::Custom => "
           << (row.custom_allowed ? "true" : "false") << " };\n} }\n";
  });
  output_ << "result }\n";
  symbols_.Reserve("module", "project_train_model_key", "canonical Train continuation selection identity");
  output_ << "pub fn project_train_model_key(train: &TrainViewState) -> ModelSelectionKey { ModelSelectionKey { workflow: FeatureId::Train,\n";
  const auto train_prefix = RustMemberPath<Settings, reflect::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train>>() + ".";
  TrainWeightsModelSelection::key_relation::VisitMembers([&]<class Entry>() {
   output_ << RustMemberPath<ModelSelectionKey, Entry::destination>() << ": ";
   EmitModelKeyValue<Entry>("train.", train_prefix);
   output_ << ",\n";
  });
  output_ << "} }\n";
 }
 void EmitIdentitiesAndApplicationEnums() {
  BindingOuterRoutingWriter writer(output_, symbols_);
  mmltk::controller::browser::emit_application_outer_routing<ApplicationSystems>(writer);
  mmltk::controller::browser::emit_application_visual_projection<ApplicationSystems>(writer);
  using mmltk::controller::contracts::IntegrationControlKind;
  symbols_.Reserve("module", "integration_server_command", "canonical integration command direction");
  const auto kind_type = writer.rust_type<IntegrationControlKind>();
  output_ << "pub const fn integration_server_command(kind: " << kind_type << ") -> bool { match kind {\n";
  mmltk::controller::contracts::visit_integration_commands(
   [&]<auto, auto Policy>(const auto name) { output_ << kind_type << "::" << writer.identifier(name, true) << " => " << (Policy.server ? "true" : "false") << ",\n"; });
  output_ << "} }\n";
  symbols_.Reserve("module", "INTEGRATION_FAILURE_MAX_BYTES", "canonical failure receipt byte limit");
  output_ << "pub const INTEGRATION_FAILURE_MAX_BYTES: usize = " << mmltk::controller::contracts::kIntegrationFailureMaxBytes << ";\n";
  symbols_.Reserve("module", "integration_receipt_valid", "canonical integration receipt policy");
  output_ << "pub const fn integration_receipt_valid(receipt: &" << writer.rust_type<mmltk::controller::contracts::IntegrationControlReceipt>()
          << ") -> bool { receipt.sequence != 0 && (matches!(receipt.kind, " << kind_type << "::Failed) == (receipt.failureline != 0)) && receipt.failure.len() <= INTEGRATION_FAILURE_MAX_BYTES && "
          << "(matches!(receipt.kind, " << kind_type << "::Failed) || receipt.failure.is_empty()) && match receipt.kind {\n";
  mmltk::controller::contracts::visit_integration_commands([&]<auto, auto Policy>(const auto name) {
   output_ << kind_type << "::" << writer.identifier(name, true) << " => receipt.readgeneration " << (Policy.read_generation ? "!=" : "==") << " 0"
           << (Policy.compiled_index ? "" : " && receipt.compiledindex == 0") << (Policy.server ? " && receipt.progress == 0" : "") << ",\n";
  });
  output_ << "} }\n";
 }
 // Client records keep their native wire spelling. The negotiated protocol
 // field is supplied by the generated projection, not stored by Rust callers.
 template <class Type>
 void EmitClientRecord() {
  const auto name = rust_type<Type>();
  if (!ReserveType<Type>(name)) return;
  VisitRustFields<Type>([&]<class Field, class>(const auto&, const std::string&) { EmitType<Field>(); });
  output_ << "#[derive(Debug, Clone, PartialEq)]\npub struct " << name << " {\n";
  VisitRustFields<Type>([&]<class Field, class>(const auto& fact, const std::string&) {
   if (fact.member_name == "protocol_version") return;
   const std::string member(fact.member_name);
   symbols_.Reserve("struct " + name, member, NativeSource<Type>() + "." + member);
   output_ << "pub " << member << ": " << rust_type<Field>() << ",\n";
  });
  symbols_.Reserve("impl " + name, "client_value", NativeSource<Type>() + " borrowed client projection");
  output_ << "}\nimpl " << name << " { pub(crate) fn client_value(&self) -> Value { ";
  EmitClientValue<Type>("self");
  output_ << " } }\n";
 }
 template <class Type>
 void EmitClientValue(const std::string& expression) {
  if constexpr (schema::Sequence<Type>::value && !schema::ByteSequence<Type>::value) {
   output_ << "Value::Array(" << expression << ".iter().map(|item| ";
   EmitClientValue<typename schema::Sequence<Type>::value_type>("item");
   output_ << ").collect())";
  } else if constexpr (schema::ReflectedObject<Type> && !Builtin<Type>) {
   output_ << "Value::Object(vec![\n";
   VisitRustFields<Type>([&]<class Field, class>(const auto& fact, const std::string& member) {
    output_ << "(\"" << fact.member_name << "\".into(), ";
    constexpr bool client =
     std::same_as<Type, mmltk::controller::browser::Intent> || std::same_as<Type, mmltk::controller::browser::IntentField> || std::same_as<Type, mmltk::controller::browser::Interaction>;
    if (client && fact.member_name == "protocol_version")
     output_ << "BROWSER_PROTOCOL_VERSION.into_application_value()";
    else
     EmitClientValue<Field>(expression + "." + (client ? std::string(fact.member_name) : member));
    output_ << "),\n";
   });
   output_ << "])";
  } else {
   output_ << expression << ".clone().into_application_value()";
  }
 }
 struct SettingsAncestor final {
  std::string member;
  std::string create;
  bool operator==(const SettingsAncestor&) const = default;
 };
 template <class Field>
 static std::string SettingsRecordDefault() {
  if constexpr (mmltk::controller::contracts::settings_vocabulary::editable_optional_record_v<Field>)
   return "default_" + rust_relation_identifier(rust_type<typename Field::value_type>()) + "().expect(\"native settings default\")";
  else
   return {};
 }
 template <class Fact>
 static std::vector<SettingsAncestor> SettingsAncestors(const Fact& fact) {
  std::vector<SettingsAncestor> ancestors;
  fact.VisitAncestors(
   [&]<class Parent>() { ancestors.push_back({rust_identifier(reflect::materialized_member_name<Parent::pointer>(), false), SettingsRecordDefault<typename Parent::member_type>()}); });
  return ancestors;
 }
 enum class ParentAccess { Read, Write, Borrow };
 std::string EmitSettingsParent(const std::vector<SettingsAncestor>& ancestors, ParentAccess access) {
  std::string parent = "state";
  for (const auto& ancestor : ancestors) {
   parent += "." + ancestor.member;
   if (ancestor.create.empty()) continue;
   switch (access) {
    case ParentAccess::Write: parent += ".get_or_insert_with(|| " + ancestor.create + ")"; break;
    case ParentAccess::Borrow: parent += ".as_ref()?"; break;
    case ParentAccess::Read:
     output_ << "let fallback; let parent = match " << parent << ".as_ref() { Some(value) => value, None => { fallback = " << ancestor.create << "; &fallback } };\n";
     parent = "parent";
     break;
   }
  }
  return parent;
 }
 template <class Field>
 static std::string OwnedSetting(std::string expression) {
  if constexpr (mmltk::controller::contracts::settings_vocabulary::editable_optional_record_v<Field>)
   return expression + ".is_some()";
  else if constexpr (std::is_enum_v<reflect::OptionalValueT<Field>> || std::is_arithmetic_v<reflect::OptionalValueT<Field>>)
   return expression;
  else
   return expression + ".clone()";
 }
 void EmitWorkflowSettingsField(const std::string& value, const std::string_view path) {
  const auto leaf = rust_identifier(path, false);
  output_ << "WorkflowSettingsField { value: " << value << ", constraint: constraint_" << leaf << "(), edit: edit_" << leaf << " }";
 }
 void EmitPredictionSourceBinding() {
  using namespace mmltk::controller::contracts;
  const auto source = NativeSource<SourceSelectionState>();
  symbols_.Reserve("module", "PREDICTION_SOURCE_KINDS", source);
  symbols_.Reserve("module", "prediction_source_field", source);
  output_ << "pub const PREDICTION_SOURCE_KINDS: &[SourceKind] = &[";
  visit_prediction_source_fields([&]<SourceKind Kind, auto>() { output_ << "SourceKind::" << rust_identifier(reflect::enum_name(Kind), true) << ","; });
  output_ << "];\npub fn prediction_source_field(state: &GuiSettingsState, kind: SourceKind) -> Option<WorkflowSettingsField<String, &str>> { match kind {\n";
  mmltk::controller::browser::VisitPredictionSourceSettings([&]<SourceKind Kind, auto path>() {
   constexpr auto name = reflect::reflected_member_path<GuiSettingsState, path>();
   output_ << "SourceKind::" << rust_identifier(reflect::enum_name(Kind), true) << " => Some(";
   EmitWorkflowSettingsField("&state." + RustMemberPath<GuiSettingsState, path>(), name.view());
   output_ << "),\n";
  });
  output_ << "_ => None, } }\n";
 }
 enum class DraftAccess { Copy, BorrowOptional };
 template <class Group>
 void EmitWorkflowSettingsBinding(const std::string& binding, const std::string_view function, const DraftAccess access) {
  using Feature = mmltk::controller::contracts::FeatureId;
  const bool borrowed = access == DraftAccess::BorrowOptional;
  const auto source = NativeSource<Group>();
  symbols_.Reserve("module", binding, source);
  symbols_.Reserve("module", function, source);
  output_ << "pub struct " << binding << (borrowed ? "<'a>" : "") << " {\n";
  std::size_t field_count = 0U;
  VisitRustFields<Group>([&]<class Field, class>(const auto& fact, const std::string& member) {
   ++field_count;
   symbols_.Reserve("struct " + binding, member, fact.member_name);
   const auto type = rust_type<mmltk::controller::contracts::settings_vocabulary::settings_leaf_type<Field>>();
   output_ << "pub " << member << ": WorkflowSettingsField<" << type;
   if (borrowed) output_ << ", Option<&'a " << type << ">";
   output_ << ">,\n";
  });
  output_ << "}\npub fn " << function << "(feature: FeatureId, state: " << (borrowed ? "Option<&GuiSettingsState>" : "&GuiSettingsState") << ") -> Option<" << binding << (borrowed ? "<'_>" : "")
          << "> { match feature {\n";
  struct GroupPaths {
   std::vector<SettingsAncestor> ancestors;
   std::map<std::string, std::string> leaves;
  };
  std::map<Feature, GroupPaths> paths;
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const auto& fact) {
   if constexpr (std::is_base_of_v<Owner, Group>) {
    if (!fact.mutable_leaf) throw std::logic_error("immutable " + binding + " setting: " + std::string(fact.path));
    const auto member = rust_identifier(reflect::materialized_member_name<Declaration::pointer>(), false);
    const auto ancestors = SettingsAncestors(fact);
    for (std::size_t i = 0; i < fact.workflows.count; ++i) {
     auto& group = paths[fact.workflows.workflows[i]];
     if (group.leaves.empty()) group.ancestors = ancestors;
     if (group.ancestors != ancestors || !group.leaves.emplace(member, fact.path).second) throw std::logic_error("ambiguous " + binding + " setting: " + std::string(fact.path));
    }
   }
  });
  for (const auto& [feature, group] : paths) {
   const auto name = rust_identifier(reflect::enum_name(feature), true);
   if (group.leaves.size() != field_count) throw std::logic_error("incomplete " + binding + " settings for " + name);
   output_ << "FeatureId::" << name << " => {\n";
   const auto parent = EmitSettingsParent(group.ancestors, borrowed ? ParentAccess::Borrow : ParentAccess::Read);
   if (borrowed)
    output_ << "let group = state.and_then(|state| Some(&" << parent << "));\n";
   else
    output_ << "let group = &" << parent << ";\n";
   output_ << "Some(" << binding << " {\n";
   VisitRustFields<Group>([&]<class Field, class>(const auto&, const std::string& member) {
    const auto value = borrowed ? "group.map(|group| &group." + member + ")" : OwnedSetting<Field>("group." + member);
    output_ << member << ": ";
    EmitWorkflowSettingsField(value, group.leaves.at(member));
    output_ << ",\n";
   });
   output_ << "}) },\n";
  }
  output_ << "_ => None } }\n"
          << "impl " << binding << (borrowed ? "<'_>" : "") << " {\n";
  EmitFeatureApplicability("impl " + binding, "supports", source, [&](Feature workflow) { return paths.contains(workflow); });
  output_ << "}\n";
 }
 void EmitInteractionEnvelope() {
  using namespace mmltk::controller::browser;
  symbols_.Reserve("module", "encode_interaction_record", "canonical numeric interaction envelope");
  symbols_.Reserve("module", "interaction_endpoint", "canonical numeric interaction dispatch");
  output_ << "pub fn interaction_endpoint(opcode: u64) -> Option<u64> { match opcode {\n";
  visit_interaction_opcodes<ApplicationSystems>([&]<class Endpoint>(const auto opcode) { output_ << opcode << " => Some(" << Endpoint::stable_id << "),\n"; });
  output_ << "_ => None } }\n";
  output_ << "pub fn encode_interaction_record(endpoint: u64, value: &[u8], output: &mut Vec<u8>) -> Result<(), "
             "crate::protocol::ProtocolError> {\n"
             "let opcode: u64 = match endpoint {\n";
  visit_interaction_opcodes<ApplicationSystems>([&]<class Endpoint>(const auto opcode) { output_ << Endpoint::stable_id << " => " << opcode << ",\n"; });
  output_ << "_ => return Err(crate::protocol::ProtocolError(\"unknown interaction endpoint\".into())) };\n"
             "if value.len() > MAX_INTENT_VALUE_BYTES { return Err(crate::protocol::ProtocolError(\"interaction byte capacity "
             "exceeded\".into())) }\n"
             "output.clear(); crate::protocol::client_records::reserve(output, value.len() + "
             "crate::protocol::cbor::head_len(value.len() as u64) + "
          << mmltk::frameworks::serialization::BorrowedByteRecord<CompactInteraction, &CompactInteraction::value>::EncodedCapacity(0U) - 1U
          << ", MAX_RECORD_WIRE_BYTES)?;\nuse crate::protocol::cbor::head;\n";
  output_ << "head(4, " << mmltk::frameworks::serialization::reflected_cbor_member_count<CompactInteraction>() << ", output);\n";
  VisitRustFields<CompactInteraction>([&]<class Field, class>(const auto&, const std::string& member) {
   if constexpr (mmltk::frameworks::serialization::reflected_byte_sequence<Field>) {
    output_ << "head(2, " << member << ".len() as u64, output); output.extend_from_slice(" << member << ");\n";
   } else {
    output_ << "crate::protocol::client_records::Compact::compact(&" << member << ", output)?;\n";
   }
  });
  output_ << "Ok(()) }\n";
 }
 void EmitRecordPreflight() {
  using namespace mmltk::controller::browser;
  struct RecordShape final {
   std::size_t count = 0U;
   std::size_t key_bytes = 0U;
   std::string fields;
  };
  std::map<std::string, RecordShape> records;
  auto visit = [&]<class T>(this auto&& self) -> void {
   using Type = reflect::OptionalValueT<T>;
   if constexpr (schema::ReflectedObject<Type> && !Builtin<Type>) {
    const auto name = rust_type<Type>();
    if (records.contains(name)) return;
    auto& entry = records[name];
    std::ostringstream fields;
    VisitRustFields<Type>([&]<class Field, class Declaration>(const auto& fact, const std::string&) {
     using Leaf = reflect::OptionalValueT<Field>;
     ++entry.count;
     entry.key_bytes = std::max(entry.key_bytes, fact.member_name.size());
     fields << "b" << std::quoted(fact.member_name) << " => Self::";
     if constexpr (schema::ReflectedObject<Leaf> && !Builtin<Leaf>) {
      self.template operator()<Leaf>();
      fields << rust_type<Leaf>();
     } else {
      static_assert((Builtin<Leaf> || std::is_enum_v<Leaf>) && !std::same_as<Leaf, wire::Value> && !std::same_as<Leaf, wire::FlatValue>,
       "unsupported reflected server-record preflight leaf; alternative is identified by this instantiation");
      std::size_t maximum_bytes = fact.constraint.maximum_bytes;
      if constexpr (std::same_as<Leaf, std::string> || std::same_as<Leaf, std::filesystem::path> || std::same_as<Leaf, std::string_view>) {
       static_assert(reflect::materialized_member_declaration<Declaration::pointer>().constraint.maximum_bytes > 0U,
        "reflected server-record text/path leaf requires positive MaxBytes; owning field is identified "
        "by this instantiation");
      } else if constexpr (std::is_enum_v<Leaf>) {
       for (const auto enumerator : reflect::enum_entries<Leaf>()) maximum_bytes = std::max(maximum_bytes, enumerator.name.size());
      }
      fields << "Leaf { maximum_bytes: " << maximum_bytes << ", maximum_items: " << fact.constraint.maximum_items << " }";
     }
     fields << ",\n";
    });
    entry.fields = fields.str();
   }
  };
  std::ostringstream alternatives;
  std::ostringstream names;
  std::ostringstream parsers;
  std::ostringstream roots;
  std::ostringstream all;
  schema::Variant<ServerRecord>::Visit([&]<class Alternative>() {
   using Envelope = mmltk::frameworks::serialization::ReflectedVariantEnvelope<ServerRecord, Alternative>;
   static_assert(Envelope::kind.size() <= 23U, "native server-record kind exceeds the protocol preflight discriminator bound");
   const auto variant = rust_identifier(Envelope::kind, true);
   symbols_.Reserve("enum ServerRecordKind", variant, "native server record " + std::string(Envelope::kind));
   alternatives << variant << ",\n";
   all << "Self::" << variant << ", ";
   names << "Self::" << variant << " => " << std::quoted(Envelope::kind) << ",\n";
   parsers << "b" << std::quoted(Envelope::kind) << " => Some(Self::" << variant << "),\n";
   roots << "Self::" << variant << " => ";
   if constexpr (std::same_as<Alternative, Bootstrap> || std::same_as<Alternative, IntentReply> || std::same_as<Alternative, SystemEvent>) {
    // These ordinary protocol owners retain their specialized dynamic
    // payload budgets. Rust must exhaustively select those owners.
    roots << "None";
   } else {
    static_assert(schema::ReflectedObject<Alternative> && !Builtin<Alternative>, "unsupported native server-record alternative");
    EmitType<Alternative>();
    visit.template operator()<Alternative>();
    roots << "Some(ReflectedRecordPath::" << rust_type<Alternative>() << ")";
   }
   roots << ",\n";
  });
  symbols_.Reserve("module", "ServerRecordKind", "canonical server record discriminator");
  output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum ServerRecordKind {\n"
          << alternatives.str()
          << "}\nimpl ServerRecordKind {\n"
             "pub const ALL: [Self; "
          << std::variant_size_v<ServerRecord> << "] = [" << all.str()
          << "];\n"
             "pub fn parse(kind: &[u8]) -> Option<Self> { match kind {\n"
          << parsers.str()
          << "_ => None, } }\n"
             "pub fn wire_name(self) -> &'static str { match self {\n"
          << names.str()
          << "} }\n"
             "pub fn reflected_preflight(self) -> Option<ReflectedRecordPath> { match self {\n"
          << roots.str() << "} } }\n";
  symbols_.Reserve("module", "ReflectedRecordPath", "canonical server record preflight");
  output_ << "#[derive(Clone, Copy)]\npub enum ReflectedRecordPath {\n";
  for (const auto& [name, entry] : records) output_ << name << ",\n";
  output_ << "Leaf { maximum_bytes: usize, maximum_items: usize } }\n"
             "impl ReflectedRecordPath { pub fn max_collection_items(self) -> usize { match self {\n";
  for (const auto& [name, entry] : records) output_ << "Self::" << name << " => " << entry.count << ",\n";
  output_ << "Self::Leaf { maximum_items, .. } => maximum_items, } }\n"
             "pub fn max_key_bytes(self) -> usize { match self {\n";
  for (const auto& [name, entry] : records) output_ << "Self::" << name << " => " << entry.key_bytes << ",\n";
  output_ << "Self::Leaf { .. } => 0, } }\n"
             "pub fn max_leaf_bytes(self) -> usize { match self { Self::Leaf { maximum_bytes, .. } => maximum_bytes, _ => 0 } }\n"
             "pub fn map_child(self, key: &[u8]) -> Self { match self {\n";
  for (const auto& [name, entry] : records) output_ << "Self::" << name << " => match key {\n" << entry.fields << "_ => Self::Leaf { maximum_bytes: 0, maximum_items: 0 }, },\n";
  output_ << "leaf => leaf, } } }\n";
 }
 void EmitEndpoints() {
  ReserveGeneratedStruct("FieldFact", "generated request-field metadata",
   {"endpoint_id", "field_id", "name", "finite", "minimum", "maximum", "min_bytes", "max_bytes", "max_items", "presentation", "file_dialog_identity", "settings_update_values"});
  symbols_.Reserve("module", "APPLICATION_REQUEST_FIELDS", "generated request-field metadata");
  output_ << "#[derive(Debug, Clone, Copy, PartialEq)]\npub struct FieldFact { "
             "pub endpoint_id: u64, pub field_id: u64, pub name: &'static str, "
             "pub finite: bool, pub minimum: Option<f64>, pub maximum: Option<f64>, "
             "pub min_bytes: usize, pub max_bytes: usize, pub max_items: usize, pub presentation: &'static str, "
             "pub file_dialog_identity: bool, pub settings_update_values: bool }\n"
             "pub static APPLICATION_REQUEST_FIELDS: &[FieldFact] = &[\n";
  Schema::VisitEndpoints([&]<class Endpoint>() {
   if constexpr (Endpoint::signature::has_request) {
    Schema::template VisitRequestFields<Endpoint>([&]<class Owner, class Declaration>(const auto& fact) {
     output_ << "FieldFact { endpoint_id: " << Endpoint::stable_id << ", field_id: " << fact.stable_id << ", name: \"" << fact.name << "\", ";
     EmitCompactConstraintFields(output_, fact.constraint);
     output_ << ", presentation: \"" << reflect::enum_name(fact.presentation) << "\", file_dialog_identity: " << (fact.file_dialog_identity ? "true" : "false")
             << ", settings_update_values: " << (fact.settings_update_values ? "true" : "false") << " },\n";
    });
   }
  });
  output_ << "];\n";
  BindingOuterRoutingWriter writer(output_, symbols_);
  Schema::VisitEndpoints([&]<class Endpoint>() {
   const auto function = mmltk::controller::browser::application_encoder_name<Endpoint>(writer);
   symbols_.Reserve("module", function, "endpoint encoder " + std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name));
   if constexpr (Endpoint::interaction) {
    output_ << "pub fn " << function << "(request: " << rust_type<typename Endpoint::request_type>()
            << ") -> Result<crate::protocol::client_records::ScheduledInteraction, crate::protocol::ProtocolError> { "
               "Ok(crate::protocol::client_records::ScheduledInteraction { record: Interaction { endpoint_id: "
            << Endpoint::stable_id
            << ", value: crate::application_codec::ByteBuffer(crate::protocol::client_records::compact_bytes(&request)?) }, replaceable: " << (Endpoint::replaceable ? "true" : "false") << " }) }\n";
    symbols_.Reserve("module", function + "_into", "retained compact endpoint encoder " + std::string(Endpoint::name));
    output_ << "pub fn " << function << "_into(request: &" << rust_type<typename Endpoint::request_type>()
            << ", scratch: &mut Vec<u8>, output: &mut Vec<u8>) -> Result<(), crate::protocol::ProtocolError> { "
               "crate::protocol::client_records::encode_compact_interaction("
            << Endpoint::stable_id << ", request, scratch, output) }\n";
   } else {
    output_ << "pub fn " << function << "(correlation: u64";
    if constexpr (Endpoint::signature::has_request) output_ << ", request: " << rust_type<typename Endpoint::request_type>();
    output_ << ") -> EncodedApplicationIntent { EncodedApplicationIntent { endpoint: "
            << "ApplicationIntentEndpoint::" << rust_identifier(Endpoint::system_cell::name, true) << rust_identifier(Endpoint::name, true)
            << ", record: Intent { correlation, endpoint_id: " << Endpoint::stable_id << ", fields: vec![\n";
    if constexpr (Endpoint::signature::has_request) {
     Schema::template VisitRequestFields<Endpoint>([&]<class Owner, class Declaration>(const auto& fact) {
      output_ << "IntentField { field_id: " << fact.stable_id << ", value: request." << rust_identifier(fact.name, false) << ".into_application_value() },\n";
     });
    }
    output_ << "] } } }\n";
   }
  });
 }
 template <class Value>
 void EmitCompactType() {
  using Type = std::remove_cvref_t<Value>;
  namespace cbor = mmltk::frameworks::serialization;
  constexpr auto shape = cbor::compact_shape<Type>;
  static_assert(shape != cbor::CompactShape::Unsupported, "unsupported compact Rust projection");
  if constexpr (shape == cbor::CompactShape::Optional) {
   EmitCompactType<typename schema::Optional<Type>::value_type>();
  } else if constexpr (shape == cbor::CompactShape::Sequence) {
   EmitCompactType<typename schema::Sequence<Type>::value_type>();
  } else if constexpr (shape == cbor::CompactShape::Variant) {
   if (!compact_types_.insert(NativeSource<Type>()).second) return;
   schema::Variant<Type>::Visit([&]<class Alternative>() { EmitCompactType<Alternative>(); });
   output_ << "impl crate::protocol::client_records::Compact for " << rust_type<Type>()
           << " { fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), crate::protocol::ProtocolError> { "
              "crate::protocol::client_records::compact_head(4, 2, bytes)?; match self {\n";
   std::size_t opcode = 0U;
   schema::Variant<Type>::Visit([&]<class Alternative>() {
    const auto source = mmltk::frameworks::serialization::reflected_schema_type_name<Alternative>();
    output_ << "Self::" << rust_identifier(source, true) << "(value) => { crate::protocol::client_records::compact_head(0, " << opcode++
            << ", bytes)?; crate::protocol::client_records::Compact::compact(value, bytes) },\n";
   });
   output_ << "} } }\n";
  } else if constexpr (shape == cbor::CompactShape::Enum) {
   if (!compact_types_.insert(NativeSource<Type>()).second) return;
   output_ << "impl crate::protocol::client_records::Compact for " << rust_type<Type>()
           << " { fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), crate::protocol::ProtocolError> { let value: " << (std::is_signed_v<std::underlying_type_t<Type>> ? "i64" : "u64")
           << " = match self {\n";
   for (const auto entry : reflect::enum_entries<Type>()) {
    output_ << "Self::" << rust_identifier(entry.name, true) << " => ";
    if constexpr (std::is_signed_v<std::underlying_type_t<Type>>)
     output_ << static_cast<std::int64_t>(entry.value);
    else
     output_ << static_cast<std::uint64_t>(entry.value);
    output_ << ",\n";
   }
   output_ << "}; crate::protocol::client_records::Compact::compact(&value, bytes) } }\n";
  } else if constexpr (shape == cbor::CompactShape::Object) {
   if (!compact_types_.insert(NativeSource<Type>()).second) return;
   std::size_t count = 0U;
   VisitRustFields<Type>([&]<class Field, class>(const auto&, const std::string&) {
    ++count;
    EmitCompactType<Field>();
   });
   output_ << "impl crate::protocol::client_records::Compact for " << rust_type<Type>()
           << " { fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), crate::protocol::ProtocolError> { "
              "crate::protocol::client_records::compact_head(4, "
           << count << ", bytes)?;\n";
   VisitRustFields<Type>([&]<class Field, class>(const auto& fact, const std::string& member) {
    if (fact.constraint != reflect::FieldConstraint{}) {
     output_ << "(|| -> Result<(), String> {\n";
     EmitConstraint<Field>("self." + member, fact.constraint);
     output_ << "Ok(()) })().map_err(crate::protocol::ProtocolError)?;\n";
    }
    output_ << "crate::protocol::client_records::Compact::compact(&self." << member << ", bytes)?;\n";
   });
   output_ << "Ok(()) } }\n";
  }
 }
 std::set<std::string> compact_types_;
 template <class Source, class Target>
 void EmitRecordProjection(bool required, bool apply) {
  EmitType<Target>();
  bool projectable = true;
  VisitRustFields<Target>([&]<class Destination, class>(const auto&, const std::string& target) {
   bool found = false;
   VisitRustFields<Source>([&]<class Member, class>(const auto&, const std::string& source) {
    if constexpr (std::same_as<Destination, Member>) found = found || source == target;
   });
   projectable = projectable && found;
  });
  if (!projectable) {
   if (required) throw std::logic_error("declared progress projection does not match its snapshot");
   return;
  }
  output_ << "impl From<&" << rust_type<Source>() << "> for " << rust_type<Target>() << " { fn from(source: &" << rust_type<Source>() << ") -> Self { Self {\n";
  VisitRustFields<Target>([&]<class, class>(const auto&, const std::string& member) { output_ << member << ": source." << member << ".clone(),\n"; });
  output_ << "} } }\n";
  if (apply) {
   symbols_.Reserve("impl " + rust_type<Target>(), "apply_to", "canonical progress projection");
   output_ << "impl " << rust_type<Target>() << " { pub fn apply_to(&self, target: &mut " << rust_type<Source>() << ") {\n";
   VisitRustFields<Target>([&]<class, class>(const auto&, const std::string& member) { output_ << "target." << member << " = self." << member << ".clone();\n"; });
   output_ << "} }\n";
  }
 }
 // Enumerate canonical selector membership at generation time, including fixed
 // array extents and named nested fields. No runtime registry is emitted.
 template <class Record, class Visitor>
 void VisitScalarSelectors(Visitor&& visitor) {
  VisitRustFields<Record>([&]<class Field, class>(const auto& fact, const std::string&) {
   const auto selector = rust_type<Record>() + "Field::" + rust_identifier(fact.member_name, true);
   const std::string name(fact.member_name);
   if constexpr (schema::StaticArray<Field>::value) {
    for (std::size_t index = 0; index < schema::StaticArray<Field>::extent; ++index) visitor(selector + "(" + std::to_string(index) + ")", name + "[" + std::to_string(index) + "]");
   } else if constexpr (schema::ReflectedObject<Field> && !Builtin<Field>) {
    VisitScalarSelectors<Field>([&](const std::string& nested, const std::string& leaf) { visitor(selector + "(" + nested + ")", name + "." + leaf); });
   } else {
    visitor(selector, name);
   }
  });
 }
 template <class Field>
 void EmitScalarAccess(const std::string& expression) {
  if constexpr (std::same_as<Field, double>)
   output_ << "Some(" << expression << ')';
  else if constexpr (std::same_as<Field, std::optional<double>>)
   output_ << expression;
  else {
   static_assert(std::is_arithmetic_v<Field>, "unsupported scalar projection leaf");
   output_ << "None";
  }
 }
 template <class Record>
 void EmitScalarProjection() {
  const auto record_type = rust_type<Record>();
  const auto field_type = record_type + "Field";
  const auto source = NativeSource<Record>() + " scalar projection";
  if (!symbols_.Reserve("module", field_type, source)) return;
  VisitRustFields<Record>([&]<class Field, class>(const auto&, const std::string&) {
   if constexpr (schema::ReflectedObject<Field> && !Builtin<Field> && !schema::Sequence<Field>::value) EmitScalarProjection<Field>();
  });
  output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\npub enum " << field_type << " {";
  VisitRustFields<Record>([&]<class Field, class>(const auto& fact, const std::string&) {
   const auto variant = rust_identifier(fact.member_name, true);
   symbols_.Reserve("enum " + field_type, variant, source + "." + std::string(fact.member_name));
   output_ << variant;
   if constexpr (schema::StaticArray<Field>::value)
    output_ << "(usize)";
   else if constexpr (schema::ReflectedObject<Field> && !Builtin<Field>)
    output_ << '(' << rust_type<Field>() << "Field)";
   output_ << ',';
  });
  output_ << "}\n";
  std::size_t count = 0;
  VisitScalarSelectors<Record>([&](const auto&, const auto&) { ++count; });
  for (const auto symbol : {"FIELDS", "values", "value"}) symbols_.Reserve("impl " + record_type, symbol, source);
  output_ << "impl " << record_type << " {\npub const FIELDS: [(" << field_type << ", &'static str); " << count << "] = [";
  VisitScalarSelectors<Record>([&](const auto& selector, const auto& name) { output_ << '(' << selector << ',' << std::quoted(name) << "),"; });
  output_ << "];\npub fn values(&self) -> [Option<f64>; " << count << "] { Self::FIELDS.map(|(field, _)| self.value(field)) }\n"
          << "pub fn value(&self, field: " << field_type << ") -> Option<f64> { match field {\n";
  VisitRustFields<Record>([&]<class Field, class>(const auto& fact, const std::string& member) {
   output_ << field_type << "::" << rust_identifier(fact.member_name, true);
   if constexpr (schema::StaticArray<Field>::value) {
    output_ << "(index) => { let _value = self." << member << ".get(index)?; ";
    EmitScalarAccess<typename schema::StaticArray<Field>::value_type>("*_value");
    output_ << " }";
   } else if constexpr (schema::ReflectedObject<Field> && !Builtin<Field>) {
    output_ << "(field) => self." << member << ".value(field)";
   } else {
    output_ << " => ";
    EmitScalarAccess<Field>("self." + member);
   }
   output_ << ",\n";
  });
  output_ << "} }\n}\n";
 }
 void EmitImageMetadata() {
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() { EmitType<typename Projection::image_type>(); });
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
   using Image = typename Projection::image_type;
   using Control = mmltk::controller::browser::ApplicationLogicalResultT<typename Projection::snapshot_type>;
   const auto image = rust_type<Image>();
   const auto defaults = "fixture_" + rust_relation_identifier(image);
   output_ << "#[cfg(test)]\n";
   EmitDefaultFunction(defaults, "native graphics fixture " + image, Image{});
   output_ << "#[cfg(test)] impl " << image << " { pub fn fixture(control: &" << rust_type<Control>() << ", frame: VisualFrame) -> Self { Self { frame,\n";
   VisitRustFields<Image>([&]<class Target, class>(const auto&, const std::string& name) {
    if (name == "frame") return;
    VisitRustFields<Control>([&]<class Member, class>(const auto&, const std::string& member) {
     if constexpr (std::same_as<Member, Target>)
      if (member == name) output_ << member << ": control." << member << ".clone(),\n";
    });
   });
   output_ << ".." << defaults << "().expect(\"canonical image fixture\") } } }\n";
  });
  symbols_.Reserve("module", "WorkspaceImageProduct", "canonical visual source image projections");
  symbols_.Reserve("module", "decode_workspace_image_product", "canonical visual source image projections");
  output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum WorkspaceImageProduct {\n";
  Schema::VisitVisualSources(
   [&]<class Cell, std::meta::info, class Projection>() { output_ << rust_identifier(Cell::name, true) << "(std::sync::Arc<" << rust_type<typename Projection::image_type>() << ">),\n"; });
  symbols_.Reserve("module", "WorkspaceProductMetadata", "typed paired graphics metadata");
  output_ << "}\npub trait WorkspaceProductMetadata: Sized { const KIND: PresentationSourceKind; fn from_product(product: &WorkspaceImageProduct) -> Option<&std::sync::Arc<Self>>; }\n";
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
   output_ << "impl WorkspaceProductMetadata for " << rust_type<typename Projection::image_type>()
           << " { const KIND: PresentationSourceKind = PresentationSourceKind::" << rust_identifier(reflect::enum_name(Projection::kind), true)
           << "; fn from_product(product: &WorkspaceImageProduct) -> Option<&std::sync::Arc<Self>> { match product { WorkspaceImageProduct::" << rust_identifier(Cell::name, true)
           << "(value) => Some(value), _ => None } } }\n";
  });
  output_ << "pub fn decode_workspace_image_product(system_id: u64, value: Value) -> Result<WorkspaceImageProduct, String> { match system_id {\n";
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
   output_ << Cell::stable_id << " => { let image: " << rust_type<typename Projection::image_type>() << " = FromApplicationValue::from_application_transport_value(value)?;\n"
           << "if registered_presentation_source(<" << rust_type<typename Projection::image_type>() << " as WorkspaceProductMetadata>::KIND).as_ref() != Some(&image.frame.source)"
           << " { return Err(\"workspace image product source mismatch\".into()); }\n"
           << "Ok(WorkspaceImageProduct::" << rust_identifier(Cell::name, true) << "(std::sync::Arc::new(image))) },\n";
  });
  output_ << "_ => Err(\"unknown workspace image product\".into()), } }\n";
 }
 void EmitSnapshotDefaults() {
  ReserveGeneratedStruct("SnapshotDefaultFact", "canonical snapshot defaults", {"system_id", "value"});
  symbols_.Reserve("module", "application_snapshot_defaults", "canonical snapshot defaults");
  output_ << "#[derive(Debug, Clone, PartialEq)]\n"
             "pub struct SnapshotDefaultFact { pub system_id: u64, "
             "pub value: ApplicationSnapshot }\n"
             "pub fn application_snapshot_defaults() "
             "-> Result<Vec<SnapshotDefaultFact>, String> { Ok(vec![\n";
  Schema::VisitSnapshotDefaults([&]<class SystemCell, class Value>(const Value& value) {
   auto encoded = mmltk::frameworks::serialization::reflected_value(value);
   if (!encoded) throw std::logic_error("unsupported snapshot default for `" + std::string(SystemCell::name) + "`");
   output_ << "SnapshotDefaultFact { system_id: " << SystemCell::stable_id << ", value: ApplicationSnapshot::" << rust_identifier(SystemCell::name, true)
           << "(FromApplicationValue::from_application_value(";
   emit_rust_value(output_, *encoded);
   output_ << ")?) },\n";
  });
  output_ << "]) }\n";
 }
 template <class Value>
 void EmitDefaultFunction(const std::string& function, const std::string& source, const Value& value) {
  if (!symbols_.Reserve("module", function, source)) return;
  auto encoded = mmltk::frameworks::serialization::reflected_value(value);
  if (!encoded) throw std::logic_error("unsupported " + source);
  output_ << "pub fn " << function << "() -> Result<" << rust_type<Value>() << ", String> { FromApplicationValue::from_application_value(";
  emit_rust_value(output_, *encoded);
  output_ << ") }\n";
 }
 template <class Value>
 void EmitAuthoringDefault() {
  const auto type = rust_type<Value>();
  EmitDefaultFunction("default_" + rust_relation_identifier(type), "native authoring default " + type, Value{});
 }
 static std::string ValueConstraintFunction(const std::string& owner, std::string_view member) { return "constraint_" + rust_relation_identifier(owner + std::string(member)); }
 template <class Record, class Member>
 void EmitAuthoringSelector(const std::string& selector) {
  const auto record = rust_type<Record>();
  const auto value = rust_type<Member>();
  const auto source = NativeSource<Record>() + " authoring selector for " + value;
  symbols_.Reserve("module", selector, source);
  std::ostringstream variants, all, reads, writes, constraints;
  VisitRustFields<Record>([&]<class Field, class>(const auto& fact, const std::string& field) {
   if constexpr (std::same_as<Field, Member>) {
    const auto variant = rust_identifier(fact.member_name, true);
    symbols_.Reserve("enum " + selector, variant, source + "." + std::string(fact.member_name));
    variants << variant << ", ";
    all << "Self::" << variant << ", ";
    const auto arm = "Self::" + variant + " => ";
    reads << arm << "&record." << field << ",\n";
    writes << arm << "&mut record." << field << ",\n";
    if constexpr (std::is_arithmetic_v<Member>) constraints << arm << ValueConstraintFunction(record, fact.member_name) << "(),\n";
   }
  });
  output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\npub enum " << selector << " { " << variants.str() << "}\n"
          << "impl " << selector << " {\npub const ALL: &'static [Self] = &[" << all.str() << "];\n"
          << "pub fn get(self, record: &" << record << ") -> &" << value << " { match self {\n"
          << reads.str() << "} }\n"
          << "pub fn get_mut(self, record: &mut " << record << ") -> &mut " << value << " { match self {\n"
          << writes.str() << "} }\n";
  if constexpr (std::is_arithmetic_v<Member>) output_ << "pub const fn constraint(self) -> SettingsLeafConstraint { match self {\n" << constraints.str() << "} }\n";
  output_ << "}\n";
 }
 template <class Value>
 void EmitValueConstraints() {
  const auto owner = rust_type<Value>();
  reflect::visit_materialized_members<Value>([&]<class Declaration>(const auto& fact) {
   using Member = typename Declaration::member_type;
   constexpr auto policy = [] {
    if constexpr (requires { Value::template authoring_bounds<Declaration::pointer>(); })
     return Value::template authoring_bounds<Declaration::pointer>();
    else
     return reflect::policy_of_member<Declaration::pointer>();
   }();
   if constexpr ((std::is_arithmetic_v<Member> && !std::same_as<Member, bool>) || policy.maximum_items != 0 || policy.minimum_bytes != 0 || policy.maximum_bytes != 0) {
    const auto function = ValueConstraintFunction(owner, fact.member_name);
    symbols_.Reserve("module", function, "native value constraint " + owner + "." + std::string(fact.member_name));
    output_ << "pub const fn " << function << "() -> SettingsLeafConstraint { SettingsLeafConstraint { stable_field_id: " << mmltk::controller::browser::application_stable_id(owner, fact.member_name)
            << ", ";
    EmitConstraintFields(policy);
    output_ << " } }\n";
   }
  });
 }
 void EmitSettingsAccessors(const std::set<std::uint64_t>& grouped) {
  using mmltk::controller::contracts::FeatureId;
  namespace vocabulary = mmltk::controller::contracts::settings_vocabulary;
  symbols_.Reserve("module", "settings_access", "generated settings accessors");
  symbols_.Reserve("module", "settings_binding", "settings draft owner");
  symbols_.Reserve("module", "SettingsChange", "typed settings update");
  output_ << "pub mod settings_access {\n"
             "use super::{FeatureId,settings_binding};\n"
             "pub use super::settings_binding::{BoundField,Draft,FieldEdit,Workflow};\n";
  for (const auto entry : reflect::enum_entries<FeatureId>()) {
   const auto name = rust_identifier(entry.name, true);
   symbols_.Reserve("settings_access", name + "Owner", entry.name);
   symbols_.Reserve("settings_access", name + "Draft", entry.name);
   output_ << "#[derive(Debug, Clone, Copy)]\npub struct " << name << "Owner;\n"
           << "impl settings_binding::Workflow for " << name << "Owner { const FEATURE: FeatureId = FeatureId::" << name << "; }\n"
           << "pub type " << name << "Draft<'a> = settings_binding::Draft<'a," << name << "Owner>;\n";
  }
  mmltk::controller::browser::SettingsAccessorModules modules(output_);
  std::size_t leaf = 0U;
  std::size_t dialog = 0U;
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const auto& fact) {
   modules.Open(fact.path, symbols_);
   using Storage = typename Declaration::member_type;
   constexpr bool presence = vocabulary::editable_optional_record_v<Storage>;
   const auto ancestors = SettingsAncestors(fact);
   const auto member = "." + rust_identifier(reflect::materialized_member_name<Declaration::pointer>(), false);
   const auto borrowed = EmitSettingsParent(ancestors, ParentAccess::Borrow) + member;
   const auto type = rust_type<Member>();
   const bool writable = fact.mutable_leaf && !grouped.contains(fact.stable_id);
   const auto descriptor = "settings_binding::Field<" + type + "," + std::to_string(fact.stable_id) + "," + (writable ? "true" : "false") + ">";
   output_ << "use crate::generated::*;\n"
           << "pub const FIELD: " << descriptor << " = settings_binding::Field { id: " << fact.stable_id << ", leaf: &SETTINGS_LEAVES[" << leaf++ << "], constraint: constraint_"
           << rust_identifier(fact.path, false) << "(), dialog: ";
   if (fact.file_dialog)
    output_ << "Some(&FILE_DIALOGS[" << dialog++ << "])";
   else
    output_ << "None";
   output_ << ", access: settings_binding::Access { default: default_" << rust_identifier(fact.path, false) << ", read: |state| Some(";
   if constexpr (presence)
    output_ << "if " << borrowed << ".is_some() { &true } else { &false }";
   else
    output_ << "&" << borrowed;
   output_ << "), fallback: ";
   if (std::ranges::any_of(ancestors, [](const auto& ancestor) { return !ancestor.create.empty(); })) {
    output_ << "Some(|state| { ";
    const auto parent = EmitSettingsParent(ancestors, ParentAccess::Read);
    output_ << OwnedSetting<Storage>(parent + member) << " })";
   } else {
    output_ << "None";
   }
   output_ << ", present: ";
   if constexpr (presence)
    output_ << "|enabled| *enabled";
   else if constexpr (schema::Optional<Storage>::value)
    output_ << "Option::is_some";
   else
    output_ << "|_| true";
   output_ << ", prepare: |value| { ";
   EmitConstraint<Member>("value", fact.constraint);
   output_ << "Ok(SettingsFieldValue::" << rust_identifier(type, true) << "(value)) } } };\n";
   for (std::size_t index = 0U; index < fact.workflows.count; ++index) {
    const auto owner = rust_identifier(reflect::enum_name(fact.workflows.workflows[index]), true);
    output_ << "impl settings_binding::Allows<settings_access::" << owner << "Owner> for " << descriptor << " {}\n";
   }
  });
  modules.Close();
  output_ << "}\n";
 }
 void EmitSettingsHelpers(const std::set<mmltk::controller::contracts::FeatureId>& execution_owners) {
  symbols_.Reserve("module", "EXECUTION_SETTINGS_OWNERS", "reflected execution input owners");
  symbols_.Reserve("module", "ExecutionSettingsMask", "reflected execution input mask");
  output_ << "pub const EXECUTION_SETTINGS_OWNERS: [FeatureId; " << execution_owners.size() << "] = [\n";
  for (const auto owner : execution_owners) output_ << "FeatureId::" << rust_identifier(reflect::enum_name(owner), true) << ",\n";
  output_ << "];\npub type ExecutionSettingsMask = [bool; EXECUTION_SETTINGS_OWNERS.len()];\n";
  std::map<mmltk::controller::contracts::FeatureId, std::string> execution_slots;
  for (const auto owner : execution_owners) {
   const auto slot = rust_constant_identifier(reflect::enum_name(owner)) + "_EXECUTION_SLOT";
   symbols_.Reserve("module", slot, "reflected execution input " + std::string(reflect::enum_name(owner)));
   output_ << "pub const " << slot << ": usize = " << execution_slots.size() << ";\n";
   execution_slots.emplace(owner, slot);
  }
  namespace r = mmltk::backend::models::rfdetr;
  symbols_.Reserve("module", "TRAINING_MODEL_CAPACITY", "native model admission");
  output_ << "pub const TRAINING_MODEL_CAPACITY: usize = " << r::kMaximumTrainingModels << ";\n";
  for (const auto* name : {"training_pair_available", "training_worker_devices", "training_transport", "training_local_exchange"}) symbols_.Reserve("module", name, "native training worker placement");
  output_ << "pub fn training_pair_available(cards: usize) -> bool { cards == " << r::kPublicationCards
          << " }\n"
             "pub fn training_worker_devices(devices: &[i32], paired: bool) -> Vec<i32> { if paired && training_pair_available(devices.len()) {"
             "devices.iter().flat_map(|device| [*device; "
          << r::kWorkersPerCard
          << "]).collect() } else { Vec::new() } }\n"
             "pub fn training_transport(selected: TrainingTransport, cards: usize, paired: bool) -> TrainingTransport {\n"
             "if !training_pair_available(cards) { return TrainingTransport::"
          << rust_identifier(reflect::enum_name(r::training_transport(r::TrainingTransport::Ordinary, 1, false)), true) << "; } match (selected, paired) {\n";
  for (const auto entry : reflect::enum_entries<r::TrainingTransport>()) {
   for (bool paired : {false, true}) {
    const auto admitted = r::training_transport(entry.value, r::kPublicationCards, paired);
    output_ << "(TrainingTransport::" << rust_identifier(reflect::enum_name(entry.value), true) << ", " << (paired ? "true" : "false")
            << ") => TrainingTransport::" << rust_identifier(reflect::enum_name(admitted), true) << ",\n";
   }
  }
  output_ << "} }\n";
  output_ << "pub fn training_local_exchange(selected: TrainingTransport, paired: bool) -> bool { match (selected, paired) {\n";
  for (const auto entry : reflect::enum_entries<r::TrainingTransport>()) {
   for (bool paired : {false, true})
    output_ << "(TrainingTransport::" << rust_identifier(reflect::enum_name(entry.value), true) << ", " << (paired ? "true" : "false") << ") => "
            << (r::training_local_exchange(entry.value, paired) ? "true" : "false") << ",\n";
  }
  output_ << "} }\n";
  symbols_.Reserve("module", "train_scheduler_available", "native recipe admission");
  output_ << "pub fn train_scheduler_available(optimizer: TrainOptimizerKind, scheduler: TrainLrSchedulerKind) -> bool { match (optimizer, scheduler) {\n";
  for (const auto& recipe : r::kTrainRecipeCatalog) {
   for (const auto scheduler_entry : reflect::enum_entries<r::TrainLrSchedulerKind>()) {
    const auto scheduler = scheduler_entry.value;
    auto candidate = recipe;
    candidate.lr_scheduler = scheduler;
    output_ << "(TrainOptimizerKind::" << rust_identifier(reflect::enum_name(recipe.optimizer), true) << ", TrainLrSchedulerKind::" << rust_identifier(reflect::enum_name(scheduler), true) << ") => "
            << (r::train_recipe_values_valid(candidate) ? "true" : "false") << ",\n";
   }
  }
  output_ << "} }\n";
  symbols_.Reserve("module", "effective_train_final_policy", "native final policy admission");
  output_ << "pub fn effective_train_final_policy(configuration: &TrainLaneConfiguration) -> TrainFinalPolicy { configuration.finalpolicy.unwrap_or(match configuration.mode {\n";
  for (const auto lane_entry : reflect::enum_entries<r::TrainLaneMode>()) {
   const auto mode = lane_entry.value;
   r::TrainLaneConfiguration configuration;
   configuration.mode = mode;
   output_ << "TrainLaneMode::" << rust_identifier(reflect::enum_name(mode), true) << " => TrainFinalPolicy::" << rust_identifier(reflect::enum_name(r::effective_final_policy(configuration)), true)
           << ",\n";
  }
  output_ << "}) }\n";
  ReserveGeneratedStruct("SettingsLeafFact", "generated settings-leaf metadata",
   {"stable_field_id", "path", "owner", "member", "mutable_leaf", "execution_slot", "workflows", "catalog_provider", "has_file_dialog", "finite", "minimum", "maximum", "minimum_bytes",
    "maximum_bytes", "maximum_items"});
  ReserveGeneratedStruct("SettingsLeafConstraint", "generated typed settings constraint", {"stable_field_id", "finite", "minimum", "maximum", "minimum_bytes", "maximum_bytes", "maximum_items"});
  symbols_.Reserve("module", "SETTINGS_LEAVES", "generated settings-leaf metadata");
  symbols_.Reserve("module", "SETTINGS_UPDATE_CAPACITY", "generated settings update capacity");
  output_ << "pub const SETTINGS_UPDATE_CAPACITY: usize = " << mmltk::controller::contracts::kMaxSettingsUpdates << ";\n";
  symbols_.Reserve("module", "SETTINGS_EDIT_CAPACITY", "generated settings edit capacity");
  output_ << "pub const SETTINGS_EDIT_CAPACITY: usize = " << mmltk::controller::contracts::settings_vocabulary::mutable_leaf_count<Settings>() << ";\n";
  output_ << "#[derive(Debug, Clone, Copy, PartialEq)]\n"
             "pub struct SettingsLeafFact { pub stable_field_id: u64, "
             "pub path: &'static str, pub owner: &'static str, pub member: &'static str, pub mutable_leaf: bool, pub execution_slot: Option<usize>, "
             "pub workflows: &'static [FeatureId], "
             "pub catalog_provider: Option<&'static str>, "
             "pub has_file_dialog: bool, pub finite: bool, "
             "pub minimum: Option<f64>, pub maximum: Option<f64>, "
             "pub minimum_bytes: usize, pub maximum_bytes: usize, "
             "pub maximum_items: usize }\n"
             "#[derive(Debug, Clone, Copy, PartialEq)]\n"
             "pub struct SettingsLeafConstraint { pub stable_field_id: u64, "
             "pub finite: bool, pub minimum: Option<f64>, "
             "pub maximum: Option<f64>, pub minimum_bytes: usize, "
             "pub maximum_bytes: usize, pub maximum_items: usize }\n"
             "pub static SETTINGS_LEAVES: &[SettingsLeafFact] = &[\n";
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const mmltk::controller::browser::ApplicationSettingsLeafFact& fact) {
   output_ << "SettingsLeafFact { stable_field_id: " << fact.stable_id << ", path: \"" << fact.path << "\", owner: \"" << mmltk::frameworks::serialization::reflected_schema_type_name<Owner>()
           << "\", member: \"" << reflect::materialized_member_name<Declaration::pointer>() << "\", mutable_leaf: " << (fact.mutable_leaf ? "true" : "false") << ", workflows: &[";
   for (std::size_t index = 0U; index < fact.workflows.count; ++index) {
    if (index != 0U) output_ << ", ";
    output_ << "FeatureId::" << rust_identifier(reflect::enum_name(fact.workflows.workflows[index]), true);
   }
   output_ << "], execution_slot: ";
   if (fact.execution_input)
    output_ << "Some(" << execution_slots.at(fact.workflows.workflows[0]) << ")";
   else
    output_ << "None";
   output_ << ", catalog_provider: ";
   if (fact.catalog_provider.empty())
    output_ << "None";
   else
    output_ << "Some(\"" << fact.catalog_provider << "\")";
   output_ << ", has_file_dialog: " << (fact.file_dialog ? "true" : "false") << ", ";
   EmitConstraintFields(fact.constraint);
   output_ << " },\n";
  });
  output_ << "];\n";
  symbols_.Reserve("module", "SettingsFieldValue", "generated settings identity value");
  symbols_.Reserve("module", "SettingsFieldApplyError", "generated settings identity error");
  symbols_.Reserve("module", "read_settings_field", "generated settings identity read");
  symbols_.Reserve("module", "apply_settings_field", "generated settings identity apply");
  std::map<std::string, std::string> settings_value_variants;
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const auto&) {
   EmitType<Member>();
   const auto type = rust_type<Member>();
   settings_value_variants.try_emplace(type, rust_identifier(type, true));
  });
  output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum SettingsFieldValue {\n";
  for (const auto& [type, variant] : settings_value_variants) output_ << "    " << variant << "(" << type << "),\n";
  const auto settings_type = rust_type<Settings>();
  output_ << "}\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n"
             "pub enum SettingsFieldApplyError { UnknownField, ImmutableField, TypeMismatch }\n"
          << "pub fn read_settings_field(state: &" << settings_type
          << ", stable_field_id: u64) "
             "-> Result<SettingsFieldValue, SettingsFieldApplyError> { match stable_field_id {\n";
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const auto& fact) {
   const auto& variant = settings_value_variants.at(rust_type<Member>());
   output_ << fact.stable_id << " => { ";
   const auto parent = EmitSettingsParent(SettingsAncestors(fact), ParentAccess::Read);
   const auto member = rust_identifier(reflect::materialized_member_name<Declaration::pointer>(), false);
   output_ << "Ok(SettingsFieldValue::" << variant << "(" << OwnedSetting<typename Declaration::member_type>(parent + "." + member) << ")) },\n";
  });
  output_ << "_ => Err(SettingsFieldApplyError::UnknownField), } }\n"
          << "pub fn apply_settings_field(state: &mut " << settings_type
          << ", stable_field_id: u64, "
             "value: SettingsFieldValue) -> Result<SettingsChange, SettingsFieldApplyError> {\n"
             "match stable_field_id {\n";
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const auto& fact) {
   output_ << fact.stable_id << " => ";
   if (!fact.mutable_leaf) {
    output_ << "Err(SettingsFieldApplyError::ImmutableField),\n";
    return;
   }
   const auto& variant = settings_value_variants.at(rust_type<Member>());
   output_ << "match value { SettingsFieldValue::" << variant << "(typed) => Ok(edit_" << rust_identifier(fact.path, false) << "(state, typed)), _ => Err(SettingsFieldApplyError::TypeMismatch) },\n";
  });
  output_ << "_ => Err(SettingsFieldApplyError::UnknownField), } }\n";
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const auto& fact) {
   const auto constraint_function = "constraint_" + rust_identifier(fact.path, false);
   symbols_.Reserve("module", constraint_function, "settings constraint " + std::string(fact.path));
   output_ << "pub const fn " << constraint_function
           << "() -> SettingsLeafConstraint { "
              "SettingsLeafConstraint { stable_field_id: "
           << fact.stable_id << ", ";
   EmitConstraintFields(fact.constraint);
   output_ << " } }\n";
   if (!fact.mutable_leaf) return;
   const auto field = mmltk::controller::browser::settings_accessor(fact.path);
   const auto function = "update_" + rust_identifier(fact.path, false);
   symbols_.Reserve("module", function, "settings leaf " + std::string(fact.path));
   output_ << "pub fn " << function << "(value: " << rust_type<Member>() << ") -> SettingsValueUpdate { " << field << ".change(value).into_wire() }\n";
   const auto edit_function = "edit_" + rust_identifier(fact.path, false);
   symbols_.Reserve("module", edit_function, "settings draft leaf " + std::string(fact.path));
   output_ << "pub fn " << edit_function << "(state: &mut " << settings_type << ", value: " << rust_type<Member>() << ") -> SettingsChange { ";
   const auto parent = EmitSettingsParent(SettingsAncestors(fact), ParentAccess::Write);
   const auto target = parent + "." + rust_identifier(reflect::materialized_member_name<Declaration::pointer>(), false);
   using Storage = typename Declaration::member_type;
   if constexpr (mmltk::controller::contracts::settings_vocabulary::editable_optional_record_v<Storage>)
    output_ << "let slot = &mut " << target << "; if value { slot.get_or_insert_with(|| " << SettingsRecordDefault<Storage>() << "); } else { *slot = None; } ";
   else
    output_ << target << " = " << OwnedSetting<Storage>("value") << "; ";
   output_ << field << ".change(value) }\n";
  });
  EmitValueConstraints<mmltk::backend::models::rfdetr::TrainModelSettings>();
  EmitValueConstraints<mmltk::backend::models::rfdetr::TrainLaneConfiguration>();
  namespace live = mmltk::backend::media::live;
  namespace imaging = mmltk::backend::imaging;
  EmitAuthoringDefault<live::LiveClassOverride>();
  EmitAuthoringDefault<live::LivePolicyRegion>();
  EmitAuthoringDefault<live::LiveCropRule>();
  EmitAuthoringDefault<live::LiveAssistLayer>();
  EmitAuthoringDefault<imaging::ImageAssistRecipe>();
  EmitValueConstraints<live::LiveDetectionPolicy>();
  EmitValueConstraints<live::LiveClassOverride>();
  EmitValueConstraints<live::LiveAssistLayer>();
  const auto polarity = rust_type<imaging::AssistPolarity>();
  symbols_.Reserve("module", "live_assist_suppresses_color", "native color suppression semantics");
  output_ << "pub const fn live_assist_suppresses_color(effect: " << polarity << ", color: bool) -> bool { match (effect, color) {\n";
  for (const auto entry : reflect::enum_entries<imaging::AssistPolarity>())
   for (const bool color : {false, true})
    output_ << "(" << polarity << "::" << rust_identifier(entry.name, true) << ", " << (color ? "true" : "false") << ") => "
            << (live::LiveAssistLayer::suppresses_color(entry.value, color) ? "true" : "false") << ",\n";
  output_ << "} }\n";
  EmitValueConstraints<live::LiveAssistPreview>();
  EmitValueConstraints<mmltk::controller::AnnotationAssistRequest>();
  EmitValueConstraints<imaging::AnnotationColor>();
  EmitAuthoringSelector<imaging::AnnotationColor, float>("AnnotationColorChannel");
  EmitAuthoringSelector<mmltk::controller::contracts::AnnotationColorRange, imaging::AnnotationColor>("AnnotationColorRangeMember");
  EmitAuthoringSelector<imaging::AssistColorSelection, imaging::AnnotationColor>("AssistColorMember");
  EmitValueConstraints<imaging::AssistEdgeSelection>();
  EmitValueConstraints<imaging::AssistHintFill>();
  EmitValueConstraints<imaging::ImageAssistRecipe>();
  const auto algorithm = rust_type<imaging::AssistEdgeAlgorithm>();
  symbols_.Reserve("module", "assist_edge_kernels", "native edge kernel admission");
  output_ << "pub const fn assist_edge_kernels(algorithm: " << algorithm << ") -> &'static [u8] { match algorithm {\n";
  for (const auto entry : reflect::enum_entries<imaging::AssistEdgeAlgorithm>()) {
   output_ << algorithm << "::" << rust_identifier(entry.name, true) << " => &[";
   for (const auto kernel : imaging::AssistEdgeSelection::kernels(entry.value)) output_ << static_cast<unsigned>(kernel) << ",";
   output_ << "],\n";
  }
  output_ << "} }\n";
 }
 void EmitRequestDefaults() {
  ReserveGeneratedStruct("RequestDefaultFact", "canonical request defaults", {"endpoint_id", "field_id", "path", "value"});
  symbols_.Reserve("module", "RequestDefault", "canonical request defaults");
  symbols_.Reserve("module", "application_request_defaults", "canonical request defaults");
  output_ << "#[derive(Debug, Clone, PartialEq)]\n"
             "pub enum RequestDefault {\n";
  Schema::VisitEndpoints([&]<class Endpoint>() {
   Schema::template VisitRequestDefaults<Endpoint>([&]<class Owner, class Declaration, class Member>(const auto& fact, const Member&) {
    EmitType<Member>();
    const auto variant = rust_identifier(std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name) + "." + std::string(fact.name), true);
    symbols_.Reserve("enum RequestDefault", variant, "request default " + std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name) + "." + std::string(fact.name));
    output_ << "    " << variant << "(" << rust_type<Member>() << "),\n";
   });
  });
  output_ << "}\n#[derive(Debug, Clone, PartialEq)]\n"
             "pub struct RequestDefaultFact { pub endpoint_id: u64, "
             "pub field_id: u64, pub path: &'static str, "
             "pub value: RequestDefault }\n";
  Schema::VisitEndpoints([&]<class Endpoint>() {
   Schema::template VisitRequestDefaults<Endpoint>([&]<class Owner, class Declaration, class Member>(const auto& fact, const Member& value) {
    const std::string path = std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name) + "." + std::string(fact.name);
    EmitDefaultFunction("default_request_" + rust_identifier(path, false), "request default " + path, value);
   });
  });
  output_ << "pub fn application_request_defaults() "
             "-> Result<Vec<RequestDefaultFact>, String> { Ok(vec![\n";
  Schema::VisitEndpoints([&]<class Endpoint>() {
   Schema::template VisitRequestDefaults<Endpoint>([&]<class Owner, class Declaration, class Member>(const auto& fact, const Member&) {
    const std::string path = std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name) + "." + std::string(fact.name);
    output_ << "RequestDefaultFact { endpoint_id: " << fact.endpoint_id << ", field_id: " << fact.stable_id << ", path: " << std::quoted(path)
            << ", value: RequestDefault::" << rust_identifier(path, true) << "(default_request_" << rust_identifier(path, false) << "()?) },\n";
   });
  });
  output_ << "]) }\n";
 }
 void EmitDefaults() {
  ReserveGeneratedStruct("SettingsDefaultFact", "canonical settings defaults", {"stable_field_id", "path", "value"});
  symbols_.Reserve("module", "SettingsDefault", "canonical settings defaults");
  symbols_.Reserve("module", "application_settings_defaults", "canonical settings defaults");
  Schema::VisitApplicationSettingsDefaults([&]<class Owner, class Declaration, class Member>(const auto&, const Member&) { EmitType<Member>(); });
  output_ << "#[derive(Debug, Clone, PartialEq)]\n"
             "pub enum SettingsDefault {\n";
  Schema::VisitApplicationSettingsDefaults([&]<class Owner, class Declaration, class Member>(const mmltk::controller::browser::ApplicationSettingsDefaultFact& fact, const Member&) {
   const auto variant = rust_identifier(fact.path, true);
   symbols_.Reserve("enum SettingsDefault", variant, "settings default " + std::string(fact.path));
   output_ << "    " << variant << "(" << rust_type<Member>() << "),\n";
  });
  output_ << "}\n#[derive(Debug, Clone, PartialEq)]\n"
             "pub struct SettingsDefaultFact { pub stable_field_id: u64, "
             "pub path: &'static str, pub value: SettingsDefault }\n";
  Schema::VisitApplicationSettingsDefaults([&]<class Owner, class Declaration, class Member>(const mmltk::controller::browser::ApplicationSettingsDefaultFact& fact, const Member& value) {
   EmitDefaultFunction("default_" + rust_identifier(fact.path, false), "settings default " + std::string(fact.path), value);
  });
  output_ << "pub fn application_settings_defaults() "
             "-> Result<Vec<SettingsDefaultFact>, String> { Ok(vec![\n";
  Schema::VisitApplicationSettingsDefaults([&]<class Owner, class Declaration, class Member>(const mmltk::controller::browser::ApplicationSettingsDefaultFact& fact, const Member&) {
   output_ << "SettingsDefaultFact { stable_field_id: " << fact.stable_id << ", path: " << std::quoted(fact.path) << ", value: SettingsDefault::" << rust_identifier(fact.path, true) << "(default_"
           << rust_identifier(fact.path, false) << "()?) },\n";
  });
  output_ << "]) }\n";
 }
 template <class Value>
 void EmitCatalogDependencies() {
  using Type = std::remove_cvref_t<Value>;
  static_assert(schema::catalog_boundary_projectable<Type>(), "catalog dependency is outside the canonical static catalog category");
  if constexpr (schema::Optional<Type>::value) {
   EmitCatalogDependencies<typename schema::Optional<Type>::value_type>();
  } else if constexpr (schema::Sequence<Type>::value) {
   EmitCatalogDependencies<typename schema::Sequence<Type>::value_type>();
  } else if constexpr (std::is_enum_v<Type>) {
   EmitType<Type>();
  } else if constexpr (schema::ReflectedObject<Type> && !std::same_as<Type, std::string> && !std::same_as<Type, std::filesystem::path>) {
   EmitType<Type>();
  }
 }
 template <class Provider, class Relation>
 void EmitRelationValueOperations() {
  const std::string source = NativeSource<Provider>() + " value relation";
  const std::string provider_name = rust_identifier(reflect::type_name<Provider>(), true);
  const std::string field_type = provider_name + "RelationField";
  const std::string value_type = rust_type<typename Relation::destination_type>();
  const std::string value_prefix = rust_relation_identifier(reflect::type_name<typename Relation::destination_type>());
  const std::string override_type = rust_type<typename Relation::override_state_type>();
  const std::string rows_name = rust_constant_identifier(reflect::type_name<Provider>());
  // One implementation per value type, independent of every settings-root path.
  if (!symbols_.Reserve("module", "select_" + value_prefix, source)) return;
  symbols_.Reserve("module", field_type, source);
  symbols_.Reserve("impl " + field_type, "bit", source);
  for (const auto method : {"overridden", "set_override", "clear_override"}) symbols_.Reserve("impl " + override_type, method, source);
  constexpr auto selector = reflect::reflected_member_path<typename Relation::destination_type, Relation::destination_selector>();
  constexpr auto source_selector = reflect::reflected_member_path<typename Relation::source_type, Relation::source_selector>();
  constexpr auto overrides = reflect::reflected_member_path<typename Relation::destination_type, Relation::destination_override_state>();
  const auto visit_fields = [&]<class Visitor>(Visitor&& visitor) {
   Relation::VisitMembers([&]<class Entry>() {
    constexpr auto path = reflect::reflected_member_path<typename Relation::destination_type, Entry::destination>();
    constexpr auto terminal = std::remove_cvref_t<decltype(Entry::destination)>::terminal_member;
    const auto variant = rust_identifier(reflect::materialized_member_name<terminal>(), true);
    visitor.template operator()<Entry>(path, variant, value_prefix + "_" + rust_identifier(path.view(), false));
   });
  };
  output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum " << field_type << " {\n";
  visit_fields([&]<class Entry>(const auto& path, const auto& variant, const auto&) {
   symbols_.Reserve("enum " + field_type, variant, source + " " + std::string(path.view()));
   output_ << variant << ",\n";
  });
  output_ << "}\nimpl " << field_type << " { fn bit(self) -> u16 { match self {\n";
  std::size_t ordinal = 0U;
  visit_fields([&]<class Entry>(const auto&, const auto& variant, const auto&) { output_ << "Self::" << variant << " => " << (std::uint16_t{1U} << ordinal++) << "u16,\n"; });
  output_ << "} } }\nimpl " << override_type << " {\n"
          << "pub fn overridden(&self, field: " << field_type << ") -> bool { self.0 & field.bit() != 0 }\n"
          << "fn set_override(&mut self, field: " << field_type << ") { self.0 |= field.bit(); }\n"
          << "fn clear_override(&mut self, field: " << field_type << ") { self.0 &= !field.bit(); }\n}\n";
  visit_fields([&]<class Entry>(const auto& path, const auto& variant, const auto& suffix) {
   using Field = reflect::accessor_value_t<typename Relation::destination_type, Entry::destination>;
   constexpr auto source_path = reflect::reflected_member_path<typename Relation::source_type, Entry::source>();
   for (const auto operation : {"effective_", "edit_", "reset_"}) symbols_.Reserve("module", operation + suffix, source + " " + std::string(path.view()));
   output_ << "pub fn effective_" << suffix << "(state: &" << value_type << ") -> " << rust_type<Field>() << " { if state";
   emit_rust_field_access(output_, overrides.view());
   output_ << ".overridden(" << field_type << "::" << variant << ") { state";
   emit_rust_field_access(output_, path.view());
   output_ << ".clone() } else { " << rows_name << ".iter().find(|row| row";
   emit_rust_field_access(output_, source_selector.view());
   output_ << " == state";
   emit_rust_field_access(output_, selector.view());
   output_ << ").unwrap_or(&" << rows_name << "[0])";
   emit_rust_field_access(output_, source_path.view());
   output_ << ".clone() } }\n";
   output_ << "pub fn edit_" << suffix << "(state: &mut " << value_type << ", value: " << rust_type<Field>() << ") { state";
   emit_rust_field_access(output_, path.view());
   output_ << " = value; state";
   emit_rust_field_access(output_, overrides.view());
   output_ << ".set_override(" << field_type << "::" << variant << "); }\n";
   output_ << "pub fn reset_" << suffix << "(state: &mut " << value_type << ") { state";
   emit_rust_field_access(output_, overrides.view());
   output_ << ".clear_override(" << field_type << "::" << variant << "); let value = effective_" << suffix << "(state); state";
   emit_rust_field_access(output_, path.view());
   output_ << " = value; }\n";
  });
  symbols_.Reserve("module", "reset_" + value_prefix, source);
  using SelectorValue = reflect::accessor_value_t<typename Relation::destination_type, Relation::destination_selector>;
  output_ << "pub fn select_" << value_prefix << "(state: &mut " << value_type << ", value: " << rust_type<SelectorValue>() << ") { state";
  emit_rust_field_access(output_, selector.view());
  output_ << " = value;\n";
  visit_fields([&]<class Entry>(const auto& path, const auto&, const auto& suffix) {
   output_ << "state";
   emit_rust_field_access(output_, path.view());
   output_ << " = effective_" << suffix << "(state);\n";
  });
  output_ << "}\npub fn reset_" << value_prefix << "(state: &mut " << value_type << ") {\n";
  visit_fields([&]<class Entry>(const auto&, const auto&, const auto& suffix) { output_ << "reset_" << suffix << "(state);\n"; });
  output_ << "}\n";
  const std::string edit_type = value_type + "Edit";
  constexpr auto selector_member = std::remove_cvref_t<decltype(Relation::destination_selector)>::terminal_member;
  const auto selector_variant = rust_identifier(reflect::materialized_member_name<selector_member>(), true);
  symbols_.Reserve("module", edit_type, source);
  for (const auto& variant : {selector_variant, std::string("Clear"), std::string("Reset")}) symbols_.Reserve("enum " + edit_type, variant, source);
  symbols_.Reserve("impl " + edit_type, "apply", source);
  output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum " << edit_type << " {\n" << selector_variant << "(" << rust_type<SelectorValue>() << "),\n";
  visit_fields([&]<class Entry>(const auto& path, const auto& variant, const auto&) {
   using Field = reflect::accessor_value_t<typename Relation::destination_type, Entry::destination>;
   symbols_.Reserve("enum " + edit_type, variant, source + " " + std::string(path.view()));
   output_ << variant << "(" << rust_type<Field>() << "),\n";
  });
  output_ << "Clear(" << field_type << "), Reset,\n}\nimpl " << edit_type << " { pub fn apply(self, state: &mut " << value_type << ") { match self {\n"
          << "Self::" << selector_variant << "(value) => select_" << value_prefix << "(state, value),\n";
  visit_fields([&]<class Entry>(const auto&, const auto& variant, const auto& suffix) { output_ << "Self::" << variant << "(value) => edit_" << suffix << "(state, value),\n"; });
  output_ << "Self::Clear(field) => match field {\n";
  visit_fields([&]<class Entry>(const auto&, const auto& variant, const auto& suffix) { output_ << field_type << "::" << variant << " => reset_" << suffix << "(state),\n"; });
  output_ << "}, Self::Reset => reset_" << value_prefix << "(state),\n} } }\n";
 }
 std::set<std::uint64_t> EmitSettingsRelations() {
  std::set<std::uint64_t> grouped;
  ReserveGeneratedStruct("SettingsRelationFact", "canonical typed settings relations", {"stable_field_id", "source_path", "destination_path"});
  output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n"
             "pub struct SettingsRelationFact { pub stable_field_id: u64, "
             "pub source_path: &'static str, pub destination_path: &'static str }\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto&) {
   if constexpr (reflect::HasCatalogProviderRelation<Provider>) {
    using Relation = reflect::catalog_provider_relation<Provider>;
    EmitRelationValueOperations<Provider, Relation>();
    const std::string facts_name = rust_constant_identifier(reflect::type_name<Provider>()) + "_RELATION";
    symbols_.Reserve("module", facts_name, NativeSource<Provider>() + " settings relation facts");
    output_ << "pub static " << facts_name << ": &[SettingsRelationFact] = &[\n";
    Schema::template VisitSettingsRelations<Settings>([&]<class PathProvider, class PathRelation, auto Selector>() {
     if constexpr (std::same_as<Provider, PathProvider>) {
      Relation::VisitMembers([&]<class Entry>() {
       constexpr auto destination = reflect::rebase_member_path<Settings, typename Relation::destination_type>(Selector, Entry::destination);
       constexpr auto path = reflect::reflected_member_path<Settings, destination>();
       constexpr auto source = reflect::reflected_member_path<typename Relation::source_type, Entry::source>();
       output_ << "SettingsRelationFact { stable_field_id: " << mmltk::controller::browser::application_settings_field_stable_id(path.view()) << ", source_path: " << std::quoted(source.view())
               << ", destination_path: " << std::quoted(path.view()) << " },\n";
      });
     }
    });
    output_ << "];\n";
   }
  });
  Schema::template VisitSettingsRelations<Settings>([&]<class Provider, class Relation, auto Selector>() {
   constexpr auto selector = reflect::reflected_member_path<Settings, Selector>();
   grouped.insert(mmltk::controller::browser::application_settings_field_stable_id(selector.view()));
   const auto separator = selector.view().rfind('.');
   const auto parent = separator == std::string_view::npos ? std::string_view{} : selector.view().substr(0U, separator);
   const std::string value_prefix = rust_relation_identifier(reflect::type_name<typename Relation::destination_type>());
   const std::string source = NativeSource<Provider>() + " settings relation " + std::string(parent);
   Relation::VisitMembers([&]<class Entry>() {
    using Field = reflect::accessor_value_t<typename Relation::destination_type, Entry::destination>;
    constexpr auto destination = reflect::rebase_member_path<Settings, typename Relation::destination_type>(Selector, Entry::destination);
    constexpr auto path = reflect::reflected_member_path<Settings, destination>();
    constexpr auto relative = reflect::reflected_member_path<typename Relation::destination_type, Entry::destination>();
    const auto suffix = rust_identifier(path.view(), false);
    grouped.insert(mmltk::controller::browser::application_settings_field_stable_id(path.view()));
    const auto field = mmltk::controller::browser::settings_accessor(path.view());
    const auto value_suffix = value_prefix + "_" + rust_identifier(relative.view(), false);
    symbols_.Reserve("module", "edit_relation_" + suffix, source + " " + std::string(relative.view()));
    symbols_.Reserve("module", "clear_relation_" + suffix, source + " " + std::string(relative.view()));
    output_ << "pub fn edit_relation_" << suffix << "(state: &mut " << rust_type<Settings>() << ", value: " << rust_type<Field>() << ") -> SettingsChange { edit_" << value_suffix << "(&mut state";
    emit_rust_field_access(output_, parent);
    output_ << ", value.clone()); " << field << ".change(value) }\n";
    output_ << "pub fn clear_relation_" << suffix << "(state: &mut " << rust_type<Settings>() << ") -> SettingsChange { reset_" << value_suffix << "(&mut state";
    emit_rust_field_access(output_, parent);
    output_ << "); SettingsChange { field: " << field << ".leaf, value: Value::Null } }\n";
   });
   const std::string reset = "reset_relation_" + (parent.empty() ? value_prefix : rust_identifier(parent, false));
   symbols_.Reserve("module", reset, source);
   output_ << "pub fn " << reset << "(state: &mut " << rust_type<Settings>() << ") -> [SettingsChange; " << Relation::member_count << "] { [\n";
   Relation::VisitMembers([&]<class Entry>() {
    constexpr auto destination = reflect::rebase_member_path<Settings, typename Relation::destination_type>(Selector, Entry::destination);
    constexpr auto path = reflect::reflected_member_path<Settings, destination>();
    output_ << "clear_relation_" << rust_identifier(path.view(), false) << "(state),\n";
   });
   output_ << "] }\n";
   const std::string edit_type = rust_type<typename Relation::destination_type>() + "Edit";
   const std::string field_type = rust_identifier(reflect::type_name<Provider>(), true) + "RelationField";
   const std::string edit_function = "edit_relation_" + (parent.empty() ? value_prefix : rust_identifier(parent, false));
   constexpr auto selector_member = std::remove_cvref_t<decltype(Relation::destination_selector)>::terminal_member;
   const auto selector_variant = rust_identifier(reflect::materialized_member_name<selector_member>(), true);
   symbols_.Reserve("module", edit_function, source);
   output_ << "pub fn " << edit_function << "(state: &mut " << rust_type<Settings>() << ", edit: " << edit_type << ") -> Vec<SettingsChange> { match edit {\n"
           << edit_type << "::" << selector_variant << "(value) => { select_" << value_prefix << "(&mut state";
   emit_rust_field_access(output_, parent);
   output_ << ", value.clone()); vec![" << mmltk::controller::browser::settings_accessor(selector.view()) << ".change(value)] },\n";
   const auto visit_edits = [&]<class Visitor>(Visitor&& visitor) {
    Relation::VisitMembers([&]<class Entry>() {
     constexpr auto destination = reflect::rebase_member_path<Settings, typename Relation::destination_type>(Selector, Entry::destination);
     constexpr auto path = reflect::reflected_member_path<Settings, destination>();
     constexpr auto terminal = std::remove_cvref_t<decltype(Entry::destination)>::terminal_member;
     visitor(rust_identifier(reflect::materialized_member_name<terminal>(), true), rust_identifier(path.view(), false));
    });
   };
   visit_edits([&](const auto& variant, const auto& suffix) { output_ << edit_type << "::" << variant << "(value) => vec![edit_relation_" << suffix << "(state, value)],\n"; });
   output_ << edit_type << "::Clear(field) => vec![match field {\n";
   visit_edits([&](const auto& variant, const auto& suffix) { output_ << field_type << "::" << variant << " => clear_relation_" << suffix << "(state),\n"; });
   output_ << "}], " << edit_type << "::Reset => " << reset << "(state).into(),\n} }\n";
  });
  return grouped;
 }
 void EmitCatalogs() {
  ReserveGeneratedStruct("CatalogProviderFact", "canonical catalog providers", {"stable_id", "identity", "name", "row_type", "row_count"});
  ReserveGeneratedStruct("CatalogRowFact", "canonical catalog rows", {"provider_id", "stable_id", "key", "index"});
  ReserveGeneratedStruct("CatalogValueFact", "canonical typed catalog rows", {"provider_id", "stable_id", "key", "value"});
  symbols_.Reserve("module", "ApplicationCatalogRow", "canonical typed catalog rows");
  symbols_.Reserve("module", "application_catalog_rows", "canonical typed catalog rows");
  symbols_.Reserve("module", "decode_application_catalog_row", "canonical typed catalog rows");
  symbols_.Reserve("module", "CATALOG_PROVIDERS", "canonical catalog providers");
  symbols_.Reserve("module", "CATALOG_ROWS", "canonical catalog rows");
  ReserveGeneratedStruct("FileDialogFact", "canonical file-dialog projection", {"stable_field_id", "title", "filter", "pattern", "field_path", "workflows", "mode"});
  symbols_.Reserve("module", "FILE_DIALOGS", "canonical file-dialog projection");
  output_ << "\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n"
             "pub struct CatalogProviderFact { pub stable_id: u64, "
             "pub identity: &'static str, pub name: &'static str, "
             "pub row_type: &'static str, pub row_count: usize }\n"
             "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n"
             "pub struct CatalogRowFact { pub provider_id: u64, "
             "pub stable_id: u64, pub key: &'static str, "
             "pub index: usize }\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const mmltk::controller::browser::ApplicationCatalogProviderFact& provider) {
   EmitCatalogDependencies<Row>();
   const std::string static_name = rust_constant_identifier(provider.name);
   symbols_.Reserve("module", static_name, "catalog provider " + std::string(provider.name));
   output_ << "pub static " << static_name << ": &[" << rust_type<Row>() << "] = &[\n";
   Schema::template VisitCatalogRows<Provider>([&]<class ActualProvider, class ActualRow>(const auto&, const ActualRow& row) {
    emit_catalog_value(output_, row);
    output_ << ",\n";
   });
   output_ << "];\n";
  });
  output_ << "#[derive(Debug, Clone, PartialEq)]\n"
             "pub enum ApplicationCatalogRow {\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto& provider) {
   const auto variant = rust_identifier(provider.name, true);
   symbols_.Reserve("enum ApplicationCatalogRow", variant, "catalog provider " + std::string(provider.name));
   output_ << "    " << variant << "(" << rust_type<Row>() << "),\n";
  });
  output_ << "}\nimpl IntoApplicationValue for ApplicationCatalogRow { "
             "fn into_application_value(self) -> Value { match self {\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto& provider) {
   const auto variant = rust_identifier(provider.name, true);
   output_ << "Self::" << variant << "(value) => value.into_application_value(),\n";
  });
  output_ << "} } }\npub fn decode_application_catalog_row(provider_id: u64, value: Value) "
             "-> Result<ApplicationCatalogRow, String> { match provider_id {\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto& provider) {
   output_ << provider.stable_id << " => Ok(ApplicationCatalogRow::" << rust_identifier(provider.name, true) << "(FromApplicationValue::from_application_value(value)?)),\n";
  });
  output_ << "_ => Err(\"unknown catalog provider\".into()), } }\n"
             "#[derive(Debug, Clone, PartialEq)]\n"
             "pub struct CatalogValueFact { pub provider_id: u64, "
             "pub stable_id: u64, pub key: &'static str, "
             "pub value: ApplicationCatalogRow }\n"
             "pub fn application_catalog_rows() -> Vec<CatalogValueFact> { vec![\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto& provider) {
   const std::string static_name = rust_constant_identifier(provider.name);
   Schema::template VisitCatalogRows<Provider>([&]<class ActualProvider, class ActualRow>(const auto& row, const ActualRow&) {
    output_ << "CatalogValueFact { provider_id: " << row.provider_id << ", stable_id: " << row.stable_id << ", key: " << std::quoted(row.key)
            << ", value: ApplicationCatalogRow::" << rust_identifier(provider.name, true) << "(" << static_name << "[" << row.index << "].clone()) },\n";
   });
  });
  output_ << "] }\n";
  output_ << "pub static CATALOG_PROVIDERS: &[CatalogProviderFact] = &[\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const mmltk::controller::browser::ApplicationCatalogProviderFact& provider) {
   std::size_t row_count = 0U;
   Schema::template VisitCatalogRows<Provider>([&]<class ActualProvider, class ActualRow>(const auto&, const ActualRow&) { ++row_count; });
   output_ << "CatalogProviderFact { stable_id: " << provider.stable_id << ", identity: " << std::quoted(provider.identity) << ", name: " << std::quoted(provider.name)
           << ", row_type: " << std::quoted(provider.row_type) << ", row_count: " << row_count << " },\n";
  });
  output_ << "];\npub static CATALOG_ROWS: &[CatalogRowFact] = &[\n";
  Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto&) {
   Schema::template VisitCatalogRows<Provider>([&]<class ActualProvider, class ActualRow>(const mmltk::controller::browser::ApplicationCatalogRowFact& fact, const ActualRow&) {
    output_ << "CatalogRowFact { provider_id: " << fact.provider_id << ", stable_id: " << fact.stable_id << ", key: " << std::quoted(fact.key) << ", index: " << fact.index << " },\n";
   });
  });
  output_ << "];\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub struct FileDialogFact { "
             "pub stable_field_id: u64, pub title: &'static str, pub filter: &'static str, "
             "pub pattern: &'static str, pub field_path: &'static str, "
             "pub workflows: &'static [FeatureId], "
             "pub mode: FileDialogMode }\n"
             "pub static FILE_DIALOGS: &[FileDialogFact] = &[\n";
  Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const mmltk::controller::browser::ApplicationSettingsLeafFact& field) {
   if (!field.file_dialog) return;
   const auto& dialog = *field.file_dialog;
   output_ << "FileDialogFact { stable_field_id: " << field.stable_id << ", title: \"" << dialog.title << "\", filter: \"" << dialog.filter << "\", pattern: \"" << dialog.pattern
           << "\", field_path: \"" << field.path << "\", workflows: &[";
   for (std::size_t index = 0U; index < field.workflows.count; ++index) {
    if (index != 0U) output_ << ", ";
    output_ << "FeatureId::" << rust_identifier(reflect::enum_name(field.workflows.workflows[index]), true);
   }
   output_ << "], mode: FileDialogMode::" << rust_identifier(reflect::enum_name(dialog.mode), true) << " },\n";
  });
  output_ << "];\n";
 }
 std::ostream& output_;
 ProjectedSymbolRegistry symbols_;
 std::vector<std::string> type_facts_;
 std::vector<std::string> field_facts_;
};
class TemporaryOutput final {
public:
 explicit TemporaryOutput(std::filesystem::path path) : path_(std::move(path)) {}
 ~TemporaryOutput() {
  std::error_code ignored;
  std::filesystem::remove(path_, ignored);
 }
 [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
 void Publish(const std::filesystem::path& destination) {
  if (std::filesystem::is_regular_file(std::filesystem::symlink_status(destination)) && Matches(destination)) return;
  std::filesystem::rename(path_, destination);
  path_.clear();
 }

private:
 [[nodiscard]] bool Matches(const std::filesystem::path& destination) const {
  auto remaining = std::filesystem::file_size(path_);
  if (std::filesystem::file_size(destination) != remaining) return false;
  std::ifstream generated(path_, std::ios::binary);
  std::ifstream existing(destination, std::ios::binary);
  if (!generated || !existing) throw std::runtime_error("cannot read generated binding output for comparison");
  std::array<char, 64U * 1024U> generated_bytes;
  std::array<char, generated_bytes.size()> existing_bytes;
  while (remaining) {
   const auto count = static_cast<std::streamsize>(std::min<std::uintmax_t>(remaining, generated_bytes.size()));
   generated.read(generated_bytes.data(), count);
   existing.read(existing_bytes.data(), count);
   if (generated.bad() || existing.bad() || generated.gcount() != count || existing.gcount() != count) throw std::runtime_error("cannot compare complete generated binding output");
   if (!std::equal(generated_bytes.begin(), generated_bytes.begin() + count, existing_bytes.begin())) return false;
   remaining -= static_cast<std::uintmax_t>(count);
  }
  const bool generated_end = generated.peek() == std::char_traits<char>::eof();
  const bool existing_end = existing.peek() == std::char_traits<char>::eof();
  if (generated.bad() || existing.bad()) throw std::runtime_error("cannot finish generated binding output comparison");
  return generated_end && existing_end;
 }
 std::filesystem::path path_;
};
}  // namespace
int main(const int argument_count, char* const* const arguments) {
 if (argument_count != 4 || arguments[1] == nullptr || std::string_view(arguments[1]).empty() || arguments[2] == nullptr || std::string_view(arguments[2]).empty() || arguments[3] == nullptr ||
     std::string_view(arguments[3]).empty())
  return EXIT_FAILURE;
 try {
  const std::filesystem::path graphics_destination(arguments[3]);
  std::filesystem::create_directories(graphics_destination.parent_path());
  TemporaryOutput graphics_temporary(graphics_destination.string() + ".tmp." + std::to_string(::getpid()));
  const std::filesystem::path destination(arguments[1]);
  const std::filesystem::path protocol_marker_destination(arguments[2]);
  std::filesystem::create_directories(destination.parent_path());
  std::filesystem::create_directories(protocol_marker_destination.parent_path());
  TemporaryOutput temporary(destination.string() + ".tmp." + std::to_string(::getpid()));
  TemporaryOutput protocol_marker_temporary(protocol_marker_destination.string() + ".tmp." + std::to_string(::getpid()));
  {
   std::ofstream output(temporary.path(), std::ios::binary | std::ios::trunc);
   if (!output) throw std::runtime_error("cannot open temporary Rust binding output");
   BindingEmitter(output).Emit();
   output.flush();
   if (!output) throw std::runtime_error("cannot write generated Rust bindings");
  }
  {
   std::ofstream output(protocol_marker_temporary.path(), std::ios::binary | std::ios::trunc);
   if (!output) throw std::runtime_error("cannot open temporary protocol marker output");
   output << browser_protocol_marker();
   output.flush();
   if (!output) throw std::runtime_error("cannot write generated protocol marker");
  }
  {
   std::ofstream output(graphics_temporary.path(), std::ios::binary | std::ios::trunc);
   if (!output) throw std::runtime_error("cannot open temporary graphics output");
   mmltk::controller::browser::ApplicationWorkspaceAbiEmitter(output).Emit();
   output.flush();
   if (!output) throw std::runtime_error("cannot write generated graphics declarations");
  }
  graphics_temporary.Publish(graphics_destination);
  temporary.Publish(destination);
  protocol_marker_temporary.Publish(protocol_marker_destination);
  return EXIT_SUCCESS;
 } catch (const std::exception& error) {
  std::fprintf(stderr, "application binding generation failed: %s\n", error.what());
  return EXIT_FAILURE;
 }
}
