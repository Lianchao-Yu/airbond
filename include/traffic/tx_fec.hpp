#pragma once
#include <cstddef>
#include <cstdint>
#include <array>
#include "protocal/protocal.hpp"

namespace multipath
{
    class FEC
    {

    public:
        struct FEC_Pkt
        {
            uint16_t group_id = 0;// four video packets a group
            uint32_t base_seq = 0;
            uint8_t packet_count = 0;
            uint16_t xor_len = 0;
            uint16_t parity_len = 0; // the actual length of the xor payload
            std::array<uint8_t, MAX_VIDEO_PAYLOAD> xor_data;
        };

        explicit FEC(uint8_t num_per_group = 4, uint64_t timeout_ns = 5'000'000) noexcept;

        /**
         * @brief Adds a video packet to the current XOR FEC group.
         *
         * If the pending group has exceeded timeout_ns_ when this packet arrives,
         * the stale partial group is discarded and a new group starts with this packet.
         *
         * @param payload Pointer to packet payload data.
         * @param len     Payload length in bytes (1..MAX_VIDEO_PAYLOAD).
         * @param now_ns  Monotonic timestamp in nanoseconds.
         * @param seq     Sequence number of the video packet.
         * @param out     Output parity packet written when a group completes.
         * @return true if a full group completed and was written to @p out;
         *         false if input is invalid or the group is still incomplete.
         */
        bool add_packet(const uint8_t *payload, const uint16_t len, uint64_t now_ns,
                        const uint32_t seq, FEC_Pkt &out) noexcept;

        //set the timeout value, to determine when to drop the group
        bool set_timeout(uint64_t timeout_ns) noexcept;

        bool set_group(uint8_t num_per_group) noexcept;

        void reset() noexcept;
        
    private:
        FEC_Pkt fec_{};
        uint64_t timeout_ns_ = 5'000'000; //5ms timeout, will flush the previous all packets. And update
        uint64_t first_pkt_ns_   = 0; //first packet time
        uint8_t num_per_group_ = 4;
    };
}