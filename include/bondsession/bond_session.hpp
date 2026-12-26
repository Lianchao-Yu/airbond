#pragma once
#include "traffic/TrafficRouter.hpp"
#include "bondsession/video_queue.hpp"

namespace multipath
{
    class BondSession
    {
    public:
        using CtrlRxFn = std::function<void(uint32_t seq, const uint8_t *payload, uint16_t len)>;
        using VideoRxFn = std::function<void(uint32_t seq, const uint8_t *payload, uint16_t len)>;
        BondSession(TrafficRouter &tf);
        ~BondSession();

        BondSession(const BondSession &) = delete;             // Prohibit converting it-self's cite.
        BondSession &operator= (const BondSession &) = delete; //Prohibit copy
        BondSession(const BondSession&&) = delete;
        BondSession &operator= (const BondSession &&) = delete;

        //----------------------TX------------------------
        bool send_ctrl(const uint8_t *payload, std::size_t len) noexcept;
        bool send_video(const uint8_t *payload, uint16_t len) noexcept;
        std::size_t flush_video(std::size_t max_packets) noexcept;

        //----------------------RX------------------------
        bool set_ctrl_handler(CtrlRxFn ctrl_fn) noexcept;
        bool set_video_handler(VideoRxFn video_fn) noexcept;
    private:
        CtrlRxFn Ctrl_fn_ = nullptr; //upper payer callback function
        VideoRxFn Video_fn_ = nullptr;
        TrafficRouter &tf_;
        VideoQueue tx_queue_{};
        void Handle_receive_(const PacketView &packet);
    };
}