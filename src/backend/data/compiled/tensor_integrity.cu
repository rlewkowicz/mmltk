#include "src/backend/data/detail/tensor_integrity.h"
#include <cuda_runtime.h>
namespace mmltk::backend::data::detail {
namespace {
using Word = std::uint32_t;
__constant__ Word rounds[] = {
 0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
 0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
 0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
 0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
 0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
 0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
 0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
 0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
__device__ __forceinline__ Word rotate(Word x, unsigned r) { return __funnelshift_r(x,x,r); }
__device__ __forceinline__ void compress(Word* state, Word* w) {
 Word a=state[0], b=state[1], c=state[2], d=state[3], e=state[4], f=state[5], g=state[6], h=state[7];
 #pragma unroll
 for (unsigned i=0; i<64; ++i) {
  if (i >= 16) {
   const Word x=w[(i+1)&15], y=w[(i+14)&15];
   w[i&15] += (rotate(x,7)^rotate(x,18)^(x>>3)) + w[(i+9)&15] + (rotate(y,17)^rotate(y,19)^(y>>10));
  }
  const Word first=h+(rotate(e,6)^rotate(e,11)^rotate(e,25))+((e&f)^(~e&g))+rounds[i]+w[i&15];
  const Word second=(rotate(a,2)^rotate(a,13)^rotate(a,22))+((a&b)^(a&c)^(b&c));
  h=g; g=f; f=e; e=d+first; d=c; c=b; b=a; a=first+second;
 }
 state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
 state[4]+=e; state[5]+=f; state[6]+=g; state[7]+=h;
}
// SHA-256 is serial within a message. Give independent extents independent
// warps so that a short target need not wait behind a multi-slot image.
__global__ void check(const __grid_constant__ IntegrityWave wave, Word* verified) {
 const auto id=blockIdx.x;
 const auto& job=wave.jobs[id];
 Word state[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
 unsigned long long bits=0;
 for (unsigned f=0;f<job.count;++f) {
  const auto& fragment=wave.fragments[job.first+f];
  bits+=8ULL*fragment.bytes;
  for (unsigned offset=0;offset<fragment.bytes/4;offset+=16) {
   Word block[16];
   #pragma unroll
   for (unsigned i=0;i<16;++i) block[i]=__byte_perm(fragment.words[offset+i],0,0x0123);
   compress(state,block);
  }
 }
 Word last[16]={0x80000000};
 last[14]=static_cast<Word>(bits>>32);
 last[15]=static_cast<Word>(bits);
 compress(state,last);
 Word mismatch=0;
 #pragma unroll
 for (unsigned i=0;i<32;++i) mismatch|=static_cast<unsigned char>(state[i/4]>>(24-8*(i&3)))^job.digest[i];
 verified[id] = mismatch ? 0U : 1U;
}
}  // namespace
cudaError_t verify_integrity(IntegrityWave wave, Word* verified, cudaStream_t stream) noexcept {
 if (!wave.count || wave.count>IntegrityWave::capacity || !verified || !stream) return cudaErrorInvalidValue;
 for (unsigned i=0;i<wave.count;++i) {
  const auto& job=wave.jobs[i];
  if (!job.count || job.first>=IntegrityWave::ranges || job.count>IntegrityWave::ranges-job.first) return cudaErrorInvalidValue;
  for (unsigned j=0;j<job.count;++j) {
   const auto& fragment=wave.fragments[job.first+j];
   if (!fragment.words || !fragment.bytes || fragment.bytes%64) return cudaErrorInvalidValue;
  }
 }
 check<<<wave.count,1,0,stream>>>(wave,verified);
 return cudaGetLastError();
}
}  // namespace mmltk::backend::data::detail
