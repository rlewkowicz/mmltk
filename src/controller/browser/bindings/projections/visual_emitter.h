#pragma once
#include <concepts>
#include <initializer_list>
#include <meta>
#include <ostream>
#include <string>
#include <string_view>
#include "backend/imaging/visual_geometry.h"
#include "binding_writer.h"
#include "controller/browser/schema/application_schema.h"
#include "value_emitter.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "controller/contracts/visual_source.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/subsystems/validate/validation_types.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::browser {
/// Generate pixel geometry scaling that returns no result if any coordinate multiplication
/// overflows.
template <class Geometry>
void emit_visual_geometry_scale(ApplicationBindingWriter& writer) {
  const auto type = rust_type<Geometry>();
  auto& output = writer.output();
  writer.define("impl " + type, "checked_scale", "canonical checked pixel geometry");
  output << "impl " << type
         << " { pub fn checked_scale(&self, scale: u32) -> Option<Self> { Some(Self {\n";
  backend::imaging::visit_visual_geometry_members<Geometry>([&]<std::meta::info Member>() {
    const auto field = rust_identifier(std::meta::identifier_of(Member), false);
    output << field << ": self." << field << ".checked_mul(scale)?,\n";
  });
  output << "}) } }\n";
}

/// Generate checked geometry scaling, source identities and the clean-content projection with its
/// zero fallback.
template <class Composition>
void emit_application_visual_projection(ApplicationBindingWriter& writer) {
  /// Enumerate registered visual sources directly from the composed systems.
  using Schema = ApplicationSchema<Composition>;
  auto& output = writer.output();
  emit_visual_geometry_scale<VisualExtent>(writer);
  emit_visual_geometry_scale<VisualRegion>(writer);
  Schema::VisitVisualSources([&]<class, std::meta::info, class Projection>() {
    /// Per-source image metadata type used to select geometry such as Validation atlas dimensions.
    using Image = typename Projection::image_type;
    if constexpr (std::same_as<Image, ValidationImageMetadata>) {
      const auto type = rust_type<Image>();
      output << "impl " << type << " {";
      const auto dimension = [&](std::string_view name, auto value) {
        writer.define("impl " + type, name, "native Validation atlas geometry");
        output << " pub const " << name << ": u32 = " << value << ";";
      };
      dimension("ATLAS_COLUMNS", Image::atlas_columns);
      dimension("ATLAS_ROWS", Image::atlas_rows);
      dimension("ATLAS_UNIT_WIDTH", Image::atlas_unit_width);
      dimension("ATLAS_UNIT_HEIGHT", Image::atlas_unit_height);
      output << " }\n";
    }
    if constexpr (requires { Image::output_scale; }) {
      static_assert(Image::output_scale > 0U);
      const auto type = rust_type<Image>();
      writer.define("impl " + type, "OUTPUT_SCALE", "native output geometry scale");
      output << "impl " << type << " { pub const OUTPUT_SCALE: u32 = " << Image::output_scale
             << "; }\n";
    }
  });
  for (const auto symbol : {"registered_presentation_source", "presentation_source_session",
                            "visual_clean_content_identity"})
    writer.define("module", symbol, "canonical visual source projections");
  const auto kind_type = rust_type<PresentationSourceKind>();
  output << "pub const fn presentation_source_session(kind: " << kind_type
         << ") -> u64 { match kind {\n";
  for (const auto source : presentation_source_metadata)
    output << kind_type << "::" << rust_variant(source.kind) << " => " << source.session << ",\n";
  output << "} }\n";
  const auto identity_type = rust_type<PresentationSourceIdentity>();
  output << "pub fn registered_presentation_source(kind: " << kind_type << ") -> Option<"
         << identity_type << "> { match kind {\n";
  Schema::VisitVisualSources([&]<class, std::meta::info, class Projection>() {
    output << kind_type << "::" << rust_variant(Projection::kind) << " => Some(" << identity_type
           << " { kind, instance: " << Projection::identity.instance << " }),\n";
  });
  output << "_ => None, } }\n";
  // This is a structural relation with an explicit zero fallback, not native function translation.
  output << "pub fn visual_clean_content_identity(frame: &" << rust_type<VisualFrame>() << ") -> "
         << rust_type<VisualCleanContentIdentity>()
         << " { let mut identity = " << rust_type<VisualCleanContentIdentity>() << " {\n";
  VisualCleanContentRelation::VisitMembers([&]<class Entry>() {
    output << rust_member_path<VisualCleanContentIdentity, Entry::destination>() << ": frame."
           << rust_member_path<VisualFrame, Entry::source>() << ".clone(),\n";
  });
  const auto destination =
      rust_member_path<VisualCleanContentIdentity,
                       VisualCleanContentRelation::zero_fallback_destination>();
  output << "}; if identity." << destination << " == 0 { identity." << destination << " = frame."
         << rust_member_path<VisualFrame, VisualCleanContentRelation::zero_fallback_source>()
         << "; } identity }\n";
}

