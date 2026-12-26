#include "traffic/TrafficRouter.hpp"

namespace multipath
{
    TrafficRouter::TrafficRouter(LinkManager &lm,
                                 ControlEngine &ctrl) noexcept
        : lm_(lm), ctrl_(ctrl)
    {
        lm_.set_packet_handler([this](uint8_t, const PacketView &packet)
                               { route_rx(packet); });
    }

    TrafficRouter::~TrafficRouter() noexcept
    {
        lm_.set_packet_handler(nullptr);
    }

    bool TrafficRouter::route_ctrl_tx(const uint8_t *encoded_pkt,
                                      uint16_t len) noexcept
    {
        PacketView view{};
        if (!packet_decode(encoded_pkt, len, view) ||
            view.common_header.type != PacketType::CTRL)
            return false;

        PacketSend packet{};
        packet.common_header = view.common_header;
        packet.data = view.payload;
        packet.data_size = view.common_header.payload_length;

        // Control packets fan out to every non-Down link with kCapCtrl.
        const SelectedLinks links =
            select_links(lm_, static_cast<uint8_t>(kCapCtrl));
        bool sent_any = false;
        for (uint8_t i = 0; i < links.count; ++i)
        {
            packet.common_header.link_id = links.links[i];
            if (lm_.send_packet(links.links[i], packet))
                sent_any = true;
        }
        return sent_any;
    }

    bool TrafficRouter::route_video_tx(const uint8_t *payload,
                                       uint16_t len,
                                       uint32_t seq) noexcept
    {
        if (payload == nullptr || len == 0 || len > MAX_VIDEO_PAYLOAD)
            return false;

        // Prefer Active video links; use Degraded only when no Active link exists.
        const LinkPools pools =
            select_links_by_state(lm_, static_cast<uint8_t>(kCapVideo));
        const SelectedLinks &links =
            pools.active.count > 0 ? pools.active : pools.degraded;
        if (links.count == 0)
            return false;

        const uint8_t link_id = pick_link(links, false);
        if (link_id == 0xFF)
            return false;

        PacketSend packet{};
        packet.common_header = CommonHeader{PROTOCOL_VERSION, PacketType::VIDEO,
                                            seq, link_id, lm_.session_id(), len};
        packet.data = payload;
        packet.data_size = len;
        if (!lm_.send_packet(link_id, packet))
            return false;

        last_video_link_ = link_id;
        return true;
    }

    bool TrafficRouter::route_fec_tx(const FEC::FEC_Pkt &fec_pkt) noexcept
    {
        // Reject incomplete FEC metadata before touching any link.
        if (fec_pkt.packet_count == 0 || fec_pkt.parity_len > MAX_VIDEO_PAYLOAD)
            return false;

        const LinkPools pools =
            select_links_by_state(lm_, static_cast<uint8_t>(kCapFec));
        if (pools.active.count == 0 && pools.degraded.count == 0)
            return false;

        // 1) Prefer a non-last Active link.
        SelectedLinks active_other{};
        for (uint8_t i = 0; i < pools.active.count; ++i)
        {
            if (pools.active.links[i] != last_video_link_)
                active_other.links[active_other.count++] = pools.active.links[i];
        }
        if (active_other.count > 0)
            return send_fec_pkt(fec_pkt, active_other);

        // 2) Otherwise try a non-last Degraded link.
        SelectedLinks degraded_other{};
        for (uint8_t i = 0; i < pools.degraded.count; ++i)
        {
            if (pools.degraded.links[i] != last_video_link_)
                degraded_other.links[degraded_other.count++] = pools.degraded.links[i];
        }
        if (degraded_other.count > 0)
            return send_fec_pkt(fec_pkt, degraded_other);

        // 3) Only last_video_link_ remains: allow it rather than dropping FEC.
        const SelectedLinks &fallback =
            pools.active.count > 0 ? pools.active : pools.degraded;
        return send_fec_pkt(fec_pkt, fallback);
    }

    bool TrafficRouter::route_rx(const PacketView &packet) noexcept
    {
        switch (packet.common_header.type)
        {
        case PacketType::CTRL:
            // CTRL stays on ControlEngine; return true even if it drops the packet.
            ctrl_.on_recv_ctrl(packet.common_header.link_id, packet);
            return true;
        case PacketType::VIDEO:
        case PacketType::FEC:
            // VIDEO/FEC are optional upper-layer callbacks; missing handler is a safe no-op.
            if (data_rx_fn_ != nullptr)
                data_rx_fn_(data_rx_ctx_, packet);
            return true;
        default:
            return false;
        }
    }

    void TrafficRouter::set_data_rx_handler(DataRxFn fn, void *ctx) noexcept
    {
        data_rx_fn_ = fn;
        data_rx_ctx_ = ctx;
    }

    uint8_t TrafficRouter::pick_link(const SelectedLinks &links,
                                     bool is_fec) noexcept
    {
        if (links.count == 0)
            return 0xFF;

        // Modulo the current pool size keeps the cursor safe when pool size changes.
        for (uint8_t i = 0; i < links.count; ++i)
        {
            const uint8_t idx = static_cast<uint8_t>((wrr_cursor_ + i) % links.count);
            const uint8_t id = links.links[idx];
            if (is_fec && links.count > 1 && id == last_video_link_)
                continue;
            wrr_cursor_ = static_cast<uint32_t>((idx + 1) % links.count);
            return id;
        }
        return links.links[wrr_cursor_ % links.count];
    }

    bool TrafficRouter::send_fec_pkt(const FEC::FEC_Pkt &fec_pkt,
                                     const SelectedLinks &links) noexcept
    {
        // Defensive re-check for direct/internal callers.
        if (fec_pkt.packet_count == 0 || fec_pkt.parity_len > MAX_VIDEO_PAYLOAD)
            return false;

        const uint8_t link_id = pick_link(links, true);
        if (link_id == 0xFF)
            return false;

        // Map FEC_Pkt metadata to the 7-byte wire FEC header.
        FecHeader fec_header{};
        fec_header.base_seq = fec_pkt.base_seq;
        fec_header.packet_count = fec_pkt.packet_count;
        fec_header.length_xor = fec_pkt.xor_len;

        PacketSend packet{};
        packet.common_header = CommonHeader{
            PROTOCOL_VERSION, PacketType::FEC, fec_pkt.group_id, link_id,
            lm_.session_id(),
            static_cast<uint16_t>(FEC_HEADER_SIZE + fec_pkt.parity_len)};
        packet.fec_header = fec_header;
        packet.data = fec_pkt.xor_data.data();
        packet.data_size = fec_pkt.parity_len;
        return lm_.send_packet(link_id, packet);
    }

    void TrafficRouter::reset() noexcept
    {
        // Keep the handler registration; reset scheduling state only.
        wrr_cursor_ = 0;
        last_video_link_ = 0xFF;
    }
}
