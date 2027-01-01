#include <initializer_list>
#include <iomanip>
#include <meta>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include "controller/application_systems.h"
#include "projections/authoring_emitter.h"
#include "binding_writer.h"
#include "application_bindings.h"
#include "projections/model_emitter.h"
#include "outer_routing_emitter.h"
#include "record_emitter.h"
#include "controller/browser/schema/application_schema.h"
#include "controller/browser/schema/schema_fingerprint.h"
#include "projections/settings_emitter.h"
#include "type_emitter.h"
#include "projections/visual_emitter.h"
#include "workspace_abi_emitter.h"
#include "controller/browser/client_record.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/contracts/model/model_selection_types.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/workflow/workflows.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/subsystems/explore/explore_render_facts.h"
#include "controller/subsystems/live/live_system.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser {
namespace {
/// Derive the browser surface from the installed application system declarations.
using Schema = ApplicationSchema<ApplicationSystems>;
/// Specialize Rust type emission for the Live catalog's reflected schema.
using Types = binding::ApplicationTypeEmitter<decltype(LiveCatalogPage::schema)>;

/// Visit boundary types in dependency order and emit snapshot comparisons, progress projections and
/// payload declarations.
void emit_boundary_types(ApplicationBindingWriter& writer, Types& types) {
  types.EmitTypes<contracts::ApplicationErrorCategory, contracts::reflection::EventDelivery,
                  VisualCleanContentIdentity, contracts::FeatureId,
                  contracts::reflection::OperationStateSemantic,
                  contracts::reflection::ProgressFieldSemantic, contracts::FileDialogMode>();
  Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
    /// Recover the logical snapshot type from the system's annotated method.
    using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
    types.EmitType<typename Descriptor::result_type>();
    types.EmitSnapshotFieldComparison<typename Descriptor::result_type>();
    if constexpr (requires { typename SystemCell::type::progress_type; }) {
      /// System-specific subset projected from its complete snapshot for progress updates.
      using Progress = typename SystemCell::type::progress_type;
      types.EmitType<Progress>();
      emit_record_projection<typename Descriptor::result_type, Progress>(writer);
    }
  });
  binding::emit_visual_comparisons(writer);
  Schema::VisitEndpoints([&]<class Endpoint>() {
    if constexpr (Endpoint::signature::has_request)
      types.EmitType<typename Endpoint::request_type>();
    if constexpr (!std::is_void_v<typename Endpoint::result_type>)
      types.EmitType<typename Endpoint::result_type>();
  });
  Schema::VisitEvents([&]<class Identity, class Event>(const auto&) { types.EmitType<Event>(); });
  Schema::VisitCatalogProviders(
      [&]<class Provider, class Row>(const auto&) { types.EmitType<Row>(); });
}
}  // namespace

std::string emit_application_bindings(std::ostream& output) {
  ApplicationBindingWriter writer(output);
  for (const std::string_view symbol :
       {"Cow", "Value", "IntoApplicationValue", "FromApplicationValue", "object", "take_field",
        "split_fields", "check_application_value"})
    writer.define("module", symbol, "codec foundation");
  /// Calculate the encoded bootstrap bound using the same reflected CBOR rules as the sender.
  namespace cbor = frameworks::serialization;
  constexpr auto bootstrap_bound = cbor::reflected_structural_cbor_bytes<std::variant<Bootstrap>>(
      Schema::BootstrapPayloadBudget());
  static_assert(bootstrap_bound <= kMaxRecordWireBytes,
                "bootstrap exceeds aggregate record admission ceiling");
  const auto fingerprint = application_schema_fingerprint<ApplicationSystems>().words;
  writer.define("module", "SCHEMA_FINGERPRINT", "canonical application fingerprint");
  output << "// Generated from the canonical reflected C++ application schema. Do not edit.\n"
            "use std::borrow::Cow;\n"
            "use crate::application_codec::{check_application_value, object, take_field, "
            "split_fields, FromApplicationValue, IntoApplicationValue, Value};\n"
            "\n";
  emit_budget(writer, "BROWSER_PROTOCOL_VERSION", kBrowserProtocolVersion,
              "canonical protocol version", "u64");
/// Export a native wire limit under its Rust constant spelling without duplicating the value.
#define MMLTK_WIRE_BUDGET(Name) emit_budget(writer, rust_constant_identifier(#Name), k##Name)
  MMLTK_WIRE_BUDGET(MaxRecordWireBytes);
  MMLTK_WIRE_BUDGET(MaxOutputValueBytes);
  MMLTK_WIRE_BUDGET(MaxOutputValueItems);
  emit_budget(writer, "MAX_BOOTSTRAP_WIRE_BYTES", bootstrap_bound);
  MMLTK_WIRE_BUDGET(MaxIntentValueBytes);
  MMLTK_WIRE_BUDGET(MaxIntentValueItems);
  MMLTK_WIRE_BUDGET(MaxIntentValueDepth);
  MMLTK_WIRE_BUDGET(MaxSnapshotCount);
  MMLTK_WIRE_BUDGET(MaxErrorDetailBytes);
  MMLTK_WIRE_BUDGET(MaxIntentFields);
#undef MMLTK_WIRE_BUDGET
  const auto marker = "MMLTK_HOST_API_PROTOCOL_" + std::to_string(kBrowserProtocolVersion);
  writer.define("module", "MMLTK_HOST_API_PROTOCOL_MARKER", "canonical protocol marker");
  output << "#[used]\n#[unsafe(no_mangle)]\n"
            "pub static MMLTK_HOST_API_PROTOCOL_MARKER: &[u8] = b"
         << std::quoted(marker) << ";\npub const SCHEMA_FINGERPRINT: [u64; 2] = [" << fingerprint[0]
         << ", " << fingerprint[1] << "];\n\n";
  emit_budget(
      writer, "EXPLORE_VISIBLE_ITEM_CAPACITY",
      frameworks::reflection::policy_of_member<&ExploreOrderFacts::visible_indices>().maximum_items,
      "canonical Explore visible constraint", "u32");
  Types types(writer);
  emit_boundary_types(writer, types);
  types.EmitType<WorkspaceImageMetadata>();
  binding::emit_image_metadata<Schema>(writer, types);
  ApplicationWorkspaceAbiEmitter(output).EmitApplicationSampling();
  types.EmitType<contracts::AnnotationPointerTarget>();
  record_emission::emit_server_records(writer, [&]<class Type>() { types.EmitType<Type>(); });
  types.EmitTypes<contracts::ModelSettingsProjection, contracts::ModelArtifactDialog>();
  types.EmitMetadata();
  binding::emit_model_selection<Schema::settings_type>(writer);
  emit_application_outer_routing<ApplicationSystems>(writer);
  emit_application_visual_projection<ApplicationSystems>(writer);
  binding::emit_integration_control(writer);
  binding::emit_snapshot_defaults<Schema>(writer);
  binding::CompactEmitter compact(output);
  record_emission::emit_client_records<ApplicationSystems>(
      writer, [&]<class Type>() { compact.EmitCompactType<Type>(); });
  binding::emit_endpoints<ApplicationSystems>(writer);
  binding::emit_field_defaults<ApplicationRequestFieldFact, Schema>(writer, types);
  binding::emit_field_defaults<contracts::SettingsDefaultFact, Schema>(writer, types);
  binding::ApplicationSettingsEmitter<Schema>(writer).Emit(types);
  binding::emit_metric_projections(writer);
  return marker;
}
}  // namespace mmltk::controller::browser
