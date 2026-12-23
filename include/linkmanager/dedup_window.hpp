#pragma once
#include <cstdint>

namespace multipath
{
    class DedupWindow
    {
    public:

        // return false if the packet has sent. 
        // else, accept the packet and mark as sent
        bool accept(uint32_t seq) noexcept
        {
            if (bitmap_ == 0ULL)
            {
                bitmap_ = 1ULL;
                max_seq_ = seq;
                return true;
            }
            int32_t diff = static_cast<int32_t>(seq - max_seq_);
            if (diff > 0) // if the seq is > max_seq
            {
                if (diff >= 64)
                {
                    bitmap_ = 0x0001ULL;
                    max_seq_ = seq;
                }
                else
                {
                    bitmap_ = bitmap_ << diff;
                    bitmap_ += 1;
                    max_seq_ = seq;
                }
                return true;
            }
            else //if seq < max_seq
            {   
                if (max_seq_ - seq >= 64 || (bitmap_ & 1ULL << (max_seq_ - seq))) return false;
                bitmap_ |= 1ULL << (max_seq_ - seq);
                return true;
            }
        }

        void reset()
        {
            max_seq_ = 0;
            bitmap_ = 0;
        }

        uint32_t max_seq() const noexcept { return max_seq_; }
    private:
        uint32_t max_seq_ = 0;
        uint64_t bitmap_ = 0ULL;
    };

} // namespace airbond