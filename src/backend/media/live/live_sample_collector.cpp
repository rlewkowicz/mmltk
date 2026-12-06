#include "live_sample_collector.h"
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
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
namespace mmltk::backend::media::live {
namespace {
namespace raster=imaging::raster;
namespace gpu=frameworks::gpu;
using nlohmann::json;
using Completion=std::shared_ptr<const LiveDetectionCompletion>;
using Decisions=std::shared_ptr<const LiveFrameDecisions>;
// Each independent lane can retain one CUDA/pinned workspace while the next
// frame is being inspected. Separate ceilings bound even disjoint high-water
// shapes. At most min(allowed CPUs - 2, 7) lanes hold either allocation class.
constexpr std::size_t preparation_bytes=320U<<20;
constexpr std::size_t encoding_bytes=384U<<20;
thread_local std::vector<std::byte> persistence_scratch(512U<<10);
template<class T> json record(const T& value) {
 return frameworks::serialization::reflected_json(value,persistence_scratch,{persistence_scratch.size(),65536});
}
void require_catalog(const ml::runtime::AnalysisCatalog& c) {
 if (c.domain!=data::catalog::ClassReferenceDomain::Foreground || !c.catalog)
  throw std::invalid_argument("Collection needs an identified foreground catalog");
 data::directory::validate_catalog(*c.catalog);
}
json artifact(const ml::runtime::AnalysisCatalog& c) {
 if(!c.artifact) return nullptr;
 const auto& a=*c.artifact;
 json result{{"path",a.path.string()}};
 if(a.file) result["sha256"]=common::io::sha256_hex(a.file->sha256);
 if(a.descriptor) result["descriptor_sha256"]=common::io::sha256_hex(*a.descriptor);
 if(a.companion) result["companion_sha256"]=common::io::sha256_hex(*a.companion);
 return result;
}
struct Segment final {
 std::uint64_t id,model;
 LiveSampleDestination destination;
 LiveFrameGeometry capture;
 ml::runtime::AnalysisCatalog catalog;
 data::SampleGeometry geometry;
 std::size_t fixed_encoding_bytes{};
 std::uint32_t assigned{},confirmed{};
 bool gap{};
 std::optional<std::pair<std::uint32_t,std::uint32_t>> uncertain;
 std::function<void()> revalidate;
 std::once_flag opened;
 std::unique_ptr<data::directory::DirectoryWriter> writer;
 std::shared_ptr<const std::string> path;
 Segment(std::uint64_t identity,const LiveSampleDestination& target,const LiveDetectionCompletion& source,std::function<void()> verify)
  : id(identity),model(source.generation()),destination(target),capture(source.capture()),catalog(source.catalog()),
    geometry({capture.sampled.width,capture.sampled.height},target.size==LiveSaveSize::Capture ? VisualExtent{capture.sampled.width,capture.sampled.height} : target.extent,target.resize),revalidate(std::move(verify)) {
  require_catalog(catalog);
  if(raster::TrainingSampleImage::WorkspaceBytes(geometry)>preparation_bytes)
   throw std::length_error("Training sample exceeds the CUDA and pinned preparation budget");
  const auto to=geometry.target;
  fixed_encoding_bytes=common::io::png_encode_workspace_bytes(to.width,to.height,3)+(16U<<20);
  // Include both retained and serialized catalog records and policy/CBOR scratch.
  for(std::size_t i=0;i<catalog.catalog->size();++i) {
   const auto& schema=catalog.catalog->keypoints(i);
   fixed_encoding_bytes+=4096+schema.names.size()*1024+schema.skeleton.size()*512;
  }
  if(fixed_encoding_bytes>encoding_bytes) throw std::length_error("Training image or catalog exceeds the encoding budget");
 }
 void Open() {
  std::call_once(opened,[&]{
   if(revalidate) revalidate();
   const auto& g=geometry.content;
   const json meaning{{"segment",id},{"model_generation",model},{"capture",record(capture)},{"save_size_mode",record(destination.size)},
    {"save_size",record(geometry.target)},{"resize",record(geometry.mode)},{"content_xywh",{g.offset_x,g.offset_y,g.resized_width,g.resized_height}},
    {"bin",destination.bin},{"artifact",artifact(catalog)},{"class_domain",record(catalog.domain)},{"output_slots",catalog.output_slots}};
   auto opened_writer=std::make_unique<data::directory::DirectoryWriter>(destination.directory,*catalog.catalog,meaning);
   path=std::make_shared<const std::string>(opened_writer->root().string());
   writer=std::move(opened_writer);
  });
 }
};
// Allocate the shared terminal fact before assigning an ordinal. Path storage is
// acquired before the writer installs any assets and materialized only by readers.
struct Outcome final {
 LiveSampleIdentity identity;
 std::shared_ptr<const std::string> path;
 LiveSampleIdentity Read() const {
  auto result=identity;
  if(path) result.path=*path;
  return result;
 }
};
struct Job final {
 std::shared_ptr<Outcome> outcome;
 std::shared_ptr<Segment> segment;
 Completion source;
 Decisions decisions;
};
struct Lane {
 std::optional<gpu::DeviceExecution> execution;
 std::unique_ptr<raster::TrainingSampleImage> image;
};
void write_sample(Job& job,Lane& lane,std::size_t worker) {
 const auto& s=*job.segment;
 const auto& decision=*job.decisions;
 const auto regions=job.source->candidates()->regions();
 std::size_t budget=encoding_bytes-s.fixed_encoding_bytes;
 const auto charge=[&](std::size_t bytes) {
  if(bytes>budget) throw std::length_error("Training candidate annotations exceed the encoding budget");
  budget-=bytes;
 };
 // Includes retained JSON nodes/keys, row vectors, candidate and mask descriptors.
 if(decision.candidates.size()>budget/16384) throw std::length_error("Training candidate metadata exceeds slot capacity");
 charge(decision.candidates.size()*16384);
 std::size_t maximum_runs{};
 const auto canvas=std::size_t(s.geometry.target.width)*s.geometry.target.height;

 std::vector<raster::AssistInstance> masks;
 std::vector<const LiveDecision*> positives;
 auto candidates=json::array();
 std::size_t index{};
 for (std::size_t r=0;r<regions.size();++r) {
  const auto& region=regions[r];
  for(std::size_t i=0;i<region.count;++i,++index) {
   if(index>=decision.candidates.size()) throw std::invalid_argument("Training candidate is missing a decision");
   const auto& d=decision.candidates[index];
   if(d.region!=r || d.candidate!=i || d.class_reference!=region.class_references[i] || d.class_reference<0 ||
      std::size_t(d.class_reference)>=s.catalog.catalog->size() || !std::isfinite(d.raw) || d.raw<0 || d.raw>1)
    throw std::invalid_argument("Training candidate identity or class cannot be resolved");
   const auto box=region.boxes_xyxy[i];
   const auto proposal=region.proposals_xyxy.empty()?box:region.proposals_xyxy[i];
   if(!std::ranges::all_of(proposal,[](float v){return std::isfinite(v);}) || proposal[2]<=proposal[0] || proposal[3]<=proposal[1])
    throw std::invalid_argument("Training proposal geometry cannot be resolved");
   candidates.push_back({{"decision",record(d)},{"region_xywh",{region.source_region.x,region.source_region.y,region.source_region.width,region.source_region.height}},
                         {"proposal_xyxy",proposal},{"visible_xyxy",box}});
   if(!d.training && (d.background || d.adjusted<d.threshold || !region.masks_available)) continue;
   charge(s.catalog.catalog->keypoints(d.class_reference).names.size()*192);
   if(region.masks_available)
    maximum_runs=std::min(raster::TrainingSampleImage::maximum_mask_runs,maximum_runs+std::min<std::size_t>(UINT16_MAX,(canvas+1)/2));
   positives.push_back(&d);
   masks.push_back(region.Instance(i));
  }
 }
 if(index!=decision.candidates.size()) throw std::invalid_argument("Training decisions differ from the source candidates");
 // At most two capacities of packed pairs and growing decimal "start:length"
 // storage (including old/new string allocations) coexist per emitted run.
 charge(maximum_runs*96);
 auto source=job.source->image();
 const auto& execution=job.source->execution();
 if(!lane.execution || *lane.execution!=execution) {
  Lane replacement;
  replacement.execution=execution;
  replacement.image=std::make_unique<raster::TrainingSampleImage>(
   gpu::DeviceContext(source.device,gpu::cuda_image_copy_backend(),gpu::DeviceContextMode::PrimaryInterop,-1,execution),worker);
  lane=std::move(replacement);
 }
 auto pixels=lane.image->Prepare(std::move(source),s.geometry,masks,raster::AssistLease::Allocation(job.source));
 auto origins=json::array();
 std::vector<json> labels;
 for(std::size_t p=0;p<positives.size();++p) {
  const auto& d=*positives[p];
  const auto& region=regions[d.region];
  const auto i=d.candidate;
  const auto schema=s.catalog.catalog->keypoints(d.class_reference).names.size();
  std::vector<data::catalog::KeypointAnnotation> joints;
  if(region.keypoints_available) {
   const auto count=region.keypoint_counts[i];
   if(count<0 || (count!=0 && std::size_t(count)!=schema)) throw std::invalid_argument("Training joints disagree with the class schema");
   for(int j=0;j<count;++j) {
    const auto& point=region.keypoints[i*region.keypoint_capacity+j];
    using Visibility=data::catalog::KeypointVisibility;
    if(std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.confidence) && point.confidence>=.5F)
     joints.push_back({point.x+static_cast<float>(region.source_region.x),point.y+static_cast<float>(region.source_region.y),Visibility::Visible});
    else joints.emplace_back();
   }
  }
  const auto b=masks[p].box;
  const std::optional<std::span<const data::RLEPair>> runs=pixels.masks[p] ? std::optional{std::span<const data::RLEPair>(*pixels.masks[p])} : std::nullopt;
  const auto shape=s.geometry.Project({b[0],b[1],b[2],b[3]},runs,joints,schema);
  if(!d.training && (!runs || runs->empty())) continue;
  if(!shape) throw std::invalid_argument("Positive training candidate has no representable intersecting geometry");
  data::directory::Instance instance{.name=s.catalog.catalog->names()[d.class_reference],.box=shape->box,.area=shape->area,.mask=runs};
  if(schema) instance.joints=shape->joints;
  labels.push_back(data::directory::object(instance));
  origins.push_back({{"line",labels.size()},{"region",d.region},{"candidate",i}});
 }
 const auto revision=decision.policy->revision;
 const auto policy_read=decision.request;
 const auto policy=[&]()->json{return {{"revision",revision},
                   {"inherited_confidence",policy_read->inherited_confidence},{"policy",record(policy_read->policy)}};};
 const json provenance{{"session",job.outcome->identity.frame.session},{"frame",job.outcome->identity.frame.sequence},{"origin",record(job.outcome->identity.origin)},{"ordinal",job.outcome->identity.ordinal},
   {"model_generation",job.outcome->identity.model},{"policy_revision",revision},{"settings_version",policy_read->settings_version},{"edit_revision",policy_read->edit_revision},{"candidates",std::move(candidates)},{"objects",std::move(origins)},{"assist_failure",decision.assist_failure}};
 job.source.reset();
 job.decisions.reset();
 job.segment->Open();
 s.writer->Write(job.outcome->identity.ordinal,s.geometry.target.width,s.geometry.target.height,pixels.rgb,labels,provenance,revision,policy);
}
}
class LiveSampleCollector::Impl final {
public:
 explicit Impl(Changed sink): changed(std::move(sink)),cpus(common::system::allowed_cpu_set()),
  capacity(static_cast<std::size_t>(common::system::clamp_worker_count_to_cpus(kLiveSampleSlots-1,cpus.size(),2))),notify([this](std::stop_token stop){Notify(stop);}) {}
 struct Receipt {std::weak_ptr<const LiveDetectionCompletion> source; std::shared_ptr<Outcome> outcome;};
 struct Pending {std::shared_ptr<Segment> segment; std::shared_ptr<Outcome> outcome; bool finished{};};
 mutable std::mutex mutex;
 std::condition_variable_any credits,updates;
 Changed changed;
 LiveCollectionState state;
 bool active{},closed{},dirty{},resolving{},starting{},stopping{};
 ml::runtime::AnalysisCatalog verified;
 std::uint64_t serial{},observation{},published_segment{};
 std::optional<LiveSampleDestination> config;
 std::function<void()> revalidate;
 std::shared_ptr<Segment> current;
 std::vector<std::shared_ptr<Segment>> retired;
 std::vector<Receipt> receipts;
 std::vector<Pending> pending;
 std::array<std::shared_ptr<Outcome>,kLiveSampleSlots+1> failures{};
 std::size_t failure_count{};
 std::shared_ptr<Outcome> last,refusal=std::make_shared<Outcome>();
 std::shared_ptr<const std::string> published_path;
 std::array<char,513> detail{};
 const std::vector<int> cpus;
 const std::size_t capacity;
 std::vector<std::shared_ptr<Job>> waiting;
 std::vector<Lane> lanes;
 std::unique_ptr<common::concurrency::WorkerPool> workers;
 std::jthread notify;
 void Retire() {if(current) {retired.push_back(std::move(current));Change();}}
 void Change() noexcept {state.revision=++observation;dirty=true;updates.notify_one();credits.notify_all();}
 LiveCollectionState Snapshot() const {
  auto result=state;
  result.pending=static_cast<std::uint32_t>(pending.size());
  if(last) result.last=last->Read();
  if(published_path) result.segment_path=*published_path;
  result.detail=detail.data();
  result.outstanding.reserve(failure_count+pending.size());
  for(std::size_t i=0;i<failure_count;++i) result.outstanding.push_back(failures[i]->Read());
  for(const auto& job:pending) result.outstanding.push_back(job.outcome->Read());
  return result;
 }
 void Notify(std::stop_token stop) {
  std::unique_lock lock(mutex);
  auto next=std::chrono::steady_clock::now();
  bool retrying=false;
  while(updates.wait(lock,stop,[&]{return dirty || !waiting.empty();}) && !stop.stop_requested()) {
   if(!waiting.empty()) {
    // The first Keep may come from the application worker. Start the workers here
    // without holding admission, capture, or settings locks.
    lock.unlock();
    std::unique_ptr<common::concurrency::WorkerPool> opened;
    std::exception_ptr failure;
    try {
     lanes.resize(capacity);
     opened=std::make_unique<common::concurrency::WorkerPool>(capacity,cpus,"live-sample",capacity+1);
    } catch(...) {failure=std::current_exception();}
    lock.lock();
    workers=std::move(opened);
    auto jobs=std::move(waiting);
    for(const auto& job:jobs) {
     try {
      if(failure) std::rethrow_exception(failure);
      Submit(job);
     } catch(const std::exception& error) {Finish(job,0,{},error.what());}
     catch(...) {Finish(job,0,{},"Could not start Live storage workers");}
    }
   }
   if(updates.wait_until(lock,stop,next,[&]{return !waiting.empty();})) continue;
   if(stop.stop_requested()) return;
   const auto revision=state.revision;
   std::optional<LiveCollectionState> update;
   if(changed) {
    try {update=Snapshot();}
    catch(const std::bad_alloc&) { /* Retry materialization from the bounded facts. */ }
   }
   auto previous=std::move(retired);
   lock.unlock();
   previous.clear();
   bool delivered=!changed;
   if(update) {
    try {changed(std::move(*update));delivered=true;}
    catch(const std::exception& error) {if(!retrying) std::fprintf(stderr,"Live collection update delivery failed: %s\n",error.what());}
    catch(...) {if(!retrying) std::fputs("Live collection update delivery failed\n",stderr);}
   }
   lock.lock();
   retrying=!delivered;
   dirty=retrying || state.revision!=revision;
   next=std::chrono::steady_clock::now()+std::chrono::milliseconds(retrying?250:75);
  }
 }
 auto Find(const Completion& c) {return std::ranges::find_if(receipts,[&](const Receipt& r){return !r.source.owner_before(c) && !c.owner_before(r.source);});}
 void NewRun(LiveCollectionPhase phase) noexcept {
  state={.phase=phase};
  failure_count=0;
  last.reset();
  failures.fill({});
  published_path.reset();
  detail[0]=0;
  stopping=false;
  Change();
 }
 void Fail(std::string_view reason) noexcept {
  active=false;starting=false;state.pressure=false;state.phase=LiveCollectionPhase::Failed;
  const auto length=std::min(detail.size()-1,reason.size());
  if(length) std::memcpy(detail.data(),reason.data(),length);
  detail[length]=0;
  std::fprintf(stderr,"Live sample collection failed: %s\n",detail.data());
  Change();
 }
 void Reconcile(const std::shared_ptr<Segment>& segment) noexcept {
  const bool at_gap=segment->gap && std::ranges::none_of(pending,[&](const Pending& p){return p.segment==segment && !p.finished;});
  for(auto it=pending.begin();it!=pending.end();) {
   if(it->segment!=segment || !it->finished) {++it;continue;}
   auto& result=*it->outcome;
   auto& id=result.identity;
   if(id.ordinal<=segment->confirmed) {
    id.disposition=LiveSampleDisposition::Published;
    result.path=segment->path;
    ++state.saved;
    if(id.segment>=published_segment) {published_segment=id.segment;published_path=result.path;}
   } else if(at_gap) {
    const auto range=segment->uncertain;
    id.disposition=range && id.ordinal>=range->first && id.ordinal<=range->second ? LiveSampleDisposition::Uncertain : LiveSampleDisposition::Failed;
    if(segment->confirmed || id.disposition==LiveSampleDisposition::Uncertain) result.path=segment->path;
    failures[failure_count++]=it->outcome;
    ++state.failed;
   } else {++it;continue;}
   it=pending.erase(it);
  }
  if(pending.empty()) {
   stopping=false;
   if(!active && state.phase==LiveCollectionPhase::Draining) state.phase=LiveCollectionPhase::Idle;
  }
  Change();
 }
 void Finish(const std::shared_ptr<Job>& job,std::uint32_t prefix,std::optional<std::pair<std::uint32_t,std::uint32_t>> uncertain,std::string_view error) noexcept {
  const auto entry=std::ranges::find(pending,job->outcome,&Pending::outcome);
  if(entry==pending.end() || entry->finished) return;
  auto& segment=job->segment;
  if(uncertain) segment->uncertain=uncertain;
  segment->confirmed=std::max(segment->confirmed,prefix);
  entry->finished=true;
  if(!error.empty()) {segment->gap=true;Fail(error);}
  Reconcile(segment);
 }
 void Submit(const std::shared_ptr<Job>& job) {
  workers->enqueue_detached([this,job]() noexcept {
   std::uint32_t prefix{};
   try {
    const auto worker=workers->current_worker_index();
    write_sample(*job,lanes[worker],worker);
    prefix=job->segment->writer->published();
   } catch(const data::directory::DirectoryPublicationUncertain& e) {
    std::lock_guard lock(mutex);Finish(job,0,std::pair{e.first,e.last},e.what());return;
   } catch(const std::exception& e) {
    std::lock_guard lock(mutex);Finish(job,0,{},e.what());return;
   } catch(...) {
    std::lock_guard lock(mutex);Finish(job,0,{},"Unidentified sample write failure");return;
   }
   std::lock_guard lock(mutex);Finish(job,prefix,{},{});
  });
 }
 LiveSampleIdentity Admit(Completion source,Decisions decisions,LiveSampleOrigin origin) {
  if(!source || !decisions || !decisions->policy || !decisions->request || !source->candidates() || !source->candidates()->ready() ||
     decisions->frame!=source->frame() || decisions->model!=source->generation()) throw std::invalid_argument("Live training decisions are unavailable for this frame");
  if(auto existing=Find(source);existing!=receipts.end()) {last=existing->outcome;Change();return last->Read();}
  if(origin==LiveSampleOrigin::Kept && (starting || resolving)) throw LiveSampleBusy("Live is preparing the sample destination");
  if(origin==LiveSampleOrigin::Kept && stopping) throw LiveSampleBusy("Live is draining previously admitted samples");
  if(!config || closed || state.phase==LiveCollectionPhase::Failed) throw std::invalid_argument("Live sample destination is unavailable");
  // One extra potential completion is reserved even if Start races an existing forward.
  if(pending.size()>=capacity+(origin==LiveSampleOrigin::Automatic ? 1U:0U)) throw LiveSampleBusy("Live sample writers are occupied");
  if(!current || current->model!=source->generation() || current->catalog!=source->catalog() || current->capture!=source->capture() || current->destination!=*config) {
   auto next=std::make_shared<Segment>(++serial,*config,*source,revalidate);
   Retire();
   current=std::move(next);
  }
  if(current->assigned==UINT32_MAX) throw std::overflow_error("Directory sample count exhausted");
  auto segment=current;
  LiveSampleIdentity id{source->frame(),source->generation(),segment->id,segment->assigned+1,origin};
  std::erase_if(receipts,[](const Receipt& r){return r.source.expired();});
  auto outcome=std::make_shared<Outcome>(id,nullptr);
  auto job=std::make_shared<Job>(outcome,segment,source,std::move(decisions));
  receipts.push_back({source,outcome});
  try {pending.push_back({segment,outcome});}
  catch (...) {receipts.pop_back();throw;}
  try {
   if(workers) Submit(job);
   else waiting.push_back(job);
  } catch (...) {receipts.pop_back();pending.pop_back();throw;}
  ++segment->assigned;
  last=outcome;
  if(!active) state.phase=LiveCollectionPhase::Draining;
  Change();
  return id;
 }
};
LiveSampleCollector::LiveSampleCollector(Changed changed):impl_(std::make_unique<Impl>(std::move(changed))){}
LiveSampleCollector::~LiveSampleCollector(){Shutdown();}
void LiveSampleCollector::Configure(std::optional<LiveSampleDestination> config,std::string error,std::function<void()> revalidate) {
 auto& s=*impl_;std::lock_guard lock(s.mutex);
 s.revalidate=std::move(revalidate);
 if(config!=s.config) s.Retire();
 s.resolving=false;
 s.Change();
 s.config=std::move(config);
 if(s.config && s.active) {s.state.phase=LiveCollectionPhase::Collecting;s.Change();}
 if(!s.config && s.active) s.Fail(error.empty()?"Sample geometry is unavailable":error);
}
void LiveSampleCollector::ResolveDestination() {
 auto& s=*impl_;std::lock_guard lock(s.mutex);
 s.resolving=true;
 if(s.active) {s.state.phase=LiveCollectionPhase::Preparing;s.Change();}
}
void LiveSampleCollector::PrepareStart() {
 auto& s=*impl_;std::lock_guard lock(s.mutex);
 if(s.closed || s.active || !s.pending.empty() || s.state.phase==LiveCollectionPhase::Preparing) throw std::runtime_error("Collection is active or draining");
 s.starting=true;s.NewRun(LiveCollectionPhase::Preparing);
}
void LiveSampleCollector::Reject(std::string_view reason) {auto& s=*impl_;std::lock_guard lock(s.mutex);s.Fail(reason);}
void LiveSampleCollector::Start(const ml::runtime::AnalysisCatalog& catalog) {
 require_catalog(catalog);
 auto& s=*impl_;std::lock_guard lock(s.mutex);
 if(s.closed || !s.config || !s.pending.empty() || s.active) throw std::runtime_error("Collection cannot start while unavailable, active or draining");
 s.active=true;s.starting=false;s.verified=catalog;s.Retire();s.NewRun(LiveCollectionPhase::Collecting);
}
void LiveSampleCollector::Stop() noexcept {
 auto& s=*impl_;std::lock_guard lock(s.mutex);
 s.active=false;s.starting=false;s.stopping=!s.pending.empty();s.resolving=false;s.state.pressure=false;
 if(s.state.phase!=LiveCollectionPhase::Failed) s.state.phase=s.pending.empty()?LiveCollectionPhase::Idle:LiveCollectionPhase::Draining;
 s.Change();
}
void LiveSampleCollector::Shutdown() noexcept {
 auto& s=*impl_;
 {
  std::unique_lock lock(s.mutex);
  if(s.closed) return;
  s.closed=true;s.active=false;s.Change();
  s.credits.wait(lock,[&]{return s.pending.empty();});
 }
 if(s.workers) s.workers->wait_idle();
 s.notify.request_stop();s.notify.join();
}
bool LiveSampleCollector::active() const {std::lock_guard lock(impl_->mutex);return impl_->active;}
bool LiveSampleCollector::WaitForCredit(std::stop_token stop) {
 auto& s=*impl_;std::unique_lock lock(s.mutex);
 if(s.active && (s.resolving || s.pending.size()>=s.capacity+1)) {
  s.state.pressure=!s.resolving;s.Change();
  s.credits.wait(lock,stop,[&]{return !s.active || (!s.resolving && s.pending.size()<s.capacity+1);});
  s.state.pressure=false;s.Change();
 }
 return !stop.stop_requested();
}
void LiveSampleCollector::Complete(const Completion& source) {
 auto& s=*impl_;std::lock_guard lock(s.mutex);
 if(!s.active) return;
 try {
  const auto decisions=source->initial();
  if(!decisions) throw std::invalid_argument(source->refusal().empty()?"Missing initial Live collection decision":source->refusal());
  if(s.verified!=source->catalog()) {require_catalog(source->catalog());s.verified=source->catalog();}
  if(!std::ranges::any_of(decisions->candidates,&LiveDecision::collect)) return;
  (void)s.Admit(source,decisions,LiveSampleOrigin::Automatic);
 } catch(const std::exception& e) {
  LiveSampleIdentity id{source->frame(),source->generation(),s.current?s.current->id:0,0,LiveSampleOrigin::Automatic,LiveSampleDisposition::Failed};
  s.refusal->identity=std::move(id);s.last=s.refusal;s.failures[s.failure_count++]=s.refusal;
  ++s.state.failed;s.Fail(e.what());
 }
}
LiveSampleIdentity LiveSampleCollector::Keep(Completion source,Decisions decisions) {
 auto& s=*impl_;std::lock_guard lock(s.mutex);return s.Admit(std::move(source),std::move(decisions),LiveSampleOrigin::Kept);
}
std::optional<LiveSampleIdentity> LiveSampleCollector::Find(const Completion& source) const {
 auto& s=*impl_;std::lock_guard lock(s.mutex);
 if(auto i=s.Find(source);i!=s.receipts.end()) return i->outcome->Read();
 return {};
}
LiveCollectionState LiveSampleCollector::state() const {auto& s=*impl_;std::lock_guard lock(s.mutex);return s.Snapshot();}
}
