#include "backend/models/rfdetr/contract/cli.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/core/model_tensors.h"
#include "checkpoint.h"
#include "detail/training_snapshot.h"
#include "detail/checkpoint_private.h"
#include "backend/ml/torch/archive.h"
#include <optional>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <utility>
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
/// Uses reusable CUDA readback buffers for the frozen publication inventory.
namespace torch_cuda = mmltk::backend::ml::cuda;

std::vector<NormalizedModelStateEntry> collect_module_state(const NativeRfDetrModel& model) {
  return model_tensors(model).collect_detached<NormalizedModelStateEntry>();
}

ModelStateLoadSummary load_training_model_weights(NativeRfDetrModel& model,
                                                  const DecodedNativeModelState& checkpoint,
                                                  const TrainingSupervisionRoute route) {
  const ResolvedClassLayout source_layout(checkpoint.metadata.class_layout);
  const auto* preset = find_preset_catalog_entry(checkpoint.metadata.preset_name);
  if (!preset)
    preset = find_preset_catalog_entry(model.config().preset_name);
  const auto source_queries = checkpoint.metadata.num_queries > 0 ? checkpoint.metadata.num_queries
                              : preset                            ? preset->query_count
                                                                  : 0;
  std::optional<FreshTransferQueryRetention> query_retention;
  if (!route_is_active(route))
    query_retention = FreshTransferQueryRetention{
      {preset ? preset->group_count : 0, source_queries}, checkpoint.metadata.num_queries > 0};
  auto candidate = model.stage_normalized_state(
      checkpoint.entries(), detail::NormalizedModelStateAdmission::FreshTransfer, &source_layout,
      query_retention);
  auto summary = candidate.summary;
  model.commit_normalized_state(std::move(candidate));
  return summary;
}

/// Pairs detached shadow handles with parameter names in order and rejects count changes.
void collect_ema_state(std::vector<NormalizedModelStateEntry>& state,
                       const std::vector<std::string>& param_names, const ModelEma& ema) {
  const auto& shadows = ema.shadow_params();
  if (shadows.size() != param_names.size())
    throw std::runtime_error("RF-DETR EMA parameter count changed unexpectedly");
  state.resize(param_names.size());
  for (std::size_t index = 0; index < param_names.size(); ++index) {
    state[index].name = param_names[index];
    state[index].tensor = shadows[index].detach();
  }
}

/// Updates continuation facts and publishes complete model, optimizer and optional EMA state from
/// frozen readback slots.
void save_resume_checkpoint(const std::filesystem::path& checkpoint_path,
                            const NativeCheckpointMetadata& metadata,
                            const NativeOptimizer& optimizer, const GradScaler& grad_scaler,
                            const TrainRequest& options, int epoch, int64_t ema_completed_updates,
                            const std::vector<NormalizedModelStateEntry>& model_state,
                            const std::vector<NormalizedModelStateEntry>& ema_state,
                            std::string_view attempt_id,
                            const std::filesystem::path& original_descriptor,
                            const std::filesystem::path& publication_descriptor,
                            torch_cuda::TensorReadbackBuffers& readback,
                            detail::TrainingContinuationValues& continuation) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_train_save_resume_total{
    "rfdetr.train.save.resume.total"};
  std::filesystem::create_directories(checkpoint_path.parent_path());
  torch::serialize::OutputArchive archive;
  detail::write_native_checkpoint_metadata(archive, metadata);
  continuation.epoch = epoch;
  continuation.grad_scaler_scale = static_cast<double>(grad_scaler.current_scale());
  continuation.grad_scaler_growth_tracker = grad_scaler.growth_tracker();
  continuation.ema_completed_updates = ema_completed_updates;
  continuation.training_attempt_id = std::string(attempt_id);
  continuation.training_original_descriptor = original_descriptor.string();
  detail::write_training_continuation(archive, options, continuation);
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_train_save_resume_write_state{
      "rfdetr.train.save.resume.write_state"};
    detail::write_state_archive(archive, "state", model_state, detail::StateInventory::Complete,
                                readback, 0);
  }
  torch::serialize::OutputArchive optimizer_archive;
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_train_save_resume_optimizer_state{
      "rfdetr.train.save.resume.optimizer_state"};
    optimizer.save(optimizer_archive, readback, model_state.size() + ema_state.size());
  }
  archive.write("optimizer", optimizer_archive);
  if (options.use_ema) {
    {
      mmltk::common::logging::ScopedProfile profile_rfdetr_train_save_resume_ema_write_state{
        "rfdetr.train.save.resume.ema_write_state"};
      detail::write_state_archive(archive, "ema_state", ema_state, detail::StateInventory::Complete,
                                  readback, model_state.size());
    }
  }
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_train_save_resume_archive_save_to{
      "rfdetr.train.save.resume.archive_save_to"};
    detail::publish_native_checkpoint_archive(archive, readback, checkpoint_path,
                                              publication_descriptor);
  }
}

