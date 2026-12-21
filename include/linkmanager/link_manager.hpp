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

enum class LinkState { Down = 0, Degraded = 1, Active = 2 };

struct ProbeConfig {
    uint64_t probe_interval_ns = 100'000'000ULL;
    uint64_t probe_timeout_ns = 300'000'000ULL;
    double EWMA_alpha_rtt = 0.125;  //used for updating the jitter
    double EWMA_beta_diff = 0.25;   //used for updating the rtt
    uint32_t degraded_threshold = 3; // consecutive timeouts > 3 -> Degraded (avoids jitter)
    uint32_t down_threshold = 5;     // consecutive timeouts > 5 -> Down
};

/**
 * @param rtt_ms: Round trip time with EWMA
 * @param probes_sent: The number of probe sent
 * @param acks_received: The number of acks probe received
 * @param packet_loss_rate: Packet loss rate
 * @param jitter_ms: Signal fluctuation with EWMA
 */
struct LinkStatus {
    LinkState state = LinkState::Down;
    double rtt_ms = 0.0, packet_loss_rate = 0.0, jitter_ms = 0.0;
    uint32_t consecutive_timeouts = 0;
    uint64_t probes_sent = 0, acks_received = 0, probes_lost = 0;
    uint64_t duplicate_acks = 0, stale_probes = 0;
};



class LinkManager {
public:
    /** 
    * @brief A function type for handling received packets.
    * 1. PacketHandler is a callback function that takes a link ID and a PacketView as parameters.
    * 2. Invoke set_packet_handler() to set a custom handler for processing received packets.
    * 3. The handler will be called whenever a packet is received on any of the managed links.
    *
    * The PacketView is a non-owning view: `payload` points into a stack receive
    * buffer and is valid only during the callback. Copy payload bytes if they
    * must outlive the callback (queued for FEC recovery, forwarding, etc.).
    */
    using PacketHandler =
        std::function<void(uint8_t link_id, const PacketView& packet)>; // callback for received packets

    /**
     * @brief Construct a new LinkManager instance.
     * @param session_id The session ID associated with this LinkManager.
     * @param cfg The probe configuration for the link manager.
     */
    explicit LinkManager(uint32_t session_id = 0, ProbeConfig cfg = {});
    LinkManager(const LinkManager&) = delete;
    LinkManager& operator=(const LinkManager&) = delete;

    bool add_link(uint8_t link_id, std::unique_ptr<Transport> transport);
    bool send_packet(uint8_t link_id, const PacketSend& packet);
    void set_packet_handler(PacketHandler handler); //Register callback function to handle receved packet which is not belong to PROBE/ACK
    bool recv_packet(uint8_t link_id, const PacketView &packet); //dispatch the received packets
    bool get_link_status(uint8_t link_id, LinkStatus& out) const;
    uint32_t generate_sessionid();
    int run();                       // arm timerfd and run epoll loop
    bool poll_once(int timeout_ms);  // one epoll batch (for tests)
    void on_timer();
    void stop() { running_ = false; }

    

    // Get the session ID associated with this LinkManager.
    uint32_t session_id() const noexcept { return session_id_; }

private:

    using Clock = std::chrono::steady_clock;

    // Used for evaluating the link quality
    struct PendingProbe {
        uint32_t type_seq = 0;       //Probe packet secquence
        Clock::time_point sent_at{}; //Time-stamp of when the probe is sent. Unit:nano-seconds
    };


    struct LinkSlot {
        std::unique_ptr<Transport> transport;
        LinkStatus status{};  //save the link status, including rtt, ewma, etc.
        std::deque<PendingProbe> pending; //pending probe deque. 
        static constexpr std::size_t kMaxLossWindow = 20; //loss window size
        std::deque<bool> loss_window; // true = 丢包，false = 收到 ACK
        uint32_t next_probe_seq = 0, peer_session_id = 0, peer_probe_seq = 0;
        bool has_peer = false;
    };

    // void on_timer();                   // send PROBE round + expire pending
    void on_readable(uint8_t link_id); // recv + decode + dispatch
    bool send_probe_once(uint8_t link_id, uint32_t seq,
                        uint32_t session_id);
    bool handle_probe_packet(uint8_t link_id, const PacketView &packet);
    bool update_status(uint8_t link_id, Clock::time_point sent_at); // update rtt, jitter, etc
    bool handle_probe_ack(uint8_t link_id, const PacketView& packet); // handle ack packet
    
    static constexpr uint32_t kTimerTag = 0x80000000u; // epoll tag for timerfd events
    static constexpr uint32_t kMaxLinks = MAX_LINKS; // maximum number of links supported
    EpollFd epoll_;
    TimerFd timer_;
    std::array<LinkSlot, MAX_LINKS> links_{};
    PacketHandler on_packet_;
    ProbeConfig cfg_{};  //Configure the probe. 
    uint32_t session_id_ = 0;  //the session_id is dedicated for each link manager.
    bool running_ = false;
    void loss_window_update(uint8_t link_id, bool lost); //update the lost rate. true = 丢包，false = 收到 ACK
    void update_link_state(uint8_t link_id); //更新链路状况, Down/Up
};

}  // namespace multipath
