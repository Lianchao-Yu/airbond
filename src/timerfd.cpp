#include "linkmanager/timerfd.hpp"

#include <cerrno>
#include <ctime>
#include <sys/timerfd.h>
#include <unistd.h>
#include <utility>

namespace multipath {

namespace {

timespec to_timespec(uint64_t ns) noexcept {
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / 1000000000ULL);
    ts.tv_nsec = static_cast<long>(ns % 1000000000ULL);
    return ts;
}

}  // namespace

TimerFd::TimerFd(int fd) noexcept : fd_(fd) {}

// Linux closes the fd even if close() reports EINTR, so do not retry here
// (retrying could close an unrelated fd that reused the same number).
TimerFd::~TimerFd() noexcept {
    reset();
}

TimerFd::TimerFd(TimerFd &&other) noexcept : fd_(other.release()) {}

TimerFd &TimerFd::operator=(TimerFd &&other) noexcept {
    if (this != &other) {
        reset(other.release());  // close our old fd, then take theirs
    }
    return *this;
}

bool TimerFd::create(bool nonblock) noexcept {
    const int flags = TFD_CLOEXEC | (nonblock ? TFD_NONBLOCK : 0);
    const int fd = ::timerfd_create(CLOCK_MONOTONIC, flags);
    if (fd < 0) return false;
    reset(fd);  // replace any previous timerfd only after create succeeds
    return true;
}

int TimerFd::release() noexcept {
    return std::exchange(fd_, -1);
}

void TimerFd::reset(int new_fd) noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = new_fd;
}

bool TimerFd::set_relative(uint64_t delay_ns, uint64_t interval_ns) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return false;
    }
    itimerspec spec{};
    spec.it_value = to_timespec(delay_ns);
    spec.it_interval = to_timespec(interval_ns);
    return ::timerfd_settime(fd_, 0, &spec, nullptr) == 0;
}

bool TimerFd::set_absolute(uint64_t deadline_ns, uint64_t interval_ns) noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return false;
    }
    itimerspec spec{};
    spec.it_value = to_timespec(deadline_ns);
    spec.it_interval = to_timespec(interval_ns);
    return ::timerfd_settime(fd_, TFD_TIMER_ABSTIME, &spec, nullptr) == 0;
}

bool TimerFd::disarm() noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return false;
    }
    itimerspec spec{};
    return ::timerfd_settime(fd_, 0, &spec, nullptr) == 0;
}

uint64_t TimerFd::consume() noexcept {
    if (fd_ < 0) {
        errno = EBADF;
        return 0;
    }
    for (;;) {
        uint64_t expirations = 0;
        const ssize_t n = ::read(fd_, &expirations, sizeof(expirations));
        if (n == static_cast<ssize_t>(sizeof(expirations))) {
            return expirations;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n >= 0) errno = EIO;  // unexpected short read from a timerfd
        return 0;                 // EAGAIN / EWOULDBLOCK or read error (errno set)
    }
}

}  // namespace multipath
