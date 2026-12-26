#include "linkmanager/link_manager.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sys/epoll.h>
#include <unistd.h>
#include <utility>
#include <cstdint>
#include <sys/random.h>
#include <iostream>
#include <cstring>

namespace multipath
{

    /*
    @brief Generate a random number for session id
    * session_id = 0 represent no device
    */
    uint32_t LinkManager::generate_sessionid()
    {
        uint32_t id = 0;
        ssize_t n = ::getrandom(&id, sizeof(id), 0);
        if (n != sizeof(id) || id == 0)
        {
            return 1u; // fallback if syscall fails or returns 0
        }
        return id;
    }

    /**
     * @brief Construct a new LinkManager instance.
     * @param session_id The session ID associated with this LinkManager.
     * To initialize the instance, invoke generate_sessionid() to create an unique session id.
     * @param cfg The probe configuration for the link manager.
     */
    LinkManager::LinkManager(uint32_t session_id, ProbeConfig cfg)
        : cfg_(cfg), session_id_(session_id)
    {

        if (session_id_ == 0)
            session_id_ = generate_sessionid();

        // 1. Create a non-blocking timerfd for periodic probe events.
        TimerFd timer;
        if (!timer.create(true))
        {
            std::perror("timerfd_create");
            std::exit(EXIT_FAILURE);
        }
        timer_ = std::move(timer);

        EpollFd epoll;
        if (!epoll.create())
        {
            std::perror("epoll_create1");
            std::exit(EXIT_FAILURE);
        }
        epoll_ = std::move(epoll);

        // 3. Validate probe config parameters.
        if (cfg_.probe_interval_ns == 0 || cfg_.probe_timeout_ns == 0 || cfg_.probe_timeout_ns < cfg_.probe_interval_ns)
        {
            std::fprintf(stderr, "Invalid probe config: interval=%lu timeout=%lu\n", cfg_.probe_interval_ns, cfg_.probe_timeout_ns);
            std::exit(EXIT_FAILURE);
        }

        if (!(cfg.EWMA_alpha_rtt > 0.0 && cfg.EWMA_alpha_rtt <= 1.0) ||
            !(cfg.EWMA_beta_diff > 0.0 && cfg.EWMA_beta_diff <= 1.0))
        {

            std::fprintf(stderr, "Invalid probe config: EWMA_alpha_rtt/EWMA_beta_diff\n");
            std::exit(EXIT_FAILURE);
        }

        if (cfg_.degrade_on_consecutive_timeouts == 0 ||
            cfg_.down_on_consecutive_timeouts <= cfg_.degrade_on_consecutive_timeouts)
        {
            std::fprintf(stderr, "Invalid probe config: consecutive timeout thresholds\n");
            std::exit(EXIT_FAILURE);
        }

        // Negated range/ordering checks also reject NaN values.
        if (!(cfg_.recover_loss_rate >= 0.0 && cfg_.recover_loss_rate <= 1.0) ||
            !(cfg_.degrade_on_loss_rate >= 0.0 && cfg_.degrade_on_loss_rate <= 1.0) ||
            !(cfg_.down_on_loss_rate >= 0.0 && cfg_.down_on_loss_rate <= 1.0) ||
            !(cfg_.recover_loss_rate < cfg_.degrade_on_loss_rate &&
              cfg_.degrade_on_loss_rate < cfg_.down_on_loss_rate))
        {
            std::fprintf(stderr, "Invalid probe config: loss-rate thresholds\n");
            std::exit(EXIT_FAILURE);
        }

        const double probe_timeout_ms =
            static_cast<double>(cfg_.probe_timeout_ns) / 1'000'000.0;
        if (!(cfg_.recover_on_rtt_ms > 0.0 &&
              cfg_.recover_on_rtt_ms < cfg_.degrade_on_rtt_ms) ||
            !(cfg_.degrade_on_rtt_ms > 0.0 &&
              cfg_.degrade_on_rtt_ms < probe_timeout_ms))
        {
            std::fprintf(stderr, "Invalid probe config: RTT thresholds\n");
            std::exit(EXIT_FAILURE);
        }

        if (!(cfg_.recover_on_jitter_ms >= 0.0 &&
              cfg_.recover_on_jitter_ms < cfg_.degrade_on_jitter_ms) ||
            !(cfg_.degrade_on_jitter_ms > 0.0))
        {
            std::fprintf(stderr, "Invalid probe config: jitter thresholds\n");
            std::exit(EXIT_FAILURE);
        }

        // 4. Configure the timerfd to fire every probe_interval_ns.
        if (!timer_.set_relative(cfg_.probe_interval_ns, cfg_.probe_interval_ns))
        {
            std::perror("timerfd_settime");
            std::exit(EXIT_FAILURE);
        }

        // 5. Register the timerfd with epoll to receive EPOLLIN events.
        if (!epoll_.add(timer_.get(), EPOLLIN, kTimerTag))
        {
            std::perror("epoll_ctl");
            std::exit(EXIT_FAILURE);
        }
    }

