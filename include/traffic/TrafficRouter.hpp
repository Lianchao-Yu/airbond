#pragma once

#include <cstdint>
#include "linkmanager/link_manager.hpp"
#include "protocal/protocal.hpp"
#include "traffic/control_engine.hpp"
#include "traffic/link_selection.hpp"
#include "traffic/tx_fec.hpp"

namespace multipath
{
    class TrafficRouter
    {
    public:
        enum class TxResult : uint8_t {
            kFailed,          ///< VIDEO packet was not sent
            kOk,              ///< VIDEO sent; no FEC packet or FEC sent too
            kVideoOkFecFailed ///< VIDEO sent; full-group FEC packet failed
        };

        /// Owns the LinkManager packet callback and dispatches to ControlEngine / FEC / upper layer
        explicit TrafficRouter(LinkManager &lm,
                               ControlEngine &ctrl,
                               FEC &fec) noexcept;
        ~TrafficRouter() noexcept;

        TrafficRouter(const TrafficRouter &) = delete;
        TrafficRouter &operator=(const TrafficRouter &) = delete;
        TrafficRouter(TrafficRouter &&) = delete;
        TrafficRouter &operator=(TrafficRouter &&) = delete;

        // -------------------------------------------------------------------------
        // Tx: unified scheduling path (ctrl fan-out first, then weighted video + FEC)
        // -------------------------------------------------------------------------

        /**
         * @brief Send a control packet (high priority) to all non-Down links.
         * @return true if at least one link sent successfully.
         */
        bool route_ctrl_tx(const uint8_t *encoded_pkt,
                           uint16_t len) noexcept;

        /**
         * @brief Send one video payload.
         *
         * Increments video_seq_ and feeds FEC::add_packet().
         * When a group completes, the generated FEC_Pkt is routed, avoiding the
         * link used by the last video packet in the group when possible.
         */
        TxResult route_video_tx(const uint8_t *payload,
                                uint16_t len,
                                uint64_t now_ns) noexcept;

        // -------------------------------------------------------------------------
        // Rx: unified dispatch entry (forwards by packet type)
        // -------------------------------------------------------------------------

        /**
         * @brief Handle a decoded packet received on a link.
         * @return true if dispatched; false if unhandled or unsupported.
         */
        bool route_rx(const PacketView &packet) noexcept;

        uint32_t next_video_seq() const noexcept { return next_video_seq_; }
        void reset() noexcept;

    private:
        /// Pick one non-Down link from the current link state; avoid last_video_link_ when is_fec is true.
        uint8_t pick_link(const SelectedLinks &links, bool is_fec) noexcept;

        /// Encode the FEC parity packet and send it through lm_.send_packet().
        bool send_fec_pkt(const FEC::FEC_Pkt &fec_pkt,
                          const SelectedLinks &links) noexcept;

        LinkManager &lm_;
        ControlEngine &ctrl_;
        FEC &fec_;

        uint32_t next_video_seq_ = 0;
        uint32_t wrr_cursor_ = 0;
        uint8_t last_video_link_ = 0xFF;
    };

} // namespace multipath
