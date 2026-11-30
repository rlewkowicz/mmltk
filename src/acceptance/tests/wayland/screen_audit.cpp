#include "screen_audit.h"
#include "artifact_cursor.h"
#include "audit_facts.h"
#include "surface_audit.h"
#include "src/backend/media/capture/tests/support/screen_capture_fixture.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/controller/contracts/visual_source.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <ranges>
#include <set>
#include <string>
#include <system_error>
#include <utility>
namespace mmltk::acceptance::wayland {
using Json = nlohmann::json;
void ScreenAudit::native(const Json& record) {
 if (textual(record, "owner") != "live" || textual(record, "event") != "frame.completed") return;
 REQUIRE(publications_.size() < kAcceptanceRecordLimit);
 const auto frame = PhysicalFrame{scalar(record, "detail"), scalar(record, "value")};
 REQUIRE(frame.first != 0U);
 REQUIRE(frame.second != 0U);
 REQUIRE(publications_.emplace(scalar(record, "sequence"), frame).second);
}
void ScreenAudit::browser(const Json& record, const SurfaceAudit& surfaces) {
 const auto event = textual(record, "event");
 if (event == "integration.screen.draw") {
  REQUIRE(draws_.size() < kAcceptanceGenerationLimit);
  auto& draw = draws_.emplace_back(record);
  draw.at("graphics")["draw_identity"] = surfaces.submitted_draw_identity(textual(record, "control"));
 } else if (event == "integration.screen.annotation_open") {
  REQUIRE(annotation_opens_.size() < 2U);
  annotation_opens_.push_back(record);
 }
}
void ScreenAudit::consume(const Json& record) {
 const auto event = textual(record, "event");
 const auto session = scalar(record, "session");
 const auto remember = [&](auto& stages, const char* field) {
  const auto key = PhysicalFrame{session, scalar(record, field)};
  REQUIRE(key.first != 0);
  REQUIRE(key.second != 0);
  REQUIRE(stages.size() < kAcceptanceRecordLimit);
  REQUIRE(stages.emplace(key, record).second);
 };
 if (event == "live.screen.format")
  remember(negotiated_, "format_epoch");
 else if (event == "live.screen.delivered")
  remember(delivered_, "sequence");
 else if (event == "live.screen.transfer") {
  if (record.at("stage") == "settle" && record.at("code") == 0) remember(transferred_, "frame");
 } else if (event == "live.screen.input" || event == "live.screen.model_input") {
  const PhysicalFrame physical{session, scalar(record, "frame")};
  REQUIRE(physical.first != 0U);
  REQUIRE(physical.second != 0U);
  if (event == "live.screen.input") {
   // Ingress can retry the same candidate identity before admission.
   REQUIRE((inputs_.size() < kAcceptanceRecordLimit || inputs_.contains(physical)));
   inputs_.insert_or_assign(physical, record);
  } else {
   REQUIRE(models_.size() < kAcceptanceRecordLimit);
   models_.emplace(physical, record);
  }
 } else if (event == "live.screen.portal_authorized") {
  REQUIRE(authorized_.is_null());
  authorized_ = record;
 } else if (event == "live.screen.portal_closed") {
  REQUIRE(closed_.is_null());
  closed_ = record;
 } else if (event == "live.screen.dma_formats")
  formats_ = record;
 else if (event == "live.screen.dma_rejected")
  rejected_ = record;
}
void ScreenAudit::read_application(const std::filesystem::path& path) {
 // The session archives previous runs before launch. Only the current file and
 // its numbered siblings belong to this run. Consume the oldest generation first.
 const auto prefix = path.stem().string() + ".";
 const auto suffix = path.extension().string();
 std::map<std::uint64_t, std::filesystem::path, std::greater<>> files{{0U, path}};
 for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
  const auto name = entry.path().filename().string();
  if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) || !name.ends_with(suffix) || !entry.is_regular_file()) continue;
  const auto number = std::string_view{name}.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
  std::uint64_t generation = 0;
  const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), generation);
  if (error == std::errc{} && end == number.data() + number.size() && generation > 0) { REQUIRE(files.emplace(generation, entry.path()).second); }
 }
 for (const auto& [_, file] : files) {
  JsonLineCursor cursor(file, 0, JsonLineCursor::Format::FirefoxText);
  cursor.consume(*this, [](const Json&) {}, true);
 }
}
Json ScreenAudit::portal_evidence(bool consented) const {
 REQUIRE_FALSE(closed_.is_null());
 REQUIRE(closed_.at("connection_closed") == true);
 REQUIRE(authorized_.is_null() == !consented);
 if (consented) REQUIRE(authorized_.at("session_path") == closed_.at("session_path"));
 return {{"portal", authorized_}, {"closed", closed_}};
}
auto ScreenAudit::join_failure(const SurfaceAudit& surfaces, bool analysis) const -> std::string_view {
 for (const auto& [frame, model] : models_) {
  const auto input = inputs_.find(frame);
  if (!analysis || input == inputs_.end() || input->second.at("preview") != false) return "provider submission lacks a processing input";
  if (!model.contains("terminal")) return "provider submission lacks its terminal outcome";
 }
 using controller::PresentationSourceKind;
 for (const auto& draw : draws_) {
  const auto& graphics = draw.at("graphics");
  const auto stage = textual(draw, "stage");
  const auto kind = stage == "Upscale" ? PresentationSourceKind::Upscale : stage == "RawAnnotation" || stage == "DerivedAnnotation" ? PresentationSourceKind::Annotation : PresentationSourceKind::Live;
  const auto product = scalar(draw, "product"), input = scalar(draw, "input");
  if (!product || scalar(graphics, "frame_revision") != product || scalar(draw, "presentation") != scalar(graphics, "presentation_revision") ||
      scalar(graphics, "content_session") != presentation_source_session(kind) || !surfaces.settled_image(graphics))
   return "screen sample lacks its submitted and settled product image";
  if (kind == PresentationSourceKind::Live && input != product) return "Live screen draw changed its input revision";
  const auto publication = publications_.find(input);
  if (publication == publications_.end() || !inputs_.contains(publication->second)) return "Live input publication lacks its media frame";
  if (publication->second.first != scalar(draw, "session")) return "Live input publication changed capture session";
  const auto physical = publication->second;
  const auto& attempt = inputs_.at(physical);
  if (!transferred_.contains(physical)) return "Live input publication lacks its completed GPU transfer";
  const auto buffer = delivered_.find({physical.first, scalar(attempt, "sequence")});
  if (buffer == delivered_.end() || attempt.at("physical_generation") != buffer->second.at("physical_generation")) return "Live input lacks its delivered PipeWire buffer";
  const auto format = negotiated_.find({physical.first, scalar(buffer->second, "format_epoch")});
  if (format == negotiated_.end() || format->second.at("fourcc") != attempt.at("fourcc") || attempt.at("transport") != (format->second.at("dma").get<bool>() ? "dma-buf" : "shm") ||
      (format->second.at("dma") == true && format->second.at("modifier") != attempt.at("modifier"))) return "Live buffer lacks its negotiated format";
 }
 return {};
}
void ScreenAudit::check(std::string_view profile, const std::filesystem::path& acceptance_log, const SurfaceAudit& surfaces, const backend::media::capture::test_support::MonitorPattern& monitor,
 const backend::media::capture::test_support::ScreenFixtureObservations& fixture) const {
 const bool host = profile == "live-screen-host", permission = profile == "live-screen-permission", analysis = profile == "live-screen";
 const auto portal = portal_evidence(!permission);
 const auto failure = join_failure(surfaces, analysis);
 INFO(failure);
 REQUIRE(failure.empty());
 if (permission) {
  REQUIRE(draws_.empty());
  REQUIRE(publications_.empty());
  REQUIRE(inputs_.empty());
  append_acceptance_record(acceptance_log, {{"event", "acceptance.screen.permission_cancelled"}, {"closed", portal.at("closed")}});
  return;
 }
 REQUIRE_FALSE(formats_.is_null());
 const auto completed_model = [](const auto& entry) { return entry.second.at("terminal") == std::to_underlying(backend::ml::runtime::AnalysisTerminal::Completed); };
 for (const auto& [physical, model] : models_ | std::views::filter(completed_model)) {
  const auto sampled = inputs_.at(physical).at("sampled").get<std::array<unsigned, 4>>();
  REQUIRE(model.at("size") == std::array<unsigned, 2>{sampled[2], sampled[3]});
  const std::array xs{0U, sampled[2] / 2, sampled[2] - 1}, ys{0U, sampled[3] / 2, sampled[3] - 1};
  for (std::size_t i = 0; i < xs.size(); ++i) {
   const auto bgr = monitor.pixel(sampled[0] + xs[i], sampled[1] + ys[i]);
   CAPTURE(physical, i);
   REQUIRE(model.at("rgb").at(i) == ((bgr[2] << 16) | (bgr[1] << 8) | bgr[0]));
  }
 }
 std::set<std::string> stages, transports;
 for (const auto& draw : draws_) {
  const auto stage = draw.at("stage").get<std::string>();
  INFO(stage);
  stages.insert(stage);
  const auto input = scalar(draw, "input");
  const auto physical = publications_.at(input);
  const auto& source = inputs_.at(physical);
  REQUIRE(portal.at("portal").at("session") == physical.first);
  const auto& delivered = delivered_.at({physical.first, scalar(source, "sequence")});
  const auto& negotiated = negotiated_.at({physical.first, scalar(delivered, "format_epoch")});
  const auto transport = source.at("transport").get<std::string>();
  transports.insert(transport);
  REQUIRE(source.at("session") == scalar(draw, "session"));
  for (const char* field : {"coordinates", "extent", "sampled", "preview"}) REQUIRE(source.at(field) == draw.at(field));
  REQUIRE(draw.at("host") == host);
  REQUIRE_FALSE(source.at("neutral").get<bool>());
  const bool preview = draw.at("preview").get<bool>();
  REQUIRE(draw.at("analyzed") == (analysis && !preview));
  if (analysis) {
   REQUIRE(draw.at("dpr").get<double>() > 1.0);
   if (stage == "Initial") {
    const auto& image = draw.at("image");
    const auto& bounds = draw.at("bounds");
    REQUIRE((bounds[0].get<double>() - image[2].get<double>() > 2 || bounds[1].get<double>() - image[3].get<double>() > 2));
   }
  }
  if (stage == "Upscale" || stage == "RawAnnotation" || stage == "DerivedAnnotation") REQUIRE_FALSE(preview);
  const auto sampled = source.at("sampled").get<std::array<unsigned, 4>>();
  if (!host) {
   REQUIRE(transport == (fixture.dma ? "dma-buf" : "shm"));
   const auto& pixels = draw.at("samples");
   REQUIRE(pixels.size() >= 4);
   std::map<std::string, unsigned> counts;
   for (const auto& sample : pixels) {
    REQUIRE(sample.size() == 7);
    const auto x = sample[0].get<unsigned>(), y = sample[1].get<unsigned>();
    REQUIRE(x >= sampled[0]);
    REQUIRE(x < sampled[0] + sampled[2]);
    REQUIRE(y >= sampled[1]);
    REQUIRE(y < sampled[1] + sampled[3]);
    const auto kind = sample[2].get<std::string>();
    ++counts[kind];
    const auto bgr = monitor.pixel(x, y);
    REQUIRE(sample[6] == 255);
    for (unsigned channel = 0; channel < 3; ++channel) {
     const auto actual = sample[3 + channel].get<int>();
     const int expected = bgr[2 - channel];
     CAPTURE(x, y, kind, channel, expected, actual);
     if (kind == "handle")
      REQUIRE(actual >= 245);
     else if (kind == "shaded") {
      const double srgb = expected / 255.;
      const double linear = srgb <= .04045 ? srgb / 12.92 : std::pow((srgb + .055) / 1.055, 2.4);
      const double shaded = linear * .44;
      const auto encoded = 255 * (shaded <= .0031308 ? 12.92 * shaded : 1.055 * std::pow(shaded, 1 / 2.4) - .055);
      REQUIRE(std::min(std::abs(actual - expected * .44), std::abs(actual - encoded)) <= 4);
     } else {
      REQUIRE((kind == "edge" || kind == "clean"));
      REQUIRE(std::abs(actual - expected) <= 4);
     }
    }
   }
   REQUIRE(counts["clean"] > 0);
   if (preview) {
    REQUIRE(counts["handle"] == 2);
    REQUIRE(counts["shaded"] > 0);
   } else
    REQUIRE(counts["edge"] == 2);
  } else
   REQUIRE(draw.at("samples").empty());
  const auto [first, last] = models_.equal_range(physical);
  const auto completed = std::find_if(first, last, completed_model);
  REQUIRE((completed != last) == (analysis && !preview));
  append_acceptance_record(acceptance_log, {{"event", "acceptance.screen.frame"}, {"profile", profile}, {"stage", stage}, {"input", input}, {"product", draw.at("product")},
                                            {"presentation", draw.at("presentation")}, {"graphics", draw.at("graphics")}, {"source", source},
                                            {"negotiated", negotiated}, {"delivered", delivered}, {"transfer", transferred_.at(physical)},
                                            {"model", completed != last ? completed->second : Json(nullptr)}, {"analyzed", draw.at("analyzed")}, {"canvas_samples", draw.at("samples").size()}});
 }
 std::set<std::string> expected{"Initial", "Center", "Reopened", "Applied"};
 if (analysis)
  expected.insert(
   {"Moved", "Edge", "Corner", "Width", "Typed", "Reset", "EditingApplied", "Resized", "ChangedDraft", "Cancelled", "Leaving", "Navigated", "Retained", "RawAnnotation", "Upscale",
    "DerivedAnnotation"});
 REQUIRE(stages == expected);
 if (analysis) {
  REQUIRE(annotation_opens_.size() == 2);
  const auto retained = std::ranges::find_if(draws_, [](const auto& draw) { return draw.at("stage") == "Retained"; });
  REQUIRE(retained != draws_.end());
  for (const auto& draw : draws_) {
   const auto stage = textual(draw, "stage");
   if (stage == "Upscale" || stage == "RawAnnotation" || stage == "DerivedAnnotation") REQUIRE(draw.at("input") == retained->at("product"));
  }
  std::set<std::string> opened;
  for (const auto& open : annotation_opens_) {
   REQUIRE(opened.insert(open.at("control").get<std::string>()).second);
   const bool raw = open.at("control") == "Live";
   REQUIRE((raw || open.at("control") == "Upscale"));
   const auto owner = std::ranges::find_if(draws_, [&](const auto& draw) { return draw.at("stage") == (raw ? "Retained" : "Upscale"); });
   REQUIRE(owner != draws_.end());
   REQUIRE(scalar(open, "detail") == scalar(*owner, "product"));
   REQUIRE(scalar(open, "a") == 0);
   REQUIRE(scalar(open, "b") == 0);
   REQUIRE(scalar(open, "c") > 0);
   REQUIRE(scalar(open, "d") > 0);
  }
 }
 const auto* desktop = std::getenv("WAYLAND_DISPLAY");
 append_acceptance_record(acceptance_log, {{"event", "acceptance.screen.session"}, {"profile", profile}, {"wayland_display", desktop ? desktop : ""}, {"portal", portal.at("portal")},
                                           {"closed", portal.at("closed")}, {"transports", transports}, {"render_node", monitor.render_node}, {"formats", formats_}, {"rejected", rejected_},
                                           {"producer_frames", fixture.published}, {"private_monitor_selections", host ? Json(nullptr) : Json(fixture.monitor_selections)}});
 if (profile == "live-screen-dma" && !transports.contains("dma-buf")) {
  REQUIRE((!formats_.at("linear_xrgb").get<bool>() || !rejected_.is_null()));
  SKIP("No compatible linear XRGB8888 EGL/CUDA transfer. The session evidence records the advertised formats, import refusal and actual transport.");
 }
 if (analysis) REQUIRE(transports == std::set<std::string>{"shm"});
}
}  // namespace mmltk::acceptance::wayland
