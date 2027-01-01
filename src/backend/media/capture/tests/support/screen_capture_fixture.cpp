#include "screen_capture_fixture.h"
#include "screen_producer.h"
#include <gio/gio.h>
#include <sys/eventfd.h>
#include <gio/gunixfdlist.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <cctype>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace mmltk::backend::media::capture::test_support {
namespace {
constexpr char name[] = "org.freedesktop.portal.Desktop";
constexpr char desktop[] = "/org/freedesktop/portal/desktop";
constexpr char request[] = "org.freedesktop.portal.Request";
constexpr char session[] = "org.freedesktop.portal.Session";
constexpr std::array methods{"CreateSession", "SelectSources", "Start", "OpenPipeWireRemote"};
constexpr char interfaces[] = R"(<node>
<interface name="org.freedesktop.portal.ScreenCast">
 <method name="CreateSession"><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
 <method name="SelectSources"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
 <method name="Start"><arg type="o" direction="in"/><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
 <method name="OpenPipeWireRemote"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="h" direction="out"/></method>
</interface>
<interface name="org.freedesktop.portal.Request"><method name="Close"/><signal name="Response"><arg type="u"/><arg type="a{sv}"/></signal></interface>
<interface name="org.freedesktop.portal.Session"><method name="Close"/><signal name="Closed"><arg type="a{sv}"/></signal></interface>
</node>)";

void require(bool value, const char* operation, GError* error = nullptr) {
  if (!value)
    throw std::runtime_error(std::string("screen fixture ") + operation +
                             (error ? std::string(": ") + error->message : ""));
}
}  // namespace

std::string monitor_render_node(std::string bus) {
  std::ranges::transform(bus, bus.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator("/sys/class/drm", error)) {
    const auto name = entry.path().filename().string();
    if (!name.starts_with("renderD"))
      continue;
    const auto path = std::filesystem::canonical(entry.path() / "device", error);
    if (!error && path.filename() == bus)
      return "/dev/dri/" + name;
  }
  return {};
}

struct ScreenCaptureFixture::Impl {
  ScreenFixtureOptions options;
  std::filesystem::path directory;
  std::string address;
  GSubprocess* daemon{};
  std::unique_ptr<ScreenProducer> producer;
  GMainContext* context = g_main_context_new();
  GMainLoop* loop = g_main_loop_new(context, FALSE);
  GDBusConnection* bus{};
  GDBusNodeInfo* info{};
  std::vector<guint> registered;
  std::jthread thread;
  mutable std::mutex mutex;
  mutable std::condition_variable observed;
  ScreenFixtureObservations observations{};
  std::string current_session, peer;

  struct Pending {
    PortalStep step{};
    std::string path{};
    GDBusMethodInvocation* remote{};
    guint object{};
  };

  std::optional<Pending> pending;
  guint session_object{};

  explicit Impl(ScreenFixtureOptions value) : options(std::move(value)) {}

  void on_owner(std::function<void()> action) {
    std::packaged_task<void()> task(std::move(action));
    auto result = task.get_future();
    g_main_context_invoke_full(
        context, G_PRIORITY_DEFAULT,
        +[](gpointer p) -> gboolean {
          (*static_cast<std::packaged_task<void()>*>(p))();
          return G_SOURCE_REMOVE;
        },
        &task, nullptr);
    result.get();
  }

  void release_session() {
    if (session_object)
      g_dbus_connection_unregister_object(bus, std::exchange(session_object, 0));
    current_session.clear();
  }

