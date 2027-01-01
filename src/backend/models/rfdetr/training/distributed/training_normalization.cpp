#include "detail/training_normalization.h"
#include "detail/training_collective.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "pch_std.h"
#include <torch/utils.h>

namespace mmltk::backend::models::rfdetr::detail {
namespace {
/// Builds ordered layer identities after checking module presence and running-buffer shapes.
NormalizationContinuation describe_layers(std::span<const BatchNormLayer> layers) {
  NormalizationContinuation state;
  state.layers.reserve(layers.size());
  for (const auto& [name, module] : layers) {
    if (!module)
      throw std::invalid_argument("missing normalization module");
    const auto channels = module->options.num_features();
    if (module->running_mean.dim() != 1 || module->running_mean.numel() != channels ||
        module->running_var.sizes() != module->running_mean.sizes() ||
        module->num_batches_tracked.dim() != 0)
      throw std::invalid_argument("normalization buffers differ from layer width");
    state.layers.push_back({name, channels});
  }
  return state;
}

/// Requires finite moments, nonnegative variances and an integral batch age below two to the power
/// of 53.
void require_values(std::span<const double> values, const NormalizationBankLayout::Layer& layer,
                    double age) {
  if (!(age >= 0 && age < (std::int64_t{1} << 53)) || age != std::trunc(age))
    throw std::runtime_error("BatchNorm age out of range");
  for (std::size_t i = 0; i < layer.channels; ++i) {
    const auto variance = values[layer.variance() + i];
    if (!std::isfinite(values[layer.mean + i]) || !std::isfinite(variance))
      throw std::runtime_error("invalid BatchNorm running state");
    if (variance < 0)
      throw std::runtime_error("negative normalization running variance");
  }
}
}  // namespace

NormalizationBankLayout::NormalizationBankLayout(TrainingNormalization policy,
                                                 const TrainingWorkerRole& role,
                                                 std::span<const NormalizationLayer> layers)
    : banks_(policy == TrainingNormalization::AlternateCardGlobal ? 1 + role.card_count() : 1) {
  /// Uses reflected continuation bounds to check layer counts and total bank storage.
  using frameworks::reflection::policy_of_member;
  if (banks_ > 1 && !role.local_exchange())
    throw std::invalid_argument("normalization group membership differs from launch");
  if (layers.size() > policy_of_member<&NormalizationContinuation::layers>().maximum_items ||
      layers.size() >
          policy_of_member<&NormalizationContinuation::batches>().maximum_items / banks_)
    throw std::runtime_error("invalid normalization layer count");
  // The archive budget bounds all offsets, including the interleaved ages.
  const auto limit = policy_of_member<&NormalizationContinuation::moments>().maximum_items / banks_;
  std::unordered_set<std::string_view> keys;
  layers_.reserve(layers.size());
  for (const auto& layer : layers) {
    if (layer.key.empty() ||
        layer.key.size() > policy_of_member<&NormalizationLayer::key>().maximum_bytes ||
        !keys.insert(layer.key).second || layer.channels <= 0 ||
        std::cmp_greater(layer.channels, (limit - width_) / 2))
      throw std::runtime_error("invalid normalization layer identity");
    const auto channels = static_cast<std::size_t>(layer.channels);
    layers_.push_back({width_, channels, layers_.size()});
    width_ += 2 * channels;
  }
}

bool NormalizationBankLayout::card_scope(std::uint64_t epoch) const noexcept {
  return banks_ > 1 && epoch % 2 == 0;
}

int NormalizationBankLayout::scopes(bool local) const noexcept {
  return local ? static_cast<int>(banks_ - 1) : 1;
}

std::size_t NormalizationBankLayout::bank(bool local, int card) const {
  if (!local)
    return 0;
  if (card < 0 || card >= scopes(true))
    throw std::invalid_argument("invalid normalization card");
  return 1 + card;
}

std::int64_t NormalizationBankLayout::row_width() const noexcept {
  return static_cast<std::int64_t>(width_ + layers_.size());
}

NormalizationBankLayout::Layer NormalizationBankLayout::transfer(std::size_t layer) const {
  auto range = layers_.at(layer);
  range.mean += layer;
  range.age = range.variance() + range.channels;
  return range;
}

NormalizationBankLayout::Layer NormalizationBankLayout::stored(std::size_t bank,
                                                               std::size_t layer) const {
  if (bank >= banks_)
    throw std::invalid_argument("invalid normalization bank");
  auto range = layers_.at(layer);
  range.mean += bank * width_;
  range.age += bank * layers_.size();
  return range;
}

void NormalizationBankLayout::require_storage(const NormalizationContinuation& state) const {
  if (state.layers.size() != layers_.size() || state.batches.size() != banks_ * layers_.size() ||
      state.moments.size() != banks_ * width_)
    throw std::runtime_error("invalid normalization running banks");
}

void NormalizationBankLayout::validate(const NormalizationContinuation& state,
                                       std::span<const int> members, std::uint64_t epoch) const {
  if (state.version != NormalizationContinuation{}.version)
    throw std::runtime_error("unsupported normalization bank version");
  if (!enabled()) {
    if (state != NormalizationContinuation{})
      throw std::runtime_error("unexpected normalization state without active layers");
    return;
  }
  if (state.epoch != epoch || state.card_scope != card_scope(epoch) ||
      !std::ranges::equal(state.members, members))
    throw std::runtime_error("checkpoint normalization membership or epoch differs");
  require_storage(state);
  for (std::size_t b = 0; b < banks_; ++b)
    visit_bank(b, [&](auto, Layer layer, Layer) {
      require_values(state.moments, layer, static_cast<double>(state.batches[layer.age]));
    });
}

void NormalizationBankLayout::capture(NormalizationContinuation& state,
                                      std::span<const double> rows) const {
  const auto count = scopes(state.card_scope);
  const auto row_size = static_cast<std::size_t>(row_width());
  const bool initial = state.moments.empty() && state.batches.empty();
  if (count <= 0 || rows.size() != count * row_size || state.layers.size() != layers_.size() ||
      (initial && state.card_scope))
    throw std::logic_error("invalid normalization capture");
  if (!initial)
    require_storage(state);
  // Check every contributor before replacing any saved training value.
  const auto visit_rows = [&](auto&& visit) {
    for (int scope = 0; scope < count; ++scope) {
      const auto row = rows.subspan(scope * row_size, row_size);
      visit_bank(bank(state.card_scope, scope),
                 [&](auto, Layer to, Layer from) { visit(row, to, from); });
    }
  };
  visit_rows([](auto row, Layer, Layer from) { require_values(row, from, row[from.age]); });
  if (initial) {
    state.moments.resize(banks_ * width_);
    state.batches.resize(banks_ * layers_.size());
  }
  visit_rows([&](auto row, Layer to, Layer from) {
    std::copy_n(row.data() + from.mean, 2 * from.channels, state.moments.data() + to.mean);
    state.batches[to.age] = static_cast<std::int64_t>(row[from.age]);
  });
  if (initial)
    for (std::size_t b = 1; b < banks_; ++b) {
      std::copy_n(state.moments.begin(), width_, state.moments.begin() + b * width_);
      std::copy_n(state.batches.begin(), layers_.size(),
                  state.batches.begin() + b * layers_.size());
    }
}

TrainingNormalizationOwner::TrainingNormalizationOwner(std::vector<BatchNormLayer> layers,
                                                       const TrainRequest& request,
                                                       const TrainingBatchPartition& partition,
                                                       const DistributedContext& group,
                                                       std::size_t contributions)
    : layers_(std::move(layers)),
      group_(group),
      role_(partition.role()),
      banks_(describe_layers(layers_)),
      layout_(request.normalization, role_, banks_.layers) {
  if (request.distributed_rank != group_.rank || role_.world_size() != group_.world_size)
    throw std::invalid_argument("normalization group membership differs from launch");
  active_.reserve(layers_.size());
  refresh_active();
  if (layout_.enabled()) {
    if (request.worker_plan.empty())
      banks_.members.assign_range(training_devices(request));
    else
      for (const auto& worker : request.worker_plan)
        banks_.members.push_back(worker.device_id);
  }
  if (layers_.size()) {
    single_global_ = request.batch_size == 1;
    single_card_ = role_.paired() && partition.card_totals()[role_.card()] == 1;
    work_ = std::make_unique<TrainingCollectiveWork>(
        group.device_id, checked_training_product(2 * layers_.size(), contributions));
    const auto rows = role_.local_exchange() ? HierarchicalMomentRows::count : group_.world_size;
    momentum_.reserve(layers_.size());
    packets_.reserve(layers_.size());
    derivatives_.reserve(layers_.size());
    for (std::size_t i = 0; i < layers_.size(); ++i) {
      auto* module = layers_[i].module;
      const auto channels = banks_.layers[i].channels;
      const auto options = module->running_mean.options().dtype(torch::kDouble);
      momentum_.push_back(module->options.momentum());
      packets_.push_back(torch::empty({rows, BatchMoments::row_width(channels)}, options));
      derivatives_.push_back(torch::empty({2, channels}, options));
    }
  }
}

TrainingNormalizationOwner::~TrainingNormalizationOwner() {
  for (std::size_t i = 0; i < layers_.size(); ++i) {
    layers_[i].module->options.momentum(momentum_[i]);
    layers_[i].module->bind(nullptr);
  }
}

bool TrainingNormalizationOwner::owns_buffer(const std::string& name) const {
  return batch_norm_buffer(layers_, name) != BatchNormBuffer::None;
}

void TrainingNormalizationOwner::require_drained() const {
  if (open_ || windows_)
    throw std::logic_error("normalization scope changed before collective retirement");
}

void TrainingNormalizationOwner::admit(const NormalizationContinuation& resume,
                                       std::uint64_t epoch) const {
  if (resume.version != banks_.version || resume.members != banks_.members ||
      resume.layers != banks_.layers)
    throw std::invalid_argument("normalization layer order or membership differs from Resume");
  layout_.validate(resume, banks_.members, epoch);
}

void TrainingNormalizationOwner::refresh_active() {
  active_.clear();
  for (std::size_t i = 0; i < layers_.size(); ++i)
    if (layers_[i].module->active())
      active_.push_back(i);
}

void TrainingNormalizationOwner::start(const NormalizationContinuation* resume) {
  if (started_)
    throw std::logic_error("normalization group already started");
  std::string order;
  for (const auto& layer : banks_.layers)
    order += layer.key + "=" + std::to_string(layer.channels) + "\n";
  agree_training_text(group_, "normalization-order", order.empty() ? "none" : order);
  if (resume) {
    admit(*resume, resume->epoch);
    banks_ = *resume;
  }
  refresh_active();
  started_ = true;
  for (const auto& entry : layers_)
    entry.module->bind(this);
  // Seed all banks from the common pretrained buffers in one global turn.
  if (has_banks() && !resume)
    capture_running_state();
}

void TrainingNormalizationOwner::install() {
  torch::NoGradGuard guard;
  const auto bank = layout_.bank(banks_.card_scope, role_.card());
  layout_.visit_bank(bank, [&](std::size_t i, auto layer, auto) {
    auto& module = *layers_[i].module;
    const auto channels = static_cast<std::int64_t>(layer.channels);
    module.num_batches_tracked.fill_(banks_.batches[layer.age]);
    module.running_mean.copy_(
        torch::from_blob(banks_.moments.data() + layer.mean, {channels}, torch::kDouble));
    module.running_var.copy_(
        torch::from_blob(banks_.moments.data() + layer.variance(), {channels}, torch::kDouble));
  });
}

void TrainingNormalizationOwner::begin_epoch(std::uint64_t epoch) {
  require_drained();
  if (!started_ || calibrating_)
    throw std::logic_error("normalization is unavailable");
  if (!layout_.enabled())
    return;
  if (has_banks()) {
    refresh_active();
    std::string order;
    for (auto index : active_)
      order += std::to_string(index) + ",";
    agree_training_text(group_, "normalization-activation", order.empty() ? "fixed" : order);
  }
  banks_.epoch = epoch;
  banks_.card_scope = layout_.card_scope(epoch);
  if (has_banks())
    install();
}

void TrainingNormalizationOwner::begin_window(std::optional<std::uint64_t> card_images) {
  if (!started_ || open_ || active_.empty())
    throw std::logic_error("invalid normalization window");
  open_ = true;
  if (card_images)
    single_card_ = *card_images == 1;
  forward_ = backward_ = 0;
}

void TrainingNormalizationOwner::exchange(const torch::Tensor& value) {
  work_->join(local_statistics() ? work_->card_sum(group_, value)
                                 : work_->all_reduce(group_, value));
}

BatchMoments TrainingNormalizationOwner::forward_statistics(SynchronizedBatchNormImpl& module,
                                                            const torch::Tensor& features) {
  if (!open_ || backward_ || layers_.at(active_.at(forward_)).module != &module)
    throw std::logic_error("BatchNorm forward outside agreed order");
  auto& packet = packets_[active_[forward_++]];
  packet.zero_();
  const auto checked = [&](BatchMoments moments) {
    // Empty peers in a one-image scope must observe a singleton error too.
    // No host check is necessary on ordinary multi-image windows.
    if (!features.defined() && (local_statistics() ? single_card_ : single_global_) &&
        moments.count.item<double>() == 1.)
      throw std::invalid_argument("Expected more than 1 value per channel when training BatchNorm");
    return moments;
  };
  if (role_.local_exchange() && !local_statistics()) {
    write_batch_moments(HierarchicalMomentRows::workers(packet)[role_.local_rank()], features,
                        group_.world_size);
    work_->join(work_->hierarchical_moments(group_, packet, role_.card()));
    return checked(merge_batch_moments(HierarchicalMomentRows::cards(packet), 1));
  }
  write_batch_moments(packet[group_.rank], features, group_.world_size);
  exchange(packet);
  // Nonoverlapping packed rows retain exact counts and avoid subtraction of
  // raw squared means for a single card or the direct comparison route.
  const auto local = role_.paired() ? kWorkersPerCard : 1;
  auto rows = local_statistics() ? packet.narrow(0, role_.first_rank(), local) : packet;
  return checked(merge_batch_moments(rows, local));
}

torch::Tensor TrainingNormalizationOwner::backward_statistics(SynchronizedBatchNormImpl& module,
                                                              const torch::Tensor& sum,
                                                              const torch::Tensor& projected) {
  if (!open_ || calibrating_ || forward_ != size() || backward_ >= size() ||
      layers_[active_[size() - 1 - backward_]].module != &module)
    throw std::logic_error("BatchNorm backward outside agreed order");
  auto& packet = derivatives_[active_[size() - 1 - backward_++]];
  if (!sum.defined())
    packet.zero_();
  else {
    packet[0].copy_(sum);
    packet[1].copy_(projected);
  }
  exchange(packet);
  return packet;
}

void TrainingNormalizationOwner::empty_window() {
  for (auto i : active_)
    (void)layers_[i].module->observe({});
  if (!calibrating_)
    for (auto it = active_.rbegin(); it != active_.rend(); ++it)
      layers_[*it].module->neutral_backward();
}

void TrainingNormalizationOwner::finish_window() {
  if (!open_ || forward_ != size() || (!calibrating_ && backward_ != size()))
    throw std::logic_error("unfinished normalization window");
  open_ = false;
  work_->record_completion();
  work_->block_current_stream();
  if (calibrating_)
    work_->settle();
  else
    ++windows_;
}

void TrainingNormalizationOwner::finalize_attempt() {
  if (open_ || !windows_ || !work_->release_completed())
    throw std::logic_error("normalization preceded metric settlement");
  windows_ = 0;
}

void TrainingNormalizationOwner::capture(NormalizationContinuation& out) {
  require_drained();
  if (!started_ || calibrating_)
    throw std::logic_error("cannot snapshot normalization now");
  if (has_banks())
    capture_running_state();
  out = banks_;
}

void TrainingNormalizationOwner::capture_running_state() {
  torch::NoGradGuard guard;
  const auto local = banks_.card_scope;
  // Exactly one contributor publishes each scope. No variance enters a mean.
  auto packet =
      torch::zeros({layout_.scopes(local), layout_.row_width()}, packets_.front().options());
  if (local ? role_.local_rank() == 0 : group_.rank == 0) {
    auto row = packet[local ? role_.card() : 0];
    layout_.visit_bank(layout_.bank(local, role_.card()), [&](std::size_t i, auto, auto layer) {
      const auto& module = *layers_[i].module;
      row.narrow(0, layer.mean, layer.channels).copy_(module.running_mean);
      row.narrow(0, layer.variance(), layer.channels).copy_(module.running_var);
      row[layer.age].copy_(module.num_batches_tracked);
    });
  }
  distributed_all_reduce_tensor(group_, packet);
  const auto host = packet.cpu();
  layout_.capture(banks_, {host.const_data_ptr<double>(), static_cast<std::size_t>(host.numel())});
}

void TrainingNormalizationOwner::recalibrate(std::function_ref<void()> forward) {
  try {
    begin_recalibration();
    forward();
    finish_recalibration();
  } catch (...) {
    // Keep the originating exception. A failed window is terminal and its
    // collective owner retains physical custody through destruction.
    if (calibrating_) {
      restore_momentum();
      if (!open_ && !windows_)
        try {
          install();
        } catch (...) {
        }
    }
    throw;
  }
}

void TrainingNormalizationOwner::begin_recalibration() {
  require_drained();
  if (!started_ || !size() || calibrating_)
    throw std::logic_error("unexpected BatchNorm recalibration");
  calibrating_ = true;
  // Use the cumulative donor rule for the bounded representative draws.
  // A short evaluation pass must not retain any initial zero/one prior.
  for (auto index : active_) {
    const auto& entry = layers_[index];
    entry.module->options.momentum(std::nullopt);
    entry.module->reset_running_stats();
  }
}

void TrainingNormalizationOwner::finish_recalibration() {
  require_drained();
  if (!calibrating_)
    throw std::logic_error("missing BatchNorm recalibration");
  restore_momentum();
}

void TrainingNormalizationOwner::restore_momentum() {
  for (const auto i : active_)
    layers_[i].module->options.momentum(momentum_[i]);
  calibrating_ = false;
}
}  // namespace mmltk::backend::models::rfdetr::detail
