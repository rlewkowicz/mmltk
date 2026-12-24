#pragma once
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <utility>
#include <optional>
#include <span>
#include <stop_token>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
namespace mmltk::frameworks::gpu {
class DeviceContext;
struct DmaCapability;
struct DmaSourceKey final {
 std::array<std::uint8_t, 16> object{};
 std::uint64_t generation{}, sample{}, extent{};
 std::uint32_t split{}, useful_bytes{};
 std::array<std::uint8_t, 32> manifest{}, digest{};
 bool operator==(const DmaSourceKey&) const = default;
};
enum class DmaProducer : std::uint8_t { File, RawRegion, Capture, Desktop, Cuda };
struct DmaRequest final {
 DmaSourceKey key{};
 SourceImageView view{};
 std::uint32_t padded_bytes{};
 std::uint32_t alignment = 4096;
 DmaProducer producer{};
 bool cache{};
 std::uint64_t producer_epoch{};
 [[nodiscard]] std::uint32_t placement_alignment() const noexcept;
 [[nodiscard]] bool valid() const noexcept;
 bool operator==(const DmaRequest&) const = default;
};
struct DmaTicket final {
 std::uint64_t epoch{}, generation{};
 std::uint32_t slot{}, range{};
 bool operator==(const DmaTicket&) const = default;
};
struct DmaGrant final {
 DmaTicket ticket{};
 DmaRequest request{};
 std::uint32_t offset{};
 std::uint64_t revision{};
 DmaTicket provenance{}, clean{};
 std::uint32_t initialized_bytes{};  // Contiguous from the root view offset, including attested padding.
 [[nodiscard]] constexpr std::uint32_t arena_offset() const noexcept { return ticket.slot * kDmaSlotBytes + offset; }
 [[nodiscard]] constexpr bool contains(std::uint32_t relative, std::uint32_t bytes) const noexcept { return bytes && relative < request.padded_bytes && bytes <= request.padded_bytes - relative; }
};
// CUDA accesses, including explicit H2D, use this context-local mapping.
// The borrowed DMA-BUF is for separately qualified registrations. None of
// these facts establishes GDRCopy pinning or CPU visibility of imported VRAM.
struct DmaAccess final {
 CUdeviceptr address{};
 int dma_buf = -1;
 DmaGrant grant{};
};
// Completed producer work and importer visibility are independent facts.
// A cancellation with no original completion is never a release.
struct DmaCompletion final {
 bool original{};
 bool cancellation_requested{};
 bool cancellation_drained{};
 bool visible{};
 bool valid_payload{};
 // A presentation-only edit must never be discoverable as a clean frame.
 bool presentation_only{};
 DmaTicket provenance{}, clean{};
 std::uint32_t initialized_bytes{};  // Contiguous from the root view offset, including attested padding.
 [[nodiscard]] constexpr bool settled() const noexcept { return original && (!cancellation_requested || cancellation_drained); }
};
struct SliceObservation final {
 enum class Event : std::uint8_t {
  AdmissionWait,
  GroupPressure,
  CallbackPressure,
  Acquired,
  Submitted,
  Published,
  Resident,
  Evicted,
  Consumer,
  Retired,
  GdrWait,
  GdrPinned,
  ContextImported,
  AdmissionHold,
  ObserverDelay
 };
 using Clock = std::chrono::steady_clock;
 std::shared_ptr<void> context{};
 void (*report)(void*, Event, const DmaGrant*, std::chrono::nanoseconds) noexcept {};
 void emit(Event event, const DmaGrant* grant = nullptr, std::chrono::nanoseconds elapsed = {}) const noexcept {
  if (report) report(context.get(), event, grant, elapsed);
 }
};
// Query while the consuming context is current. Original device completion
// is a separate prerequisite for every visibility operation.
class DmaVisibility final {
public:
 explicit DmaVisibility(int device);
 void AfterCompletion() const;

private:
 bool flush_{};
};
class DeviceDmaSession;
class DeviceDmaChild;
class DeviceDmaPool final {
 struct State;
 using EventMask = std::uint64_t;

public:
 // One callback record per bit, local to this CUDA context.
 static constexpr std::uint8_t kDeferredCapacity = std::numeric_limits<EventMask>::digits;
 class CaptureReservation final {
 public:
  CaptureReservation(const CaptureReservation&) = delete;
  CaptureReservation& operator=(const CaptureReservation&) = delete;
  CaptureReservation(CaptureReservation&&) noexcept;
  ~CaptureReservation() noexcept;

