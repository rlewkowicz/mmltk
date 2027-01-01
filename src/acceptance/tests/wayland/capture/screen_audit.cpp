#include "screen_audit.h"
#include "test_support/profile/sample_quantiles.h"
#include "artifact_cursor.h"
#include "audit_facts.h"
#include "audits/surface_audit.h"
#include "backend/media/capture/tests/support/screen_capture_fixture.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/ml/runtime/analysis_terminal.h"
#include "controller/contracts/visual_source.h"
#include "controller/contracts/integration_scenarios.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <catch2/catch_test_macros.hpp>
#include "pch_std.h"

namespace mmltk::acceptance::wayland {
using Json = nlohmann::json;

namespace {
using backend::ml::runtime::AnalysisTerminal;

std::optional<AnalysisTerminal> analysis_terminal(const Json& record) {
  const auto value = scalar(record, "terminal", std::numeric_limits<std::uint64_t>::max());
  if (!std::in_range<std::underlying_type_t<AnalysisTerminal>>(value))
    return std::nullopt;
  const auto terminal = static_cast<AnalysisTerminal>(value);
  if (!frameworks::reflection::enum_contains(terminal))
    return std::nullopt;
  return terminal;
}
}  // namespace

ScreenAudit::ProviderCall::ProviderCall(const Json& record)
    : session(scalar(record, "session")),
      installation(scalar(record, "installation")),
      generation(scalar(record, "generation")),
      frame(scalar(record, "frame")),
      started_ns(scalar(record, "started_ns")) {
}

void ScreenAudit::record_window(ProductionWindow window) {
  if (windows_.size() >= 5 ||
      (!windows_.empty() &&
       window.frames.front().sequence <= windows_.back().production.frames.back().sequence))
    throw std::logic_error("unexpected or overlapping screen production measurement");
  windows_.emplace_back().production = std::move(window);
}

void ScreenAudit::observe_call(const Json& record, bool starting) {
  const ProviderCall call(record);
  const auto ended = scalar(record, "ended_ns");
  if (!call.session || !call.installation || !call.generation || !call.frame || !call.started_ns ||
      (!starting && ended < call.started_ns)) {
    model_failure_ = "provider call lacks its identity or an ordered terminal time";
    return;
  }
  if (starting) {
    if (pending_receipts_.size() >= kPendingProviderReceipts ||
        call.started_ns <= previous_model_start_ || call.started_ns < previous_model_end_) {
      model_failure_ = "provider started overlapping calls";
      return;
    }
    for (auto& [pending, following_start] : pending_receipts_)
      if (!following_start)
        following_start = call.started_ns;
    pending_receipts_.emplace(call, 0);
    previous_model_start_ = call.started_ns;
  } else {
    const auto terminal = analysis_terminal(record);
    const auto pending = pending_receipts_.find(call);
    if (pending == pending_receipts_.end() || !terminal) {
      model_failure_ = "provider terminal lacks its started call or recognized outcome";
      return;
    }
    if (pending->second && ended > pending->second)
      model_failure_ = "provider started overlapping calls";
    pending_receipts_.erase(pending);
    previous_model_end_ = std::max(previous_model_end_, ended);
    if (record.at("cold") == true) {
      REQUIRE(cold_models_.size() < kAcceptanceGenerationLimit);
      auto& cold = cold_models_.emplace_back(record);
      const auto prepared = preparation_.find(call.installation);
      if (*terminal != AnalysisTerminal::Completed || prepared == preparation_.end() ||
          !prepared->second.front() || prepared->second.back() < prepared->second.front() ||
          prepared->second.back() > call.started_ns) {
        model_failure_ = "cold provider completion lacks ordered installation timestamps";
      } else {
        cold["preparing_ns"] = prepared->second.front();
        cold["prepared_ns"] = prepared->second.back();
        cold["preparation_duration_ns"] = prepared->second.back() - prepared->second.front();
        cold["first_inference_duration_ns"] = ended - call.started_ns;
      }
    }
  }
  for (auto& window : windows_) {
    const auto& ticks = window.production.frames;
    if (call.started_ns < ticks.front().produced_ns || call.started_ns >= ticks.back().produced_ns)
      continue;
    if (starting) {
      REQUIRE(window.model_outcomes.size() < window.frames.size() + 1);
      if (!window.model_outcomes.try_emplace(call).second)
        model_failure_ = "duplicate measured model call";
    } else {
      const auto entry = window.model_outcomes.find(call);
      if (entry == window.model_outcomes.end() || !entry->second.terminal.is_null())
        model_failure_ = "provider terminal lacks a unique measured start";
      else
        entry->second.terminal = record;
    }
    break;
  }
}

Json ScreenAudit::provider_input(const ProviderCall& call, std::uint64_t session) {
  const auto input = replay_ ? replay_->read({6, call.session, call.frame}) : std::nullopt;
  const auto valid_crop = [](const Json& area) {
    return area.is_array() && area.size() == 4 &&
           std::ranges::all_of(
               area, [](const Json& component) { return component.is_number_unsigned(); }) &&
           area[2] > 0 && area[3] > 0;
  };
  if (!input || (session && session != call.session) || input->at("preview") != false ||
      !valid_crop(input->at("sampled")) || scalar(*input, "ready_ns") > call.started_ns) {
    model_failure_ = "provider start lacks its accepted and published processing input";
    return nullptr;
  }
  return *input;
}

void ScreenAudit::observe_latency(const Json& record) {
  const auto event = textual(record, "event");
  if (event == "live.screen.ingress_allocated") {
    REQUIRE(allocations_.size() < kAcceptanceGenerationLimit);
    allocations_.push_back(record);
    return;
  }
  if (event == "live.analysis.preparing") {
    REQUIRE(preparation_.size() < kAcceptanceGenerationLimit);
    preparation_[scalar(record, "generation")][record.at("active") == true ? 0 : 1] =
        scalar(record, "steady_ns");
    return;
  }
  if (event == "live.analysis.started" || event == "live.analysis.terminal") {
    observe_call(record, event == "live.analysis.started");
    return;
  }
  if (event != "live.screen.delivered" && event != "live.screen.accepted" &&
      event != "live.screen.gpu_ready")
    return;
  if (!replay_)
    replay_ = std::make_unique<AuditReplay>();
  const auto session = scalar(record, "session");
  const auto frame = scalar(record, "frame");
  const auto local = scalar(record, "sequence");
  const bool accepted = event == "live.screen.accepted", ready = event == "live.screen.gpu_ready";
  if (!delivery_pass_ && accepted) {
    if (replay_->read({5, session, frame}))
      model_failure_ = "screen frame accepted twice";
    replay_->write({5, session, frame}, record);
    return;
  }
  if (!delivery_pass_ && ready)
    return;
  if (event == "live.screen.delivered") {
    if (!record.value("has_header", false) || !record.value("has_pts", false) ||
        !record.value("capture_time_from_pts", false)) {
      model_failure_ = "fixture delivery lacks an original producer sequence or PTS";
      return;
    }
    replay_->write({4, session, local}, record);
  }
  const auto submission = ready ? replay_->read({5, session, frame}) : std::nullopt;
  const auto source = submission ? scalar(*submission, "sequence") : local;
  const auto delivery =
      ready || accepted ? replay_->read({4, session, source}) : std::optional<Json>(record);
  if (!delivery) {
    model_failure_ = "screen timing lacks an accepted input or original delivery";
    return;
  }
  const auto produced = scalar(*delivery, "producer_pts"),
             seq = scalar(*delivery, "producer_sequence");
  const auto published = ready ? scalar(record, "ready_ns") : 0;
  Measurement::Publication publication;
  if (ready) {
    const auto input = replay_->read({1, session, frame});
    const auto ingress = scalar(*delivery, "ingress_ns"), admitted = scalar(record, "accepted_ns");
    if (!submission || !input || input->at(2) != source || !produced || produced > ingress ||
        ingress > admitted || admitted > published ||
        scalar(*submission, "accepted_ns") != admitted) {
      model_failure_ = "usable GPU frame lacks its original source timestamp and input identity";
      return;
    }
    if (replay_->read({6, session, frame})) {
      model_failure_ = "duplicate GPU publication for a physical input";
      return;
    }
    replay_->write({6, session, frame}, {{"session", session},
                                         {"frame", frame},
                                         {"local_sequence", source},
                                         {"producer_sequence", seq},
                                         {"producer_pts", produced},
                                         {"accepted_ns", admitted},
                                         {"ready_ns", published},
                                         {"preview", input->at(0)},
                                         {"sampled", input->at(1)}});
    auto joined = std::make_shared<Json>(
        Json{{"delivered", *delivery}, {"submission", *submission}, {"ready", record}});
    auto& details = joined->at("ready");
    details.update({{"preview", input->at(0)},
                    {"sampled", input->at(1)},
                    {"transport", input->at(3)},
                    {"modifier", input->at(4)}});
    publication = std::move(joined);
    if (first_ready_.is_null())
      first_ready_ = *publication;
  }
  const auto authorized_session = scalar(authorized_, "session");
  for (auto& window : windows_) {
    const auto& ticks = window.production.frames;
    if (publication && session == (authorized_session ? authorized_session : window.session)) {
      // A source produced before the window may first become usable inside it.
      const auto tick =
          std::ranges::lower_bound(ticks, published, {}, &ProductionWindow::Frame::produced_ns);
      if (tick != ticks.end()) {
        auto& usable = window.usable[static_cast<std::size_t>(tick - ticks.begin())];
        if (!usable || produced > scalar(usable->at("delivered"), "producer_pts"))
          usable = publication;
      }
    }
    const auto first = ticks.front().sequence;
    // The final produced frame closes the last measured interval. A crop edit
    // after that boundary may legitimately sample that same producer buffer again.
    if (seq < first || seq - first >= window.frames.size() - 1)
      continue;
    auto& sample = window.frames[seq - first];
    if (event == "live.screen.delivered") {
      if (!sample.delivery.is_null())
        model_failure_ = "producer sequence delivered twice in stable interval";
      if (window.session && window.session != session)
        model_failure_ = "production window spans different capture sessions";
      if (authorized_session && authorized_session != session)
        model_failure_ = "measured input came from another authorized capture session";
      window.session = session;
      sample.delivery = record;
    } else if (session != scalar(sample.delivery, "session") ||
               source != scalar(sample.delivery, "sequence")) {
      model_failure_ = "fixture timing changed source identity";
    } else if (accepted) {
      if (!sample.submission.is_null())
        model_failure_ = "duplicate accepted input in stable interval";
      sample.submission = record;
    } else {
      sample.publication = publication;
    }
  }
}

Json ScreenAudit::latency_evidence(std::size_t index) const {
  const auto& window = windows_.at(index);
  const auto& ticks = window.production.frames;
  const auto& format = window.production.mode.format;
  const auto rate = format.rate;
  const auto period = window.production.nominal_period_ns();
  std::map<std::string, std::vector<double>> samples;
  std::uint64_t success{}, late{}, superseded{}, missed_ticks{}, stale{}, dropped{}, admitted{},
      invalid{period == 0};
  std::set<std::uint64_t> slots, slot_counts, generations;
  auto last_usable = window.usable.front();
  std::uint64_t newest_pts = last_usable ? scalar(last_usable->at("delivered"), "producer_pts") : 0;
  Json violations = Json::array(), maximum_publication, maximum_age_at_tick;
  std::uint64_t max_latency{}, max_age{};
  std::uint64_t unavailable{};
  const auto add = [&](const char* name, std::uint64_t from, std::uint64_t to) {
    if (!from || to < from)
      ++invalid;
    else
      samples[name].push_back(static_cast<double>(to - from));
  };
  for (std::size_t i = 0; i + 1 < ticks.size(); ++i) {
    const auto interval = window.production.interval(i);
    const auto& t = interval.frame;
    const auto& next = interval.next;
    const auto& sample = window.frames[i];
    if (!interval.ordered())
      ++invalid;
    const auto gaps = interval.missed_ticks();
    missed_ticks += gaps;
    if (interval.period_ns())
      samples["source_period_ns"].push_back(static_cast<double>(interval.period_ns()));
    else
      ++invalid;
    if (!sample.delivery.is_null()) {
      if (scalar(sample.delivery, "producer_pts") != t.produced_ns ||
          scalar(sample.delivery, "producer_sequence") != t.sequence)
        ++invalid;
      superseded += scalar(sample.delivery, "superseded");
      add("production_to_delivery_ns", t.produced_ns, scalar(sample.delivery, "ingress_ns"));
    }
    bool over_period{};
    std::uint64_t latency{};
    if (!sample.submission.is_null())
      ++admitted;
    if (!sample.publication)
      ++dropped;
    else {
      const auto& ready = sample.publication->at("ready");
      ++success;
      const auto accepted = scalar(ready, "accepted_ns"), callback = scalar(ready, "callback_ns"),
                 published = scalar(ready, "ready_ns");
      if (sample.submission.is_null() || accepted != scalar(sample.submission, "accepted_ns") ||
          ready.at("preview") != (index == 0))
        ++invalid;
      if (ready.at("transport") != "dma-buf" || !format.modifier ||
          ready.at("modifier") != *format.modifier)
        ++invalid;
      if (!index && ready.at("sampled") != Json::array({0, 0, format.width, format.height}))
        ++invalid;
      if (index && (ready.at("sampled").at(2) != 640 || ready.at("sampled").at(3) != 640))
        ++invalid;
      const auto import = scalar(ready, "import_begin"), bound = scalar(ready, "imported"),
                 draw = scalar(ready, "drawn");
      const auto mapped = scalar(ready, "mapped"), copied = scalar(ready, "copied"),
                 unmapped = scalar(ready, "unmapped");
      const bool direct = ready.value("direct_pool", false);
      add("delivery_to_submission_ns", scalar(sample.delivery, "ingress_ns"), accepted);
      add("submission_to_import_ns", accepted, import);
      add("egl_import_bind_cpu_ns", import, bound);
      add("gl_submit_cpu_ns", bound, draw);
      add("cuda_map_submit_cpu_ns", draw, mapped);
      if (direct) {
        if (copied || unmapped || scalar(ready, "arrayed"))
          ++invalid;
        add("map_to_callback_ns", mapped, callback);
      } else {
        add("cuda_copy_submit_cpu_ns", mapped, copied);
        add("cuda_unmap_submit_cpu_ns", copied, unmapped);
        add("unmap_to_callback_ns", unmapped, callback);
      }
      const auto settling = scalar(ready, "settling_ns"), settled = scalar(ready, "settled_ns");
      add("callback_to_owner_ns", callback, settling);
      add("settlement_cpu_ns", settling, settled);
      add("settled_to_publication_ns", settled, published);
      add("production_to_gpu_ns", t.produced_ns, published);
      constexpr std::array stages{"cuda_map_gpu_ns", "cuda_copy_gpu_ns", "cuda_unmap_gpu_ns"};
      for (unsigned j = 0; j < stages.size(); ++j) {
        const auto ms = ready.at("cuda_ms").at(j).get<double>();
        if (direct && j != 1) {
          if (ms != -1)
            ++invalid;
          continue;
        }
        if (!std::isfinite(ms) || ms < 0)
          ++invalid;
        else
          samples[direct ? "direct_sample_and_order_gpu_ns" : stages[j]].push_back(ms * 1e6);
      }
      if (published >= t.produced_ns) {
        latency = published - t.produced_ns;
        over_period = period && latency > period;
        late += over_period;
      }
      slots.insert(scalar(ready, "slot"));
      slot_counts.insert(scalar(ready, "slot_count"));
    }
    // The preceding produced frame must already be usable at each subsequent source tick.
    // Include late completions when they actually became usable, even after multiple ticks.
    const auto& candidate = window.usable[i + 1];
    if (candidate) {
      const auto pts = scalar(candidate->at("delivered"), "producer_pts");
      if (pts > newest_pts) {
        newest_pts = pts;
        last_usable = candidate;
      }
    }
    const bool stale_input = last_usable && newest_pts < t.produced_ns;
    if (!last_usable)
      ++unavailable;
    else {
      stale += stale_input;
      add("latest_gpu_age_at_tick_ns", newest_pts, next.produced_ns);
    }
    const auto age =
        last_usable && newest_pts <= next.produced_ns ? next.produced_ns - newest_pts : 0;
    const bool peak_latency =
        sample.publication && (maximum_publication.is_null() || latency > max_latency);
    const bool peak_age = last_usable && (maximum_age_at_tick.is_null() || age > max_age);
    const bool violation =
        !sample.publication || over_period || stale_input || !last_usable || gaps;
    if (peak_latency || peak_age || violation) {
      Json row{{"producer_sequence", t.sequence},
               {"tick", t.tick},
               {"producer_pts", t.produced_ns},
               {"next_tick", next.tick},
               {"next_produced_ns", next.produced_ns},
               {"delivered", sample.delivery},
               {"submission", sample.submission},
               {"ready", sample.publication ? sample.publication->at("ready") : Json(nullptr)},
               {"production_to_publication_ns", sample.publication ? Json(latency) : Json(nullptr)},
               {"age_at_tick_ns", last_usable ? Json(age) : Json(nullptr)},
               {"usable_at_tick", last_usable ? *last_usable : Json(nullptr)},
               {"missing", !sample.publication},
               {"late", over_period},
               {"stale_at_tick", stale_input},
               {"no_usable_at_tick", !last_usable},
               {"missed_source_ticks", gaps}};
      if (peak_latency) {
        max_latency = latency;
        maximum_publication = row;
      }
      if (peak_age) {
        max_age = age;
        maximum_age_at_tick = row;
      }
      if (violation)
        violations.push_back(std::move(row));
    }
  }
  if (window.production.allocations_before != window.production.allocations_after)
    ++invalid;
  for (const auto& allocation : allocations_)
    if (scalar(allocation, "allocated_ns") >= ticks.front().produced_ns &&
        scalar(allocation, "started_ns") <= ticks.back().produced_ns)
      ++invalid;
  Json calls = Json::array();
  std::set<std::pair<std::uint64_t, std::uint64_t>> installations;
  std::uint64_t model_completed{}, model_cancelled{}, model_refused{}, model_failed{},
      model_unobserved{}, model_unpublished{};
  for (const auto& [call, measured] : window.model_outcomes) {
    const auto& outcome = measured.terminal;
    calls.push_back({{"session", call.session},
                     {"installation", call.installation},
                     {"generation", call.generation},
                     {"frame", call.frame},
                     {"started_ns", call.started_ns},
                     {"input", measured.input},
                     {"terminal", outcome}});
    generations.insert(call.generation);
    installations.emplace(call.session, call.installation);
    const bool matched = !measured.input.is_null();
    if (!matched)
      ++invalid;
    if (outcome.is_null()) {
      ++model_unobserved;
      continue;
    }
    const auto terminal = analysis_terminal(outcome).value();
    const bool ended_in_window = scalar(outcome, "ended_ns") < ticks.back().produced_ns;
    if (ended_in_window &&
        (terminal != AnalysisTerminal::Completed || outcome.at("published") != true))
      ++invalid;
    if (terminal == AnalysisTerminal::Completed) {
      ++model_completed;
      if (outcome.at("published") != true)
        ++model_unpublished;
      if (outcome.at("cold") == true || scalar(outcome, "physical_status") != 0)
        ++invalid;
      else if (matched)
        add("warmed_model_ns", call.started_ns, scalar(outcome, "ended_ns"));
    } else if (terminal == AnalysisTerminal::Cancelled)
      ++model_cancelled;
    else if (terminal == AnalysisTerminal::Refused)
      ++model_refused;
    else
      ++model_failed;
  }
  Json distributions;
  for (auto& [stage, values] : samples) {
    std::ranges::sort(values);
    auto& summary = distributions[stage];
    summary = {{"count", values.size()}, {"max", values.back()}};
    for (const auto& [p, value] : testsupport::sample_quantiles(values))
      summary["p" + std::to_string(p)] = value;
  }
  return {{"rate", {rate.numerator, rate.denominator}},
          {"nominal_period_ns", period ? Json(period) : Json(nullptr)},
          {"first_sequence", ticks.front().sequence},
          {"last_sequence", ticks.back().sequence},
          {"source_periods", ticks.size() - 1},
          {"allocations_before", window.production.allocations_before},
          {"allocations_after", window.production.allocations_after},
          {"source_extent", {format.width, format.height}},
          {"successful", success},
          {"late", late},
          {"dropped", dropped},
          {"superseded", superseded},
          {"missed_source_ticks", missed_ticks},
          {"stale_at_tick", stale},
          {"no_usable_at_tick", unavailable},
          {"invalid", invalid},
          {"admitted", admitted},
          {"slots", slots},
          {"slot_counts", slot_counts},
          {"model_generations", generations},
          {"model_installations", installations},
          {"model_started", window.model_outcomes.size()},
          {"model_completed", model_completed},
          {"model_cancelled", model_cancelled},
          {"model_refused", model_refused},
          {"model_failed", model_failed},
          {"model_unobserved", model_unobserved},
          {"model_unpublished", model_unpublished},
          {"durations_ns", distributions},
          {"endpoint", "live_slot_publication"},
          {"maximum_publication", maximum_publication},
          {"maximum_age_at_tick", maximum_age_at_tick},
          {"violations", violations},
          {"model_calls", calls}};
}

void ScreenAudit::native(const Json& record) {
  if (textual(record, "owner") != "live" || textual(record, "event") != "frame.completed")
    return;
  ++published_count_;
  const auto frame = PhysicalFrame{scalar(record, "detail"), scalar(record, "value")};
  REQUIRE(frame.first != 0U);
  REQUIRE(frame.second != 0U);
  if (!replay_)
    replay_ = std::make_unique<AuditReplay>();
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
  } else if (event == "iced.notice.added" && textual(record, "origin") == "LiveDesktop") {
    REQUIRE(desktop_warnings_.size() < kAcceptanceGenerationLimit);
    desktop_warnings_.emplace_back(textual(record, "message"));
  }
}

