#pragma once
#include <memory>
#include "client_record.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "frameworks/transport/browser_server.h"

namespace mmltk::controller {
struct ApplicationSystems;
class ExploreAcceptanceGate;
class PresentationAcceptanceGate;
}  // namespace mmltk::controller

namespace mmltk::controller::browser {
class VisualControlDelivery;

/// Connect the local browser protocol to one application composition and coordinate input and event
/// lifetimes.
class ApplicationBrowserHost final {
public:
  /// Borrow the server and bind optional diagnostics for as long as callbacks can run.
  ApplicationBrowserHost(mmltk::frameworks::transport::BrowserServer&,
                         services::RuntimeDiagnosticTarget = {});
  /// Keep installation and shutdown authority with one host.
  ApplicationBrowserHost(const ApplicationBrowserHost&) = delete;
  /// Prevent reassignment from disconnecting an active set of callbacks.
  ApplicationBrowserHost& operator=(const ApplicationBrowserHost&) = delete;
  /// Install a borrowed composition once. Return false for a different instance. Keep systems alive
  /// through callback teardown.
  [[nodiscard]] bool install(ApplicationSystems&) noexcept;
  /// Install one nonnull frontend acceptance gate and optional presentation completion control
  /// before starting callbacks. Null or repeated gate installation throws.
  void install_integration(std::shared_ptr<ExploreAcceptanceGate>,
                           std::shared_ptr<PresentationAcceptanceGate> = {});
  /// Return transport hooks that retain the implementation and enable diagnostics only when
  /// configured.
  [[nodiscard]] mmltk::frameworks::transport::BrowserServer::Callbacks callbacks() const noexcept;
  /// Borrow the delivery queue shared by visual event publishers.
  [[nodiscard]] VisualControlDelivery& visual_events() noexcept;
  /// Submit an application event while admission is open. Delivery policy controls handling of
  /// loss.
  void publish(SystemEvent) noexcept;
  /// Request closure of the current peer when essential state continuity is lost.
  void continuity_lost() noexcept;
  /// Close application admission, withdraw the visual queue and stop and join the optional
  /// integration reader.
  void close_admission() noexcept;
  /// Sample whether the host still permits application traffic.
  [[nodiscard]] bool accepting() const noexcept;

private:
  struct Impl;
  /// Shared callback state retained independently by installed transport hooks.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::browser
