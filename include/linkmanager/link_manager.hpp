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

/// @brief Scheduling, EWMA and state-transition configuration for probing.
struct ProbeConfig {
    uint64_t probe_interval_ns = 100'000'000ULL; ///< Periodic PROBE interval in nanoseconds (> 0).
    uint64_t probe_timeout_ns = 300'000'000ULL;  ///< Pending PROBE timeout in nanoseconds; must be >= probe_interval_ns.
    double EWMA_alpha_rtt = 0.125;               ///< EWMA smoothing factor for RTT (0, 1].
    double EWMA_beta_diff = 0.25;                ///< EWMA smoothing factor for jitter (0, 1].
    uint32_t degraded_threshold = 3;             ///< Consecutive timeouts >= this value switch state to Degraded.
    uint32_t down_threshold = 5;                 ///< Consecutive timeouts >= this value switch state to Down.
};

/// @brief Point-in-time snapshot of one link's health and probe statistics.
struct LinkStatus {
    LinkState state = LinkState::Down;       ///< Current link health state; starts Down.
    double rtt_ms = 0.0;                     ///< Smoothed RTT in milliseconds.
    double packet_loss_rate = 0.0;           ///< Packet loss ratio over the sliding loss window (0.0 .. 1.0).
    double jitter_ms = 0.0;                  ///< Smoothed RTT variation (jitter) in milliseconds.
    uint32_t consecutive_timeouts = 0;       ///< Consecutive timed-out probes; reset on valid PROBE_ACK.
    uint64_t probes_sent = 0;                ///< Number of successfully sent PROBEs.
    uint64_t acks_received = 0;              ///< Number of matched PROBE_ACKs.
    uint64_t probes_lost = 0;                ///< Number of PROBEs expired without an ACK.
    uint64_t duplicate_acks = 0;             ///< PROBE_ACKs that did not match any pending PROBE.
    uint64_t stale_probes = 0;               ///< Old/duplicate incoming PROBEs that did not refresh peer metadata.
};

/// @brief Owns up to MAX_LINKS transports and a single-thread epoll/timerfd probe loop.
///
/// Typical caller flow:
/// @code
/// LinkManager mgr(0, ProbeConfig{});               // 0 -> auto-generate session ID
/// mgr.add_link(0, std::make_unique<UdpTransport>(cfg));
/// mgr.set_packet_handler([](uint8_t id, const PacketView& pkt) {
///     // handle CTRL / VIDEO / FEC; copy pkt.payload if it must outlive callback
/// });
/// mgr.run();                                       // blocking loop; or drive poll_once()
/// @endcode
///
/// The manager is non-copyable. All received packets, timers and callbacks are
/// processed on the thread calling run()/poll_once().
class LinkManager {
public:
    /**
     * @brief Callback type for received non-probe packets.
     *
     * Invoked for decoded CTRL, VIDEO and FEC packets received on a managed
     * link. PROBE and PROBE_ACK packets are handled internally and never
     * forwarded to this callback.
     *
     * @param link_id Logical Link ID on which the packet arrived.
     * @param packet Decoded non-owning view; `packet.payload` points into the
     *               receive buffer and is valid only for the duration of the
     *               callback. Copy payload bytes if they must outlive the call.
     */
    using PacketHandler =
        std::function<void(uint8_t link_id, const PacketView& packet)>;

    /**
     * @brief Construct a LinkManager and initialize epoll/timerfd probing infrastructure.
     *
     * Creates epoll and a non-blocking CLOCK_MONOTONIC timerfd, registers the
     * timerfd in epoll, validates @p cfg, arms the periodic probe timer, and
     * prepares all LinkSlot entries. If @p session_id is 0, a non-zero random
     * session ID is generated via generate_sessionid().
     *
     * @param session_id Local session ID; pass 0 to auto-generate a non-zero ID.
     * @param cfg Probe interval, timeout, EWMA coefficients and state thresholds.
     *            Requires `probe_interval_ns > 0` and
     *            `probe_timeout_ns >= probe_interval_ns`.
     *
     * @note This constructor is fatal on invalid config or OS errors: it prints
     *       an error and calls `std::exit(EXIT_FAILURE)`.
     * @note The periodic probe timer is armed immediately; probe packets are
     *       sent when `poll_once()`/`run()` processes the first timer event (and
     *       `run()` also sends an initial probe round before entering the loop).
     * @see add_link(), set_packet_handler(), run(), poll_once()
     */
    explicit LinkManager(uint32_t session_id = 0, ProbeConfig cfg = {});
    LinkManager(const LinkManager&) = delete;
    LinkManager& operator=(const LinkManager&) = delete;

