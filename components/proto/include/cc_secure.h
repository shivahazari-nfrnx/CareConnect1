#pragma once

#include <cstddef>
#include <cstdint>

#include "careconnect_packet.h"

/*
 * Signed LoRa frames.
 *
 * On air every message is the 14-byte CareConnectPacket followed by a 10-byte trailer:
 *
 *   [0..13]  CareConnectPacket
 *   [14..15] sender     ID of the board that transmitted this frame (a FWD carries the
 *                       patient's ID in source_id, so the sender is not always the source)
 *   [16..19] counter    The sender's frame counter, higher for every frame it sends
 *   [20..23] MIC        Low 32 bits of SipHash-2-4(network key, bytes 0..19)
 *
 * A receiver drops a frame whose MIC does not match (not from a board with the network
 * key, or damaged) or whose counter is not higher than the last one it accepted from that
 * sender (a recorded frame played back). All fields little-endian.
 *
 * A LABEL frame (Update 11) carries 14 more bytes, a CcLabel, between the packet and the trailer:
 *
 *   [0..13]  CareConnectPacket
 *   [14..27] extension  (CcLabel)
 *   [28..29] sender
 *   [30..33] counter
 *   [34..37] MIC        Low 32 bits of SipHash-2-4(network key, bytes 0..33)
 */

constexpr size_t CC_KEY_LEN       = 16;
constexpr size_t CC_TRAILER_LEN   = 10;
constexpr size_t CC_FRAME_LEN     = sizeof(CareConnectPacket) + CC_TRAILER_LEN;   // 24
constexpr size_t CC_PLAIN_LEN     = sizeof(CareConnectPacket);                    // 14, unsigned (old firmware)
constexpr size_t CC_EXT_LEN       = sizeof(CcLabel);                              // 14
constexpr size_t CC_FRAME_EXT_LEN = CC_FRAME_LEN + CC_EXT_LEN;                    // 38

/** @brief SipHash-2-4 (Aumasson and Bernstein), 64-bit output. */
uint64_t cc_siphash24(const uint8_t key[CC_KEY_LEN], const uint8_t *data, size_t len);

/** @brief Parse a 32-character hex string into a 16-byte key. */
bool cc_parse_key(const char *hex, uint8_t out[CC_KEY_LEN]);

/** @brief Build a signed frame. Returns CC_FRAME_LEN. */
size_t cc_frame_seal(const CareConnectPacket &pkt, uint16_t sender, uint32_t counter,
                     const uint8_t key[CC_KEY_LEN], uint8_t out[CC_FRAME_LEN]);

enum class CcOpen : uint8_t { OK, BAD_LENGTH, BAD_MIC };

/** @brief Check a received frame's length and MIC, and unpack it. Does not check replay. */
CcOpen cc_frame_open(const uint8_t *buf, size_t len, const uint8_t key[CC_KEY_LEN],
                     CareConnectPacket *pkt, uint16_t *sender, uint32_t *counter);

/**
 * @brief Build a signed frame with a 14-byte extension (a LABEL frame). Returns CC_FRAME_EXT_LEN.
 */
size_t cc_frame_seal_ext(const CareConnectPacket &pkt, const uint8_t ext[CC_EXT_LEN], uint16_t sender,
                         uint32_t counter, const uint8_t key[CC_KEY_LEN], uint8_t out[CC_FRAME_EXT_LEN]);

/**
 * @brief Check and unpack a frame of either length (CC_FRAME_LEN or CC_FRAME_EXT_LEN).
 * @param ext      Out: the extension, when the frame has one (may be nullptr)
 * @param has_ext  Out: true for a CC_FRAME_EXT_LEN frame
 */
CcOpen cc_frame_open_any(const uint8_t *buf, size_t len, const uint8_t key[CC_KEY_LEN], CareConnectPacket *pkt,
                         uint8_t ext[CC_EXT_LEN], bool *has_ext, uint16_t *sender, uint32_t *counter);

/**
 * @brief Rejects frames whose counter is not higher than the last accepted one from the same sender.
 *
 * Remembers the last counter of up to SLOTS senders (least recently heard forgotten first).
 * A sender it has not seen (or has forgotten) is accepted, so right after this board restarts
 * one old frame per sender could be replayed; senders restart their counters higher on every
 * power-up, so their own restarts never lock them out.
 */
class ReplayGuard {
public:
    static constexpr size_t SLOTS = 96;

    /** @return true if the frame is new; then its counter is remembered. */
    bool accept(uint16_t sender, uint32_t counter, uint32_t now_ms);

    void reset();

private:
    struct Slot {
        uint16_t sender;
        bool     used;
        uint32_t counter;
        uint32_t seen_ms;
    };
    Slot slots_[SLOTS] = {};
};
