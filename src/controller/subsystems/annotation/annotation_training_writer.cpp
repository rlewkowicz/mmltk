#include "detail/annotation_training_writer.h"
#include "detail/annotation_mask.h"
#include "src/backend/data/directory_writer.h"
#include "src/backend/data/sample_geometry.h"
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/backend/imaging/raster/training_sample_image.h"
#include "src/common/io/checked_png.h"
#include "src/common/io/file_memory.h"
#include "src/frameworks/serialization/reflected_json.h"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <vector>
#include <thread>
#include <mutex>
#include <utility>
#include <stdexcept>

namespace mmltk::controller::subsystems::annotation {
namespace raster=backend::imaging::raster;
namespace data=backend::data;
namespace live=backend::media::live;
namespace gpu=frameworks::gpu;
using nlohmann::json;
raster::AssistImage borrow_training_image(gpu::BorrowedImageProductReadView read) {
 if(!read.valid()) throw std::invalid_argument("Reviewed pixels are unavailable");
 const auto& plane=read.plane(0);
 const auto view=plane.plane();
 const VisualExtent size{view.descriptor.width,view.descriptor.height};
 return {reinterpret_cast<const std::uint8_t*>(view.data),view.descriptor.pitch_bytes,view.descriptor.pitch_bytes*size.height,size,{0,0,size.width,size.height},
  raster::AssistPixelFormat::Rgba8,plane.device(),0,raster::AssistLease::Read<gpu::ImageProductReadCompletion>(std::move(read))};
}
namespace {
thread_local std::vector<std::byte> scratch(512U<<10);
template<class T> json record(const T& value) {
 return frameworks::serialization::reflected_json(value,scratch,{scratch.size(),65536});
}

}
class AnnotationTrainingWriter::Impl final {
public:
 explicit Impl(Result notify):sink(std::move(notify)),worker([this]{Run();}) {}
 struct Job {AnnotationTrainingSave receipt;std::optional<Revision> revision;};
 void Submit(Job admitted) {
  std::lock_guard lock(mutex);
  if(stopping || job || busy) throw std::runtime_error("Reviewed writer is busy");
  job=std::move(admitted);
  available.notify_one();
 }
 void Shutdown() noexcept {
  {std::lock_guard lock(mutex);stopping=true;}
  available.notify_one();
  if(worker.joinable()) worker.join();
 }
 void Run() {
  for(;;) {
   std::unique_lock lock(mutex);
   available.wait(lock,[&]{return job || stopping;});
   if(!job) break;
   auto current=std::move(*job);
   job.reset();busy=true;lock.unlock();
   auto& receipt=current.receipt;
   try {
    if(current.revision) Publish(receipt,*current.revision);
    else if(!uncertain || !uncertain->ConfirmPublication(receipt.first,receipt.last)) throw std::runtime_error("Original reviewed publication remains unresolved");
    receipt.sample.disposition=live::LiveSampleDisposition::Published;
    receipt.detail.clear();
    uncertain.reset();
   } catch(const data::directory::DirectoryPublicationUncertain& error) {
    receipt.first=error.first;receipt.last=error.last;
    receipt.sample.disposition=live::LiveSampleDisposition::Uncertain;
    receipt.detail=std::string_view(error.what()).substr(0,512);
   } catch(const std::exception& error) {
    receipt.sample.disposition=current.revision ? live::LiveSampleDisposition::Failed : live::LiveSampleDisposition::Uncertain;
    receipt.detail=std::string_view(error.what()).substr(0,512);
   }
   {std::lock_guard guard(mutex);busy=false;}
   sink(std::move(receipt));
  }
  image.reset();
 }
 void Publish(AnnotationTrainingSave& receipt,Revision& revision) {
  const auto& meaning=*revision.meaning;
  const auto& source=meaning.source;
  const auto& scene=*revision.scene;
  const data::SampleGeometry geometry({scene.frame_width,scene.frame_height},source.target,source.resize);
  if(raster::TrainingSampleImage::WorkspaceBytes(geometry)>(320U<<20)) throw std::length_error("Reviewed CUDA preparation exceeds capacity");
  std::size_t remaining=384U<<20;
  const auto charge=[&](std::size_t bytes){if(bytes>remaining) throw std::length_error("Reviewed encoding exceeds capacity");remaining-=bytes;};
  charge(common::io::png_encode_workspace_bytes(source.target.width,source.target.height,3)+(16U<<20));
  charge(meaning.candidates.size()*16384+scene.objects.size()*4096+scene.categories.size()*4096);
  for(const auto& schema:scene.keypoint_schemas) charge(schema.names.size()*1024+schema.skeleton.size()*512);
  data::catalog::OrderedClassCatalog catalog_record{scene.categories};
  if(!scene.keypoint_schemas.empty()) {catalog_record.keypoints=scene.keypoint_schemas;catalog_record.keypoints->resize(scene.categories.size());}
  const data::catalog::ClassCatalog catalog(catalog_record);
  data::directory::validate_catalog(catalog);
  std::span<const std::uint8_t> rgb;
  {
   auto pixels=revision.pixels.Borrow();
   if(!pixels.valid()) throw std::runtime_error("Reviewed source pixels expired");
   auto placed=pixels.plane(0).context();
   if(!image || context!=placed) {
    image.reset();
    image=std::make_unique<raster::TrainingSampleImage>(placed);
    context=placed;
   }
   try {
    rgb=image->Prepare(borrow_training_image(std::move(pixels)),geometry).rgb;
   } catch (...) {
    image.reset();
    throw;
   }
  }
  revision.pixels={};
  std::vector<json> labels;
  auto associations=json::array();
  std::vector<contracts::AnnotationMaskRun> contour;
  std::vector<data::RLEPair> support;
  for(std::size_t i=0;i<scene.objects.size();++i) {
   const auto& object=scene.objects[i];
   if(!object.enabled) continue;
   const auto rows=effective_mask_rows(object,geometry.source,contour);
   std::vector<data::RLEPair> projected;
   std::optional<std::span<const data::RLEPair>> mask;
   if(rows) {
    support.clear();
    support.reserve(rows->size());
    for(const auto row:*rows) support.push_back({row.row*geometry.source.width+row.first,unsigned(row.last)-row.first+1});
    projected=geometry.ProjectMask(support);
    charge(projected.size()*96);
    mask=projected;
   }
   const auto& schema=catalog.keypoints(object.category);
   charge(schema.names.size()*256);
   std::vector<data::catalog::KeypointAnnotation> joints(schema.names.size());
   for(const auto& node:object.skeleton_nodes) {
    const auto found=std::ranges::find(schema.names,node.key);
    if(found==schema.names.end()) throw std::invalid_argument("Reviewed joint does not belong to its class schema");
    joints[found-schema.names.begin()]={node.point.x,node.point.y,node.visibility};
   }
   const auto& box=object.box;
   auto shape=geometry.Project({box.first.x,box.first.y,box.second.x,box.second.y},mask,joints,schema.names.size());
   if(!shape) throw std::invalid_argument("Object "+std::to_string(i+1)+" requires a positive box or trainable mask");
   data::directory::Instance instance{.name=catalog.names()[object.category],.box=shape->box,.area=shape->area,.mask=mask};
   if(!shape->joints.empty()) instance.joints=shape->joints;
   labels.push_back(data::directory::object(instance));
   const auto& identity=revision.identities->at(i);
   associations.push_back({{"line",labels.size()},{"object",identity.object},{"manual",!identity.candidate},{"candidate",identity.candidate?record(*identity.candidate):json(nullptr)}});
  }
  auto candidates=[&]{auto facts=json::array();for(const auto& item:meaning.candidates) facts.push_back(record(item));return facts;}();
  if(meaning.bin_identity) {
   const auto file=common::io::FileHandle::open_readonly(source.bin);
   if(common::io::FileSnapshot::Read(file.get())!=meaning.bin_identity) throw std::runtime_error("Reviewed compiled source was replaced");
   const auto header=data::read_compiled_header(file);
   (void)data::validate_compiled_file_sections(header,file.size());
   if((meaning.bin_extent && *meaning.bin_extent!=VisualExtent{header.image_width,header.image_height}) || (meaning.bin_resize && header.resize_mode!=*meaning.bin_resize))
    throw std::runtime_error("Reviewed compiled image geometry changed");
   meaning.bin_identity->RequireUnchanged(source.bin);
  }
  json segment{{"source",record(source)},{"review_revision",receipt.revision},{"segment",receipt.sample.segment}};
  if(meaning.artifact_digest) segment["artifact_sha256"]=common::io::sha256_hex(*meaning.artifact_digest);
  if(meaning.descriptor_digest) segment["descriptor_sha256"]=common::io::sha256_hex(*meaning.descriptor_digest);
  if(meaning.companion_digest) segment["companion_sha256"]=common::io::sha256_hex(*meaning.companion_digest);
  auto writer=std::make_unique<data::directory::DirectoryWriter>(source.destination,catalog,segment);
  receipt.sample.path=writer->root().string();
  const json provenance{{"origin",record(live::LiveSampleOrigin::Reviewed)},{"ordinal",receipt.sample.ordinal},{"document_epoch",receipt.epoch},
   {"document_revision",receipt.revision},{"source",record(source)},{"candidates",std::move(candidates)},{"objects",std::move(associations)}};
  const auto policy=[&]()->json{return {{"policy",record(meaning.policy)},{"inherited_confidence",meaning.inherited_confidence},{"revision",source.policy_revision}};};
  try {writer->Write(receipt.sample.ordinal,source.target.width,source.target.height,rgb,labels,provenance,source.policy_revision,policy);}
  catch(const data::directory::DirectoryPublicationUncertain&) {uncertain=std::move(writer);throw;}
 }
 Result sink;
 std::mutex mutex;
 std::condition_variable available;
 std::optional<Job> job;
 bool busy{},stopping{};
 std::optional<gpu::DeviceContext> context;
 std::unique_ptr<raster::TrainingSampleImage> image;
 std::unique_ptr<data::directory::DirectoryWriter> uncertain;
 std::jthread worker;
};
AnnotationTrainingWriter::AnnotationTrainingWriter(Result result):impl_(std::make_unique<Impl>(std::move(result))) {}
AnnotationTrainingWriter::~AnnotationTrainingWriter(){Shutdown();}
void AnnotationTrainingWriter::Write(AnnotationTrainingSave receipt,Revision revision){impl_->Submit({std::move(receipt),std::move(revision)});}
void AnnotationTrainingWriter::Confirm(AnnotationTrainingSave receipt){impl_->Submit({std::move(receipt),{}});}
void AnnotationTrainingWriter::Shutdown() noexcept {impl_->Shutdown();}
}