    // Open a transport, register its fd in epoll, and attach it to link_id.
    /**
     * @brief Add a new link to the LinkManager.
     * @param link_id The ID of the link to add.
     * @param transport A unique pointer to the transport to associate with the link.
     * @param caps Static capability bitmap for the link.
     * @return true if the link was added successfully; false otherwise.
     */
    bool LinkManager::add_link(uint8_t link_id, std::unique_ptr<Transport> transport,
                               uint8_t caps)
    {

        // 1. Validate link_id and transport pointer, and check if the link slot is already occupied.
        if (transport == nullptr || link_id >= links_.size() || links_[link_id].transport != nullptr)
        {
            errno = EINVAL;
            std::cerr << "add_link: invalid link_id or transport: "
                      << std::strerror(errno) << '\n';
            return false;
        }
        links_[link_id].transport = std::move(transport);
        // 2. Open the transport and check for errors.
        if (!links_[link_id].transport->open())
        {
            const int err = errno;
            links_[link_id].transport.reset();
            std::cerr << "add_link: link " << static_cast<int>(link_id)
                      << " open failed: " << std::strerror(err) << '\n';
            errno = err;
            return false;
        }
        // 3. Register the transport's fd with epoll to receive EPOLLIN events.
        int fd = links_[link_id].transport->fd();
        if (!epoll_.add(fd, EPOLLIN, link_id))
        {
            const int err = errno;
            links_[link_id].transport->close();
            links_[link_id].transport.reset();
            std::cerr << "add_link: link " << static_cast<int>(link_id)
                      << " epoll_ctl(ADD) failed: " << std::strerror(err) << '\n';
            errno = err;
            return false;
        }
        links_[link_id].caps = caps;
        return true;
    }

    /**
     * @brief Remove a registered link from the manager.
     * @param link_id The ID of the link to remove.
     * @return true on success; false if link_id is invalid or unregistered.
     * @note Deletes the transport fd from epoll, closes the transport and resets
     *       the link slot (status, pending probes, loss window, session state).
     */
    bool LinkManager::remove_link(uint8_t link_id)
    {
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
        {
            errno = EINVAL;
            return false;
        }

        LinkSlot &slot = links_[link_id];
        const int fd = slot.transport->fd();
        if (fd >= 0 && !epoll_.del(fd))
        {
            const int err = errno;
            std::cerr << "remove_link: link " << static_cast<int>(link_id)
                      << " epoll_ctl(DEL) failed: " << std::strerror(err) << '\n';
            errno = err;
            return false;
        }

        slot.transport->close();
        slot.transport.reset();
        slot = LinkSlot{};
        slot.caps = kCapNone;
        return true;
    }