 private:
  friend class DeviceDmaPool;
  explicit CaptureReservation(std::shared_ptr<State> state) noexcept;
  std::shared_ptr<State> state_;
 };
 class PeerWriter;
 class Lease final {
 public:
  Lease() noexcept = default;
  ~Lease() noexcept;
  Lease(const Lease&) = delete;
  Lease& operator=(const Lease&) = delete;
  Lease(Lease&&) noexcept;
  Lease& operator=(Lease&&) noexcept;
  [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(state_); }
  [[nodiscard]] bool independently_charged() const noexcept { return state_ && retained_; }
  // Diagnostic snapshot only; promotion still requires the atomic TryEdit.
  [[nodiscard]] std::uint32_t observed_readers() const noexcept;
  [[nodiscard]] const DmaGrant& grant() const noexcept { return grant_; }
  // Keep a producer's host registration through physical reader retirement.
  // Destruction must not call CUDA. Releases on an issuer or at pool shutdown.
  // An unsubmitted allocation may narrow its original checked range once.
  void BindDestination(const DmaRequest&);
  void RetainRegistration(std::shared_ptr<const void>);
  [[nodiscard]] bool ready() const noexcept;
  [[nodiscard]] bool WaitReady(std::stop_token stop = {}) const;
  // Use explicit physical completion with Complete or PublishAndRead.
  [[nodiscard]] DmaAccess Submit();
  // Replace exactly one private read by a closed write, with no admission
  // gap. Refusal leaves this read and every other reader unchanged.
  [[nodiscard]] bool TryEdit();
  void RestoreEdit(DmaCompletion);
  // Reserve final-stream retirement before exposing the grant. An empty
  // result leaves this lease unsubmitted and retryable on the same ticket.
  [[nodiscard]] std::optional<DmaAccess> TrySubmitDeferred();
  // Only when no physical work was issued.
  void WriteGdr(std::uint32_t offset, std::span<const std::byte>);
  void NotSubmitted() noexcept;
  void Complete(DmaCompletion completion);
  [[nodiscard]] Lease PublishAndRead(DmaCompletion completion);
  // Requires TrySubmitDeferred, producer completion and importer visibility.
  // A CUDA stream callback covers the final local stream, never an external DMA request.
  void CompleteAfter(CUstream stream, DmaCompletion completion);
  void Quarantine(cudaError_t failure = cudaErrorUnknown) noexcept;

 private:
  friend class DeviceDmaPool;
  friend struct State;
  friend class PeerWriter;
  enum class Kind : std::uint8_t { Read, Write, Edit };
  Lease(std::shared_ptr<State> state, DmaGrant grant, Kind kind) noexcept;
  [[nodiscard]] std::optional<DmaAccess> BeginSubmission(bool deferred);
  std::shared_ptr<State> Settle(const DmaCompletion* completion, DmaGrant* published = nullptr) noexcept;
  void Reset() noexcept;
  std::shared_ptr<State> state_;
  std::shared_ptr<const void> registration_;
  DmaGrant grant_{};
  Kind kind_{};
  bool retained_{};
  bool deferred_{};
  std::uint8_t event_ = kDeferredCapacity;
  bool submitted_{};
 };
 // One persistent foreign write-only mapping. Begin checks a currently
 // submitted producer or editor lease. Its owner keeps that exact lease
 // through the stream handoff and Acknowledge on the receiver.
 class PeerWriter final {
 public:
  PeerWriter(DeviceDmaPool& source, DeviceDmaPool& destination);
  ~PeerWriter() noexcept;
  PeerWriter(const PeerWriter&) = delete;
  PeerWriter& operator=(const PeerWriter&) = delete;
  [[nodiscard]] CUdeviceptr Begin(const Lease&, CUdeviceptr local, std::uint32_t bytes, CUstream destination);
  void WriteRows(const Lease& source, std::uint32_t offset, std::uint32_t pitch, std::uint32_t row_bytes, std::uint32_t rows, CUstream);
  void Publish(CUstream source);
  // Joins the sender and records completion after observing the receiver's
  // generation. Keep the supplied event unchanged through Acknowledge.
  void Observe(CUstream destination, CUevent completion);
  void Acknowledge();
  // After both issuing and receiving streams have drained a rejected turn.
  void DiscardSettled() noexcept;
  void Quarantine() noexcept;
  [[nodiscard]] bool current() const noexcept;
  [[nodiscard]] bool Close() noexcept;

