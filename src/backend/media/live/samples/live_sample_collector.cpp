#include "live_sample_collector.h"
#include "live_sample_settings.h"
#include "live_analysis_measurement.h"
#include "common/system/time_utils.h"
#include "live_sample_policy_json.h"
#include "live_sample_provenance.h"
#include "decision/live_detection_completion.h"
#include "live_training_sample.h"
#include "backend/data/sample_geometry.h"
#include "backend/data/directory_writer.h"
#include "live_sample_budget.h"
#include "backend/imaging/raster/training_sample_image.h"
#include "common/concurrency/worker_pool.h"
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_types.h"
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
#include <mutex>
#include <stdexcept>
#include <thread>

namespace mmltk::backend::media::live {
namespace {
/// Prepare training images and masked objects with the imaging raster implementation.
namespace raster = imaging::raster;
/// Use CUDA execution identity and primary interop for per-writer image preparation.
namespace gpu = frameworks::gpu;
/// Represent directory metadata, label arrays and sample provenance as JSON values.
using nlohmann::json;
/// Retain the immutable completed detection while a sample still needs its source.
using Completion = std::shared_ptr<const LiveDetectionCompletion>;
/// Pin the exact frame selections chosen at admission independently of later edits.
using Decisions = std::shared_ptr<const LiveFrameDecisions>;
/// Serialize reflected candidate and origin records with the shared sample writer workspace.
using sample_json::record;

/// Group ordered sample writes sharing destination, model, geometry and label meaning.
struct Segment final {
  /// Number segments so later confirmed destinations take precedence in status updates.
  std::uint64_t id;
  /// Keep samples from different inference generations in separate segments.
  std::uint64_t model;
  /// Freeze resolved directory, resize and profile choices at segment creation.
  LiveSampleDestination destination;
  /// Select the resolved output root including any profile-specific subdirectory.
  std::string directory;
  /// Retain the full frame geometry against which sample coordinates were evaluated.
  LiveFrameGeometry capture;
  /// Identify the source catalog and model artifact used for these decisions.
  ml::runtime::AnalysisCatalog catalog;
  /// Keep the output label order and joint schemas expected by the directory writer.
  std::shared_ptr<const data::catalog::ClassCatalog> labels;
  /// Retain the exact crop routes and model identities after active routing changes.
  std::shared_ptr<const LiveSampleProvenance> provenance;
  /// Identify the sampled rectangle in local frame pixels for segment compatibility.
  imaging::VisualRegion region;
  /// Select the native region index or leave empty for a stitched frame.
  std::optional<std::uint16_t> crop;
  /// Map the source rectangle to the target canvas using the resolved resize mode.
  data::SampleGeometry geometry;
  /// Keep the allowance remaining after image and catalog charges for each writer to copy.
  LiveSampleBudget encoding;
  /// Count accepted ordinals and refuse new jobs at the unsigned 32-bit limit.
  std::uint32_t assigned{};
  /// Record the highest contiguous ordinal known to have been published.
  std::uint32_t confirmed{};
  /// Mark a write failure requiring reconciliation once all segment jobs finish.
  bool gap{};
  /// Preserve the inclusive range of ordinals whose publication status cannot be established.
  std::optional<std::pair<std::uint32_t, std::uint32_t>> uncertain;
  /// Recheck destination suitability before opening the directory writer.
  std::function<void()> revalidate;
  /// Coordinate lazy opening across concurrent writers after the first successful initialization.
  std::once_flag opened;
  /// Own the shared directory publisher used for all jobs in this segment.
  std::unique_ptr<data::directory::DirectoryWriter> writer;
  /// Share the opened directory root with outcomes that need a materialized path.
  std::shared_ptr<const std::string> path;

