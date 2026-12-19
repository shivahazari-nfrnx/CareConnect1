// Host test for the airtime ledger. Not part of the firmware build.
// From the project folder:
//   g++ -std=c++17 -Wall -Wextra -I components/proto/include components/proto/test_host/test_airtime.cpp components/proto/cc_airtime.cpp -o t && ./t
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cc_airtime.h"

static int s_fail = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); s_fail++; } } while (0)

constexpr uint32_t LIMIT = 36000;   // 1% of an hour

int main()
{
    CcAirLedger a;

    // Fresh ledger is valid and empty
    cc_air_reset(a, 1000);
    CHECK(cc_air_valid(a));
    CHECK(cc_air_used(a) == 0);

    // Random memory (power-up) is not valid
    CcAirLedger junk;
    memset(&junk, 0xA5, sizeof(junk));
    CHECK(!cc_air_valid(junk));
    junk = a;
    junk.ms[3] = 5;            // changed without reseal
    CHECK(!cc_air_valid(junk));

    // Counting: 100 SF9 frames of 206 ms in minute 1000
    for (int i = 0; i < 100; ++i) cc_air_add(a, 1000, 206);
    CHECK(cc_air_used(a) == 20600);
    CHECK(cc_air_valid(a));

    // Still counted 60 minutes later (minute 1060), gone at minute 1061 (more than 60 min old)
    cc_air_advance(a, 1060);
    CHECK(cc_air_used(a) == 20600);
    cc_air_advance(a, 1061);
    CHECK(cc_air_used(a) == 0);

    // Long gap empties everything
    cc_air_reset(a, 0);
    cc_air_add(a, 0, 500);
    cc_air_add(a, 30, 700);
    cc_air_advance(a, 5000);
    CHECK(cc_air_used(a) == 0);

    // Wait time: fill to the limit in minute 10 (s 600..659) and minute 20
    cc_air_reset(a, 10);
    cc_air_add(a, 10, 20000);
    cc_air_add(a, 20, 15900);
    // now = minute 25, second 1530: 35900 used, a 206 ms frame does not fit
    uint32_t w = cc_air_wait_s(a, 1530, 206, LIMIT);
    // Minute 10 leaves at minute 71 = 4260 s -> wait 2730 s
    CHECK(w == 4260 - 1530);
    // A 100 ms frame fits now
    CHECK(cc_air_wait_s(a, 1530, 100, LIMIT) == 0);
    // Need over the limit
    CHECK(cc_air_wait_s(a, 1530, 40000, LIMIT) == CC_AIR_WAIT_NEVER);

    // Everything in the current minute: it leaves 61 minutes on
    cc_air_reset(a, 100);
    cc_air_add(a, 100, 36000);
    w = cc_air_wait_s(a, 100 * 60 + 15, 206, LIMIT);
    CHECK(w == 161 * 60 - (100 * 60 + 15));

    // Clock went back: counts are kept and stay a full hour from the new time
    cc_air_reset(a, 500);
    cc_air_add(a, 480 + 20, 9000);
    cc_air_add(a, 500, 1000);
    cc_air_advance(a, 3);                // power-up: clock near zero again
    CHECK(cc_air_valid(a));
    CHECK(cc_air_used(a) == 10000);
    cc_air_advance(a, 63);
    CHECK(cc_air_used(a) == 10000);
    cc_air_advance(a, 64);
    CHECK(cc_air_used(a) == 0);

    // Simulated hour of a relay during a hub outage (old behaviour vs new):
    // old: forward retry + heartbeat every 30 s at SF9 -> 240 frames
    cc_air_reset(a, 0);
    for (int s = 0; s < 3600; s += 30) { cc_air_add(a, s / 60, 206); cc_air_add(a, s / 60, 206); }
    printf("Outage hour, old behaviour: %u ms (%.0f%% of the 1%% limit)\n", cc_air_used(a), cc_air_used(a) / 360.0);
    CHECK(cc_air_used(a) > LIMIT);
    // new: no heartbeats while retries run
    cc_air_reset(a, 0);
    for (int s = 0; s < 3600; s += 30) { cc_air_add(a, s / 60, 206); }
    printf("Outage hour, new behaviour: %u ms (%.0f%% of the 1%% limit)\n", cc_air_used(a), cc_air_used(a) / 360.0);
    CHECK(cc_air_used(a) < LIMIT);

    // Class of frames
    CareConnectPacket p = {};
    p.type = CC_TYPE_ALERT; p.alert_kind = CC_ALERT_FOOD;
    CHECK(cc_air_class(p) == CcAirClass::CALL);
    p.type = CC_TYPE_FWD; p.alert_kind = CC_ALERT_EMERGENCY;
    CHECK(cc_air_class(p) == CcAirClass::CALL);
    p.alert_kind = CC_BTN_MISSING;
    CHECK(cc_air_class(p) == CcAirClass::ROUTINE);
    p.type = CC_TYPE_HEARTBEAT; p.alert_kind = 0;
    CHECK(cc_air_class(p) == CcAirClass::ROUTINE);
    p.type = CC_TYPE_CLEAR; p.alert_kind = CC_ALERT_NURSE;
    CHECK(cc_air_class(p) == CcAirClass::ROUTINE);
    p.type = CC_TYPE_CHECKIN;
    CHECK(cc_air_class(p) == CcAirClass::ROUTINE);
    p.type = CC_TYPE_CLEAR_ACK; p.alert_kind = CC_ALERT_NURSE;      // relay: "call cleared"
    CHECK(cc_air_class(p) == CcAirClass::CALL);
    p.alert_kind = 0;                                               // whole list cleared
    CHECK(cc_air_class(p) == CcAirClass::CALL);
    p.alert_kind = CC_BTN_MISSING;                                  // button removed
    CHECK(cc_air_class(p) == CcAirClass::ROUTINE);

    printf(s_fail ? "%d FAILED\n" : "All airtime tests passed\n", s_fail);
    return s_fail ? 1 : 0;
}
