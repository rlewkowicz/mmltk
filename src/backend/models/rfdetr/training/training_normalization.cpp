#include "detail/training_normalization.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>
#include "src/backend/ml/cuda/torch_cuda_utils.h"
namespace mmltk::backend::models::rfdetr::detail {
TrainingNormalizationOwner::TrainingNormalizationOwner(std::vector<BatchNormLayer> layers, const TrainRequest& request, const TrainingBatchPartition& partition,
 const DistributedContext& group, std::size_t contributions)
 : layers_(std::move(layers)), group_(group), role_(partition.role()), alternate_(request.normalization==TrainingNormalization::AlternateCardGlobal) {
 if (request.distributed_rank!=group_.rank || role_.world_size()!=group_.world_size || (alternate_ && !role_.local_exchange()))
  throw std::invalid_argument("normalization group membership differs from launch");
 active_.reserve(layers_.size());
 refresh_active();
 if (has_banks() || alternate_) {
  if (request.worker_plan.empty()) banks_.members.assign_range(training_devices(request));
  else for (const auto& worker:request.worker_plan) banks_.members.push_back(worker.device_id);
 }
 if (layers_.size()) {
  single_global_=request.batch_size==1;
  single_card_=role_.paired() && partition.card_totals()[role_.card()]==1;
  work_=std::make_unique<TrainingCollectiveWork>(group.device_id,checked_training_product(2*layers_.size(),contributions));
  for (const auto& [name,module]:layers_) {
   const auto channels=module->options.num_features();
   const auto options=module->running_mean.options().dtype(torch::kDouble);
   banks_.layers.push_back({name,channels});
   momentum_.push_back(module->options.momentum());
   packets_.push_back(torch::empty({group.world_size,1+2*channels},options));
   derivatives_.push_back(torch::empty({2,channels},options));
  }
 }
}
TrainingNormalizationOwner::~TrainingNormalizationOwner() {
 for (std::size_t i=0;i<layers_.size();++i) {
  layers_[i].module->options.momentum(momentum_[i]);
  layers_[i].module->bind(nullptr);
 }
}
bool TrainingNormalizationOwner::owns_buffer(const std::string& name) const {
 return std::ranges::any_of(layers_,[&](const auto& layer){return layer.owns_buffer(name);});
}
void TrainingNormalizationOwner::require_drained() const {
 if (open_ || windows_) throw std::logic_error("normalization scope changed before collective retirement");
}
void TrainingNormalizationOwner::admit(const NormalizationContinuation& resume) const {
 if (resume.version!=banks_.version || resume.members!=banks_.members || resume.layers!=banks_.layers)
  throw std::invalid_argument("normalization layer order or membership differs from Resume");
}
void TrainingNormalizationOwner::refresh_active() {
 active_.clear();
 for (std::size_t i=0;i<layers_.size();++i)
  if (layers_[i].module->active()) active_.push_back(i);
}
void TrainingNormalizationOwner::start(const NormalizationContinuation* resume) {
 if (started_) throw std::logic_error("normalization group already started");
 std::string order;
 for (const auto& layer:banks_.layers) order+=layer.key+"="+std::to_string(layer.channels)+"\n";
 agree_training_text(group_,"normalization-order",order.empty()?"none":order);
 if (resume) {
  admit(*resume);
  banks_=*resume;
 }
 refresh_active();
 started_=true;
 for (const auto& entry:layers_) entry.module->bind(this);
 if (layers_.size() && !resume) {
  // Capture the common pretrained buffers once before any local forward.
  NormalizationContinuation initial;
  capture(initial);
  for (int i=0;i<(alternate_?role_.card_count():0);++i) {
   banks_.moments.append_range(initial.moments);
   banks_.batches.append_range(initial.batches);
  }
 }
}
void TrainingNormalizationOwner::install(std::size_t bank) {
 torch::NoGradGuard guard;
 const auto n=alternate_?role_.card_count()+1:1;
 std::size_t cursor=bank*(banks_.moments.size()/n);
 auto count=bank*layers_.size();
 for (const auto& layer:layers_) {
  auto& module=*layer.module;
  module.num_batches_tracked.fill_(banks_.batches.at(count++));
  for (auto* target:{&module.running_mean,&module.running_var}) {
   const auto width=static_cast<std::size_t>(target->numel());
   if (cursor>banks_.moments.size() || width>banks_.moments.size()-cursor) throw std::invalid_argument("truncated normalization bank");
   target->copy_(torch::from_blob(banks_.moments.data()+cursor,{target->numel()},torch::kDouble));
   cursor+=width;
  }
 }
}
void TrainingNormalizationOwner::begin_epoch(std::uint64_t epoch) {
 require_drained();
 if (!started_ || calibrating_) throw std::logic_error("normalization is unavailable");
 if (!layers_.size() && !alternate_) return;
 if (has_banks()) {
  refresh_active();
  std::string order;
  for (auto index:active_) order+=std::to_string(index)+",";
  agree_training_text(group_,"normalization-activation",order.empty()?"fixed":order);
 }
 banks_.epoch=epoch;
 card_=banks_.card_scope=alternate_ && epoch%2==0;
 if (layers_.size()) install(card_?1+role_.card():0);
}
void TrainingNormalizationOwner::begin_window() {
 if (!started_ || open_ || active_.empty()) throw std::logic_error("invalid normalization window");
 open_=true;
 forward_=backward_=0;
}
void TrainingNormalizationOwner::exchange(const torch::Tensor& value) {
 work_->join(card_ && !calibrating_ ? work_->card_sum(group_,value) : work_->all_reduce(group_,value));
}
BatchMoments TrainingNormalizationOwner::forward_statistics(SynchronizedBatchNormImpl& module,const torch::Tensor& features) {
 if (!open_ || backward_ || layers_.at(active_.at(forward_)).module!=&module) throw std::logic_error("BatchNorm forward outside agreed order");
 auto& packet=packets_[active_[forward_++]];
 packet.zero_();
 const auto checked=[&](BatchMoments moments) {
  // Empty peers in a one-image scope must observe a singleton error too.
  // No host check is necessary on ordinary multi-image windows.
  if (!features.defined() && (card_ && !calibrating_?single_card_:single_global_) && moments.count.item<double>()==1.)
   throw std::invalid_argument("Expected more than 1 value per channel when training BatchNorm");
  return moments;
 };
 if (role_.local_exchange() && (!card_ || calibrating_)) {
  write_batch_moments(packet[role_.local_rank()],features,group_.world_size);
  work_->join(work_->hierarchical_moments(group_,packet,role_.card()));
  return checked(merge_batch_moments(packet.narrow(0,kWorkersPerCard,kPublicationCards),1));
 }
 write_batch_moments(packet[group_.rank],features,group_.world_size);
 exchange(packet);
 // Nonoverlapping packed rows retain exact counts and avoid subtraction of
 // raw squared means for a single card or the direct comparison route.
 const auto local=role_.paired()?kWorkersPerCard:1;
 auto rows=card_ && !calibrating_?packet.narrow(0,role_.first_rank(),local):packet;
 return checked(merge_batch_moments(rows,local));
}
torch::Tensor TrainingNormalizationOwner::backward_statistics(SynchronizedBatchNormImpl& module,const torch::Tensor& sum,const torch::Tensor& projected) {
 if (!open_ || calibrating_ || forward_!=size() || backward_>=size() || layers_[active_[size()-1-backward_]].module!=&module)
  throw std::logic_error("BatchNorm backward outside agreed order");
 auto& packet=derivatives_[active_[size()-1-backward_++]];
 if (!sum.defined()) packet.zero_();
 else {
  packet[0].copy_(sum);
  packet[1].copy_(projected);
 }
 exchange(packet);
 return packet;
}
void TrainingNormalizationOwner::empty_window() {
 for (auto i:active_) (void)layers_[i].module->observe({});
 if (!calibrating_) for (auto it=active_.rbegin();it!=active_.rend();++it) layers_[*it].module->neutral_backward();
}
void TrainingNormalizationOwner::finish_window() {
 if (!open_ || forward_!=size() || (!calibrating_ && backward_!=size())) throw std::logic_error("unfinished normalization window");
 open_=false;
 work_->record_completion();
 work_->block_current_stream();
 if (calibrating_) work_->settle();
 else ++windows_;
}
void TrainingNormalizationOwner::finalize_attempt() {
 if (open_ || !windows_ || !work_->release_completed()) throw std::logic_error("normalization preceded metric settlement");
 windows_=0;
}
void TrainingNormalizationOwner::capture(NormalizationContinuation& out) {
 require_drained();
 if (!started_ || calibrating_) throw std::logic_error("cannot snapshot normalization now");
 if (layers_.size()) {
  torch::NoGradGuard guard;
  const auto scopes=card_?role_.card_count():1;
  int64_t width=0;
  for (const auto& layer:banks_.layers) width+=2*layer.channels;
  // The running-state handoff occurs only after the last consumer. Exactly
  // one contributor publishes each scope. No variance ever enters a mean.
  auto packet=torch::zeros({scopes,width+static_cast<int64_t>(layers_.size())},packets_.front().options());
  if (card_?role_.local_rank()==0:group_.rank==0) {
   auto row=packet[card_?role_.card():0];
   int64_t offset=0;
   for (const auto& layer:layers_) {
    const auto& module=*layer.module;
    for (const auto* source:{&module.running_mean,&module.running_var}) {
     row.narrow(0,offset,source->numel()).copy_(*source);
     offset+=source->numel();
    }
    row[offset++].copy_(module.num_batches_tracked);
   }
  }
  distributed_all_reduce_tensor(group_,packet);
  auto host=packet.cpu();
  if (banks_.moments.empty()) {
   banks_.moments.resize(width);
   banks_.batches.resize(layers_.size());
  }
  for (int scope=0;scope<scopes;++scope) {
   const auto* values=host[scope].const_data_ptr<double>();
   const auto bank=card_?1+scope:0;
   std::size_t offset=0;
   for (std::size_t i=0;i<layers_.size();++i) {
    const auto channels=static_cast<std::size_t>(banks_.layers[i].channels);
    for (std::size_t j=0;j<2*channels;++j) {
     const auto value=*values++;
     if (!std::isfinite(value) || (j>=channels && value<0)) throw std::runtime_error("invalid BatchNorm running state");
     banks_.moments.at(bank*width+offset++)=value;
    }
    const auto count=*values++;
    if (!(count>=0 && count<(int64_t{1}<<53)) || count!=std::trunc(count)) throw std::runtime_error("BatchNorm age out of range");
    banks_.batches.at(bank*layers_.size()+i)=static_cast<int64_t>(count);
   }
  }
 }
 out=banks_;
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
   for (std::size_t i=0;i<layers_.size();++i) layers_[i].module->options.momentum(momentum_[i]);
   calibrating_=false;
   if (!open_ && !windows_) try {install(card_?1+role_.card():0);} catch (...) {}
  }
  throw;
 }
}
void TrainingNormalizationOwner::begin_recalibration() {
 require_drained();
 if (!started_ || !size() || calibrating_) throw std::logic_error("unexpected BatchNorm recalibration");
 calibrating_=true;
 // Use the cumulative donor rule for the bounded representative draws.
 // A short evaluation pass must not retain any initial zero/one prior.
 for (auto index:active_) {
  const auto& entry=layers_[index];
  entry.module->options.momentum(std::nullopt);
  entry.module->reset_running_stats();
 }
}
void TrainingNormalizationOwner::finish_recalibration() {
 require_drained();
 if (!calibrating_) throw std::logic_error("missing BatchNorm recalibration");
 for (std::size_t i=0;i<layers_.size();++i) layers_[i].module->options.momentum(momentum_[i]);
 calibrating_=false;
}
}  // namespace mmltk::backend::models::rfdetr::detail
