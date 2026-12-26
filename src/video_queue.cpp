#include "bondsession/video_queue.hpp"
#include <string.h>
#include <cstring>
namespace multipath
{
    VideoQueue::VideoQueue(uint32_t active_limit) noexcept
        : capacity_(active_limit < 1u ? 1u
                                      : (active_limit > kDefaultQueueCapacity
                                             ? static_cast<uint32_t>(kDefaultQueueCapacity)
                                             : active_limit))
    {
    }

    bool VideoQueue::push(const uint8_t *payload, const uint32_t len, uint64_t now_ns) noexcept
    {
        if (payload == nullptr || len == 0 || len > MAX_VIDEO_PAYLOAD) return false;
        if (count_ >= capacity_)
        {
            head_ = (head_ + 1) % (slots_.size());
            count_--;
        }

        pktSlot &slot = slots_[tail_];
        slot.pkt_len = len;
        slot.time_ns = now_ns;
        std::memcpy(slot.video_payload, payload, len);

        tail_ = (tail_ + 1) % (slots_.size());
        count_++;
        return true;
    }

    bool VideoQueue::pop() noexcept
    {
        if(count_ == 0) return false;
        head_ = (head_ + 1) % (slots_.size());
        count_ --;
        return true;
    }

    void VideoQueue::reset() noexcept
    {
        count_ = 0;
        head_ = 0;
        tail_ = 0;
    }

}