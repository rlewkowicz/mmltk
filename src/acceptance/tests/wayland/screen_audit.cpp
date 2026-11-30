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
 ++published_count_;
 const auto frame = PhysicalFrame{scalar(record, "detail"), scalar(record, "value")};
 REQUIRE(frame.first != 0U);
 REQUIRE(frame.second != 0U);
 if (!replay_) replay_ = std::make_unique<AuditReplay>();
 const AuditReplay::Key revision{0, 0, scalar(record, "sequence")};
 REQUIRE_FALSE(replay_->read(revision));
 replay_->write(revision, frame);
}
void ScreenAudit::browser(const Json& record, SurfaceAudit& surfaces) {
 const auto event = textual(record, "event");
 if (event == "integration.screen.draw") {
  REQUIRE(draws_.size() < kAcceptanceGenerationLimit);
  auto& draw = draws_.emplace_back(record);
  draw.at("graphics")["draw_identity"] = surfaces.pin_submitted_draw(textual(record, "control"));
 } else if (event == "integration.screen.annotation_open") {
  REQUIRE(annotation_opens_.size() < 2U);
  annotation_opens_.push_back(record);
 }
}
void ScreenAudit::consume(const Json& record) {
 const auto event = textual(record, "event");
 const auto session = scalar(record, "session");
 const PhysicalFrame physical{session, scalar(record, "frame")};
 const bool sampled = wanted_frames_.contains(physical);
 if (delivery_pass_) {
  if (event == "live.screen.format") {
   const PhysicalFrame key{session, scalar(record, "format_epoch")};
   if (wanted_formats_.contains(key)) REQUIRE(negotiated_.emplace(key, record).second);
  } else if (event == "live.screen.delivered") {
   const PhysicalFrame key{session, scalar(record, "sequence")};
   if (wanted_buffers_.contains(key)) REQUIRE(delivered_.emplace(key, record).second);
  } else if (event == "live.screen.model_input" && scalar(record, "terminal") == std::to_underlying(backend::ml::runtime::AnalysisTerminal::Completed)) {
   const Submission submission{physical, scalar(record, "generation")};
   if (wanted_models_.contains(submission)) models_.try_emplace(submission, record);
  }
  return;
 }
 if (event == "live.screen.delivered") {
  const auto sequence = scalar(record, "sequence");
  if (!session || sequence <= last_delivery_[session]) {
   model_failure_ = "delivery sequence repeated or regressed";
   return;
  }
  last_delivery_[session] = sequence;
  ++delivered_count_;
  if (preparing_) ++preparing_deliveries_;
  const auto arrival = scalar(record, "ingress_ns");
  if (!first_arrival_) first_arrival_ = arrival;
  last_arrival_ = arrival;
 } else if (event == "live.screen.transfer" && record.at("stage") == "settle" && record.at("code") == 0) {
  ++transfers_;
  if (!replay_) replay_ = std::make_unique<AuditReplay>();
  if (!replay_->read({2, session, physical.second})) {
   ++unique_transferred_;
   replay_->write({2, session, physical.second}, true);
   if (const auto input = replay_->read({1, session, physical.second})) {
    const AuditReplay::Key buffer{3, session, input->at(2).get<std::uint64_t>()};
    if (!replay_->read(buffer)) {
     ++consumed_buffers_;
     replay_->write(buffer, true);
    }
   }
  }
  if (sampled) REQUIRE(transferred_.emplace(physical, record).second);
 } else if (event == "live.screen.input") {
  REQUIRE(session != 0U);
  REQUIRE(physical.second != 0U);
  ++input_attempts_;
  // A retried ingress identity belongs to its latest attempted buffer. The
  // provider can finish well after other inputs arrived, including undrawn ones.
  if (!replay_) replay_ = std::make_unique<AuditReplay>();
  replay_->write({1, session, physical.second}, {record.at("preview"), record.value("sampled", Json{}), record.at("sequence")});
  if (sampled) inputs_.insert_or_assign(physical, record);
 } else if (event == "live.screen.model_input") {
  ++model_calls_;
  const auto input = replay_ ? replay_->read({1, session, physical.second}) : std::nullopt;
  if (!input || input->at(0) != false) model_failure_ = "provider submission lacks a processing input";
  if (!monitor_ && record.contains("rgb")) model_failure_ = "host screen evidence contains private color samples";
  if (!record.contains("terminal") || scalar(record, "terminal") > std::to_underlying(backend::ml::runtime::AnalysisTerminal::ExecutionFailure))
   model_failure_ = "provider submission lacks its terminal outcome";
  else if (scalar(record, "terminal") == std::to_underlying(backend::ml::runtime::AnalysisTerminal::Completed)) {
   ++model_completions_;
   if (monitor_ && input) {
    const auto area = input->at(1).get<std::array<unsigned, 4>>();
    REQUIRE(record.at("size") == std::array<unsigned, 2>{area[2], area[3]});
    const std::array xs{0U, area[2] / 2, area[2] - 1}, ys{0U, area[3] / 2, area[3] - 1};
    for (unsigned i = 0; i < 3; ++i) {
     const auto bgr = monitor_->pixel(area[0] + xs[i], area[1] + ys[i]);
     REQUIRE(record.at("rgb").at(i) == ((bgr[2] << 16) | (bgr[1] << 8) | bgr[0]));
    }
   }
  }
 } else if (event == "live.analysis.preparing")
  preparing_ = record.at("active").get<bool>();
 else if (event == "live.analysis.replaced")
  ++replacements_;
 else if (event == "live.analysis.pool") {
  maximum_pool_ = std::max(maximum_pool_, scalar(record, "slots"));
  maximum_storage_ = std::max(maximum_storage_, scalar(record, "slot_bytes"));
 } else if (event == "live.screen.published") {
  maximum_receiver_ = std::max(maximum_receiver_, scalar(record, "receiver_slots"));
  const auto revision = scalar(record, "revision");
  if (const auto publication = publications_.find(revision); publication != publications_.end()) {
   const auto time = scalar(record, "committed_ns");
   if (publication->second != physical || !time)
    model_failure_ = "committed screen revision changed its physical input or lacks its time";
   else if (!committed_.emplace(PhysicalFrame{session, revision}, Publication{time, scalar(record, "generation")}).second)
    model_failure_ = "sampled screen revision was committed twice";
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
ScreenApplicationLog::~ScreenApplicationLog() {
 if (!directory_.empty()) {
  std::error_code ignored;
  std::filesystem::remove_all(directory_, ignored);
 }
}
void ScreenApplicationLog::observe(const std::filesystem::path& active) {
 std::error_code error;
 if (!std::filesystem::is_regular_file(active, error)) return;
 if (generations_ && std::filesystem::equivalent(active, file(generations_ - 1), error)) return;
 if (directory_.empty()) {
  auto name = (active.parent_path() / ".screen-log-XXXXXX").string();
  if (!::mkdtemp(name.data())) throw std::runtime_error("cannot retain rotated screen evidence beside " + active.string());
  directory_ = name;
 }
 // The session archives previous runs before launch. Only the current file and
 // its numbered siblings belong to this run. Consume the oldest generation first.
 const auto prefix = active.stem().string() + ".";
 const auto suffix = active.extension().string();
 std::map<std::uint64_t, std::filesystem::path, std::greater<>> files{{0U, active}};
 for (const auto& entry : std::filesystem::directory_iterator(active.parent_path())) {
  const auto name = entry.path().filename().string();
  if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) || !name.ends_with(suffix) || !entry.is_regular_file()) continue;
  const auto number = std::string_view{name}.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
  std::uint64_t generation = 0;
  const auto [end, parsed] = std::from_chars(number.data(), number.data() + number.size(), generation);
  if (parsed == std::errc{} && end == number.data() + number.size() && generation > 0) { REQUIRE(files.emplace(generation, entry.path()).second); }
 }
 auto next = files.begin();
 if (generations_) {
  next = std::ranges::find_if(files, [&](const auto& entry) { return std::filesystem::equivalent(entry.second, file(generations_ - 1), error); });
  if (next == files.end()) throw std::runtime_error("screen evidence rotated beyond the retained log history");
  ++next;
 }
 for (; next != files.end(); ++next) {
  std::filesystem::create_hard_link(next->second, file(generations_));
  ++generations_;
 }
}
void ScreenAudit::read_application(const ScreenApplicationLog& log, const backend::media::capture::test_support::MonitorPattern* monitor) {
 monitor_ = monitor;
 for (const auto& draw : draws_) {
  const auto revision = scalar(draw, "input");
  if (const auto frame = replay_ ? replay_->read({0, 0, revision}) : std::nullopt) {
   const auto physical = frame->get<PhysicalFrame>();
   publications_.emplace(revision, physical);
   wanted_frames_.insert(physical);
  }
 }
 const auto scan = [&] {
  for (std::size_t i = 0; i < log.size(); ++i) {
   JsonLineCursor cursor(log.file(i), 0, JsonLineCursor::Format::FirefoxText);
   cursor.consume(*this, [](const Json&) {}, true);
  }
 };
 scan();
 for (const auto& [frame, input] : inputs_) {
  wanted_buffers_.emplace(frame.first, scalar(input, "sequence"));
  wanted_formats_.emplace(frame.first, scalar(input, "format_epoch"));
 }
 for (const auto& [key, publication] : committed_) {
  if (publication.generation) wanted_models_.emplace(publications_.at(key.second), publication.generation);
 }
 delivery_pass_ = true;
 if (!inputs_.empty()) scan();
 monitor_ = nullptr;
 replay_.reset();
}
Json ScreenAudit::portal_evidence(bool consented) const {
 REQUIRE_FALSE(closed_.is_null());
 REQUIRE(closed_.at("connection_closed") == true);
 REQUIRE(authorized_.is_null() == !consented);
 if (consented) REQUIRE(authorized_.at("session_path") == closed_.at("session_path"));
 return {{"portal", authorized_}, {"closed", closed_}};
}
auto ScreenAudit::join_failure(const SurfaceAudit& surfaces, bool analysis) const -> std::string_view {
 if (!model_failure_.empty()) return model_failure_;
 if (!analysis && model_calls_) return "provider ran while screen analysis was disabled";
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
  if (!committed_.contains({physical.first, input})) return "sampled screen revision lacks its committed physical input";
  const auto& attempt = inputs_.at(physical);
  if (!transferred_.contains(physical)) return "Live input publication lacks its completed GPU transfer";
  const auto buffer = delivered_.find({physical.first, scalar(attempt, "sequence")});
  if (buffer == delivered_.end() || (attempt.at("physical_generation") != buffer->second.at("physical_generation") || attempt.at("format_epoch") != buffer->second.at("format_epoch")))
   return "Live input lacks its delivered PipeWire buffer";
  const auto format = negotiated_.find({physical.first, scalar(buffer->second, "format_epoch")});
  if (format == negotiated_.end() || format->second.at("fourcc") != attempt.at("fourcc") || attempt.at("transport") != (format->second.at("dma").get<bool>() ? "dma-buf" : "shm") ||
      (format->second.at("dma") == true && format->second.at("modifier") != attempt.at("modifier")))
   return "Live buffer lacks its negotiated format";
 }
 return {};
}
void ScreenAudit::check(std::string_view profile, const std::filesystem::path& acceptance_log, const SurfaceAudit& surfaces, const backend::media::capture::test_support::MonitorPattern& monitor,
 const backend::media::capture::test_support::ScreenFixtureObservations& fixture) const {
 const bool host = profile == "live-screen-host", permission = profile == "live-screen-permission", full = profile == "live-screen", masks = profile == "live-screen-masks",
            analysis = full || host || masks;
 const auto portal = portal_evidence(!permission);
 const auto failure = join_failure(surfaces, analysis);
 INFO(failure);
 REQUIRE(failure.empty());
 if (permission) {
  REQUIRE(draws_.empty());
  REQUIRE(publications_.empty());
  REQUIRE(input_attempts_ == 0);
  REQUIRE(published_count_ == 0);
  append_acceptance_record(acceptance_log, {{"event", "acceptance.screen.permission_cancelled"}, {"closed", portal.at("closed")}});
  return;
 }
 REQUIRE_FALSE(formats_.is_null());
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
  if (full) {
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
      if (masks && !preview && stage != "MaskOff") {
       const int red = channel == 0 ? 255 : 0;
       constexpr double alpha = 115.0 / 255.0;
       const auto blended = (1 - alpha) * expected + alpha * red;
       REQUIRE(std::abs(actual - blended) <= 4);
      } else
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
  const auto commit = committed_.find({physical.first, input});
  REQUIRE(commit != committed_.end());
  const auto completed = models_.find({physical, commit->second.generation});
  REQUIRE((completed != models_.end()) == (analysis && !preview));
  if (stage == "Native" || stage == "Onnx" || stage == "TensorRt") REQUIRE(scalar(draw, "model_generation") == commit->second.generation);
  const auto arrival = scalar(delivered, "ingress_ns");
  REQUIRE(arrival > 0U);
  REQUIRE(commit->second.time_ns >= arrival);
  if (host && completed != models_.end()) REQUIRE_FALSE(completed->second.contains("rgb"));
  append_acceptance_record(acceptance_log,
   {{"event", "acceptance.screen.frame"}, {"ingress_to_receiver_ns", commit->second.time_ns - arrival}, {"profile", profile}, {"stage", stage}, {"input", input}, {"product", draw.at("product")},
    {"presentation", draw.at("presentation")}, {"graphics", draw.at("graphics")}, {"source", source}, {"negotiated", negotiated}, {"delivered", delivered}, {"transfer", transferred_.at(physical)},
    {"model", completed != models_.end() ? completed->second : Json(nullptr)}, {"analyzed", draw.at("analyzed")}, {"canvas_samples", draw.at("samples").size()}});
 }
 std::set<std::string> expected{"Initial", "Center", "Reopened", "Applied"};
 if (full || host) expected.insert({"Native", "Onnx", "TensorRt"});
 if (masks) {
  expected.insert("MaskOff");
  const auto drawn = [&](std::string_view stage) { return std::ranges::find_if(draws_, [&](const Json& draw) { return textual(draw, "stage") == stage; }); };
  const auto applied = drawn("Applied"), off = drawn("MaskOff");
  REQUIRE(applied != draws_.end());
  REQUIRE(off != draws_.end());
  const auto enabled_revision = scalar(*applied, "input"), disabled_revision = scalar(*off, "input");
  REQUIRE(disabled_revision > enabled_revision);
  REQUIRE(publications_.at(disabled_revision) == publications_.at(enabled_revision));
  const auto session = scalar(*applied, "session");
  REQUIRE(committed_.at({session, disabled_revision}).generation == committed_.at({session, enabled_revision}).generation);
 }
 if (full)
  expected.insert(
   {"Moved", "Edge", "Corner", "Width", "Typed", "Reset", "EditingApplied", "Resized", "ChangedDraft", "Cancelled", "Leaving", "Navigated", "Retained", "RawAnnotation", "Upscale",
    "DerivedAnnotation"});
 REQUIRE(stages == expected);
 if (full) {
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
 if (full) {
  REQUIRE(delivered_count_ > draws_.size());
  REQUIRE(preparing_deliveries_ > 0);
 }
 if (analysis) {
  REQUIRE(model_completions_ > 0);
  REQUIRE(maximum_pool_ > 0);
  REQUIRE(maximum_storage_ > 0);
  REQUIRE(maximum_receiver_ > 0);
 }
 REQUIRE(consumed_buffers_ <= delivered_count_);
 const auto elapsed_ns = last_arrival_ - first_arrival_;
 const double seconds = static_cast<double>(elapsed_ns) / 1e9;
 const auto* desktop = std::getenv("WAYLAND_DISPLAY");
 append_acceptance_record(
  acceptance_log, {{"event", "acceptance.screen.session"}, {"profile", profile}, {"wayland_display", desktop ? desktop : ""}, {"portal", portal.at("portal")}, {"closed", portal.at("closed")},
                   {"transports", transports}, {"render_node", monitor.render_node}, {"formats", formats_}, {"rejected", rejected_}, {"delivered", delivered_count_},
                   {"arrival_interval_ns", elapsed_ns}, {"delivered_fps", seconds > 0 && delivered_count_ ? static_cast<double>(delivered_count_ - 1) / seconds : 0.0},
                   {"completed_submissions_per_second", seconds > 0 ? static_cast<double>(model_completions_) / seconds : 0.0}, {"deliveries_during_preparation", preparing_deliveries_},
                   {"unique_source_buffers_transferred", consumed_buffers_}, {"deliveries_without_transfer", delivered_count_ - consumed_buffers_}, {"provider_calls", model_calls_},
                   {"completed_submissions", model_completions_}, {"pending_inputs_replaced", replacements_}, {"input_attempts", input_attempts_}, {"completed_transfers", transfers_},
                   {"unique_transferred_inputs", unique_transferred_}, {"receiver_publications", published_count_}, {"maximum_analysis_slots", maximum_pool_}, {"maximum_slot_bytes", maximum_storage_},
                   {"maximum_receiver_slots", maximum_receiver_}, {"producer_frames", fixture.published}, {"private_monitor_selections", host ? Json(nullptr) : Json(fixture.monitor_selections)}});
 if (profile == "live-screen-dma" && !transports.contains("dma-buf")) {
  REQUIRE((!formats_.at("linear_xrgb").get<bool>() || !rejected_.is_null()));
  SKIP("No compatible linear XRGB8888 EGL/CUDA transfer. The session evidence records the advertised formats, import refusal and actual transport.");
 }
 if (full) REQUIRE(transports == std::set<std::string>{"shm"});
}
}  // namespace mmltk::acceptance::wayland
