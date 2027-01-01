#include "detail/training_data_plan.h"
#include "backend/data/loading/dataset_index_schedule.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/data/compiled/compiled_object_manifest.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "pch_std.h"
#include "backend/models/rfdetr/augmentation/annotation_support.h"
#include "backend/models/rfdetr/augmentation/augmentation_plan.h"
#include "backend/models/rfdetr/augmentation/gpu_augmentation_donor_index.h"
#include "common/concurrency/worker_pool.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// Resolves an eligible donor image and rejects missing annotations or crowd instances before
/// returning its annotation views.
mmltk::backend::data::ImageAnnotations donor_instance(
    const mmltk::backend::data::DatasetLoader& loader, const TrainingDonorDescriptor& descriptor) {
  if (!loader.eligible(descriptor.image_index))
    throw std::invalid_argument("logical donor image is outside dataset");
  const auto entry = loader.annotations(descriptor.image_index);
  if (descriptor.annotation_index >= entry.labels.size())
    throw std::invalid_argument("logical donor annotation is outside image");
  const auto& instance = entry.labels[descriptor.annotation_index];
  if (instance.is_crowd())
    throw std::invalid_argument("crowd annotation cannot enter logical donor history");
  return entry;
}

/// Collects per-slot eligibility, storage masks and non-crowd classes using optional parallel
/// workers.
std::vector<TrainingImageClasses> image_classes(const mmltk::backend::data::DatasetLoader& loader,
                                                mmltk::common::concurrency::WorkerPool* workers) {
  std::vector<TrainingImageClasses> images(loader.compiled_source()->slot_count());
  const auto collect = [&](std::size_t begin, std::size_t end) {
    for (auto image = begin; image != end; ++image) {
      auto& membership = images[image];
      membership.eligible = loader.eligible(static_cast<std::uint32_t>(image));
      if (!membership.eligible)
        continue;
      if (const auto& object = loader.compiled_source()->object()) {
        membership.required_shards = object->select(image).required_shards();
      }
      const auto row = loader.annotations(static_cast<std::uint32_t>(image));
      const auto labels = row.labels;
      membership.classes.reserve(labels.size());
      for (const auto& instance : labels)
        if (!instance.is_crowd())
          membership.classes.push_back(instance.class_id);
    }
  };
  if (workers)
    workers->parallel_for<std::size_t>(0, images.size(), -1, collect);
  else
    collect(0, images.size());
  return images;
}
}  // namespace

TrainingDataPlan::TrainingDataPlan(const mmltk::backend::data::DatasetLoader& loader,
                                   const TrainRequest& request,
                                   mmltk::common::concurrency::WorkerPool* workers,
                                   std::span<const std::uint64_t> rank_shards)
    : TrainingDataPlan(image_classes(loader, workers), loader.num_classes(), request, rank_shards) {
}

