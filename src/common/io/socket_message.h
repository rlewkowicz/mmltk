#pragma once
#include <cstring>
#include <array>
#include <cstddef>
#include <span>
#include <sys/socket.h>
#include <sys/uio.h>
namespace mmltk::common::io {
// Keep both vectors and ancillary storage alive and at stable addresses while
// sendmsg/recvmsg use the header, including inspection of returned control data.
template <std::size_t ControlBytes>
class SocketMessage final {
 alignas(cmsghdr) std::array<std::byte, ControlBytes> control_{};
 iovec payload_;

public:
 msghdr header{};
 template <class Record>
 explicit SocketMessage(Record& record) noexcept : payload_{&record, sizeof(record)} {
  header.msg_iov = &payload_;
  header.msg_iovlen = 1;
  header.msg_control = control_.data();
  header.msg_controllen = control_.size();
 }
 SocketMessage(const SocketMessage&) = delete;
 SocketMessage& operator=(const SocketMessage&) = delete;
 [[nodiscard]] ssize_t Receive(int socket) noexcept { return ::recvmsg(socket, &header, MSG_CMSG_CLOEXEC); }
};
// The caller supplies a control header with room for this descriptor payload.
inline void write_socket_descriptors(cmsghdr& header, std::span<const int> descriptors) noexcept {
 header.cmsg_level = SOL_SOCKET;
 header.cmsg_type = SCM_RIGHTS;
 header.cmsg_len = CMSG_LEN(descriptors.size_bytes());
 std::memcpy(CMSG_DATA(&header), descriptors.data(), descriptors.size_bytes());
}
}  // namespace mmltk::common::io