void ScreenAudit::consume(const Json& record) {
  const auto event = textual(record, "event");
  const auto session = scalar(record, "session");
  const PhysicalFrame physical{session, scalar(record, "frame")};
  const bool sampled = wanted_frames_.contains(physical);
  if (delivery_pass_) {
    if (!windows_.empty() && (event == "live.screen.gpu_ready" || event == "live.screen.accepted"))
      observe_latency(record);
    if (event == "live.screen.format") {
      const PhysicalFrame key{session, scalar(record, "format_epoch")};
      if (wanted_formats_.contains(key))
        REQUIRE(negotiated_.emplace(key, record).second);
    } else if (event == "live.screen.delivered") {
      const PhysicalFrame key{session, scalar(record, "sequence")};
      if (wanted_buffers_.contains(key))
        REQUIRE(delivered_.emplace(key, record).second);
    } else if (event == "live.screen.model_input" &&
               analysis_terminal(record) == AnalysisTerminal::Completed) {
      const Submission submission{physical, scalar(record, "generation")};
      if (wanted_models_.contains(submission))
        models_.try_emplace(submission, record);
    }
    return;
  }
  if (!windows_.empty())
    observe_latency(record);
  if (event == "live.screen.delivered") {
    const auto sequence = scalar(record, "sequence");
    if (!session || sequence <= last_delivery_[session]) {
      model_failure_ = "delivery sequence repeated or regressed";
      return;
    }
    last_delivery_[session] = sequence;
    ++delivered_count_;
    if (preparing_)
      ++preparing_deliveries_;
    const auto arrival = scalar(record, "ingress_ns");
    if (!first_arrival_)
      first_arrival_ = arrival;
    last_arrival_ = arrival;
  } else if (event == "live.screen.transfer" && record.at("stage") == "settle" &&
             record.at("code") == 0) {
    ++transfers_;
    if (!replay_)
      replay_ = std::make_unique<AuditReplay>();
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
    if (sampled)
      REQUIRE(transferred_.emplace(physical, record).second);
  } else if (sampled && event == "live.screen.gpu_ready") {
    auto& completed = transferred_.at(physical);
    completed["direct_pool"] = record.at("direct_pool");
    completed["host_upload"] = record.at("host_upload");
    completed["gpu_copy"] = scalar(record, "copied") != 0;
  } else if (event == "live.screen.input") {
    REQUIRE(session != 0U);
    REQUIRE(physical.second != 0U);
    ++input_attempts_;
    // A retried ingress identity belongs to its latest attempted buffer. The
    // provider can finish well after other inputs arrived, including undrawn ones.
    if (!replay_)
      replay_ = std::make_unique<AuditReplay>();
    Json attempt = {record.at("preview"), record.value("sampled", Json{}), record.at("sequence")};
    if (!windows_.empty()) {
      attempt.push_back(record.at("transport"));
      attempt.push_back(record.at("modifier"));
    }
    replay_->write({1, session, physical.second}, attempt);
    if (sampled)
      inputs_.insert_or_assign(physical, record);
  } else if (event == "live.screen.model_input") {
    ++model_calls_;
    const auto input = replay_ ? replay_->read({1, session, physical.second}) : std::nullopt;
    if (!input || input->at(0) != false)
      model_failure_ = "provider submission lacks a processing input";
    if (!monitor_ && record.contains("rgb"))
      model_failure_ = "host screen evidence contains private color samples";
    const auto terminal = analysis_terminal(record);
    if (!terminal)
      model_failure_ = "provider submission lacks its terminal outcome";
    else if (*terminal == AnalysisTerminal::Completed) {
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
      else if (!committed_
                    .emplace(PhysicalFrame{session, revision},
                             Publication{time, scalar(record, "generation")})
                    .second)
        model_failure_ = "sampled screen revision was committed twice";
    }
  } else if (event == "live.screen.portal_authorized") {
    if (!authorized_.is_null()) {
      const auto previous = portal_evidence(true);
      previous_portals_.push_back(
          {{"portal", previous.at("portal")}, {"closed", previous.at("closed")}});
      closed_ = nullptr;
    }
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
  if (!std::filesystem::is_regular_file(active, error))
    return;
  if (generations_ && std::filesystem::equivalent(active, file(generations_ - 1), error))
    return;
  if (directory_.empty()) {
    auto name = (active.parent_path() / ".screen-log-XXXXXX").string();
    if (!::mkdtemp(name.data()))
      throw std::runtime_error("cannot retain rotated screen evidence beside " + active.string());
    directory_ = name;
  }
  // The session archives previous runs before launch. Only the current file and
  // its numbered siblings belong to this run. Consume the oldest generation first.
  const auto prefix = active.stem().string() + ".";
  const auto suffix = active.extension().string();
  std::map<std::uint64_t, std::filesystem::path, std::greater<>> files{{0U, active}};
  for (const auto& entry : std::filesystem::directory_iterator(active.parent_path())) {
    const auto name = entry.path().filename().string();
    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) ||
        !name.ends_with(suffix) || !entry.is_regular_file())
      continue;
    const auto number =
        std::string_view{name}.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    std::uint64_t generation = 0;
    const auto [end, parsed] =
        std::from_chars(number.data(), number.data() + number.size(), generation);
    if (parsed == std::errc{} && end == number.data() + number.size() && generation > 0) {
      REQUIRE(files.emplace(generation, entry.path()).second);
    }
  }
  auto next = files.begin();
  if (generations_) {
    next = std::ranges::find_if(files, [&](const auto& entry) {
      return std::filesystem::equivalent(entry.second, file(generations_ - 1), error);
    });
    if (next == files.end())
      throw std::runtime_error("screen evidence rotated beyond the retained log history");
    ++next;
  }
  for (; next != files.end(); ++next) {
    std::filesystem::create_hard_link(next->second, file(generations_));
    ++generations_;
  }
}