TrainingDataPlan::TrainingDataPlan(std::vector<TrainingImageClasses> images, std::uint32_t classes,
                                   const TrainRequest& request,
                                   std::span<const std::uint64_t> rank_shards)
    : membership_(std::move(images)),
      policy_(request.data_policy),
      batch_(request.batch_size),
      contributions_(derive_execution_facts(request, 0).microbatches_per_attempt),
      rank_shards_(rank_shards.begin(), rank_shards.end()),
      rank_caps_(request.rank_caps) {
  if (rank_shards_.size() > kMaximumTrainingDevices)
    throw std::invalid_argument("too many physical storage readers");
  if (classes > mmltk::backend::data::MAX_CLASSES)
    throw std::invalid_argument("training class catalog exceeds compiled format");
  support_.resize(classes);
  if (membership_.empty() || membership_.size() > std::numeric_limits<std::uint32_t>::max())
    throw std::invalid_argument("training image membership is empty or too large");
  for (auto& image : membership_) {
    if (!image.eligible)
      continue;
    for (const auto admitted : rank_shards_)
      constrained_ |= (image.required_shards & admitted) != image.required_shards;
    ++image_count_;
    std::ranges::sort(image.classes);
    image.classes.erase(std::unique(image.classes.begin(), image.classes.end()),
                        image.classes.end());
    for (auto cls : image.classes) {
      if (cls >= classes)
        throw std::invalid_argument("training class is outside catalog");
      ++support_[cls];
    }
  }
  if (request.lane_configuration.mode == TrainLaneMode::SharedGradients)
    shards_.push_back(
        {0, static_cast<std::uint64_t>(request.seed), {}, std::vector<std::uint64_t>(classes)});
  else
    for (const auto& model : request.lane_configuration.models)
      shards_.push_back({model.model_id, model.seed, {}, std::vector<std::uint64_t>(classes)});
  std::ranges::sort(shards_, {}, &TrainingShard::model_id);
  std::vector<std::uint32_t> order;
  order.reserve(image_count_);
  for (std::uint32_t slot = 0; slot < membership_.size(); ++slot)
    if (membership_[slot].eligible)
      order.push_back(slot);
  if (!image_count_)
    throw std::invalid_argument("training image membership has no eligible images");
  std::vector<std::uint64_t> rarity;
  if (policy_.balancing != TrainBalancing::Off) {
    rarity.resize(membership_.size(), std::numeric_limits<std::uint64_t>::max());
    for (std::size_t image = 0; image < membership_.size(); ++image)
      for (auto cls : membership_[image].classes)
        rarity[image] = std::min(rarity[image], support_[cls]);
  }
  std::mt19937_64 rng(static_cast<std::uint64_t>(request.seed));
  std::shuffle(order.begin(), order.end(), rng);
  if (policy_.balancing != TrainBalancing::Off)
    std::stable_sort(order.begin(), order.end(),
                     [&](auto a, auto b) { return rarity[a] < rarity[b]; });
  const auto capacity = [&](std::size_t shard) {
    return image_count_ / shards_.size() + (shard < image_count_ % shards_.size());
  };
  for (auto image : order) {
    std::size_t chosen = shards_.size();
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t shard = 0; shard < shards_.size(); ++shard) {
      if (shards_[shard].images.size() == capacity(shard))
        continue;
      double score =
          static_cast<double>(shards_[shard].images.size()) / static_cast<double>(capacity(shard));
      if (policy_.balancing != TrainBalancing::Off)
        for (auto cls : membership_[image].classes)
          score += static_cast<double>(shards_[shard].unique_support[cls]) /
                   static_cast<double>(support_[cls]);
      if (score < best) {
        chosen = shard;
        best = score;
      }
    }
    if (chosen == shards_.size())
      throw std::logic_error("training shard capacity exhausted");
    auto& shard = shards_[chosen];
    shard.images.push_back(image);
    for (auto cls : membership_[image].classes)
      ++shard.unique_support[cls];
  }
  for (auto& shard : shards_)
    for (std::uint32_t cls = 0; cls < classes; ++cls)
      if (!shard.unique_support[cls])
        shard.missing_classes.push_back(cls);
  hash_ = training_stochastic_key(request.seed, batch_, contributions_,
                                  static_cast<std::uint64_t>(policy_.balancing));
  hash_ = training_stochastic_key(hash_, std::bit_cast<std::uint64_t>(policy_.rare_threshold),
                                  std::bit_cast<std::uint64_t>(policy_.maximum_repeat_factor),
                                  std::bit_cast<std::uint64_t>(policy_.maximum_draw_multiplier));
  for (const auto& shard : shards_) {
    hash_ = training_stochastic_key(hash_, shard.model_id, shard.seed, shard.images.size());
    for (auto image : shard.images) {
      hash_ = training_stochastic_key(hash_, image, membership_[image].classes.size(), 0);
      for (auto cls : membership_[image].classes)
        hash_ = training_stochastic_key(hash_, cls, 0, 0);
    }
  }
}

