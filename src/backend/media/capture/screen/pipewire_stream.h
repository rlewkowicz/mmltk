#pragma once
#include "screencast_portal.h"
#include "screen_capture_session.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

/// Private portal and PipeWire coordination for single-monitor capture.
namespace mmltk::backend::media::capture::detail {
/// Maintains an authorized PipeWire stream and leases its most recent frame.
class PipeWireStream final {
public:
  /// Borrow the owner context and install format preferences and failure delivery.
  PipeWireStream(GMainContext*, const ScreenCaptureOptions&, std::function<void(Status)>);
  /// Release implementation state after the owner has closed the stream.
  ~PipeWireStream();
  /// Take the authorized monitor connection and report setup failures to the caller.
  Status open(AuthorizedMonitor);
  /// Process pending buffer returns, offer changes and rate requests on the owner thread.
  void service();
  /// Wait for outstanding leases before disconnecting and return the retirement status.
  Status close();
  /// Identify this stream independently of per-image geometry revisions.
  CaptureSessionIdentity identity() const noexcept;
  /// Wake the stream owner when the requested normalized frame ceiling changes.
  void set_rate_cap(SourceRate);
  /// Copy the latest source and negotiated rate observations under the reader lock.
  SourceCadence rates() const;
  /// Return the latest delivered geometry if available, including while negotiating a replacement.
  std::optional<ScreenGeometry> geometry() const;
  /// Borrows a newer publication unless unavailable, rejected, discarded or at the eight-reader
  /// limit.
  ScreenFrameLease acquire(std::uint64_t after) const;

private:
  struct Impl;
  /// Owns graph resources and the state shared with readers.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::capture::detail
