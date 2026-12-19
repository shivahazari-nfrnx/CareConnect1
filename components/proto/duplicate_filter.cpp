#include "duplicate_filter.h"
#include <cstring>

DuplicateFilter::DuplicateFilter()
    : idx_(0)
{
    reset();
}

void DuplicateFilter::reset()
{
    memset(ring_, 0, sizeof(ring_));
    idx_ = 0;
}

bool DuplicateFilter::is_new_and_add(uint16_t src, uint16_t msg, uint32_t now_ms)
{
    const uint32_t key = (static_cast<uint32_t>(src) << 16) | msg;

    // Linear scan — 32 entries is small enough
    for (size_t i = 0; i < RING_SIZE; ++i) {
        // Unsigned subtraction keeps the age correct across millis() wraparound
        if (ring_[i].valid && ring_[i].key == key && (now_ms - ring_[i].seen_ms) < EXPIRY_MS) {
            return false; // Duplicate
        }
    }

    // New — insert at current index and advance
    ring_[idx_] = { key, now_ms, true };
    idx_ = (idx_ + 1) % RING_SIZE;
    return true;
}

bool DuplicateFilter::contains(uint16_t src, uint16_t msg, uint32_t now_ms) const
{
    const uint32_t key = (static_cast<uint32_t>(src) << 16) | msg;
    for (size_t i = 0; i < RING_SIZE; ++i) {
        if (ring_[i].valid && ring_[i].key == key && (now_ms - ring_[i].seen_ms) < EXPIRY_MS) {
            return true;
        }
    }
    return false;
}