std::shared_ptr<const TrainingEpochDraws> TrainingDataPlan::epoch(
    std::size_t model, std::uint64_t epoch_number) const {
  const auto& shard = shards_.at(model);
  auto schedule = std::make_shared<mmltk::backend::data::DatasetIndexSchedule>();
  auto& draws = schedule->image_indices;
  draws = shard.images;
  const auto seed = training_stochastic_key(shard.seed, shard.model_id, epoch_number, 0);
  std::mt19937_64 rng(seed);
  if (policy_.balancing == TrainBalancing::RareRepeatsStratified) {
    const auto maximum_value =
        std::floor(policy_.maximum_draw_multiplier * static_cast<double>(shard.images.size()));
    if (!std::isfinite(maximum_value) || maximum_value < static_cast<double>(draws.size()) ||
        maximum_value >= static_cast<double>(std::numeric_limits<std::size_t>::max()))
      throw std::overflow_error("training repeated draw capacity is invalid");
    const auto capacity = static_cast<std::size_t>(maximum_value) - draws.size();
    std::vector<std::uint32_t> extras;
    std::uint64_t proposed = 0;
    if (capacity)
      for (auto image : shard.images) {
        double repeat = 1;
        for (auto cls : membership_[image].classes)
          repeat = std::max(repeat,
                            std::sqrt(policy_.rare_threshold * static_cast<double>(image_count_) /
                                      static_cast<double>(support_[cls])));
        repeat = std::min(repeat, policy_.maximum_repeat_factor);
        const auto whole = static_cast<std::size_t>(repeat);
        const auto key = training_stochastic_key(seed, shard.model_id, epoch_number, image, 1);
        const auto fractional = static_cast<double>(key >> 11) * 0x1.0p-53;
        const auto count = whole - 1 + (fractional < repeat - static_cast<double>(whole));
        if (proposed > std::numeric_limits<std::uint64_t>::max() - count)
          throw std::overflow_error("training repeated draws overflow");
        // Reservoir thinning retains a uniform seeded subset without materializing
        // rejected candidates. Base occurrences never enter the reservoir.
        for (std::size_t extra = 0; extra < count; ++extra) {
          ++proposed;
          if (extras.size() < capacity) {
            if (extras.size() == extras.capacity())
              extras.reserve(extras.size() + std::min(capacity - extras.size(),
                                                      std::max<std::size_t>(1, extras.size())));
            extras.push_back(image);
          } else {
            const auto selected =
                std::uniform_int_distribution<std::uint64_t>(0, proposed - 1)(rng);
            if (selected < capacity)
              extras[selected] = image;
          }
        }
      }
    std::shuffle(extras.begin(), extras.end(), rng);
    draws.insert(draws.end(), extras.begin(), extras.end());
  }
  std::shuffle(draws.begin(), draws.end(), rng);
  const auto window = checked_training_product(batch_, contributions_);
  const auto usable = draws.size() / window * window;
  if (!usable)
    throw std::invalid_argument("training model has zero complete global accumulation windows");
  TrainingEpochDraws result{shard.model_id,
                            epoch_number,
                            schedule,
                            std::vector<std::uint64_t>(support_.size()),
                            draws.size() - usable,
                            usable / batch_,
                            usable / window};
  draws.resize(usable);
  schedule->draw_keys.reserve(usable);
  schedule->microbatch_keys.reserve(result.microbatches);
  for (std::size_t microbatch = 0; microbatch < result.microbatches; ++microbatch)
    schedule->microbatch_keys.push_back(
        training_stochastic_key(shard.seed, shard.model_id, epoch_number, microbatch, 0x4d42));
  for (std::size_t occurrence = 0; occurrence < draws.size(); ++occurrence) {
    for (auto cls : membership_[draws[occurrence]].classes)
      ++result.repeated_exposure[cls];
    schedule->draw_keys.push_back(training_stochastic_key(shard.seed, shard.model_id, epoch_number,
                                                          occurrence, draws[occurrence]));
  }
  return std::make_shared<const TrainingEpochDraws>(std::move(result));
}

std::shared_ptr<const mmltk::backend::data::DatasetIndexSchedule> TrainingDataPlan::rank_schedule(
    const TrainingEpochDraws& global, TrainingRankSlice slice) const {
  const auto [begin, count] = slice;
  if (begin > batch_ || count > batch_ - begin)
    throw std::invalid_argument("worker batch crosses global draw");
  if (begin == 0 && count == batch_)
    return global.schedule;
  auto local = std::make_shared<mmltk::backend::data::DatasetIndexSchedule>();
  if (!count)
    return local;
  local->microbatch_keys = global.schedule->microbatch_keys;
  const auto local_size = checked_training_product(global.microbatches, count);
  local->image_indices.reserve(local_size);
  local->draw_keys.reserve(local_size);
  for (std::size_t batch = 0; batch < global.microbatches; ++batch) {
    const auto draw = global.schedule->draw_range(batch, batch_, begin, count);
    if (!draw)
      throw std::invalid_argument("training rank draw differs from its global batch");
    local->image_indices.append_range(draw->local.image_indices);
    local->draw_keys.append_range(draw->local.draw_keys);
  }
  return local;
}

std::uint64_t TrainingDataPlan::reachable(std::uint32_t image) const {
  const auto required = membership_.at(image).required_shards;
  std::uint64_t ranks{};
  for (std::size_t rank = 0; rank < rank_shards_.size(); ++rank)
    if ((rank_shards_[rank] & required) == required)
      ranks |= 1ULL << rank;
  return ranks;
}