  /// Freeze sample geometry and catalogs and reject work exceeding preparation or encoding budgets.
  Segment(std::uint64_t identity, const LiveSampleDestination& target,
          const LiveTrainingSample& sample, std::function<void()> verify,
          std::optional<std::uint16_t> selected)
      : id(identity),
        model(sample.source()->generation()),
        destination(target),
        directory(sample.directory(target.directory)),
        capture(sample.source()->capture()),
        catalog(sample.source()->catalog()),
        labels(sample.catalog()),
        provenance(sample.source()->provenance()),
        region(sample.region()),
        crop(selected),
        geometry({region.width, region.height},
                 live_save_target(target.size, target.extent, {region.width, region.height}),
                 target.resize),
        revalidate(std::move(verify)) {
    LiveSampleCollector::RequireCatalog(catalog);
    if (labels != catalog.catalog)
      data::directory::validate_catalog(*labels);
    LiveSampleBudget::RequirePreparation(
        raster::TrainingSampleImage::WorkspaceBytes(geometry),
        "Training sample exceeds the CUDA and pinned preparation budget");
    constexpr auto reason = "Training image or catalog exceeds the encoding budget";
    encoding.Image(geometry.target.width, geometry.target.height, reason);
    encoding.Classes(labels->size(), reason);
    for (std::size_t i = 0; i < labels->size(); ++i) {
      const auto& schema = labels->keypoints(i);
      encoding.Schema(schema.names.size(), schema.skeleton.size(), reason);
    }
  }

  /// Revalidate and open the writer once with segment provenance and retain its root before asset
  /// publication.
  void Open() {
    std::call_once(opened, [&] {
      if (revalidate)
        revalidate();
      const auto& g = geometry.content;
      json meaning{{"segment", id},
                   {"model_generation", model},
                   {"capture", record(capture)},
                   {"save_size_mode", record(destination.size)},
                   {"save_size", record(geometry.target)},
                   {"resize", record(geometry.mode)},
                   {"content_xywh", {g.offset_x, g.offset_y, g.resized_width, g.resized_height}},
                   {"bin", destination.bin},
                   {"artifact", sample_json::artifact(catalog.artifact)},
                   {"class_domain", record(catalog.domain)},
                   {"output_slots", catalog.output_slots},
                   {"crop", record(crop)},
                   {"sample_region", record(region)}};
      if (provenance)
        sample_json::write_routes(meaning, *provenance);
      auto opened_writer =
          std::make_unique<data::directory::DirectoryWriter>(directory, *labels, meaning);
      path = std::make_shared<const std::string>(opened_writer->root().string());
      writer = std::move(opened_writer);
    });
  }
};

/// Share an outcome allocated before ordinal assignment and defer path copying until observation.
struct Outcome final {
  /// Preserve the admitted sample identity while its disposition advances.
  LiveSampleIdentity identity;
  /// Share immutable path storage when a directory can be identified.
  std::shared_ptr<const std::string> path;