    /**
     * @brief Open a transport and register it under a logical Link ID.
     *
     * Takes ownership of @p transport, moves it into slot @p link_id, calls
     * `transport->open()`, and registers `transport->fd()` with epoll for
     * EPOLLIN using @p link_id as the epoll tag.
     *
     * @param link_id Logical Link ID in [0, MAX_LINKS). Slot must be unoccupied.
     * @param transport Transport implementation (UDP now, LoRa/cellular later);
     *                  must be non-null. Ownership transfers to LinkManager.
     * @return true on successful open + epoll registration; false otherwise
     *         (errno is preserved when applicable).
     *
     * @note Call before run() so the link participates in probes and I/O.
     *       On failure the transport is closed and the link is not usable.
     * @warning Do not keep a raw pointer to @p transport and do not call
     *          add_link() twice for the same link_id.
     */
    bool add_link(uint8_t link_id, std::unique_ptr<Transport> transport);

    /**
     * @brief Encode and send one upper-layer packet through a specific link.
     *
     * Validates @p link_id is registered, encodes @p packet with
     * `packet_encode()` into a stack buffer sized MAX_UDP_PAYLOAD, and sends
     * exactly `COMMON_HEADER_SIZE + payload_length` bytes through the link's
     * Transport.
     *
     * @param link_id Registered destination link ID.
     * @param packet Packet descriptor whose header and data must satisfy
     *               protocol validation rules (version, type, link_id,
     *               payload_length, FEC header if applicable).
     * @return true if encoding succeeded and Transport::send() accepted the
     *         whole datagram; false otherwise (errno set when possible).
     *
     * @note Does not allocate and does not retain any pointer from @p packet
     *       after returning. PROBE/PROBE_ACK packets are sent internally by the
     *       probe machinery, not via this application send API.
     */
    bool send_packet(uint8_t link_id, const PacketSend& packet);

    /**
     * @brief Install or replace the callback for received non-probe packets.
     *
     * @param handler Callback invoked as `handler(link_id, packet_view)` for
     *                CTRL/VIDEO/FEC packets; pass an empty PacketHandler to
     *                remove a previously installed callback.
     *
     * @note Callback runs synchronously inside poll_once()/run() on the event
     *       loop thread; keep it short and non-blocking. Do not store the
     *       non-owning PacketView/payload pointer beyond the callback.
     */
    void set_packet_handler(PacketHandler handler);

    /**
     * @brief Dispatch one decoded packet received on a link.
     *
     * Routes the packet by type:
     * - PROBE: update peer probe metadata and reply with PROBE_ACK.
     * - PROBE_ACK: match pending probe, compute RTT, update loss/state.
     * - Other types: invoke the installed PacketHandler (if any).
     *
     * @param link_id Link on which the packet arrived; must be registered.
     * @param packet Decoded packet view from `packet_decode()`; `payload` must
     *               remain valid for the duration of the call.
     * @return true if handled/dispatched successfully; false if @p link_id is
     *         invalid or not registered.
     *
     * @note Normally called internally by on_readable(); exposed publicly for
     *       tests and direct injection. Lookup uses @p link_id, not
     *       `packet.common_header.link_id`.
     */
    bool recv_packet(uint8_t link_id, const PacketView& packet);

    /**
     * @brief Copy a snapshot of a registered link's status.
     *
     * @param link_id Link ID to query.
     * @param out Receives a copy of the current LinkStatus; unmodified on failure.
     * @return true on success; false if @p link_id is out of range or the link
     *         has not been registered (errno = EINVAL).
     *
     * @note The output is a snapshot; later events do not update @p out.
     */
    bool get_link_status(uint8_t link_id, LinkStatus& out) const;

    /**
     * @brief Generate a non-zero random session ID.
     *
     * Uses `getrandom()` on Linux. Returns 1 as a safe fallback if the syscall
     * fails or produces 0.
     *
     * @return Non-zero 32-bit session ID.
     * @note The constructor calls this automatically when session_id == 0;
     *       exposed for callers that want to generate an ID explicitly.
     */
    uint32_t generate_sessionid();

    /**
     * @brief Arm the probe timer and run the blocking epoll event loop.
     *
     * Re-arms the timerfd with `probe_interval_ns`, immediately sends one
     * PROBE on every registered link, sets `running_ = true`, and processes
     * epoll events via `poll_once(-1)` until `stop()` is called.
     *
     * @return 0 after a normal stop(); -1 if timer re-arming or epoll wait fails.
     *
     * @note Blocking call: owns the calling thread until stop(). Register links
     *       and set the packet handler before calling. stop() only clears the
     *       running flag, so it takes effect when epoll_wait returns.
     */
    int run();

