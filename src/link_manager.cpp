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
     * @return true if the link was added successfully; false otherwise.
     */
    bool LinkManager::add_link(uint8_t link_id, std::unique_ptr<Transport> transport)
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
            std::cerr << "add_link: link " << static_cast<int>(link_id)
                      << " epoll_ctl(ADD) failed: " << std::strerror(err) << '\n';
            errno = err;
            return false;
        }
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
        // 2. Retrieve the link status.
        out = links_[link_id].status;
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
            if(links_[i].transport == nullptr) continue;
            if (!send_probe_once(uint8_t(i), links_[i].next_probe_seq++, session_id_))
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
            // 2. 清理超时的 pending probe（计入丢包 / 更新链路状态）
            while (!slot.pending.empty() &&
                   (now - slot.pending.front().sent_at) >= timeout)
            {
                slot.pending.pop_front();
                slot.status.probes_lost++;
                slot.status.consecutive_timeouts++; // 连续超时次数
                if (slot.status.consecutive_timeouts > cfg_.down_threshold)
                    slot.status.state = LinkState::Down; // 关闭
                else if (slot.status.consecutive_timeouts > cfg_.degraded_threshold)
                    slot.status.state = LinkState::Degraded; // 降级

            }

            // 3. 发送新一轮 probe
            if (!send_probe_once(static_cast<uint8_t>(i), slot.next_probe_seq++, session_id_))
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
            // PROBE_ACK handling (echoed id check, pending match, RTT/EWMA update) is not implemented yet.
            return true;
        }
        else if (packet.common_header.type == PacketType::PROBE)
        {
            PacketSend acks_packet{};
            acks_packet.common_header = packet.common_header;            // copy common header (incl. PROBE type_seq)
            acks_packet.common_header.type = PacketType::PROBE_ACK;      // replace type to acks probe
            acks_packet.common_header.payload_length = PROBE_ACK_PAYLOAD_SIZE; // echoed session id
            acks_packet.common_header.link_id = link_id;                 // replace link_id
            uint32_t echo_sessionid = packet.common_header.session_id;   // copy the echoed session id
            acks_packet.common_header.session_id = session_id_;          // responder's own session id
            uint8_t acks_payload[PROBE_ACK_PAYLOAD_SIZE]{};              // big-endian echoed session id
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

        else
        {
            if (on_packet_)
            {
                on_packet_(link_id, packet); // invoke callback function to handle packet
            }

            return true;
        }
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

        // 2. Read data from the transport into a buffer.
        uint8_t buffer[MAX_UDP_PAYLOAD];
        constexpr int MAX_PACKET_PROCESS = 32; //Processing a certain number of packets per call, prevent blocked in the loop
        for (int i = 0; i < MAX_PACKET_PROCESS; i++)
        {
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
            if(bytes_received == 0) return;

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
        return true;
    }

} // namespace multipath