  void register_bus() {
    g_autoptr(GError) error = nullptr;
    bus = g_dbus_connection_new_for_address_sync(
        address.c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &error);
    require(bus, "service connection", error);
    g_dbus_connection_set_exit_on_close(bus, FALSE);
    info = g_dbus_node_info_new_for_xml(interfaces, &error);
    require(info, "service interfaces", error);
    registered.push_back(add_object(desktop, 0));
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", name, 0U), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr,
        &error);
    require(reply, "acquire portal name", error);
  }

  guint add_object(const std::string& path, unsigned interface_index) {
    static const auto table = [] {
      GDBusInterfaceVTable callbacks{};
      callbacks.method_call = [](GDBusConnection*, const gchar* sender, const gchar* object_path,
                                 const gchar* interface, const gchar* method, GVariant* args,
                                 GDBusMethodInvocation* invocation, gpointer data) {
        try {
          static_cast<Impl*>(data)->call(sender, object_path, interface, method, args, invocation);
        } catch (const std::exception& e) {
          g_dbus_method_invocation_return_dbus_error(invocation,
                                                     "org.freedesktop.DBus.Error.Failed", e.what());
        }
      };
      return callbacks;
    }();
    g_autoptr(GError) error = nullptr;
    const auto id = g_dbus_connection_register_object(
        bus, path.c_str(), info->interfaces[interface_index], &table, this, nullptr, &error);
    require(id != 0, "register portal object", error);
    return id;
  }

  void answer() {
    if (!pending)
      return;
    auto call = std::move(*pending);
    pending.reset();
    const auto result = options.refuse == call.step ? options.response : 0;
    if (call.step == PortalStep::Remote) {
      if (!options.remote_error.empty())
        g_dbus_method_invocation_return_dbus_error(call.remote, options.remote_error.c_str(),
                                                   "fixture remote error");
      else {
        g_autoptr(GUnixFDList) fds = g_unix_fd_list_new();
        auto socket = producer->connect();
        g_autoptr(GError) error = nullptr;
        // A nonzero FD-list index distinguishes the handle from the Unix descriptor.
        common::io::ScopedFd unrelated(eventfd(0, EFD_CLOEXEC));
        require(g_unix_fd_list_append(fds, unrelated.get(), &error) == 0, "unrelated fixture FD",
                error);
        const int handle = g_unix_fd_list_append(fds, socket.get(), &error);
        require(handle == 1, "authorized fixture FD", error);
        g_dbus_method_invocation_return_value_with_unix_fd_list(
            call.remote, g_variant_new("(h)", options.invalid_fd_index ? handle + 1 : handle), fds);
      }
      g_object_unref(call.remote);
      return;
    }
    GVariantBuilder results;
    g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
    if (!result && call.step == PortalStep::Create)
      g_variant_builder_add(&results, "{sv}", "session_handle",
                            g_variant_new_string(current_session.c_str()));
    if (!result && call.step == PortalStep::Start) {
      GVariantBuilder streams, properties;
      g_variant_builder_init(&properties, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add(&properties, "{sv}", "source_type", g_variant_new_uint32(1));
      if (options.use_serial)
        g_variant_builder_add(&properties, "{sv}", "pipewire-serial",
                              g_variant_new_uint64(producer->serial()));
      g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
      g_variant_builder_add(&streams, "(ua{sv})", producer->node(), &properties);
      g_variant_builder_add(&results, "{sv}", "streams", g_variant_builder_end(&streams));
    }
    g_dbus_connection_emit_signal(bus, peer.c_str(), call.path.c_str(), request, "Response",
                                  g_variant_new("(ua{sv})", result, &results), nullptr);
    if (call.object)
      g_dbus_connection_unregister_object(bus, call.object);
  }

  void call(const char* sender, const char* path, const char* interface, const char* method,
            GVariant* args, GDBusMethodInvocation* invocation) {
    if (std::strcmp(method, "Close") == 0) {
      const bool request_close = std::strcmp(interface, request) == 0;
      {
        std::lock_guard lock(mutex);
        if (request_close)
          ++observations.request_closes;
        else
          ++observations.session_closes;
        observed.notify_all();
      }
      g_dbus_method_invocation_return_value(invocation, nullptr);
      if (request_close && pending && pending->path == path && pending->object)
        g_dbus_connection_unregister_object(bus, std::exchange(pending->object, 0));
      if (!request_close)
        release_session();
      return;
    }
    const auto found =
        std::ranges::find_if(methods, [&](auto m) { return std::strcmp(m, method) == 0; });
    require(found != methods.end(), "recognized ScreenCast method");
    const auto index = static_cast<unsigned>(found - methods.begin());
    const auto step = static_cast<PortalStep>(index);
    g_autoptr(GVariant) dict = g_variant_get_child_value(args, g_variant_n_children(args) - 1);
    const char* token{};
    peer = sender;
    std::string prefix = peer.substr(1);
    std::ranges::replace(prefix, '.', '_');
    Pending next{.step = step};
    if (step != PortalStep::Remote) {
      require(g_variant_lookup(dict, "handle_token", "&s", &token), "request handle token");
      next.path = std::string(desktop) + "/request/" + prefix + "/" + token;
      next.object = add_object(next.path, 1);
    } else
      next.remote = static_cast<GDBusMethodInvocation*>(g_object_ref(invocation));
    if (step == PortalStep::Create) {
      release_session();
      require(g_variant_lookup(dict, "session_handle_token", "&s", &token), "session handle token");
      current_session = std::string(desktop) + "/session/" + prefix + "/" + token;
      session_object = add_object(current_session, 2);
    } else {
      const char* requested{};
      g_variant_get_child(args, 0, "&o", &requested);
      require(current_session == requested, "authorized session path");
    }
    if (step == PortalStep::Select) {
      guint32 types{}, cursor{}, persist{};
      gboolean multiple = TRUE;
      require(g_variant_lookup(dict, "types", "u", &types) && types == 1 &&
                  g_variant_lookup(dict, "cursor_mode", "u", &cursor) && cursor == 1 &&
                  g_variant_lookup(dict, "multiple", "b", &multiple) && !multiple &&
                  (!g_variant_lookup(dict, "persist_mode", "u", &persist) || !persist),
              "single monitor, hidden cursor, session-local selection");
    }
    {
      std::lock_guard lock(mutex);
      ++observations.calls[index];
      if (step == PortalStep::Select)
        ++observations.monitor_selections;
      observed.notify_all();
    }
    require(!pending, "only one outstanding request");
    pending = std::move(next);
    // Send the normal response before the synchronous method reply, exercising
    // the production client's early subscription on every successful start.
    const auto request_path = pending->path;
    if (options.delay != step)
      answer();
    if (step != PortalStep::Remote)
      g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", request_path.c_str()));
  }

  void start() {
    g_autoptr(GError) error = nullptr;
    g_autofree char* temp = g_dir_make_tmp("mmltk-monitor-XXXXXX", &error);
    require(temp, "create private directory", error);
    directory = temp;
    producer = std::make_unique<ScreenProducer>(directory, options.pattern);
    const std::string bind = "--address=unix:path=" + (directory / "bus").string();
    daemon =
        g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, &error, "dbus-daemon", "--session",
                         "--nofork", "--nopidfile", "--print-address=1", bind.c_str(), nullptr);
    require(daemon, "start private bus", error);
    g_autoptr(GDataInputStream) output =
        g_data_input_stream_new(g_subprocess_get_stdout_pipe(daemon));
    g_autofree char* line = g_data_input_stream_read_line(output, nullptr, nullptr, &error);
    require(line, "read private bus address", error);
    address = line;
    std::promise<void> ready;
    auto result = ready.get_future();
    thread = std::jthread([this, ready = std::move(ready)]() mutable {
      g_main_context_push_thread_default(context);
      try {
        register_bus();
        ready.set_value();
        g_main_loop_run(loop);
      } catch (...) {
        ready.set_exception(std::current_exception());
      }
      g_main_context_pop_thread_default(context);
    });
    try {
      result.get();
    } catch (...) {
      thread.join();
      throw;
    }
  }

  ~Impl() {
    if (thread.joinable()) {
      on_owner([this] {
        if (pending && pending->remote) {
          g_dbus_method_invocation_return_dbus_error(
              pending->remote, "org.freedesktop.DBus.Error.Disconnected", "fixture closed");
          g_object_unref(pending->remote);
        }
        if (pending && pending->object)
          g_dbus_connection_unregister_object(bus, pending->object);
        release_session();
        for (auto id : registered)
          g_dbus_connection_unregister_object(bus, id);
        g_main_loop_quit(loop);
      });
      thread.join();
    }
    if (bus) {
      g_dbus_connection_close_sync(bus, nullptr, nullptr);
      g_object_unref(bus);
    }
    if (info)
      g_dbus_node_info_unref(info);
    g_main_loop_unref(loop);
    g_main_context_unref(context);
    if (daemon) {
      g_subprocess_send_signal(daemon, SIGTERM);
      g_subprocess_wait(daemon, nullptr, nullptr);
      g_object_unref(daemon);
    }
    producer.reset();
    if (!directory.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(directory, ec);
    }
  }
};

