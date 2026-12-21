#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/types.h>

namespace multipath {

// Abstract link transport: one instance carries whole datagrams/frames for one
// physical or logical link (UDP now; LoRa / cellular / other hardware later).
//
// The transport owns its own fd/device and exposes fd() so LinkManager can
// register it with epoll. Transports that have no readable fd can bridge their
// driver thread through an eventfd/pipe and return that fd from fd().
class Transport {
public:
    virtual ~Transport() = default;

    // Open and configure the underlying device/socket. On failure returns false
    // and sets errno when applicable.
    virtual bool open() noexcept = 0;

    // Close the transport and release its resources.
    virtual void close() noexcept = 0;

    // File descriptor to watch with epoll (EPOLLIN). Returns -1 if closed.
    virtual int fd() const noexcept = 0;

    // Send exactly one complete datagram/frame.
    // Returns true only if the whole packet was sent.
    // Returns false on error (errno is set) or if the transport is closed.
    /** @brief Send a datagram/frame.
     * @param data Pointer to the data to send. Normally points to the first byte of the common header.
     * @param len Length of the data to send. 
     * @return true if the whole packet was sent, false otherwise.
     */
    virtual bool send(const uint8_t* data, std::size_t len) noexcept = 0;

    // Receive one complete datagram/frame into buf.
    // Returns bytes received (> 0), or -1 on error/no data (errno=EAGAIN when
    // non-blocking and nothing is pending).
    virtual ssize_t recv(uint8_t* buf, std::size_t cap) noexcept = 0;
};

}  // namespace multipath
