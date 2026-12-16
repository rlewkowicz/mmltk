#include "detail/usb_vram_session.h"
#include <linux/usb/video.h>
#include <cuda_runtime.h>
#include <cstddef>
namespace mmltk::backend::media::capture::capture_internal {
namespace {
__device__ unsigned little(const std::uint8_t* p) { return p[0] | unsigned(p[1]) << 8 | unsigned(p[2]) << 16 | unsigned(p[3]) << 24; }
// A single cooperative block consumes ascending tiles. All lanes load a
// tile before any store. Output never advances past the source, even for
// tiny shifts or short packets. No cross-block read-after-write dependency.
__device__ unsigned parse_chunk(UsbFrameLedger& f, const std::uint8_t* chunk, unsigned index, unsigned& skip, unsigned& destination) {
 const auto actual = f.actual[index];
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
   if (flags & UVC_STREAM_ERR) f.bad = true;
   if (pts) {
    const auto value = little(chunk + 2);
    if (f.has_pts && value != f.pts) f.bad = true;
    f.pts = value;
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
 if (length > f.expected - destination || destination > index * USB_VRAM_CHUNK + skip) f.bad = true;
 if (!f.bad) f.copied += length;
 f.payload += actual;
 if (actual < USB_VRAM_CHUNK || f.payload == f.maximum) {
  if (f.payload && (f.flags & UVC_STREAM_EOF)) {
   f.eof = true;
   if (f.copied != f.expected) f.bad = true;
  }
  f.payload = 0;
 }
 return f.bad ? 0U : length;
}
__global__ void assemble(std::uint8_t* bytes, UsbFrameLedger* frame) {
 __shared__ unsigned skip, destination, length;
 const unsigned first = frame->processed;
 __syncthreads();
 for (unsigned i = first; i < frame->count; ++i) {
  auto* chunk = bytes + std::size_t{i} * USB_VRAM_CHUNK;
  if (!threadIdx.x) length = parse_chunk(*frame, chunk, i, skip, destination);
  __syncthreads();
  for (unsigned tile = 0; tile < length; tile += blockDim.x) {
   unsigned index = tile + threadIdx.x;
   const std::uint8_t pixel = index < length ? chunk[skip + index] : 0;
   __syncthreads();
   if (index < length) bytes[destination + index] = pixel;
   __syncthreads();
  }
  __syncthreads();
  if (!threadIdx.x) frame->processed = i + 1;
  __syncthreads();
  if (frame->eof && !frame->bad) break;
 }
}
}  // namespace
cudaError_t compact_usb_frame(std::uint8_t* bytes, UsbFrameLedger* device, UsbFrameLedger* host, cudaStream_t stream) {
 if (!bytes || !device || !host || !host->maximum || host->maximum % USB_VRAM_CHUNK || host->payload >= host->maximum || !host->expected || host->expected > USB_VRAM_SLOT_BYTES ||
     host->count > UsbFrameLedger::capacity || host->processed >= host->count || host->copied > host->expected)
  return cudaErrorInvalidValue;
 auto status = cudaMemcpyAsync(device, host, sizeof(*host), cudaMemcpyHostToDevice, stream);
 if (status != cudaSuccess) return status;
 assemble<<<1, 512, 0, stream>>>(bytes, device);
 status = cudaGetLastError();
 return status == cudaSuccess ? cudaMemcpyAsync(host, device, sizeof(*host), cudaMemcpyDeviceToHost, stream) : status;
}
}  // namespace mmltk::backend::media::capture::capture_internal
