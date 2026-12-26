#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include "linkmanager/dedup_window.hpp"
#include "linkmanager/link_manager.hpp"
#include "protocal/protocal.hpp"
#include "traffic/link_selection.hpp"
#include "traffic/tx_fec.hpp"

namespace multipath
{
    class TrafficRouter
    {
    public:
        using DataRxFn = std::function<void(const PacketView &packet)>;
        
        /// Owns the LinkManager packet callback and dispatches all traffic types.
        explicit TrafficRouter(LinkManager &lm) noexcept;
        ~TrafficRouter() noexcept;

        TrafficRouter(const TrafficRouter &) = delete;
        TrafficRouter &operator=(const TrafficRouter &) = delete;
        TrafficRouter(TrafficRouter &&) = delete;
        TrafficRouter &operator=(TrafficRouter &&) = delete;

        // -------------------------------------------------------------------------
        // Tx: routing paths (ctrl fan-out, video round-robin, FEC parity)
        // -------------------------------------------------------------------------

        /// Send an externally encoded CTRL packet to every kCapCtrl non-Down link.
        bool route_ctrl_tx(const uint8_t *encoded_pkt,
                           uint16_t len) noexcept;

        /// Encode and send a raw CTRL payload with the next ctrl_seq_.
        /// Advances ctrl_seq_ only when at least one link accepts the packet.
        bool send_ctrl(const uint8_t *payload, std::size_t len) noexcept;

        /**
         * @brief Send one video payload with the caller-provided sequence.
         * Requires kCapVideo. Prefers Active links; falls back to Degraded
         * only when no Active video link exists.
         * @return true if the video packet was sent.
         */
        bool route_video_tx(const uint8_t *payload,
                            uint16_t len,
                            uint32_t seq) noexcept;

        /**
         * @brief Send an upper-layer-generated FEC parity packet.
         * Requires kCapFec. Prefers a non-last Active link, then a non-last
         * Degraded link, and only then reuses last_video_link_ as fallback.
         * @return true if the FEC packet was sent.
         */
        bool route_fec_tx(const FEC::FEC_Pkt &fec_pkt) noexcept;

        // -------------------------------------------------------------------------
        // Rx: unified dispatch entry (forwards by packet type)
        // -------------------------------------------------------------------------

        /**
         * @brief Handle a decoded packet received on a link.
         * CTRL packets are session-filtered and deduplicated before delivery;
         * VIDEO/FEC packets pass through directly.
         * @return true if dispatched; false if unhandled or unsupported.
         */
        bool route_rx(const PacketView &packet) noexcept;

        /// Register the nullable upper-layer callback for received packets.
        void set_data_rx_handler(DataRxFn fn) noexcept;

        void reset() noexcept;

    private:
        /// Internal RX entry that knows the local receiving link slot.
        bool handle_rx(uint8_t local_link_id, const PacketView &packet) noexcept;

        /// Fan a prepared CTRL packet out to all eligible kCapCtrl links.
        bool send_ctrl_packet(const PacketSend &packet) noexcept;

        /// Round-robin pick from a pool; when is_fec is true, skip last_video_link_ if possible.
        uint8_t pick_link(const SelectedLinks &links, bool is_fec) noexcept;

        /// Validate, encode, and send a FEC packet through lm_.send_packet().
        bool send_fec_pkt(const FEC::FEC_Pkt &fec_pkt,
                          const SelectedLinks &links) noexcept;

        LinkManager &lm_;

        DataRxFn data_rx_fn_ = nullptr;  //upper layer callback function

        uint32_t ctrl_seq_ = 0;
        DedupWindow ctrl_dedup_{};
        uint32_t peer_session_id_ = 0;

        uint32_t wrr_cursor_ = 0;
        uint8_t last_video_link_ = 0xFF;
    };

} // namespace multipath