    /**
     * @brief Wait for and process one batch of epoll events.
     *
     * Forwards timerfd events (tag kTimerTag) to on_timer() and link fd events
     * to on_readable(). Timerfd expirations are consumed inside on_timer().
     *
     * @param timeout_ms Timeout passed to epoll_wait: -1 blocks indefinitely,
     *                   0 returns immediately, >0 waits up to that many ms.
     * @return true if the wait completed (including timeout with no events or
     *         EINTR); false on fatal epoll error (errno set).
     *
     * @note Useful for tests or embedding LinkManager in an external event
     *       loop without calling run(). Does not send the initial probe round
     *       itself (`run()` does that).
     */
    bool poll_once(int timeout_ms);

    /**
     * @brief Handle one periodic probe tick.
     *
     * Consumes the timerfd expiration count; if the timer has expired, iterates
     * registered links to:
     * 1. expire pending probes older than `probe_timeout_ns` (update lost count,
     *    sliding loss window, timeout counter and link state);
     * 2. send the next PROBE on each link.
     *
     * @note Normally invoked internally by poll_once() when the timerfd is
     *       readable; public mainly for deterministic tests. Calling it before
     *       the timer expires is a harmless no-op because `consume()` returns 0.
     */
    void on_timer();

    /**
     * @brief Request the running event loop to stop after the current poll batch.
     *
     * @note Only clears `running_`; does not close transports, unregister fds,
     *       or disarm the timer. Transport/epoll resources are released when the
     *       LinkManager is destroyed.
     */
    void stop() { running_ = false; }

    /**
     * @brief Get the local non-zero session ID associated with this manager.
     * @return Session ID used in outgoing PROBE/PROBE_ACK headers.
     */
    uint32_t session_id() const noexcept { return session_id_; }

private:
    using Clock = std::chrono::steady_clock;

    /// @brief One outstanding PROBE waiting for its matching PROBE_ACK.
    struct PendingProbe {
        uint32_t type_seq = 0;       ///< PROBE Type Sequence value.
        Clock::time_point sent_at{}; ///< Monotonic send timestamp used for RTT/timeout.
    };

    /// @brief Complete runtime state for one logical link slot.
    struct LinkSlot {
        std::unique_ptr<Transport> transport; ///< Owned transport; null means unregistered.
        LinkStatus status{};                  ///< Current metrics and health state.
        std::deque<PendingProbe> pending;     ///< Outstanding PROBEs in send order.
        static constexpr std::size_t kMaxLossWindow = 20; ///< Recent ACK/loss samples kept for loss rate.
        std::deque<bool> loss_window;         ///< true = lost probe, false = received ACK.
        uint32_t next_probe_seq = 0;          ///< Next PROBE Type Sequence (wraps mod 2^32).
        uint32_t peer_session_id = 0;         ///< Last accepted peer session ID.
        uint32_t peer_probe_seq = 0;          ///< Last accepted peer PROBE sequence.
        bool has_peer = false;                ///< True after at least one valid peer PROBE/ACK.
    };

    /// @brief Drain readable datagrams from a link until EAGAIN and dispatch them.
    void on_readable(uint8_t link_id);

    /// @brief Encode and send one PROBE; on success record pending and counters.
    bool send_probe_once(uint8_t link_id, uint32_t seq, uint32_t session_id);

    /// @brief Build and send PROBE_ACK for a received PROBE, echoing sender session.
    bool handle_probe_packet(uint8_t link_id, const PacketView& packet);

    /// @brief Update EWMA RTT and jitter for a matched ACK timestamp.
    bool update_status(uint8_t link_id, Clock::time_point sent_at);

    /// @brief Validate PROBE_ACK fields, match pending probe, update RTT/loss/state.
    bool handle_probe_ack(uint8_t link_id, const PacketView& packet);

    static constexpr uint32_t kTimerTag = 0x80000000u; ///< epoll tag identifying timerfd events.
    static constexpr uint32_t kMaxLinks = MAX_LINKS;   ///< Maximum number of link slots.

    EpollFd epoll_;                              ///< epoll reactor watching timerfd and link fds.
    TimerFd timer_;                              ///< Periodic monotonic timerfd for probing.
    std::array<LinkSlot, MAX_LINKS> links_{};    ///< Fixed per-Link-ID runtime slots.
    PacketHandler on_packet_;                    ///< Callback for non-probe received packets.
    ProbeConfig cfg_{};                          ///< Probe scheduling and EWMA configuration.
    uint32_t session_id_ = 0;                    ///< Local session ID used in probe packets.
    bool running_ = false;                       ///< Flag controlled by run()/stop().

    /// @brief Append a loss/ACK sample, trim to window size and recompute loss rate.
    void loss_window_update(uint8_t link_id, bool lost);

    /// @brief Recompute Down/Degraded/Active from peer presence and timeout count.
    void update_link_state(uint8_t link_id);
};

}  // namespace multipath
