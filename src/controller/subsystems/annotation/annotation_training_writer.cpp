#include "detail/annotation_training_writer.h"
#include "annotation_system.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "backend/imaging/raster/image_assist.h"
#include "detail/annotation_mask.h"
#include "backend/data/directory_writer.h"
#include "backend/data/mask_run.h"
#include "backend/data/sample_geometry.h"
#include "backend/data/compiled/compiled_image_geometry.h"
#include "backend/media/live/live_sample_policy_json.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/imaging/raster/training_sample_image.h"
#include "backend/media/live/live_sample_budget.h"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <vector>
#include <thread>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <utility>
#include <stdexcept>

namespace mmltk::controller::subsystems::annotation {
/// Supplies GPU image preparation for reviewed training samples.
namespace raster = backend::imaging::raster;
/// Names dataset geometry, class validation and directory publication facilities.
namespace data = backend::data;
/// Provides review provenance, sample budgets and publication dispositions.
namespace live = backend::media::live;
/// Identifies the GPU context associated with reusable training image storage.
namespace gpu = frameworks::gpu;
/// Encodes reflected provenance records for the reviewed sample manifest.
using live::sample_json::record;
/// Represents labels, candidate associations and segment metadata during publication.
using nlohmann::json;

/// Serializes reviewed publication and confirmation while retaining the pinned image workspace.
class AnnotationTrainingWriter::Impl final {
public:
  /// Stores the completion sink and starts the single publication worker.
  explicit Impl(Result notify) : sink(std::move(notify)), worker([this] { Run(); }) {}

  /// Represents one admitted revision write or confirmation of an uncertain write.
  struct Job {
    /// Carries generation, sample identity and the resulting publication disposition.
    AnnotationTrainingSave receipt;
    /// Provides frozen content for writes and remains empty for confirmation.
    std::optional<Revision> revision;
  };

  /// Admits a single job and rejects overlapping work or shutdown.
  void Submit(Job admitted) {
    std::lock_guard lock(mutex);
    if (stopping || job || busy)
      throw std::runtime_error("Reviewed writer is busy");
    job = std::move(admitted);
    available.notify_one();
  }

  /// Closes admission and joins the writer after processing outstanding work.
  void Shutdown() noexcept {
    {
      std::lock_guard lock(mutex);
      stopping = true;
    }
    available.notify_one();
    if (worker.joinable())
      worker.join();
  }

  /// Reports each disposition and retains ambiguous publications for confirmation.
  void Run() {
    for (;;) {
      std::unique_lock lock(mutex);
      available.wait(lock, [&] { return job || stopping; });
      if (!job)
        break;
      auto current = std::move(*job);
      job.reset();
      busy = true;
      lock.unlock();
      auto& receipt = current.receipt;
      try {
        if (current.revision)
          Publish(receipt, *current.revision);
        else if (!uncertain || !uncertain->ConfirmPublication(receipt.first, receipt.last))
          throw std::runtime_error("Original reviewed publication remains unresolved");
        receipt.sample.disposition = live::LiveSampleDisposition::Published;
        receipt.detail.clear();
        uncertain.reset();
      } catch (const data::directory::DirectoryPublicationUncertain& error) {
        receipt.first = error.first;
        receipt.last = error.last;
        receipt.Fail(live::LiveSampleDisposition::Uncertain, error.what());
      } catch (const std::exception& error) {
        receipt.Fail(current.revision ? live::LiveSampleDisposition::Failed
                                      : live::LiveSampleDisposition::Uncertain,
                     error.what());
      }
      {
        std::lock_guard guard(mutex);
        busy = false;
      }
      sink(std::move(receipt));
    }
    image.reset();
  }