    /**
     * @brief Send a packet on the specified link.
     * @param link_id The ID of the link on which to send the packet.
     * @param packet The packet to send.
     * @return true if the packet was sent successfully; false otherwise.
     */
    bool LinkManager::send_packet(uint8_t link_id, const PacketSend &packet)
    {

        // 1. Validate link_id and check if the link slot is occupied.
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
        {
            errno = EINVAL;
            return false;
        }
        // 2. Encode the packet into a buffer.
        uint8_t udp_buffer[MAX_UDP_PAYLOAD]; // buffer to hold the encoded packet
        if (!packet_encode(packet, udp_buffer, sizeof(udp_buffer)))
        {
            errno = EINVAL;
            return false;
        }
        // 3. Send the encoded packet using the transport's send method.
        return links_[link_id].transport->send(udp_buffer, packet.common_header.payload_length + COMMON_HEADER_SIZE);
    }

    void LinkManager::set_packet_handler(PacketHandler handler) { on_packet_ = std::move(handler); }

    /**
     * @brief Retrieve the status of a specific link.
     * @param link_id The ID of the link to query.
     * @param out Reference to a LinkStatus structure where the status will be stored.
     * @return true if the link status was successfully retrieved; false if the link_id is invalid
     */
    bool LinkManager::get_link_status(uint8_t link_id, LinkStatus &out) const
    {
        // 1. Validate link_id and check if the link slot is occupied.
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
        {
            errno = EINVAL;
            return false;
        }
        // 2. Retrieve the link status snapshot.
        LinkStatus snap = links_[link_id].status;
        snap.caps = links_[link_id].caps;
        out = snap;
        return true;
    }

    // Arm the periodic probe timer, send first probes, then run the epoll loop.
    int LinkManager::run()
    {
        // 1.set the periodic probe timer to fire every probe_interval_ns.
        if (!timer_.set_relative(cfg_.probe_interval_ns, cfg_.probe_interval_ns))
        {
            std::perror("timerfd_settime");
            return -1;
        }
        // 2.send first probes
        for (size_t i = 0; i < links_.size(); i++)
        {
            if (links_[i].transport == nullptr)
                continue;
            if (!send_probe_once(uint8_t(i), links_[i].next_probe_seq, session_id_))
            {
                const int err = errno;
                std::cerr << "fail to send probe in link " << i
                          << ": " << std::strerror(err) << '\n';
            }
        }
        // 3.start the loop
        running_ = true;
        while (running_)
        {
            if (!poll_once(-1))
            {
                std::perror("poll_once");
                return -1;
            }
        }
        return 0;
    }

    void LinkManager::on_timer()
    {
        // 1. 消费 timerfd（必须读掉，防止 LT 模式下重复触发）
        if (timer_.consume() == 0)
        {
            return; // 没有实际到期次数（比如虚假唤醒或 EAGAIN）
        }

        const auto timeout = std::chrono::nanoseconds(cfg_.probe_timeout_ns);
        const auto now = Clock::now();
        for (size_t i = 0; i < links_.size(); ++i)
        {
            auto &slot = links_[i];
            if (slot.transport == nullptr)
                continue;
            // 2. 清理超时的 pending probe（计入丢包 / 更新链路状态）
            bool had_timeout = false;
            while (!slot.pending.empty() &&
                   (now - slot.pending.front().sent_at) >= timeout)
            {
                slot.pending.pop_front();
                slot.status.probes_lost++;
                slot.status.consecutive_timeouts++; // 连续超时次数
                loss_window_update(i, true);        // 更新丢包滑动窗口
                had_timeout = true;
            }
            if (had_timeout)
                update_link_state(i); // 更新该链路的工作状态

            // 3. 发送新一轮 probe
            if (!send_probe_once(static_cast<uint8_t>(i), slot.next_probe_seq, session_id_))
            {
                const int err = errno;
                std::cerr << "fail to send probe on link " << i
                          << ": " << std::strerror(err) << '\n';
            }
        }
    }

