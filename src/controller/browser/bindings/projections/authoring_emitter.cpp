#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <iomanip>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "backend/imaging/annotation_color.h"
#include "backend/imaging/image_assist_settings.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/models/rfdetr/contract/evaluation_metrics.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/train_recipe.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "authoring_emitter.h"
#include "binding_writer.h"
#include "controller/browser/schema/stable_identity.h"
#include "value_emitter.h"
#include "controller/browser/schema/value_schema.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/settings/settings.h"
#include "controller/subsystems/annotation/annotation_system.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::browser::binding {
namespace {
/// Generate a borrowed Rust conversion for an exact member mapping, cloning non-scalar values.
template <class Relation>
void emit_exact_member_projection(ApplicationBindingWriter& writer, std::string_view method) {
  auto& output = writer.output();
  /// Native record whose Rust implementation receives the conversion method.
  using Source = typename Relation::source_type;
  /// Result record built from the mapped members.
  using Destination = typename Relation::destination_type;
  const auto record = rust_type<Source>();
  const auto result = rust_type<Destination>();
  writer.define("impl " + record, std::string(method),
                native_source<Destination>() + " exact member projection");
  output << "impl " << record << " { pub fn " << method << "(&self) -> " << result << " { "
         << result << " {\n";
  Relation::VisitMembers([&]<class Entry>() {
    static_assert(std::same_as<typename Entry::transform, reflect::ExactMemberTransform>);
    /// Source member type used to distinguish a scalar copy from a clone.
    using Field = reflect::accessor_value_t<Source, Entry::source>;
    output << rust_member_path<Destination, Entry::destination>() << ": self."
           << rust_member_path<Source, Entry::source>();
    if constexpr (!std::is_enum_v<Field> && !std::is_arithmetic_v<Field>)
      output << ".clone()";
    output << ",\n";
  });
  output << "} } }\n";
}

/// Enumerate selector expressions and display paths through nested records and every fixed-array
/// position at generation time.
template <class Record, class Visitor>
void visit_scalar_selectors(Visitor&& visitor) {
  visit_rust_fields<Record>([&]<class Field, class>(const auto& fact, const std::string&) {
    const auto selector = rust_type<Record>() + "Field::" + rust_identifier(fact.member_name, true);
    const std::string name(fact.member_name);
    if constexpr (schema::StaticArray<Field>::value) {
      for (std::size_t index = 0; index < schema::StaticArray<Field>::extent; ++index)
        visitor(selector + "(" + std::to_string(index) + ")",
                name + "[" + std::to_string(index) + "]");
    } else if constexpr (schema::ReflectedObject<Field> && !builtin_value<Field>) {
      visit_scalar_selectors<Field>([&](const std::string& nested, const std::string& leaf) {
        visitor(selector + "(" + nested + ")", name + "." + leaf);
      });
    } else {
      visitor(selector, name);
    }
  });
}

/// Emit optional double access for metric leaves, returning no value for other arithmetic types.
template <class Field>
void emit_scalar_access(std::ostream& output, const std::string& expression) {
  if constexpr (std::same_as<Field, double>)
    output << "Some(" << expression << ')';
  else if constexpr (std::same_as<Field, std::optional<double>>)
    output << expression;
  else {
    static_assert(std::is_arithmetic_v<Field>, "unsupported scalar projection leaf");
    output << "None";
  }
}

/// Generate the metric field selector and typed access operations for one reflected record.
template <class Record>
void emit_scalar_projection(ApplicationBindingWriter& writer) {
  auto& output = writer.output();
  const auto record_type = rust_type<Record>();
  const auto field_type = record_type + "Field";
  const auto source = native_source<Record>() + " scalar projection";
  if (!writer.reserve("module", field_type, source))
    return;
  visit_rust_fields<Record>([&]<class Field, class>(const auto&, const std::string&) {
    if constexpr (schema::ReflectedObject<Field> && !builtin_value<Field> &&
                  !schema::Sequence<Field>::value)
      emit_scalar_projection<Field>(writer);
  });
  output << "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\npub enum " << field_type << " {";
  visit_rust_fields<Record>([&]<class Field, class>(const auto& fact, const std::string&) {
    const auto variant = rust_identifier(fact.member_name, true);
    writer.define("enum " + field_type, variant, source + "." + std::string(fact.member_name));
    output << variant;
    if constexpr (schema::StaticArray<Field>::value)
      output << "(usize)";
    else if constexpr (schema::ReflectedObject<Field> && !builtin_value<Field>)
      output << '(' << rust_type<Field>() << "Field)";
    output << ',';
  });
  output << "}\n";
  std::size_t count = 0;
  ApplicationBindingSection fields;
  visit_scalar_selectors<Record>([&](const auto& selector, const auto& name) {
    fields << '(' << selector << ',' << std::quoted(name) << "),";
    ++count;
  });
  for (const auto symbol : {"FIELDS", "values", "value"})
    writer.define("impl " + record_type, symbol, source);
  output << "impl " << record_type << " {\npub const FIELDS: [(" << field_type
         << ", &'static str); " << count << "] = [" << fields.view();
  output << "];\npub fn values(&self) -> [Option<f64>; " << count
         << "] { Self::FIELDS.map(|(field, _)| self.value(field)) }\n"
         << "pub fn value(&self, field: " << field_type << ") -> Option<f64> { match field {\n";
  visit_rust_fields<Record>([&]<class Field, class>(const auto& fact, const std::string& member) {
    output << field_type << "::" << rust_identifier(fact.member_name, true);
    if constexpr (schema::StaticArray<Field>::value) {
      output << "(index) => { let _value = self." << member << ".get(index)?; ";
      emit_scalar_access<typename schema::StaticArray<Field>::value_type>(output, "*_value");
      output << " }";
    } else if constexpr (schema::ReflectedObject<Field> && !builtin_value<Field>) {
      output << "(field) => self." << member << ".value(field)";
    } else {
      output << " => ";
      emit_scalar_access<Field>(output, "self." + member);
    }
    output << ",\n";
  });
  output << "} }\n}\n";
}

/// Derive a constraint lookup name from the owning record and member spellings.
std::string value_constraint_function(const std::string& owner, std::string_view member) {
  return "constraint_" + rust_relation_identifier(owner + std::string(member));
}

/// Generate typed reads and edits for matching members, adding constraint access only for
/// arithmetic fields.
template <class Record, class Member>
void emit_authoring_selector(ApplicationBindingWriter& writer, const std::string& selector) {
  auto& output = writer.output();
  const auto record = rust_type<Record>();
  const auto value = rust_type<Member>();
  const auto source = native_source<Record>() + " authoring selector for " + value;
  writer.define("module", selector, source);
  ApplicationBindingSection variants, all, reads, writes, constraints;
  visit_rust_fields<Record>([&]<class Field, class>(const auto& fact, const std::string& field) {
    if constexpr (std::same_as<Field, Member>) {
      const auto variant = rust_identifier(fact.member_name, true);
      writer.define("enum " + selector, variant, source + "." + std::string(fact.member_name));
      variants << variant << ", ";
      all << "Self::" << variant << ", ";
      const auto arm = "Self::" + variant + " => ";
      reads << arm << "&record." << field << ",\n";
      writes << arm << "&mut record." << field << ",\n";
      if constexpr (std::is_arithmetic_v<Member>)
        constraints << arm << value_constraint_function(record, fact.member_name) << "(),\n";
    }
  });
  output << "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\npub enum " << selector << " { "
         << variants.view() << "}\n"
         << "impl " << selector << " {\npub const ALL: &'static [Self] = &[" << all.view() << "];\n"
         << "pub fn get(self, record: &" << record << ") -> &" << value << " { match self {\n"
         << reads.view() << "} }\n"
         << "pub fn get_mut(self, record: &mut " << record << ") -> &mut " << value
         << " { match self {\n"
         << writes.view() << "} }\n";
  if constexpr (std::is_arithmetic_v<Member>)
    output << "pub const fn constraint(self) -> SettingsLeafConstraint { match self {\n"
           << constraints.view() << "} }\n";
  output << "}\n";
}

/// Expose reflected value limits through generated accessors for authoring controls.
template <class Value>
void emit_value_constraints(ApplicationBindingWriter& writer) {
  auto& output = writer.output();
  const auto owner = rust_type<Value>();
  reflect::visit_materialized_members<Value>([&]<class Declaration>(const auto& fact) {
    /// Type of the selected field used to specialize its generated constraints.
    using Member = typename Declaration::member_type;
    constexpr auto policy = [] {
      if constexpr (requires { Value::template authoring_bounds<Declaration::pointer>(); })
        return Value::template authoring_bounds<Declaration::pointer>();
      else
        return reflect::policy_of_member<Declaration::pointer>();
    }();
    if constexpr ((std::is_arithmetic_v<Member> && !std::same_as<Member, bool>) ||
                  policy.maximum_items != 0 || policy.minimum_bytes != 0 ||
                  policy.maximum_bytes != 0) {
      const auto function = value_constraint_function(owner, fact.member_name);
      writer.function(
          function, "native value constraint " + owner + "." + std::string(fact.member_name), true)
          << "() -> SettingsLeafConstraint { SettingsLeafConstraint { stable_field_id: "
          << application_stable_id(owner, fact.member_name) << ", ";
      emit_constraint_fields(output, policy, ConstraintNames::Settings);
      output << " } }\n";
    }
  });
}
}  // namespace