ScreenCaptureFixture::ScreenCaptureFixture(ScreenFixtureOptions o)
    : impl_(std::make_unique<Impl>(std::move(o))) {
  impl_->start();
}

ScreenCaptureFixture::~ScreenCaptureFixture() = default;

const std::string& ScreenCaptureFixture::bus_address() const {
  return impl_->address;
}

ScreenFixtureObservations ScreenCaptureFixture::observations() const {
  std::lock_guard lock(impl_->mutex);
  auto out = impl_->observations;
  impl_->producer->observe(out);
  return out;
}

bool ScreenCaptureFixture::wait_for(PortalStep step, std::chrono::milliseconds timeout) const {
  std::unique_lock lock(impl_->mutex);
  return impl_->observed.wait_for(
      lock, timeout, [&] { return impl_->observations.calls[static_cast<unsigned>(step)] != 0; });
}

std::uint64_t ScreenCaptureFixture::submissions(int fd) const {
  return impl_->producer->submissions(fd);
}

bool ScreenCaptureFixture::wait_for_recycle(std::chrono::milliseconds timeout) const {
  return impl_->producer->wait_for_recycle(timeout);
}

bool ScreenCaptureFixture::wait_for_close(std::chrono::milliseconds timeout) const {
  std::unique_lock lock(impl_->mutex);
  return impl_->observed.wait_for(lock, timeout,
                                  [&] { return impl_->observations.session_closes != 0; });
}

