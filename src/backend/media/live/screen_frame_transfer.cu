#include "detail/screen_transfer_cuda.h"
#include <cuda_runtime.h>
namespace mmltk::backend::media::live {
namespace {
__global__ void pack_bgr(cudaTextureObject_t input, std::uint8_t* output, std::size_t pitch, unsigned width, unsigned height) {
 const unsigned x = blockIdx.x * blockDim.x + threadIdx.x;
 const unsigned y = blockIdx.y * blockDim.y + threadIdx.y;
 if (x >= width || y >= height) return;
 const uchar4 rgba = tex2D<uchar4>(input, x + 0.5F, y + 0.5F);
 auto* pixel = output + y*pitch + 3U*x;
 pixel[0] = rgba.z;
 pixel[1] = rgba.y;
 pixel[2] = rgba.x;
}
}
cudaError_t pack_screen_bgr(cudaTextureObject_t input, std::uint8_t* output, std::size_t pitch, unsigned width, unsigned height, cudaStream_t stream) {
 const dim3 block{32,8};
 pack_bgr<<<dim3{(width+31)/32,(height+7)/8}, block, 0, stream>>>(input, output, pitch, width, height);
 return cudaGetLastError();
}
}
