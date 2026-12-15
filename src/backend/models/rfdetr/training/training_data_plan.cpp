#include "detail/training_data_plan.h"
#include "src/backend/data/loading/dataset_index_schedule.h"
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/pch_std.h"
#include "src/backend/models/rfdetr/augmentation/annotation_support.h"
#include "src/backend/models/rfdetr/augmentation/gpu_augmentation_donor_index.h"
#include "src/common/concurrency/worker_pool.h"
namespace mmltk::backend::models::rfdetr {
namespace {
mmltk::backend::data::ImageAnnotations donor_instance(const mmltk::backend::data::DatasetLoader& loader, const TrainingDonorDescriptor& descriptor) {
 if (!loader.eligible(descriptor.image_index)) throw std::invalid_argument("logical donor image is outside dataset");
 const auto entry = loader.annotations(descriptor.image_index);
 if (descriptor.annotation_index >= entry.labels.size()) throw std::invalid_argument("logical donor annotation is outside image");
 const auto& instance = entry.labels[descriptor.annotation_index];
 if (instance.is_crowd()) throw std::invalid_argument("crowd annotation cannot enter logical donor history");
 return entry;
}
std::vector<TrainingImageClasses> image_classes(const mmltk::backend::data::DatasetLoader& loader, mmltk::common::concurrency::WorkerPool* workers) {
 std::vector<TrainingImageClasses> images(loader.compiled_source()->slot_count());
 const auto collect = [&](std::size_t begin, std::size_t end) {
  for (auto image = begin; image != end; ++image) {
   auto& membership = images[image];
   membership.eligible = loader.eligible(static_cast<std::uint32_t>(image));
   if (!membership.eligible) continue;
   const auto row=loader.annotations(static_cast<std::uint32_t>(image));
   const auto labels = row.labels;
   membership.classes.reserve(labels.size());
   for (const auto& instance : labels)
    if (!instance.is_crowd()) membership.classes.push_back(instance.class_id);
  }
 };
 if (workers)
  workers->parallel_for<std::size_t>(0, images.size(), -1, collect);
 else
  collect(0, images.size());
 return images;
}
}  // namespace
TrainingDataPlan::TrainingDataPlan(const mmltk::backend::data::DatasetLoader& loader, const TrainRequest& request, mmltk::common::concurrency::WorkerPool* workers)
    : TrainingDataPlan(image_classes(loader, workers), loader.num_classes(), request) {}
TrainingDataPlan::TrainingDataPlan(std::vector<TrainingImageClasses> images, std::uint32_t classes, const TrainRequest& request)
    : membership_(std::move(images)), policy_(request.data_policy), batch_(request.batch_size), contributions_(derive_execution_facts(request, 0).microbatches_per_attempt) {
 if (classes > mmltk::backend::data::MAX_CLASSES) throw std::invalid_argument("training class catalog exceeds compiled format");
 support_.resize(classes);
 if (membership_.empty() || membership_.size() > std::numeric_limits<std::uint32_t>::max()) throw std::invalid_argument("training image membership is empty or too large");
 for (auto& image : membership_) {
  if (!image.eligible) continue;
  ++image_count_;
  std::ranges::sort(image.classes);
  image.classes.erase(std::unique(image.classes.begin(), image.classes.end()), image.classes.end());
  for (auto cls : image.classes) {
   if (cls >= classes) throw std::invalid_argument("training class is outside catalog");
   ++support_[cls];
  }
 }
 if (request.lane_configuration.mode == TrainLaneMode::SharedGradients)
  shards_.push_back({0, static_cast<std::uint64_t>(request.seed), {}, std::vector<std::uint64_t>(classes)});
 else
  for (const auto& model : request.lane_configuration.models) shards_.push_back({model.model_id, model.seed, {}, std::vector<std::uint64_t>(classes)});
 std::ranges::sort(shards_, {}, &TrainingShard::model_id);
 std::vector<std::uint32_t> order;
 order.reserve(image_count_);
 for (std::uint32_t slot = 0; slot < membership_.size(); ++slot)
  if (membership_[slot].eligible) order.push_back(slot);
 if (!image_count_) throw std::invalid_argument("training image membership has no eligible images");
 std::vector<std::uint64_t> rarity;
 if (policy_.balancing != TrainBalancing::Off) {
  rarity.resize(membership_.size(), std::numeric_limits<std::uint64_t>::max());
  for (std::size_t image = 0; image < membership_.size(); ++image)
   for (auto cls : membership_[image].classes) rarity[image] = std::min(rarity[image], support_[cls]);
 }
 std::mt19937_64 rng(static_cast<std::uint64_t>(request.seed));
 std::shuffle(order.begin(), order.end(), rng);
 if (policy_.balancing != TrainBalancing::Off) std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return rarity[a] < rarity[b]; });
 const auto capacity = [&](std::size_t shard) { return image_count_ / shards_.size() + (shard < image_count_ % shards_.size()); };
 for (auto image : order) {
  std::size_t chosen = shards_.size();
  double best = std::numeric_limits<double>::infinity();
  for (std::size_t shard = 0; shard < shards_.size(); ++shard) {
   if (shards_[shard].images.size() == capacity(shard)) continue;
   double score = static_cast<double>(shards_[shard].images.size()) / static_cast<double>(capacity(shard));
   if (policy_.balancing != TrainBalancing::Off)
    for (auto cls : membership_[image].classes) score += static_cast<double>(shards_[shard].unique_support[cls]) / static_cast<double>(support_[cls]);
   if (score < best) {
    chosen = shard;
    best = score;
   }
  }
  if (chosen == shards_.size()) throw std::logic_error("training shard capacity exhausted");
  auto& shard = shards_[chosen];
  shard.images.push_back(image);
  for (auto cls : membership_[image].classes) ++shard.unique_support[cls];
 }
 for (auto& shard : shards_)
  for (std::uint32_t cls = 0; cls < classes; ++cls)
   if (!shard.unique_support[cls]) shard.missing_classes.push_back(cls);
 hash_ = training_stochastic_key(request.seed, batch_, contributions_, static_cast<std::uint64_t>(policy_.balancing));
 hash_ = training_stochastic_key(
  hash_, std::bit_cast<std::uint64_t>(policy_.rare_threshold), std::bit_cast<std::uint64_t>(policy_.maximum_repeat_factor), std::bit_cast<std::uint64_t>(policy_.maximum_draw_multiplier));
 for (const auto& shard : shards_) {
  hash_ = training_stochastic_key(hash_, shard.model_id, shard.seed, shard.images.size());
  for (auto image : shard.images) {
   hash_ = training_stochastic_key(hash_, image, membership_[image].classes.size(), 0);
   for (auto cls : membership_[image].classes) hash_ = training_stochastic_key(hash_, cls, 0, 0);
  }
 }
}
std::shared_ptr<const TrainingEpochDraws> TrainingDataPlan::epoch(std::size_t model, std::uint64_t epoch_number) const {
 const auto& shard = shards_.at(model);
 auto schedule = std::make_shared<mmltk::backend::data::DatasetIndexSchedule>();
 auto& draws = schedule->image_indices;
 draws = shard.images;
 const auto seed = training_stochastic_key(shard.seed, shard.model_id, epoch_number, 0);
 std::mt19937_64 rng(seed);
 if (policy_.balancing == TrainBalancing::RareRepeatsStratified) {
  const auto maximum_value = std::floor(policy_.maximum_draw_multiplier * static_cast<double>(shard.images.size()));
  if (!std::isfinite(maximum_value) || maximum_value < static_cast<double>(draws.size()) || maximum_value >= static_cast<double>(std::numeric_limits<std::size_t>::max()))
   throw std::overflow_error("training repeated draw capacity is invalid");
  const auto capacity = static_cast<std::size_t>(maximum_value) - draws.size();
  std::vector<std::uint32_t> extras;
  std::uint64_t proposed = 0;
  if (capacity)
   for (auto image : shard.images) {
    double repeat = 1;
    for (auto cls : membership_[image].classes) repeat = std::max(repeat, std::sqrt(policy_.rare_threshold * static_cast<double>(image_count_) / static_cast<double>(support_[cls])));
    repeat = std::min(repeat, policy_.maximum_repeat_factor);
    const auto whole = static_cast<std::size_t>(repeat);
    const auto key = training_stochastic_key(seed, shard.model_id, epoch_number, image, 1);
    const auto fractional = static_cast<double>(key >> 11) * 0x1.0p-53;
    const auto count = whole - 1 + (fractional < repeat - static_cast<double>(whole));
    if (proposed > std::numeric_limits<std::uint64_t>::max() - count) throw std::overflow_error("training repeated draws overflow");
    // Reservoir thinning retains a uniform seeded subset without materializing
    // rejected candidates. Base occurrences never enter the reservoir.
    for (std::size_t extra = 0; extra < count; ++extra) {
     ++proposed;
     if (extras.size() < capacity) {
      if (extras.size() == extras.capacity()) extras.reserve(extras.size() + std::min(capacity - extras.size(), std::max<std::size_t>(1, extras.size())));
      extras.push_back(image);
     } else {
      const auto selected = std::uniform_int_distribution<std::uint64_t>(0, proposed - 1)(rng);
      if (selected < capacity) extras[selected] = image;
     }
    }
   }
  std::shuffle(extras.begin(), extras.end(), rng);
  draws.insert(draws.end(), extras.begin(), extras.end());
 }
 std::shuffle(draws.begin(), draws.end(), rng);
 const auto window = checked_training_product(batch_, contributions_);
 const auto usable = draws.size() / window * window;
 if (!usable) throw std::invalid_argument("training model has zero complete global accumulation windows");
 TrainingEpochDraws result{shard.model_id, epoch_number, schedule, std::vector<std::uint64_t>(support_.size()), draws.size() - usable, usable / batch_, usable / window};
 draws.resize(usable);
 schedule->draw_keys.reserve(usable);
 schedule->microbatch_keys.reserve(result.microbatches);
 for (std::size_t microbatch = 0; microbatch < result.microbatches; ++microbatch)
  schedule->microbatch_keys.push_back(training_stochastic_key(shard.seed, shard.model_id, epoch_number, microbatch, 0x4d42));
 for (std::size_t occurrence = 0; occurrence < draws.size(); ++occurrence) {
  for (auto cls : membership_[draws[occurrence]].classes) ++result.repeated_exposure[cls];
  schedule->draw_keys.push_back(training_stochastic_key(shard.seed, shard.model_id, epoch_number, occurrence, draws[occurrence]));
 }
 return std::make_shared<const TrainingEpochDraws>(std::move(result));
}
TrainingRankSlice TrainingDataPlan::rank_slice(std::uint32_t rank, std::uint32_t world) const { return training_rank_slice(batch_, rank, world); }
std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> TrainingDataPlan::rank_schedule(const TrainingEpochDraws& global, std::uint32_t rank, std::uint32_t world) const {
 return rank_schedule(global, rank_slice(rank, world));
}
std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> TrainingDataPlan::rank_schedule(const TrainingEpochDraws& global, TrainingRankSlice slice) const {
 const auto [begin,count]=slice;
 if (begin>batch_ || count>batch_-begin) throw std::invalid_argument("worker batch crosses global draw");
 if (begin == 0 && count == batch_) return global.schedule;
 auto local = std::make_shared<mmltk::backend::data::DatasetIndexSchedule>();
 if (!count) return local;
 local->microbatch_keys = global.schedule->microbatch_keys;
 const auto local_size = checked_training_product(global.microbatches, count);
 local->image_indices.reserve(local_size);
 local->draw_keys.reserve(local_size);
 for (std::size_t batch = 0; batch < global.microbatches; ++batch) {
  const auto draw = global.schedule->draw_range(batch, batch_, begin, count);
  if (!draw) throw std::invalid_argument("training rank draw differs from its global batch");
  local->image_indices.append_range(draw->local.image_indices);
  local->draw_keys.append_range(draw->local.draw_keys);
 }
 return local;
}
TrainingDonorHistory::TrainingDonorHistory(std::size_t streams, std::size_t batch) : batch_(batch) {
 const auto capacity = checked_training_product(streams, batch);
 if (!streams || !batch || capacity > kMaximumTrainingDonorSlots) throw std::invalid_argument("logical donor history capacity is invalid");
 slots_.resize(capacity);
 planned_.resize(batch);
 replacements_.resize(batch);
 metadata_.resize(batch);
}
TrainingDonorSource resolve_training_donor(const mmltk::backend::data::DatasetLoader& loader, const TrainingDonorDescriptor& descriptor) {
 TrainingDonorSource result;
 if (!descriptor.valid) return result;
 const auto annotations=donor_instance(loader,descriptor);
 const auto& instance=annotations.labels[descriptor.annotation_index];
 result.custody=annotations.custody;
 result.support = annotations.instance_rle(instance);
 result.joints = annotations.instance_joints(descriptor.annotation_index);
 const auto source_box = augmentation_instance_box(instance, loader.image_width(), loader.image_height());
 result.metadata = {
  instance.class_id, descriptor.image_index, augmentation_box_area(source_box) * static_cast<float>(loader.image_width()) * static_cast<float>(loader.image_height()), source_box, instance.has_mask(),
  (static_cast<std::uint64_t>(descriptor.image_index) << 32) | descriptor.annotation_index
 };
 if (instance.has_mask()) {
  result.metadata.area = 0;
  for (const auto& run : result.support) result.metadata.area += static_cast<float>(run.length);
 }
 return result;
}
std::span<const TrainingDonorDescriptor> TrainingDonorHistory::plan(std::size_t stream, std::span<const std::uint64_t> keys, std::span<const std::uint32_t> images) {
 discard();
 if (stream >= slots_.size() / batch_ || keys.size() != batch_ || images.size() != batch_) throw std::invalid_argument("logical donor plan shape differs");
 for (std::size_t slot = 0; slot < batch_; ++slot) {
  const auto& descriptor = slots_[stream * batch_ + slot];
  metadata_[slot].label = descriptor.valid ? 0 : -1;
  metadata_[slot].dataset_index = descriptor.image_index;
 }
 index_.rebuild(metadata_);
 std::fill(planned_.begin(), planned_.end(), TrainingDonorDescriptor{});
 for (std::size_t image = 0; image < batch_; ++image) {
  const auto chosen = index_.select_for_image(keys[image], images[image]);
  if (chosen >= 0) planned_[image] = slots_[stream * batch_ + chosen];
 }
 return planned_;
}
std::span<const TrainingDonorDescriptor> TrainingDonorHistory::prepare(
 const mmltk::backend::data::DatasetLoader& loader, std::size_t stream, std::span<const std::uint64_t> keys, std::span<const std::uint32_t> images, const GpuAugmentationConfig& config) {
 auto donors = plan(stream, keys, images);
 std::fill(replacements_.begin(), replacements_.end(), TrainingDonorDescriptor{});
 if (!config.enabled || config.copy_paste_probability <= 0) {
  prepared_stream_ = stream;
  return donors;
 }
 for (std::size_t image = 0; image < batch_; ++image) {
  if (!loader.eligible(images[image])) throw std::invalid_argument("logical donor source image is outside dataset");
  const auto donor = resolve_training_donor(loader, donors[image]);
  auto plan = plan_augmentation_image(config, keys[image], images[image], &donor.metadata, image);
  plan.paste_support = donor.support.data();
  plan.paste_support_count = donor.support.size();
  const auto entry = loader.annotations(images[image]);
  std::int64_t candidates = 0;
  for (std::uint32_t ordinal = 0; ordinal < entry.labels.size(); ++ordinal) {
   const auto& instance = entry.labels[ordinal];
   if (instance.is_crowd()) continue;
   const auto support = entry.instance_rle(instance);
   if (!augmentation_instance_visible(instance, loader.image_width(), loader.image_height(), &plan, support)) continue;
   if (augmentation_reservoir_select(plan.cache_choice, ++candidates, ordinal)) replacements_[image] = {images[image], ordinal, true};
  }
 }
 prepared_stream_ = stream;
 return donors;
}
std::span<const TrainingDonorDescriptor> TrainingDonorHistory::prepare_draw(const mmltk::backend::data::DatasetLoader& loader, const mmltk::backend::data::DatasetIndexSchedule& schedule,
 TrainingRankSlice slice, std::uint64_t microbatch, const GpuAugmentationConfig& augmentation) {
 const auto draw = schedule.draw_range(microbatch, batch_, slice.begin, slice.count);
 if (!draw) throw std::invalid_argument("logical donor draw differs from its global batch");
 const auto stream = microbatch % (slots_.size() / batch_);
 return prepare(loader, stream, draw->global.draw_keys, draw->global.image_indices, augmentation).subspan(slice.begin, slice.count);
}
void TrainingDonorHistory::commit() {
 if (!prepared_stream_) throw std::logic_error("logical donor commit requires a prepared draw");
 replace(*prepared_stream_, replacements_);
}
void TrainingDonorHistory::replace(std::size_t stream, std::span<const TrainingDonorDescriptor> replacements) {
 if (stream >= slots_.size() / batch_ || replacements.size() != batch_) throw std::invalid_argument("logical donor replacement shape differs");
 discard();
 for (std::size_t index = 0; index < batch_; ++index)
  if (replacements[index].valid) slots_[stream * batch_ + index] = replacements[index];
}
void TrainingDonorHistory::restore(const mmltk::backend::data::DatasetLoader& loader, std::span<const TrainingDonorDescriptor> saved) {
 if (saved.size() != slots_.size()) throw std::invalid_argument("saved logical donor inventory differs");
 for (const auto& descriptor : saved) {
  if (!descriptor.valid) continue;
  (void)donor_instance(loader, descriptor);
 }
 discard();
 std::copy(saved.begin(), saved.end(), slots_.begin());
}
}  // namespace mmltk::backend::models::rfdetr
