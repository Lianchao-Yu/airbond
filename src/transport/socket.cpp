#include "transport/socket.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <unistd.h>
#include <utility>

namespace multipath {

namespace {

// Fill a sockaddr_in from dotted IPv4 text + host-order port.
bool make_addr(const char *ip, uint16_t port, sockaddr_in &out) noexcept {
    if (!ip) return false;
    std::memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    return ::inet_pton(AF_INET, ip, &out.sin_addr) == 1;
}

}  // namespace

SocketFd::SocketFd(int fd) noexcept : fd_(fd) {}

// Linux closes the fd even if close() reports EINTR, so do not retry here
// (retrying could close an unrelated fd that reused the same number).
SocketFd::~SocketFd() noexcept {
    reset();
}

SocketFd::SocketFd(SocketFd &&other) noexcept : fd_(other.release()) {}

SocketFd &SocketFd::operator=(SocketFd &&other) noexcept {
    if (this != &other) {
        reset(other.release());  // close our old fd, then take theirs
    }
    return *this;
}

int SocketFd::release() noexcept {
    return std::exchange(fd_, -1);
}

void SocketFd::reset(int new_fd) noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = new_fd;
}

bool SocketFd::create_udp(SocketFd &out, bool nonblocking) noexcept {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    if (nonblocking) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            ::close(fd);
            return false;
        }
    }
    out.reset(fd);
    return true;
}

bool SocketFd::bind_to_device(const char *iface) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return false;
    }
    if (!iface || iface[0] == '\0') {
        errno = EINVAL;
        return false;
    }
    // SO_BINDTODEVICE takes the interface name, length without the trailing NUL.
    const std::size_t len = std::strlen(iface);
    return ::setsockopt(fd_, SOL_SOCKET, SO_BINDTODEVICE, iface,
                        static_cast<socklen_t>(len)) == 0;
}

bool SocketFd::bind_ipv4(const char *ip, uint16_t port) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return false;
    }
    sockaddr_in addr{};
    if (!make_addr(ip, port, addr)) {
        errno = EINVAL;
        return false;
    }
    return ::bind(fd_, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0;
}

ssize_t SocketFd::send_to(const char *ip, uint16_t port,
                          const uint8_t *data, std::size_t len) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return -1;
    }
    if (!data && len > 0) {
        errno = EINVAL;
        return -1;
    }
    sockaddr_in addr{};
    if (!make_addr(ip, port, addr)) {
        errno = EINVAL;
        return -1;
    }
    return ::sendto(fd_, data, len, 0,
                    reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
}

ssize_t SocketFd::recv_from(uint8_t *buf, std::size_t cap,
                            sockaddr_in *from) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return -1;
    }
    if (!buf) {
        errno = EINVAL;
        return -1;
    }
    socklen_t from_len = sizeof(sockaddr_in);
    return ::recvfrom(fd_, buf, cap, 0,
                      from ? reinterpret_cast<sockaddr *>(from) : nullptr,
                      from ? &from_len : nullptr);
}

}  // namespace multipath
