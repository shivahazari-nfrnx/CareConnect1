#pragma once

#include <cmath>
#include <cstdint>

/*
 * Random automatic test calls (TEST ONLY, CONFIG_CC_PATIENT_AUTOTEST_RANDOM).
 *
 * Instead of one call every N seconds, the button behaves like a real ward at night:
 *   QUIET  - a single call, then a random wait (average = the -AutoTest seconds)
 *   BURST  - sometimes a storm: 3..30 calls a few seconds apart (half the storms hammer one key,
 *            like a patient pressing again and again; the rest are mixed keys)
 *   LULL   - sometimes a long silence (20-40 min) with barely one call
 *   CAPPED - at most N calls in any 60 minutes (rolling, like the airtime ledger), so the hub stays
 *            inside its 1 % airtime. When the cap is reached the burst ends and the button waits
 *            until old calls age out. If that wait is longer than max_gap_s it wakes earlier with
 *            a check-in only, so the relay never reports it missing (NO SIGNAL after 50 min).
 *
 * Plain data and inline functions with no ESP-IDF calls, so the state can live in RTC memory and
 * the logic can be tested on a PC (rnd = esp_random on the board).
 */

enum : uint8_t {
    AT_PHASE_QUIET  = 0,
    AT_PHASE_BURST  = 1,
    AT_PHASE_LULL   = 2,
    AT_PHASE_CAPPED = 3,
};

inline const char *at_phase_name(uint8_t p)
{
    switch (p) {
    case AT_PHASE_BURST:  return "BURST";
    case AT_PHASE_LULL:   return "LULL";
    case AT_PHASE_CAPPED: return "CAPPED";
    default:              return "QUIET";
    }
}

struct AtRandomCfg {
    uint32_t mean_quiet_s;     // average wait after a single call
    uint32_t min_quiet_s;      // shortest single-call wait
    uint32_t burst_pct;        // % chance that a burst starts after a single call
    uint32_t burst_min;        // calls in a burst: burst_min..burst_max
    uint32_t burst_max;
    uint32_t burst_gap_max_s;  // wait between burst calls: 1..this seconds
    uint32_t lull_pct;         // % chance of a long silence instead of a normal wait
    uint32_t lull_min_s;
    uint32_t lull_max_s;
    uint32_t max_gap_s;        // never sleep longer than this (relay: NO SIGNAL after 50 min)
    uint32_t max_per_hour;     // hard cap on test calls in one hour
};

// Rolling window: the current minute and the 60 before it, so a call is forgotten only once it is
// more than 60 minutes old (same as the airtime ledger: can count a little high, never low)
constexpr uint32_t AT_HOUR_MIN = 61;

struct AtRandomState {
    uint32_t newest_min;       // minute (system time / 60) of the newest bucket
    uint8_t  per_min[AT_HOUR_MIN];  // test calls per minute; index = minute % AT_HOUR_MIN
    uint16_t burst_left;       // burst calls still to come after the next one
    uint8_t  burst_key;        // key this burst hammers (0 = a random key each press)
    uint8_t  phase;            // phase of the wait that ends with the next wake
    uint8_t  checkin_next;     // 1: the next wake is a check-in, not a call (hour cap)
    uint8_t  window_valid;
    uint32_t bursts;           // statistics since power-on
    uint32_t lulls;
    uint32_t capped;
};

using AtRnd = uint32_t (*)();

inline uint32_t at_uniform(AtRnd rnd, uint32_t lo, uint32_t hi)
{
    if (hi <= lo) return lo;
    return lo + rnd() % (hi - lo + 1);
}

/** Move the rolling window to now, emptying minutes that left it (all of them if the clock jumped back). */
inline void at_window(AtRandomState &s, uint32_t now_s)
{
    const uint32_t now_min = now_s / 60;
    if (!s.window_valid || now_min < s.newest_min || now_min - s.newest_min >= AT_HOUR_MIN) {
        for (uint8_t &c : s.per_min) c = 0;
    } else {
        for (uint32_t m = s.newest_min + 1; m <= now_min; ++m) s.per_min[m % AT_HOUR_MIN] = 0;
    }
    s.newest_min   = now_min;
    s.window_valid = 1;
}

