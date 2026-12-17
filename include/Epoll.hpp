#pragma once
#include <cstdint>
#include <sys/epoll.h>

namespace multipath
{

class EpollFd
{
public:
    EpollFd() noexcept = default;
    ~EpollFd() noexcept; // close

    EpollFd(const EpollFd &) = delete;
    EpollFd &operator=(const EpollFd &) = delete;

    EpollFd(EpollFd &&) noexcept;
    EpollFd &operator=(EpollFd &&) noexcept;

    bool create() noexcept; // epoll_create1(EPOLL_CLOEXEC)
    int get() const noexcept;
    bool add(int fd, uint32_t events, uint32_t tag) noexcept;
    bool mod(int fd, uint32_t events, uint32_t tag) noexcept;
    bool del(int fd) noexcept;
    int wait(epoll_event *events, int max_events, int timeout_ms) noexcept;

private:
    int epfd_ = -1;
};

} // namespace multipath