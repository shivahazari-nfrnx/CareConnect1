#pragma once

#include <cstddef>
#include <cstdint>

#include "careconnect_packet.h"

/*
 * Airtime ledger: how long this board has transmitted in the last hour.
 *
 * India, G.S.R. 853(E) of 10 December 2021 (865-868 MHz short range devices, licence
 * exempt): a non-specific SRD may use 25 mW e.r.p. at a 1% duty cycle. EN 300 220,
 * which the rules point to, measures duty cycle over one hour, so 1% means at most
 * 36 s on air in any 60 minutes.
 *
 * The ledger keeps one bucket per minute. It holds the current minute and the 60
 * before it, so a frame is forgotten only once it is more than 60 minutes old: the
 * total can be a little high, never low.
 *
 * Plain data with no constructor, so it can live in RTC memory and survive deep sleep
 * and software resets. Check cc_air_valid() after a power-up (RTC memory is random then).
 */

constexpr size_t   CC_AIR_BUCKETS     = 61;
constexpr uint32_t CC_AIR_MAGIC       = 0xA17E0001u;
constexpr uint32_t CC_AIR_TOTAL_MAX   = CC_AIR_BUCKETS * 60000u;   // a full window, ms
constexpr uint32_t CC_AIR_WAIT_NEVER  = 0xFFFFFFFFu;

struct CcAirLedger {
    uint32_t magic;
    uint32_t minute;                     // Minute of the newest bucket
    uint32_t ms[CC_AIR_BUCKETS];         // Time on air per minute; index = minute % CC_AIR_BUCKETS
    uint32_t check;                      // Simple checksum over the fields above
};

/** @brief Which share of the hour a frame may use. */
enum class CcAirClass : uint8_t {
    CALL,       ///< Patient calls and their ACKs, forwards and FWD_ACKs of calls, and a relay's reply to
                ///< the hub clearing a call (CLEAR_ACK): may use the whole limit
    ROUTINE,    ///< Heartbeats, check-ins, button status, the hub's clears: only the routine share
};

/** @brief Class of a frame from its type and kind. */
inline CcAirClass cc_air_class(const CareConnectPacket &p)
{
    switch (p.type) {
    case CC_TYPE_ALERT:
        return CcAirClass::CALL;
    case CC_TYPE_ACK:
    case CC_TYPE_FWD:
    case CC_TYPE_FWD_ACK:
        return cc_is_call_kind(p.alert_kind) ? CcAirClass::CALL : CcAirClass::ROUTINE;
    case CC_TYPE_CLEAR_ACK:
        // Confirms that a handled call left the relay's screen (kind 0: the whole list). There is at
        // most one per CLEAR the hub sends, and those are routine on the hub, so these stay bounded.
        // As routine they were held whenever calls filled the relay's hour, and the hub then kept
        // resending the clear. A button-removal reply stays routine.
        return (p.alert_kind == 0 || cc_is_call_kind(p.alert_kind)) ? CcAirClass::CALL : CcAirClass::ROUTINE;
    default:
        return CcAirClass::ROUTINE;
    }
}

/** @brief Start an empty ledger at this minute. */
void cc_air_reset(CcAirLedger &a, uint32_t now_min);

/** @brief true if the ledger looks like one written by this code (magic, checksum, sane total). */
bool cc_air_valid(const CcAirLedger &a);

/**
 * @brief Move the window to now_min, emptying the minutes that have passed.
 *
 * If the clock went backwards (power-up with old RTC contents), every count is kept
 * and moved to the current minute: it then ages out up to an hour late, which
 * over-counts but never lets a board go over.
 */
void cc_air_advance(CcAirLedger &a, uint32_t now_min);

/** @brief ms on air in the window (call cc_air_advance first). */
uint32_t cc_air_used(const CcAirLedger &a);

/** @brief Count a frame of ms sent at now_min. */
void cc_air_add(CcAirLedger &a, uint32_t now_min, uint32_t ms);

/**
 * @brief Seconds until a frame of need_ms fits under limit_ms, as old minutes leave the window.
 * @return 0 if it fits now; CC_AIR_WAIT_NEVER if need_ms alone is over the limit.
 */
uint32_t cc_air_wait_s(CcAirLedger &a, uint32_t now_s, uint32_t need_ms, uint32_t limit_ms);
