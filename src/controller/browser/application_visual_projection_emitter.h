#pragma once
#include <concepts>
#include <meta>
#include <string>
#include <string_view>
#include "src/backend/imaging/visual_geometry.h"
#include "src/controller/browser/application_outer_routing_emitter.h"
#include "src/controller/presentation/visual_source_projection.h"
namespace mmltk::controller::browser {
template <class Root, auto Access, ApplicationOuterRoutingWriter Writer>
[[nodiscard]] std::string visual_projection_path(Writer& writer) {
 constexpr auto reflected = mmltk::frameworks::reflection::reflected_member_path<Root, Access>();
 std::string result;
 auto remaining = reflected.view();
 while (!remaining.empty()) {
  const auto end = remaining.find('.');
  if (!result.empty()) result += '.';
  result += writer.identifier(remaining.substr(0U, end), false);
  if (end == std::string_view::npos) break;
  remaining.remove_prefix(end + 1U);
 }
 return result;
}
template <class Geometry, ApplicationOuterRoutingWriter Writer>
void emit_visual_geometry_scale(Writer& writer) {
 const auto type = writer.template rust_type<Geometry>();
 auto& output = writer.output();
 writer.reserve("impl " + type, "checked_scale", "canonical checked pixel geometry");
 output << "impl " << type << " { pub fn checked_scale(&self, scale: u32) -> Option<Self> { Some(Self {\n";
 backend::imaging::visit_visual_geometry_members<Geometry>([&]<std::meta::info Member>() {
  const auto field = writer.identifier(std::meta::identifier_of(Member), false);
  output << field << ": self." << field << ".checked_mul(scale)?,\n";
 });
 output << "}) } }\n";
}
template <class Composition, ApplicationOuterRoutingWriter Writer>
void emit_application_visual_projection(Writer& writer) {
 using Schema = ApplicationSchema<Composition>;
 auto& output = writer.output();
 emit_visual_geometry_scale<VisualExtent>(writer);
 emit_visual_geometry_scale<VisualRegion>(writer);
 Schema::VisitVisualSources([&]<class, std::meta::info, class Projection>() {
  using Image = typename Projection::image_type;
  if constexpr (requires { Image::output_scale; }) {
   static_assert(Image::output_scale > 0U);
   const auto type = writer.template rust_type<Image>();
   writer.reserve("impl " + type, "OUTPUT_SCALE", "native output geometry scale");
   output << "impl " << type << " { pub const OUTPUT_SCALE: u32 = " << Image::output_scale << "; }\n";
  }
 });
 for (const auto symbol : {"registered_presentation_source", "presentation_source_session", "visual_clean_content_identity"})
  writer.reserve("module", symbol, "canonical visual source projections");
 const auto kind_type = writer.template rust_type<PresentationSourceKind>();
 output << "pub const fn presentation_source_session(kind: " << kind_type << ") -> u64 { match kind {\n";
 for (const auto source : presentation_source_metadata)
  output << kind_type << "::" << writer.identifier(mmltk::frameworks::reflection::enum_name(source.kind), true) << " => " << source.session << ",\n";
 output << "} }\n";
 const auto identity_type = writer.template rust_type<PresentationSourceIdentity>();
 output << "pub fn registered_presentation_source(kind: " << kind_type << ") -> Option<" << identity_type << "> { match kind {\n";
 Schema::VisitVisualSources([&]<class, std::meta::info, class Projection>() {
  output << kind_type << "::" << writer.identifier(mmltk::frameworks::reflection::enum_name(Projection::kind), true)
         << " => Some(" << identity_type << " { kind, instance: " << Projection::identity.instance << " }),\n";
 });
 output << "_ => None, } }\n";
 // This is a structural relation with an explicit zero fallback, not native function translation.
 output << "pub fn visual_clean_content_identity(frame: &" << writer.template rust_type<VisualFrame>() << ") -> " << writer.template rust_type<VisualCleanContentIdentity>()
        << " { let mut identity = " << writer.template rust_type<VisualCleanContentIdentity>() << " {\n";
 VisualCleanContentRelation::VisitMembers([&]<class Entry>() {
  output << visual_projection_path<VisualCleanContentIdentity, Entry::destination>(writer) << ": frame." << visual_projection_path<VisualFrame, Entry::source>(writer) << ".clone(),\n";
 });
 const auto destination = visual_projection_path<VisualCleanContentIdentity, VisualCleanContentRelation::zero_fallback_destination>(writer);
 output << "}; if identity." << destination << " == 0 { identity." << destination << " = frame." << visual_projection_path<VisualFrame, VisualCleanContentRelation::zero_fallback_source>(writer)
        << "; } identity }\n";
}
}  // namespace mmltk::controller::browser