void emit_training_policy(ApplicationBindingWriter& writer) {
  auto& output = writer.output();
  /// Use native RF-DETR recipe and training admission facts for frontend policy.
  namespace r = backend::models::rfdetr;
  emit_budget(writer, "TRAINING_MODEL_CAPACITY", r::kMaximumTrainingModels,
              "native model admission");
  for (const auto* name : {"training_pair_available", "training_worker_devices",
                           "training_transport", "training_local_exchange"})
    writer.define("module", name, "native training worker placement");
  output << "pub fn training_pair_available(cards: usize) -> bool { cards == "
         << r::kPublicationCards
         << " }\n"
            "pub fn training_worker_devices(devices: &[i32], paired: bool) -> Vec<i32> { if paired "
            "&& training_pair_available(devices.len()) {"
            "devices.iter().flat_map(|device| [*device; "
         << r::kWorkersPerCard
         << "]).collect() } else { Vec::new() } }\n"
            "pub fn training_transport(selected: TrainingTransport, cards: usize, paired: bool) -> "
            "TrainingTransport {\n"
            "if !training_pair_available(cards) { return TrainingTransport::"
         << rust_variant(r::training_transport(r::TrainingTransport::Ordinary, 1, false))
         << "; } match (selected, paired) {\n";
  ApplicationBindingSection exchange;
  for (const auto entry : reflect::enum_entries<r::TrainingTransport>()) {
    const auto variant = rust_variant(entry.value);
    for (bool paired : {false, true}) {
      const auto arm =
          "(TrainingTransport::" + variant + ", " + (paired ? "true" : "false") + ") => ";
      output << arm << "TrainingTransport::"
             << rust_variant(r::training_transport(entry.value, r::kPublicationCards, paired))
             << ",\n";
      exchange << arm << (r::training_local_exchange(entry.value, paired) ? "true" : "false")
               << ",\n";
    }
  }
  output << "} }\n";
  output << "pub fn training_local_exchange(selected: TrainingTransport, paired: bool) -> bool { "
            "match (selected, paired) {\n"
         << exchange.view();
  output << "} }\n";
  writer.function("train_scheduler_available", "native recipe admission")
      << "(optimizer: TrainOptimizerKind, scheduler: TrainLrSchedulerKind) -> bool { match "
         "(optimizer, scheduler) {\n";
  for (const auto& recipe : r::kTrainRecipeCatalog) {
    for (const auto scheduler_entry : reflect::enum_entries<r::TrainLrSchedulerKind>()) {
      const auto scheduler = scheduler_entry.value;
      auto candidate = recipe;
      candidate.lr_scheduler = scheduler;
      output << "(TrainOptimizerKind::" << rust_variant(recipe.optimizer)
             << ", TrainLrSchedulerKind::" << rust_variant(scheduler) << ") => "
             << (r::train_recipe_values_valid(candidate) ? "true" : "false") << ",\n";
    }
  }
  output << "} }\n";
  writer.function("effective_train_final_policy", "native final policy admission")
      << "(configuration: &TrainLaneConfiguration) -> TrainFinalPolicy { "
         "configuration.finalpolicy.unwrap_or(match configuration.mode {\n";
  for (const auto lane_entry : reflect::enum_entries<r::TrainLaneMode>()) {
    const auto mode = lane_entry.value;
    r::TrainLaneConfiguration configuration;
    configuration.mode = mode;
    output << "TrainLaneMode::" << rust_variant(mode)
           << " => TrainFinalPolicy::" << rust_variant(r::effective_final_policy(configuration))
           << ",\n";
  }
  output << "}) }\n";
}

