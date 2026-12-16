#include "detail/compiled_target_dma.h"
#include <cuda_runtime.h>
#include "src/backend/models/rfdetr/augmentation/detail/compiled_annotation_cuda.h"
namespace mmltk::backend::models::rfdetr {
namespace {
__global__ void project(TargetProjection p, TargetDestination destination) {
 const auto label = p.source().instance(p.ordinal);
 const auto span = p.source().joint_span(p.ordinal, p.joint_capacity);
 if (!threadIdx.x) {
  destination.joint_counts[p.row] = span.count;
  destination.labels[p.row] = label.class_id;
  if (destination.occluder) {
   destination.occluder[p.row] = p.occluder;
   destination.erasures[p.row] = p.erasure;
   for (unsigned i = 0; i < 6; ++i) {
    destination.inverse[p.row * 6 + i] = p.inverse[i];
    destination.occlusion[p.row * 6 + i] = p.donor ? static_cast<float>(i == 0 || i == 4) : p.paste_inverse[i];
   }
  }
 }
 compiled_annotation::support(p, label, [&](compiled_annotation::Box box, float area) {
  destination.area[p.row] = area;
  auto* out = destination.boxes + 4 * p.row;
  out[0] = (box.x0 + box.x1) * .5F;
  out[1] = (box.y0 + box.y1) * .5F;
  out[2] = box.x1 - box.x0;
  out[3] = box.y1 - box.y0;
 });
 if (destination.masks) p.source().pack_mask(label, destination.masks + p.row * p.words, p.words);
 compiled_annotation::joints(p, [&](unsigned target, float x, float y, data::catalog::KeypointVisibility visibility) {
  auto* out = destination.joints + (p.row * p.joint_capacity + target) * 3;
  out[0] = x / static_cast<float>(p.width);
  out[1] = y / static_cast<float>(p.height);
  out[2] = static_cast<float>(visibility);
 }, label, span);
}
}  // namespace
cudaError_t project_compiled_target(TargetProjection p, TargetDestination destination, cudaStream_t stream) noexcept {
 if (!p.valid() || p.row < 0 || !destination.boxes || !destination.area || !destination.labels || !destination.joint_counts || (p.joint_capacity && !destination.joints)) return cudaErrorInvalidValue;
 project<<<1, 256, 0, stream>>>(p, destination);
 return cudaGetLastError();
}
}  // namespace mmltk::backend::models::rfdetr