    // Wait for one batch of epoll events and dispatch timer/link events.
    /**
     * @brief Process events from the epoll instance associated with the LinkManager.
     * This function waits for events on the epoll instance and processes them accordingly.
     * @brief epoll触发一次后，判断事件类型，根据类型处理所有事件后返回。
     * @brief 只负责处理epoll事件(定时器，链路事件)，不负责发送probe包和处理probe超时。
     * @param timeout_ms The maximum time to wait for events, in milliseconds. A value of -1 means to wait indefinitely.
     * @return true if the polling was successful; false if an error occurred (errno is set).
     */
    bool LinkManager::poll_once(int timeout_ms)
    {
        // 1. Wait for epoll events with the specified timeout.
        const int max_events = 16;
        epoll_event events[max_events];
        int ready = epoll_.wait(events, max_events, timeout_ms);

        // 2. Handle errors from epoll_wait.
        if (ready < 0)
        {
            if (errno == EINTR)
            {
                return true; // Interrupted by signal, not an error.
            }
            return false; // Actual error occurred.
        }

        // 3. Process each ready event.
        for (int i = 0; i < ready; ++i)
        {
            uint32_t tag = events[i].data.u32;
            // Dispatch based on the tag: timer event or link event.
            if (tag == kTimerTag)
            {
                on_timer(); // Handle timer event.
            }
            else if (tag < links_.size())
            {
                on_readable(static_cast<uint8_t>(tag)); // Handle link event.
            }
        }
        return true;
    }

    /**
     * @brief Handle readable packets.
     * If packet type == Probe Acks, update link status
     * If not, then handover the packet to application
     */
    bool LinkManager::recv_packet(uint8_t link_id, const PacketView &packet)
    {
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
        {
            return false; // invalid link
        }
        // if packet type == ACKS
        if (packet.common_header.type == PacketType::PROBE_ACK)
        {
            return handle_probe_ack(link_id, packet);
        }
        if (packet.common_header.type == PacketType::PROBE) // handle probe packet
        {
            return handle_probe_packet(link_id, packet);
        }
        if (on_packet_)
        {
            on_packet_(link_id, packet); // invoke callback function to handle packet
        }
        return true;
    }

    bool LinkManager::handle_probe_ack(uint8_t link_id, const PacketView &packet)
    {
        if (link_id >= links_.size())
            return false;
        if (packet.payload == nullptr || packet.common_header.payload_length != PROBE_ACK_PAYLOAD_SIZE)
            return true;

        uint32_t echo_sessionid = 0; // get echo_sessionid field in the packet.
        if (!read_uint32(packet.payload, echo_sessionid))
            return true;

        // Local device restart, drop the old packet.
        if (echo_sessionid != session_id_ || packet.common_header.session_id == 0)
            return true;

        // find out the matched probe
        const uint32_t ack_seq = packet.common_header.type_seq;
        auto sent_probe = std::find_if(links_[link_id].pending.begin(), links_[link_id].pending.end(),
                                       [ack_seq](const PendingProbe &sent)
                                       { return sent.type_seq == ack_seq; });
        if (sent_probe == links_[link_id].pending.end())
        {
            ++links_[link_id].status.duplicate_acks;
            return true;
        }

        // If Peer node restart. Clear all previous status.
        //pending probe will be clear as well, prevent the old seesion packets' fake trigger.
        const auto sent_at = sent_probe->sent_at;
        if (links_[link_id].has_peer && (packet.common_header.session_id != links_[link_id].peer_session_id))
        {
            LinkStatus newStatus{};
            links_[link_id].pending.clear(); 
            links_[link_id].status = newStatus;
            links_[link_id].status.probes_sent = 1;
            links_[link_id].loss_window.clear();
        }
        // else, successfully receving the ack probe!
        else
            links_[link_id].pending.erase(sent_probe);

        update_status(link_id, sent_at);
        loss_window_update(link_id, false); // update loss window

        // update other status
        links_[link_id].status.acks_received++;
        links_[link_id].status.consecutive_timeouts = 0; // clear timeout counter
        links_[link_id].peer_session_id = packet.common_header.session_id;
        links_[link_id].has_peer = true;

        // Re-evaluate link state == Active/Degraded/Down
        update_link_state(link_id);
        return true;
    }

