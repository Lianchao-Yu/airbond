#pragma once

#include "linkmanager/epoll.hpp"
#include "linkmanager/timerfd.hpp"
#include "protocal/protocal.hpp"
#include "transport/transport.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace multipath {

// Link health states (P2.6 will drive transitions from probe results).
//   Active   : stable link, RTT/loss/jitter within normal thresholds
//   Degraded : quality has clearly deteriorated
//   Down     : link is unavailable / failing probes
enum class LinkState {
    Down = 0,
    Degraded = 1,
    Active = 2,
};

struct ProbeConfig {
    uint64_t probe_interval_ns = 100'000'000ULL;  // 100 ms between PROBE packets
    uint64_t probe_timeout_ns = 300'000'000ULL;   // pending PROBE expires after 300 ms
    double ewma_alpha = 0.125;                    // RTT/jitter smoothing factor
};

struct LinkStatus {
    LinkState state = LinkState::Down;
    double rtt_ms = 0.0;             // smoothed RTT
    double packet_loss_rate = 0.0;   // 0.0 .. 1.0
    double jitter_ms = 0.0;          // smoothed RTT variation
    uint32_t consecutive_timeouts = 0;

    uint64_t probes_sent = 0;
    uint64_t acks_received = 0;
    uint64_t probes_lost = 0;
    uint64_t duplicate_acks = 0;
    uint64_t stale_probes = 0;
};

// Owns all links, the epoll reactor, the probe timer, and probe/RTT state.
// LinkManager is non-copyable; transports are injected with add_link() and
// owned by the manager afterwards.
class LinkManager {
public:
    // Event tag used for the timerfd in the epoll instance.
    static constexpr uint32_t kTimerTag = 0x80000000u;
    LinkManager() noexcept;
    ~LinkManager() noexcept;
    LinkManager(const LinkManager&) = delete;
    LinkManager& operator=(const LinkManager&) = delete;
    LinkManager(LinkManager&& other) noexcept;
    LinkManager& operator=(LinkManager&& other) noexcept;

    // Create epoll/timerfd and register the timerfd (does NOT arm it).
    // session_id == 0 generates a new non-zero session id.
    bool init(uint32_t session_id = 0) noexcept;

    // Probe 构建在通用 timer 之上：先 configure_probe()，再显式启停探测。
    //
    // start_probe()：启动周期探测。
    //   1. 校验 initialized_ 和 ProbeConfig；
    //   2. 将 timerfd 设为 probe_interval_ns 周期触发，失败直接返回；
    //   3. 立即调用 probe_once()，向每条已注册链路发送首轮 PROBE。
    //   之后每次到期由 handle_timer_event() 直接调用 probe_once()。
    // 返回 false 表示校验失败或 timerfd 设置失败（不会发出首轮 PROBE）。
    //
    // stop_probe()：停止周期探测（disarm timer 并清空各链路的 pending 探针）。
    bool configure_probe(const ProbeConfig& config) noexcept;
    bool start_probe() noexcept;
    bool stop_probe() noexcept;

    // Registration semantics:
    // A Link ID is "registered" iff its LinkSlot is occupied by a Transport
    // that was opened successfully and whose fd is registered in epoll_.
    // This is a lifecycle property (the logical link exists in this manager),
    // NOT a health state: a registered link may currently be Down/Degraded.
    // add_link() transitions unregistered -> registered (failure leaves it
    // unregistered); remove_link() transitions registered -> unregistered.
    //
    // Open and register a transport under a stable Link ID (0 .. MAX_LINKS-1).
    // Takes ownership of transport; fails on invalid/duplicate Link ID.
    bool add_link(uint8_t link_id, std::unique_ptr<Transport> transport) noexcept;

    // Remove a link (unregister): remove its fd from epoll, close its transport,
    // and clear the slot. After this has_link(link_id) is false.
    bool remove_link(uint8_t link_id) noexcept;

    // Event loop: runs until stop() is called or a fatal epoll error occurs.
    // Returns 0 on normal stop, 1 on error.
    int run() noexcept;

    // Process one batch of epoll events. Returns false on fatal epoll error.
    bool poll_once(int timeout_ms) noexcept;

