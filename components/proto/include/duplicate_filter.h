#pragma once

#include <cstdint>
#include <cstddef>

/**
 * @brief Ring-buffer based duplicate packet filter.
 *
 * Stores the last N (64) compound keys (source_id << 16 | msg_no) and checks
 * incoming packets against them to prevent re-forwarding duplicates.
 *
 * Entries expire after EXPIRY_MS so that a node which reboots and reuses
 * old msg_no values is not silently dropped forever.
 */
class DuplicateFilter {
public:
    static constexpr size_t   RING_SIZE = 64;
    static constexpr uint32_t EXPIRY_MS = 60000;

    DuplicateFilter();

    /**
     * @brief Check if the (src, msg) pair has been seen within EXPIRY_MS.
     *
     * If the pair is new, it is inserted into the ring buffer.
     *
     * @param src     Source device ID
     * @param msg     Message sequence number
     * @param now_ms  Current monotonic time in milliseconds (wrap-safe)
     * @return true  if the pair is NEW (unseen) — caller should process it
     * @return false if the pair is a DUPLICATE — caller should drop it
     */
    bool is_new_and_add(uint16_t src, uint16_t msg, uint32_t now_ms);

    /**
     * @brief Check without recording: true if (src, msg) was seen within EXPIRY_MS.
     */
    bool contains(uint16_t src, uint16_t msg, uint32_t now_ms) const;

    /**
     * @brief Reset the filter, clearing all history.
     */
    void reset();

private:
    struct Entry {
        uint32_t key;
        uint32_t seen_ms;
        bool     valid;
    };

    Entry  ring_[RING_SIZE];
    size_t idx_;
};

