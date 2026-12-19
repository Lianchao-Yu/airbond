#pragma once
#include <fcntl.h>
#include <cstddef>
#include <cstdint>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/epoll.h>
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
        static bool create_udp(SocketFd& out, bool nonblocking = false) noexcept;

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
        int fd_ = -1;
    };
};  // namespace multipath
