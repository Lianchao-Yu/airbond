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

    SelectedLinks select_links(const LinkManager &lm, uint8_t required_cap) noexcept
    {
        SelectedLinks out{};
        for (uint8_t id = 0; id < MAX_LINKS; ++id)
        {
            LinkStatus status{};
            if (!lm.get_link_status(id, status)) continue;
            // Keep only operational links with at least one required capability.
            if (status.state == LinkState::Down || (status.caps & required_cap) == 0)
                continue;
            out.links[out.count++] = id;
        }
        return out;
    }

    LinkPools select_links_by_state(const LinkManager &lm, uint8_t required_cap) noexcept
    {
        LinkPools pools{};
        for (uint8_t id = 0; id < MAX_LINKS; ++id)
        {
            LinkStatus status{};
            if (!lm.get_link_status(id, status)) continue;
            // Filter out Down/incapable links, then bucket by health state.
            if (status.state == LinkState::Down || (status.caps & required_cap) == 0)
                continue;
            if (status.state == LinkState::Active)
                pools.active.links[pools.active.count++] = id;
            else if (status.state == LinkState::Degraded)
                pools.degraded.links[pools.degraded.count++] = id;
        }
        return pools;
    }
}