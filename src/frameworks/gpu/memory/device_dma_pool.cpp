#include "device_dma_pool.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <linux/futex.h>
#include <sys/inotify.h>
#include <sys/eventfd.h>
#include <poll.h>
#include <sys/syscall.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/detail/dma_receipt_watch.h"
#include "src/frameworks/gpu/memory/device_dma_buffer.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::frameworks::gpu {
namespace {
using common::io::ScopedFd;
constexpr std::uint32_t kRanges = 16;
constexpr std::uint32_t kWriting = 1U << 31;
constexpr std::uint32_t kPublished = 1U << 30;
constexpr std::uint32_t kReaders = kPublished - 1;
constexpr std::uint32_t kClosed = kWriting | kPublished;
static_assert(std::atomic<std::uint32_t>::is_always_lock_free && std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(kDmaSlots * kRanges <= 256);
struct Range final {
 std::atomic<std::uint32_t> state{};
 std::atomic<std::uint64_t> publication{};
 alignas(4) std::uint32_t changed{};
 DmaGrant grant{};

 // One exclusive editor per range. Use a shared futex because the final
 // reader can retire in a different process and CUDA context.
 void WakeEditor() noexcept {
  std::atomic_ref(changed).fetch_add(1, std::memory_order_release);
  static_cast<void>(::syscall(SYS_futex, &changed, FUTEX_WAKE, 1));
 }
 void ReleaseReader() noexcept {
  if (state.fetch_sub(1, std::memory_order_release) == kClosed + 1) WakeEditor();
 }
};
struct alignas(64) Slot final {
 std::array<Range, kRanges> ranges{};
};
// The sealed shared file contains control only. A dead writer leaves an
// inaccessible grant, never a timeout-based transfer to another process.
struct Control final {
 DmaBacking backing{};
 std::atomic<std::uint64_t> generation{};
 std::atomic<std::uint64_t> latest{}, producer{};
 std::atomic<std::uint32_t> failure{};
 alignas(4) std::uint32_t changed{};
 alignas(4) std::uint32_t progress{};
 alignas(4) std::uint32_t admission{};
 void CloseAdmission() noexcept {
  std::atomic_ref(admission).store(3);
  static_cast<void>(::syscall(SYS_futex,&admission,FUTEX_WAKE,std::numeric_limits<int>::max()));
 }
 std::atomic<std::uint32_t> waiting{};
 void WakeProgress() noexcept {
  std::atomic_ref(progress).fetch_add(1);
  if (!waiting.load()) return;
  static_cast<void>(::syscall(SYS_futex, &progress, FUTEX_WAKE, std::numeric_limits<int>::max()));
 }
 void WakeDrain() noexcept {
  std::atomic_ref(changed).fetch_add(1, std::memory_order_release);
  static_cast<void>(::syscall(SYS_futex, &changed, FUTEX_WAKE, std::numeric_limits<int>::max()));
 }
 std::atomic<std::uint32_t> capture_windows{};
 std::array<Slot, kDmaSlots> slots{};
};
// Only admission scans serialize. Completions, callbacks and editor retirement
// never enter this section. 0 idle, 1 held, 2 contended, 3 terminal.
struct AdmissionGuard final {
 Control& owner;
 bool held{};
 explicit AdmissionGuard(Control& control) noexcept : owner(control) {
  auto word=std::atomic_ref(owner.admission);
  std::uint32_t observed=0;
  if (word.compare_exchange_strong(observed,1)) { held=true; return; }
  for (;;) {
   if (observed==3) return;
   if (!word.compare_exchange_strong(observed,2)) continue;
   if (!observed) { held=true; return; }
   if (::syscall(SYS_futex,&owner.admission,FUTEX_WAIT,2,nullptr)<0 && errno!=EINTR && errno!=EAGAIN) {
    owner.CloseAdmission();
    owner.WakeProgress();
    return;
   }
   observed=word.load();
  }
 }
 ~AdmissionGuard() {
  if (!held) return;
  auto word=std::atomic_ref(owner.admission);
  std::uint32_t prior=1;
  if (word.compare_exchange_strong(prior,0)) return;
  if (prior==2 && word.compare_exchange_strong(prior,0)) static_cast<void>(::syscall(SYS_futex,&owner.admission,FUTEX_WAKE,1));
 }
};
std::uint64_t token(const DmaTicket& ticket) noexcept {
 return (ticket.generation << 8U) | (ticket.slot * kRanges + ticket.range);
}
bool acquire_reader(Range& range) noexcept {
 auto value = range.state.load(std::memory_order_acquire);
 while ((value & ~kReaders) == kPublished && (value & kReaders) != kReaders) {
  if (range.state.compare_exchange_weak(value, value + 1, std::memory_order_acquire)) return true;
 }
 return false;
}
ScopedFd duplicate(int descriptor) {
 ScopedFd result(::fcntl(descriptor, F_DUPFD_CLOEXEC, 3));
 if (result.get() < 0) throw std::system_error(errno, std::generic_category(), "duplicate DMA handle");
 return result;
}
}  // namespace

detail::DmaReceiptWatch::DmaReceiptWatch(const char* path) : changes_(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)) {
 if (::inotify_add_watch(changes_.get(), path, IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_MODIFY | IN_DONT_FOLLOW) < 0)
  throw std::system_error(errno, std::generic_category(), "observe DMA verification");
}
bool detail::DmaReceiptWatch::changed() const noexcept {
 pollfd event{descriptor(), POLLIN, 0};
 return ::poll(&event, 1, 0) != 0;
}
std::uint32_t DmaRequest::placement_alignment() const noexcept { return std::max(alignment, view.shape.element_bytes()); }
bool DmaRequest::valid() const noexcept {
 if (!padded_bytes || padded_bytes > kDmaSlotBytes || !std::has_single_bit(alignment) || kDmaSlotBytes % alignment ||
     padded_bytes % alignment || !view.fits(padded_bytes) || view.offset % placement_alignment() ||
     !key.useful_bytes || key.useful_bytes > padded_bytes || !key.generation ||
     key.extent > std::numeric_limits<std::uint64_t>::max() - padded_bytes) return false;
 const auto& shape = view.shape;
 const auto plane = std::uint64_t{shape.width} * shape.height * shape.element_bytes();
 const auto useful = shape.layout == SourceLayout::Nv12 ? plane + plane / 2 :
  (shape.layout == SourceLayout::Packed || shape.layout == SourceLayout::Planar ? plane * 3 : plane);
 if (useful > key.useful_bytes) return false;
 if (cache && (std::ranges::all_of(key.object, [](auto byte) { return byte == 0; }) || producer_epoch)) return false;
 switch (producer) {
  case DmaProducer::File:
  case DmaProducer::RawRegion:
   return alignment >= 4096 && !(key.extent % alignment) && !producer_epoch;
  case DmaProducer::Capture:
  case DmaProducer::Desktop:
   return !cache;
  case DmaProducer::Cuda: return true;
 }
 return false;
}
struct DeviceDmaPool::State final {
 static constexpr EventMask kAllEvents = std::numeric_limits<EventMask>::max();
 struct Pending final {
  std::mutex returning;
  State* owner{};
  DmaTicket ticket{};
  Lease::Kind kind{};
  std::uint8_t event{};
  DmaCompletion completion{};
  std::shared_ptr<const void> registration;
 };
 struct Retirement final {
  ScopedFd shared;
  Control* control{};
  std::shared_ptr<State> physical_parent;
  std::array<Pending, kDeferredCapacity> pending{};
 };
 DmaCapability facts;
 DeviceDmaBuffer buffer;
 std::shared_ptr<Retirement> retirement = std::make_shared<Retirement>();
 Control* control{};
 CUcontext event_context{};
 std::atomic<EventMask> available_events{kAllEvents};
 bool closed{};
 std::optional<detail::DmaReceiptWatch> changes;
 ScopedFd stop_watch;
 std::jthread watch;