  /// Copy the receipt and populate its directory path only when available.
  LiveSampleIdentity Read() const {
    auto result = identity;
    if (path)
      result.path = *path;
    return result;
  }
};

/// Own one admitted sample and the state required to finish its publication.
struct Job final {
  /// Link the writer's result to the same receipt returned during admission.
  std::shared_ptr<Outcome> outcome;
  /// Keep the segment writer and geometry alive through asynchronous work.
  std::shared_ptr<Segment> segment;
  /// Pin complete source and decision storage until GPU preparation finishes.
  LiveTrainingSample sample;
  /// Suppress positive object projection while retaining candidate evidence for the background
  /// crop.
  bool negative{};
};

/// Reuse device-specific preparation resources on a single storage worker.
struct Lane {
  /// Detect changes in source execution placement that require replacing lane resources.
  std::optional<gpu::DeviceExecution> execution;
  /// Override pool placement when the sample's execution policy differs.
  std::unique_ptr<common::system::PreparedExecutionPolicy> placement;
  /// Retain GPU preparation and pinned RGB storage across writes on this lane.
  std::unique_ptr<raster::TrainingSampleImage> image;
};

/// Budget and prepare pixels, labels and provenance, releasing sample custody before ordered
/// directory output.
void write_sample(Job& job, Lane& lane, std::size_t worker,
                  const common::system::ExecutionPlacement& pool_placement) {
  const auto& execution = job.sample.source()->execution();
  if (!lane.execution || *lane.execution != execution) {
    Lane replacement;
    replacement.execution = execution;
    if (execution.placement != pool_placement)
      replacement.placement = std::make_unique<common::system::PreparedExecutionPolicy>(
          common::system::ExecutionPolicyRequest{execution.placement.cpus, "live-sample", worker,
                                                 execution.placement.numa_node, -10, true});
    lane = std::move(replacement);
  }
  std::optional<common::system::ScopedExecutionPolicy> placement;
  if (lane.placement)
    placement.emplace(*lane.placement);
  const auto& segment = *job.segment;
  std::vector<json> labels;
  std::span<const std::uint8_t> rgb;
  json provenance;
  const auto revision = job.sample.selection().policy->revision;
  const auto policy_read = job.sample.selection().request;
  {
    // Leave only pinned RGB, serialized records and the policy receipt for I/O.
    auto sample = std::move(job.sample);
    const auto count = segment.crop ? sample.source()->candidates()->regions()[*segment.crop].count
                                    : sample.selection().candidates.size();
    auto budget = segment.encoding;
    budget.Records(count, "Training candidate metadata exceeds slot capacity");
    const auto& geometry = segment.geometry;
    const auto canvas = std::size_t(geometry.target.width) * geometry.target.height;
    auto candidates = json::array();
    const LiveTrainingSample::Projection projection(
        sample,
        [&](const LiveTrainingSample::Candidate& candidate) {
          (void)candidate.RequireLabel();
          candidates.push_back(record(candidate.facts()));
        },
        job.negative);
    constexpr auto reason = "Training candidate annotations exceed the encoding budget";
    budget.Charge(projection.joint_slots(), 192, reason);
    budget.Records(projection.authored_count(), reason);
    // Packed pairs and the growing decimal "start:length" strings coexist per run.
    budget.MaskRuns(LiveSampleBudget::MaximumRuns(projection.mask_count(), canvas,
                                                  raster::TrainingSampleImage::maximum_mask_runs),
                    reason);
    auto source = sample.image();
    if (!lane.image)
      lane.image = std::make_unique<raster::TrainingSampleImage>(
          gpu::DeviceContext(source.device, gpu::cuda_image_copy_backend(),
                             gpu::DeviceContextMode::PrimaryInterop, -1, execution),
          worker);
    const auto pixels =
        lane.image->Prepare(std::move(source), geometry, projection.instances(), sample.custody());
    rgb = pixels.rgb;
    auto origins = json::array();
    projection.VisitObjects(geometry, pixels.masks, [&](const LiveTrainingSample::Object& object) {
      labels.push_back(data::directory::object(segment.labels->names()[object.category],
                                               object.shape, object.runs));
      auto origin = object.origin.authored_layer
                        ? json{{"authored_layer", *object.origin.authored_layer}}
                        : record(object.origin.index);
      origin["line"] = labels.size();
      origins.push_back(std::move(origin));
    });
    const auto& id = job.outcome->identity;
    provenance = {{"session", id.frame.session},
                  {"frame", id.frame.sequence},
                  {"origin", record(id.origin)},
                  {"ordinal", id.ordinal},
                  {"model_generation", id.model},
                  {"policy_revision", revision},
                  {"settings_version", policy_read->settings_version},
                  {"edit_revision", policy_read->edit_revision},
                  {"candidates", std::move(candidates)},
                  {"objects", std::move(origins)},
                  {"assist_failure", sample.selection().assist_failure},
                  {"crop", record(segment.crop)},
                  {"sample_region", record(segment.region)}};
  }
  const auto policy = [&] {
    return sample_json::policy(revision, policy_read->inherited_confidence, policy_read->policy);
  };
  job.segment->Open();
  segment.writer->Write(job.outcome->identity.ordinal, segment.geometry.target.width,
                        segment.geometry.target.height, rgb, labels, provenance, revision, policy);
}
}  // namespace

/// Coordinate bounded admissions, worker dispatch and ordered publication across collection runs.
class LiveSampleCollector::Impl final {
public:
  /// Choose worker capacity from available CPUs and start notification delivery before any storage
  /// work.
  explicit Impl(Changed sink)
      : changed(std::move(sink)),
        capacity(static_cast<std::size_t>(common::system::clamp_worker_count_to_cpus(
            kLiveSampleSlots - 1, common::system::allowed_cpu_set().size(), 2))),
        notify([this](std::stop_token stop) { Notify(stop); }) {}

