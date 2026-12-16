#include "live_sample_collector.h"
#include "live_analysis_measurement.h"
#include "src/common/system/time_utils.h"
#include "live_sample_policy_json.h"
#include "live_detection_completion.h"
#include "live_training_sample.h"
#include "src/backend/data/sample_geometry.h"
#include "src/backend/data/directory_writer.h"
#include "src/common/io/checked_png.h"
#include "src/backend/imaging/raster/training_sample_image.h"
#include "src/common/concurrency/worker_pool.h"
#include "src/common/system/cpu_affinity.h"
#include "src/common/system/execution_policy.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/serialization/reflected_json.h"
#include <algorithm>
#include <chrono>
#include <array>
#include <cstring>
#include <exception>
#include <span>
#include <utility>
#include <vector>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
namespace mmltk::backend::media::live {
namespace {
namespace raster = imaging::raster;
namespace gpu = frameworks::gpu;
using nlohmann::json;
using Completion = std::shared_ptr<const LiveDetectionCompletion>;
using Decisions = std::shared_ptr<const LiveFrameDecisions>;
// Each independent lane can retain one CUDA/pinned workspace while the next
// frame is being inspected. Separate ceilings bound even disjoint high-water
// shapes. At most min(allowed CPUs - 2, 7) lanes hold either allocation class.
constexpr std::size_t preparation_bytes = 320U << 20;
constexpr std::size_t encoding_bytes = 384U << 20;
thread_local std::vector<std::byte> persistence_scratch(512U << 10);
template <class T>
json record(const T& value) {
 return frameworks::serialization::reflected_json(value, persistence_scratch, {persistence_scratch.size(), 65536});
}
json artifact(const ml::runtime::AnalysisCatalog& c) {
 if (!c.artifact) return nullptr;
 const auto& a = *c.artifact;
 json result{{"path", a.path.string()}};
 if (a.file) result["sha256"] = common::io::sha256_hex(a.file->sha256);
 if (a.descriptor) result["descriptor_sha256"] = common::io::sha256_hex(*a.descriptor);
 if (a.companion) result["companion_sha256"] = common::io::sha256_hex(*a.companion);
 return result;
}
struct Segment final {
 std::uint64_t id, model;
 LiveSampleDestination destination;
 LiveFrameGeometry capture;
 ml::runtime::AnalysisCatalog catalog;
 imaging::VisualRegion region;
 std::optional<std::uint16_t> crop;
 data::SampleGeometry geometry;
 std::size_t fixed_encoding_bytes{};
 std::uint32_t assigned{}, confirmed{};
 bool gap{};
 std::optional<std::pair<std::uint32_t, std::uint32_t>> uncertain;
 std::function<void()> revalidate;
 std::once_flag opened;
 std::unique_ptr<data::directory::DirectoryWriter> writer;
 std::shared_ptr<const std::string> path;
 Segment(std::uint64_t identity, const LiveSampleDestination& target, const LiveDetectionCompletion& source, std::function<void()> verify, std::optional<std::uint16_t> selected)
     : id(identity),
       model(source.generation()),
       destination(target),
       capture(source.capture()),
       catalog(source.catalog()),
       region([&] {
        if (!selected) return imaging::VisualRegion{0, 0, capture.sampled.width, capture.sampled.height};
        const auto& r = source.candidates()->regions()[*selected].source_region;
        return imaging::VisualRegion{r.x, r.y, r.width, r.height};
       }()),
       crop(selected),
       geometry({region.width, region.height}, target.size == LiveSaveSize::Capture ? VisualExtent{region.width, region.height} : target.extent, target.resize),
       revalidate(std::move(verify)) {
  LiveSampleCollector::RequireCatalog(catalog);
  if (raster::TrainingSampleImage::WorkspaceBytes(geometry) > preparation_bytes) throw std::length_error("Training sample exceeds the CUDA and pinned preparation budget");
  const auto to = geometry.target;
  fixed_encoding_bytes = common::io::png_encode_workspace_bytes(to.width, to.height, 3) + (16U << 20);
  // Include both retained and serialized catalog records and policy/CBOR scratch.
  for (std::size_t i = 0; i < catalog.catalog->size(); ++i) {
   const auto& schema = catalog.catalog->keypoints(i);
   fixed_encoding_bytes += 4096 + schema.names.size() * 1024 + schema.skeleton.size() * 512;
  }
  if (fixed_encoding_bytes > encoding_bytes) throw std::length_error("Training image or catalog exceeds the encoding budget");
 }
 void Open() {
  std::call_once(opened, [&] {
   if (revalidate) revalidate();
   const auto& g = geometry.content;
   const json meaning{
    {"segment", id}, {"model_generation", model}, {"capture", record(capture)}, {"save_size_mode", record(destination.size)}, {"save_size", record(geometry.target)}, {"resize", record(geometry.mode)},
    {"content_xywh", {g.offset_x, g.offset_y, g.resized_width, g.resized_height}}, {"bin", destination.bin}, {"artifact", artifact(catalog)}, {"class_domain", record(catalog.domain)},
    {"output_slots", catalog.output_slots}, {"crop", record(crop)}, {"sample_region", record(region)}
   };
   auto opened_writer = std::make_unique<data::directory::DirectoryWriter>(destination.directory, *catalog.catalog, meaning);
   path = std::make_shared<const std::string>(opened_writer->root().string());
   writer = std::move(opened_writer);
  });
 }
};
// Allocate the shared terminal fact before assigning an ordinal. Path storage is
// acquired before the writer installs any assets and materialized only by readers.
struct Outcome final {
 LiveSampleIdentity identity;
 std::shared_ptr<const std::string> path;
 LiveSampleIdentity Read() const {
  auto result = identity;
  if (path) result.path = *path;
  return result;
 }
};
struct Job final {
 std::shared_ptr<Outcome> outcome;
 std::shared_ptr<Segment> segment;
 LiveTrainingSample sample;
};
struct Lane {
 std::optional<gpu::DeviceExecution> execution;
 std::unique_ptr<common::system::PreparedExecutionPolicy> placement;
 std::unique_ptr<raster::TrainingSampleImage> image;
};
void write_sample(Job& job, Lane& lane, std::size_t worker, const common::system::ExecutionPlacement& pool_placement) {
 const auto& execution = job.sample.source()->execution();
 if (!lane.execution || *lane.execution != execution) {
  Lane replacement;
  replacement.execution = execution;
  if (execution.placement != pool_placement)
   replacement.placement =
    std::make_unique<common::system::PreparedExecutionPolicy>(common::system::ExecutionPolicyRequest{execution.placement.cpus, "live-sample", worker, execution.placement.numa_node, -10, true});
  lane = std::move(replacement);
 }
 std::optional<common::system::ScopedExecutionPolicy> placement;
 if (lane.placement) placement.emplace(*lane.placement);
 const auto& segment = *job.segment;
 std::vector<json> labels;
 std::span<const std::uint8_t> rgb;
 json provenance;
 const auto revision = job.sample.selection().policy->revision;
 const auto policy_read = job.sample.selection().request;
 {
  // Leave only pinned RGB, serialized records and the policy receipt for I/O.
  auto sample = std::move(job.sample);
  const auto count = sample.selection().candidates.size();
  std::size_t budget = encoding_bytes - segment.fixed_encoding_bytes;
  const auto charge = [&](std::size_t bytes) {
   if (bytes > budget) throw std::length_error("Training candidate annotations exceed the encoding budget");
   budget -= bytes;
  };
  // Includes retained JSON nodes/keys, row vectors, candidate and mask descriptors.
  if (count > budget / 16384) throw std::length_error("Training candidate metadata exceeds slot capacity");
  charge(count * 16384);
  const auto& geometry = segment.geometry;
  const auto canvas = std::size_t(geometry.target.width) * geometry.target.height;
  std::size_t maximum_runs{};
  std::vector<raster::AssistInstance> masks;
  std::vector<LiveTrainingSample::Candidate> positives;
  auto candidates = json::array();
  sample.VisitCandidates([&](LiveTrainingSample::Candidate candidate) {
   if (segment.crop && candidate.decision.region != *segment.crop) return;
   (void)candidate.RequireLabel();
   candidates.push_back(record(candidate.facts()));
   if (segment.crop || !candidate.needs_projection()) return;
   charge(candidate.joint_slots() * 192);
   if (candidate.Instance().mask) maximum_runs = std::min(raster::TrainingSampleImage::maximum_mask_runs, maximum_runs + std::min<std::size_t>(UINT16_MAX, (canvas + 1) / 2));
   positives.push_back(candidate);
   masks.push_back(candidate.Instance());
  });
  std::vector<const LiveAuthoredMask*> authored;
  if (!segment.crop)
   for (const auto& object : sample.selection().authored) {
    if (!object.mask.mask || !object.mask.bounds.valid()) continue;
    charge(16384);
    maximum_runs = std::min(raster::TrainingSampleImage::maximum_mask_runs, maximum_runs + std::min<std::size_t>(UINT16_MAX, (canvas + 1) / 2));
    authored.push_back(&object);
    masks.push_back(object.Instance());
   }
  // Packed pairs and the growing decimal "start:length" strings coexist per run.
  charge(maximum_runs * 96);
  auto source = sample.source()->image();
  if (segment.crop) {
   source.crop.x += segment.region.x;
   source.crop.y += segment.region.y;
   source.crop.width = segment.region.width;
   source.crop.height = segment.region.height;
  }
  if (!lane.image)
   lane.image = std::make_unique<raster::TrainingSampleImage>(gpu::DeviceContext(source.device, gpu::cuda_image_copy_backend(), gpu::DeviceContextMode::PrimaryInterop, -1, execution), worker);
  const auto pixels = lane.image->Prepare(std::move(source), geometry, masks, sample.custody());
  rgb = pixels.rgb;
  auto origins = json::array();
  for (std::size_t p = 0; p < positives.size(); ++p) {
   const auto& candidate = positives[p];
   const std::optional<std::span<const data::RLEPair>> runs = pixels.masks[p];
   const auto object = candidate.Project(geometry, runs);
   if (!object) continue;
   const auto& shape = object->shape;
   data::directory::Instance instance{.name = segment.catalog.catalog->names()[candidate.decision.class_reference], .box = shape.box, .area = shape.area, .mask = runs};
   if (!shape.joints.empty()) instance.joints = shape.joints;
   labels.push_back(data::directory::object(instance));
   auto origin = record(object->origin.index);
   origin["line"] = labels.size();
   origins.push_back(std::move(origin));
  }
  for (std::size_t p = 0; p < authored.size(); ++p) {
   const auto& object = *authored[p];
   const auto runs = pixels.masks[positives.size() + p];
   const auto shape = LiveTrainingSample::ProjectAuthored(object, geometry, runs);
   if (!shape) continue;
   labels.push_back(data::directory::object({.name = segment.catalog.catalog->names()[object.class_reference], .box = shape->box, .area = shape->area, .mask = std::span<const data::RLEPair>{*runs}}));
   origins.push_back({{"line", labels.size()}, {"authored_layer", object.layer.value}});
  }
  const auto& id = job.outcome->identity;
  provenance = {
   {"session", id.frame.session}, {"frame", id.frame.sequence}, {"origin", record(id.origin)}, {"ordinal", id.ordinal}, {"model_generation", id.model}, {"policy_revision", revision},
   {"settings_version", policy_read->settings_version}, {"edit_revision", policy_read->edit_revision}, {"candidates", std::move(candidates)}, {"objects", std::move(origins)},
   {"assist_failure", sample.selection().assist_failure}, {"crop", record(segment.crop)}, {"sample_region", record(segment.region)}
  };
 }
 const auto policy = [&] { return live_sample_policy_json(revision, policy_read->inherited_confidence, record(policy_read->policy)); };
 job.segment->Open();
 segment.writer->Write(job.outcome->identity.ordinal, segment.geometry.target.width, segment.geometry.target.height, rgb, labels, provenance, revision, policy);
}
}  // namespace
class LiveSampleCollector::Impl final {
public:
 explicit Impl(Changed sink)
     : changed(std::move(sink)),
       capacity(static_cast<std::size_t>(common::system::clamp_worker_count_to_cpus(kLiveSampleSlots - 1, common::system::allowed_cpu_set().size(), 2))),
       notify([this](std::stop_token stop) { Notify(stop); }) {}
 struct Receipt {
  std::weak_ptr<const LiveDetectionCompletion> source;
  std::shared_ptr<Outcome> outcome;
 };
 struct Pending {
  std::shared_ptr<Segment> segment;
  std::shared_ptr<Outcome> outcome;
  bool finished{};
 };
 mutable std::mutex mutex;
 std::condition_variable_any credits, updates;
 Changed changed;
 LiveCollectionState state;
 bool active{}, closed{}, dirty{}, resolving{}, starting{}, stopping{};
 ml::runtime::AnalysisCatalog verified;
 std::uint64_t serial{}, observation{}, published_segment{};
 std::optional<LiveSampleDestination> config;
 std::function<void()> revalidate;
 std::shared_ptr<Segment> current;
 std::array<std::shared_ptr<Segment>, ml::runtime::kMaximumAnalysisRegions> crop_segments;
 std::vector<std::shared_ptr<Segment>> retired;
 std::vector<Receipt> receipts;
 std::vector<Pending> pending;
 std::array<std::shared_ptr<Outcome>, kLiveSampleOutstanding> failures{};
 std::size_t failure_count{};
 std::shared_ptr<Outcome> last, refusal = std::make_shared<Outcome>();
 std::shared_ptr<const std::string> published_path;
 std::array<char, 513> detail{};
 common::system::ExecutionPlacement pool_placement;
 const std::size_t capacity;
 std::size_t reserved{};
 std::vector<std::shared_ptr<Job>> waiting;
 std::vector<Lane> lanes;
 std::unique_ptr<common::concurrency::WorkerPool> workers;
 std::jthread notify;
 void ReturnCredit() noexcept {
  --reserved;
  credits.notify_all();
 }
 void Retire() {
  for (auto& segment : crop_segments)
   if (segment) retired.push_back(std::move(segment));
  if (current) {
   retired.push_back(std::move(current));
   Change();
  }
 }
 void Change() noexcept {
  state.revision = ++observation;
  dirty = true;
  updates.notify_one();
  credits.notify_all();
 }
 LiveCollectionState Snapshot() const {
  auto result = state;
  result.pending = static_cast<std::uint32_t>(pending.size());
  if (last) result.last = last->Read();
  if (published_path) result.segment_path = *published_path;
  result.detail = detail.data();
  result.outstanding.reserve(failure_count + pending.size());
  for (std::size_t i = 0; i < failure_count; ++i) result.outstanding.push_back(failures[i]->Read());
  for (const auto& job : pending) result.outstanding.push_back(job.outcome->Read());
  return result;
 }
 void Notify(std::stop_token stop) {
  std::unique_lock lock(mutex);
  auto next = std::chrono::steady_clock::now();
  bool retrying = false;
  while (updates.wait(lock, stop, [&] { return dirty || !waiting.empty(); }) && !stop.stop_requested()) {
   if (!waiting.empty()) {
    // The first Keep may come from the application worker. Start the workers here
    // without holding admission, capture, or settings locks.
    const auto first = waiting.front()->sample.source();
    lock.unlock();
    std::unique_ptr<common::concurrency::WorkerPool> opened;
    std::exception_ptr failure;
    try {
     lanes.resize(capacity);
     pool_placement = first->execution().placement;
     opened = std::make_unique<common::concurrency::WorkerPool>(capacity, pool_placement.cpus, "live-sample", kLiveSampleOutstanding, &pool_placement);
    } catch (...) { failure = std::current_exception(); }
    lock.lock();
    workers = std::move(opened);
    auto jobs = std::move(waiting);
    for (const auto& job : jobs) {
     try {
      if (failure) std::rethrow_exception(failure);
      Submit(job);
     } catch (const std::exception& error) { Finish(job, 0, {}, error.what()); } catch (...) {
      Finish(job, 0, {}, "Could not start Live storage workers");
     }
    }
   }
   if (updates.wait_until(lock, stop, next, [&] { return !waiting.empty(); })) continue;
   if (stop.stop_requested()) return;
   const auto revision = state.revision;
   std::optional<LiveCollectionState> update;
   if (changed) {
    try {
     update = Snapshot();
    } catch (const std::bad_alloc&) { /* Retry materialization from the bounded facts. */
    }
   }
   auto previous = std::move(retired);
   lock.unlock();
   previous.clear();
   bool delivered = !changed;
   if (update) {
    try {
     changed(std::move(*update));
     delivered = true;
    } catch (const std::exception& error) {
     if (!retrying) std::fprintf(stderr, "Live collection update delivery failed: %s\n", error.what());
    } catch (...) {
     if (!retrying) std::fputs("Live collection update delivery failed\n", stderr);
    }
   }
   lock.lock();
   retrying = !delivered;
   dirty = retrying || state.revision != revision;
   next = std::chrono::steady_clock::now() + std::chrono::milliseconds(retrying ? 250 : 75);
  }
 }
 auto Find(const Completion& c, std::optional<std::uint16_t> crop = {}) {
  return std::ranges::find_if(receipts, [&](const Receipt& r) { return r.outcome->identity.crop == crop && !r.source.owner_before(c) && !c.owner_before(r.source); });
 }
 void NewRun(LiveCollectionPhase phase) noexcept {
  state = {.phase = phase};
  failure_count = 0;
  last.reset();
  failures.fill({});
  published_path.reset();
  detail[0] = 0;
  stopping = false;
  Change();
 }
 void Fail(std::string_view reason) noexcept {
  active = false;
  starting = false;
  state.pressure = false;
  state.phase = LiveCollectionPhase::Failed;
  const auto length = std::min(detail.size() - 1, reason.size());
  if (length) std::memcpy(detail.data(), reason.data(), length);
  detail[length] = 0;
  std::fprintf(stderr, "Live sample collection failed: %s\n", detail.data());
  Change();
 }
 void Reconcile(const std::shared_ptr<Segment>& segment) noexcept {
  const bool at_gap = segment->gap && std::ranges::none_of(pending, [&](const Pending& p) { return p.segment == segment && !p.finished; });
  for (auto it = pending.begin(); it != pending.end();) {
   if (it->segment != segment || !it->finished) {
    ++it;
    continue;
   }
   auto& result = *it->outcome;
   auto& id = result.identity;
   if (id.ordinal <= segment->confirmed) {
    id.disposition = LiveSampleDisposition::Published;
    result.path = segment->path;
    ++state.saved;
    if (id.segment >= published_segment) {
     published_segment = id.segment;
     published_path = result.path;
    }
   } else if (at_gap) {
    const auto range = segment->uncertain;
    id.disposition = range && id.ordinal >= range->first && id.ordinal <= range->second ? LiveSampleDisposition::Uncertain : LiveSampleDisposition::Failed;
    if (segment->confirmed || id.disposition == LiveSampleDisposition::Uncertain) result.path = segment->path;
    failures[failure_count++] = it->outcome;
    ++state.failed;
   } else {
    ++it;
    continue;
   }
   it = pending.erase(it);
  }
  if (pending.empty()) {
   stopping = false;
   if (!active && state.phase == LiveCollectionPhase::Draining) state.phase = LiveCollectionPhase::Idle;
  }
  Change();
 }
 void Finish(const std::shared_ptr<Job>& job, std::uint32_t prefix, std::optional<std::pair<std::uint32_t, std::uint32_t>> uncertain, std::string_view error) noexcept {
  const auto entry = std::ranges::find(pending, job->outcome, &Pending::outcome);
  if (entry == pending.end() || entry->finished) return;
  auto& segment = job->segment;
  if (uncertain) segment->uncertain = uncertain;
  segment->confirmed = std::max(segment->confirmed, prefix);
  entry->finished = true;
  if (!error.empty()) {
   segment->gap = true;
   Fail(error);
  }
  Reconcile(segment);
 }
 void Submit(const std::shared_ptr<Job>& job) {
  workers->enqueue_detached([this, job]() noexcept {
   std::uint32_t prefix{};
   try {
    const auto worker = workers->current_worker_index();
    write_sample(*job, lanes[worker], worker, pool_placement);
    prefix = job->segment->writer->published();
   } catch (const data::directory::DirectoryPublicationUncertain& e) {
    std::lock_guard lock(mutex);
    Finish(job, 0, std::pair{e.first, e.last}, e.what());
    return;
   } catch (const std::exception& e) {
    std::lock_guard lock(mutex);
    Finish(job, 0, {}, e.what());
    return;
   } catch (...) {
    std::lock_guard lock(mutex);
    Finish(job, 0, {}, "Unidentified sample write failure");
    return;
   }
   std::lock_guard lock(mutex);
   Finish(job, prefix, {}, {});
  });
 }
 LiveSampleIdentity Admit(Completion source, Decisions decisions, LiveSampleOrigin origin, std::optional<std::uint16_t> crop = {}) {
  LiveTrainingSample sample(source, std::move(decisions));
  if (crop && *crop >= source->candidates()->regions().size()) throw std::invalid_argument("Live sample crop is unavailable");
  if (auto existing = Find(source, crop); existing != receipts.end()) {
   last = existing->outcome;
   Change();
   return last->Read();
  }
  if (origin == LiveSampleOrigin::Kept && (starting || resolving)) throw LiveSampleBusy("Live is preparing the sample destination");
  if (origin == LiveSampleOrigin::Kept && stopping) throw LiveSampleBusy("Live is draining previously admitted samples");
  if (!config || closed || state.phase == LiveCollectionPhase::Failed) throw std::invalid_argument("Live sample destination is unavailable");
  // The automatic caller has consumed its reservation under this lock.
  // Manual Keep can fill the ordinary slots while leaving room for all
  // decisions already admitted, including those issued before Start.
  if (origin == LiveSampleOrigin::Kept && (pending.size() >= capacity || (active && pending.size() + reserved >= capacity + 1))) throw LiveSampleBusy("Live sample writers are occupied");
  auto& selected = crop ? crop_segments[*crop] : current;
  if (!selected || selected->model != source->generation() || selected->catalog != source->catalog() || selected->capture != source->capture() || selected->destination != *config) {
   auto next = std::make_shared<Segment>(++serial, *config, *source, revalidate, crop);
   if (selected) retired.push_back(std::move(selected));
   selected = std::move(next);
  }
  if (selected->assigned == UINT32_MAX) throw std::overflow_error("Directory sample count exhausted");
  auto segment = selected;
  LiveSampleIdentity id{source->frame(), source->generation(), segment->id, segment->assigned + 1, origin};
  id.crop = crop;
  std::erase_if(receipts, [](const Receipt& r) { return r.source.expired(); });
  auto outcome = std::make_shared<Outcome>(id, nullptr);
  auto job = std::make_shared<Job>(outcome, segment, std::move(sample));
  receipts.push_back({source, outcome});
  try {
   pending.push_back({segment, outcome});
  } catch (...) {
   receipts.pop_back();
   throw;
  }
  try {
   if (workers)
    Submit(job);
   else
    waiting.push_back(job);
  } catch (...) {
   receipts.pop_back();
   pending.pop_back();
   throw;
  }
  ++segment->assigned;
  last = outcome;
  if (!active) state.phase = LiveCollectionPhase::Draining;
  Change();
  return id;
 }
};
void LiveSampleCollector::RequireCatalog(const ml::runtime::AnalysisCatalog& c) {
 if (c.domain != data::catalog::ClassReferenceDomain::Foreground || !c.catalog) throw std::invalid_argument("Collection needs an identified foreground catalog");
 data::directory::validate_catalog(*c.catalog);
}
LiveSampleCollector::LiveSampleCollector(Changed changed) : impl_(std::make_shared<Impl>(std::move(changed))) {}
LiveSampleCollector::~LiveSampleCollector() { Shutdown(); }
void LiveSampleCollector::Configure(std::optional<LiveSampleDestination> config, std::string error, std::function<void()> revalidate) {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 s.revalidate = std::move(revalidate);
 if (config != s.config) s.Retire();
 s.resolving = false;
 s.Change();
 s.config = std::move(config);
 if (s.config && s.active) {
  s.state.phase = LiveCollectionPhase::Collecting;
  s.Change();
 }
 if (!s.config && s.active) s.Fail(error.empty() ? "Sample geometry is unavailable" : error);
}
void LiveSampleCollector::ResolveDestination() {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 s.resolving = true;
 if (s.active) {
  s.state.phase = LiveCollectionPhase::Preparing;
  s.Change();
 }
}
void LiveSampleCollector::PrepareStart() {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 if (s.closed || s.active || !s.pending.empty() || s.state.phase == LiveCollectionPhase::Preparing) throw std::runtime_error("Collection is active or draining");
 s.starting = true;
 s.NewRun(LiveCollectionPhase::Preparing);
}
void LiveSampleCollector::Reject(std::string_view reason) {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 s.Fail(reason);
}
void LiveSampleCollector::Start(const ml::runtime::AnalysisCatalog& catalog) {
 LiveSampleCollector::RequireCatalog(catalog);
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 if (s.closed || !s.config || !s.pending.empty() || s.active) throw std::runtime_error("Collection cannot start while unavailable, active or draining");
 s.active = true;
 s.starting = false;
 s.verified = catalog;
 s.Retire();
 s.NewRun(LiveCollectionPhase::Collecting);
}
void LiveSampleCollector::Stop() noexcept {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 s.active = false;
 s.starting = false;
 s.stopping = !s.pending.empty();
 s.resolving = false;
 s.state.pressure = false;
 if (s.state.phase != LiveCollectionPhase::Failed) s.state.phase = s.pending.empty() ? LiveCollectionPhase::Idle : LiveCollectionPhase::Draining;
 s.Change();
}
void LiveSampleCollector::Shutdown() noexcept {
 auto& s = *impl_;
 {
  std::unique_lock lock(s.mutex);
  if (s.closed) return;
  s.closed = true;
  s.active = false;
  s.Change();
  s.credits.wait(lock, [&] { return s.pending.empty(); });
 }
 if (s.workers) s.workers->wait_idle();
 s.notify.request_stop();
 s.notify.join();
}
bool LiveSampleCollector::active() const {
 std::lock_guard lock(impl_->mutex);
 return impl_->active;
}
LiveSampleCollector::Credit LiveSampleCollector::Reserve(std::stop_token stop) {
 auto& s = *impl_;
 auto* window = performance::AnalysisMeasurement::at(performance::LiveMeasurement::active());
 std::unique_lock lock(s.mutex);
 const auto available = [&] {
  // Start requires an empty writer queue. Count even inactive forwards so
  // activation can admit both pipeline stages within the one extra slot.
  if (s.closed) return true;
  return s.active ? !s.resolving && s.pending.size() + s.reserved < s.capacity + 1 : s.reserved < s.capacity + 1;
 };
 if (!available()) {
  s.state.pressure = s.active && !s.resolving;
  s.Change();
  const auto before = window ? common::system::steady_clock_now_ns() : 0;
  s.credits.wait(lock, stop, available);
  if (window) window->durations[performance::AnalysisDuration::sample_credit].add(common::system::steady_clock_now_ns() - before);
  s.state.pressure = false;
  s.Change();
 }
 if (stop.stop_requested() || s.closed) return {};
 ++s.reserved;
 return Credit(impl_);
}
void LiveSampleCollector::Credit::Release() noexcept {
 if (auto owner = std::exchange(owner_, {}).lock()) {
  std::lock_guard lock(owner->mutex);
  owner->ReturnCredit();
 }
}
LiveSampleCollector::Credit::~Credit() { Release(); }
LiveSampleCollector::Credit& LiveSampleCollector::Credit::operator=(Credit&& other) noexcept {
 if (this != &other) {
  Release();
  owner_ = std::move(other.owner_);
 }
 return *this;
}
void LiveSampleCollector::Credit::Complete(const Completion& source) && {
 if (!*this) throw std::logic_error("Live sample reservation already released");
 const auto owner = std::exchange(owner_, {}).lock();
 if (!owner) return;
 auto& s = *owner;
 std::lock_guard lock(s.mutex);
 s.ReturnCredit();
 if (!s.active) return;
 try {
  const auto decisions = source->initial();
  if (!decisions) throw std::invalid_argument(source->refusal().empty() ? "Missing initial Live collection decision" : source->refusal());
  if (s.verified != source->catalog()) {
   LiveSampleCollector::RequireCatalog(source->catalog());
   s.verified = source->catalog();
  }
  if (!decisions->policy->Policy().crops.empty()) {
   for (const auto crop : decisions->negative_crops) (void)s.Admit(source, decisions, LiveSampleOrigin::Automatic, crop);
  } else if (std::ranges::any_of(decisions->candidates, &LiveDecision::collect)) {
   (void)s.Admit(source, decisions, LiveSampleOrigin::Automatic);
  }
 } catch (const std::exception& e) {
  LiveSampleIdentity id{source->frame(), source->generation(), s.current ? s.current->id : 0, 0, LiveSampleOrigin::Automatic, LiveSampleDisposition::Failed};
  s.refusal->identity = std::move(id);
  s.last = s.refusal;
  s.failures[s.failure_count++] = s.refusal;
  ++s.state.failed;
  s.Fail(e.what());
 }
}
LiveSampleIdentity LiveSampleCollector::Keep(Completion source, Decisions decisions) {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 return s.Admit(std::move(source), std::move(decisions), LiveSampleOrigin::Kept);
}
std::optional<LiveSampleIdentity> LiveSampleCollector::Find(const Completion& source) const {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 if (auto i = s.Find(source); i != s.receipts.end()) return i->outcome->Read();
 return {};
}
LiveCollectionState LiveSampleCollector::state() const {
 auto& s = *impl_;
 std::lock_guard lock(s.mutex);
 return s.Snapshot();
}
}  // namespace mmltk::backend::media::live
