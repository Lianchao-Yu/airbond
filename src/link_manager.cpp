#include "linkmanager/link_manager.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <sys/epoll.h>
#include <unistd.h>
#include <utility>

namespace multipath {

// C++17 static constexpr data members are implicitly inline; this keeps an
// out-of-line declaration for older build tooling/debuggers.
constexpr uint32_t LinkManager::kTimerTag;

// ================================================================ lifecycle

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

// Create epoll/timerfd, register timerfd with kTimerTag, and initialize slots.
// Does not arm the timer; start_probe()/stop_probe() control timer activity.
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

// ================================================================ link lifecycle

// Open and register a transport under link_id. On failure the slot remains
// unregistered and the transport is closed/reset without leaking an fd.
bool LinkManager::add_link(uint8_t link_id,
                           std::unique_ptr<Transport> transport) noexcept {
    if (!initialized_) {
        errno = EINVAL;
        return false;
    }
    if (!valid_link_id(link_id) || !transport) {
        errno = EINVAL;
        return false;
    }
    if (is_registered(link_id)) {
        errno = EEXIST;
        return false;
    }

    // Open the transport before touching the slot; rollback on any failure.
    if (!transport->open()) return false;

    const int fd = transport->fd();
    if (fd < 0) {
        errno = EINVAL;
        transport->close();
        return false;
    }
    if (!epoll_.add(fd, EPOLLIN, static_cast<uint32_t>(link_id))) {
        transport->close();
        return false;
    }

    LinkSlot& slot = links_[link_id];
    slot.transport = std::move(transport);
    slot.status = LinkStatus{};
    slot.pending.clear();
    slot.next_probe_seq = 0;
    slot.peer_session_id = 0;
    slot.last_peer_probe_seq = 0;
    slot.last_peer_update = TimePoint{};
    slot.has_peer = false;
    return true;
}

// Unregister link_id: delete its fd from epoll, close the transport, and
// reset all per-link runtime state.
bool LinkManager::remove_link(uint8_t link_id) noexcept {
    if (!valid_link_id(link_id)) {
        errno = EINVAL;
        return false;
    }
    if (!is_registered(link_id)) {
        errno = ENOENT;
        return false;
    }

    LinkSlot& slot = links_[link_id];
    bool ok = true;
    const int fd = slot.transport->fd();
    if (fd >= 0 && !epoll_.del(fd) && errno != ENOENT) ok = false;

    slot.transport->close();
    slot.transport.reset();
    slot.status = LinkStatus{};
    slot.pending.clear();
    slot.next_probe_seq = 0;
    slot.peer_session_id = 0;
    slot.last_peer_probe_seq = 0;
    slot.last_peer_update = TimePoint{};
    slot.has_peer = false;
    return ok;
}

// ================================================================ probe control

// Validate and store the probe policy. Does not start or arm the timer.
bool LinkManager::configure_probe(const ProbeConfig& config) noexcept {
    if (config.probe_interval_ns == 0 || config.probe_timeout_ns == 0 ||
        config.ewma_alpha <= 0.0 || config.ewma_alpha > 1.0) {
        errno = EINVAL;
        return false;
    }
    probe_config_ = config;
    return true;
}

// Start periodic probing: arm the timer first (so a setup error is atomic),
// then send the first PROBE round immediately on all registered links.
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

    // Arm the periodic timer first; on failure do not send the first round.
    if (!timer_.set_relative(probe_config_.probe_interval_ns,
                             probe_config_.probe_interval_ns)) {
        return false;
    }

    // First round immediately, then the timer drives subsequent rounds.
    probe_once();
    return true;
}

// Stop periodic probing: disarm the timer and drop all unresolved probes.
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

// ================================================================ event loop

// Blocking event loop; exits on stop() (return 0) or fatal epoll error (1).
int LinkManager::run() noexcept {
    if (!initialized_) {
        errno = EINVAL;
        return 1;
    }
    running_ = true;
    while (running_) {
        if (!poll_once(-1)) {
            running_ = false;
            return 1;
        }
    }
    return 0;
}