  /// Recognize repeated requests for the same completion, crop and class lookup.
  struct Receipt {
    /// Compare completion ownership without retaining the captured frame.
    std::weak_ptr<const LiveDetectionCompletion> source;
    /// Keep the assigned identity and current publication status available for duplicate requests.
    std::shared_ptr<Outcome> outcome;
    /// Distinguish receipts produced under different profile lookup functions.
    LiveCropProfileLookup classes{};
  };

  /// Track an admitted write until its place in the publication prefix is known.
  struct Pending {
    /// Retain the owning segment while its writer's publication result is unresolved.
    std::shared_ptr<Segment> segment;
    /// Share the pending receipt with the writer and future state snapshots.
    std::shared_ptr<Outcome> outcome;
    /// Mark completed worker execution even if an earlier ordinal still blocks confirmation.
    bool finished{};
  };

  /// Serialize admission, destination changes, completion reconciliation and state snapshots.
  mutable std::mutex mutex;
  /// Wake analyzer reservations and shutdown waiters as available capacity changes.
  std::condition_variable_any credits;
  /// Wake the notifier for pending worker startup or updated collection facts.
  std::condition_variable_any updates;
  /// Deliver status snapshots outside the admission lock through this optional sink.
  Changed changed;
  /// Keep current phase, counts and revision separately from lazily copied receipt details.
  LiveCollectionState state;
  /// Enable evaluation of completed forwards for automatic collection.
  bool active{};
  /// Permanently prevent new reservations and admissions after shutdown.
  bool closed{};
  /// Request delivery of a new or previously undelivered status snapshot.
  bool dirty{};
  /// Pause active reservations and manual admission during destination resolution.
  bool resolving{};
  /// Protect the interval between preparing collection and starting or rejecting it.
  bool starting{};
  /// Block manual Keep while outstanding work from a stopped collection drains.
  bool stopping{};
  /// Cache the last validated analysis catalog for automatic admissions.
  ml::runtime::AnalysisCatalog verified;
  /// Assign increasing identifiers to newly created directory segments.
  std::uint64_t serial{};
  /// Issue fresh status revisions across resets of displayed progress.
  std::uint64_t observation{};
  /// Prevent a late older segment from replacing the displayed publication path.
  std::uint64_t published_segment{};
  /// Hold the optional resolved destination required for writing a new sample.
  std::optional<LiveSampleDestination> config;
  /// Pass destination verification into each newly created segment.
  std::function<void()> revalidate;
  /// Reuse a compatible stitched-frame segment while the configuration remains stable.
  std::shared_ptr<Segment> current;
  /// Maintain independent output segments for each selected native crop.
  std::array<std::shared_ptr<Segment>, ml::runtime::kMaximumAnalysisRegions> crop_segments;
  /// Move superseded segments out of the admission path for asynchronous destruction.
  std::vector<std::shared_ptr<Segment>> retired;
  /// Recognize already admitted samples while their source identities remain reachable.
  std::vector<Receipt> receipts;
  /// Track accepted jobs until confirmation or final failure reconciliation.
  std::vector<Pending> pending;
  /// Keep bounded failed and uncertain receipts for state reporting.
  std::array<std::shared_ptr<Outcome>, kLiveSampleOutstanding> failures{};
  /// Index the populated prefix of the failure receipt array.
  std::size_t failure_count{};
  /// Expose the most recently referenced receipt even when reused by a duplicate Keep.
  std::shared_ptr<Outcome> last;
  /// Preallocate a failed automatic outcome for errors before ordinal assignment.
  std::shared_ptr<Outcome> refusal = std::make_shared<Outcome>();
  /// Share the newest confirmed segment directory with status readers.
  std::shared_ptr<const std::string> published_path;
  /// Retain up to 512 bytes of failure text plus a terminator.
  std::array<char, 513> detail{};
  /// Remember the initial writer pool placement for comparison with subsequent jobs.
  common::system::ExecutionPlacement pool_placement;
  /// Bound ordinary manual admissions and size the per-worker preparation array.
  const std::size_t capacity;
  /// Count issued analyzer credits including those reserved before activation.
  std::size_t reserved{};
  /// Queue admitted jobs until the notifier can initialize storage workers.
  std::vector<std::shared_ptr<Job>> waiting;
  /// Keep separate reusable image and placement resources per pool worker.
  std::vector<Lane> lanes;
  /// Start the bounded writer pool lazily using the first sample's placement.
  std::unique_ptr<common::concurrency::WorkerPool> workers;
  /// Handle worker startup, status delivery and deferred segment release off the admission path.
  std::jthread notify;