void ScreenAudit::read_application(
    const ScreenApplicationLog& log,
    const backend::media::capture::test_support::MonitorPattern* monitor) {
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
    if (publication.generation)
      wanted_models_.emplace(publications_.at(key.second), publication.generation);
  }
  delivery_pass_ = true;
  if (!inputs_.empty() || !windows_.empty())
    scan();
  // Both passes are complete. Join by physical identity and clock even if the
  // provider read a crop from before this interval or finished after its last tick.
  const auto authorized_session = scalar(authorized_, "session");
  for (auto& window : windows_) {
    for (auto& [call, measured] : window.model_outcomes)
      measured.input =
          provider_input(call, authorized_session ? authorized_session : window.session);
  }
  for (auto& cold : cold_models_)
    cold["input"] = provider_input(ProviderCall(cold), authorized_session);
  monitor_ = nullptr;
  replay_.reset();
}

Json ScreenAudit::portal_evidence(bool consented) const {
  REQUIRE_FALSE(closed_.is_null());
  REQUIRE(closed_.at("connection_closed") == true);
  REQUIRE(authorized_.is_null() == !consented);
  if (consented)
    REQUIRE(authorized_.at("session_path") == closed_.at("session_path"));
  return {{"portal", authorized_}, {"closed", closed_}, {"previous", previous_portals_}};
}

