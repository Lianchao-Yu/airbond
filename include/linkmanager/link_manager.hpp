#pragma once
#include "linkmanager/epoll.hpp"
#include "linkmanager/timerfd.hpp"
#include "protocal/protocal.hpp"
#include "transport/transport.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>

namespace multipath {

/// @brief Health state of a logical link.
enum class LinkState { Down = 0, Degraded = 1, Active = 2 };

/// @brief Static per-link capability bitmap.
enum LinkCap : uint8_t {
    kCapNone  = 0,
    kCapCtrl  = 1 << 0,
    kCapVideo = 1 << 1,
    kCapFec   = 1 << 2,
    kCapAll   = kCapCtrl | kCapVideo | kCapFec,
};

/// @brief Probe scheduling, EWMA smoothing and state thresholds.
struct ProbeConfig {
    uint64_t probe_interval_ns = 100'000'000ULL; ///< Must be > 0.
    uint64_t probe_timeout_ns = 300'000'000ULL;  ///< Must be >= probe_interval_ns.
    double EWMA_alpha_rtt = 0.125;               ///< RTT factor in (0, 1].
    double EWMA_beta_diff = 0.25;                ///< Jitter factor in (0, 1].

    uint32_t down_on_consecutive_timeouts = 5;    ///< Down when consecutive_timeouts >= this.
    double down_on_loss_rate = 0.60;              // 12/20 lost -> Down
    uint32_t degrade_on_consecutive_timeouts = 3; ///< Degraded when consecutive_timeouts >= this.
    double degrade_on_loss_rate = 0.20;           // 4/20 lost -> Degraded
    double degrade_on_rtt_ms = 150.0;             // below 300 ms probe_timeout_ns
    double degrade_on_jitter_ms = 30.0;           // high jitter degrades, does not kill the link
    double recover_loss_rate = 0.10;              // loss rate less than this can recover to Active
    double recover_on_rtt_ms = 100.0;             // rtt less than this can recover to Active
    double recover_on_jitter_ms = 15.0;           // jitter less than this can recover to Active
};

/// @brief Snapshot of one link's health and probe statistics.
struct LinkStatus {
    LinkState state = LinkState::Down;
    double rtt_ms = 0.0;
    double packet_loss_rate = 0.0; ///< Range [0.0, 1.0].
    double jitter_ms = 0.0;
    uint32_t consecutive_timeouts = 0; ///< Reset to 0 on a valid PROBE_ACK.
    uint64_t probes_sent = 0;
    uint64_t acks_received = 0;
    uint64_t probes_lost = 0;
    uint64_t duplicate_acks = 0; ///< PROBE_ACKs with no matching pending probe.
    uint8_t caps = kCapNone;     ///< Static capability bitmap reported by LinkManager.
    // uint64_t stale_probes = 0;   ///< Old/duplicate PROBEs rejected by sequence check.
};

using LinkSnapshot = LinkStatus;

/// @brief Manages up to MAX_LINKS links with a single-threaded epoll/timerfd loop.
///
/// Non-copyable. All callbacks run synchronously on the run()/poll_once() thread.
class LinkManager {
public:
    /// @brief Callback for received CTRL/VIDEO/FEC packets (not PROBE/PROBE_ACK).
    /// @note `packet.payload` is a non-owning view valid only during the callback;
    ///       copy it if the data must outlive the callback.
    using PacketHandler =
        std::function<void(uint8_t link_id, const PacketView& packet)>;

    /// @brief Construct the manager and initialize epoll/timerfd probing.
    /// @param session_id Local session ID; 0 auto-generates a non-zero ID.
    /// @param cfg Probe configuration; must satisfy ProbeConfig field constraints.
    /// @note Invalid config or OS errors print an error and call std::exit(EXIT_FAILURE).
    explicit LinkManager(uint32_t session_id = 0, ProbeConfig cfg = {});
    LinkManager(const LinkManager&) = delete;
    LinkManager& operator=(const LinkManager&) = delete;

    /// @brief Register a transport under a logical Link ID.
    /// @param link_id ID in [0, MAX_LINKS); slot must be unused.
    /// @param transport Non-null transport; ownership is transferred to the manager.
    /// @param caps Static capability bitmap for this link.
    /// @return true on success; false otherwise (errno preserved when possible).
    /// @note Call before run().
    bool add_link(uint8_t link_id, std::unique_ptr<Transport> transport,
                  uint8_t caps = kCapAll);

    /// @brief Remove a registered link and release its transport.
    /// @param link_id Link ID in [0, MAX_LINKS); slot must be registered.
    /// @return true on success; false otherwise (errno = EINVAL if invalid/unregistered).
    /// @note Removes the transport fd from epoll, closes the transport and resets
    ///       all per-link state so the slot can be added again.
    bool remove_link(uint8_t link_id);

