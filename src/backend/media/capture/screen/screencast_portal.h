#pragma once
#include <gio/gio.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include "status.h"
#include "common/io/scoped_fd.h"

namespace mmltk::backend::media::capture::detail {
/// Pairs the selected monitor identity with its restricted PipeWire connection.
struct AuthorizedMonitor final {
  /// Owned remote descriptor transferred to the stream after authorization.
  common::io::ScopedFd remote;
  /// PipeWire node selected by the portal.
  std::uint32_t node{};
  /// Records the optional PipeWire object serial used to identify the authorized monitor.
  std::optional<std::uint64_t> serial;
};

/// Manages one desktop portal session, its cancellable requests and revocation notifications.
class ScreenCastPortal final {
public:
  /// Borrow the operation context and cancellation handle and retain a failure callback.
  ScreenCastPortal(GMainContext*, GCancellable*, std::function<void(Status)>);
  /// Remove subscriptions, close pending objects and release the private bus connection.
  ~ScreenCastPortal();
  /// Prevent duplicate ownership of session handles and signal subscriptions.
  ScreenCastPortal(const ScreenCastPortal&) = delete;
  /// Keep each connection bound to the portal owner registered with its callbacks.
  ScreenCastPortal& operator=(const ScreenCastPortal&) = delete;
  /// Request exactly one monitor on the supplied or default session bus and validate its returned
  /// identity.
  Status authorize(const std::string& address, AuthorizedMonitor&);
  /// Obtain the selected session’s PipeWire descriptor or report an invalid or failed portal reply.
  Status open_remote(AuthorizedMonitor&);

  /// Borrow the D-Bus path of the created session while the portal owns it.
  const std::string& session_path() const noexcept { return session_; }

private:
  /// Issue a portal method and dispatch the private context until its matching response or
  /// cancellation.
  Status request(const char* method, GVariantBuilder& options, GVariant** results);
  /// Classify cancellation, access denial, lost portal connections and malformed or failed
  /// operations.
  Status error(const char* operation, GError*);
  /// Attempt object closure during teardown independently of the cancelled operation token.
  void close_object(const std::string& path, const char* interface);
  /// Borrowed private context used to dispatch response signals.
  GMainContext* context_;
  /// Cancellation handle that must remain available throughout the portal request lifetime.
  GCancellable* cancel_;
  /// Reports asynchronous bus, service owner and session loss.
  std::function<void(Status)> fail_;
  /// Private connection whose lifetime bounds the portal’s outstanding objects.
  GDBusConnection* bus_{};
  /// Subscription identifier for matching request responses.
  guint responses_{};
  /// Subscription identifier for session closure notifications.
  guint closures_{};
  /// Subscription tracking replacement or disappearance of the desktop portal service.
  guint owners_{};
  /// Signal registration for unexpected D-Bus connection closure.
  gulong bus_closed_{};
  /// Bus-derived path segment used to predict request object paths.
  std::string prefix_;
  /// Created session path used for monitor selection, startup and release.
  std::string session_;
  /// Path of the request currently awaiting a response.
  std::string pending_;
  /// Owned reference to the first matching response until consumption.
  GVariant* response_{};
  /// Counter used to distinguish successive portal handle tokens.
  unsigned token_{};
};
}  // namespace mmltk::backend::media::capture::detail
