#include "cc_secure.h"

#include <cstring>

namespace {

inline uint64_t rotl(uint64_t x, int b)
{
    return (x << b) | (x >> (64 - b));
}

inline uint64_t load64_le(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | p[i];
    }
    return v;
}

inline void sipround(uint64_t &v0, uint64_t &v1, uint64_t &v2, uint64_t &v3)
{
    v0 += v1; v1 = rotl(v1, 13); v1 ^= v0; v0 = rotl(v0, 32);
    v2 += v3; v3 = rotl(v3, 16); v3 ^= v2;
    v0 += v3; v3 = rotl(v3, 21); v3 ^= v0;
    v2 += v1; v1 = rotl(v1, 17); v1 ^= v2; v2 = rotl(v2, 32);
}

inline void put16(uint8_t *p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
inline void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (v >> (8 * i)) & 0xFF; }
inline uint16_t get16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t get32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

uint32_t mic_of(const uint8_t *frame, const uint8_t key[CC_KEY_LEN])
{
    return static_cast<uint32_t>(cc_siphash24(key, frame, CC_FRAME_LEN - 4));
}

}  // namespace

uint64_t cc_siphash24(const uint8_t key[CC_KEY_LEN], const uint8_t *data, size_t len)
{
    const uint64_t k0 = load64_le(key);
    const uint64_t k1 = load64_le(key + 8);
    uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
    uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
    uint64_t v3 = 0x7465646279746573ULL ^ k1;

    const size_t full = len & ~static_cast<size_t>(7);
    for (size_t i = 0; i < full; i += 8) {
        const uint64_t m = load64_le(data + i);
        v3 ^= m;
        sipround(v0, v1, v2, v3);
        sipround(v0, v1, v2, v3);
        v0 ^= m;
    }
    uint64_t b = static_cast<uint64_t>(len) << 56;
    for (size_t i = 0; i < (len & 7); ++i) {
        b |= static_cast<uint64_t>(data[full + i]) << (8 * i);
    }
    v3 ^= b;
    sipround(v0, v1, v2, v3);
    sipround(v0, v1, v2, v3);
    v0 ^= b;
    v2 ^= 0xff;
    for (int i = 0; i < 4; ++i) {
        sipround(v0, v1, v2, v3);
    }
    return v0 ^ v1 ^ v2 ^ v3;
}

bool cc_parse_key(const char *hex, uint8_t out[CC_KEY_LEN])
{
    if (!hex || strlen(hex) != 2 * CC_KEY_LEN) {
        return false;
    }
    for (size_t i = 0; i < CC_KEY_LEN; ++i) {
        const int hi = hexval(hex[2 * i]);
        const int lo = hexval(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

size_t cc_frame_seal(const CareConnectPacket &pkt, uint16_t sender, uint32_t counter,
                     const uint8_t key[CC_KEY_LEN], uint8_t out[CC_FRAME_LEN])
{
    memcpy(out, &pkt, sizeof(pkt));
    put16(out + 14, sender);
    put32(out + 16, counter);
    put32(out + 20, mic_of(out, key));
    return CC_FRAME_LEN;
}

CcOpen cc_frame_open(const uint8_t *buf, size_t len, const uint8_t key[CC_KEY_LEN],
                     CareConnectPacket *pkt, uint16_t *sender, uint32_t *counter)
{
    if (len != CC_FRAME_LEN) {
        return CcOpen::BAD_LENGTH;
    }
    // Compare all 4 bytes without an early exit
    const uint32_t want = mic_of(buf, key);
    const uint32_t got = get32(buf + 20);
    if ((want ^ got) != 0) {
        return CcOpen::BAD_MIC;
    }
    memcpy(pkt, buf, sizeof(*pkt));
    *sender = get16(buf + 14);
    *counter = get32(buf + 16);
    return CcOpen::OK;
}

size_t cc_frame_seal_ext(const CareConnectPacket &pkt, const uint8_t ext[CC_EXT_LEN], uint16_t sender,
                         uint32_t counter, const uint8_t key[CC_KEY_LEN], uint8_t out[CC_FRAME_EXT_LEN])
{
    memcpy(out, &pkt, sizeof(pkt));
    memcpy(out + CC_PLAIN_LEN, ext, CC_EXT_LEN);
    uint8_t *t = out + CC_PLAIN_LEN + CC_EXT_LEN;
    put16(t, sender);
    put32(t + 2, counter);
    put32(t + 6, static_cast<uint32_t>(cc_siphash24(key, out, CC_FRAME_EXT_LEN - 4)));
    return CC_FRAME_EXT_LEN;
}

CcOpen cc_frame_open_any(const uint8_t *buf, size_t len, const uint8_t key[CC_KEY_LEN], CareConnectPacket *pkt,
                         uint8_t ext[CC_EXT_LEN], bool *has_ext, uint16_t *sender, uint32_t *counter)
{
    *has_ext = false;
    if (len == CC_FRAME_LEN) {
        return cc_frame_open(buf, len, key, pkt, sender, counter);
    }
    if (len != CC_FRAME_EXT_LEN) {
        return CcOpen::BAD_LENGTH;
    }
    const uint32_t want = static_cast<uint32_t>(cc_siphash24(key, buf, CC_FRAME_EXT_LEN - 4));
    const uint32_t got = get32(buf + CC_FRAME_EXT_LEN - 4);
    if ((want ^ got) != 0) {
        return CcOpen::BAD_MIC;
    }
    const uint8_t *t = buf + CC_PLAIN_LEN + CC_EXT_LEN;
    memcpy(pkt, buf, sizeof(*pkt));
    if (ext) {
        memcpy(ext, buf + CC_PLAIN_LEN, CC_EXT_LEN);
    }
    *has_ext = true;
    *sender = get16(t);
    *counter = get32(t + 2);
    return CcOpen::OK;
}

bool ReplayGuard::accept(uint16_t sender, uint32_t counter, uint32_t now_ms)
{
    Slot *oldest = &slots_[0];
    for (auto &s : slots_) {
        if (s.used && s.sender == sender) {
            if (counter <= s.counter) {
                return false;
            }
            s.counter = counter;
            s.seen_ms = now_ms;
            return true;
        }
        // An empty slot first; otherwise the least recently heard sender
        if (!s.used) {
            if (oldest->used) {
                oldest = &s;
            }
        } else if (oldest->used && static_cast<int32_t>(s.seen_ms - oldest->seen_ms) < 0) {
            oldest = &s;
        }
    }
    *oldest = { sender, true, counter, now_ms };
    return true;
}

void ReplayGuard::reset()
{
    memset(slots_, 0, sizeof(slots_));
}
