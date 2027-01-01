#include "usb_vram_session.h"
#include <linux/usb/video.h>
#include <cuda_runtime.h>
#include <cooperative_groups.h>
#include <algorithm>
#include <cstddef>
#include <type_traits>

namespace mmltk::backend::media::capture::capture_internal {
namespace {
/// Read four little-endian UVC timing bytes on the device.
__device__ unsigned little(const std::uint8_t* p) {
  return p[0] | unsigned(p[1]) << 8 | unsigned(p[2]) << 16 | unsigned(p[3]) << 24;
}

/// Validate one transfer, update frame and payload boundaries and return the pixel length for
/// in-place compaction.
__device__ unsigned parse_chunk(UsbFrameLedger& f, const std::uint8_t* chunk, unsigned index,
                                unsigned& skip, unsigned& destination) {
  const auto actual = f.actual[index];
  if (f.diagnose && !f.observed_actual && actual) {
    f.observed_chunk = index;
    f.observed_actual = actual;
    for (unsigned j = 0; j < 12 && j < actual; ++j)
      f.observed_header[j / 4] |= unsigned(chunk[j]) << (8 * (j % 4));
  }
  skip = 0;
  destination = f.copied;
  if (actual > USB_VRAM_CHUNK || actual > f.maximum - f.payload) {
    f.bad = f.boundary_lost = true;
    f.payload = 0;
    return 0;
  }
  if (actual && !f.payload) {
    const unsigned flags = actual > 1 ? chunk[1] : 0;
    const bool pts = flags & UVC_STREAM_PTS, scr = flags & UVC_STREAM_SCR;
    const int fid = static_cast<int>(flags & UVC_STREAM_FID);
    skip = chunk[0];
    // A short USB completion ends this payload. The reviewed fixed-size
    // requests are larger than any UVC header and start on payload boundaries.
    if (skip > actual || skip < 2U + (pts ? 4U : 0U) + (scr ? 6U : 0U)) {
      f.bad = f.boundary_lost = true;
      f.flags = 0;
    } else {
      if (fid != f.fid) {
        if (f.fid >= 0) {
          ++f.discarded;
          f.previous = f.fid;
        }
        f.start_chunk = index;
        f.copied = destination = 0;
        f.fid = fid;
        f.eof = f.has_pts = f.has_scr = false;
        f.bad = f.boundary_lost || fid == f.previous;
        f.boundary_lost = false;
      } else if (f.eof)
        f.bad = true;
      f.flags = flags;
      if (flags & UVC_STREAM_ERR)
        f.bad = true;
      if (pts) {
        // Device timestamps can advance per payload. FID, EOF and byte count
        // establish frame identity independently of this timing observation.
        f.pts = little(chunk + 2);
        f.has_pts = true;
      }
      if (scr) {
        const auto* clock = chunk + 2 + (pts ? 4 : 0);
        f.scr = little(clock);
        f.sof = (clock[4] | unsigned(clock[5]) << 8) & 2047;
        f.has_scr = true;
      }
    }
  }
  const unsigned length = f.bad ? 0U : actual - skip;
  if (length > f.expected - destination || destination > index * USB_VRAM_CHUNK + skip)
    f.bad = true;
  if (!f.bad)
    f.copied += length;
  f.payload += actual;
  if (actual < USB_VRAM_CHUNK || f.payload == f.maximum) {
    if (f.payload && (f.flags & UVC_STREAM_EOF)) {
      f.eof = true;
      if (f.copied != f.expected)
        f.bad = true;
    }
    f.payload = 0;
  }
  return f.bad ? 0U : length;
}

/// Copy a whole number of aligned elements cooperatively across one thread block.
template <class Pixel>
__device__ void copy_chunk(const void* source, void* destination, unsigned length) {
  const auto* input = reinterpret_cast<const Pixel*>(source);
  auto* output = reinterpret_cast<Pixel*>(destination);
  const auto count = length / sizeof(Pixel);
  for (unsigned index = threadIdx.x; index < count; index += blockDim.x)
    output[index] = input[index];
}

/// Stage a chunk in shared memory before overwriting potentially overlapping input bytes.
template <class Pixel>
__device__ void move_chunk(const std::uint8_t* source, std::uint8_t* destination, unsigned length,
                           std::uint32_t* storage) {
  copy_chunk<Pixel>(source, storage, length);
  __syncthreads();
  copy_chunk<Pixel>(storage, destination, length);
}

/// Parse and compact outstanding requests in sequence using a single CUDA block.
__global__ void assemble(std::uint8_t* bytes, UsbFrameLedger* frame) {
  static_assert(std::is_trivially_copyable_v<UsbFrameLedger>);
  __shared__ unsigned skip, destination, length;
  __shared__ std::uint32_t pixels[USB_VRAM_CHUNK / sizeof(std::uint32_t)];
  alignas(UsbFrameLedger) __shared__ unsigned char metadata[sizeof(UsbFrameLedger)];
  auto& ledger = *reinterpret_cast<UsbFrameLedger*>(metadata);
  auto* original = reinterpret_cast<unsigned char*>(frame);
  copy_chunk<unsigned char>(original, metadata, sizeof(UsbFrameLedger));
  __syncthreads();
  // Parsing revisits compact control state for every request. Keep those
  // dependent loads on-chip and publish it once after the ordered writes.
  for (unsigned i = ledger.processed; i < ledger.count; ++i) {
    auto* chunk = bytes + std::size_t{i} * USB_VRAM_CHUNK;
    if (!threadIdx.x)
      length = parse_chunk(ledger, chunk, i, skip, destination);
    __syncthreads();
    const auto alignment = reinterpret_cast<std::uintptr_t>(chunk + skip) |
                           reinterpret_cast<std::uintptr_t>(bytes + destination) | length;
    if (!(alignment % sizeof(std::uint32_t)))
      move_chunk<std::uint32_t>(chunk + skip, bytes + destination, length, pixels);
    else
      move_chunk<std::uint8_t>(chunk + skip, bytes + destination, length, pixels);
    __syncthreads();
    if (!threadIdx.x)
      ledger.processed = i + 1;
    // All warps must observe this frame state before the parser can mutate
    // it for the next request. A barrier followed by separate loads races
    // a fast warp's next parse against slower warps' completion decision.
    if (__syncthreads_and(ledger.eof && !ledger.bad))
      break;
  }
  __syncthreads();
  copy_chunk<unsigned char>(metadata, original, sizeof(UsbFrameLedger));
}

/// Parse headers once and move chunks in grid-synchronized waves that preserve unread source data.
__global__ void assemble_parallel(std::uint8_t* bytes, UsbFrameAssembly* state) {
  const auto grid = cooperative_groups::this_grid();
  __shared__ std::uint8_t headers[UsbFrameLedger::capacity][12];
  alignas(UsbFrameLedger) __shared__ unsigned char metadata[sizeof(UsbFrameLedger)];
  __shared__ std::uint32_t pixels[USB_VRAM_CHUNK / sizeof(std::uint32_t)];
  if (!blockIdx.x) {
    auto& ledger = *reinterpret_cast<UsbFrameLedger*>(metadata);
    auto* original = reinterpret_cast<unsigned char*>(&state->ledger);
    copy_chunk<unsigned char>(original, metadata, sizeof(UsbFrameLedger));
    __syncthreads();
    for (unsigned i = ledger.processed + threadIdx.x; i < ledger.count; i += blockDim.x)
      for (unsigned j = 0; j < sizeof(headers[0]); ++j)
        headers[i][j] = j < ledger.actual[i] ? bytes[std::size_t{i} * USB_VRAM_CHUNK + j] : 0;
    __syncthreads();
    if (!threadIdx.x) {
      const auto discarded = ledger.discarded;
      state->first = ledger.processed;
      for (unsigned i = ledger.processed; i < ledger.count; ++i) {
        auto& chunk = state->chunks[i];
        chunk.length = parse_chunk(ledger, headers[i], i, chunk.skip, chunk.destination);
        ledger.processed = i + 1;
        if (ledger.eof && !ledger.bad)
          break;
      }
      // A newer FID supersedes an incomplete predecessor. Its writes start at
      // zero; omit the predecessor's now-discarded writes rather than race them.
      if (ledger.discarded != discarded)
        state->first = ledger.start_chunk;
      state->last = ledger.processed;
    }
    __syncthreads();
    copy_chunk<unsigned char>(metadata, original, sizeof(UsbFrameLedger));
  }
  grid.sync();
  // Every block snapshots one request in shared memory before any block
  // writes. Ascending waves cannot overwrite a future source request because
  // compaction only moves bytes toward the beginning of this same slot.
  for (unsigned wave = state->first; wave < state->last; wave += gridDim.x) {
    const unsigned i = wave + blockIdx.x;
    const auto chunk = i < state->last ? state->chunks[i] : UsbFrameAssembly::Chunk{};
    const auto* source =
        i < state->last ? bytes + std::size_t{i} * USB_VRAM_CHUNK + chunk.skip : bytes;
    auto* destination = bytes + chunk.destination;
    const auto alignment = reinterpret_cast<std::uintptr_t>(source) |
                           reinterpret_cast<std::uintptr_t>(destination) | chunk.length;
    const bool words = !(alignment % sizeof(std::uint32_t));
    if (words)
      copy_chunk<std::uint32_t>(source, pixels, chunk.length);
    else
      copy_chunk<std::uint8_t>(source, pixels, chunk.length);
    grid.sync();
    if (words)
      copy_chunk<std::uint32_t>(pixels, destination, chunk.length);
    else
      copy_chunk<std::uint8_t>(pixels, destination, chunk.length);
    grid.sync();
  }
}
}  // namespace

cudaError_t usb_frame_compaction_blocks(unsigned* blocks) {
  if (!blocks)
    return cudaErrorInvalidValue;
  *blocks = 1;
  int device{}, supported{}, multiprocessors{}, occupancy{};
  auto status = cudaGetDevice(&device);
  if (status != cudaSuccess)
    return status;
  status = cudaDeviceGetAttribute(&supported, cudaDevAttrCooperativeLaunch, device);
  if (status != cudaSuccess || !supported)
    return status;
  status = cudaDeviceGetAttribute(&multiprocessors, cudaDevAttrMultiProcessorCount, device);
  if (status != cudaSuccess)
    return status;
  status = cudaOccupancyMaxActiveBlocksPerMultiprocessor(&occupancy, assemble_parallel, 256, 0);
  if (status != cudaSuccess)
    return status;
  if (occupancy > 0)
    *blocks = std::min(unsigned(multiprocessors), UsbFrameLedger::capacity);
  return cudaSuccess;
}

cudaError_t compact_usb_frame(std::uint8_t* bytes, UsbFrameAssembly* device, UsbFrameLedger* host,
                              unsigned blocks, cudaStream_t stream) {
  if (!bytes || !device || !host || !blocks || blocks > UsbFrameLedger::capacity ||
      !host->maximum || host->maximum % USB_VRAM_CHUNK || host->payload >= host->maximum ||
      !host->expected || host->expected > USB_VRAM_SLOT_BYTES ||
      host->count > UsbFrameLedger::capacity || host->processed >= host->count ||
      host->copied > host->expected)
    return cudaErrorInvalidValue;
  // The tail round can contain only one or two USB completions. Launch
  // only enough resident blocks to move those requests.
  blocks = std::min(blocks, host->count - host->processed);
  auto status =
      cudaMemcpyAsync(&device->ledger, host, sizeof(*host), cudaMemcpyHostToDevice, stream);
  if (status != cudaSuccess)
    return status;
  if (blocks == 1) {
    assemble<<<1, 512, 0, stream>>>(bytes, &device->ledger);
    status = cudaGetLastError();
  } else {
    void* arguments[]{static_cast<void*>(&bytes), static_cast<void*>(&device)};
    status = cudaLaunchCooperativeKernel(reinterpret_cast<const void*>(assemble_parallel),
                                         dim3(blocks), dim3(256), arguments, 0, stream);
  }
  return status == cudaSuccess
             ? cudaMemcpyAsync(host, &device->ledger, sizeof(*host), cudaMemcpyDeviceToHost, stream)
             : status;
}
}  // namespace mmltk::backend::media::capture::capture_internal