void ScreenCaptureFixture::begin_measurement() {
  impl_->producer->begin_measurement();
}

int ScreenCaptureFixture::measurement_fd() const {
  return impl_->producer->measurement_fd();
}

ScreenProductionWindow ScreenCaptureFixture::finish_measurement() {
  return impl_->producer->finish_measurement();
}

void ScreenCaptureFixture::resume() {
  impl_->on_owner([this] {
    impl_->options.delay.reset();
    impl_->answer();
  });
}

void ScreenCaptureFixture::change(MonitorPattern p) {
  impl_->producer->change(std::move(p));
}

void ScreenCaptureFixture::set_neutral(NeutralSignal signal) {
  impl_->producer->set_neutral(signal);
}

bool ScreenCaptureFixture::wait_for_retirement(int fd, std::chrono::milliseconds timeout) const {
  return impl_->producer->wait_for_retirement(fd, timeout);
}

void ScreenCaptureFixture::remove_source() {
  impl_->producer->remove();
}

void ScreenCaptureFixture::close_portal_session() {
  impl_->on_owner([this] {
    if (!impl_->current_session.empty())
      g_dbus_connection_emit_signal(impl_->bus, impl_->peer.c_str(), impl_->current_session.c_str(),
                                    session, "Closed", g_variant_new("(a{sv})", nullptr), nullptr);
  });
}
}  // namespace mmltk::backend::media::capture::test_support
