#include "traffic/TrafficRouter.hpp"

namespace multipath
{
    TrafficRouter::TrafficRouter(LinkManager &lm,
                                 ControlEngine &ctrl,
                                 FEC &fec) noexcept
        : lm_(lm), ctrl_(ctrl), fec_(fec)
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

        const SelectedLinks links = select_non_down_links(lm_);
        bool sent_any = false;
        for (uint8_t i = 0; i < links.count; ++i)
        {
            packet.common_header.link_id = links.links[i];
            if (lm_.send_packet(links.links[i], packet))
                sent_any = true;
        }
        return sent_any;
    }

    TrafficRouter::TxResult TrafficRouter::route_video_tx(const uint8_t *payload,
                                                          uint16_t len,
                                                          uint64_t now_ns) noexcept
    {
        if (payload == nullptr || len == 0 || len > MAX_VIDEO_PAYLOAD)
            return TxResult::kFailed;

        const SelectedLinks links = select_non_down_links(lm_);
        if (links.count == 0)
            return TxResult::kFailed;

        const uint8_t link_id = pick_link(links, false);
        if (link_id == 0xFF)
            return TxResult::kFailed;

        const uint32_t seq = next_video_seq_;
        PacketSend packet{};
        packet.common_header = CommonHeader{PROTOCOL_VERSION, PacketType::VIDEO,
                                            seq, link_id, lm_.session_id(), len};
        packet.data = payload;
        packet.data_size = len;
        if (!lm_.send_packet(link_id, packet))
            return TxResult::kFailed;

        next_video_seq_ = seq + 1;
        last_video_link_ = link_id;

        FEC::FEC_Pkt fec_pkt{};
        if (fec_.add_packet(payload, len, now_ns, seq, fec_pkt))
            return send_fec_pkt(fec_pkt, links) ? TxResult::kOk
                                               : TxResult::kVideoOkFecFailed;
        return TxResult::kOk;
    }

    bool TrafficRouter::route_rx(const PacketView &packet) noexcept
    {
        switch (packet.common_header.type)
        {
        case PacketType::CTRL:
            ctrl_.on_recv_ctrl(packet.common_header.link_id, packet);
            return true;
        case PacketType::VIDEO:
        case PacketType::FEC:
            return true;
        default:
            return false;
        }
    }

    uint8_t TrafficRouter::pick_link(const SelectedLinks &links,
                                     bool is_fec) noexcept
    {
        if (links.count == 0)
            return 0xFF;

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
        const uint8_t link_id = pick_link(links, true);
        if (link_id == 0xFF)
            return false;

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
        next_video_seq_ = 0;
        wrr_cursor_ = 0;
        last_video_link_ = 0xFF;
        fec_.reset();
    }
}
