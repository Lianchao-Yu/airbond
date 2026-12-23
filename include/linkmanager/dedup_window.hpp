#pragma once
#include <cstdint>

namespace multipath
{
    /**
     * @brief 64-entry sliding-window duplicate filter for uint32 sequence numbers.
     *
     * @details
     * State is max_seq_ (highest accepted sequence) plus a 64-bit bitmap_:
     * - bit i marks (max_seq_ - i) mod 2^32 as already accepted;
     * - bit 0 is always set for a non-empty window and represents max_seq_ itself;
     * - the window covers [max_seq_ - 63, max_seq_];
     * - bitmap_ == 0 is the empty-window sentinel (initial state and after reset()).
     *
     * accept(seq) computes diff = int32_t(seq - max_seq_) (two's-complement wrap):
     * - Empty window: accept any seq, set max_seq_ = seq and bitmap_ = 1.
     * - diff > 0 (newer): accepted. If diff >= 64, the old window is discarded
     *   (bitmap_ = 1); otherwise bitmap_ <<= diff and bit 0 is set. Skipped
     *   unseen sequences remain 0 and may still arrive later within the window.
     * - diff <= 0 (same or older): let d = max_seq_ - seq (mod 2^32). Reject if
     *   d >= 64 or bit d is already set; otherwise set bit d and accept without
     *   changing max_seq_.
     *
     * Wrap and limits:
     * - Distances use unsigned 32-bit modular arithmetic, so UINT32_MAX -> 0
     *   works. Diffs in [1, 2^31 - 1] are newer; 2^31 maps to INT32_MIN and is
     *   treated as older (>= 64) and rejected. Callers must not jump more than
     *   half the sequence space within one session.
     * - O(1), no allocation; accept() is noexcept and not thread-safe. Call
     *   reset() when the session changes (e.g. peer restart).
     */
    class DedupWindow
    {
    public:
        /**
         * @brief Check and mark a sequence number as accepted.
         * @param seq 32-bit sequence number (wrap-around allowed).
         * @return true if first arrival within the window; false if duplicate or too old.
         */
        bool accept(uint32_t seq) noexcept
        {
            // Empty-window sentinel (initial state / after reset()).
            if (bitmap_ == 0ULL)
            {
                bitmap_ = 1ULL;
                max_seq_ = seq;
                return true;
            }
            // Modular 32-bit difference: positive = newer, non-positive = same/older.
            int32_t diff = static_cast<int32_t>(seq - max_seq_);
            if (diff > 0) // seq is newer than max_seq_
            {
                if (diff >= 64)
                {
                    // Entire old window is out of range; keep only seq itself.
                    bitmap_ = 0x0001ULL;
                    max_seq_ = seq;
                }
                else
                {
                    // Align seen bits to the new max_seq_, drop bits past 63, mark seq.
                    bitmap_ = bitmap_ << diff;
                    bitmap_ += 1;
                    max_seq_ = seq;
                }
                return true;
            }
            else // seq <= max_seq_: duplicate, late out-of-order, or too old
            {
                // Out of window if distance >= 64; otherwise reject already-seen bit.
                if (max_seq_ - seq >= 64 || (bitmap_ & 1ULL << (max_seq_ - seq))) return false;
                bitmap_ |= 1ULL << (max_seq_ - seq);
                return true;
            }
        }

        /** @brief Clear the window back to the empty state (session change). */
        void reset()
        {
            max_seq_ = 0;
            bitmap_ = 0;
        }

        /** @brief Highest accepted sequence; 0 when the window is empty. */
        uint32_t max_seq() const noexcept { return max_seq_; }
    private:
        uint32_t max_seq_ = 0;
        uint64_t bitmap_ = 0ULL;
    };

} // namespace multipath
