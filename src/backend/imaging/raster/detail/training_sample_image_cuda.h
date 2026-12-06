#pragma once
#include "image_assist_cuda.h"
namespace mmltk::backend::imaging::raster::detail {
struct SampleCanvas { unsigned width,height; assist::Rect content; };
struct MaskWord { unsigned offset,bits; };
cudaError_t pack_training_rgb(assist::Image,SampleCanvas,std::uint8_t*,cudaStream_t);
cudaError_t pack_training_mask(assist::Candidate,unsigned source_width,unsigned source_height,SampleCanvas,unsigned* count,MaskWord*,cudaStream_t);
}
