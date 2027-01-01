#include "detail/tensor_integrity.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "loading/compiled_slice.h"
#include "loading/compiled_slice_integrity.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include <cstdint>
#include <cuda_runtime.h>

namespace mmltk::backend::data {
namespace {
/// Use unsigned 32-bit words for device-side integrity checks.
using Word = std::uint32_t;
/// Supply the fixed SHA-256 round constants to the device verifier.
__constant__ Word rounds[] = {
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

/// Rotate a checksum word by the requested bit count.
__device__ __forceinline__ Word rotate(Word x, unsigned r) {
  return __funnelshift_r(x, x, r);
}

/// Accumulate a complete message block into the running digest.
__device__ __forceinline__ void compress(Word* state, Word* w) {
  Word a = state[0], b = state[1], c = state[2], d = state[3], e = state[4], f = state[5],
       g = state[6], h = state[7];
#pragma unroll
  for (unsigned i = 0; i < 64; ++i) {
    if (i >= 16) {
      const Word x = w[(i + 1) & 15], y = w[(i + 14) & 15];
      w[i & 15] += (rotate(x, 7) ^ rotate(x, 18) ^ (x >> 3)) + w[(i + 9) & 15] +
                   (rotate(y, 17) ^ rotate(y, 19) ^ (y >> 10));
    }
    const Word first = h + (rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25)) + ((e & f) ^ (~e & g)) +
                       rounds[i] + w[i & 15];
    const Word second =
        (rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g;
    g = f;
    f = e;
    e = d + first;
    d = c;
    c = b;
    b = a;
    a = first + second;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

/// Feed one calibration byte into the current block and process full blocks.
__device__ __forceinline__ void append(CalibrationHash& state, std::uint8_t value) {
  const auto offset = static_cast<unsigned>(state.length++ & 63U);
  auto& word = state.block[offset / 4];
  if (!(offset & 3U))
    word = 0;
  word |= static_cast<Word>(value) << (24 - (offset & 3U) * 8);
  if (offset == 63)
    compress(state.hash, state.block);
}

/// Extend calibration identity with the row prefix and pixels, initializing or finalizing only at
/// the requested boundaries.
__global__ void append_row(CalibrationHash* output, CalibrationPrefix prefix, CompiledSlice image,
                           bool first, bool final) {
  CalibrationHash state{{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c,
                         0x1f83d9ab, 0x5be0cd19}};
  if (!first)
    state = *output;
  for (unsigned i = 0; i < prefix.count; ++i)
    append(state, prefix.bytes[i]);
  for (unsigned i = 0; i < image.bytes; ++i)
    append(state, *image.at(i));
  if (final) {
    const auto bits = state.length * 8;
    append(state, 0x80);
    while ((state.length & 63) != 56)
      append(state, 0);
    for (int shift = 56; shift >= 0; shift -= 8)
      append(state, static_cast<std::uint8_t>(bits >> shift));
    for (unsigned i = 0; i < 32; ++i)
      state.digest[i] = static_cast<std::uint8_t>(state.hash[i / 4] >> (24 - (i & 3) * 8));
  }
  *output = state;
}

/// Record the earliest row containing a nonfinite pixel in the shared result.
__global__ void finite_row(CompiledSlice image, unsigned row, unsigned* result) {
  const unsigned element = blockIdx.x * blockDim.x + threadIdx.x;
  if (element < image.bytes / sizeof(float) && !isfinite(image.pixel(element)))
    atomicMin(result, row);
}

/// Check independent payload extents in parallel and write one match flag per expected digest.
__global__ void check(const __grid_constant__ detail::IntegrityWave wave, Word* verified) {
  const auto id = blockIdx.x;
  const auto& job = wave.jobs[id];
  Word state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  unsigned long long bits = 0;
  for (unsigned f = 0; f < job.count; ++f) {
    const auto& fragment = wave.fragments[job.first + f];
    bits += 8ULL * fragment.bytes;
    for (unsigned offset = 0; offset < fragment.bytes / 4; offset += 16) {
      Word block[16];
#pragma unroll
      for (unsigned i = 0; i < 16; ++i)
        block[i] = __byte_perm(fragment.words[offset + i], 0, 0x0123);
      compress(state, block);
    }
  }
  Word last[16] = {0x80000000};
  last[14] = static_cast<Word>(bits >> 32);
  last[15] = static_cast<Word>(bits);
  compress(state, last);
  Word mismatch = 0;
#pragma unroll
  for (unsigned i = 0; i < 32; ++i)
    mismatch |= static_cast<unsigned char>(state[i / 4] >> (24 - 8 * (i & 3))) ^ job.digest[i];
  verified[id] = mismatch ? 0U : 1U;
}
}  // namespace

cudaError_t append_calibration(CalibrationHash* hash, CalibrationPrefix prefix, CompiledSlice image,
                               bool first, bool final, cudaStream_t stream) noexcept {
  if (!hash || prefix.count > sizeof(prefix.bytes) || !image.bytes ||
      image.bytes > frameworks::gpu::kDmaSourceBytes)
    return cudaErrorInvalidValue;
  append_row<<<1, 1, 0, stream>>>(hash, prefix, image, first, final);
  return cudaGetLastError();
}

cudaError_t check_calibration(CompiledSlice image, unsigned row, unsigned* result,
                              cudaStream_t stream) noexcept {
  if (!result || !image.bytes || image.bytes % 4 || image.bytes > frameworks::gpu::kDmaSourceBytes)
    return cudaErrorInvalidValue;
  constexpr auto threads = frameworks::gpu::launch::kDefaultLinearThreads;
  finite_row<<<frameworks::gpu::launch::linear_blocks_for(image.bytes / sizeof(float), threads),
               threads, 0, stream>>>(image, row, result);
  return cudaGetLastError();
}

namespace detail {
cudaError_t verify_integrity(IntegrityWave wave, Word* verified, cudaStream_t stream) noexcept {
  if (!wave.count || wave.count > IntegrityWave::capacity || !verified || !stream)
    return cudaErrorInvalidValue;
  for (unsigned i = 0; i < wave.count; ++i) {
    const auto& job = wave.jobs[i];
    if (!job.count || job.first >= IntegrityWave::ranges ||
        job.count > IntegrityWave::ranges - job.first)
      return cudaErrorInvalidValue;
    for (unsigned j = 0; j < job.count; ++j) {
      const auto& fragment = wave.fragments[job.first + j];
      if (!fragment.words || !fragment.bytes || fragment.bytes % 64)
        return cudaErrorInvalidValue;
    }
  }
  check<<<wave.count, 1, 0, stream>>>(wave, verified);
  return cudaGetLastError();
}
}  // namespace detail
}  // namespace mmltk::backend::data