// Wait for one batch of epoll events and dispatch them by tag. timeout_ms
// follows epoll_wait(): -1 blocks forever, 0 returns immediately.
bool LinkManager::poll_once(int timeout_ms) noexcept {
    if (!initialized_) {
        errno = EINVAL;
        return false;
    }

    constexpr int kMaxEvents = 16;
    epoll_event events[kMaxEvents];
    const int ready = epoll_.wait(events, kMaxEvents, timeout_ms);
    if (ready < 0) return false;  // EpollFd::wait already retries EINTR

    for (int i = 0; i < ready; ++i) {
        const uint32_t tag = events[i].data.u32;
        const uint32_t ev = events[i].events;
        if (tag == kTimerTag) {
            handle_timer_event();
        } else if (tag < MAX_LINKS) {
            handle_link_event(static_cast<uint8_t>(tag), ev);
        }
    }
    return true;
}

// ================================================================ event dispatch

// Timerfd became readable: consume the expiration count, then run timed tasks.
// New timed tasks (state refresh, stats, etc.) can be appended here.
void LinkManager::handle_timer_event() noexcept {
    if (!initialized_) return;
    if (timer_.consume() == 0) return;
    probe_once();
}

// Handle events for one link: disable on EPOLLERR/EPOLLHUP, otherwise drain
// all pending datagrams on EPOLLIN until the transport reports EAGAIN.
void LinkManager::handle_link_event(uint8_t link_id, uint32_t events) noexcept {
    if (!is_registered(link_id)) return;
    LinkSlot& slot = links_[link_id];

    // A fatal epoll state stays ready in level-triggered mode; disable it.
    if (events & (EPOLLERR | EPOLLHUP)) {
        disable_link(link_id, events);
        return;
    }
    if (!(events & EPOLLIN)) return;

    // Non-blocking transport: drain all queued datagrams until EAGAIN.
    for (;;) {
        if (!is_registered(link_id)) return;
        uint8_t buffer[2048];
        const ssize_t n = slot.transport->recv(buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            disable_link(link_id, events);
            return;
        }
        handle_datagram(link_id, slot, buffer, static_cast<std::size_t>(n));
    }
}

// Decode one received datagram and route it: probes stay inside LinkManager,
// while CTRL/VIDEO/FEC packets are delivered through packet_handler_.
void LinkManager::handle_datagram(uint8_t link_id, LinkSlot& slot,
                                  const uint8_t* data,
                                  std::size_t len) noexcept {
    PacketView view;
    if (!packet_decode(data, len, view)) return;
    const CommonHeader& header = view.common_header;

    // The packet must arrive on the link it claims in its common header.
    if (header.link_id != link_id) return;

    switch (header.type) {
    case PacketType::PROBE:
        handle_probe(link_id, slot, view);
        break;
    case PacketType::PROBE_ACK:
        handle_probe_ack(link_id, slot, view);
        break;
    case PacketType::CTRL:
    case PacketType::VIDEO:
    case PacketType::FEC:
        if (packet_handler_) packet_handler_(link_id, view);
        break;
    default:
        break;
    }
}

// Disable a link after a fatal epoll/transport error: mark it Down, remove its
// fd from epoll, close the transport, and drop pending probe state.
void LinkManager::disable_link(uint8_t link_id, uint32_t events) noexcept {
    (void)events;  // EPOLLERR / EPOLLHUP only affects the fatal-state decision above
    if (!valid_link_id(link_id) || !links_[link_id].transport) return;

    LinkSlot& slot = links_[link_id];
    slot.status.state = LinkState::Down;
    const int fd = slot.transport->fd();
    if (fd >= 0) (void)epoll_.del(fd);
    slot.transport->close();
    slot.transport.reset();
    slot.pending.clear();
    slot.has_peer = false;
}

// ================================================================ probe handling