    bool LinkManager::update_status(uint8_t link_id, Clock::time_point sent_at) // update rtt, jitter, etc
    {
        auto now = Clock::now();                                                                    // record the time when received the acks probe
        const double sample_rtt = std::chrono::duration<double, std::milli>(now - sent_at).count(); // calculate rtt
        // links_[link_id].pending.erase(sent_probe);
        if (links_[link_id].status.acks_received == 0)
        {
            links_[link_id].status.rtt_ms = sample_rtt;
            links_[link_id].status.jitter_ms = 0.0;
        }
        else
        {
            // update rtt and ewma
            double rtt_old = links_[link_id].status.rtt_ms;       // get previous rtt
            double jitter_old = links_[link_id].status.jitter_ms; // get previous jitter

            const double diff = std::abs(sample_rtt - rtt_old);
            links_[link_id].status.jitter_ms = (1 - cfg_.EWMA_beta_diff) * jitter_old + cfg_.EWMA_beta_diff * diff;
            links_[link_id].status.rtt_ms = (1 - cfg_.EWMA_alpha_rtt) * rtt_old + cfg_.EWMA_alpha_rtt * sample_rtt;
        }

        return true;
    }

    void LinkManager::loss_window_update(uint8_t link_id, bool lost) // update the lost rate. true = 丢包，false = 收到 ACK
    {

        static_assert(LinkSlot::kMaxLossWindow > 0, "kMaxLossWindow must be greater than 0");
        if (link_id >= links_.size())
        {
            return;
        }

        auto &slot = links_[link_id];
        auto &w = slot.loss_window;

        // 预热期不 pop（避免空队列未定义行为）；满窗才弹出最旧样本
        while (w.size() >= LinkSlot::kMaxLossWindow)
        {
            w.pop_front();
        }
        w.push_back(lost);

        // push_back 后 w.size() >= 1，预热期分母用当前已结案样本数 w.size()
        const auto lost_count = std::count(w.begin(), w.end(), true);
        slot.status.packet_loss_rate = static_cast<double>(lost_count) / static_cast<double>(w.size());
    }

    bool LinkManager::handle_probe_packet(uint8_t link_id, const PacketView &packet)
    {
        PacketSend acks_packet{};
        acks_packet.common_header = packet.common_header;                  // copy common header (incl. PROBE type_seq)
        acks_packet.common_header.type = PacketType::PROBE_ACK;            // replace type to acks probe
        acks_packet.common_header.payload_length = PROBE_ACK_PAYLOAD_SIZE; // echoed session id
        acks_packet.common_header.link_id = link_id;                       // replace link_id
        uint32_t echo_sessionid = packet.common_header.session_id;         // copy the echoed session id
        acks_packet.common_header.session_id = session_id_;                // responder's own session id
        uint8_t acks_payload[PROBE_ACK_PAYLOAD_SIZE]{};                    // big-endian echoed session id
        write_uint32(acks_payload, echo_sessionid);
        acks_packet.data_size = PROBE_ACK_PAYLOAD_SIZE;
        acks_packet.data = acks_payload;

        // send packet
        if (!send_packet(link_id, acks_packet))
        {
            const int err = errno;
            std::cerr << "fail to send ack probe: " << std::strerror(err) << '\n';
            errno = err;
            return false;
        }
        return true;
    }

