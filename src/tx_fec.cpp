#include "traffic/tx_fec.hpp"
#include <cstring>
namespace multipath
{
    explicit FEC::FEC(uint8_t num_per_group = 4, uint64_t timeout_ns = 5'000'000) noexcept
    {
        // need to validate the num
        num_per_group_ = num_per_group;
        timeout_ns_ = timeout_ns;
    }

    bool FEC::add_packet(const uint8_t *payload, const uint16_t len, uint64_t now_ns,
                         const uint32_t seq, FEC_Pkt &out) noexcept
    {
        if (payload == nullptr || len > MAX_VIDEO_PAYLOAD || len == 0)
            return false;
        if (num_per_group_ == 0 || num_per_group_ == 1)
            return false;

        // if this is first packet or timeout packet
        if (fec_.packet_count == 0 || (now_ns - first_pkt_ns_ > timeout_ns_) && now_ns >= first_pkt_ns_)
        {
            reset(); // reset, prevent data pollution
            first_pkt_ns_ = now_ns;
            fec_.base_seq = seq;
            fec_.packet_count = 1;
            fec_.xor_len = len;
            fec_.parity_len = len;
            std::memcpy(fec_.xor_data.data(), payload, len);
            return false;
        }

        fec_.packet_count++;
        fec_.xor_len ^= len;
        fec_.parity_len = len > fec_.parity_len ? len : fec_.parity_len;
        // xor
        for (uint16_t i = 0; i < len; ++i)
        {
            fec_.xor_data[i] ^= payload[i];
        }

        // if reach the numer of group, output
        if (fec_.packet_count >= num_per_group_)
        {
            fec_.group_id++;
            out = fec_;
            reset();
            return true;
        }
        else
            return false;
    }

    bool FEC::set_timeout(uint64_t timeout_ns) noexcept
    {
        if (timeout_ns == 0)
        {
            return false;
        }
        timeout_ns_ = timeout_ns;
        return true;
    }

    bool FEC::set_group(uint8_t num_per_group) noexcept
    {

        if (num_per_group < 2) return false;
        
        num_per_group_ = num_per_group;
        reset(); 
        return true;
    }

    void FEC::reset() noexcept
    {
        // Keep fec_.group_id
        fec_.base_seq = 0;
        fec_.packet_count = 0;
        fec_.xor_len = 0;
        fec_.parity_len = 0;
        fec_.xor_data.fill(0);
        first_pkt_ns_ = 0;
    }
}