  /// Validates geometry and budget, prepares RGB and publishes enabled objects with provenance.
  void Publish(AnnotationTrainingSave& receipt, Revision& revision) {
    const auto& meaning = *revision.meaning;
    const auto& source = meaning.source;
    const auto& scene = *revision.scene;
    if (source.crop) {
      const auto* profile =
          backend::models::rfdetr::find_learning_profile(scene.frame_width, scene.frame_height);
      if (!profile || source.target != VisualExtent{scene.frame_width, scene.frame_height} ||
          !std::ranges::equal(scene.categories, profile->classes, {},
                              &data::catalog::ClassName::value))
        throw std::invalid_argument("Reviewed image or classes no longer match the learning crop");
    }
    const data::SampleGeometry geometry({scene.frame_width, scene.frame_height}, source.target,
                                        source.resize);
    live::LiveSampleBudget::RequirePreparation(
        raster::TrainingSampleImage::WorkspaceBytes(geometry),
        "Reviewed CUDA preparation exceeds capacity");
    constexpr auto reason = "Reviewed encoding exceeds capacity";
    live::LiveSampleBudget budget;
    budget.Image(source.target.width, source.target.height, reason);
    budget.Records(meaning.candidates.size(), reason);
    budget.Charge(scene.objects.size(), 4096, reason);
    budget.Classes(scene.categories.size(), reason);
    for (const auto& schema : scene.keypoint_schemas)
      budget.Schema(schema.names.size(), schema.skeleton.size(), reason);
    data::catalog::OrderedClassCatalog catalog_record{scene.categories};
    if (!scene.keypoint_schemas.empty()) {
      catalog_record.keypoints = scene.keypoint_schemas;
      catalog_record.keypoints->resize(scene.categories.size());
    }
    const data::catalog::ClassCatalog catalog(catalog_record);
    data::directory::validate_catalog(catalog);
    std::span<const std::uint8_t> rgb;
    {
      auto pixels = revision.pixels.Borrow();
      if (!pixels.valid())
        throw std::runtime_error("Reviewed source pixels expired");
      auto placed = pixels.plane(0).context();
      if (!image || context != placed) {
        image.reset();
        image = std::make_unique<raster::TrainingSampleImage>(placed);
        context = placed;
      }
      try {
        rgb = image->Prepare(raster::AssistImage::FromCompletedClean(std::move(pixels)), geometry)
                  .rgb;
      } catch (...) {
        image.reset();
        throw;
      }
    }
    revision.pixels = {};
    std::vector<json> labels;
    auto associations = json::array();
    std::vector<contracts::AnnotationMaskRun> contour;
    std::vector<data::RLEPair> support;
    for (std::size_t i = 0; i < scene.objects.size(); ++i) {
      const auto& object = scene.objects[i];
      if (!object.enabled)
        continue;
      const auto rows = effective_mask_rows(object, geometry.source, contour);
      std::vector<data::RLEPair> projected;
      std::optional<std::span<const data::RLEPair>> mask;
      if (rows) {
        support.clear();
        support.reserve(rows->size());
        for (const auto row : *rows)
          support.push_back(linear_mask_run(row, geometry.source.width));
        projected = geometry.ProjectMask(support);
        budget.MaskRuns(projected.size(), reason);
        mask = projected;
      }
      const auto& schema = catalog.keypoints(object.category);
      budget.Charge(schema.names.size(), 256, reason);
      std::vector<data::catalog::KeypointAnnotation> joints(schema.names.size());
      for (const auto& node : object.skeleton_nodes) {
        const auto found = std::ranges::find(schema.names, node.key);
        if (found == schema.names.end())
          throw std::invalid_argument("Reviewed joint does not belong to its class schema");
        joints[found - schema.names.begin()] = {node.point.x, node.point.y, node.visibility};
      }
      const auto& box = object.box;
      auto shape = geometry.Project({box.first.x, box.first.y, box.second.x, box.second.y}, mask,
                                    joints, schema.names.size());
      if (!shape)
        throw std::invalid_argument("Object " + std::to_string(i + 1) +
                                    " requires a positive box or trainable mask");
      labels.push_back(data::directory::object(catalog.names()[object.category], *shape, mask));
      const auto& identity = revision.identities->at(i);
      associations.push_back(
          {{"line", labels.size()},
           {"object", identity.object},
           {"manual", !identity.candidate || identity.candidate->authored_layer.has_value()},
           {"candidate", identity.candidate ? record(*identity.candidate) : json(nullptr)}});
    }
    auto candidates = [&] {
      auto facts = json::array();
      for (const auto& item : meaning.candidates)
        facts.push_back(record(item));
      return facts;
    }();
    if (const auto& matched = meaning.matched_source) {
      const auto read = data::read_compiled_image_geometry(source.bin);
      if (!read || read->identity != matched->identity)
        throw std::runtime_error("Reviewed compiled source was removed or replaced");
      if (!matched->matches(read->geometry.extent, read->geometry.resize))
        throw std::runtime_error("Reviewed compiled image geometry changed");
    }
    json segment{{"source", record(source)},
                 {"review_revision", receipt.revision},
                 {"segment", receipt.sample.segment}};
    if (meaning.provenance)
      live::sample_json::write_routes(segment, *meaning.provenance);
    if (meaning.artifact)
      live::sample_json::write_digests(segment, *meaning.artifact, "artifact_sha256");
    auto writer =
        std::make_unique<data::directory::DirectoryWriter>(source.destination, catalog, segment);
    receipt.sample.path = writer->root().string();
    const json provenance{{"origin", record(live::LiveSampleOrigin::Reviewed)},
                          {"ordinal", receipt.sample.ordinal},
                          {"document_epoch", receipt.epoch},
                          {"document_revision", receipt.revision},
                          {"source", record(source)},
                          {"candidates", std::move(candidates)},
                          {"objects", std::move(associations)}};
    const auto policy = [&] {
      return live::sample_json::policy(source.policy_revision, meaning.inherited_confidence,
                                       meaning.policy);
    };
    try {
      writer->Write(receipt.sample.ordinal, source.target.width, source.target.height, rgb, labels,
                    provenance, source.policy_revision, policy);
    } catch (const data::directory::DirectoryPublicationUncertain&) {
      uncertain = std::move(writer);
      throw;
    }
  }

