#pragma once
#include <gio/gio.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include "src/backend/media/capture/status.h"
#include "src/common/io/scoped_fd.h"
namespace mmltk::backend::media::capture::detail {
struct AuthorizedMonitor final {
 common::io::ScopedFd remote;
 std::uint32_t node{};
 std::optional<std::uint64_t> serial;
};
class ScreenCastPortal final {
public:
 ScreenCastPortal(GMainContext*, GCancellable*, std::function<void(Status)>);
 ~ScreenCastPortal();
 ScreenCastPortal(const ScreenCastPortal&) = delete;
 ScreenCastPortal& operator=(const ScreenCastPortal&) = delete;
 Status authorize(const std::string& address, AuthorizedMonitor&);
 Status open_remote(AuthorizedMonitor&);
 const std::string& session_path() const noexcept { return session_; }

private:
 Status request(const char* method, GVariantBuilder& options, GVariant** results);
 Status error(const char* operation, GError*);
 void close_object(const std::string& path, const char* interface);
 GMainContext* context_;
 GCancellable* cancel_;
 std::function<void(Status)> fail_;
 GDBusConnection* bus_{};
 guint responses_{}, closures_{}, owners_{};
 gulong bus_closed_{};
 std::string prefix_, session_, pending_;
 GVariant* response_{};
 unsigned token_{};
};
}  // namespace mmltk::backend::media::capture::detail
