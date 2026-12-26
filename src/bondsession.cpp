#include "bondsession/bond_session.hpp"

namespace multipath
{
    BondSession::BondSession(TrafficRouter &tf):tf_(tf)
    {
        tf_.set_data_rx_handler([this](const PacketView &packet)
                                { Handle_receive_(packet); });
    }

    BondSession::~BondSession()
    {
        tf_.set_data_rx_handler(nullptr);
    }

    bool BondSession::set_ctrl_handler(CtrlRxFn ctrl_fn) noexcept
    {
        Ctrl_fn_ = std::move(ctrl_fn);
    }

    bool BondSession::set_video_handler(VideoRxFn video_fn) noexcept
    {
        Video_fn_ = std::move(video_fn);
    }


}