// Send one PROBE on link_id and record it in pending with its monotonic send
// time. Only increments counters/sequence after the transport accepted it.
bool LinkManager::send_probe(uint8_t link_id, LinkSlot& slot) noexcept {
    if (!slot.transport) {
        errno = ENODEV;
        return false;
    }

    const uint32_t seq = slot.next_probe_seq;
    const TimePoint sent_at = Clock::now();
    if (!send_simple_packet(slot, link_id, PacketType::PROBE, seq,
                            session_id_)) {
        return false;
    }

    ++slot.status.probes_sent;
    slot.pending.push_back(PendingProbe{seq, sent_at});
    slot.next_probe_seq = seq + 1;  // wraps modulo 2^32
    return true;
}

// Reply with PROBE_ACK copying the PROBE's session ID, Link ID and type_seq.
bool LinkManager::send_probe_ack(uint8_t link_id, LinkSlot& slot,
                                 const PacketView& probe) noexcept {
    const CommonHeader& header = probe.common_header;
    return send_simple_packet(slot, link_id, PacketType::PROBE_ACK,
                              header.type_seq, header.session_id);
}

// Encode and send a protocol packet with empty payload (PROBE / PROBE_ACK).
bool LinkManager::send_simple_packet(LinkSlot& slot, uint8_t link_id,
                                     PacketType type, uint32_t type_seq,
                                     uint32_t session_id) noexcept {
    if (!slot.transport) {
        errno = ENODEV;
        return false;
    }

    uint8_t buffer[MAX_UDP_PAYLOAD] = {};
    PacketSend packet{};
    packet.common_header.version = PROTOCOL_VERSION;
    packet.common_header.type = type;
    packet.common_header.type_seq = type_seq;
    packet.common_header.link_id = link_id;
    packet.common_header.session_id = session_id;
    packet.common_header.payload_length = 0;
    packet.data = nullptr;
    packet.data_size = 0;

    if (!packet_encode(packet, buffer, sizeof(buffer))) {
        errno = EINVAL;
        return false;
    }
    return slot.transport->send(buffer, COMMON_HEADER_SIZE);
}

// Receiver side: track the newest PROBE per (Session ID, Link ID) and always
// answer a valid PROBE through the transport it arrived on.
void LinkManager::handle_probe(uint8_t link_id, LinkSlot& slot,
                               const PacketView& view) noexcept {
    if (view.common_header.type != PacketType::PROBE) return;

    const CommonHeader& header = view.common_header;
    const TimePoint now = Clock::now();

    // Track the newest legal PROBE per (Session ID, Link ID); old/duplicate
    // probes still get an ACK but must not overwrite newer peer metadata.
    const bool newer =
        !slot.has_peer || header.session_id != slot.peer_session_id ||
        sequence_is_newer(header.type_seq, slot.last_peer_probe_seq);
    if (newer) {
        slot.peer_session_id = header.session_id;
        slot.last_peer_probe_seq = header.type_seq;
        slot.last_peer_update = now;
        slot.has_peer = true;
    } else {
        ++slot.status.stale_probes;
    }

    (void)send_probe_ack(link_id, slot, view);
}

// Sender side: match PROBE_ACK against pending, compute RTT, and update stats.
// ACKs with wrong session/link or unknown sequence are ignored/counted stale.
void LinkManager::handle_probe_ack(uint8_t link_id, LinkSlot& slot,
                                   const PacketView& view) noexcept {
    if (view.common_header.type != PacketType::PROBE_ACK) return;

    const CommonHeader& header = view.common_header;
    if (header.link_id != link_id || header.session_id != session_id_) return;

    auto it = std::find_if(slot.pending.begin(), slot.pending.end(),
                           [&header](const PendingProbe& probe) {
                               return probe.type_seq == header.type_seq;
                           });
    if (it == slot.pending.end()) {
        ++slot.status.duplicate_acks;
        return;
    }

    const TimePoint now = Clock::now();
    const double rtt_ms =
        std::chrono::duration<double, std::milli>(now - it->sent_at).count();
    slot.pending.erase(it);

    ++slot.status.acks_received;
    slot.status.consecutive_timeouts = 0;
    update_rtt(slot, rtt_ms);
    update_loss_rate(slot);
}

// ================================================================ metrics / timers

// One probe round: send a PROBE on each registered link and expire timed-out
// pending probes. Shared by start_probe() and handle_timer_event().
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