std::vector<std::size_t> TrainingDataPlan::storage_capacities(
    const TrainingBatchPartition& partition, bool automatic) const {
  const auto weights = partition.counts();
  std::vector<std::size_t> result(weights.begin(), weights.end());
  if (!constrained_ || !automatic)
    return result;
  if (weights.size() != rank_shards_.size())
    throw std::invalid_argument("storage readers differ from training workers");
  std::vector<std::uint64_t> masks;
  for (std::uint32_t image = 0; image < membership_.size(); ++image) {
    if (!membership_[image].eligible)
      continue;
    const auto mask = reachable(image);
    if (!mask)
      throw std::invalid_argument("training image has no compatible storage reader");
    if (std::ranges::find(masks, mask) == masks.end())
      masks.push_back(mask);
  }
  // A paste requires both source and donor on the same reader. Include each
  // pair of admitted source masks before provisioning lane capacity.
  const auto source_masks = masks.size();
  for (std::size_t i = 0; i < source_masks; ++i)
    for (std::size_t j = 0; j < i; ++j) {
      const auto both = masks[i] & masks[j];
      if (both && std::ranges::find(masks, both) == masks.end())
        masks.push_back(both);
    }
  for (const auto mask : masks) {
    std::size_t total{};
    for (std::size_t rank = 0; rank < weights.size(); ++rank)
      if (mask & (1ULL << rank))
        total += weights[rank];
    if (!total)
      throw std::invalid_argument("compatible storage readers have no admitted training capacity");
    for (std::size_t rank = 0; rank < weights.size(); ++rank)
      if (mask & (1ULL << rank)) {
        const auto numerator = checked_training_product(batch_, weights[rank]);
        result[rank] = std::max(
            result[rank], static_cast<std::size_t>(numerator / total + (numerator % total != 0)));
      }
  }
  if (!rank_caps_.empty()) {
    if (rank_caps_.size() != result.size())
      throw std::invalid_argument("storage capacities differ from worker caps");
    for (std::size_t rank = 0; rank < result.size(); ++rank)
      result[rank] = std::min(result[rank], static_cast<std::size_t>(rank_caps_[rank]));
  }
  return result;
}

