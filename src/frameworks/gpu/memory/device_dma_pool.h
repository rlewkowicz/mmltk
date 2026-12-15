#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <thread>
#include <stop_token>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "src/common/io/scoped_fd.h"
#include <string>
#include <string_view>
#include <vector>
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/device_dma_buffer.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::frameworks::gpu {
// The unread notification remains latched for the entire admitted lifetime.
class DmaReceiptWatch final {
public:
 explicit DmaReceiptWatch(const char* path);
 [[nodiscard]] bool changed() const noexcept;
 [[nodiscard]] int descriptor() const noexcept { return changes_.get(); }
private:
 common::io::ScopedFd changes_;
};
struct DmaSourceKey final {
 std::array<std::uint8_t, 16> object{};
 std::uint64_t generation{}, sample{}, extent{};
 std::uint32_t split{}, useful_bytes{};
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
 [[nodiscard]] constexpr std::uint32_t arena_offset() const noexcept { return ticket.slot * kDmaSlotBytes + offset; }
 [[nodiscard]] constexpr bool contains(std::uint32_t relative, std::uint32_t bytes) const noexcept {
  return bytes && relative < request.padded_bytes && bytes <= request.padded_bytes - relative;
 }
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
};
class DeviceDmaSession;
class DeviceDmaChild;
class DeviceDmaPool final {
 struct State;
public:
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
 class Lease final {
 public:
  Lease() noexcept = default;
  ~Lease() noexcept;
  Lease(const Lease&) = delete;
  Lease& operator=(const Lease&) = delete;
  Lease(Lease&&) noexcept;
  Lease& operator=(Lease&&) noexcept;
  [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(state_); }
  [[nodiscard]] const DmaGrant& grant() const noexcept { return grant_; }
  [[nodiscard]] bool ready() const noexcept;
  [[nodiscard]] bool WaitReady(std::stop_token stop = {}) const;
  // Marks physical custody before the descriptor or local pointer escapes.
  [[nodiscard]] DmaAccess Submit();
  void NotSubmitted() noexcept;
  void Complete(DmaCompletion completion);
  [[nodiscard]] Lease PublishAndRead(DmaCompletion completion);
  // Call only after producer completion and the importer visibility operation.
  // A CUDA stream callback covers the final local stream, never an external DMA request.
  void CompleteAfter(CUstream stream, DmaCompletion completion);
  void Quarantine(cudaError_t failure = cudaErrorUnknown) noexcept;
 private:
  friend class DeviceDmaPool;
  friend struct State;
  enum class Kind : std::uint8_t { Read, Write, Edit };
  Lease(std::shared_ptr<State> state, DmaGrant grant, Kind kind) noexcept;
  void Reset() noexcept;
  std::shared_ptr<State> state_;
  DmaGrant grant_{};
  Kind kind_{};
  bool submitted_{};
 };

 DeviceDmaPool(const DeviceDmaPool&) = delete;
 DeviceDmaPool& operator=(const DeviceDmaPool&) = delete;
 ~DeviceDmaPool();
 [[nodiscard]] const DmaBacking& backing() const noexcept;
 [[nodiscard]] DmaCapability capability() const;
 [[nodiscard]] DmaCapability Recheck();
 [[nodiscard]] bool available() const noexcept;
 // Reserve capacity before scheduling a capture workload. Existing readers
 // keep their grants. Only new lower-priority submissions respect this budget.
 [[nodiscard]] CaptureReservation ReserveCapture(std::uint32_t windows);
 [[nodiscard]] Lease Reserve(const DmaRequest&, bool preload = false);
 [[nodiscard]] Lease Acquire(DmaTicket) const noexcept;
 [[nodiscard]] std::uint64_t BeginProducer();
 [[nodiscard]] bool WithdrawProducer(std::uint64_t epoch) noexcept;
 [[nodiscard]] Lease Latest() const noexcept;
 [[nodiscard]] Lease Cached(const DmaRequest&) const noexcept;
 [[nodiscard]] Lease BeginEdit(DmaTicket);
 [[nodiscard]] std::unique_ptr<DeviceDmaPool> ImportContext(const DeviceContext&) const;
 // Each registration is retained by the physical reader. Its submissions
 // still require an exact generation lease and checked grant-relative bounds.
 [[nodiscard]] int registration_fd() const;
 [[nodiscard]] const DeviceContext& context() const;
 void Quarantine(cudaError_t failure = cudaErrorUnknown) noexcept;

private:
 friend class DeviceDmaSession;
 friend class DeviceDmaChild;
 DeviceDmaPool(int ordinal, DmaCapability facts, const DmaBacking* backing = nullptr, common::io::ScopedFd dma = {},
  common::io::ScopedFd control = {}, const DeviceContext* context = nullptr, std::shared_ptr<State> parent = {});
 [[nodiscard]] bool Settle() noexcept;
 [[nodiscard]] int ControlDescriptor() const noexcept;
 std::shared_ptr<State> state_;
};

class DeviceDmaChild final {
public:
 DeviceDmaChild() noexcept;
 DeviceDmaChild(const DeviceDmaChild&) = delete;
 DeviceDmaChild& operator=(const DeviceDmaChild&) = delete;
 DeviceDmaChild(DeviceDmaChild&&) noexcept;
 DeviceDmaChild& operator=(DeviceDmaChild&&) noexcept;
 ~DeviceDmaChild();
 [[nodiscard]] int descriptor() const noexcept;
 void Attach(int pid);
private:
 friend class DeviceDmaSession;
 struct State;
 std::unique_ptr<State> state_;
};

// Immutable membership. A nested launcher forwards the same allocation and
// shared range control. No process-local pointers cross the exec boundary.
class DeviceDmaSession final {
public:
 explicit DeviceDmaSession(std::string_view inherited = {});
 ~DeviceDmaSession() noexcept;
 DeviceDmaSession(const DeviceDmaSession&) = delete;
 DeviceDmaSession& operator=(const DeviceDmaSession&) = delete;
 [[nodiscard]] std::vector<DmaCapability> devices() const;
 [[nodiscard]] DeviceDmaPool* Find(int device) const noexcept;
 [[nodiscard]] DeviceDmaChild PrepareChild(std::vector<std::string>& argv) const;
 static constexpr std::string_view kInheritance = "--dma-parent=";
private:
 common::io::ScopedFd parent_;
 std::uint64_t incarnation_{};
 std::vector<DmaCapability> facts_;
 std::vector<std::shared_ptr<DeviceDmaPool>> pools_;
 std::jthread watch_parent_;
};
}  // namespace mmltk::frameworks::gpu
