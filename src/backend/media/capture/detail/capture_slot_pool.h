#pragma once
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/status.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
namespace mmltk::backend::media::capture::capture_internal {
std::uint64_t NowNs();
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
// The sole capture producer assigns order before rate or storage admission.
// A DMA completion may publish later. SourceArrival observes that original order.
class CaptureSlotPool final {
 struct SourceFrame {
  std::uint64_t order{}, received_ns{}, ingress_ns{};
  SourceArrival arrival(CaptureSessionIdentity identity) const noexcept { return {identity.session, order, received_ns, ingress_ns}; }
 };

public:
 struct Layout {
  CaptureSessionIdentity identity{};
  std::size_t bytes{}, stride{};
  std::uint32_t format{};
  CaptureRegion region{};
  CaptureTransport transport{};
  static Layout for_pixels(CaptureSessionIdentity identity, const CaptureFormatInfo& format, CaptureTransport transport) noexcept {
   const auto pixels = format.pixels();
   return {identity, pixels.bytes, pixels.stride, pixels.format, {.width = format.width, .height = format.height}, transport};
  }
 };
 struct Slot {
  std::atomic<std::uint32_t> phase{CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued)};
  frameworks::gpu::DmaImageRead retained{};
  frameworks::gpu::DeviceDmaPool::Lease conversion;
  std::uint32_t index() const noexcept { return slot_index; }
  std::uint64_t sequence() const noexcept { return publication; }
  std::uint64_t producer_timestamp_ns() const noexcept { return produced_ns; }
  const std::uint8_t* data() const noexcept { return pixels; }

 private:
  friend class CaptureSlotPool;
  std::uint32_t slot_index{};
  const std::uint8_t* pixels{};
  SourceFrame source{};
  std::uint64_t publication{}, produced_ns{};
  bool short_frame{};
 };
 enum class Publication { Accepted, Replaced, Occupied, Stale, Failed };
 struct Published {
  Publication outcome;
  Status status{};
 };
 // Configure and clear under the session's filled mutex. Storage is admitted by its transport.
 void configure(std::uint32_t count, Layout layout) {
  auto records = count ? std::make_unique<Slot[]>(count) : nullptr;
  for (std::uint32_t i = 0; i < count; ++i) records[i].slot_index = i;
  records_ = std::move(records);
  count_ = count;
  layout_ = layout;
  filled_.reset();
  checked_out_ = 0;
  source_order_ = last_published_order_ = publication_sequence_ = 0;
 }
 std::uint32_t size() const noexcept { return count_; }
 const Layout& layout() const noexcept { return layout_; }
 std::span<Slot> slots() const noexcept { return {records_.get(), count_}; }
 Slot& operator[](std::uint32_t i) const noexcept { return records_[i]; }
 std::uint32_t checked_out() const noexcept { return checked_out_; }
 [[nodiscard]] SourceArrival arrival(std::uint32_t index) const noexcept { return index < count_ ? records_[index].source.arrival(layout_.identity) : SourceArrival{}; }
 SourceArrival record_arrival(std::optional<std::uint32_t> target, std::uint64_t received_ns, const SourceArrivalListener& listener, std::uint64_t ingress_ns = 0) {
  const SourceFrame source{++source_order_, received_ns, ingress_ns};
  if (target) records_[*target].source = source;
  const auto observed = source.arrival(layout_.identity);
  if (listener) listener(observed);
  return observed;
 }
 // Only the producer rewrites these identities. Notify after dropping the
 // filled mutex and before the producer recycles the displaced slot.
 void observe_replacement(SourceReplacementListener listener, std::uint32_t displaced, std::uint32_t successor) const noexcept {
  if (listener) listener(arrival(displaced), records_[displaced].produced_ns, records_[displaced].publication, arrival(successor));
 }
 bool writable(std::uint32_t i) const noexcept {
  const auto phase = records_[i].phase.load(std::memory_order_acquire);
  return phase == CaptureSlotPhaseValue(CaptureSlotPhase::kHardwareQueued) || phase == CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending);
 }
 // Publication, withdrawal, checkout and return share the session's filled mutex.
 // A displaced slot is withdrawn before the transport releases the lock for QBUF.
 std::optional<std::uint32_t> withdraw() noexcept {
  auto old = std::exchange(filled_, std::nullopt);
  if (old) {
   records_[*old].retained = {};
   records_[*old].conversion = {};
  }
  if (old) records_[*old].phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kRequeuePending), std::memory_order_release);
  return old;
 }
 Published publish(std::uint32_t index, std::uint64_t produced_ns, bool short_frame, auto pixels, auto displace) {
  if (index >= count_ || !writable(index)) return {Publication::Failed, {StatusCode::kInternalError, "capture publication has conflicting slot custody"}};
  auto& slot = records_[index];
  if (slot.source.order <= last_published_order_) return {Publication::Stale};
  if (!filled_ && checked_out_ >= maximum_host_reads(count_)) return {Publication::Occupied};
  const auto* address = pixels();
  auto old = withdraw();
  if (old) {
   auto status = displace(*old);
   if (!status.ok()) return {Publication::Failed, std::move(status)};
  }
  slot.pixels = address;
  slot.publication = ++publication_sequence_;
  slot.produced_ns = produced_ns;
  slot.short_frame = short_frame;
  last_published_order_ = slot.source.order;
  slot.phase.store(CaptureSlotPhaseValue(CaptureSlotPhase::kReplaceableFilled), std::memory_order_release);
  filled_ = index;
  return {old ? Publication::Replaced : Publication::Accepted};
 }
 Status take(FilledCaptureSlotLease& output) {
  if (!filled_) return {StatusCode::kNotReady, "no filled capture slot"};
  auto& slot = records_[*filled_];
  auto expected = CaptureSlotPhaseValue(CaptureSlotPhase::kReplaceableFilled);
  if (!slot.phase.compare_exchange_strong(expected, CaptureSlotPhaseValue(CaptureSlotPhase::kH2dActive), std::memory_order_acq_rel)) return {StatusCode::kNotReady, "filled capture slot was replaced"};
  filled_.reset();
  ++checked_out_;
  output = FilledCaptureSlotLeaseAuthority::Create(layout_.identity, slot.slot_index, slot.publication, slot.pixels, layout_.bytes, layout_.stride, layout_.format, layout_.region,
   slot.source.received_ns, slot.short_frame, slot.produced_ns, slot.source.arrival(layout_.identity), layout_.transport);
  FilledCaptureSlotLeaseAuthority::Attach(output, std::move(slot.retained), std::move(slot.conversion));
  return {};
 }
 void finish_read(Slot& slot, CaptureSlotPhase next = CaptureSlotPhase::kRequeuePending) noexcept {
  --checked_out_;
  slot.phase.store(CaptureSlotPhaseValue(next), std::memory_order_release);
 }

private:
 std::unique_ptr<Slot[]> records_;
 Layout layout_{};
 std::uint32_t count_{}, checked_out_{};
 std::optional<std::uint32_t> filled_;
 std::uint64_t source_order_{}, last_published_order_{}, publication_sequence_{};
};
}  // namespace mmltk::backend::media::capture::capture_internal
