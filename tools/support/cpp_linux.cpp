module;
#include <cerrno>
#include <cstddef>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
/// Provide Linux filesystem metadata and local socket address utilities.
export module mmltk.tools.cpp_linux;
import std;
import mmltk.tools.cpp_support;
export {
  namespace mmltk::tools {
  /// Follow the supplied path and throw a system error if stat fails.
  inline struct stat file_metadata(const std::filesystem::path& path) {
    struct stat metadata{};
    if (::stat(path.c_str(), &metadata) != 0)
      throw std::system_error(errno, std::generic_category(), "stat " + path.string());
    return metadata;
  }

  /// Own the pathname and length passed to Unix socket operations.
  template <class Error = ToolError>
  struct UnixAddress {
    /// Keep the initialized socket address valid throughout the system call.
    sockaddr_un value{};
    /// Store the address length in bytes including the path terminator.
    socklen_t length;

    /// Copy a pathname and throw the selected error if it cannot fit.
    UnixAddress(std::string_view path, std::string_view failure) {
      if (path.size() >= sizeof(value.sun_path))
        throw Error(std::string(failure));
      value.sun_family = AF_UNIX;
      std::memcpy(value.sun_path, path.data(), path.size());
      length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    }

    /// Borrow the native socket address for this object’s lifetime.
    const sockaddr* get() const { return reinterpret_cast<const sockaddr*>(&value); }
  };
  }  // namespace mmltk::tools
}