    void stop() noexcept { running_ = false; }

    uint32_t session_id() const noexcept { return session_id_; }

    // Number of currently registered links.
    std::size_t link_count() const noexcept;

    // True iff link_id is currently registered (not a health/state check).
    bool has_link(uint8_t link_id) const noexcept;

    // Snapshot the current status of a link.
    bool get_link_status(uint8_t link_id, LinkStatus& out) const noexcept;

    // Encode and send an application/protocol packet through a specific link.
    bool send_packet(uint8_t link_id, const PacketSend& packet) noexcept;

    // Receive outlet: called for decoded non-PROBE packets (CTRL/VIDEO/FEC).
    // `packet.payload` is only valid for the duration of the callback.
    using PacketHandler =
        std::function<void(uint8_t link_id, const PacketView& packet)>;
    void set_packet_handler(PacketHandler handler) noexcept;

    // Sequence comparison modulo 2^32 (exposed for unit tests).
    static bool sequence_is_newer(uint32_t new_seq, uint32_t old_seq) noexcept;

private:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    struct PendingProbe {
        uint32_t type_seq = 0;
        TimePoint sent_at{};
    };

    struct LinkSlot {
        // Non-null iff this Link ID is registered (open + epoll registration
        // succeeded); cleared by remove_link(). Do not use status.state to
        // check existence: a registered link can be Down.
        std::unique_ptr<Transport> transport;
        LinkStatus status{};
        std::deque<PendingProbe> pending;
        uint32_t next_probe_seq = 0;

        // Receiver-side probe tracking (keyed by Session ID + Link ID).
        uint32_t peer_session_id = 0;
        uint32_t last_peer_probe_seq = 0;
        TimePoint last_peer_update{};
        bool has_peer = false;
    };

    bool valid_link_id(uint8_t link_id) const noexcept;
    // True iff the slot owns a registered Transport (open + epoll registered).
    // Independent of LinkStatus::state (health).
    bool is_registered(uint8_t link_id) const noexcept;

    // Reactor / event dispatch.
    void handle_link_event(uint8_t link_id, uint32_t events) noexcept;
    // timerfd 到期入口：consume() 清到期计数，然后依次执行依赖定时器的任务
    // （当前只有 probe_once()，后续可在此追加状态机刷新/统计等）。
    void handle_timer_event() noexcept;
    void handle_datagram(uint8_t link_id, LinkSlot& slot, const uint8_t* data,
                         std::size_t len) noexcept;

    // Probe protocol handlers.
    void handle_probe(uint8_t link_id, LinkSlot& slot,
                      const PacketView& view) noexcept;
    void handle_probe_ack(uint8_t link_id, LinkSlot& slot,
                          const PacketView& view) noexcept;
    // Private helper used by probe_once(); not exposed to upper layers.
    bool send_probe(uint8_t link_id, LinkSlot& slot) noexcept;
    bool send_probe_ack(uint8_t link_id, LinkSlot& slot,
                        const PacketView& probe) noexcept;
    // Encode and send a zero-payload protocol packet (PROBE / PROBE_ACK).
    bool send_simple_packet(LinkSlot& slot, uint8_t link_id, PacketType type,
                            uint32_t type_seq, uint32_t session_id) noexcept;

    // Timer / metric updates.
    // 执行一轮探测：对每条已注册链路发送一个 PROBE，并清理已超时的
    // pending 探针。被 start_probe()（首轮）和 handle_timer_event()（后续周期）调用。
    void probe_once() noexcept;
    void expire_pending_probes(LinkSlot& slot, TimePoint now) noexcept;
    void update_rtt(LinkSlot& slot, double rtt_ms) noexcept;
    void update_loss_rate(LinkSlot& slot) noexcept;
    void disable_link(uint8_t link_id, uint32_t events) noexcept;

    static uint32_t generate_session_id() noexcept;

    EpollFd epoll_;
    TimerFd timer_;
    std::vector<LinkSlot> links_{};
    PacketHandler packet_handler_;
    ProbeConfig probe_config_{};
    uint32_t session_id_ = 0;
    bool initialized_ = false;
    bool running_ = false;
};

}  // namespace multipath
