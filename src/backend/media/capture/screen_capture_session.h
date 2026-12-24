#pragma once
#include <array>
#include "src/frameworks/gpu/memory/dma_capability.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>
#include <utility>
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/status.h"
namespace mmltk::backend::media::capture {
namespace detail {
struct ScreenBuffer;
class PipeWireStream;
}  // namespace detail
struct ScreenDmaFormat final {
 std::uint32_t fourcc{};
 std::uint64_t modifier{};
 bool operator==(const ScreenDmaFormat&) const = default;
};
enum class ScreenStorage : std::uint8_t { SharedMemory, DmaBuf };
struct ScreenGeometry final {
 CaptureSessionIdentity identity{};
 std::uint32_t buffer_width{}, buffer_height{};
 CaptureRegion visible{};
 // SPA video transform, counter-clockwise rotations following an optional horizontal flip.
 std::uint32_t transform{};
 std::uint32_t width() const noexcept { return (transform & 1U) ? visible.height : visible.width; }
 std::uint32_t height() const noexcept { return (transform & 1U) ? visible.width : visible.height; }
};
struct ScreenPlane final {
 int fd = -1;
 std::uint32_t offset{};
 std::int32_t stride{};
 // First logical scanline within the validated SHM chunk, including negative stride.
 const std::uint8_t* first_row{};
};
struct ScreenFrame final {
 ScreenGeometry geometry{};
 std::uint64_t sequence{}, capture_ns{}, produced_ns{};
 SourceArrival arrival{};
 ScreenStorage storage{};
 std::uint64_t format_epoch{};
 ScreenDmaFormat format{};
 std::uint32_t spa_format{};
 std::array<std::uint32_t, 4> color{};  // range, primaries, transfer, matrix
 SourceRate rate{};
 std::uint8_t bytes_per_pixel{};
 bool bgr{}, neutral{};
 std::uint32_t plane_count{};
 std::array<ScreenPlane, 4> planes{};
 std::stop_token withdrawn, route_withdrawn;
 std::optional<frameworks::gpu::CaptureDmaProof> proof;
};
class ScreenFrameLease final {
public:
 ScreenFrameLease() = default;
 ~ScreenFrameLease();
 ScreenFrameLease(ScreenFrameLease&&) noexcept;
 ScreenFrameLease& operator=(ScreenFrameLease&&) noexcept;
 ScreenFrameLease(const ScreenFrameLease&) = delete;
 ScreenFrameLease& operator=(const ScreenFrameLease&) = delete;
 explicit operator bool() const noexcept { return static_cast<bool>(buffer_); }
 const ScreenFrame& frame() const noexcept;
 // Allocation identity for retained GPU imports. This weak token neither borrows
 // the frame nor delays buffer return; each read still requires a frame lease.
 std::weak_ptr<const void> storage_identity() const noexcept;
 // An exactly completed non-neutral transfer proves a replacement format usable.
 void confirm_transfer() const noexcept;
 // The optional measurement distinguishes a borrowed candidate from an
 // attempted transfer. It never grants custody or affects queue admission.
 void observe_transfer_attempt() const noexcept;
 // True when the issuing stream accepted a rejection of this input pair.
 bool reject_dma(Status import_failure) const;
 // On unproved device retirement the source closes without ever requeuing the
 // buffer. The terminal GPU owner retains the backing descriptors and mapping.
 std::shared_ptr<const void> quarantine(Status) &&;

private:
 explicit ScreenFrameLease(std::shared_ptr<detail::ScreenBuffer>);
 std::shared_ptr<detail::ScreenBuffer> buffer_;
 friend class detail::PipeWireStream;
};
struct ScreenCaptureOptions final {
 SourceRate rate_cap{};
 std::vector<ScreenDmaFormat> dma_formats;
 std::function<void()> changed;
 // Empty selects the desktop session bus. A private desktop can supply its own address.
 std::string bus_address;
 SourceArrivalListener arrival{};
 bool require_dma{};
 std::function<void(std::string)> bind_dma{};
 std::stop_token withdrawn{};
 std::optional<frameworks::gpu::CaptureDmaProof> proof{};
 std::function<bool()> observing{};
 SourceReplacementListener observe_replacement{};
};
// One authorized monitor and one owner thread. Start returns immediately. State/frame
// changes wake the supplied listener; it must only signal its consumer. A zero sequence
// reacquires the retained image when a stationary desktop needs a new crop/preview.
class ScreenCaptureSession final {
public:
 explicit ScreenCaptureSession(ScreenCaptureOptions options, std::stop_token stop = {});
 ~ScreenCaptureSession();
 ScreenCaptureSession(const ScreenCaptureSession&) = delete;
 ScreenCaptureSession& operator=(const ScreenCaptureSession&) = delete;
 CaptureSessionIdentity identity() const noexcept;
 bool authorized() const noexcept;
 void set_rate_cap(SourceRate);
 SourceCadence rates() const;
 std::optional<ScreenGeometry> geometry() const;
 ScreenFrameLease acquire(std::uint64_t after_sequence = 0) const;
 bool stopping() const noexcept;
 // First source operation failure, visible while physical readers are settling.
 // A locally requested cancellation has no source failure.
 [[nodiscard]] Status operation_status() const;
 void request_stop() noexcept;
 // Available after the last acquired lease has been released and sharing has closed.
 std::optional<Status> terminal() const;

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::capture