  /// Return one outstanding forward reservation and wake capacity waiters.
  void ReturnCredit() noexcept {
    --reserved;
    credits.notify_all();
  }

  /// Move current stitched and crop segments aside while allowing admitted jobs to finish.
  void Retire() {
    for (auto& segment : crop_segments)
      if (segment)
        retired.push_back(std::move(segment));
    if (current) {
      retired.push_back(std::move(current));
      Change();
    }
  }

  /// Advance the observer revision and signal both delivery and reservation waiters.
  void Change() noexcept {
    state.revision = ++observation;
    dirty = true;
    updates.notify_one();
    credits.notify_all();
  }

  /// Copy current progress, last outcome, failure receipts and pending jobs under the collector
  /// lock.
  LiveCollectionState Snapshot() const {
    auto result = state;
    result.pending = static_cast<std::uint32_t>(pending.size());
    if (last)
      result.last = last->Read();
    if (published_path)
      result.segment_path = *published_path;
    result.detail = detail.data();
    result.outstanding.reserve(failure_count + pending.size());
    for (std::size_t i = 0; i < failure_count; ++i)
      result.outstanding.push_back(failures[i]->Read());
    for (const auto& job : pending)
      result.outstanding.push_back(job.outcome->Read());
    return result;
  }

  /// Start writers outside admission locks, release retired segments and retry failed state
  /// delivery.
  void Notify(std::stop_token stop) {
    std::unique_lock lock(mutex);
    auto next = std::chrono::steady_clock::now();
    bool retrying = false;
    while (updates.wait(lock, stop, [&] { return dirty || !waiting.empty(); }) &&
           !stop.stop_requested()) {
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
          opened = std::make_unique<common::concurrency::WorkerPool>(
              capacity, pool_placement.cpus, "live-sample", kLiveSampleOutstanding,
              &pool_placement);
        } catch (...) {
          failure = std::current_exception();
        }
        lock.lock();
        workers = std::move(opened);
        auto jobs = std::move(waiting);
        for (const auto& job : jobs) {
          try {
            if (failure)
              std::rethrow_exception(failure);
            Submit(job);
          } catch (const std::exception& error) {
            Finish(job, 0, {}, error.what());
          } catch (...) {
            Finish(job, 0, {}, "Could not start Live storage workers");
          }
        }
      }
      if (updates.wait_until(lock, stop, next, [&] { return !waiting.empty(); }))
        continue;
      if (stop.stop_requested())
        return;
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
          if (!retrying)
            std::fprintf(stderr, "Live collection update delivery failed: %s\n", error.what());
        } catch (...) {
          if (!retrying)
            std::fputs("Live collection update delivery failed\n", stderr);
        }
      }
      lock.lock();
      retrying = !delivered;
      dirty = retrying || state.revision != revision;
      next = std::chrono::steady_clock::now() + std::chrono::milliseconds(retrying ? 250 : 75);
    }
  }

  /// Match a receipt by completion control block, selected crop and configured profile lookup.
  auto Find(const Completion& c, std::optional<std::uint16_t> crop) {
    const auto classes = config ? config->profile_for_crop : nullptr;
    return std::ranges::find_if(receipts, [&](const Receipt& r) {
      return r.classes == classes && r.outcome->identity.crop == crop &&
             !r.source.owner_before(c) && !c.owner_before(r.source);
    });
  }

  /// Reset displayed progress and prior failure details while preserving increasing revision
  /// identity.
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

  /// Stop active collection, retain bounded diagnostic text and report the failure.
  void Fail(std::string_view reason) noexcept {
    active = false;
    starting = false;
    state.pressure = false;
    state.phase = LiveCollectionPhase::Failed;
    const auto length = std::min(detail.size() - 1, reason.size());
    if (length)
      std::memcpy(detail.data(), reason.data(), length);
    detail[length] = 0;
    std::fprintf(stderr, "Live sample collection failed: %s\n", detail.data());
    Change();
  }

  /// Publish confirmed prefix outcomes and classify remaining finished jobs after a failed segment
  /// drains.
  void Reconcile(const std::shared_ptr<Segment>& segment) noexcept {
    const bool at_gap = segment->gap && std::ranges::none_of(pending, [&](const Pending& p) {
                          return p.segment == segment && !p.finished;
                        });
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
        id.disposition = range && id.ordinal >= range->first && id.ordinal <= range->second
                             ? LiveSampleDisposition::Uncertain
                             : LiveSampleDisposition::Failed;
        if (segment->confirmed || id.disposition == LiveSampleDisposition::Uncertain)
          result.path = segment->path;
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
      if (!active && state.phase == LiveCollectionPhase::Draining)
        state.phase = LiveCollectionPhase::Idle;
    }
    Change();
  }

  /// Record each worker result once, retain any uncertain range and reconcile affected ordinals.
  void Finish(const std::shared_ptr<Job>& job, std::uint32_t prefix,
              std::optional<std::pair<std::uint32_t, std::uint32_t>> uncertain,
              std::string_view error) noexcept {
    const auto entry = std::ranges::find(pending, job->outcome, &Pending::outcome);
    if (entry == pending.end() || entry->finished)
      return;
    auto& segment = job->segment;
    if (uncertain)
      segment->uncertain = uncertain;
    segment->confirmed = std::max(segment->confirmed, prefix);
    entry->finished = true;
    if (!error.empty()) {
      segment->gap = true;
      Fail(error);
    }
    Reconcile(segment);
  }

  /// Queue a job for worker-local preparation and translate writer exceptions to reconciled
  /// failures.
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

  /// Reuse an existing receipt or reserve a compatible segment and ordinal, rolling back queue
  /// entries if submission fails.
  LiveSampleIdentity Admit(Completion source, Decisions decisions, LiveSampleOrigin origin,
                           std::optional<std::uint16_t> negative = {}) {
    const auto crop = negative || !config ? negative : config->learning_crop;
    const auto classes = config ? config->profile_for_crop : nullptr;
    LiveTrainingSample sample(source, std::move(decisions), crop, classes);
    if (auto existing = Find(source, crop); existing != receipts.end()) {
      last = existing->outcome;
      Change();
      return last->Read();
    }
    if (origin == LiveSampleOrigin::Kept && (starting || resolving))
      throw LiveSampleBusy("Live is preparing the sample destination");
    if (origin == LiveSampleOrigin::Kept && stopping)
      throw LiveSampleBusy("Live is draining previously admitted samples");
    if (!config || closed || state.phase == LiveCollectionPhase::Failed)
      throw std::invalid_argument("Live sample destination is unavailable");
    // The automatic caller has consumed its reservation under this lock.
    // Manual Keep can fill the ordinary slots while leaving room for all
    // decisions already admitted, including those issued before Start.
    if (origin == LiveSampleOrigin::Kept &&
        (pending.size() >= capacity || (active && pending.size() + reserved >= capacity + 1)))
      throw LiveSampleBusy("Live sample writers are occupied");
    auto& selected = crop ? crop_segments[*crop] : current;
    if (!selected || selected->model != source->generation() ||
        selected->catalog != source->catalog() || selected->provenance != source->provenance() ||
        selected->capture != source->capture() || selected->destination != *config ||
        selected->region != sample.region()) {
      auto next = std::make_shared<Segment>(++serial, *config, sample, revalidate, crop);
      if (selected)
        retired.push_back(std::move(selected));
      selected = std::move(next);
    }
    if (selected->assigned == UINT32_MAX)
      throw std::overflow_error("Directory sample count exhausted");
    auto segment = selected;
    LiveSampleIdentity id{source->frame(), source->generation(), segment->id, segment->assigned + 1,
                          origin};
    id.crop = crop;
    std::erase_if(receipts, [](const Receipt& r) { return r.source.expired(); });
    auto outcome = std::make_shared<Outcome>(id, nullptr);
    auto job = std::make_shared<Job>(outcome, segment, std::move(sample), negative.has_value());
    receipts.push_back({source, outcome, classes});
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
    if (!active)
      state.phase = LiveCollectionPhase::Draining;
    Change();
    return id;
  }
};

