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
        uint8_t count; //The number of selected links.
    };

    struct LinkSnapShot
    {
        uint8_t count = 0; //The number of input links.
        std::array<LinkStateInfo, MAX_LINKS> links{};
    };
    
    
    /**
     * @param links_in: The state snapshot  of all links.
     * @param links_out: Output the selected links.
     * @param fallback_all_down：If all links are down, re-try to send.
     * @brief
     */

    SelectedLinks select_non_down_links(const LinkSnapShot &links_in);

    SelectedLinks select_non_down_links(const LinkManager &lm) noexcept;

}