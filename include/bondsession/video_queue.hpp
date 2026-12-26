#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include "protocal/protocal.hpp"

namespace multipath
{
    inline constexpr std::size_t kDefaultMaxQueueCapacity = 128; //Maximum queue capacity
    inline constexpr std::size_t kDefaultQueueCapacity = 64;    //default queue capacity

    class VideoQueue
    {
        struct pktSlot
        {
            uint64_t time_ns; //Packet time stamp
            uint32_t pkt_len; //payload length
            uint8_t video_payload[MAX_VIDEO_PAYLOAD];
        };

    public:
        explicit VideoQueue(uint32_t active_limit = kDefaultQueueCapacity) noexcept;
        bool pop() noexcept;
        bool push(const uint8_t* payload, uint32_t len, uint64_t now_ns) noexcept;
        // bool set_capacity();
        void reset() noexcept;
        const pktSlot* front() const noexcept { return (count_ == 0) ? nullptr : &slots_[head_];}

    private:
        std::array<pktSlot, kDefaultQueueCapacity> slots_{}; 
        std::size_t head_ = 0;   //point to the first slot(oldest slot) head_->[1][2][3]
        std::size_t tail_ = 0;   //point to the slot to be written [1][2]tail_->[3]
        std::size_t count_ = 0; 
        const uint32_t capacity_ = 64; // the setting active capacity of the queue
    };
}