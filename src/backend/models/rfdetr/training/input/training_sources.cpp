#include "detail/training_sources.h"
#include "distributed/detail/training_distributed.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_object_manifest.h"
#include "backend/data/compiled/compiled_tensor_format.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr {
TrainingSourceAdmission::Proof::Proof(std::filesystem::path path) : path_(std::move(path)) {
}

void TrainingSourceAdmission::Proof::require_unchanged() const {
  if (legacy_)
    legacy_->require_unchanged();
  else
    snapshot_.RequireUnchanged(path_);
  if (dataset_ && dataset_->pixel_object())
    dataset_->pixel_object()->require_unchanged();
}

TrainingSourceAdmission::TrainingSourceAdmission(const TrainRequest& options,
                                                 const DistributedContext& distributed) {
  // All ranks agree on the same file generations before creating loaders. The
  // training split comes first and determines access for any aliases.
  data::CompiledSources sources;
  const std::array inputs{
    std::pair{"train", options.train_compiled_path},
    std::pair{"validation", options.val_compiled_path},
    std::pair{"test", options.test_compiled_path},
    std::pair{"class-layout",
              options.resume_path.empty() ? options.class_layout_path : std::filesystem::path{}},
    std::pair{"initial-state",
              options.resume_path.empty() ? options.weights_path : options.resume_path},
    std::pair{"encoder",
              options.from_scratch ? options.encoder_weights_path : std::filesystem::path{}}};
  files_.reserve(inputs.size());
  for (const auto& [role, path] : inputs) {
    if (path.empty())
      continue;
    auto& file = files_.emplace_back(Proof(std::filesystem::absolute(path)));
    if (path == options.train_compiled_path || path == options.val_compiled_path ||
        path == options.test_compiled_path) {
      auto selected = sources.select(file.path_);
      file.snapshot_ = selected.snapshot();
      if (const auto& object = selected.object()) {
        const auto existing = std::ranges::find_if(files_, [&](const Proof& other) {
          return other.dataset_ && other.dataset_->object() && other.snapshot_ == file.snapshot_ &&
                 other.dataset_->object()->split() == object->split();
        });
        file.dataset_ = existing != files_.end()
                            ? existing->dataset_
                            : std::make_shared<const data::CompiledDataset>(
                                  data::CompiledDataset::open(std::move(selected)));
      } else {
        // Keep the selected descriptor until a loader can copy its index.
        // An evaluation-only rank may need just the header.
        file.legacy_.emplace(std::move(selected));
      }
      file.require_unchanged();
    } else
      file.snapshot_ = common::io::FileSnapshot::Read(file.path_);
    std::ostringstream signature;
    [&]<class Snapshot>(const Snapshot& value) {
      template for (constexpr auto field :
                    std::define_static_array(std::meta::nonstatic_data_members_of(
                        ^^Snapshot, std::meta::access_context::current()))) signature
          << value.[:field:]
          << ':';
    }(file.snapshot_);
    if (file.dataset_) {
      const auto& object = *file.dataset_->object();
      signature << common::io::sha256_hex(object.manifest().control.checksum) << ':'
                << data::tensor::split_name(object.split());
    }
    agree_training_text(distributed, role, signature.str());
  }
  sources.require_unchanged();
  if (files_.empty() ||
      files_.front().path_ != std::filesystem::absolute(options.train_compiled_path))
    throw std::logic_error("training source lacks admitted file metadata");
}

TrainingSourceAdmission::Proof TrainingSourceAdmission::calibration() const {
  // Deployment retains the tensor generation or legacy pathname proof. The
  // legacy descriptor stays with the training loader for index admission.
  const auto& training = files_.front();
  Proof proof(training.path_);
  proof.snapshot_ = training.snapshot_;
  proof.dataset_ = training.dataset_;
  return proof;
}

std::size_t TrainingSourceAdmission::position(const std::filesystem::path& path,
                                              const char* missing) const {
  const auto file = std::ranges::find(files_, path, &Proof::path_);
  if (file == files_.end())
    throw std::logic_error(missing);
  return static_cast<std::size_t>(file - files_.begin());
}

std::shared_ptr<const data::CompiledDataset> TrainingSourceAdmission::open(
    const std::filesystem::path& path, common::concurrency::WorkerPool& readers) {
  auto& file = files_[position(path)];
  if (!file.dataset_) {
    // Hard links and different spellings share one mapping. Evaluation aliases
    // of the training file keep its random access pattern.
    const auto shared = std::ranges::find_if(files_, [&](const Proof& other) {
      return other.dataset_ && !other.dataset_->object() && other.snapshot_ == file.snapshot_;
    });
    /// Names the compiled dataset type used to choose random access for training aliases and
    /// sequential access for other legacy inputs.
    using Dataset = data::CompiledDataset;
    const auto access = file.snapshot_ == files_.front().snapshot_
                            ? Dataset::AccessPattern::Random
                            : Dataset::AccessPattern::Sequential;
    file.require_unchanged();
    file.dataset_ = shared != files_.end()
                        ? shared->dataset_
                        : std::make_shared<const Dataset>(Dataset::open(
                              std::move(file.legacy_.value()), access, {.workers = &readers}));
    file.legacy_.reset();
    file.require_unchanged();
  }
  return file.dataset_;
}

data::CompiledDatasetInfo TrainingSourceAdmission::inspect(
    const std::filesystem::path& path) const {
  const auto& file = files_[position(std::filesystem::absolute(path),
                                     "dataset inspection requires an admitted path")];
  file.require_unchanged();
  if (!file.dataset_) {
    auto info = file.legacy_.value().inspect();
    info.path = path;
    return info;
  }
  return {path, file.dataset_->header(), file.dataset_->class_catalog()};
}

const common::io::FileSnapshot& TrainingSourceAdmission::snapshot(
    const std::filesystem::path& path) const {
  return files_[position(path)].snapshot_;
}

void TrainingSourceAdmission::require_unchanged() const {
  for (const auto& file : files_)
    file.require_unchanged();
}
}  // namespace mmltk::backend::models::rfdetr