void emit_authoring_policy(ApplicationBindingWriter& writer) {
  /// Select the RF-DETR declarations behind editable model parameters.
  namespace r = backend::models::rfdetr;
  /// Read Live authoring controls and their native applicability rules.
  namespace live = backend::media::live;
  /// Derive assist and edge controls from the imaging policy declarations.
  namespace imaging = backend::imaging;
  auto& output = writer.output();
  const auto constraints = [&]<class... Values>() {
    (emit_value_constraints<Values>(writer), ...);
  };
  const auto defaults = [&]<class... Values>() {
    (emit_authoring_default<Values>(writer), ...);
  };
  constraints.operator()<r::TrainModelSettings, r::TrainLaneConfiguration>();
  defaults.operator()<live::LiveClassOverride, live::LivePolicyRegion, live::LiveCropRule,
                      live::LiveCropRoute>();
  emit_value_constraints<live::LiveCropRoute>(writer);
  defaults.operator()<live::LiveAssistLayer, imaging::ImageAssistRecipe>();
  constraints
      .operator()<live::LiveDetectionPolicy, live::LiveClassOverride, live::LiveAssistLayer>();
  const auto polarity = rust_type<imaging::AssistPolarity>();
  writer.function("live_assist_suppresses_color", "native color suppression semantics", true)
      << "(effect: " << polarity << ", color: bool) -> bool { match (effect, color) {\n";
  for (const auto entry : reflect::enum_entries<imaging::AssistPolarity>())
    for (const bool color : {false, true})
      output << "(" << polarity << "::" << rust_identifier(entry.name, true) << ", "
             << (color ? "true" : "false") << ") => "
             << (live::LiveAssistLayer::suppresses_color(entry.value, color) ? "true" : "false")
             << ",\n";
  output << "} }\n";
  constraints
      .operator()<live::LiveAssistPreview, AnnotationAssistRequest, imaging::AnnotationColor>();
  emit_authoring_selector<imaging::AnnotationColor, float>(writer, "AnnotationColorChannel");
  emit_authoring_selector<contracts::AnnotationColorRange, imaging::AnnotationColor>(
      writer, "AnnotationColorRangeMember");
  emit_authoring_selector<imaging::AssistColorSelection, imaging::AnnotationColor>(
      writer, "AssistColorMember");
  constraints.
  operator()<imaging::AssistEdgeSelection, imaging::AssistHintFill, imaging::ImageAssistRecipe>();
  const auto algorithm = rust_type<imaging::AssistEdgeAlgorithm>();
  writer.function("assist_edge_kernels", "native edge kernel admission", true)
      << "(algorithm: " << algorithm << ") -> &'static [u8] { match algorithm {\n";
  for (const auto entry : reflect::enum_entries<imaging::AssistEdgeAlgorithm>()) {
    output << algorithm << "::" << rust_identifier(entry.name, true) << " => &[";
    for (const auto kernel : imaging::AssistEdgeSelection::kernels(entry.value))
      output << static_cast<unsigned>(kernel) << ",";
    output << "],\n";
  }
  output << "} }\n";
}

void emit_metric_projections(ApplicationBindingWriter& writer) {
  /// Locate training metric relations, scalar samples and summaries for projection.
  namespace r = backend::models::rfdetr;
  emit_exact_member_projection<r::TrainingMetricSourceRelation>(writer, "metric_source");
  emit_exact_member_projection<backend::media::live::LiveSpatialBindingRelation>(writer,
                                                                                 "spatial_binding");
  emit_exact_member_projection<contracts::LiveSlotTargetRelation>(writer, "live_slot_target");
  emit_scalar_projection<r::TrainingScalars>(writer);
  emit_scalar_projection<r::MetricSummary>(writer);
}
}  // namespace mmltk::controller::browser::binding
