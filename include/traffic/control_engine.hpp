#pragma once

#include <cstddef>
#include <cstdint>
#include "linkmanager/link_manager.hpp"
#include "linkmanager/dedup_window.hpp"

namespace multipath
{
    //callback function, to deliver the control packet payload
    using HandleCtrlData = std::function<void (uint8_t const *payload, size_t len)>; 
    class ControlEngine
    {
    public:
        explicit ControlEngine(LinkManager &lm,
                               bool fallback_all_down = true,
                               HandleCtrlData on_deliver = nullptr,
                               bool auto_register_handler = true) noexcept;
        bool send_ctrl(const uint8_t *payload, std::size_t len);
        void on_recv_ctrl(uint8_t link_id, const PacketView &packet); // de-duplicate packet and deliver data

    private:
        uint32_t peer_session_id_= 0;
        uint32_t ctrl_seq_ = 0;
        LinkManager &lm_;
        bool fallback_all_down_ = true;
        HandleCtrlData on_deliver_ = nullptr;
        DedupWindow dedup_{};
    };
}