#pragma once
#ifdef __CUDACC__
/// Make the same declaration callable from host and device code under CUDA compilation.
#define MMLTK_HOST_DEVICE __host__ __device__
#else
/// Leave a shared declaration unqualified when compiling without CUDA.
#define MMLTK_HOST_DEVICE
#endif
