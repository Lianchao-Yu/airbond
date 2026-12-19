#include "transport/udp_transport.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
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

UdpTransport::UdpTransport(UdpTransportConfig cfg) : cfg_(std::move(cfg)) {}

UdpTransport::UdpTransport(int fd) noexcept : fd_(fd) {}

// Linux closes the fd even if close() reports EINTR, so do not retry here
// (retrying could close an unrelated fd that reused the same number).
UdpTransport::~UdpTransport() noexcept {
    reset();
}

UdpTransport::UdpTransport(UdpTransport &&other) noexcept
    : fd_(other.release()),
      cfg_(std::move(other.cfg_)),
      last_from_(other.last_from_),
      has_last_from_(other.has_last_from_) {
    other.last_from_ = sockaddr_in{};
    other.has_last_from_ = false;
}

UdpTransport &UdpTransport::operator=(UdpTransport &&other) noexcept {
    if (this != &other) {
        reset();
        fd_ = other.release();
        cfg_ = std::move(other.cfg_);
        last_from_ = other.last_from_;
        has_last_from_ = other.has_last_from_;
        other.last_from_ = sockaddr_in{};
        other.has_last_from_ = false;
    }
    return *this;
}

bool UdpTransport::open() noexcept {
    reset();
    if (!create_udp(*this, cfg_.nonblocking)) return false;

    if (!cfg_.iface.empty() && !bind_to_device(cfg_.iface.c_str())) {
        reset();
        return false;
    }
    if (!cfg_.local_ip.empty() &&
        !bind_ipv4(cfg_.local_ip.c_str(), cfg_.local_port)) {
        reset();
        return false;
    }
    return true;
}

void UdpTransport::close() noexcept {
    reset();
    last_from_ = sockaddr_in{};
    has_last_from_ = false;
}

bool UdpTransport::send(const uint8_t *data, std::size_t len) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return false;
    }
    if (!data && len > 0) {
        errno = EINVAL;
        return false;
    }

    sockaddr_in addr{};
    if (!cfg_.peer_ip.empty()) {
        if (!make_addr(cfg_.peer_ip.c_str(), cfg_.peer_port, addr)) {
            errno = EINVAL;
            return false;
        }
    } else if (has_last_from_) {
        addr = last_from_;
    } else {
        errno = EDESTADDRREQ;
        return false;
    }

    ssize_t n;
    do {
        n = send_to_addr(addr, data, len);
    } while (n < 0 && errno == EINTR);
    return n == static_cast<ssize_t>(len);
}

ssize_t UdpTransport::recv(uint8_t *buf, std::size_t cap) noexcept {
    if (!buf) {
        errno = EINVAL;
        return -1;
    }
    sockaddr_in from{};
    ssize_t n;
    do {
        n = recv_from(buf, cap, &from);
    } while (n < 0 && errno == EINTR);
    if (n >= 0) {
        last_from_ = from;
        has_last_from_ = true;
    }
    return n;
}

int UdpTransport::release() noexcept {
    has_last_from_ = false;
    last_from_ = sockaddr_in{};
    return std::exchange(fd_, -1);
}

void UdpTransport::reset(int new_fd) noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = new_fd;
    if (fd_ < 0) {
        last_from_ = sockaddr_in{};
        has_last_from_ = false;
    }
}

bool UdpTransport::create_udp(UdpTransport &out, bool nonblocking) noexcept {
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

bool UdpTransport::bind_to_device(const char *iface) noexcept {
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

bool UdpTransport::bind_ipv4(const char *ip, uint16_t port) noexcept {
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

ssize_t UdpTransport::send_to_addr(const sockaddr_in &addr,
                                   const uint8_t *data,
                                   std::size_t len) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return -1;
    }
    if (!data && len > 0) {
        errno = EINVAL;
        return -1;
    }
    return ::sendto(fd_, data, len, 0,
                    reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
}

ssize_t UdpTransport::send_to(const char *ip, uint16_t port,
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
    return send_to_addr(addr, data, len);
}

ssize_t UdpTransport::recv_from(uint8_t *buf, std::size_t cap,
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
