#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/socket.h>

namespace multipath
{
    // RAII owner of a file descriptor (socket / epoll / timerfd).
    class SocketFd
    {
    public:
        SocketFd() noexcept = default;
        explicit SocketFd(int fd) noexcept;
        ~SocketFd() noexcept;

        // An fd has one owner: copying is forbidden, moving transfers ownership.
        SocketFd(const SocketFd&) = delete;
        SocketFd& operator=(const SocketFd&) = delete;
        SocketFd(SocketFd&& other) noexcept;
        SocketFd& operator=(SocketFd&& other) noexcept;

        int get() const noexcept { return fd_; }
        bool valid() const noexcept { return fd_ >= 0; }
        explicit operator bool() const noexcept { return valid(); }

        int release() noexcept;                    // give up ownership without closing
        void reset(int new_fd = -1) noexcept;      // close current fd and take new_fd

        // Create an unbound IPv4 UDP socket (SOCK_CLOEXEC: not leaked to exec'd children).
        static bool create_udp(SocketFd& out) noexcept;

        // Bind to an IPv4 address. Port 0 lets the kernel pick a free port.
        // Returns false on error (errno is set).
        bool bind_ipv4(const char* ip, uint16_t port) noexcept;

        // Send one datagram. Returns bytes sent, or -1 on error (errno is set).
        ssize_t send_to(const char* ip, uint16_t port,
                        const uint8_t* data, std::size_t len) noexcept;

        // Receive one datagram into buf (up to cap bytes). Returns bytes received,
        // or -1 on error/timeout (errno is set; timeout gives EAGAIN).
        ssize_t recv_from(uint8_t* buf, std::size_t cap) noexcept;

    private:
        int fd_ = -1;
    };
};  // namespace multipath