  /// Receives the final receipt after the worker releases its busy flag.
  Result sink;
  /// Protects admission and shutdown state shared with the writer thread.
  std::mutex mutex;
  /// Wakes the writer on submission or shutdown.
  std::condition_variable available;
  /// Owns the admitted job until the worker takes it.
  std::optional<Job> job;
  /// Blocks further admission while a receipt is being processed.
  bool busy{};
  /// Prevents new submissions while the writer drains and exits.
  bool stopping{};
  /// Identifies the GPU placement of the cached image workspace.
  std::optional<gpu::DeviceContext> context;
  /// Keeps prepared RGB pinned until directory encoding completes.
  std::unique_ptr<raster::TrainingSampleImage> image;
  /// Retains the original directory writer for checking unresolved publication bounds.
  std::unique_ptr<data::directory::DirectoryWriter> uncertain;
  /// Owns the thread sharing GPU preparation and CPU encoding duties.
  std::jthread worker;
};

AnnotationTrainingWriter::AnnotationTrainingWriter(Result result)
    : impl_(std::make_unique<Impl>(std::move(result))) {
}

AnnotationTrainingWriter::~AnnotationTrainingWriter() {
  Shutdown();
}

void AnnotationTrainingWriter::Write(AnnotationTrainingSave receipt, Revision revision) {
  impl_->Submit({std::move(receipt), std::move(revision)});
}

void AnnotationTrainingWriter::Confirm(AnnotationTrainingSave receipt) {
  impl_->Submit({std::move(receipt), {}});
}

void AnnotationTrainingWriter::Shutdown() noexcept {
  impl_->Shutdown();
}
}  // namespace mmltk::controller::subsystems::annotation