void LiveSampleCollector::RequireCatalog(const ml::runtime::AnalysisCatalog& c) {
  if (c.domain != data::catalog::ClassReferenceDomain::Foreground || !c.catalog)
    throw std::invalid_argument("Collection needs an identified foreground catalog");
  data::directory::validate_catalog(*c.catalog);
}

LiveSampleCollector::LiveSampleCollector(Changed changed)
    : impl_(std::make_shared<Impl>(std::move(changed))) {
}

LiveSampleCollector::~LiveSampleCollector() {
  Shutdown();
}

void LiveSampleCollector::Configure(std::optional<LiveSampleDestination> config, std::string error,
                                    std::function<void()> revalidate) {
  if (config) {
    if (config->learning_crop.has_value() != (config->profile_for_crop != nullptr) ||
        (config->learning_crop && *config->learning_crop >= ml::runtime::kMaximumAnalysisRegions))
      throw std::invalid_argument("Live learning crop selection is invalid");
    if (config->learning_crop) {
      config->size = LiveSaveSize::Capture;
      config->resize = imaging::resample::ImageResizeMode::Stretch;
      config->bin.clear();
    }
  }
  auto& s = *impl_;
  std::lock_guard lock(s.mutex);
  s.revalidate = std::move(revalidate);
  if (config != s.config)
    s.Retire();
  s.resolving = false;
  s.Change();
  s.config = std::move(config);
  if (s.config && s.active) {
    s.state.phase = LiveCollectionPhase::Collecting;
    s.Change();
  }
  if (!s.config && s.active)
    s.Fail(error.empty() ? "Sample geometry is unavailable" : error);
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
  if (s.closed || s.active || !s.pending.empty() || s.state.phase == LiveCollectionPhase::Preparing)
    throw std::runtime_error("Collection is active or draining");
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
  if (s.closed || !s.config || !s.pending.empty() || s.active)
    throw std::runtime_error("Collection cannot start while unavailable, active or draining");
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
  if (s.state.phase != LiveCollectionPhase::Failed)
    s.state.phase = s.pending.empty() ? LiveCollectionPhase::Idle : LiveCollectionPhase::Draining;
  s.Change();
}