ResumeState load_resume_checkpoint_state(const std::filesystem::path& checkpoint_path,
                                         const DecodedNativeModelState& admitted,
                                         const detail::TrainingContinuation& continuation,
                                         NativeOptimizer& optimizer,
                                         const std::vector<std::string>& parameter_names,
                                         const std::vector<torch::Tensor>& parameters,
                                         std::span<const std::uint8_t> active) {
  auto* retained = admitted.admitted_archive();
  if (!retained || !admitted.class_artifact)
    throw std::invalid_argument("full resume requires an admitted current native archive");
  admitted.class_artifact->RequireUnchanged();
  auto& archive = *retained;
  if (continuation.configuration.recipe.optimizer != optimizer.kind())
    throw std::runtime_error(
        "native RF-DETR resume checkpoint optimizer_kind does not match current training options");
  if (parameter_names.size() != parameters.size())
    throw std::runtime_error("native RF-DETR active optimizer parameter inventory is inconsistent");
  ResumeState state;
  state.attempt_id = continuation.values.training_attempt_id;
  state.start_epoch = static_cast<int>(continuation.values.data.epoch);
  if (continuation.configuration.use_ema) {
    torch::serialize::InputArchive ema_archive;
    archive.read("ema_state", ema_archive);
    state.ema_cpu_shadow = detail::read_ema_shadow_archive(ema_archive, parameter_names);
    ModelEma::validate_cpu_shadow(parameters, *state.ema_cpu_shadow);
  }
  torch::serialize::InputArchive optimizer_archive;
  archive.read("optimizer", optimizer_archive);
  try {
    state.optimizer_candidate = optimizer.stage_load(optimizer_archive, active);
  } catch (const std::exception& error) {
    throw std::runtime_error("failed to load native RF-DETR optimizer state from " +
                             checkpoint_path.string() + ": " + error.what());
  }
  state.scaler_scale = static_cast<float>(continuation.values.grad_scaler_scale);
  state.scaler_growth_tracker = static_cast<int>(continuation.values.grad_scaler_growth_tracker);
  admitted.class_artifact->RequireUnchanged();
  return state;
}

TrainingSnapshotPublication::TrainingSnapshotPublication(
    TrainingSnapshotPublication&& other) noexcept
    : snapshot_(std::exchange(other.snapshot_, nullptr)) {
}

TrainingSnapshotPublication::~TrainingSnapshotPublication() noexcept {
  try {
    finish();
  } catch (...) {
  }
}

void TrainingSnapshotPublication::finish() {
  if (!snapshot_)
    return;
  snapshot_->release();
  snapshot_ = nullptr;
}

void TrainingSnapshot::require_inactive() const {
  if (active_)
    throw std::logic_error("training snapshot publication still active");
}

void TrainingSnapshot::require_active() const {
  if (!active_)
    throw std::logic_error("training snapshot publication is not active");
}