namespace binding {
/// Generate Explore pixel equivalence and Validation selection and evaluation projections.
inline void emit_visual_comparisons(ApplicationBindingWriter& writer) {
  emit_record_comparison<ExplorePixelFields>(writer, "same_pixels");
  BorrowedRecordProjection selection("copy_sample_selection_to", "matches_sample_selection"),
      evaluation("copy_evaluation_to");
  control::visit_validation_fields([&]<auto group>(const auto& fact) {
    if constexpr (group != control::ValidationField::Independent) {
      const auto member = rust_identifier(fact.member_name, false);
      (group == control::ValidationField::Selection ? selection : evaluation).add(member, member);
    }
  });
  selection.emit<control::ValidationSnapshot>(writer);
  evaluation.emit<control::ValidationSnapshot>(writer);
}

/// Emit source-specific image product types, fixture builders and decoding of workspace image
/// metadata.
template <class Schema>
void emit_image_metadata(ApplicationBindingWriter& writer, auto& types) {
  auto& output = writer.output();
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    types.template EmitType<typename Projection::image_type>();
  });
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    /// Concrete image payload paired with the source's visual frame.
    using Image = typename Projection::image_type;
    /// Logical control snapshot from which matching fixture fields may be copied.
    using Control = ApplicationLogicalResultT<typename Projection::snapshot_type>;
    const auto image = rust_type<Image>();
    const auto defaults = "fixture_" + rust_relation_identifier(image);
    output << "#[cfg(test)]\n";
    emit_default_function(writer, output, defaults, "native graphics fixture " + image, image,
                          Image{});
    output << "#[cfg(test)] impl " << image << " { pub fn fixture(control: &"
           << rust_type<Control>() << ", frame: VisualFrame) -> Self { Self { frame,\n";
    reflect::visit_record_fields<Image>([&]<class Target>(const auto& fact) {
      if constexpr (std::meta::reflect_constant(Target::pointer) !=
                    std::meta::reflect_constant(&Image::frame)) {
        /// Matching control field, or void when an image member has no counterpart.
        using Field = reflect::matching_record_field_t<Control, Target::pointer>;
        if constexpr (!std::same_as<Field, void>) {
          if constexpr (std::same_as<typename Field::member_type, typename Target::member_type>)
            output << rust_identifier(fact.member_name, false) << ": control."
                   << rust_identifier(reflect::materialized_member_name<Field::pointer>(), false)
                   << ".clone(),\n";
        }
      }
    });
    output << ".." << defaults << "().expect(\"canonical image fixture\") } } }\n";
  });
  writer.define("module", "WorkspaceImageProduct", "canonical visual source image projections");
  writer.define("module", "decode_workspace_image_product",
                "canonical visual source image projections");
  output << "#[derive(Debug, Clone, PartialEq)]\npub enum WorkspaceImageProduct {\n";
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    output << rust_identifier(Cell::name, true) << "(std::sync::Arc<"
           << rust_type<typename Projection::image_type>() << ">),\n";
  });
  writer.define("module", "WorkspaceProductMetadata", "typed paired graphics metadata");
  output << "}\npub trait WorkspaceProductMetadata: Sized { const KIND: PresentationSourceKind; fn "
            "from_product(product: &WorkspaceImageProduct) -> Option<&std::sync::Arc<Self>>; }\n";
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    output << "impl WorkspaceProductMetadata for " << rust_type<typename Projection::image_type>()
           << " { const KIND: PresentationSourceKind = PresentationSourceKind::"
           << rust_variant(Projection::kind)
           << "; fn from_product(product: &WorkspaceImageProduct) -> Option<&std::sync::Arc<Self>> "
              "{ match product { WorkspaceImageProduct::"
           << rust_identifier(Cell::name, true) << "(value) => Some(value), _ => None } } }\n";
  });
  output << "pub fn decode_workspace_image_product(system_id: u64, value: Value) -> "
            "Result<WorkspaceImageProduct, String> { match system_id {\n";
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    output << Cell::stable_id << " => { let image: " << rust_type<typename Projection::image_type>()
           << " = FromApplicationValue::from_application_transport_value(value)?;\n"
           << "if registered_presentation_source(<" << rust_type<typename Projection::image_type>()
           << " as WorkspaceProductMetadata>::KIND).as_ref() != Some(&image.frame.source)"
           << " { return Err(\"workspace image product source mismatch\".into()); }\n"
           << "Ok(WorkspaceImageProduct::" << rust_identifier(Cell::name, true)
           << "(std::sync::Arc::new(image))) },\n";
  });
  output << "_ => Err(\"unknown workspace image product\".into()), } }\n";
}
}  // namespace binding
}  // namespace mmltk::controller::browser
