#include "traffic/control_engine.hpp"

namespace multipath
{
    ControlEngine::ControlEngine(LinkManager &lm, bool fallback_all_down, HandleCtrlData on_deliver,
                                 bool auto_register_handler) noexcept
        : lm_(lm), fallback_all_down_(fallback_all_down),
        on_deliver_(on_deliver)
    {
        if (auto_register_handler)
        {
            lm_.set_packet_handler([this](uint8_t link_id, const PacketView &packet)
                                   { on_recv_ctrl(link_id, packet); }); //regist callback funtion to handle control packet
        }
    }

    void ControlEngine::on_recv_ctrl(uint8_t link_id, const PacketView &packet)
    {
        if(packet.common_header.type != PacketType::CTRL) return;
        uint32_t know_sid = lm_.peer_session_id(link_id); //get the session id
        uint32_t packet_sid = packet.common_header.session_id; //peer session id
        uint32_t seq = packet.common_header.type_seq;
        uint32_t len = packet.common_header.payload_length;
        
        //validate the packet
        if(len == 0 || len > MAX_CTRL_PAYLOAD) return;
        if(len > 0 && packet.payload == nullptr) return;
        if(on_deliver_ == nullptr) return;
        if(packet_sid == 0) return; 

        //confirm the session and update the session 
        if(know_sid != 0 && know_sid != peer_session_id_){
            peer_session_id_ = know_sid;
            dedup_.reset();
        }
        
        //peer node might restart, drop the packet.
        if(packet_sid != peer_session_id_) {
            return;
        }
        if(dedup_.accept(seq)) on_deliver_(packet.payload, len); //handover the payload for application
    }

    bool ControlEngine::send_ctrl(const uint8_t *payload, std::size_t len)
    {
        if(len == 0) return false;
        if(payload == nullptr && len > 0) return false;
        if(len > MAX_CTRL_PAYLOAD) return false;
        if(lm_.session_id() == 0) return false;

        //creat a buffer for ctrl packet
        CommonHeader ctrl_header{PROTOCOL_VERSION, PacketType::CTRL,
                                ctrl_seq_, (uint8_t)0, lm_.session_id(),
                                static_cast<uint16_t>(len)};
        //encode packet
        PacketSend ctrl_packet{};
        ctrl_packet.common_header = ctrl_header;
        ctrl_packet.data = payload;
        ctrl_packet.data_size = len;
        bool sent_any = false;

        for(uint8_t link_id = 0; link_id < MAX_LINKS; link_id++)
        {
            LinkState state{};
            if (!lm_.get_link_state(link_id, state))
                continue; // Invalid link
            if (state == LinkState::Down)
                continue; // Down link
            // update link_id
            ctrl_packet.common_header.link_id = link_id;
            // send
            if (!lm_.send_packet(link_id, ctrl_packet))
                continue;
            sent_any = true;
        }

        if(sent_any) ctrl_seq_++;
        return sent_any;
    }

}