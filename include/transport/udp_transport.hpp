#pragma once

#include "transport/transport.hpp"
#include <cstddef>
#include <cstdint>
#include <netinet/in.h>
#include <string>

namespace multipath {

struct UdpTransportConfig {
    std::string iface;        // optional: SO_BINDTODEVICE interface, e.g. "eth0"
    std::string local_ip;     // optional: local IPv4 address to bind
    std::string peer_ip;      // peer IPv4 address used by Transport::send()
    uint16_t local_port = 0;  // 0 = kernel picks a free port
    uint16_t peer_port = 0;
    bool nonblocking = true;  // non-blocking socket for epoll use
};

// UDP implementation of Transport. It owns one UDP socket fd with RAII
// semantics (move-only; closed on destruction). The low-level send_to /
// recv_from methods remain available for callers that need explicit addresses.
class UdpTransport final : public Transport {
public:
    UdpTransport() noexcept = default;
    explicit UdpTransport(UdpTransportConfig cfg);
    explicit UdpTransport(int fd) noexcept;
    ~UdpTransport() noexcept override;

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;
    UdpTransport(UdpTransport&& other) noexcept;
    UdpTransport& operator=(UdpTransport&& other) noexcept;

    // Transport interface -------------------------------------------------
    // Create the UDP socket, bind it to cfg.iface/cfg.local_ip when provided.
    bool open() noexcept override;
    void close() noexcept override;
    int fd() const noexcept override { return fd_; }

    // Send to cfg.peer_ip:cfg.peer_port. If no peer was configured, reply to
    // the source address of the last successful recv().
    bool send(const uint8_t* data, std::size_t len) noexcept override;

    // Receive one datagram and remember its source for a later send().
    ssize_t recv(uint8_t* buf, std::size_t cap) noexcept override;

    // Low-level UDP operations -------------------------------------------
    int get() const noexcept { return fd_; }
    bool valid() const noexcept { return fd_ >= 0; }
    explicit operator bool() const noexcept { return valid(); }

    int release() noexcept;                    // give up ownership without closing
    void reset(int new_fd = -1) noexcept;      // close current fd and take new_fd

    // Create an unbound IPv4 UDP socket (SOCK_CLOEXEC: not leaked to exec'd children).
    static bool create_udp(UdpTransport& out, bool nonblocking = false) noexcept;

    // Pin the socket to a network interface (SO_BINDTODEVICE, Linux only).
    // Call before bind/send_to. Returns false on error (errno is set).
    bool bind_to_device(const char* iface) noexcept;

    // Bind to an IPv4 address. Port 0 lets the kernel pick a free port.
    // Returns false on error (errno is set).
    bool bind_ipv4(const char* ip, uint16_t port) noexcept;

    // Send one datagram. Returns bytes sent, or -1 on error (errno is set).
    ssize_t send_to(const char* ip, uint16_t port,
                    const uint8_t* data, std::size_t len) noexcept;

    // Receive one datagram into buf (up to cap bytes). If from != nullptr it
    // is filled with the sender's address. Returns bytes received, or -1 on
    // error/timeout (errno is set; timeout gives EAGAIN).
    ssize_t recv_from(uint8_t* buf, std::size_t cap,
                      sockaddr_in* from = nullptr) noexcept;

private:
    ssize_t send_to_addr(const sockaddr_in& addr, const uint8_t* data,
                         std::size_t len) noexcept;

    int fd_ = -1;
    UdpTransportConfig cfg_{};
    sockaddr_in last_from_{};
    bool has_last_from_ = false;
};

}  // namespace multipath