TrainingSnapshotPublication TrainingSnapshot::begin(
    std::span<const NormalizedModelStateEntry> ordinary, const std::vector<std::string>& names,
    const ModelEma* ema, std::span<const NormalizedModelStateEntry> calibrated_ema) {
  require_inactive();
  readback_.Begin();
  active_ = true;
  TrainingSnapshotPublication publication(*this);
  ordinary_.assign(ordinary.begin(), ordinary.end());
  if (!ema && !calibrated_ema.empty())
    throw std::invalid_argument("invalid calibrated EMA running buffer");
  if (ema) {
    collect_ema_state(ema_, names, *ema);
    std::unordered_map<std::string_view, std::size_t> indices;
    indices.reserve(ordinary_.size());
    for (std::size_t i = 0; i < ordinary_.size(); ++i)
      if (!indices.emplace(ordinary_[i].name, i).second)
        throw std::invalid_argument("duplicate ordinary checkpoint tensor");
    selected_slots_.resize(ordinary_.size());
    std::iota(selected_slots_.begin(), selected_slots_.end(), std::size_t{0});
    for (std::size_t i = 0; i < ema_.size(); ++i) {
      const auto found = indices.find(ema_[i].name);
      if (found == indices.end() || selected_slots_[found->second] != found->second)
        throw std::invalid_argument("invalid EMA shadow inventory");
      selected_slots_[found->second] = ordinary_.size() + i;
    }
    // Candidate buffers are outside the readback prefix. Optimizer slots
    // always start immediately after the parameter-only EMA continuation.
    calibrated_ema_.reserve(calibrated_ema.size());
    for (const auto& entry : calibrated_ema) {
      const auto found = indices.find(entry.name);
      if (found == indices.end() || selected_slots_[found->second] != found->second ||
          ordinary_[found->second].tensor.sizes() != entry.tensor.sizes() ||
          ordinary_[found->second].tensor.scalar_type() != entry.tensor.scalar_type())
        throw std::invalid_argument("invalid calibrated EMA running buffer");
      selected_slots_[found->second] = ordinary_.size() + ema_.size() + calibrated_ema_.size();
      calibrated_ema_.push_back(
          entry.tensor.detach().to(torch::kCPU, entry.tensor.scalar_type(), false, true));
    }
  } else {
    ema_.clear();
  }
  detail::reserve_state_archive(ordinary_, readback_, 0);
  detail::reserve_state_archive(ema_, readback_, ordinary_.size());
  // Stage the full ordinary and EMA inventories before temporary EMA selection
  // can overwrite any borrowed source. Later archives only borrow these slots.
  readback_.Freeze();
  return publication;
}

void TrainingSnapshot::save_weights(const std::filesystem::path& path,
                                    const NativeCheckpointMetadata& metadata, bool selected,
                                    const std::filesystem::path& descriptor) {
  require_active();
  if (selected && ema_.empty())
    throw std::logic_error("EMA snapshot was not admitted");
  // The archive borrows completed CPU slot views until save returns.
  const auto frozen = ordinary_.size() + ema_.size();
  DecodedNativeModelState checkpoint;
  checkpoint.metadata = metadata;
  std::vector<NormalizedModelStateEntry> entries;
  entries.reserve(ordinary_.size());
  for (std::size_t index = 0; index < ordinary_.size(); ++index) {
    const auto slot = selected ? selected_slots_[index] : index;
    entries.push_back({ordinary_[index].name,
                       slot < frozen ? readback_.Stage(slot) : calibrated_ema_[slot - frozen]});
  }
  readback_.Complete();
  checkpoint.replace_entries(std::move(entries));
  save_native_checkpoint(path, checkpoint, descriptor);
}

void TrainingSnapshot::save_resume(const std::filesystem::path& path,
                                   const NativeCheckpointMetadata& metadata,
                                   const NativeOptimizer& optimizer, const GradScaler& scaler,
                                   const TrainRequest& options, int epoch,
                                   int64_t ema_completed_updates, std::string_view attempt_id,
                                   const std::filesystem::path& original_descriptor,
                                   const std::filesystem::path& publication_descriptor,
                                   detail::TrainingContinuationValues& continuation) {
  require_active();
  if (options.use_ema != !ema_.empty())
    throw std::logic_error("Resume EMA differs from its frozen publication");
  if (optimizer_ && optimizer_ != &optimizer)
    throw std::logic_error("training snapshot optimizer changed during publication");
  if (!optimizer_) {
    optimizer.reserve_checkpoint(readback_, ordinary_.size() + ema_.size());
    readback_.Freeze();
    optimizer_ = &optimizer;
  }
  save_resume_checkpoint(path, metadata, optimizer, scaler, options, epoch, ema_completed_updates,
                         ordinary_, ema_, attempt_id, original_descriptor, publication_descriptor,
                         readback_, continuation);
}

void TrainingSnapshot::release() {
  readback_.Release();
  // Retain small name/inventory allocations, but no borrowed tensor source.
  for (auto& entry : ordinary_)
    entry.tensor = torch::Tensor{};
  for (auto& entry : ema_)
    entry.tensor = torch::Tensor{};
  calibrated_ema_.clear();
  optimizer_ = nullptr;
  active_ = false;
}
}  // namespace mmltk::backend::models::rfdetr