auto ScreenAudit::join_failure(const SurfaceAudit& surfaces, bool analysis) const
    -> std::string_view {
  if (!model_failure_.empty())
    return model_failure_;
  if (!analysis && model_calls_)
    return "provider ran while screen analysis was disabled";
  using controller::PresentationSourceKind;
  for (const auto& draw : draws_) {
    const auto& graphics = draw.at("graphics");
    const auto stage = textual(draw, "stage");
    const auto kind = stage == "Upscale" ? PresentationSourceKind::Upscale
                      : stage == "RawAnnotation" || stage == "DerivedAnnotation"
                          ? PresentationSourceKind::Annotation
                          : PresentationSourceKind::Live;
    const auto product = scalar(draw, "product"), input = scalar(draw, "input");
    if (!product || scalar(graphics, "frame_revision") != product ||
        scalar(draw, "presentation") != scalar(graphics, "presentation_revision") ||
        scalar(graphics, "content_session") != presentation_source_session(kind) ||
        !surfaces.settled_image(graphics))
      return "screen sample lacks its submitted and settled product image";
    if (kind == PresentationSourceKind::Live && input != product)
      return "Live screen draw changed its input revision";
    const auto publication = publications_.find(input);
    if (publication == publications_.end() || !inputs_.contains(publication->second))
      return "Live input publication lacks its media frame";
    if (publication->second.first != scalar(draw, "session"))
      return "Live input publication changed capture session";
    const auto physical = publication->second;
    if (!committed_.contains({physical.first, input}))
      return "sampled screen revision lacks its committed physical input";
    const auto& attempt = inputs_.at(physical);
    if (!transferred_.contains(physical))
      return "Live input publication lacks its completed GPU transfer";
    const auto buffer = delivered_.find({physical.first, scalar(attempt, "sequence")});
    if (buffer == delivered_.end() ||
        (attempt.at("physical_generation") != buffer->second.at("physical_generation") ||
         attempt.at("format_epoch") != buffer->second.at("format_epoch")))
      return "Live input lacks its delivered PipeWire buffer";
    const auto format = negotiated_.find({physical.first, scalar(buffer->second, "format_epoch")});
    if (format == negotiated_.end() || format->second.at("fourcc") != attempt.at("fourcc") ||
        attempt.at("transport") != (format->second.at("dma").get<bool>() ? "dma-buf" : "shm") ||
        (format->second.at("dma") == true &&
         format->second.at("modifier") != attempt.at("modifier")))
      return "Live buffer lacks its negotiated format";
  }
  return {};
}

