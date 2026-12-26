#pragma once
#include "linkmanager/link_manager.hpp"

namespace multipath
{
    struct  LinkStateInfo
    {
        uint8_t link_id = 0xFF; //No initialize the id number.
        LinkState state = LinkState::Down;
    };

    struct SelectedLinks
    {   
        std::array<uint8_t, MAX_LINKS> links{};
        uint8_t count = 0; //The number of selected links.
    };

    struct LinkSnapShot
    {
        uint8_t count = 0; //The number of input links.
        std::array<LinkStateInfo, MAX_LINKS> links{};
    };

    /// Eligible links split by health state for priority scheduling.
    struct LinkPools
    {
        SelectedLinks active{};
        SelectedLinks degraded{};
    };
    
    /// Select all Active/Degraded links from a snapshot (legacy behavior).
    SelectedLinks select_non_down_links(const LinkSnapShot &links_in);

    /// Select all Active/Degraded links from LinkManager (legacy behavior).
    SelectedLinks select_non_down_links(const LinkManager &lm) noexcept;

    /// Select non-Down links that advertise at least one bit in required_cap.
    SelectedLinks select_links(const LinkManager &lm, uint8_t required_cap) noexcept;

    /// Select non-Down links by capability and split them into Active/Degraded pools.
    LinkPools select_links_by_state(const LinkManager &lm, uint8_t required_cap) noexcept;

}