TrainingPlacedEpoch TrainingDataPlan::place(const TrainingEpochDraws& global,
                                            const mmltk::backend::data::DatasetLoader& loader,
                                            const TrainingBatchPartition& partition, int rank,
                                            bool automatic, const TrainingDonorHistory& history,
                                            std::uint64_t first,
                                            const GpuAugmentationConfig& augmentation) const {
  if (!constrained_ || rank < 0 || std::cmp_greater_equal(rank, rank_shards_.size()) ||
      first > global.microbatches || partition.counts().size() != rank_shards_.size())
    throw std::invalid_argument("invalid physical training placement");
  const auto weights = partition.counts();
  const auto capacity = storage_capacities(partition, automatic);
  auto schedule = std::make_shared<mmltk::backend::data::DatasetIndexSchedule>();
  schedule->microbatch_keys = global.schedule->microbatch_keys;
  schedule->batch_offsets.resize(global.microbatches + 1);
  TrainingPlacedEpoch result{.schedule = schedule, .first_microbatch = first};
  result.card_images.resize(global.microbatches);
  const bool pastes = augmentation.copy_paste_enabled();
  const auto streams = history.state().size() / batch_;
  TrainingDonorHistory replay(streams, batch_);
  replay.restore(loader, history.state());
  std::vector<std::uint64_t> eligible(batch_);
  std::vector<std::uint32_t> order(batch_);
  std::vector<int> assigned(batch_, -1);
  std::vector<std::vector<std::uint32_t>> owners(weights.size());
  for (auto& owner : owners)
    owner.reserve(batch_);
  for (std::uint64_t microbatch = first; microbatch < global.microbatches; ++microbatch) {
    const auto draw = global.schedule->draw_range(microbatch, batch_, 0, batch_);
    if (!draw)
      throw std::invalid_argument("incomplete global storage draw");
    std::span<const TrainingDonorDescriptor> donors;
    if (pastes)
      donors = replay.prepare(loader, microbatch % streams, draw->global.draw_keys,
                              draw->global.image_indices, augmentation);
    std::iota(order.begin(), order.end(), 0);
    std::fill(assigned.begin(), assigned.end(), -1);
    for (auto& owner : owners)
      owner.clear();
    for (std::size_t image = 0; image < batch_; ++image) {
      auto mask = reachable(draw->global.image_indices[image]);
      if (pastes && donors[image].valid)
        mask &= reachable(donors[image].image_index);
      for (std::size_t worker = 0; worker < weights.size(); ++worker)
        if (!capacity[worker])
          mask &= ~(1ULL << worker);
      if (!mask)
        throw std::invalid_argument(
            "training source and donor have no common admitted storage reader");
      eligible[image] = mask;
    }
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) {
      return std::popcount(eligible[a]) < std::popcount(eligible[b]);
    });
    // Capacitated bipartite matching is setup work. Augmenting paths move only
    // logical ownership; pixels, RNG keys and global draw membership stay put.
    const auto assign = [&](this auto&& self, std::uint32_t image, std::uint64_t& seen) -> bool {
      std::array<std::size_t, kMaximumTrainingDevices> choices{};
      std::size_t count{};
      for (std::size_t worker = 0; worker < weights.size(); ++worker)
        if ((eligible[image] & (1ULL << worker)) && !(seen & (1ULL << worker)))
          choices[count++] = worker;
      auto candidates = std::span(choices).first(count);
      std::stable_sort(candidates.begin(), candidates.end(), [&](auto a, auto b) {
        return (owners[a].size() + 1) * static_cast<std::size_t>(weights[b]) <
               (owners[b].size() + 1) * static_cast<std::size_t>(weights[a]);
      });
      for (const auto worker : candidates) {
        if (seen & (1ULL << worker))
          continue;
        seen |= 1ULL << worker;
        if (owners[worker].size() < capacity[worker]) {
          owners[worker].push_back(image);
          assigned[image] = static_cast<int>(worker);
          return true;
        }
        for (auto& displaced : owners[worker])
          if (self(displaced, seen)) {
            displaced = image;
            assigned[image] = static_cast<int>(worker);
            return true;
          }
      }
      return false;
    };
    for (const auto image : order) {
      std::uint64_t seen{};
      if (!assign(image, seen))
        throw std::invalid_argument(
            "fixed training shares cannot cover this source and donor draw");
    }
    for (std::size_t worker = 0; worker < owners.size(); ++worker)
      if (partition.role().same_card(static_cast<int>(worker)))
        result.card_images[microbatch] += owners[worker].size();
    for (std::size_t image = 0; image < batch_; ++image)
      if (assigned[image] == rank) {
        schedule->image_indices.push_back(draw->global.image_indices[image]);
        schedule->draw_keys.push_back(draw->global.draw_keys[image]);
        if (pastes)
          result.donors.push_back(donors[image]);
      }
    schedule->batch_offsets[microbatch + 1] = schedule->image_indices.size();
    if (pastes) {
      result.replacements.append_range(replay.replacements());
      replay.commit();
    }
  }
  return result;
}

TrainingDonorHistory::TrainingDonorHistory(std::size_t streams, std::size_t batch) : batch_(batch) {
  const auto capacity = checked_training_product(streams, batch);
  if (!streams || !batch || capacity > kMaximumTrainingDonorSlots)
    throw std::invalid_argument("logical donor history capacity is invalid");
  slots_.resize(capacity);
  planned_.resize(batch);
  replacements_.resize(batch);
  metadata_.resize(batch);
}

TrainingDonorSource resolve_training_donor(const mmltk::backend::data::DatasetLoader& loader,
                                           const TrainingDonorDescriptor& descriptor) {
  TrainingDonorSource result;
  if (!descriptor.valid)
    return result;
  const auto annotations = donor_instance(loader, descriptor);
  const auto& instance = annotations.labels[descriptor.annotation_index];
  result.custody = annotations.custody;
  result.support = annotations.instance_rle(instance);
  result.joints = annotations.instance_joints(descriptor.annotation_index);
  const auto source_box =
      augmentation_instance_box(instance, loader.image_width(), loader.image_height());
  float source_area = 0.0F;
  if (instance.has_mask()) {
    for (const auto& run : result.support)
      source_area += static_cast<float>(run.length);
  } else
    source_area = augmentation_box_area(source_box) * static_cast<float>(loader.image_width()) *
                  static_cast<float>(loader.image_height());
  result.metadata = GpuAugmentationDonor::from_instance(
      instance, descriptor.image_index, descriptor.annotation_index, source_area, source_box);
  return result;
}