 private:
  struct Mapping;
  std::unique_ptr<Mapping> mapping_;
 };
 DeviceDmaPool(const DeviceDmaPool&) = delete;
 DeviceDmaPool& operator=(const DeviceDmaPool&) = delete;
 ~DeviceDmaPool();
 [[nodiscard]] const DmaBacking& backing() const noexcept;
 [[nodiscard]] DmaCapability capability() const;
 [[nodiscard]] DmaCapability Recheck();
 [[nodiscard]] bool available() const noexcept;
 // A producer reservation may include independently retained full source
 // generations. Leave two fresh independent slots for overlapping replacement
 // when requested, or the caller's single release-before-next credit.
 // Retained generations keep their tickets, physical addresses and readers.
 [[nodiscard]] CaptureReservation ReserveCapture(std::uint32_t windows, std::uint32_t independent = 0, unsigned callbacks = 0);
 [[nodiscard]] Lease Reserve(const DmaRequest&, bool preload = false);
 [[nodiscard]] bool ReserveCaptureFrame(const DmaRequest& source, Lease& writer, Lease* conversion = nullptr);
 enum class Admission : std::uint8_t { Pressure, Impossible, Cached, Write };
 // One logical extent. The output must be empty and match the request count.
 [[nodiscard]] Admission AcquireGroup(std::span<const DmaRequest>, std::span<Lease>);
 // Each length names one independently digest-verified extent. Pin all
 // complete hits under the same admission gate before allocating misses.
 [[nodiscard]] Admission AcquireGroup(std::span<const DmaRequest>, std::span<Lease>, std::span<const unsigned> lengths, std::span<bool> writers);
 [[nodiscard]] unsigned background_slots() const noexcept;
 void ObserveResidency() const noexcept;
 [[nodiscard]] unsigned available_callbacks() const noexcept;
 void ObserveConsumer(const DmaGrant& grant) const noexcept;
 // False means cancelled before exposing any addresses.
 [[nodiscard]] bool SubmitReaders(std::span<Lease* const>, std::span<DmaAccess>, std::stop_token = {});
 [[nodiscard]] Lease Acquire(DmaTicket) const noexcept;
 [[nodiscard]] Lease AcquireDisplay(DmaTicket) const noexcept;
 [[nodiscard]] std::uint64_t BeginProducer();
 [[nodiscard]] bool WithdrawProducer(std::uint64_t epoch) noexcept;
 [[nodiscard]] Lease Latest() const noexcept;
 [[nodiscard]] Lease Cached(const DmaRequest&) const noexcept;
 [[nodiscard]] Lease BeginEdit(DmaTicket);
 // Resolve a live exclusive submitted view for an external GPU writer.
 [[nodiscard]] std::uint32_t WriteOffset(const Lease&, CUdeviceptr, std::uint32_t bytes) const;
 [[nodiscard]] std::unique_ptr<DeviceDmaPool> ImportContext(const DeviceContext&, SliceObservation = {}) const;
 // All ranks and devices in the application charge the same physical
 // controllers. A failed multi-controller attempt reserves nothing.
 static constexpr unsigned kControllers = 4;
 struct DiskLoad final {
  unsigned depth{}, bytes{};
 };
 using DiskLoads = std::array<DiskLoad, kControllers>;
 [[nodiscard]] DeviceDmaPool& disk_owner() noexcept { return disk_owner_ ? *disk_owner_ : *this; }
 [[nodiscard]] unsigned PreferredDevice(unsigned controller) const noexcept { return disk_devices_[controller / 2]; }
 [[nodiscard]] unsigned RegisterDrive(std::array<std::uint8_t, 32> identity);
 [[nodiscard]] bool TryCharge(const DiskLoads&);
 void ReturnCharge(const DiskLoads&) noexcept;
 void PrepareGdr();
 [[nodiscard]] bool current_context() const noexcept;
 // Each registration is retained by the physical reader. Its submissions
 // still require an exact generation lease and checked grant-relative bounds.
 [[nodiscard]] int revocation_fd() const noexcept;
 [[nodiscard]] std::uint32_t progress() const noexcept;
 [[nodiscard]] bool WaitProgress(std::uint32_t observed, std::stop_token stop = {}) const;
 [[nodiscard]] int registration_fd() const;
 [[nodiscard]] const DeviceContext& context() const;
 void Quarantine(cudaError_t failure = cudaErrorUnknown) noexcept;

private:
 friend class DeviceDmaSession;
 friend class DeviceDmaChild;
 DeviceDmaPool(int ordinal, DmaCapability facts, const DmaBacking* backing = nullptr, common::io::ScopedFd dma = {}, common::io::ScopedFd control = {}, const DeviceContext* context = nullptr,
  std::shared_ptr<State> parent = {});
 [[nodiscard]] Lease RetainLocked(const DmaGrant&) const noexcept;
 [[nodiscard]] Lease ReserveLocked(const DmaRequest&, bool);
 [[nodiscard]] Lease CachedLocked(const DmaRequest&) const noexcept;
 [[nodiscard]] bool Settle() noexcept;
 [[nodiscard]] int ShareDescriptor() const;
 [[nodiscard]] int ControlDescriptor() const noexcept;
 std::shared_ptr<State> state_;
 std::shared_ptr<DeviceDmaPool> disk_owner_;
 std::array<unsigned, 2> disk_devices_{};
};
// A retained producer view holds a physical reader independent of a capture
// session. The application pool outlives every issued stream and browser.
struct DmaImageRead final {
 // The bounded set of physical readers also bounds live control blocks.
 // Recycle their storage across workers, including the final alias return.
 template <class T, class... Args>
 [[nodiscard]] static std::shared_ptr<T> Retain(Args&&... args) {
  static std::pmr::synchronized_pool_resource storage;
  return std::allocate_shared<T>(std::pmr::polymorphic_allocator<T>{&storage}, std::forward<Args>(args)...);
 }
 DeviceDmaPool* owner{};
 DeviceDmaPool::Lease lease;
 CUdeviceptr address{};
 [[nodiscard]] explicit operator bool() const noexcept { return owner && lease && address && lease.ready(); }
};
}  // namespace mmltk::frameworks::gpu
