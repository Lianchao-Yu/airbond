#include "traffic/link_selection.hpp"

namespace multipath
{
    SelectedLinks select_non_down_links(const LinkSnapShot &links_in)
    {
        SelectedLinks out{};
        if(links_in.count == 0) return out;
        const std::size_t total_elements = std::min<std::size_t>(links_in.count, MAX_LINKS); //prevent overflow

        for(std::size_t i = 0; i < total_elements; i++)
        {
            LinkStateInfo slot = links_in.links[i];
            if(slot.link_id == 0xFF) continue;
            switch (slot.state)
            {
            case LinkState::Active:
            case LinkState::Degraded:
                out.links[out.count] = slot.link_id;
                out.count++;
                break;
            case LinkState::Down:
                break;
            }    
        }
        return out;
    }

    SelectedLinks select_non_down_links(const LinkManager &lm) noexcept
    {
        LinkSnapShot snapshot{};
        for (uint8_t id = 0; id < MAX_LINKS; ++id)
        {
            LinkState state{};
            if (!lm.get_link_state(id, state)) continue;
            snapshot.links[snapshot.count++] = LinkStateInfo{id, state};
        }
        return select_non_down_links(snapshot);
    }
}