void ScreenAudit::check(
    controller::contracts::IntegrationScreenScenario scenario, std::string_view profile,
    const std::filesystem::path& acceptance_log, const SurfaceAudit& surfaces,
    const backend::media::capture::test_support::MonitorPattern& monitor,
    const backend::media::capture::test_support::ScreenFixtureObservations& fixture) const {
  using Screen = controller::contracts::IntegrationScreenScenario;
  const bool host = scenario == Screen::Host, permission = scenario == Screen::Permission,
             full = scenario == Screen::Full, masks = scenario == Screen::Masks,
             dma = scenario == Screen::Dma, refused = scenario == Screen::Refused,
             analysis =
                 host || controller::contracts::integration_screen_uses_fixture_weights(scenario);
  constexpr std::array latency_stages{"Initial", "Center", "Native", "Onnx", "TensorRt"};
  std::vector<Json> latency;
  const auto& last_mode = fixture.negotiation.last_granted;
  if (!fixture.producer_error.empty())
    FAIL(fixture.producer_error);
  if (!host && !permission) {
    REQUIRE(last_mode);
    REQUIRE(last_mode->format.spa_format == monitor.layout().spa_format);
    REQUIRE(last_mode->planes > 0);
  }
  if (dma) {
    for (std::size_t i = 0; i < windows_.size(); ++i) {
      auto& evidence = latency.emplace_back(latency_evidence(i));
      evidence["selected_rate"] = {monitor.rate.numerator, monitor.rate.denominator};
      const auto& mode = windows_[i].production.mode;
      REQUIRE(mode.format.modifier);
      evidence.update({{"event", "acceptance.screen.latency"},
                       {"stage", latency_stages.at(i)},
                       {"transport", "dma-buf"},
                       {"modifier", *mode.format.modifier},
                       {"planes", mode.planes},
                       {"producer_allocations", fixture.allocations}});
      append_acceptance_record(acceptance_log, evidence);
    }
  }
  const auto portal = portal_evidence(!permission);
  REQUIRE(previous_portals_.size() == (full || refused ? 1U : 0U));
  if (full || refused)
    REQUIRE(scalar(previous_portals_.front().at("portal"), "session") !=
            scalar(authorized_, "session"));
  const auto failure = join_failure(surfaces, analysis);
  INFO(failure);
  REQUIRE(failure.empty());
  if (permission) {
    REQUIRE(draws_.empty());
    REQUIRE(publications_.empty());
    REQUIRE(input_attempts_ == 0);
    REQUIRE(published_count_ == 0);
    append_acceptance_record(acceptance_log, {{"event", "acceptance.screen.permission_cancelled"},
                                              {"closed", portal.at("closed")}});
    return;
  }
  REQUIRE_FALSE(formats_.is_null());
  std::set<std::string> stages, transports;
  std::set<std::uint64_t> fallback_sessions;
  for (const auto& draw : draws_) {
    const auto stage = draw.at("stage").get<std::string>();
    INFO(stage);
    stages.insert(stage);
    const auto input = scalar(draw, "input");
    const auto physical = publications_.at(input);
    const auto& source = inputs_.at(physical);
    const bool restarted = stage == "Restarted" || stage == "RestartedRefreshed" ||
                           stage == "RestartedApplied" || stage == "Retained" ||
                           stage == "RawAnnotation" || stage == "Upscale" ||
                           stage == "DerivedAnnotation";
    const auto& authorization = (full || refused) && !restarted
                                    ? previous_portals_.front().at("portal")
                                    : portal.at("portal");
    REQUIRE(authorization.at("session") == physical.first);
    const auto& delivered = delivered_.at({physical.first, scalar(source, "sequence")});
    const auto& negotiated = negotiated_.at({physical.first, scalar(delivered, "format_epoch")});
    const auto transport = source.at("transport").get<std::string>();
    const auto& transfer_facts = transferred_.at(physical);
    const auto direct = transfer_facts.at("direct_pool").get<bool>();
    REQUIRE(transfer_facts.at("host_upload") == (transport == "shm"));
    REQUIRE(transfer_facts.at("gpu_copy") == (!direct && transport == "dma-buf"));
    if (!direct)
      fallback_sessions.insert(physical.first);
    transports.insert(transport);
    REQUIRE(source.at("session") == scalar(draw, "session"));
    for (const char* field : {"coordinates", "extent", "sampled", "preview"})
      REQUIRE(source.at(field) == draw.at(field));
    REQUIRE(draw.at("host") == host);
    REQUIRE_FALSE(source.at("neutral").get<bool>());
    const bool preview = draw.at("preview").get<bool>();
    const bool analyzed = analysis && !preview &&
                          (!dma || stage == "Native" || stage == "Onnx" || stage == "TensorRt");
    REQUIRE(draw.at("analyzed") == analyzed);
    if (full) {
      REQUIRE(draw.at("dpr").get<double>() > 1.0);
      if (stage == "Initial" || stage == "Resized" || stage == "Restarted") {
        // The viewer fits its child before painting. The image can fill both
        // dimensions when the preview already has the monitor aspect ratio.
        const auto image = draw.at("image").get<std::array<double, 4>>();
        const auto bounds = draw.at("bounds").get<std::array<double, 2>>();
        // Use this publication's source. The fixture resizes before the audit.
        const auto [width, height] = source.at("extent").get<std::array<unsigned, 2>>();
        REQUIRE(preview);
        REQUIRE(width > 0);
        REQUIRE(height > 0);
        REQUIRE(image[2] > 0.0);
        REQUIRE(image[3] > 0.0);
        const auto fit = std::min(bounds[0] / width, bounds[1] / height);
        REQUIRE(std::abs(image[2] - width * fit) < 1.0);
        REQUIRE(std::abs(image[3] - height * fit) < 1.0);
      }
    }
    if (stage == "Upscale" || stage == "RawAnnotation" || stage == "DerivedAnnotation")
      REQUIRE_FALSE(preview);
    const auto sampled = source.at("sampled").get<std::array<unsigned, 4>>();
    if (!host) {
      REQUIRE(negotiated.at("fourcc") == monitor.layout().fourcc);
      REQUIRE(transport == (last_mode->format.modifier ? "dma-buf" : "shm"));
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
        const auto marker_x = draw.at("extent")[0].get<unsigned>() / 2 + 2;
        const auto marker_y = draw.at("extent")[1].get<unsigned>() / 2 + 2;
        const bool marker = monitor.sequence_marker && x >= marker_x &&
                            x < marker_x + monitor.marker_size && y >= marker_y &&
                            y < marker_y + monitor.marker_size;
        if (marker && kind != "marker")
          ++counts["marker"];
        const auto bgr = marker
                             ? backend::media::capture::test_support::MonitorPattern::marker_color(
                                   scalar(delivered, "producer_sequence"))
                             : monitor.pixel(x, y);
        REQUIRE(sample[6] == 255);
        for (unsigned channel = 0; channel < 3; ++channel) {
          const auto actual = sample[3 + channel].get<int>();
          const int expected = bgr[2 - channel];
          CAPTURE(x, y, kind, channel, expected, actual);
          if (kind == "gap" || kind == "gap-edge") {
            REQUIRE_FALSE(preview);
            REQUIRE(actual <= 1);
          } else if (kind == "marker") {
            REQUIRE(marker);
            REQUIRE(std::abs(actual - expected) <= 1);
          } else if (kind == "handle")
            REQUIRE(actual >= 245);
          else if (kind == "shaded") {
            const double srgb = expected / 255.;
            const double linear =
                srgb <= .04045 ? srgb / 12.92 : std::pow((srgb + .055) / 1.055, 2.4);
            const double shaded = linear * .44;
            const auto encoded =
                255 *
                (shaded <= .0031308 ? 12.92 * shaded : 1.055 * std::pow(shaded, 1 / 2.4) - .055);
            REQUIRE(std::min(std::abs(actual - expected * .44), std::abs(actual - encoded)) <= 4);
          } else if (kind.starts_with("crop-tint-")) {
            REQUIRE(preview);
            REQUIRE((full || refused));
            const auto layers = std::stoul(kind.substr(10));
            REQUIRE(layers > 0);
            REQUIRE(layers <= 2);
            const double tint = std::array{.3, .75, 1.0}[channel];
            const auto linear = [](double c) {
              return c <= .04045 ? c / 12.92 : std::pow((c + .055) / 1.055, 2.4);
            };
            const auto retained = std::pow(.92, static_cast<double>(layers));
            const auto blended = linear(expected / 255.) * retained + linear(tint) * (1 - retained);
            const auto encoded =
                255 *
                (blended <= .0031308 ? 12.92 * blended : 1.055 * std::pow(blended, 1 / 2.4) - .055);
            const auto unencoded = expected * retained + 255 * tint * (1 - retained);
            REQUIRE(std::min(std::abs(actual - encoded), std::abs(actual - unencoded)) <= 4);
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
      if (full && (stage == "Initial" || stage == "Refreshed" || stage == "Restarted" ||
                   stage == "RestartedRefreshed"))
        REQUIRE(counts["marker"] == 1);
      if (preview) {
        REQUIRE(counts["handle"] == 2);
        if (full || refused)
          REQUIRE(counts["crop-tint-1"] > 0);
        else
          REQUIRE(counts["shaded"] > 0);
      } else {
        REQUIRE(counts["edge"] + counts["gap-edge"] == 2);
        if (full && (stage == "Native" || stage == "Onnx" || stage == "TensorRt"))
          REQUIRE(counts["gap"] > 0);
      }
    } else
      REQUIRE(draw.at("samples").empty());
    const auto commit = committed_.find({physical.first, input});
    REQUIRE(commit != committed_.end());
    const auto completed = models_.find({physical, commit->second.generation});
    REQUIRE((completed != models_.end()) == analyzed);
    if (stage == "Native" || stage == "Onnx" || stage == "TensorRt")
      REQUIRE(scalar(draw, "model_generation") == commit->second.generation);
    const auto arrival = scalar(delivered, "ingress_ns");
    REQUIRE(arrival > 0U);
    REQUIRE(commit->second.time_ns >= arrival);
    if (host && completed != models_.end())
      REQUIRE_FALSE(completed->second.contains("rgb"));
    append_acceptance_record(
        acceptance_log, {{"event", "acceptance.screen.frame"},
                         {"ingress_to_receiver_ns", commit->second.time_ns - arrival},
                         {"profile", profile},
                         {"stage", stage},
                         {"input", input},
                         {"product", draw.at("product")},
                         {"presentation", draw.at("presentation")},
                         {"graphics", draw.at("graphics")},
                         {"source", source},
                         {"negotiated", negotiated},
                         {"delivered", delivered},
                         {"transfer", transfer_facts},
                         {"model", completed != models_.end() ? completed->second : Json(nullptr)},
                         {"analyzed", draw.at("analyzed")},
                         {"canvas_samples", draw.at("samples").size()}});
  }
  std::set<std::string> expected{"Initial", "Center", "Reopened", "Applied"};
  if (refused)
    expected = {"Center",    "Reopened",  "Applied",         "Undone",
                "Cancelled", "Restarted", "RestartedApplied"};
  if (full || host || dma)
    expected.insert({"Native", "Onnx", "TensorRt"});
  if (masks) {
    expected.insert("MaskOff");
    const auto drawn = [&](std::string_view stage) {
      return std::ranges::find_if(
          draws_, [&](const Json& draw) { return textual(draw, "stage") == stage; });
    };
    const auto applied = drawn("Applied"), off = drawn("MaskOff");
    REQUIRE(applied != draws_.end());
    REQUIRE(off != draws_.end());
    const auto enabled_revision = scalar(*applied, "input"),
               disabled_revision = scalar(*off, "input");
    REQUIRE(disabled_revision > enabled_revision);
    REQUIRE(publications_.at(disabled_revision) == publications_.at(enabled_revision));
    const auto session = scalar(*applied, "session");
    REQUIRE(committed_.at({session, disabled_revision}).generation ==
            committed_.at({session, enabled_revision}).generation);
  }
  if (full)
    expected.insert({"Refreshed",
                     "Moved",
                     "Edge",
                     "Corner",
                     "Centered",
                     "Width",
                     "Typed",
                     "Reset",
                     "Undone",
                     "EditingApplied",
                     "Resized",
                     "ChangedDraft",
                     "Cancelled",
                     "Leaving",
                     "Navigated",
                     "Restarted",
                     "RestartedRefreshed",
                     "RestartedApplied",
                     "Retained",
                     "RawAnnotation",
                     "Upscale",
                     "DerivedAnnotation"});
  REQUIRE(stages == expected);
  if (full) {
    REQUIRE(annotation_opens_.size() == 2);
    const auto retained = std::ranges::find_if(
        draws_, [](const auto& draw) { return draw.at("stage") == "Retained"; });
    REQUIRE(retained != draws_.end());
    for (const auto& draw : draws_) {
      const auto stage = textual(draw, "stage");
      if (stage == "Upscale" || stage == "RawAnnotation" || stage == "DerivedAnnotation")
        REQUIRE(draw.at("input") == retained->at("product"));
    }
    std::set<std::string> opened;
    for (const auto& open : annotation_opens_) {
      REQUIRE(opened.insert(open.at("control").get<std::string>()).second);
      const bool raw = open.at("control") == "Live";
      REQUIRE((raw || open.at("control") == "Upscale"));
      const auto owner = std::ranges::find_if(draws_, [&](const auto& draw) {
        return draw.at("stage") == (raw ? "Retained" : "Upscale");
      });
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
      acceptance_log,
      {{"event", "acceptance.screen.session"},
       {"profile", profile},
       {"wayland_display", desktop ? desktop : ""},
       {"portal", portal.at("portal")},
       {"closed", portal.at("closed")},
       {"transports", transports},
       {"render_node", monitor.render_node},
       {"formats", formats_},
       {"rejected", rejected_},
       {"delivered", delivered_count_},
       {"arrival_interval_ns", elapsed_ns},
       {"delivered_fps", seconds > 0 && delivered_count_
                             ? static_cast<double>(delivered_count_ - 1) / seconds
                             : 0.0},
       {"completed_submissions_per_second",
        seconds > 0 ? static_cast<double>(model_completions_) / seconds : 0.0},
       {"deliveries_during_preparation", preparing_deliveries_},
       {"unique_source_buffers_transferred", consumed_buffers_},
       {"deliveries_without_transfer", delivered_count_ - consumed_buffers_},
       {"provider_calls", model_calls_},
       {"completed_submissions", model_completions_},
       {"pending_inputs_replaced", replacements_},
       {"input_attempts", input_attempts_},
       {"completed_transfers", transfers_},
       {"unique_transferred_inputs", unique_transferred_},
       {"receiver_publications", published_count_},
       {"maximum_analysis_slots", maximum_pool_},
       {"maximum_slot_bytes", maximum_storage_},
       {"maximum_receiver_slots", maximum_receiver_},
       {"producer_frames", fixture.published},
       {"private_monitor_selections", host ? Json(nullptr) : Json(fixture.monitor_selections)}});
  if (dma) {
    REQUIRE(transports == std::set<std::string>{"dma-buf"});
    REQUIRE(last_mode->format.modifier);
    REQUIRE(windows_.size() == latency_stages.size());
    Json providers = Json::array();
    std::set<PhysicalFrame> verified_providers;
    REQUIRE(!allocations_.empty());
    REQUIRE(!first_ready_.is_null());
    REQUIRE(cold_models_.size() == 3);
    for (std::size_t i = 0; i < latency.size(); ++i) {
      const auto& evidence = latency[i];
      const auto draw = std::ranges::find_if(
          draws_, [&](const auto& d) { return d.at("stage") == latency_stages[i]; });
      REQUIRE(draw != draws_.end());
      INFO(evidence.dump());
      CHECK(windows_[i].production.mode.format.rate == monitor.rate);
      CHECK(windows_[i].production.mode_changes_before ==
            windows_[i].production.mode_changes_after);
      CHECK(evidence.at("invalid") == 0);
      CHECK(evidence.at("missed_source_ticks") == 0);
      CHECK(evidence.at("late") == 0);
      CHECK(evidence.at("stale_at_tick") == 0);
      CHECK(evidence.at("no_usable_at_tick") == 0);
      CHECK(evidence.at("successful") == evidence.at("admitted"));
      CHECK(evidence.at("slot_counts").size() == 1);
      CHECK(evidence.at("model_unobserved") == 0);
      CHECK(evidence.at("model_failed") == 0);
      if (i >= 2) {
        CHECK(evidence.at("model_completed").get<std::uint64_t>() > 0);
        CHECK(evidence.at("model_generations") == Json::array({draw->at("model_generation")}));
        REQUIRE(evidence.at("model_installations").size() == 1);
        const auto provider = evidence.at("model_installations").front().get<PhysicalFrame>();
        REQUIRE(provider.first == scalar(*draw, "session"));
        REQUIRE(verified_providers.insert(provider).second);
        const auto cold = std::ranges::find_if(cold_models_, [&](const Json& entry) {
          return provider == PhysicalFrame{scalar(entry, "session"), scalar(entry, "installation")};
        });
        REQUIRE(cold != cold_models_.end());
        auto startup = *cold;
        startup["stage"] = latency_stages[i];
        providers.push_back(std::move(startup));
      } else
        CHECK(evidence.at("model_started") == 0);
    }
    append_acceptance_record(acceptance_log,
                             {{"event", "acceptance.screen.cold"},
                              {"rate", {monitor.rate.numerator, monitor.rate.denominator}},
                              {"allocations", allocations_},
                              {"first_gpu", first_ready_},
                              {"providers", providers}});
  }
  if (full)
    REQUIRE(transports == std::set<std::string>{last_mode->format.modifier ? "dma-buf" : "shm"});
  if (!host) {
    using backend::media::capture::DesktopTransport;
    const bool automatic = backend::media::capture::selected_transport(
                               DesktopTransport::Auto, std::getenv("MMLTK_DESKTOP_TRANSPORT")) ==
                           DesktopTransport::Auto;
    REQUIRE(desktop_warnings_.size() == (automatic ? fallback_sessions.size() : 0U));
    for (const auto& message : desktop_warnings_) {
      CHECK(message.contains("Desktop DMA fallback"));
      CHECK(message.contains(last_mode->format.modifier ? "GPU copy" : "CPU upload"));
    }
  }
}
}  // namespace mmltk::acceptance::wayland