    /**
     * @brief Handle readable events on a specific link.
     * This function is called when the epoll instance indicates that the specified link has data available to read.
     * It reads the data from the transport, decodes it, and dispatches it to the appropriate handler based on the packet type.
     * @param link_id The ID of the link that has data available to read.
     */
    void LinkManager::on_readable(uint8_t link_id)
    {
        // 1.Validate link_id and check if the link slot is occupied.
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
        {
            return; // Invalid link_id or unoccupied slot, ignore the event.
        }

        // 2. Read data from the transport into a buffer until EAGAIN.
        uint8_t buffer[MAX_UDP_PAYLOAD];
        for (;;)
        {
            // A packet handler may have removed this link during recv_packet().
            if (link_id >= links_.size() || links_[link_id].transport == nullptr)
            {
                return;
            }
            ssize_t bytes_received = links_[link_id].transport->recv(buffer, sizeof(buffer));
            if (bytes_received < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    return;
                }
                if (errno == EINTR)
                {
                    continue;
                }
                std::cerr << "recv failed on link " << static_cast<int>(link_id)
                          << ": " << std::strerror(errno) << '\n';
                return;
            }
            if (bytes_received == 0)
                continue;

            // 3. Decode the received packet and validate it.
            PacketView packet_view{};
            if (!packet_decode(buffer, static_cast<std::size_t>(bytes_received), packet_view))
                continue; // Decoding failed, ignore the event.

            // 4. Dispatch: recv_packet handles PROBE / PROBE_ACK itself and
            //    forwards other types to the registered handler.
            recv_packet(link_id, packet_view);
        }
    }

    /*
     */
    bool LinkManager::send_probe_once(uint8_t link_id, uint32_t seq,
                                      uint32_t session_id)
    {
        // 1.Validate link_id and check if the link slot is occupied.
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
        {
            errno = EINVAL;
            return false;
        }
        auto &link = links_[link_id];

        // 2. Construct probe
        PacketSend probe{};
        probe.common_header.link_id = link_id;
        probe.common_header.type = PacketType::PROBE;
        probe.common_header.type_seq = seq;
        probe.common_header.version = PROTOCOL_VERSION;
        probe.common_header.payload_length = 0;
        probe.common_header.session_id = session_id;
        probe.data = nullptr;
        probe.data_size = 0;

        // 3. Send probe; only record it as pending on success.
        const auto now = Clock::now();
        if (!send_packet(link_id, probe))
        {
            return false;
        }

        // 4. Record pending probe for RTT calculation and timeout tracking.
        link.pending.push_back(PendingProbe{seq, now});
        link.status.probes_sent++;
        link.next_probe_seq = seq + 1;
        return true;
    }

    // Evaluate link quality
    void LinkManager::update_link_state(uint8_t link_id)
    {
        if (link_id >= links_.size())
            return;
        // Stay Down until at least one valid PROBE_ACK is received.
        if (!links_[link_id].has_peer)
        {
            links_[link_id].status.state = LinkState::Down;
            return;
        }

        // Ignore loss-rate triggers until enough samples accumulate.
        std::size_t kMinLossSamples = links_[link_id].kMaxLossWindow / 2.0; // Min pre-heat loss sample
        const bool loss_ready = links_[link_id].loss_window.size() >= kMinLossSamples;

        bool should_down =
            links_[link_id].status.consecutive_timeouts >= cfg_.down_on_consecutive_timeouts ||
            (loss_ready && links_[link_id].status.packet_loss_rate >= cfg_.down_on_loss_rate);
        bool should_degrade =
            links_[link_id].status.consecutive_timeouts >= cfg_.degrade_on_consecutive_timeouts ||
            (loss_ready && links_[link_id].status.packet_loss_rate >= cfg_.degrade_on_loss_rate) ||
            links_[link_id].status.jitter_ms >= cfg_.degrade_on_jitter_ms ||
            links_[link_id].status.rtt_ms >= cfg_.degrade_on_rtt_ms;
        bool should_recover =
            links_[link_id].status.rtt_ms < cfg_.recover_on_rtt_ms &&
            links_[link_id].status.jitter_ms < cfg_.recover_on_jitter_ms &&
            links_[link_id].status.packet_loss_rate < cfg_.recover_loss_rate;

        if (should_down)
            links_[link_id].status.state = LinkState::Down;
        else if (should_degrade)
            links_[link_id].status.state = LinkState::Degraded;
        else if (should_recover)
            links_[link_id].status.state = LinkState::Active;
        else if (links_[link_id].status.state == LinkState::Down)
            links_[link_id].status.state = LinkState::Degraded;
    }


    uint32_t LinkManager::peer_session_id(uint8_t link_id)
    {
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
            return 0; // invalid/unregistered link
        return links_[link_id].peer_session_id;
    }

    bool LinkManager::get_link_state(uint8_t link_id, LinkState &out) const noexcept
    {
        if (link_id >= links_.size() || links_[link_id].transport == nullptr)
        {
            errno = EINVAL;
            return false; // invalid/unregistered link; out unchanged
        }
        out = links_[link_id].status.state;
        return true;
    }
} // namespace multipath