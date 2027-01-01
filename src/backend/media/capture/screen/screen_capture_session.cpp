#include "screen_capture_session.h"
#include "pipewire_stream.h"
#include "screencast_portal.h"
#include <gio/gio.h>
#include <mutex>
#include <atomic>
#include <thread>
#include <utility>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::capture {
/// Coordinates portal permission, monitor streaming and final settlement on one worker.
struct ScreenCaptureSession::Impl {
  /// Retains source options and wakeup callbacks for the worker lifetime.
  ScreenCaptureOptions options;
  /// Owns the private GLib dispatch context.
  std::unique_ptr<GMainContext, decltype(&g_main_context_unref)> owned_context{
    g_main_context_new(), g_main_context_unref};
  /// Owns the cancellation object shared by portal operations.
  std::unique_ptr<GCancellable, decltype(&g_object_unref)> owned_cancel{g_cancellable_new(),
                                                                        g_object_unref};
  /// Borrowed dispatch context used by the portal and stream.
  GMainContext* context = owned_context.get();
  /// Borrowed cancellation handle signaled by shutdown.
  GCancellable* cancel = owned_cancel.get();
  /// Synchronizes the first failure and published terminal result.
  std::mutex mutex;
  /// Set on the first stop request, including those caused by a source failure.
  std::atomic_bool stopping{};
  /// Records successful monitor authorization before remote setup.
  std::atomic_bool authorized{};
  /// Preserves the earliest portal or stream operation failure.
  Status first_failure;
  /// Distinguishes a locally cancelled permission or closure operation from a source fault.
  bool local_cancellation{};
  /// Published status after stream retirement and portal teardown.
  std::optional<Status> finished;
  /// Acquires the authorized monitor’s buffers and settles outstanding readers.
  detail::PipeWireStream stream;
  /// Connects external stop requests to the session’s wakeup path.
  std::stop_callback<std::function<void()>> cancellation;
  /// Owns permission requests, event dispatch and ordered retirement.
  std::jthread worker;

  /// Install cancellation handling and immediately launch the screen owner.
  Impl(ScreenCaptureOptions config, std::stop_token token)
      : options(std::move(config)),
        stream(context, options, [this](Status status) { fail(std::move(status)); }),
        cancellation(token, [this] { stop(); }),
        worker([this] { run(); }) {}

  /// Signal cancellation and join the worker after all frame loans settle.
  ~Impl() {
    stop();
    worker.join();
  }

  /// Cancel blocking portal work, wake GLib and notify the consumer on the first transition.
  void stop() noexcept {
    const bool first = !stopping.exchange(true);
    g_cancellable_cancel(cancel);
    g_main_context_wakeup(context);
    if (first && options.changed)
      options.changed();
  }

  /// Record the first operation failure and request shutdown, recognizing locally induced
  /// cancellation.
  void fail(Status status) {
    const Status* cause = nullptr;
    {
      std::lock_guard lock(mutex);
      if (first_failure.ok()) {
        local_cancellation = stopping.load() && (status.code == StatusCode::kPermissionCancelled ||
                                                 status.code == StatusCode::kPortalClosed);
        first_failure = std::move(status);
        if (!local_cancellation)
          cause = &first_failure;
      }
    }
    stop();
    if (cause)
      common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
        log.debug("{}", nlohmann::json{{"event", "live.screen.source_failed"},
                                       {"session", stream.identity().session},
                                       {"authorized", authorized.load()},
                                       {"code", static_cast<unsigned>(cause->code)},
                                       {"reason", cause->message}}
                            .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
      });
  }

  /// Authorize one monitor, service its stream and publish a terminal result with retirement
  /// failure taking precedence.
  void run() {
    g_main_context_push_thread_default(context);
    Status retirement;
    {
      detail::ScreenCastPortal portal(context, cancel,
                                      [this](Status status) { fail(std::move(status)); });
      try {
        detail::AuthorizedMonitor monitor;
        auto status = portal.authorize(options.bus_address, monitor);
        if (status.ok()) {
          authorized.store(true);
          common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
            log.debug(
                R"({{"event":"live.screen.portal_authorized","session":{},"session_path":"{}","node":{},"serial":{}}})",
                stream.identity().session, portal.session_path(), monitor.node,
                monitor.serial.value_or(0));
            log.flush();
          });
          if (options.changed)
            options.changed();
          status = portal.open_remote(monitor);
        }
        if (status.ok() && !g_cancellable_is_cancelled(cancel))
          status = stream.open(std::move(monitor));
        if (!status.ok())
          fail(std::move(status));
        while (!g_cancellable_is_cancelled(cancel)) {
          stream.service();
          if (!g_cancellable_is_cancelled(cancel))
            g_main_context_iteration(context, TRUE);
        }
      } catch (const std::exception& e) {
        fail({StatusCode::kInternalError, std::string("ScreenCast owner: ") + e.what()});
      }
      retirement = stream.close();
    }
    g_main_context_pop_thread_default(context);
    {
      std::lock_guard lock(mutex);
      finished = retirement.ok()
                     ? (local_cancellation
                            ? Status{StatusCode::kPermissionCancelled, "Screen capture stopped"}
                            : first_failure)
                     : std::move(retirement);
    }
    if (options.changed)
      options.changed();
  }
};

ScreenCaptureSession::ScreenCaptureSession(ScreenCaptureOptions options, std::stop_token token)
    : impl_(std::make_unique<Impl>(std::move(options), token)) {
}

ScreenCaptureSession::~ScreenCaptureSession() = default;

CaptureSessionIdentity ScreenCaptureSession::identity() const noexcept {
  return impl_->stream.identity();
}

void ScreenCaptureSession::set_rate_cap(SourceRate rate) {
  impl_->stream.set_rate_cap(rate);
}

SourceCadence ScreenCaptureSession::rates() const {
  return impl_->stream.rates();
}

bool ScreenCaptureSession::authorized() const noexcept {
  return impl_->authorized.load();
}

std::optional<ScreenGeometry> ScreenCaptureSession::geometry() const {
  return impl_->stream.geometry();
}

ScreenFrameLease ScreenCaptureSession::acquire(std::uint64_t after) const {
  return stopping() ? ScreenFrameLease{} : impl_->stream.acquire(after);
}

bool ScreenCaptureSession::stopping() const noexcept {
  return impl_->stopping.load();
}

Status ScreenCaptureSession::operation_status() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->local_cancellation ? Status::Ok() : impl_->first_failure;
}

void ScreenCaptureSession::request_stop() noexcept {
  impl_->stop();
}

std::optional<Status> ScreenCaptureSession::terminal() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->finished;
}
}  // namespace mmltk::backend::media::capture
