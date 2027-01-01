#pragma once
#include <cstring>
#include <array>
#include <cstddef>
#include <span>
#include <sys/socket.h>
#include <sys/uio.h>

namespace mmltk::common::io {
/// Keep the payload vector and aligned ancillary buffer stationary through socket I/O and
/// control-message inspection.
template <std::size_t ControlBytes>
class SocketMessage final {
  /// Own the requested number of ancillary bytes with alignment suitable for control headers.
  alignas(cmsghdr) std::array<std::byte, ControlBytes> control_{};
  /// Describe the caller's record without copying its bytes.
  iovec payload_;

public:
  /// Pass this header to socket operations and inspect returned flags and control lengths before
  /// the message expires.
  msghdr header{};

  /// Borrow the complete record as one I/O vector. Its storage must remain valid through each
  /// socket operation.
  template <class Record>
  explicit SocketMessage(Record& record) noexcept : payload_{&record, sizeof(record)} {
    header.msg_iov = &payload_;
    header.msg_iovlen = 1;
    header.msg_control = control_.data();
    header.msg_controllen = control_.size();
  }

  /// Prevent copied header pointers from referring back to another message's buffers.
  SocketMessage(const SocketMessage&) = delete;
  /// Keep the header bound to this object's payload vector and control storage.
  SocketMessage& operator=(const SocketMessage&) = delete;

  /// Receive one message with close-on-exec set on incoming descriptors, returning the byte count
  /// or minus one with errno set.
  [[nodiscard]] ssize_t Receive(int socket) noexcept {
    return ::recvmsg(socket, &header, MSG_CMSG_CLOEXEC);
  }
};

/// Populate an SCM_RIGHTS control message from borrowed descriptors. The caller must reserve enough
/// ancillary space for every descriptor.
inline void write_socket_descriptors(cmsghdr& header, std::span<const int> descriptors) noexcept {
  header.cmsg_level = SOL_SOCKET;
  header.cmsg_type = SCM_RIGHTS;
  header.cmsg_len = CMSG_LEN(descriptors.size_bytes());
  std::memcpy(CMSG_DATA(&header), descriptors.data(), descriptors.size_bytes());
}
}  // namespace mmltk::common::io