void LiveSampleCollector::Shutdown() noexcept {
  auto& s = *impl_;
  {
    std::unique_lock lock(s.mutex);
    if (s.closed)
      return;
    s.closed = true;
    s.active = false;
    s.Change();
    s.credits.wait(lock, [&] { return s.pending.empty(); });
  }
  if (s.workers)
    s.workers->wait_idle();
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
    if (s.closed)
      return true;
    return s.active ? !s.resolving && s.pending.size() + s.reserved < s.capacity + 1
                    : s.reserved < s.capacity + 1;
  };
  if (!available()) {
    s.state.pressure = s.active && !s.resolving;
    s.Change();
    const auto before = window ? common::system::steady_clock_now_ns() : 0;
    s.credits.wait(lock, stop, available);
    if (window)
      window->durations[performance::AnalysisDuration::sample_credit].add(
          common::system::steady_clock_now_ns() - before);
    s.state.pressure = false;
    s.Change();
  }
  if (stop.stop_requested() || s.closed)
    return {};
  ++s.reserved;
  return Credit(impl_);
}

void LiveSampleCollector::Credit::Release() noexcept {
  if (auto owner = std::exchange(owner_, {}).lock()) {
    std::lock_guard lock(owner->mutex);
    owner->ReturnCredit();
  }
}

