#include "src/backend/models/rfdetr/training/detail/compiled_target_dma.h"
#include "src/backend/data/compiled/compiled_file_layout.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include <catch2/catch_test_macros.hpp>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>
namespace mmltk::backend::models::rfdetr {
namespace {
TEST_CASE("Compiled reducer targets project exact numeric rows, empty masks and occlusion", "[rfdetr][training][compiled_target]") {
 using namespace data;
 const std::array labels{
  PackedInstance{.class_id=2,.flags=kAnnotationMask,.bbox_x1=2,.bbox_y1=2,.bbox_x2=6,.bbox_y2=4,.mask_rle_pairs=2},
  PackedInstance{.class_id=1,.flags=kAnnotationMask,.bbox_x1=1,.bbox_y1=1,.bbox_x2=2,.bbox_y2=2}};
 const std::array runs{RLEPair{18,4},RLEPair{26,4}};
 const std::array spans{PackedJointSpan{0,1},PackedJointSpan{1,0}};
 const std::array joints{PackedKeypoint{3,3,catalog::KeypointVisibility::Visible}};
 const auto layout=annotation_layout(labels.size(),runs.size(),joints.size());
 tensor::NumericIdentity identity{};
 identity.source.instances=labels.size();
 identity.source.runs=runs.size();
 identity.source.joints=joints.size();
 identity.source.label_bytes=static_cast<unsigned>(layout.used_bytes);
 constexpr unsigned prefix=tensor::width<tensor::NumericIdentity>();
 std::vector<std::uint8_t> encoded(compiled_align_up(layout.used_bytes+prefix,4096));
 tensor::encode_targets(identity,{labels,runs,spans,joints},4096,encoded);
 struct Results {
  float boxes[8],area[2],joints[6],inverse[12],occlusion[12];
  std::int64_t labels[2],counts[2],masks[2],occluder[2];
  AugmentationSpatialErasure erasures[2];
 };
 std::uint8_t* bytes=nullptr;
 REQUIRE(cudaMalloc(reinterpret_cast<void**>(&bytes),encoded.size()+sizeof(Results))==cudaSuccess);
 std::unique_ptr<std::uint8_t,decltype(&cudaFree)> storage(bytes,&cudaFree);
 auto* output=reinterpret_cast<Results*>(bytes+encoded.size());
 REQUIRE(cudaMemcpy(bytes,encoded.data(),encoded.size(),cudaMemcpyHostToDevice)==cudaSuccess);
 REQUIRE(cudaMemset(output,0,sizeof(Results))==cudaSuccess);
 TargetDestination destination{output->boxes,output->area,output->joints,output->inverse,output->occlusion,output->labels,output->counts,output->masks,output->occluder,output->erasures};
 TargetProjection p{};
 p.width=p.height=8;
 p.words=p.joint_capacity=1;
 p.source={{.fragments={bytes},.bytes=static_cast<unsigned>(prefix+layout.used_bytes)},prefix,static_cast<unsigned>(prefix+layout.run_offset),
  static_cast<unsigned>(prefix+layout.joint_span_offset),static_cast<unsigned>(prefix+layout.joint_offset),2,2,1};
 p.ordinal=2;
 REQUIRE(project_compiled_target(p,destination,nullptr)==cudaErrorInvalidValue);
 for (unsigned row=0;row<labels.size();++row) {
  p.ordinal=row;
  p.row=row;
  REQUIRE(project_compiled_target(p,destination,nullptr)==cudaSuccess);
 }
 Results result{};
 REQUIRE(cudaMemcpy(&result,output,sizeof(result),cudaMemcpyDeviceToHost)==cudaSuccess);
 CHECK(result.labels[0]==2);
 CHECK(result.labels[1]==1);
 CHECK(result.area[0]==8);
 CHECK(result.area[1]==0);
 CHECK(result.boxes[0]==.5F);
 CHECK(result.boxes[1]==.375F);
 CHECK(result.boxes[2]==.5F);
 CHECK(result.boxes[3]==.25F);
 CHECK(result.masks[0]==((15LL<<18)|(15LL<<26)));
 CHECK(result.masks[1]==0);
 CHECK(result.counts[0]==1);
 CHECK(result.counts[1]==0);
 CHECK(result.joints[0]==.375F);
 CHECK(result.joints[1]==.375F);
 CHECK(result.joints[2]==2);
 CHECK(result.occluder[0]==-1);
 p.row=p.ordinal=0;
 p.paste=p.source;
 p.paste_ordinal=0;
 p.has_paste=p.changed=p.paste_masked=true;
 p.occluder=1;
 REQUIRE(project_compiled_target(p,destination,nullptr)==cudaSuccess);
 REQUIRE(cudaMemcpy(&result,output,sizeof(result),cudaMemcpyDeviceToHost)==cudaSuccess);
 CHECK(result.area[0]==0);
 CHECK(result.joints[2]==1);
 CHECK(result.occluder[0]==1);
}
}
}  // namespace mmltk::backend::models::rfdetr
