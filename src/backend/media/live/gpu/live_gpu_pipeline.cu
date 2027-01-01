#include "live_gpu_publication.h"
#include <cuda_runtime.h>

namespace mmltk::backend::media::live::detail {
namespace {
/// Read the GPU global timer in nanoseconds for device-side observations.
__device__ std::uint64_t clock_ns() {
  unsigned long long time;
  asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(time));
  return time;
}

/// Publish immutable source identity, optional visibility time and the ticket seen while advancing
/// the newest ready ordinal.
__global__ void produce(DeviceFrameGeneration* slot, DeviceFrameGeneration frame, bool observe) {
  if (observe)
    frame.visible = clock_ns();
  if (frame.source && frame.session && frame.ordinal) {
    atomicMax(&frame.admission->newest, static_cast<unsigned long long>(frame.ordinal));
    frame.ticket = atomicAdd(&frame.admission->ticket, 0ULL);
  }
  *slot = frame;
}

/// Initialize the consumer receipt for a session and configuration before exposing its ticket to
/// producers.
__global__ void arm(DeviceFrameContinuation* lane, DeviceFrameAdmission* admission,
                    unsigned long long ticket, std::uint64_t session, std::uint64_t after,
                    std::uint64_t configuration) {
  *lane = {};
  lane->session = session;
  lane->after = after;
  lane->configuration = configuration;
  lane->admission = admission;
  lane->ticket = ticket;
  atomicExch(&admission->ticket, ticket);
}

/// Clear only the matching outstanding ticket so a newer admission survives withdrawal.
__global__ void withdraw(DeviceFrameAdmission* admission, unsigned long long ticket) {
  atomicCAS(&admission->ticket, ticket, 0ULL);
}

/// Check generation, freshness and ticket ownership before launching the child graph and record
/// issue before the child can finish.
__global__ void dispatch(DeviceFrameContinuation* lane, std::uint64_t configuration,
                         cudaGraphExec_t graph) {
  /// Selects cancellation, supersession, issue or launch failure in the device receipt.
  using enum DeviceFrameDisposition;
  lane->disposition = Cancelled;
  if (!lane->publication || lane->configuration != configuration || !lane->ticket)
    return;
  const auto ready = *lane->publication;
  if (!ready.source || ready.admission != lane->admission || !ready.ordinal ||
      ready.session != lane->session)
    return;
  lane->disposition = Superseded;
  if (ready.ordinal <= lane->after || atomicAdd(&ready.admission->newest, 0ULL) != ready.ordinal)
    return;
  if (ready.ticket != lane->ticket ||
      atomicCAS(&ready.admission->ticket, ready.ticket, 0ULL) != ready.ticket) {
    lane->disposition = Cancelled;
    return;
  }
  lane->source = ready.source;
  lane->ordinal = ready.ordinal;
  lane->issued = ready.ordinal;
  lane->disposition = Issued;
  // The child may run before this kernel returns. Its completion is the
  // only writer of Completed. Do not stamp Issued after submission.
  const auto status = cudaGraphLaunch(graph, cudaStreamGraphFireAndForget);
  if (status != cudaSuccess) {
    lane->status = status;
    lane->disposition = Failed;
  }
}

/// Mark the accepted ordinal complete after every selected detection branch has finished.
__global__ void complete(DeviceFrameContinuation* publication) {
  publication->completed = publication->ordinal;
  publication->disposition = DeviceFrameDisposition::Completed;
}

/// Fold one initialized plane into a setup comparison value on the GPU without copying masks or
/// joints to the host.
__global__ void fingerprint_plane(const std::uint8_t* source, std::size_t bytes,
                                  std::uint64_t* digest) {
  __shared__ std::uint64_t values[256];
  const auto lane = threadIdx.x;
  auto hash = std::uint64_t{lane} + 1;
  for (std::size_t i = lane; i < bytes; i += blockDim.x)
    hash = (hash ^ source[i]) * 1099511628211ULL;
  values[lane] = hash;
  __syncthreads();
  for (unsigned distance = blockDim.x / 2; distance; distance /= 2) {
    if (lane < distance)
      values[lane] = values[lane] * 1099511628211ULL + values[lane + distance];
    __syncthreads();
  }
  if (!lane)
    *digest = (*digest ^ bytes) * 1099511628211ULL + values[0];
}

/// Write a device timestamp when enabled and optionally copy the producer's visibility time.
__global__ void stamp(std::uint64_t* destination, const std::uint64_t* ready,
                      std::uint64_t* visible, const bool* enabled) {
  if (enabled && !*enabled)
    return;
  *destination = clock_ns();
  if (visible)
    *visible = ready ? *ready : 0;
}
}  // namespace

cudaError_t fingerprint(const void* source, std::size_t bytes, std::uint64_t* digest,
                        cudaStream_t stream) {
  fingerprint_plane<<<1, 256, 0, stream>>>(static_cast<const std::uint8_t*>(source), bytes, digest);
  return cudaPeekAtLastError();
}

cudaError_t prepare_frame_publication() {
  cudaFuncAttributes attributes{};
  return cudaFuncGetAttributes(&attributes, produce);
}

cudaError_t produce_frame(DeviceFrameGeneration* slot, DeviceFrameGeneration frame, bool observe,
                          cudaStream_t stream) {
  produce<<<1, 1, 0, stream>>>(slot, frame, observe);
  return cudaPeekAtLastError();
}

cudaError_t arm_frame(DeviceFrameContinuation* lane, DeviceFrameAdmission* admission,
                      unsigned long long ticket, std::uint64_t session, std::uint64_t after,
                      std::uint64_t configuration, cudaStream_t stream) {
  arm<<<1, 1, 0, stream>>>(lane, admission, ticket, session, after, configuration);
  return cudaPeekAtLastError();
}

cudaError_t withdraw_frame(DeviceFrameAdmission* admission, unsigned long long ticket,
                           cudaStream_t stream) {
  withdraw<<<1, 1, 0, stream>>>(admission, ticket);
  return cudaPeekAtLastError();
}

cudaError_t dispatch_frame(DeviceFrameContinuation* publication, std::uint64_t configuration,
                           cudaGraphExec_t graph, cudaStream_t stream) {
  dispatch<<<1, 1, 0, stream>>>(publication, configuration, graph);
  return cudaPeekAtLastError();
}

cudaError_t complete_frame(DeviceFrameContinuation* publication, cudaStream_t stream) {
  complete<<<1, 1, 0, stream>>>(publication);
  return cudaPeekAtLastError();
}

cudaError_t stamp_frame(std::uint64_t* time, cudaStream_t stream, const std::uint64_t* ready,
                        std::uint64_t* visible, const bool* enabled) {
  stamp<<<1, 1, 0, stream>>>(time, ready, visible, enabled);
  return cudaPeekAtLastError();
}
}  // namespace mmltk::backend::media::live::detail