    /// @brief Send one upper-layer packet on a registered link.
    /// @param link_id Destination link ID.
    /// @param packet Packet to encode/send; pointers need only remain valid during the call.
    /// @return true if the packet was sent; false otherwise.
    /// @note Zero dynamic allocation; no pointer from @p packet is retained after return.
    bool send_packet(uint8_t link_id, const PacketSend& packet);

  
    /**
     * @brief Registers the callback invoked on packet arrival.
     * Non-static member functions must be wrapped in a lambda capturing the target
     * object (e.g., @c [this] or @c [&ctrl]). Captured objects must outlive the
     * receive loop, or the handler must be cleared first.
     * @param handler Callback to invoke, or empty to clear.
     */
    void set_packet_handler(PacketHandler handler);

    /// @brief Dispatch a decoded packet received on a link (exposed for tests).
    /// @param link_id Registered link ID that identifies the slot; the lookup uses this
    ///        parameter, not `packet.common_header.link_id`.
    /// @param packet Decoded packet view whose payload stays valid during the call.
    /// @return true if handled; false if @p link_id is not registered.
    bool recv_packet(uint8_t link_id, const PacketView& packet);

    /// @brief Copy the current status snapshot of a registered link.
    /// @param link_id Link ID to query.
    /// @param out Receives the snapshot on success.
    /// @return true on success; false if @p link_id is invalid/unregistered
    ///         (on failure @p out is unchanged and errno = EINVAL).
    bool get_link_status(uint8_t link_id, LinkStatus& out) const;

    /// @brief Generate a non-zero 32-bit session ID.
    /// @return Random non-zero ID; falls back to 1 on failure or if 0 is produced.
    uint32_t generate_sessionid();

    /// @brief Run the blocking probe/event loop.
    /// @return 0 on normal stop(); -1 on timer or epoll error.
    /// @note Rearms the periodic timer, sends one initial PROBE round, then blocks
    ///       until stop() is called.
    int run();

    /// @brief Wait for and process one batch of epoll events.
    /// @param timeout_ms -1 blocks forever, 0 returns immediately, >0 waits up to that many ms.
    /// @return true on normal completion, timeout, or EINTR; false on fatal epoll error.
    bool poll_once(int timeout_ms);

    /// @brief Process one probe timer tick (exposed for tests).
    /// @note Expires timed-out pending PROBEs and sends the next PROBE round.
    ///       No-op without side effects if the timer has not expired.
    void on_timer();

    /// @brief Request the event loop to stop.
    /// @note Only clears the running flag; takes effect after the current epoll_wait returns.
    void stop() { running_ = false; }

    uint32_t session_id() const noexcept { return session_id_; }
    uint32_t peer_session_id(uint8_t link_id);

    /// @brief Get the current health state of a registered link.
    /// @param link_id Link ID in [0, MAX_LINKS); slot must be registered.
    /// @param out Receives the link state on success; unchanged on failure.
    /// @return true on success; false if @p link_id is invalid/unregistered
    ///         (errno = EINVAL).
    bool get_link_state(uint8_t link_id, LinkState& out) const noexcept;
    


private:
    using Clock = std::chrono::steady_clock;

    struct PendingProbe {
        uint32_t type_seq = 0;
        Clock::time_point sent_at{};
    };

    struct LinkSlot {
        std::unique_ptr<Transport> transport; ///< nullptr means this Link ID is unregistered.
        LinkStatus status{};
        std::deque<PendingProbe> pending;
        static constexpr std::size_t kMaxLossWindow = 20; //Max loss window size
        std::deque<bool> loss_window; ///< true = lost, false = ACK received.
        uint32_t next_probe_seq = 0;
        uint32_t peer_session_id = 0;
        // uint32_t peer_probe_seq = 0;
        bool has_peer = false; ///< Set by a valid PROBE_ACK only.
        uint8_t caps = kCapNone; ///< Static link capability bitmap.
    };

    void on_readable(uint8_t link_id);
    bool send_probe_once(uint8_t link_id, uint32_t seq, uint32_t session_id);
    bool handle_probe_packet(uint8_t link_id, const PacketView& packet);
    bool update_status(uint8_t link_id, Clock::time_point sent_at);
    bool handle_probe_ack(uint8_t link_id, const PacketView& packet);

    static constexpr uint32_t kTimerTag = 0x80000000u;
    static constexpr uint32_t kMaxLinks = MAX_LINKS;
    EpollFd epoll_;
    TimerFd timer_;
    std::array<LinkSlot, MAX_LINKS> links_{};
    PacketHandler on_packet_;
    ProbeConfig cfg_{};
    uint32_t session_id_ = 0;
    bool running_ = false;
    void loss_window_update(uint8_t link_id, bool lost);
    void update_link_state(uint8_t link_id);
};

}  // namespace multipath