std::span<const TrainingDonorDescriptor> TrainingDonorHistory::plan(
    std::size_t stream, std::span<const std::uint64_t> keys,
    std::span<const std::uint32_t> images) {
  discard();
  if (stream >= slots_.size() / batch_ || keys.size() != batch_ || images.size() != batch_)
    throw std::invalid_argument("logical donor plan shape differs");
  for (std::size_t slot = 0; slot < batch_; ++slot) {
    const auto& descriptor = slots_[stream * batch_ + slot];
    metadata_[slot].label = descriptor.valid ? 0 : -1;
    metadata_[slot].dataset_index = descriptor.image_index;
  }
  index_.rebuild(metadata_);
  std::fill(planned_.begin(), planned_.end(), TrainingDonorDescriptor{});
  for (std::size_t image = 0; image < batch_; ++image) {
    const auto chosen = index_.select_for_image(keys[image], images[image]);
    if (chosen >= 0)
      planned_[image] = slots_[stream * batch_ + chosen];
  }
  return planned_;
}

std::span<const TrainingDonorDescriptor> TrainingDonorHistory::prepare(
    const mmltk::backend::data::DatasetLoader& loader, std::size_t stream,
    std::span<const std::uint64_t> keys, std::span<const std::uint32_t> images,
    const GpuAugmentationConfig& config) {
  auto donors = plan(stream, keys, images);
  std::fill(replacements_.begin(), replacements_.end(), TrainingDonorDescriptor{});
  // An unordered probability previously continued into source validation.
  if (!config.copy_paste_enabled() &&
      !(config.enabled && std::isnan(config.copy_paste_probability))) {
    prepared_stream_ = stream;
    return donors;
  }
  for (std::size_t image = 0; image < batch_; ++image) {
    if (!loader.eligible(images[image]))
      throw std::invalid_argument("logical donor source image is outside dataset");
    const auto donor = resolve_training_donor(loader, donors[image]);
    auto plan = plan_augmentation_image(config, keys[image], images[image], &donor.metadata, image);
    donor.bind(plan);
    const auto entry = loader.annotations(images[image]);
    std::int64_t candidates = 0;
    for (std::uint32_t ordinal = 0; ordinal < entry.labels.size(); ++ordinal) {
      const auto& instance = entry.labels[ordinal];
      if (instance.is_crowd())
        continue;
      const auto support = entry.instance_rle(instance);
      if (!augmentation_instance_visible(instance, loader.image_width(), loader.image_height(),
                                         &plan, support))
        continue;
      if (augmentation_reservoir_select(plan.cache_choice, ++candidates, ordinal))
        replacements_[image] = {images[image], ordinal, true};
    }
  }
  prepared_stream_ = stream;
  return donors;
}

std::span<const TrainingDonorDescriptor> TrainingDonorHistory::prepare_draw(
    const mmltk::backend::data::DatasetLoader& loader,
    const mmltk::backend::data::DatasetIndexSchedule& schedule, TrainingRankSlice slice,
    std::uint64_t microbatch, const GpuAugmentationConfig& augmentation) {
  const auto draw = schedule.draw_range(microbatch, batch_, slice.begin, slice.count);
  if (!draw)
    throw std::invalid_argument("logical donor draw differs from its global batch");
  const auto stream = microbatch % (slots_.size() / batch_);
  return prepare(loader, stream, draw->global.draw_keys, draw->global.image_indices, augmentation)
      .subspan(slice.begin, slice.count);
}

void TrainingDonorHistory::commit() {
  if (!prepared_stream_)
    throw std::logic_error("logical donor commit requires a prepared draw");
  replace(*prepared_stream_, replacements_);
}

std::span<const TrainingDonorDescriptor> TrainingDonorHistory::replacements() const {
  if (!prepared_stream_)
    throw std::logic_error("logical donor replacements require a prepared draw");
  return replacements_;
}

void TrainingDonorHistory::replace(std::size_t stream,
                                   std::span<const TrainingDonorDescriptor> replacements) {
  if (stream >= slots_.size() / batch_ || replacements.size() != batch_)
    throw std::invalid_argument("logical donor replacement shape differs");
  discard();
  for (std::size_t index = 0; index < batch_; ++index)
    if (replacements[index].valid)
      slots_[stream * batch_ + index] = replacements[index];
}

void TrainingDonorHistory::restore(const mmltk::backend::data::DatasetLoader& loader,
                                   std::span<const TrainingDonorDescriptor> saved) {
  if (saved.size() != slots_.size())
    throw std::invalid_argument("saved logical donor inventory differs");
  for (const auto& descriptor : saved) {
    if (!descriptor.valid)
      continue;
    (void)donor_instance(loader, descriptor);
  }
  discard();
  std::copy(saved.begin(), saved.end(), slots_.begin());
}
}  // namespace mmltk::backend::models::rfdetr