LiveSampleCollector::Credit::~Credit() {
  Release();
}

LiveSampleCollector::Credit& LiveSampleCollector::Credit::operator=(Credit&& other) noexcept {
  if (this != &other) {
    Release();
    owner_ = std::move(other.owner_);
  }
  return *this;
}

void LiveSampleCollector::Credit::Complete(const Completion& source) && {
  if (!*this)
    throw std::logic_error("Live sample reservation already released");
  const auto owner = std::exchange(owner_, {}).lock();
  if (!owner)
    return;
  auto& s = *owner;
  std::lock_guard lock(s.mutex);
  s.ReturnCredit();
  if (!s.active || !source->complete())
    return;
  auto attempted = s.config ? s.config->learning_crop : std::nullopt;
  try {
    const auto decisions = source->initial();
    if (!decisions)
      throw std::invalid_argument(source->refusal().empty()
                                      ? "Missing initial Live collection decision"
                                      : source->refusal());
    if (s.verified != source->catalog()) {
      LiveSampleCollector::RequireCatalog(source->catalog());
      s.verified = source->catalog();
    }
    if (!decisions->policy->Policy().crops.empty()) {
      for (const auto crop : decisions->negative_crops) {
        attempted = crop;
        (void)s.Admit(source, decisions, LiveSampleOrigin::Automatic, crop);
      }
    } else {
      // A qualifying detection can be absent from the output profile's label catalog.
      for (std::size_t i = 0; i < decisions->candidates.size(); ++i) {
        const auto& candidate = decisions->candidates[i];
        if (attempted && candidate.region != *attempted)
          continue;
        if (!(attempted ? decisions->CropDecision(i).collect : candidate.collect))
          continue;
        (void)s.Admit(source, decisions, LiveSampleOrigin::Automatic);
        break;
      }
    }
  } catch (const std::exception& e) {
    const auto& segment =
        attempted && *attempted < s.crop_segments.size() ? s.crop_segments[*attempted] : s.current;
    LiveSampleIdentity id{source->frame(),
                          source->generation(),
                          segment ? segment->id : 0,
                          0,
                          LiveSampleOrigin::Automatic,
                          LiveSampleDisposition::Failed};
    id.crop = attempted;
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
  if (auto i = s.Find(source, s.config ? s.config->learning_crop : std::nullopt);
      i != s.receipts.end())
    return i->outcome->Read();
  return {};
}

LiveCollectionState LiveSampleCollector::state() const {
  auto& s = *impl_;
  std::lock_guard lock(s.mutex);
  return s.Snapshot();
}
}  // namespace mmltk::backend::media::live
