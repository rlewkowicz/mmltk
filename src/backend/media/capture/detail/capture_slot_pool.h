#pragma once
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/status.h"
#include "src/common/system/numa_memory.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <atomic>
#include <memory>
#include <vector>
namespace mmltk::backend::media::capture::capture_internal {
enum class CaptureSlotPhase : std::uint8_t {
 kHardwareQueued = 0,
 kReplaceableFilled,
 kH2dActive,
 kCompletionPending,
 kRequeuePending,
 kOwnerRetained,
 kQuarantining,
 kQuarantined,
};
inline std::uint32_t CaptureSlotPhaseValue(const CaptureSlotPhase state) { return static_cast<std::uint32_t>(state); }
struct HostBuffer {
 std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> registered_storage;
 std::unique_ptr<mmltk::common::system::NumaMemory> storage;
 void* data = nullptr;
 std::size_t bytes = 0;
 bool pinned = false;
};
// The session holds its filled mutex for publication, checkout and return.
struct CaptureSlotPool {
 struct HostSlotRuntime {
  std::uint32_t slot_index = 0;
  const std::uint8_t* device_pixels{};
  const std::uint8_t* lease_data() const noexcept {
   return device_pixels ? device_pixels : static_cast<const std::uint8_t*>(capture_buffer.data);
  }
  HostBuffer capture_buffer;
  std::atomic<std::uint32_t> phase{CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued)};
  std::uint64_t sequence = 0;
  std::uint64_t capture_ns = 0;
  std::uint64_t produced_ns = 0;
  SourceArrival arrival{};
  bool short_frame = false;
  CaptureRegion region{};
 };
 std::vector<std::unique_ptr<HostSlotRuntime>> host_slots_;
 int replaceable_filled_index_=-1;
 std::uint32_t checked_out_host_slots_{};
 std::uint64_t next_frame_id_=1;
 enum class Publication { Accepted, Replaced, Occupied, Stale };
 bool writable(unsigned i) const noexcept {
  const auto phase=host_slots_[i]->phase.load(std::memory_order_acquire);
  return phase==CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued) || phase==CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending);
 }
 Publication publish_usb(unsigned i, SourceArrival arrival,CaptureRegion region,std::uint64_t& last,auto device_address) {
  if(arrival.ordinal<=last) return Publication::Stale;
  const bool replaced=replaceable_filled_index_>=0;
  if(!replaced && checked_out_host_slots_>=maximum_host_reads(host_slots_.size())) return Publication::Occupied;
  auto& slot=*host_slots_[i];
  slot.device_pixels=device_address();
  if(replaced) host_slots_[replaceable_filled_index_]->phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending),std::memory_order_release);
  slot.sequence=next_frame_id_++;slot.capture_ns=arrival.monotonic_ns;slot.produced_ns=0;
  slot.short_frame=false;slot.region=region;slot.arrival=arrival;
  last=arrival.ordinal;
  slot.phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kReplaceableFilled),std::memory_order_release);
  replaceable_filled_index_=static_cast<int>(i);
  return replaced?Publication::Replaced:Publication::Accepted;
 }
 Status take(FilledCaptureSlotLease& output,CaptureSessionIdentity identity,std::size_t bytes,std::size_t stride,std::uint32_t format,CaptureTransport transport) {
  if(replaceable_filled_index_<0) return {StatusCode::kNotReady,"no filled capture slot"};
  auto& slot=*host_slots_[replaceable_filled_index_];
  auto expected=CaptureSlotPhaseValue(CaptureSlotPhase::kReplaceableFilled);
  if(!slot.phase.compare_exchange_strong(expected,CaptureSlotPhaseValue(CaptureSlotPhase::kH2dActive),std::memory_order_acq_rel))
   return {StatusCode::kNotReady,"filled capture slot was replaced"};
  replaceable_filled_index_=-1;
  ++checked_out_host_slots_;
  output=FilledCaptureSlotLeaseAuthority::Create(identity,slot.slot_index,slot.sequence,slot.lease_data(),bytes,stride,format,slot.region,
          slot.capture_ns,slot.short_frame,slot.produced_ns,slot.arrival,transport);
  return {};
 }
 void finish_read(HostSlotRuntime& slot) noexcept {
  --checked_out_host_slots_;
  slot.phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending),std::memory_order_release);
 }
};
}
