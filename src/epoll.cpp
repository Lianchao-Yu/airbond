#include "linkmanager/epoll.hpp"

#include <cerrno>
#include <unistd.h>
#include <utility>

namespace multipath
{

EpollFd::~EpollFd() noexcept {
    if (epfd_ >= 0) {
        ::close(epfd_);  // Linux closes the fd even if close() reports EINTR
    }
}

EpollFd::EpollFd(EpollFd &&other) noexcept : epfd_(std::exchange(other.epfd_, -1)) {}

EpollFd &EpollFd::operator=(EpollFd &&other) noexcept {
    if (this != &other) {
        if (epfd_ >= 0) {
            ::close(epfd_);
        }
        epfd_ = std::exchange(other.epfd_, -1);
    }
    return *this;
}

bool EpollFd::create() noexcept {
    if (epfd_ >= 0) {  // replace a previous instance
        ::close(epfd_);
        epfd_ = -1;
    }
    const int fd = ::epoll_create1(EPOLL_CLOEXEC);  // CLOEXEC: not leaked to exec'd children
    if (fd < 0) return false;
    epfd_ = fd;
    return true;
}

int EpollFd::get() const noexcept {
    return epfd_;
}

bool EpollFd::add(int fd, uint32_t events, uint32_t tag) noexcept {
    if (epfd_ < 0) {
        errno = EBADF;
        return false;
    }
    epoll_event ev{};
    ev.events = events;
    ev.data.u32 = tag;  // tag identifies the link/source to the caller
    return ::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) == 0;
}

bool EpollFd::mod(int fd, uint32_t events, uint32_t tag) noexcept {
    if (epfd_ < 0) {
        errno = EBADF;
        return false;
    }
    epoll_event ev{};
    ev.events = events;
    ev.data.u32 = tag;
    return ::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) == 0;
}

bool EpollFd::del(int fd) noexcept {
    if (epfd_ < 0) {
        errno = EBADF;
        return false;
    }
    return ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr) == 0;
}

int EpollFd::wait(epoll_event *events, int max_events, int timeout_ms) noexcept {
    if (epfd_ < 0) {
        errno = EBADF;
        return -1;
    }
    if (!events || max_events <= 0) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        const int n = ::epoll_wait(epfd_, events, max_events, timeout_ms);
        if (n < 0 && errno == EINTR) continue;  // interrupted by a signal: retry
        return n;  // >0 ready events, 0 timeout, -1 error (errno set)
    }
}

} // namespace multipath
