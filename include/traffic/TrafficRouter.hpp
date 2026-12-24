#pragma once

#include <cstdint>
#include "protocal/protocal.hpp"
#include "tx_fec.hpp"

namespace multipath
{

    class ControlEngine;
    struct LinkSnapshot;

    class TrafficRouter
    {
    public:
        /// 底层发送回调：由 LinkManager::send_packet 适配注入，解耦 socket fd
        using SendFn = bool (*)(uint8_t link_id,
                                const uint8_t *data,
                                uint16_t len,
                                void *ctx) noexcept;

        /// 上层视频/FEC 收包回调（Rx 侧解耦，便于后续接接收端重组与 XOR 恢复）
        using VideoRxFn = void (*)(uint8_t link_id,
                                   const uint8_t *payload,
                                   uint16_t len,
                                   uint64_t now_ns,
                                   void *ctx) noexcept;

        using FecRxFn = void (*)(uint8_t link_id,
                                 const uint8_t *payload,
                                 uint16_t len,
                                 uint64_t now_ns,
                                 void *ctx) noexcept;

        explicit TrafficRouter(ControlEngine &ctrl,
                               FEC &fec,
                               SendFn send_fn,
                               void *send_ctx = nullptr) noexcept;

        TrafficRouter(const TrafficRouter &) = delete;
        TrafficRouter &operator=(const TrafficRouter &) = delete;

        /// 可选：注册视频与 FEC 的接收回调
        void set_rx_handlers(VideoRxFn on_video,
                             FecRxFn on_fec,
                             void *rx_ctx = nullptr) noexcept;

        // -------------------------------------------------------------------------
        // Tx：统一调度出口（ctrl 优先全链路 fan-out，video 按权重分流并喂给 FEC）
        // -------------------------------------------------------------------------

        /**
         * @brief 发送控制包（高优先级，按 snapshot 对所有非 Down 链路 fan-out）。
         * @return 至少一条链路发送成功返回 true。
         */
        bool route_ctrl_tx(const uint8_t *encoded_pkt,
                           uint16_t len,
                           const LinkSnapshot &snapshot) noexcept;

        /**
         * @brief 发送一条视频载荷。
         *
         * 内部递增 video_seq_、送入 FEC::add_packet()；
         * 若本组凑满，自动将生成的 FEC_Pkt 路由出去（尽量避开同组最后一个视频包的链路）。
         */
        bool route_video_tx(const uint8_t *payload,
                            uint16_t len,
                            uint64_t now_ns,
                            const LinkSnapshot &snapshot) noexcept;

        // -------------------------------------------------------------------------
        // Rx：统一分发入口（按包头类型转交对应子模块）
        // -------------------------------------------------------------------------

        /**
         * @brief 处理从某条链路收到的原始协议包。
         * @return 解析并成功分发返回 true；包头非法或未注册对应处理器返回 false。
         */
        bool route_rx(uint8_t link_id,
                      const uint8_t *raw_pkt,
                      uint16_t len,
                      uint64_t now_ns) noexcept;

        uint32_t next_video_seq() const noexcept { return next_video_seq_; }
        void reset() noexcept;

    private:
        /// 按 LinkSnapshot 选择一条非 Down 链路；is_fec 为 true 时尽量避开 last_video_link_
        uint8_t pick_link(const LinkSnapshot &snapshot, bool is_fec) noexcept;

        /// 将 FEC 校验包编码并经由 send_fn_ 发出
        bool send_fec_pkt(const FEC::FEC_Pkt &fec_pkt,
                          const LinkSnapshot &snapshot) noexcept;

        ControlEngine &ctrl_;
        FEC &fec_;

        SendFn send_fn_ = nullptr;
        void *send_ctx_ = nullptr;

        VideoRxFn on_video_rx_ = nullptr;
        FecRxFn on_fec_rx_ = nullptr;
        void *rx_ctx_ = nullptr;

        uint32_t next_video_seq_ = 0;
        uint32_t wrr_cursor_ = 0;
        uint8_t last_video_link_ = 0xFF;
    };

} // namespace multipath