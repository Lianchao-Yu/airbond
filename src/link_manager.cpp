#include "linkmanager/link_manager.hpp"

#include <cerrno>
#include <chrono>
#include <unistd.h>
#include <utility>

namespace multipath {

// Compile-time event tag: no out-of-line definition required in C++17
// (static constexpr data members are implicitly inline).
constexpr uint32_t LinkManager::kTimerTag;

LinkManager::LinkManager() noexcept = default;

// Members are RAII (EpollFd, TimerFd, Transport, links_), so default
// destruction closes all fds and releases transports automatically.
LinkManager::~LinkManager() noexcept = default;
LinkManager::LinkManager(LinkManager&& other) noexcept = default;
LinkManager& LinkManager::operator=(LinkManager&& other) noexcept = default;

uint32_t LinkManager::generate_session_id() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    uint32_t id = static_cast<uint32_t>(now) ^
                  (static_cast<uint32_t>(::getpid()) << 16) ^ 0xA5A5A5A5u;
    return id == 0 ? 1u : id;
}

bool LinkManager::init(uint32_t session_id) noexcept {
    // Prepare the new reactor first so a failure keeps the current state intact.
    EpollFd new_epoll;
    if (!new_epoll.create()) return false;

    TimerFd new_timer;
    if (!new_timer.create(true)) return false;  // non-blocking timerfd
    if (!new_epoll.add(new_timer.get(), EPOLLIN, kTimerTag)) return false;

    // Ensure one fixed slot per valid Link ID (0 .. MAX_LINKS-1).
    try {
        if (links_.size() < MAX_LINKS) links_.resize(MAX_LINKS);
    } catch (...) {
        errno = ENOMEM;
        return false;
    }

    // Reset any previous links/timers only after the new setup succeeded.
    for (LinkSlot& slot : links_) {
        if (slot.transport) {
            slot.transport->close();
            slot.transport.reset();
        }
        slot.status = LinkStatus{};
        slot.pending.clear();
        slot.next_probe_seq = 0;
        slot.peer_session_id = 0;
        slot.last_peer_probe_seq = 0;
        slot.last_peer_update = TimePoint{};
        slot.has_peer = false;
    }

    epoll_ = std::move(new_epoll);
    timer_ = std::move(new_timer);
    probe_config_ = ProbeConfig{};
    session_id_ = (session_id == 0) ? generate_session_id() : session_id;
    initialized_ = true;
    running_ = false;
    return true;
}

bool LinkManager::configure_probe(const ProbeConfig& config) noexcept {
    if (config.probe_interval_ns == 0 || config.probe_timeout_ns == 0 ||
        config.ewma_alpha <= 0.0 || config.ewma_alpha > 1.0) {
        errno = EINVAL;
        return false;
    }
    probe_config_ = config;
    return true;
}

bool LinkManager::send_probe(uint8_t link_id, LinkSlot& slot) noexcept {
    if (!slot.transport) {
        errno = ENODEV;
        return false;
    }

    uint8_t buffer[MAX_UDP_PAYLOAD] = {};
    PacketSend packet{};
    packet.common_header.version = PROTOCOL_VERSION;
    packet.common_header.type = PacketType::PROBE;
    packet.common_header.type_seq = slot.next_probe_seq;
    packet.common_header.link_id = link_id;
    packet.common_header.session_id = session_id_;
    packet.common_header.payload_length = 0;
    packet.data = nullptr;
    packet.data_size = 0;

    if (!packet_encode(packet, buffer, sizeof(buffer))) {
        errno = EINVAL;
        return false;
    }

    const TimePoint now = Clock::now();
    if (!slot.transport->send(buffer, COMMON_HEADER_SIZE)) {
        return false;
    }

    ++slot.status.probes_sent;
    slot.pending.push_back(PendingProbe{slot.next_probe_seq, now});
    ++slot.next_probe_seq;
    return true;
}

// 执行一轮探测：遍历每条已注册链路，发送一个 PROBE（记录 pending），
// 然后清理该链路上超过 probe_timeout_ns 仍未确认的探针。
void LinkManager::probe_once() noexcept {
    if (!initialized_) return;

    const TimePoint now = Clock::now();
    for (std::size_t i = 0; i < links_.size() && i < MAX_LINKS; ++i) {
        LinkSlot& slot = links_[i];
        if (!slot.transport) continue;
        (void)send_probe(static_cast<uint8_t>(i), slot);
        expire_pending_probes(slot, now);
    }
}

// timerfd 到期分发入口：清掉到期计数，再执行依赖定时器的任务。
void LinkManager::handle_timer_event() noexcept {
    if (!initialized_) return;
    if (timer_.consume() == 0) return;
    probe_once();
}

// 启动周期探测：校验配置 -> 启动周期 timerfd -> 立即发首轮 PROBE。
// 先设置定时器再发首轮，避免 timer 设置失败时已经发出了 PROBE 的半成功状态。
bool LinkManager::start_probe() noexcept {
    if (!initialized_) {
        errno = EINVAL;
        return false;
    }
    if (probe_config_.probe_interval_ns == 0 ||
        probe_config_.probe_timeout_ns == 0 ||
        probe_config_.ewma_alpha <= 0.0 || probe_config_.ewma_alpha > 1.0) {
        errno = EINVAL;
        return false;
    }

    // Periodic timer: first expiry after one interval, then every interval.
    if (!timer_.set_relative(probe_config_.probe_interval_ns,
                             probe_config_.probe_interval_ns)) {
        return false;
    }

    // Send one PROBE immediately on every registered link.
    probe_once();
    return true;
}

bool LinkManager::stop_probe() noexcept {
    if (!initialized_) {
        errno = EINVAL;
        return false;
    }
    for (LinkSlot& slot : links_) {
        slot.pending.clear();
    }
    return timer_.disarm();
}

void LinkManager::expire_pending_probes(LinkSlot& slot, TimePoint now) noexcept {
    const auto timeout = std::chrono::nanoseconds(probe_config_.probe_timeout_ns);
    while (!slot.pending.empty()) {
        if (now - slot.pending.front().sent_at < timeout) break; // Not expired yet
        slot.pending.pop_front();
        ++slot.status.probes_lost;          // Increment lost probes count
        ++slot.status.consecutive_timeouts; // Increment consecutive timeouts count
    }
    update_loss_rate(slot);
}

void LinkManager::update_loss_rate(LinkSlot& slot) noexcept {
    if (slot.status.probes_sent == 0) {
        slot.status.packet_loss_rate = 0.0;
        return;
    }
    slot.status.packet_loss_rate =
        static_cast<double>(slot.status.probes_lost) /
        static_cast<double>(slot.status.probes_sent);
}

//Basic inquiry methods
std::size_t LinkManager::link_count() const noexcept {
    std::size_t count = 0;
    for (const LinkSlot& slot : links_) {
        if (slot.transport != nullptr) ++count;
    }
    return count;
}

bool LinkManager::has_link(uint8_t link_id) const noexcept {
    // Implementation for checking link existence
    return valid_link_id(link_id) && is_registered(link_id);
}

bool LinkManager::valid_link_id(uint8_t link_id) const noexcept {
    return link_id < links_.size();
}

bool LinkManager::is_registered(uint8_t link_id) const noexcept {
    return valid_link_id(link_id) && links_[link_id].transport != nullptr;
}

}  // namespace multipath
