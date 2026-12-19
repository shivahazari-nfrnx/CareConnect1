#include "cc_airtime.h"

#include <cstring>

namespace {

uint32_t checksum(const CcAirLedger &a)
{
    uint32_t c = a.magic ^ 0x5A5A5A5Au;
    c = ((c << 5) | (c >> 27)) ^ a.minute;
    for (size_t i = 0; i < CC_AIR_BUCKETS; ++i) {
        c = ((c << 5) | (c >> 27)) ^ a.ms[i];
    }
    return c;
}

void seal(CcAirLedger &a)
{
    a.check = checksum(a);
}

inline uint32_t slot(uint32_t minute)
{
    return minute % CC_AIR_BUCKETS;
}

}  // namespace

void cc_air_reset(CcAirLedger &a, uint32_t now_min)
{
    memset(&a, 0, sizeof(a));
    a.magic = CC_AIR_MAGIC;
    a.minute = now_min;
    seal(a);
}

bool cc_air_valid(const CcAirLedger &a)
{
    if (a.magic != CC_AIR_MAGIC || a.check != checksum(a)) {
        return false;
    }
    uint64_t total = 0;
    for (size_t i = 0; i < CC_AIR_BUCKETS; ++i) {
        total += a.ms[i];
    }
    return total <= CC_AIR_TOTAL_MAX;
}

void cc_air_advance(CcAirLedger &a, uint32_t now_min)
{
    if (now_min == a.minute) {
        return;
    }
    if (now_min < a.minute) {
        // Clock went back (power-up with old RTC contents). Keep every count and put it
        // in the current minute, so it all stays for a full hour from now.
        const uint32_t total = cc_air_used(a);
        memset(a.ms, 0, sizeof(a.ms));
        a.minute = now_min;
        a.ms[slot(now_min)] = total;
        seal(a);
        return;
    }
    if (now_min - a.minute >= CC_AIR_BUCKETS) {
        memset(a.ms, 0, sizeof(a.ms));
    } else {
        for (uint32_t m = a.minute + 1; m <= now_min; ++m) {
            a.ms[slot(m)] = 0;
        }
    }
    a.minute = now_min;
    seal(a);
}

uint32_t cc_air_used(const CcAirLedger &a)
{
    uint32_t total = 0;
    for (size_t i = 0; i < CC_AIR_BUCKETS; ++i) {
        total += a.ms[i];
    }
    return total;
}

void cc_air_add(CcAirLedger &a, uint32_t now_min, uint32_t ms)
{
    cc_air_advance(a, now_min);
    if (cc_air_used(a) + ms <= CC_AIR_TOTAL_MAX) {
        a.ms[slot(now_min)] += ms;
    }
    seal(a);
}

uint32_t cc_air_wait_s(CcAirLedger &a, uint32_t now_s, uint32_t need_ms, uint32_t limit_ms)
{
    if (need_ms > limit_ms) {
        return CC_AIR_WAIT_NEVER;
    }
    const uint32_t now_min = now_s / 60;
    cc_air_advance(a, now_min);
    uint32_t used = cc_air_used(a);
    if (used + need_ms <= limit_ms) {
        return 0;
    }
    // Oldest minute first. The bucket k minutes old leaves the window at minute now_min - k + 61.
    for (uint32_t k = CC_AIR_BUCKETS - 1;; --k) {
        used -= a.ms[slot(now_min + CC_AIR_BUCKETS - k)];
        if (used + need_ms <= limit_ms) {
            const uint32_t leaves_at_s = (now_min + CC_AIR_BUCKETS - k) * 60;
            return leaves_at_s - now_s;
        }
        if (k == 0) {
            break;
        }
    }
    return CC_AIR_WAIT_NEVER;   // Not reached: with every bucket gone, need_ms <= limit_ms fits
}