/** Test calls in the window (call at_window first). */
inline uint32_t at_hour_calls(const AtRandomState &s)
{
    uint32_t n = 0;
    for (const uint8_t c : s.per_min) n += c;
    return n;
}

/** Count one test call made now. */
inline void at_count_call(AtRandomState &s, uint32_t now_s)
{
    at_window(s, now_s);
    uint8_t &c = s.per_min[s.newest_min % AT_HOUR_MIN];
    if (c < 0xFF) c++;
}

/** Seconds from now until the window holds fewer than max calls again. */
inline uint32_t at_wait_below_cap(const AtRandomState &s, uint32_t now_s, uint32_t max)
{
    uint32_t used = at_hour_calls(s);
    // Oldest minute first: minute m stops counting when minute m + AT_HOUR_MIN starts
    for (uint32_t i = 0; i < AT_HOUR_MIN; ++i) {
        if (s.newest_min + i < AT_HOUR_MIN - 1) continue;   // before power-on (clock starts at 0)
        const uint32_t m = s.newest_min + i - (AT_HOUR_MIN - 1);
        used -= s.per_min[m % AT_HOUR_MIN];
        if (used < max) {
            const uint32_t free_at = (m + AT_HOUR_MIN) * 60;
            return free_at > now_s ? free_at - now_s : 1;
        }
    }
    return 60;
}

/** Key for this wake's call: the hammered key during a one-key burst, otherwise random. */
inline uint8_t at_pick_key(const AtRandomState &s, uint8_t first, uint8_t last, AtRnd rnd)
{
    if (s.phase == AT_PHASE_BURST && s.burst_key >= first && s.burst_key <= last) return s.burst_key;
    return static_cast<uint8_t>(at_uniform(rnd, first, last));
}

/**
 * Seconds to sleep before the next wake. Call once per wake, after the call (or check-in) is done.
 * Sets s.phase (what the coming wait is) and s.checkin_next.
 */
inline uint32_t at_next_gap_s(AtRandomState &s, const AtRandomCfg &c, uint32_t now_s, uint8_t first,
                              uint8_t last, AtRnd rnd)
{
    at_window(s, now_s);
    s.checkin_next = 0;
    uint32_t gap;

    if (at_hour_calls(s) >= c.max_per_hour) {
        // Cap reached: no more calls until enough of the last hour's calls age out
        if (s.phase != AT_PHASE_CAPPED) s.capped++;
        s.burst_left = 0;
        s.phase      = AT_PHASE_CAPPED;
        gap = at_wait_below_cap(s, now_s, c.max_per_hour) + at_uniform(rnd, 1, 30);
        if (gap > c.max_gap_s) {
            gap = c.max_gap_s;
            s.checkin_next = 1;     // wake early just to check in
        }
        return gap;
    }

    if (s.phase == AT_PHASE_BURST && s.burst_left > 0) {
        // Next call of the running burst
        s.burst_left--;
        gap = at_uniform(rnd, 1, c.burst_gap_max_s);
    } else if (rnd() % 100 < c.burst_pct) {
        // A storm starts: the next wake is its first call
        const uint32_t n = at_uniform(rnd, c.burst_min, c.burst_max);
        s.burst_left = static_cast<uint16_t>(n - 1);
        s.burst_key  = (rnd() & 1) ? static_cast<uint8_t>(at_uniform(rnd, first, last)) : 0;
        s.phase      = AT_PHASE_BURST;
        s.bursts++;
        gap = at_uniform(rnd, 1, c.burst_gap_max_s);
    } else if (rnd() % 100 < c.lull_pct) {
        // Long silence
        s.phase = AT_PHASE_LULL;
        s.lulls++;
        gap = at_uniform(rnd, c.lull_min_s, c.lull_max_s);
    } else {
        // Normal single call: random wait, average mean_quiet_s (exponential, like real calls)
        s.phase = AT_PHASE_QUIET;
        const double u = (static_cast<double>(rnd()) + 1.0) / 4294967297.0;   // (0, 1]
        const double g = -static_cast<double>(c.mean_quiet_s) * std::log(u);
        gap = g < c.min_quiet_s ? c.min_quiet_s : (g > c.max_gap_s ? c.max_gap_s : static_cast<uint32_t>(g));
    }

    if (gap < 1) gap = 1;
    if (gap > c.max_gap_s) gap = c.max_gap_s;
    return gap;
}
