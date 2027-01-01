#include "screencast_portal.h"
#include <gio/gunixfdlist.h>
#include <algorithm>
#include <cstring>
#include <utility>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::capture::detail {
namespace {
/// Well-known desktop portal bus name monitored for owner changes.
constexpr char service[] = "org.freedesktop.portal.Desktop";
/// Portal object path used to initiate screen sharing operations.
constexpr char desktop[] = "/org/freedesktop/portal/desktop";
/// Interface for session creation, monitor selection and remote opening.
constexpr char cast[] = "org.freedesktop.portal.ScreenCast";
/// Interface for receiving request replies and closing outstanding selections.
constexpr char request_interface[] = "org.freedesktop.portal.Request";
/// Interface for observing or requesting closure of an authorized session.
constexpr char session_interface[] = "org.freedesktop.portal.Session";

/// Return the standard status for a cancelled monitor selection.
Status cancelled() {
  return {StatusCode::kPermissionCancelled, "ScreenCast selection cancelled"};
}
}  // namespace

ScreenCastPortal::ScreenCastPortal(GMainContext* context, GCancellable* cancel,
                                   std::function<void(Status)> fail)
    : context_(context), cancel_(cancel), fail_(std::move(fail)) {
}

void ScreenCastPortal::close_object(const std::string& path, const char* interface) {
  if (path.empty() || g_dbus_connection_is_closed(bus_))
    return;
  // Flushing an outgoing message does not confirm portal delivery. Give the
  // portal a bounded chance to acknowledge Close before dropping our bus name.
  // The worker's cancellation token has already fired at this point.
  g_autoptr(GError) cause = nullptr;
  g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
      bus_, service, path.c_str(), interface, "Close", nullptr, G_VARIANT_TYPE_UNIT,
      G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, &cause);
  if (!reply)
    common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
      log.debug(
          R"({{"event":"live.screen.portal_close_unconfirmed","interface":"{}","path":"{}","domain":{},"code":{}}})",
          interface, path, cause ? cause->domain : 0, cause ? cause->code : 0);
    });
}

ScreenCastPortal::~ScreenCastPortal() {
  if (response_)
    g_variant_unref(response_);
  if (!bus_)
    return;
  if (bus_closed_)
    g_signal_handler_disconnect(bus_, bus_closed_);
  for (const auto subscription : {responses_, closures_, owners_})
    if (subscription)
      g_dbus_connection_signal_unsubscribe(bus_, subscription);
  close_object(pending_, request_interface);
  close_object(session_, session_interface);
  // This connection belongs to just this run. Loss of its unique bus name also
  // revokes a session created after a cancelled method reply.
  g_dbus_connection_flush_sync(bus_, nullptr, nullptr);
  const bool closed = g_dbus_connection_close_sync(bus_, nullptr, nullptr);
  common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
    log.debug(
        R"({{"event":"live.screen.portal_closed","session_path":"{}","connection_closed":{}}})",
        session_, closed || g_dbus_connection_is_closed(bus_));
    log.flush();
  });
  g_object_unref(bus_);
}

Status ScreenCastPortal::error(const char* operation, GError* cause) {
  if (g_cancellable_is_cancelled(cancel_))
    return cancelled();
  g_autofree char* remote = cause ? g_dbus_error_get_remote_error(cause) : nullptr;
  StatusCode code = StatusCode::kPortalError;
  if (cause) {
    if (g_strcmp0(remote, "org.freedesktop.portal.Error.Cancelled") == 0 ||
        g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      code = StatusCode::kPermissionCancelled;
    else if (g_strcmp0(remote, "org.freedesktop.portal.Error.NotAllowed") == 0 ||
             g_error_matches(cause, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED) ||
             g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
      code = StatusCode::kPermissionDenied;
    else if (g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_CLOSED) ||
             g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_CONNECTION_CLOSED) ||
             g_error_matches(cause, G_DBUS_ERROR, G_DBUS_ERROR_DISCONNECTED) ||
             g_error_matches(cause, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) ||
             (bus_ && g_dbus_connection_is_closed(bus_)))
      code = StatusCode::kPortalClosed;
  }
  return {code, std::string("ScreenCast ") + operation + ": " +
                    (cause ? cause->message : "invalid portal reply")};
}

Status ScreenCastPortal::request(const char* method, GVariantBuilder& options, GVariant** results) {
  std::string token = "mmltk" + std::to_string(++token_);
  pending_ = std::string(desktop) + "/request/" + prefix_ + "/" + token;
  g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
  GVariant* arguments{};
  if (std::strcmp(method, "CreateSession") == 0)
    arguments = g_variant_new("(a{sv})", &options);
  else if (std::strcmp(method, "SelectSources") == 0)
    arguments = g_variant_new("(oa{sv})", session_.c_str(), &options);
  else
    arguments = g_variant_new("(osa{sv})", session_.c_str(), "", &options);
  g_autoptr(GError) cause = nullptr;
  g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
      bus_, service, desktop, cast, method, arguments, G_VARIANT_TYPE("(o)"),
      G_DBUS_CALL_FLAGS_NONE, -1, cancel_, &cause);
  if (!reply)
    return error(method, cause);
  const char* actual{};
  g_variant_get(reply, "(&o)", &actual);
  pending_ = actual;
  while (!response_ && !g_cancellable_is_cancelled(cancel_))
    g_main_context_iteration(context_, TRUE);
  if (!response_)
    return cancelled();
  g_autoptr(GVariant) response = std::exchange(response_, nullptr);
  pending_.clear();
  if (!g_variant_is_of_type(response, G_VARIANT_TYPE("(ua{sv})")))
    return error(method, nullptr);
  guint32 status{};
  g_variant_get(response, "(u@a{sv})", &status, results);
  if (status == 0)
    return {};
  return {status == 1 ? StatusCode::kPermissionCancelled : StatusCode::kPortalError,
          std::string("ScreenCast ") + method + " response " + std::to_string(status)};
}