 bool Current() noexcept {
  if (!changes || changes->changed()) Fail(cudaErrorInvalidDevice);
  return Available();
 }
 void Observe() {
  changes.emplace("/host/run/mmltk-dma/verified.json");
  stop_watch.reset(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  if (stop_watch.get() < 0)
   throw std::runtime_error("cannot observe DMA verification");
  const auto live = inspect_dma_exporter(buffer.context().device());
  if (live.state != DmaState::CheckPending || live.identity != facts.identity || !Current())
   throw std::runtime_error("DMA identity changed during allocation");
  watch = std::jthread([this] {
   pollfd events[] = {{changes->descriptor(), POLLIN, 0}, {stop_watch.get(), POLLIN, 0}};
   int status;
   do { status = ::poll(events, 2, -1); } while (status < 0 && errno == EINTR);
   if (status < 0 || events[0].revents) Fail(cudaErrorInvalidDevice);
  });
 }

 void Start(ScopedFd inherited) {
  const bool owner = inherited.get() < 0;
  auto& shared = retirement->shared;
  shared = owner ? ScopedFd(::memfd_create("mmltk-dma-control", MFD_ALLOW_SEALING | MFD_CLOEXEC)) : std::move(inherited);
  constexpr int seals = F_SEAL_SEAL | F_SEAL_GROW | F_SEAL_SHRINK;
  if (owner && (::ftruncate(shared.get(), sizeof(Control)) || ::fcntl(shared.get(), F_ADD_SEALS, seals)))
   throw std::system_error(errno, std::generic_category(), "create fixed DMA control file");
  struct stat info{};
  if (::fstat(shared.get(), &info) || info.st_size != sizeof(Control) || !S_ISREG(info.st_mode) || ::fcntl(shared.get(), F_GET_SEALS) != seals)
   throw std::runtime_error("invalid DMA control descriptor");
  void* mapped = ::mmap(nullptr, sizeof(Control), PROT_READ | PROT_WRITE, MAP_SHARED, shared.get(), 0);
  if (mapped == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "map DMA control");
  auto* layout = static_cast<Control*>(mapped);
  if (owner) {
   std::construct_at(layout);
   layout->backing = buffer.backing();
  }
  if (layout->backing != buffer.backing()) {
   ::munmap(mapped, sizeof(Control));
   throw std::runtime_error("stale DMA control epoch");
  }
  control = retirement->control = layout;
  if (!Available()) throw std::runtime_error("DMA owner is quarantined");
  CudaContextScope scope({nullptr, nullptr});
  try {
   scope.Run([&] {
    buffer.context().Bind();
    Check(cuCtxGetCurrent(&event_context), "DMA retirement context");
   });
  } catch (...) {
   if (scope.status() != CUDA_SUCCESS) Fail(static_cast<cudaError_t>(scope.status()));
   throw;
  }
  Observe();
 }

 ~State() noexcept { Close(); }
 bool Close() noexcept {
  if (closed) return buffer.available();
  closed = true;
  if (control) {
   for (;;) {
    const auto observed = std::atomic_ref(control->changed).load(std::memory_order_acquire);
    if (!Available() || available_events.load(std::memory_order_acquire) == kAllEvents) break;
    if (::syscall(SYS_futex, &control->changed, FUTEX_WAIT, observed, nullptr) < 0 && errno != EINTR && errno != EAGAIN) {
     Fail(cudaErrorUnknown);
     break;
    }
   }
   // Serialize with the callback's final access. Late callbacks see only
   // retained storage and never dereference the departed local owner.
   for (auto& entry : retirement->pending) {
    std::scoped_lock lock(entry.returning);
    entry.owner = nullptr;
    if (Available()) entry.registration.reset();
   }
  }
  if (watch.joinable()) {
   while (::eventfd_write(stop_watch.get(), 1) < 0 && errno == EINTR) {}
   watch.join();
  }
  if (control && !Available()) Fail(buffer.available() ? static_cast<cudaError_t>(control->failure.load()) : buffer.Failure());
  if (!buffer.Close()) Fail(buffer.Failure());
  if (buffer.available() && (!control || ::munmap(control, sizeof(Control)) == 0)) return true;
  Fail(buffer.Failure());
  buffer.Retain(std::move(retirement));
  return false;
 }

 bool Available() const noexcept { return control && !control->failure.load(std::memory_order_acquire) && buffer.available(); }
 void Fail(cudaError_t reason) noexcept {
  std::uint32_t unset = 0;
  const auto failure = static_cast<std::uint32_t>(reason == cudaSuccess ? cudaErrorUnknown : reason);
  if (!control && retirement->physical_parent) retirement->physical_parent->Fail(reason);
  if (control && control->failure.compare_exchange_strong(unset, failure)) {
   control->CloseAdmission();
   control->WakeDrain();
   control->WakeProgress();
   for (auto& slot : control->slots)
    for (auto& range : slot.ranges) range.WakeEditor();
  }
  buffer.Quarantine(static_cast<cudaError_t>(unset ? unset : failure));
 }
 void Check(CUresult status, const char* operation) {
  if (status == CUDA_SUCCESS) return;
  Fail(static_cast<cudaError_t>(status));
  ensure_cuda_driver_ok(status, operation);
 }
 [[nodiscard]] std::uint8_t ReserveEvent() noexcept {
  auto slots = available_events.load(std::memory_order_relaxed);
  while (slots) {
   if (available_events.compare_exchange_weak(slots, slots & (slots - 1), std::memory_order_acquire, std::memory_order_relaxed)) {
    const auto index=static_cast<std::uint8_t>(std::countr_zero(slots));
    // A returned event publishes the last access to its retained registration.
    // Issuers perform any mapping teardown outside the CUDA callback.
    retirement->pending[index].registration.reset();
    return index;
   }
  }
  return kDeferredCapacity;
 }
 void ReturnEvent(std::uint8_t event) noexcept {
  const auto bit = EventMask{1} << event;
  if ((available_events.fetch_or(bit, std::memory_order_release) | bit) == kAllEvents) control->WakeDrain();
  control->WakeProgress();
 }
 static void CUDA_CB Returned(CUstream, CUresult status, void* data) noexcept {
  auto& entry = *static_cast<Pending*>(data);
  std::scoped_lock lock(entry.returning);
  auto* owner = entry.owner;
  if (!owner) return;
  if (status != CUDA_SUCCESS) owner->Fail(static_cast<cudaError_t>(status));
  else if (owner->Available()) owner->Finish(entry.ticket, entry.kind, &entry.completion);
  entry.owner = nullptr;
  if (owner->Available()) owner->ReturnEvent(entry.event);
 }
 void Queue(std::uint8_t event, DmaTicket ticket, Lease::Kind kind, DmaCompletion completion, CUstream stream, std::shared_ptr<const void> registration) {
  auto& entry = retirement->pending[event];
  {
   std::scoped_lock lock(entry.returning);
   entry.registration=std::move(registration);
   entry.owner = this;
   entry.event = event;
   entry.ticket = ticket;
   entry.kind = kind;
   entry.completion = completion;
  }
  if (!stream || !Available()) Check(CUDA_ERROR_INVALID_HANDLE, "missing DMA retirement stream or revoked backing");
  CUcontext actual{};
  Check(cuStreamGetCtx(stream, &actual), "DMA completion context");
  if (!actual || actual != event_context) Check(CUDA_ERROR_INVALID_CONTEXT, "foreign DMA completion stream");
  // The callback may finish and another lease may reuse the record before
  // registration returns. Only the callback can release it from here.
  Check(cuStreamAddCallback(stream, Returned, &entry, 0), "enqueue DMA stream retirement");
 }
 Range& At(DmaTicket ticket) const noexcept { return control->slots[ticket.slot].ranges[ticket.range]; }
 void Finish(DmaTicket ticket, Lease::Kind kind, const DmaCompletion* completion, DmaGrant* retained = nullptr) noexcept {
  auto& record = At(ticket);
  if (record.grant.ticket != ticket || (completion && !completion->settled())) {
   Fail(cudaErrorUnknown);
   return;
  }
  if (kind == Lease::Kind::Read) {
   record.ReleaseReader();
   control->WakeProgress();
   return;
  }
  if (!completion && kind == Lease::Kind::Edit) {
   record.state.fetch_and(~kWriting, std::memory_order_release);
   control->WakeProgress();
   return;
  }
  if (completion && kind == Lease::Kind::Edit && (!completion->valid_payload || completion->cancellation_requested)) {
   Fail(cudaErrorUnknown);
   return;
  }
  if (!completion || !completion->valid_payload || completion->cancellation_requested || !Available()) {
   record.state.store(0, std::memory_order_release);
   control->WakeProgress();
   return;
  }
  if (!completion->visible) {
   Fail(cudaErrorUnknown);
   return;
  }
  if (kind == Lease::Kind::Edit) {
   record.grant.request.cache = false;
   ++record.grant.revision;
   record.grant.ticket.generation = Next();
  }
  // The publication token is the original frame order. Edits only rotate
  // the exact ticket and never compete for latest-frame selection.
  const auto current = kind == Lease::Kind::Edit ? record.publication.load(std::memory_order_relaxed) : token(ticket);
  const bool publish = kind == Lease::Kind::Write && record.grant.request.producer_epoch;
  if (retained) *retained = record.grant;
  record.publication.store(current, std::memory_order_relaxed);
  // Hold one reader through the latest CAS so eviction cannot race publication.
  record.state.store(kPublished | 1U, std::memory_order_release);
  if (publish) {
   auto previous = control->latest.load(std::memory_order_acquire);
   while ((previous >> 8U) < (current >> 8U) && !control->latest.compare_exchange_weak(previous, current, std::memory_order_release)) {}
  }
  if (!retained) record.ReleaseReader();
  control->WakeProgress();
 }
 std::uint64_t Next() noexcept {
  const auto value = control->generation.fetch_add(1, std::memory_order_relaxed) + 1;
  if (value > (std::numeric_limits<std::uint64_t>::max() >> 8U)) Fail(cudaErrorUnknown);
  return value;
 }

 std::optional<DmaGrant> ReserveSlot(std::uint32_t index, const DmaRequest& request, bool evict) {
  auto& slot = control->slots[index];
  std::uint32_t offset = 0;
  std::uint32_t vacant = kRanges;
  // At most 16 grants. Never merge adjacent windows, even for a large batch.
  for (;;) {
   bool overlap = false;
   for (std::uint32_t i = 0; i < kRanges; ++i) {
    auto& range = slot.ranges[i];
    auto value = range.state.load(std::memory_order_acquire);
    if (!value) {
     vacant = i;
     continue;
    }
    const auto first = range.grant.offset;
    const auto end = first + range.grant.request.padded_bytes;
    const bool crosses = offset < end && first < offset + request.padded_bytes;
    if (evict && value == kPublished && (crosses || (vacant == kRanges && i + 1 == kRanges)) &&
        range.publication.load(std::memory_order_acquire) != control->latest.load(std::memory_order_acquire) &&
        range.state.compare_exchange_strong(value, kClosed, std::memory_order_acq_rel)) {
     // A completed edit may have replaced the generation before our CAS.
     if (range.publication.load(std::memory_order_acquire) != control->latest.load(std::memory_order_acquire)) {
      range.state.store(0, std::memory_order_release);
      vacant = i;
      continue;
     }
     range.state.store(kPublished, std::memory_order_release);
    }
    if (crosses) {
     const auto alignment = request.placement_alignment();
     offset = (end + alignment - 1) & ~(alignment - 1);
     if (offset > kDmaSlotBytes - request.padded_bytes) return {};
     overlap = true;
    }
   }
   if (!overlap) break;
  }
  if (vacant == kRanges) return {};
  auto& range = slot.ranges[vacant];
  const auto generation = Next();
  if (!Available() || (request.producer_epoch && request.producer_epoch != control->producer.load(std::memory_order_acquire))) return {};
  range.grant = {{buffer.backing().epoch, generation, index, vacant}, request, offset, 0};
  range.state.store(kWriting, std::memory_order_release);
  return range.grant;
 }
};

DeviceDmaPool::DeviceDmaPool(int ordinal, DmaCapability facts, const DmaBacking* backing, ScopedFd dma, ScopedFd control, const DeviceContext* context, std::shared_ptr<State> parent)
    : state_(std::make_shared<State>()) {
 state_->retirement->physical_parent = std::move(parent);
 try {
  state_->buffer.Open(ordinal, facts, backing, std::move(dma), context);
 } catch (const CudaError& error) {
  if (error.shared_failure()) state_->Fail(error.status());
  throw;
 }
 facts.resident_bytes = state_->buffer.backing().resident_bytes;
 state_->facts = std::move(facts);
 state_->Start(std::move(control));
}
DeviceDmaPool::~DeviceDmaPool() = default;
bool DeviceDmaPool::Settle() noexcept {
 if (state_.use_count() != 1) {
  Quarantine();
  return false;
 }
 return state_->Close();
}
const DmaBacking& DeviceDmaPool::backing() const noexcept { return state_->buffer.backing(); }
DmaCapability DeviceDmaPool::capability() const {
 auto result = state_->facts;
 if (!available()) {
  result.state = DmaState::Revoked;
  result.reason = "physical DMA retirement uncertain, error " + std::to_string(state_->control->failure.load());
 }
 return result;
}
DmaCapability DeviceDmaPool::Recheck() {
 if (available()) {
  const auto live = inspect_dma_exporter(context().device());
  if (live.state != DmaState::CheckPending || live.identity != state_->facts.identity)
   Quarantine(cudaErrorInvalidDevice);
 }
 return capability();
}
bool DeviceDmaPool::available() const noexcept { return state_->Available(); }
void DeviceDmaPool::Quarantine(cudaError_t failure) noexcept { state_->Fail(failure); }
int DeviceDmaPool::ControlDescriptor() const noexcept { return state_->retirement->shared.get(); }
int DeviceDmaPool::revocation_fd() const noexcept { return state_->changes ? state_->changes->descriptor() : -1; }
std::uint32_t DeviceDmaPool::progress() const noexcept {
 return std::atomic_ref(state_->control->progress).load(std::memory_order_acquire);
}
bool DeviceDmaPool::WaitProgress(std::uint32_t observed, std::stop_token stop) const {
 auto& control=*state_->control;
 struct Waiter {
  Control& owner;
  ~Waiter() { owner.waiting.fetch_sub(1); }
 };
 control.waiting.fetch_add(1);
 Waiter waiter{control};
 std::stop_callback wake(stop,[&control]{control.WakeProgress();});
 while (available() && !stop.stop_requested() && std::atomic_ref(control.progress).load()==observed)
  if (::syscall(SYS_futex,&control.progress,FUTEX_WAIT,observed,nullptr)<0 && errno!=EINTR && errno!=EAGAIN)
   throw std::system_error(errno,std::generic_category(),"wait for DMA capacity");
 return available() && !stop.stop_requested();
}
int DeviceDmaPool::registration_fd() const {
 if (!state_->Current()) throw std::runtime_error("DMA registration after revocation");
 return state_->buffer.descriptor();
}
const DeviceContext& DeviceDmaPool::context() const { return state_->buffer.context(); }
std::unique_ptr<DeviceDmaPool> DeviceDmaPool::ImportContext(const DeviceContext& context) const {
 if (!available()) throw std::runtime_error("DMA context import after revocation");
 auto result = std::unique_ptr<DeviceDmaPool>(new DeviceDmaPool(context.device(), state_->facts, &backing(), duplicate(registration_fd()), duplicate(ControlDescriptor()), &context, state_));
 return result;
}

DeviceDmaPool::CaptureReservation::CaptureReservation(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
DeviceDmaPool::CaptureReservation::CaptureReservation(CaptureReservation&&) noexcept = default;
DeviceDmaPool::CaptureReservation::~CaptureReservation() noexcept {
 if (state_) { state_->control->capture_windows.store(0, std::memory_order_release); state_->control->WakeProgress(); }
}
DeviceDmaPool::CaptureReservation DeviceDmaPool::ReserveCapture(std::uint32_t windows) {
 if (!windows || windows > kDmaSlots) throw std::invalid_argument("invalid capture window count");
 std::uint32_t idle{};
 if (!available() || !state_->control->capture_windows.compare_exchange_strong(idle, windows, std::memory_order_acq_rel))
  throw std::runtime_error("DMA capture scheduling unavailable");
 return CaptureReservation(state_);
}
DeviceDmaPool::Lease DeviceDmaPool::Reserve(const DmaRequest& request, bool preload) {
 if (!request.valid()) throw std::invalid_argument("invalid or oversized DMA source range");
 AdmissionGuard gate(*state_->control);
 if (!gate.held) { Quarantine(); return {}; }
 return ReserveLocked(request,preload);
}
DeviceDmaPool::Lease DeviceDmaPool::ReserveLocked(const DmaRequest& request,bool preload) {
 if (!available()) return {};
 const bool live = request.producer == DmaProducer::Capture || request.producer == DmaProducer::Desktop;
 // Prefer the final window for capture. Background prefetch never consumes it.
 const auto reserved = std::max(preload ? 1U : 0U, state_->control->capture_windows.load(std::memory_order_acquire));
 if (reserved > kDmaSlots) return {};
 for (const bool evict : {false, true})
  for (std::uint32_t i = 0; i < kDmaSlots - (live ? 0U : reserved); ++i)
   if (auto grant = state_->ReserveSlot(live ? kDmaSlots - 1 - i : i, request, evict)) return {state_, *grant, Lease::Kind::Write};
 return {};
}
DeviceDmaPool::Lease DeviceDmaPool::Acquire(DmaTicket ticket) const noexcept {
 AdmissionGuard gate(*state_->control);
 if (!gate.held) { state_->Fail(cudaErrorUnknown); return {}; }
 if (!available() || ticket.epoch != backing().epoch || ticket.slot >= kDmaSlots || ticket.range >= kRanges || !ticket.generation) return {};
 auto& record = state_->At(ticket);
 if (!acquire_reader(record)) return {};
 if (record.grant.ticket == ticket && available()) return {state_, record.grant, Lease::Kind::Read};
 record.ReleaseReader();
 return {};
}
std::uint64_t DeviceDmaPool::BeginProducer() {
 std::uint64_t idle{};
 const auto epoch = state_->Next();
 if (!available() || !state_->control->producer.compare_exchange_strong(idle, epoch))
  throw std::runtime_error("DMA latest producer unavailable");
 return epoch;
}
bool DeviceDmaPool::WithdrawProducer(std::uint64_t epoch) noexcept {
 auto& control = *state_->control;
 constexpr auto closing = std::numeric_limits<std::uint64_t>::max();
 if (!epoch || epoch == closing || !control.producer.compare_exchange_strong(epoch, closing)) return false;
 // A monotonic empty selection prevents a delayed completion from winning
 // even when its publication CAS raced withdrawal.
 control.latest.store((state_->Next() << 8U) | 255U, std::memory_order_release);
 control.producer.store(0, std::memory_order_release);
 control.WakeProgress();
 return true;
}
DeviceDmaPool::Lease DeviceDmaPool::Latest() const noexcept {
 AdmissionGuard gate(*state_->control);
 if (!gate.held) { state_->Fail(cudaErrorUnknown); return {}; }
 while (available()) {
  const auto selected = state_->control->latest.load(std::memory_order_acquire);
  if (!selected) break;
  const auto range = static_cast<std::uint32_t>(selected & 255U);
  if (range >= kDmaSlots * kRanges) break;
  auto& record = state_->control->slots[range / kRanges].ranges[range % kRanges];
  if (!acquire_reader(record)) {
   if (selected == state_->control->latest.load(std::memory_order_acquire)) break;
   continue;
  }
  if (selected == record.publication.load(std::memory_order_relaxed) &&
      selected == state_->control->latest.load(std::memory_order_acquire) && available())
   return {state_, record.grant, Lease::Kind::Read};
  record.ReleaseReader();
 }
 return {};
}
DeviceDmaPool::Lease DeviceDmaPool::Cached(const DmaRequest& request) const noexcept {
 AdmissionGuard gate(*state_->control);
 if (!gate.held) { state_->Fail(cudaErrorUnknown); return {}; }
 return CachedLocked(request);
}
DeviceDmaPool::Lease DeviceDmaPool::CachedLocked(const DmaRequest& request) const noexcept {
 if (!available() || !request.cache || !request.valid()) return {};
 for (auto& slot : state_->control->slots)
  for (auto& record : slot.ranges) {
   if (!acquire_reader(record)) continue;
   if (record.grant.request == request && !record.grant.revision && available()) return {state_, record.grant, Lease::Kind::Read};
   record.ReleaseReader();
  }
 return {};
}
DeviceDmaPool::Admission DeviceDmaPool::AcquireGroup(std::span<const DmaRequest> requests,std::span<Lease> output) {
 if (requests.empty() || requests.size()>kDmaSlots || requests.size()!=output.size() ||
     std::ranges::any_of(output,[](const Lease& lease){return bool(lease);}) ||
     std::ranges::any_of(requests,[](const DmaRequest& request){return !request.valid();}))
  throw std::invalid_argument("invalid grouped source grants");
 AdmissionGuard gate(*state_->control);
 if (!gate.held) { Quarantine(); return Admission::Pressure; }
 for (const auto kind:{Admission::Cached,Admission::Write}) {
  if (kind==Admission::Cached && !requests.front().cache) continue;
  std::size_t count=0;
  for (;count<requests.size();++count) {
   output[count]=kind==Admission::Cached?CachedLocked(requests[count]):ReserveLocked(requests[count],false);
   if (!output[count]) break;
  }
  if (count==requests.size()) return kind;
  // No competing admission could have observed these transient readers or
  // writers. Roll back without producing a spurious capacity transition.
  while (count) {
   auto& lease=output[--count];
   auto& range=state_->At(lease.grant_.ticket);
   if (kind==Admission::Cached) range.ReleaseReader();
   else range.state.store(0,std::memory_order_release);
   lease.state_.reset();
   lease.grant_={};
  }
 }
 return Admission::Pressure;
}
DeviceDmaPool::Lease DeviceDmaPool::BeginEdit(DmaTicket ticket) {
 auto check = Acquire(ticket);
 if (!check) return {};
 auto& record = state_->At(ticket);
 auto previous = record.state.load(std::memory_order_acquire);
 while ((previous & ~kReaders) == kPublished)
  if (record.state.compare_exchange_weak(previous, previous | kWriting, std::memory_order_acq_rel)) return {state_, check.grant(), Lease::Kind::Edit};
 return {};
}

DeviceDmaPool::Lease::Lease(std::shared_ptr<State> state, DmaGrant grant, Kind kind) noexcept : state_(std::move(state)), grant_(grant), kind_(kind) {}
DeviceDmaPool::Lease::Lease(Lease&& other) noexcept { *this = std::move(other); }
DeviceDmaPool::Lease& DeviceDmaPool::Lease::operator=(Lease&& other) noexcept {
 if (this != &other) {
  Reset();
  state_ = std::move(other.state_);
  registration_ = std::move(other.registration_);
  grant_ = other.grant_;
  kind_ = other.kind_;
  deferred_ = std::exchange(other.deferred_,false);
  event_ = std::exchange(other.event_, kDeferredCapacity);
  submitted_ = std::exchange(other.submitted_, false);
 }
 return *this;
}
DeviceDmaPool::Lease::~Lease() noexcept { Reset(); }
std::shared_ptr<DeviceDmaPool::State> DeviceDmaPool::Lease::Settle(const DmaCompletion* completion, DmaGrant* published) noexcept {
 auto state = std::move(state_);
 state->Finish(grant_.ticket, kind_, completion, published);
 if (submitted_ && !state->Available() && registration_ && event_!=kDeferredCapacity)
  state->retirement->pending[event_].registration=std::move(registration_);
 registration_.reset();
 if (event_ != kDeferredCapacity && state->Available()) state->ReturnEvent(std::exchange(event_, kDeferredCapacity));
 return state;
}
void DeviceDmaPool::Lease::Reset() noexcept {
 if (!state_) return;
 if (submitted_) Quarantine();
 else Settle(nullptr);
}
void DeviceDmaPool::Lease::RetainRegistration(std::shared_ptr<const void> registration) {
 if (!state_ || submitted_ || kind_ != Kind::Read || registration_ || !registration)
  throw std::logic_error("DMA registration requires an unsubmitted read grant");
 registration_=std::move(registration);
}
bool DeviceDmaPool::Lease::ready() const noexcept {
 if (!state_ || !state_->Available()) return false;
 return kind_ != Kind::Edit || state_->At(grant_.ticket).state.load(std::memory_order_acquire) == kClosed;
}
bool DeviceDmaPool::Lease::WaitReady(std::stop_token stop) const {
 if (!state_ || kind_ != Kind::Edit) return !stop.stop_requested() && ready();
 auto& range = state_->At(grant_.ticket);
 std::stop_callback wake(stop, [&range] { range.WakeEditor(); });
 for (;;) {
  const auto observed = std::atomic_ref(range.changed).load(std::memory_order_acquire);
  if (stop.stop_requested() || !state_->Available()) return false;
  if (ready()) return true;
  if (::syscall(SYS_futex, &range.changed, FUTEX_WAIT, observed, nullptr) < 0 && errno != EINTR && errno != EAGAIN)
   throw std::system_error(errno, std::generic_category(), "wait for DMA readers");
 }
}
std::optional<DmaAccess> DeviceDmaPool::Lease::BeginSubmission(bool deferred) {
 if (submitted_ || !ready()) throw std::runtime_error("DMA grant unavailable or already submitted");
 const auto& request = grant_.request;
 const auto alignment = request.placement_alignment();
 const auto address = state_->buffer.Address(grant_.ticket.slot, grant_.offset, request.padded_bytes, alignment);
 const bool mapped = address && (address + request.view.offset) % alignment == 0;
 // Reserve bounded terminal custody for every external registration before
 // exposing the address, including a synchronous caller that may abandon it.
 deferred_=deferred;
 if ((deferred || registration_) && mapped) event_ = state_->ReserveEvent();
 // A returned bit can race revocation. Check the live receipt after the
 // reservation attempt, even when the local queue was full.
 if (!mapped || !state_->Current()) throw std::runtime_error("DMA grant exceeds its mapping or has been revoked");
 if ((deferred || registration_) && event_ == kDeferredCapacity) return {};
 submitted_ = true;
 return DmaAccess{address, state_->buffer.descriptor(), grant_};
}
DmaAccess DeviceDmaPool::Lease::Submit() {
 auto access=BeginSubmission(false);
 if (!access) throw std::runtime_error("DMA registration custody exhausted");
 return *access;
}
std::optional<DmaAccess> DeviceDmaPool::Lease::TrySubmitDeferred() { return BeginSubmission(true); }
void DeviceDmaPool::Lease::NotSubmitted() noexcept {
 submitted_ = false;
 Reset();
}
void DeviceDmaPool::Lease::Complete(DmaCompletion completion) {
 if (!submitted_ || !state_) throw std::logic_error("DMA completion without original submission");
 auto state = Settle(&completion);
 if (!state->Available()) throw std::runtime_error("uncertain DMA completion, backing quarantined");
}
DeviceDmaPool::Lease DeviceDmaPool::Lease::PublishAndRead(DmaCompletion completion) {
 if (!submitted_ || !state_ || kind_ == Kind::Read || !completion.valid_payload || completion.cancellation_requested)
  throw std::logic_error("DMA publication requires a completed writer");
 DmaGrant published;
 auto state = Settle(&completion, &published);
 if (!state->Available()) throw std::runtime_error("DMA publication failed, backing quarantined");
 return {std::move(state), published, Kind::Read};
}
void DeviceDmaPool::Lease::CompleteAfter(CUstream stream, DmaCompletion completion) {
 if (!submitted_ || !state_) throw std::logic_error("DMA stream completion without original submission");
 if (!deferred_ || event_ == kDeferredCapacity || !completion.settled()) {
  Quarantine();
  throw std::logic_error("DMA stream retirement requires a reserved callback and settled producer work");
 }
 auto state = std::move(state_);
 state->Queue(std::exchange(event_, kDeferredCapacity), grant_.ticket, kind_, completion, stream, std::move(registration_));
}
void DeviceDmaPool::Lease::Quarantine(cudaError_t failure) noexcept {
 if (state_) {
  state_->Fail(failure);
  if (registration_ && event_!=kDeferredCapacity)
   state_->retirement->pending[event_].registration=std::move(registration_);
 }
 state_.reset();
}
}  // namespace mmltk::frameworks::gpu
