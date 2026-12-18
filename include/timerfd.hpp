#pragma once

#include <cstdint>

namespace multipath{

    class TimerFd
    {
    public:
        TimerFd() noexcept = default;
        explicit TimerFd(int fd) noexcept;
        ~TimerFd() noexcept;

        // An fd has one owner: copying is forbidden, moving transfers ownership.
        TimerFd(const TimerFd&) = delete;
        TimerFd& operator=(const TimerFd&) = delete;
        TimerFd(TimerFd&& other) noexcept;
        TimerFd& operator=(TimerFd&& other) noexcept;

        int get() const noexcept { return fd_; }
        bool valid() const noexcept { return fd_ >= 0; }
        bool create(bool nonblock = false) noexcept; // create a timerfd (CLOCK_MONOTONIC, TFD_CLOEXEC)
        int release() noexcept;                    // give up ownership without closing
        void reset(int new_fd = -1) noexcept;      // close current fd and take new_fd

        // Arm the timer relative to now. delay_ns == 0 disarms it.
        // interval_ns == 0 means one-shot; > 0 repeats every interval_ns.
        bool set_relative(uint64_t delay_ns, uint64_t interval_ns = 0) noexcept;

        // Arm the timer at an absolute CLOCK_MONOTONIC deadline (ns since boot).
        bool set_absolute(uint64_t deadline_ns, uint64_t interval_ns = 0) noexcept;

        // Disarm the timer (it will not expire until armed again).
        bool disarm() noexcept;

        // Read and clear the expiration count. Returns >= 1 on success,
        // 0 if not readable (EAGAIN) or on error (errno is set).
        uint64_t consume() noexcept;

    private:
        int fd_ = -1;
    };

}