// Drop pending probes older than probe_timeout_ns (FIFO order) and count them
// as lost; pending is ordered by send time so only the front can be expired.
void LinkManager::expire_pending_probes(LinkSlot& slot, TimePoint now) noexcept {
    const auto timeout = std::chrono::nanoseconds(probe_config_.probe_timeout_ns);
    while (!slot.pending.empty()) {
        if (now - slot.pending.front().sent_at < timeout) break;
        slot.pending.pop_front();
        ++slot.status.probes_lost;
        ++slot.status.consecutive_timeouts;
    }
    update_loss_rate(slot);
}

// Update EWMA RTT and jitter; the first sample initializes both values.
void LinkManager::update_rtt(LinkSlot& slot, double rtt_ms) noexcept {
    const double alpha = probe_config_.ewma_alpha;
    if (slot.status.acks_received <= 1) {
        slot.status.rtt_ms = rtt_ms;
        slot.status.jitter_ms = 0.0;
        return;
    }
    const double prev = slot.status.rtt_ms;
    slot.status.rtt_ms = alpha * rtt_ms + (1.0 - alpha) * prev;
    slot.status.jitter_ms =
        alpha * std::fabs(rtt_ms - prev) + (1.0 - alpha) * slot.status.jitter_ms;
}

// Loss rate = lost probes / sent probes (0 when nothing was sent yet).
void LinkManager::update_loss_rate(LinkSlot& slot) noexcept {
    if (slot.status.probes_sent == 0) {
        slot.status.packet_loss_rate = 0.0;
        return;
    }
    slot.status.packet_loss_rate =
        static_cast<double>(slot.status.probes_lost) /
        static_cast<double>(slot.status.probes_sent);
}

// ================================================================ queries / send

// Count slots that currently own a registered Transport.
std::size_t LinkManager::link_count() const noexcept {
    std::size_t count = 0;
    for (const LinkSlot& slot : links_) {
        if (slot.transport != nullptr) ++count;
    }
    return count;
}

// Public existence/registration query (independent of LinkStatus::state).
bool LinkManager::has_link(uint8_t link_id) const noexcept {
    return valid_link_id(link_id) && is_registered(link_id);
}

// Copy a link's status snapshot; returns false if the link is not registered.
bool LinkManager::get_link_status(uint8_t link_id, LinkStatus& out) const noexcept {
    if (!is_registered(link_id)) return false;
    out = links_[link_id].status;
    return true;
}

// Encode an upper-layer packet and send it through the requested registered
// link; the packet's common header Link ID must match link_id.
bool LinkManager::send_packet(uint8_t link_id,
                              const PacketSend& packet) noexcept {
    if (!is_registered(link_id)) {
        errno = ENODEV;
        return false;
    }
    if (packet.common_header.link_id != link_id) {
        errno = EINVAL;
        return false;
    }

    uint8_t buffer[MAX_UDP_PAYLOAD] = {};
    if (!packet_encode(packet, buffer, sizeof(buffer))) {
        errno = EINVAL;
        return false;
    }
    const std::size_t total =
        COMMON_HEADER_SIZE + packet.common_header.payload_length;
    return links_[link_id].transport->send(buffer, total);
}

// Install/replace the callback for received non-probe packets.
void LinkManager::set_packet_handler(PacketHandler handler) noexcept {
    packet_handler_ = std::move(handler);
}

// Compare probe sequences across 32-bit wrap-around.
bool LinkManager::sequence_is_newer(uint32_t new_seq, uint32_t old_seq) noexcept {
    // Modulo-2^32 comparison: a wrapped small sequence can still be newer.
    return static_cast<int32_t>(new_seq - old_seq) > 0;
}

// Range check against the initialized slot table.
bool LinkManager::valid_link_id(uint8_t link_id) const noexcept {
    return link_id < links_.size();
}

// Registration check: the slot owns a Transport (open + epoll registered).
bool LinkManager::is_registered(uint8_t link_id) const noexcept {
    return valid_link_id(link_id) && links_[link_id].transport != nullptr;
}

}  // namespace multipath
