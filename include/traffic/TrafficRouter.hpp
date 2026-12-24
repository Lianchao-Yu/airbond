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
        /// 接管 LinkManager 的包回调并统一分发到 ControlEngine / FEC / 上层
        explicit TrafficRouter(LinkManager &lm,
                               ControlEngine &ctrl,
                               FEC &fec) noexcept;

        TrafficRouter(const TrafficRouter &) = delete;
        TrafficRouter &operator=(const TrafficRouter &) = delete;

        // -------------------------------------------------------------------------
        // Tx：统一调度出口（ctrl 优先全链路 fan-out，video 按权重分流并喂给 FEC）
        // -------------------------------------------------------------------------

        /**
         * @brief 发送控制包（高优先级，对当前非 Down 链路 fan-out）。
         * @return 至少一条链路发送成功返回 true。
         */
        bool route_ctrl_tx(const uint8_t *encoded_pkt,
                           uint16_t len) noexcept;

        /**
         * @brief 发送一条视频载荷。
         *
         * 内部递增 video_seq_、送入 FEC::add_packet()；
         * 若本组凑满，自动将生成的 FEC_Pkt 路由出去（尽量避开同组最后一个视频包的链路）。
         */
        bool route_video_tx(const uint8_t *payload,
                            uint16_t len,
                            uint64_t now_ns) noexcept;

        // -------------------------------------------------------------------------
        // Rx：统一分发入口（按包头类型转交对应子模块）
        // -------------------------------------------------------------------------

        /**
         * @brief 处理从某条链路收到的已解码协议包。
         * @return 成功分发返回 true；未注册对应处理器或类型不支持返回 false。
         */
        bool route_rx(uint8_t link_id,
                      const PacketView &packet,
                      uint64_t now_ns) noexcept;

        uint32_t next_video_seq() const noexcept { return next_video_seq_; }
        void reset() noexcept;

    private:
        /// 按当前链路状态选择一条非 Down 链路；is_fec 为 true 时尽量避开 last_video_link_
        uint8_t pick_link(const SelectedLinks &links, bool is_fec) noexcept;

        /// 将 FEC 校验包编码并经由 lm_.send_packet() 发出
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
