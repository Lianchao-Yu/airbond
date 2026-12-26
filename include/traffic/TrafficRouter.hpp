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
        using DataRxFn = void (*)(void *ctx, const PacketView &packet) noexcept;

        /// Owns the LinkManager packet callback and dispatches to ControlEngine / upper layer
        explicit TrafficRouter(LinkManager &lm,
                               ControlEngine &ctrl) noexcept;
        ~TrafficRouter() noexcept;

        TrafficRouter(const TrafficRouter &) = delete;
        TrafficRouter &operator=(const TrafficRouter &) = delete;
        TrafficRouter(TrafficRouter &&) = delete;
        TrafficRouter &operator=(TrafficRouter &&) = delete;

        // -------------------------------------------------------------------------
        // Tx: routing paths (ctrl fan-out, video round-robin, FEC parity)
        // -------------------------------------------------------------------------

        /**
         * @brief Send a control packet to every non-Down link with kCapCtrl.
         * @return true if at least one link sent successfully.
         */
        bool route_ctrl_tx(const uint8_t *encoded_pkt,
                           uint16_t len) noexcept;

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
         * @return true if dispatched; false if unhandled or unsupported.
         */
        bool route_rx(const PacketView &packet) noexcept;

        /// Register a nullable callback for received VIDEO/FEC packets.
        void set_data_rx_handler(DataRxFn fn, void *ctx) noexcept;

        void reset() noexcept;

    private:
        /// Round-robin pick from a pool; when is_fec is true, skip last_video_link_ if possible.
        uint8_t pick_link(const SelectedLinks &links, bool is_fec) noexcept;

        /// Validate, encode, and send a FEC packet through lm_.send_packet().
        bool send_fec_pkt(const FEC::FEC_Pkt &fec_pkt,
                          const SelectedLinks &links) noexcept;

        LinkManager &lm_;
        ControlEngine &ctrl_;

        DataRxFn data_rx_fn_ = nullptr;
        void *data_rx_ctx_ = nullptr;

        uint32_t wrr_cursor_ = 0;
        uint8_t last_video_link_ = 0xFF;
    };

} // namespace multipath