Status ScreenCastPortal::authorize(const std::string& address, AuthorizedMonitor& monitor) {
  g_autoptr(GError) cause = nullptr;
  g_autofree char* desktop_address =
      address.empty() ? g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, cancel_, &cause)
                      : g_strdup(address.c_str());
  if (!desktop_address)
    return error("session bus", cause);
  bus_ = g_dbus_connection_new_for_address_sync(
      desktop_address,
      static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, cancel_, &cause);
  if (!bus_)
    return error("connect", cause);
  g_dbus_connection_set_exit_on_close(bus_, FALSE);
  prefix_ = g_dbus_connection_get_unique_name(bus_) + 1;
  std::ranges::replace(prefix_, '.', '_');
  session_ = std::string(desktop) + "/session/" + prefix_ + "/monitor";
  responses_ = g_dbus_connection_signal_subscribe(
      bus_, service, request_interface, "Response", nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const char*, const char* path, const char*, const char*, GVariant* value,
         gpointer data) {
        auto& self = *static_cast<ScreenCastPortal*>(data);
        if (self.pending_ != path || self.response_)
          return;
        self.response_ = g_variant_ref(value);
      },
      this, nullptr);
  closures_ = g_dbus_connection_signal_subscribe(
      bus_, service, session_interface, "Closed", nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const char*, const char* path, const char*, const char*, GVariant*,
         gpointer data) {
        auto& self = *static_cast<ScreenCastPortal*>(data);
        if (self.session_ == path)
          self.fail_({StatusCode::kPortalClosed, "ScreenCast session closed by desktop"});
      },
      this, nullptr);
  owners_ = g_dbus_connection_signal_subscribe(
      bus_, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
      "/org/freedesktop/DBus", service, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* value,
         gpointer data) {
        const char *name{}, *before{}, *after{};
        g_variant_get(value, "(&s&s&s)", &name, &before, &after);
        if (*before && std::strcmp(before, after) != 0)
          static_cast<ScreenCastPortal*>(data)->fail_(
              {StatusCode::kPortalClosed, "ScreenCast portal owner disappeared"});
      },
      this, nullptr);
  bus_closed_ = g_signal_connect(
      bus_, "closed", G_CALLBACK(+[](GDBusConnection*, gboolean, GError*, gpointer data) {
        static_cast<ScreenCastPortal*>(data)->fail_(
            {StatusCode::kPortalClosed, "ScreenCast session bus closed"});
      }),
      this);
  GVariantBuilder options;
  g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string("monitor"));
  g_autoptr(GVariant) created = nullptr;
  if (auto s = request("CreateSession", options, &created); !s.ok())
    return s;
  const gchar* path{};
  if (!g_variant_lookup(created, "session_handle", "&s", &path) &&
      !g_variant_lookup(created, "session_handle", "&o", &path))
    return error("CreateSession session handle", nullptr);
  if (!g_variant_is_object_path(path))
    return error("CreateSession session path", nullptr);
  session_ = path;
  g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(1));
  g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
  g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(1));
  g_autoptr(GVariant) selected = nullptr;
  if (auto s = request("SelectSources", options, &selected); !s.ok())
    return s;
  g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
  g_autoptr(GVariant) started = nullptr;
  if (auto s = request("Start", options, &started); !s.ok())
    return s;
  g_autoptr(GVariant) streams =
      g_variant_lookup_value(started, "streams", G_VARIANT_TYPE("a(ua{sv})"));
  if (!streams || g_variant_n_children(streams) != 1)
    return error("Start single monitor stream", nullptr);
  g_autoptr(GVariant) properties = nullptr;
  g_variant_get_child(streams, 0, "(u@a{sv})", &monitor.node, &properties);
  guint32 type{};
  if (g_variant_lookup(properties, "source_type", "u", &type) && type != 1)
    return error("Start monitor source type", nullptr);
  guint64 serial{};
  if (g_variant_lookup(properties, "pipewire-serial", "t", &serial))
    monitor.serial = serial;
  return {};
}

Status ScreenCastPortal::open_remote(AuthorizedMonitor& monitor) {
  g_autoptr(GError) cause = nullptr;
  g_autoptr(GUnixFDList) descriptors = nullptr;
  g_autoptr(GVariant) remote = g_dbus_connection_call_with_unix_fd_list_sync(
      bus_, service, desktop, cast, "OpenPipeWireRemote",
      g_variant_new("(oa{sv})", session_.c_str(), nullptr), G_VARIANT_TYPE("(h)"),
      G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &descriptors, cancel_, &cause);
  if (!remote || !descriptors)
    return error("OpenPipeWireRemote", cause);
  gint32 index{};
  g_variant_get(remote, "(h)", &index);
  if (index < 0 || index >= g_unix_fd_list_get_length(descriptors))
    return {StatusCode::kPortalError,
            "ScreenCast OpenPipeWireRemote invalid FD-list index " + std::to_string(index)};
  monitor.remote.reset(g_unix_fd_list_get(descriptors, index, &cause));
  if (monitor.remote.get() < 0)
    return error("OpenPipeWireRemote descriptor", cause);
  return Status::Ok();
}
}  // namespace mmltk::backend::media::capture::detail
