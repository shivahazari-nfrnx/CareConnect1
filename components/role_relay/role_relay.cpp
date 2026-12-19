#include "role_relay.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cinttypes>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "driver/gpio.h"
#include "sdkconfig.h"

#include "careconnect_packet.h"
#include "display.h"
#include "duplicate_filter.h"
#include "radio_hal.h"
#include "relay_store.h"

/*
 * Floor relay, LoRa only.
 *
 *   patient --ALERT--> relay --ACK--> patient        (relay stores the call, then ACKs)
 *   relay --FWD--> hub --FWD_ACK--> relay           (hub stores the call, then ACKs; relay drops it from its queue)
 *   relay --HEARTBEAT--> hub --HB_ACK--> relay      (every CC_RELAY_HEARTBEAT_MS; reply only when wanted)
 *   hub --CLEAR--> relay --CLEAR_ACK--> hub         (call handled on the dashboard, remove it from the OLED)
 *   hub --LABEL--> relay --LABEL_ACK--> hub         (staff changed what a key means, Update 11)
 *   patient --ALERT/CHECKIN (old label version)--> relay --ACK + 6 LABEL--> patient
 *
 * Patients and the relay use the floor SF (SF7). The hub link uses CC_LORA_HUB_SF
 * (SF9 by default) for range: the relay switches to it for each upstream message
 * and its reply window, then back. While on the hub link it cannot hear its floor;
 * patient retries cover that gap. Because the hub cannot reach the relay at other
 * times, the relay stays listening after a check-in when it has calls on its
 * screen, and the hub sends any pending CLEARs then ("poll" mode).
 *
 * The relay asks for an HB_ACK only when it has heard nothing from the hub for
 * CC_RELAY_HUB_CHECK_S: a confirmed forward or a CLEAR already proves the hub is alive.
 *
 * The relay never blocks while it waits for the hub: it keeps listening on the
 * floor channel, so patients are only missed while the relay itself transmits.
 * Calls wait in the forward queue until the hub confirms them, with fast retries
 * first and then slow retries forever. The OLED list works with or without the hub.
 *
 * The forward queue and the OLED list are saved to flash (NVS) after every change,
 * and always before a patient or child relay is ACKed, so a power cut or reboot
 * loses no ACKed call. On start-up the relay restores both and retries the calls.
 *
 * Buttons check in every few minutes (CHECKIN, ACKed like a call). The relay keeps a
 * table of the buttons it hears and reports changes to the hub as FWD frames with a
 * button status kind: first heard / back (BTN OK), silent for CC_RELAY_BUTTON_MISSING_MIN
 * (NO SIGNAL), low battery (LOW BATT). Calls always go ahead of these reports.
 *
 * Airtime: the radio keeps to an hourly limit (1 % by default, CC_RADIO_AIRTIME_*).
 * Routine frames (heartbeats, check-in ACKs, status reports, CLEAR_ACKs) stop at their
 * share of it, so calls always have room. A forward that would go over waits in the
 * queue until it fits. While the hub is lost and calls are queued, no heartbeats are
 * sent: the forward retries already find out when the hub is back.
 *
 * A confirmed forward counts as a check-in: the Pi marks the relay alive when it stores
 * the call, so the next heartbeat moves back a full interval. In poll mode with calls on
 * the screen, the forward carries CC_FLAG_LISTEN and the relay keeps listening after the
 * FWD_ACK, so the hub can send its clears then instead of after a heartbeat. On a busy
 * floor this replaces most heartbeats, which leaves the routine airtime to clears.
 *
 * Key labels (Update 11): the Pi keeps one label set per floor (what keys 1..6 mean, with a
 * version number) and sends it as six LABEL frames in the same listen windows as clears.
 * The relay collects the six frames of one version and only then switches to it and saves it
 * to flash, so its screen and its buttons never mix two versions. Every LABEL_ACK reports the
 * version the relay now uses; the Pi sends the whole set again if that is still the old one.
 * A button reports its version in every call and check-in; when it is not the relay's, the
 * relay's ACK says "6 labels follow" and the six frames go straight after it, on the floor SF.
 * Relays behind another relay (one hop) do not get labels yet: they keep the factory names.
 */

static const char *TAG = "role_relay";

constexpr uint32_t    RELAY_TASK_STACK = 6144;   // Room for NVS writes
constexpr UBaseType_t RELAY_TASK_PRIO  = 5;

constexpr uint16_t RELAY_ID    = CONFIG_CC_RELAY_ID;
constexpr uint16_t UPSTREAM_ID = CONFIG_CC_RELAY_UPSTREAM_ID;
constexpr bool     UPSTREAM_IS_HUB = (UPSTREAM_ID == CC_HUB_ID);

// Main loop receive poll. Short, so ACK timeouts and retries are checked often.
constexpr int RX_POLL_MS = 20;

// OLED refresh period for the uptime / "seconds ago" fields
constexpr int64_t DISPLAY_REFRESH_US = 1000000LL;

// How long a new request fills the screen before switching to the request list
constexpr int64_t ALERT_POPUP_US = 5000000LL;

// Upstream reply window after our frame has left the antenna. Covers the hub's
// serial hop to the Pi, the SQLite commit (an SD card can stall for a few hundred ms),
// and the reply frame itself. A late reply is not lost: it still clears the queue.
constexpr int64_t UPSTREAM_ACK_MARGIN_US = 700000LL;

// Forward retries: FAST_TRIES quick attempts, then slow retries that never stop
constexpr int      FAST_TRIES             = 4;
constexpr uint32_t FAST_BACKOFF_MIN_MS    = 50;
constexpr uint32_t FAST_BACKOFF_SPAN_MS   = 200;
// Slow retries get slower the longer the upstream has been silent. Each try is a 206 ms frame at
// SF9: every 30 s for an hour would be 25 s, 69 % of the relay's airtime, leaving little for the
// calls waiting when the hub comes back. This schedule needs about 6 s an hour in a long outage;
// the cost is that the first call can take up to 2 minutes to go through once the hub is back.
struct SlowStep { int64_t until_us; int64_t every_us; };
constexpr SlowStep SLOW_STEPS[] = {
    {   60000000LL,   5000000LL },  // first minute of silence: every 5 s
    {  300000000LL,  30000000LL },  // up to 5 min: every 30 s
    {  900000000LL,  60000000LL },  // up to 15 min: every 60 s
};
constexpr int64_t  SLOW_RETRY_LONG_US     = 120000000LL;  // after that: every 2 min
constexpr int64_t  REPORT_SLOW_RETRY_US   = 300000000LL;  // unconfirmed button status reports: every 5 min
constexpr uint32_t BUSY_BACKOFF_MIN_MS    = 20;           // channel busy before a forward
constexpr uint32_t BUSY_BACKOFF_SPAN_MS   = 60;

// Heartbeats
constexpr int64_t  HB_LOST_INTERVAL_US    = 30000000LL;   // check-in rate while the hub is lost
constexpr int64_t  HUB_CHECK_US           = static_cast<int64_t>(CONFIG_CC_RELAY_HUB_CHECK_S) * 1000000LL;
constexpr uint32_t HB_JITTER_MAX_MS       = 5000;
constexpr int      HB_MISSES_FOR_LOST     = 2;

// Gap before each LABEL frame after a patient ACK, so the button is listening again
constexpr uint32_t LABEL_GAP_MS = 20;

// Buzzer patterns
constexpr uint32_t BEEP_CALL_MS      = 400;
constexpr uint32_t BEEP_EMERGENCY_MS = 1200;
constexpr uint32_t BEEP_LOST_MS      = 1000;

// ---------------------------------------------------------------------------
// Request list shown on the OLED (newest first, rows 1..6)
// ---------------------------------------------------------------------------
constexpr size_t REQUEST_LIST_SIZE = 6;

struct RequestEntry {
    uint16_t src;
    uint8_t  kind;
    uint8_t  count;     // Repeat presses of the same kind from the same patient
    int64_t  last_us;
};
static RequestEntry s_requests[REQUEST_LIST_SIZE];
static size_t       s_request_count = 0;

// Queue or OLED list changed since the last save to flash
static bool s_store_dirty = false;
[[maybe_unused]] static bool s_store_ok = false;     // Flash storage usable

struct RelayStats {
    uint32_t alerts_rx;     // All alert frames heard, including duplicates
    uint32_t forwarded;     // Calls the upstream confirmed
    uint32_t fwd_tx;        // Forward transmissions, including retries
    uint32_t duplicates;
    uint32_t queue_full;
    uint32_t merged;        // Flood guard: repeats ACKed but not queued again
    bool     has_last;
    uint8_t  last_kind;
    uint16_t last_src;
    uint16_t last_msg_no;
    int16_t  last_rssi;
    int64_t  last_us;
};
static RelayStats s_stats = {};

static void test_note_confirmed(uint16_t origin);

// ---------------------------------------------------------------------------
// Key labels (Update 11)
// ---------------------------------------------------------------------------
static CcLabelSet s_labels;             // In use: screen, buzzer and what buttons are sent
static CcLabelSet s_label_stage;        // Being received from the hub
static uint8_t    s_label_stage_mask = 0;   // Bit k-1: key k of s_label_stage.version received
static uint32_t   s_labels_sent = 0;    // LABEL frames sent to buttons

/** Name of a call kind as this floor's staff set it, for the screen and the log. */
static const char *kind_name(uint8_t kind)
{
    static char bufs[2][CC_LABEL_TEXT_LEN + 1];
    static int  next = 0;
    if (kind < 1 || kind > CC_KEYS) {
        return cc_alert_kind_name(kind);
    }
    next ^= 1;
    return cc_label_text(s_labels.keys[kind - 1], kind, bufs[next]);
}

static bool kind_is_urgent(uint8_t kind)
{
    if (kind == CC_ALERT_EMERGENCY) {
        return true;    // Key 1 always is, whatever was received
    }
    return kind >= 1 && kind <= CC_KEYS && (s_labels.keys[kind - 1].flags & CC_LABEL_URGENT);
}

// ---------------------------------------------------------------------------
// Forward queue (RAM, saved to flash after every change: see store_flush())
// ---------------------------------------------------------------------------
constexpr size_t FWD_QUEUE_LEN = 32;

struct FwdItem {
    CareConnectPacket pkt;     // Ready-to-send FWD frame
    uint16_t tries;            // Transmissions so far
    int64_t  first_us;         // When the relay accepted the call
    int64_t  next_us;          // Earliest time for the next transmission
};
static FwdItem s_q[FWD_QUEUE_LEN];
static size_t  s_qlen = 0;

// One upstream exchange at a time: a forward or a heartbeat waiting for its reply
enum class Wait : uint8_t { NONE, FWD, HB, LISTEN };   // LISTEN: for clears after a FWD_ACK
static Wait    s_wait = Wait::NONE;
static int64_t s_wait_deadline_us = 0;
static bool    s_wait_reply_wanted = false;  // HB wait: an unanswered window counts as a miss
static bool    s_wait_heard = false;         // HB wait: the hub said something during the window
static bool    s_fwd_listen = false;         // FWD wait: the forward in flight asked the hub for clears
static uint32_t s_hb_skipped = 0;            // Confirmed forwards counted as check-ins since the last heartbeat

enum class Upstream : uint8_t { UNKNOWN, OK, LOST };
static Upstream s_up = Upstream::UNKNOWN;
static int      s_hb_misses = 0;
static uint16_t s_hb_seq = 0;
static int64_t  s_next_hb_us = 0;
static int64_t  s_up_last_ok_us = 0;

static uint32_t s_home_freq_hz = 0;
static uint32_t s_up_freq_hz = 0;
static uint8_t  s_home_sf = CONFIG_CC_LORA_SF;
static uint8_t  s_up_sf = CONFIG_CC_LORA_SF;
static bool     s_hop = false;          // Upstream on another channel (one-hop relay)
static bool     s_poll = false;         // Upstream on another channel or SF: the hub reaches us only after check-ins
static uint32_t s_up_toa_ms = 0;        // Time on air of one frame on the upstream link
static bool     s_air_holding = false;  // The queue head is waiting for airtime (logged once)
static const char *airtime_text(char *buf, size_t len);

#if CONFIG_CC_RELAY_BUZZER_GPIO >= 0
static bool     s_beep_gpio_on = false;
static int64_t  s_beep_off_us = 0;
#endif

static uint32_t rand_range(uint32_t min_ms, uint32_t span_ms)
{
    return min_ms + (esp_random() % span_ms);
}

static int64_t ack_window_us(void)
{
    return UPSTREAM_ACK_MARGIN_US + static_cast<int64_t>(radio_time_on_air_ms()) * 1000LL;
}

static const char *upstream_label(void)
{
    return UPSTREAM_IS_HUB ? "HUB" : "UP";
}

static const char *upstream_state_text(void)
{
    switch (s_up) {
        case Upstream::OK:   return "OK";
        case Upstream::LOST: return "LOST";
        default:             return "..";
    }
}

// ---------------------------------------------------------------------------
// Buzzer
// ---------------------------------------------------------------------------
static void buzzer_init(void)
{
#if CONFIG_CC_RELAY_BUZZER_GPIO >= 0
    const gpio_num_t pin = static_cast<gpio_num_t>(CONFIG_CC_RELAY_BUZZER_GPIO);
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, 0);
#endif
}

static void buzzer_beep(uint32_t ms)
{
#if CONFIG_CC_RELAY_BUZZER_GPIO >= 0
    gpio_set_level(static_cast<gpio_num_t>(CONFIG_CC_RELAY_BUZZER_GPIO), 1);
    s_beep_gpio_on = true;
    s_beep_off_us = esp_timer_get_time() + static_cast<int64_t>(ms) * 1000LL;
#else
    (void)ms;
#endif
}

static void buzzer_tick(int64_t now_us)
{
#if CONFIG_CC_RELAY_BUZZER_GPIO >= 0
    if (s_beep_gpio_on && now_us >= s_beep_off_us) {
        gpio_set_level(static_cast<gpio_num_t>(CONFIG_CC_RELAY_BUZZER_GPIO), 0);
        s_beep_gpio_on = false;
    }
#else
    (void)now_us;
#endif
}

// ---------------------------------------------------------------------------
// Request list
// ---------------------------------------------------------------------------

/**
 * @brief Record a new request at the top of the list.
 *
 * A repeat of the same kind from the same patient moves that row to the top and
 * bumps its count instead of adding a row. When the list is full, the oldest row drops off.
 */
static void request_list_add(uint16_t src, uint8_t kind, int64_t now_us)
{
    RequestEntry entry = { src, kind, 1, now_us };

    size_t i = 0;
    for (; i < s_request_count; ++i) {
        if (s_requests[i].src == src && s_requests[i].kind == kind) {
            entry.count = (s_requests[i].count < 99) ? s_requests[i].count + 1 : 99;
            break;
        }
    }
    if (i == s_request_count) {
        if (s_request_count < REQUEST_LIST_SIZE) {
            s_request_count++;
        }
        i = s_request_count - 1;  // Slot to vacate: the new tail, or the oldest row when full
    }

    memmove(&s_requests[1], &s_requests[0], i * sizeof(RequestEntry));
    s_requests[0] = entry;
    s_store_dirty = true;
}

/**
 * @brief Remove a request the hub marked as handled.
 */
static bool request_list_remove(uint16_t src, uint8_t kind)
{
    for (size_t i = 0; i < s_request_count; ++i) {
        if (s_requests[i].src == src && s_requests[i].kind == kind) {
            memmove(&s_requests[i], &s_requests[i + 1], (s_request_count - i - 1) * sizeof(RequestEntry));
            s_request_count--;
            s_store_dirty = true;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// OLED
// ---------------------------------------------------------------------------

// Compact age for list rows: "12s", "5m", "3h", "2d"
static void format_age(char *buf, size_t len, int64_t age_us)
{
    const uint32_t s = static_cast<uint32_t>(age_us / 1000000LL);
    if (s < 60) {
        snprintf(buf, len, "%" PRIu32 "s", s);
    } else if (s < 3600) {
        snprintf(buf, len, "%" PRIu32 "m", s / 60);
    } else if (s < 86400) {
        snprintf(buf, len, "%" PRIu32 "h", s / 3600);
    } else {
        snprintf(buf, len, "%" PRIu32 "d", s / 86400);
    }
}

static void draw_status_footer(void)
{
    if (s_up == Upstream::LOST) {
        display_print_inverted(7, "Q%u %s LOST RX %" PRIu32, static_cast<unsigned>(s_qlen),
                               upstream_label(), s_stats.alerts_rx);
    } else {
        display_print(7, "Q%u %s %s RX %" PRIu32, static_cast<unsigned>(s_qlen),
                      upstream_label(), upstream_state_text(), s_stats.alerts_rx);
    }
}

static void draw_alert_popup(void)
{
    display_header("  ** NEW REQUEST **");
    const char *name = kind_name(s_stats.last_kind);
    if (strlen(name) <= 8) {
        display_print_big(2, "%s", name);
        if (s_stats.last_kind >= 1 && s_stats.last_kind <= CC_KEYS) {
            display_icon(2, 0, s_labels.keys[s_stats.last_kind - 1].icon, true);
        }
    } else {
        display_print(2, "%s", name);   // 9..12 characters: too wide for the big font
    }
    display_print(5, "From %04X  %d dBm", s_stats.last_src, s_stats.last_rssi);
    display_print(6, "Msg #%u", s_stats.last_msg_no);
    draw_status_footer();
}

static size_t button_problems(void);

static void draw_request_list(int64_t now_us)
{
    const size_t problems = button_problems();
    if (problems > 0) {
        display_header("%04X CALLS (%u) BTN!%u", RELAY_ID, static_cast<unsigned>(s_request_count),
                       static_cast<unsigned>(problems));
    } else {
        display_header("%04X REQUESTS (%u)", RELAY_ID, static_cast<unsigned>(s_request_count));
    }

    for (size_t i = 0; i < s_request_count; ++i) {
        const RequestEntry &r = s_requests[i];
        char count[5] = "";
        char age[8];
        if (r.count > 1) {
            snprintf(count, sizeof(count), "x%u", r.count);
        }
        format_age(age, sizeof(age), now_us - r.last_us);

        const uint8_t row = static_cast<uint8_t>(i + 1);
        if (kind_is_urgent(r.kind)) {
            display_print_inverted(row, "%-9.9s %04X%3s%4s", kind_name(r.kind), r.src, count, age);
        } else {
            display_print(row, "%-9.9s %04X%3s%4s", kind_name(r.kind), r.src, count, age);
        }
    }
    draw_status_footer();
}

static void draw_button_problems(int64_t now_us);
static size_t button_count(void);

static void draw_idle(int64_t now_us)
{
    if (button_problems() > 0) {
        draw_button_problems(now_us);
        return;
    }
    const uint32_t up_s = static_cast<uint32_t>(now_us / 1000000LL);
    display_header("RELAY %04X %.2f SF%d", RELAY_ID,
                   static_cast<double>(s_home_freq_hz) / 1e6, CONFIG_CC_LORA_SF);
    display_print(1, "Up %02" PRIu32 ":%02" PRIu32 ":%02" PRIu32 "  to %04X",
                  up_s / 3600, (up_s / 60) % 60, up_s % 60, UPSTREAM_ID);
    display_print_big(3, s_up == Upstream::LOST ? "HUB LOST" : "LISTENING");
    char air[16];
    airtime_text(air, sizeof(air));
    uint32_t air_used = 0, air_limit = 0;
    radio_airtime_stats(&air_used, &air_limit, nullptr);
#if CONFIG_CC_RADIO_AIRTIME_LIMIT
    const bool routine_stopped = air_used * 100u >= air_limit * static_cast<uint32_t>(CONFIG_CC_RADIO_AIRTIME_ROUTINE_PCT);
#else
    const bool routine_stopped = false;
#endif
    if (routine_stopped) {
        display_print_inverted(6, "Btn %u AIR LIMIT %s", static_cast<unsigned>(button_count()), air);
    } else {
        display_print(6, "Buttons %u   Air %s", static_cast<unsigned>(button_count()), air);
    }
    draw_status_footer();
}

static void relay_display_update(int64_t now_us)
{
    display_clear();
    if (s_stats.has_last && (now_us - s_stats.last_us) < ALERT_POPUP_US) {
        draw_alert_popup();
    } else if (s_request_count > 0) {
        draw_request_list(now_us);
    } else {
        draw_idle(now_us);
    }
    display_flush();
}

// ---------------------------------------------------------------------------
// Upstream link state
// ---------------------------------------------------------------------------
static void upstream_ok(int64_t now_us)
{
    if (s_up != Upstream::OK) {
        ESP_LOGI(TAG, "%s link OK (0x%04X)", upstream_label(), UPSTREAM_ID);
    }
    s_up = Upstream::OK;
    s_hb_misses = 0;
    s_up_last_ok_us = now_us;
    s_wait_heard = true;
}

static void upstream_lost(const char *why)
{
    if (s_up != Upstream::LOST) {
        ESP_LOGW(TAG, "%s link LOST (0x%04X): %s. Calls stay queued and on screen.", upstream_label(),
                 UPSTREAM_ID, why);
        buzzer_beep(BEEP_LOST_MS);
    }
    s_up = Upstream::LOST;
}

// ---------------------------------------------------------------------------
// Forward queue
// ---------------------------------------------------------------------------

/**
 * @brief Add a call to the forward queue. Emergencies go ahead of other waiting calls,
 * but never ahead of an item that is already being transmitted.
 */
static bool fwdq_evict_report_for_call(void);

static bool fwdq_push(const CareConnectPacket &fwd, int64_t now_us)
{
    if (s_qlen >= FWD_QUEUE_LEN) {
        // A full queue never turns a call away while it holds button status reports: the
        // newest report gives way (its button reports again later), the call takes its place.
        if (!cc_is_call_kind(fwd.alert_kind) || !fwdq_evict_report_for_call()) {
            return false;
        }
    }
    size_t pos = s_qlen;
    // Only the frame whose reply we are waiting for right now is fixed in place. A status
    // report that was sent before but is waiting for its next retry no longer holds calls up
    // (19 Dec overnight test: calls waited up to 10.5 min behind unconfirmed LOW BATT reports).
    const size_t first_movable = (s_qlen > 0 && s_wait == Wait::FWD) ? 1 : 0;
    if (fwd.alert_kind == CC_ALERT_EMERGENCY) {
        pos = first_movable;
        while (pos < s_qlen && s_q[pos].pkt.alert_kind == CC_ALERT_EMERGENCY) {
            pos++;
        }
    } else if (cc_is_call_kind(fwd.alert_kind)) {
        // Calls go ahead of waiting button status reports
        while (pos > first_movable && cc_is_button_status_kind(s_q[pos - 1].pkt.alert_kind)) {
            pos--;
        }
    }
    memmove(&s_q[pos + 1], &s_q[pos], (s_qlen - pos) * sizeof(FwdItem));
    s_q[pos] = { fwd, 0, now_us, now_us };
    s_qlen++;
    s_store_dirty = true;
    return true;
}

/**
 * @brief Move the first waiting call to the front of the queue when a button status report
 *        is there. Nothing may be in flight (s_wait == NONE).
 * @return true if a call was moved.
 */
static bool fwdq_promote_call(void)
{
    if (s_qlen < 2 || s_wait != Wait::NONE || cc_is_call_kind(s_q[0].pkt.alert_kind)) {
        return false;
    }
    for (size_t i = 1; i < s_qlen; ++i) {
        if (cc_is_call_kind(s_q[i].pkt.alert_kind)) {
            const FwdItem call = s_q[i];
            memmove(&s_q[1], &s_q[0], i * sizeof(FwdItem));
            s_q[0] = call;
            s_store_dirty = true;
            ESP_LOGI(TAG, "[0x%04X] #%u %s goes ahead of button reports", call.pkt.source_id, call.pkt.msg_no,
                     kind_name(call.pkt.alert_kind));
            return true;
        }
    }
    return false;
}

static void fwdq_remove(size_t idx)
{
    memmove(&s_q[idx], &s_q[idx + 1], (s_qlen - idx - 1) * sizeof(FwdItem));
    s_qlen--;
    s_store_dirty = true;
}

// ---------------------------------------------------------------------------
// Buttons this relay looks after (check-ins, missing, low battery)
// ---------------------------------------------------------------------------
constexpr size_t   BUTTON_TABLE_LEN    = 48;
constexpr int64_t  BUTTON_MISSING_US   = static_cast<int64_t>(CONFIG_CC_RELAY_BUTTON_MISSING_MIN) * 60000000LL;
constexpr uint16_t BATT_REPORT_STEP_MV = 100;     // Report a battery change of this much to the hub
constexpr int64_t  BUTTON_TICK_US      = 1000000LL;
// A Li-ion cell that still runs the board reads between these. Below: no cell, or the battery
// switch is off and the board runs on USB (the ADC floats: 1.3-2.8 V on 19 Dec). Above: the ADC
// sees the USB charger. Either way the battery level means nothing, so it is not reported.
constexpr uint16_t BATT_NO_CELL_MV     = 2800;
constexpr uint16_t BATT_EXT_POWER_MV   = 4250;
// Battery news (a 100 mV change, or OK <-> LOW BATT) at most this often per button. NO SIGNAL,
// a button coming back and a STUCK KEY are reported at once.
constexpr int64_t  BATT_REPORT_EVERY_US = 3600LL * 1000000LL;
// Flood guard: a button repeating the same key this many times within FLOOD_WINDOW_US while an
// identical call is still in the queue gets ACKed, but the repeat is not queued again.
constexpr uint8_t  FLOOD_CALLS          = 6;
constexpr int64_t  FLOOD_WINDOW_US      = 60LL * 1000000LL;
// No button may hold more than this many places in the forward queue with copies of one key.
constexpr size_t   QUEUE_PER_KEY_MAX    = 4;

struct Button {
    uint16_t id;
    uint16_t batt_mv;           // Last heard (0 = not measured)
    uint16_t reported_batt_mv;  // In the last report the hub confirmed queueing
    int16_t  rssi;
    int64_t  last_us;           // Last check-in or call heard
    uint8_t  want;              // Status the hub should have: 0 (not heard since restart), CC_BTN_*
    uint8_t  reported;          // Status last queued for the hub: 0 = none yet
    bool     low;               // Last check-in said low battery (kept while it is silent or calls)
    bool     no_cell;           // Battery reading outside a cell's range: on USB or no battery
    int64_t  batt_report_us;    // When battery news was last queued (0 = never)
    int64_t  flood_start_us;    // Flood guard: start of the current window
    uint8_t  flood_calls;       // Flood guard: calls in that window
    uint8_t  flood_kind;        // Flood guard: the key those calls were for
    uint8_t  stuck_key;         // Key 1..6 the button reports stuck HIGH (0 = none)
};
static Button   s_buttons[BUTTON_TABLE_LEN];
static size_t   s_button_count = 0;
static bool     s_buttons_dirty = false;   // List of IDs changed: save it
static uint16_t s_evt_seq = 0;
static int64_t  s_next_button_tick_us = 0;

static size_t button_count(void)
{
    return s_button_count;
}

static size_t button_problems(void)
{
    size_t n = 0;
    for (size_t i = 0; i < s_button_count; ++i) {
        n += (s_buttons[i].want == CC_BTN_MISSING || s_buttons[i].want == CC_BTN_LOW_BATT ||
              s_buttons[i].want == CC_BTN_STUCK_KEY) ? 1 : 0;
    }
    return n;
}

static Button *button_find(uint16_t id)
{
    for (size_t i = 0; i < s_button_count; ++i) {
        if (s_buttons[i].id == id) {
            return &s_buttons[i];
        }
    }
    return nullptr;
}

/**
 * @brief Add a button to the table. When full, a button that is already reported missing gives way.
 */
static Button *button_add(uint16_t id, int64_t now_us)
{
    if (s_button_count >= BUTTON_TABLE_LEN) {
        size_t victim = BUTTON_TABLE_LEN;
        for (size_t i = 0; i < s_button_count; ++i) {
            if (s_buttons[i].reported == CC_BTN_MISSING &&
                (victim == BUTTON_TABLE_LEN || s_buttons[i].last_us < s_buttons[victim].last_us)) {
                victim = i;
            }
        }
        if (victim == BUTTON_TABLE_LEN) {
            ESP_LOGE(TAG, "Button table full (%u); not tracking 0x%04X", static_cast<unsigned>(BUTTON_TABLE_LEN), id);
            return nullptr;
        }
        ESP_LOGW(TAG, "Button table full: dropping long-silent 0x%04X for 0x%04X", s_buttons[victim].id, id);
        s_buttons[victim] = s_buttons[--s_button_count];
    }
    Button &b = s_buttons[s_button_count++];
    b = {};
    b.id      = id;
    b.last_us = now_us;
    s_buttons_dirty = true;
    return &b;
}

/**
 * @brief A button was heard (check-in or call from this floor).
 * @param low    1 = battery low, 0 = battery fine, -1 = unknown (a call does not say)
 * @param stuck  key 1..6 stuck HIGH, 0 = none, -1 = unknown (a call does not say)
 */
static void button_heard(uint16_t id, uint16_t batt_mv, int16_t rssi, int low, int64_t now_us, int stuck = -1)
{
    Button *b = button_find(id);
    if (!b) {
        b = button_add(id, now_us);
        if (!b) {
            return;
        }
        ESP_LOGI(TAG, "New button 0x%04X (%u mV, %d dBm)", id, batt_mv, rssi);
    }
    if (b->want == CC_BTN_MISSING) {
        ESP_LOGW(TAG, "Button 0x%04X is back after %" PRId64 " min", id, (now_us - b->last_us) / 60000000LL);
    }
    b->last_us = now_us;
    b->rssi    = rssi;
    if (batt_mv != 0) {
        b->batt_mv = batt_mv;
        const bool no_cell = batt_mv < BATT_NO_CELL_MV || batt_mv > BATT_EXT_POWER_MV;
        if (no_cell != b->no_cell) {
            ESP_LOGI(TAG, "Button 0x%04X: %u mV, %s", id, batt_mv,
                     no_cell ? "no battery reading (USB or no cell): battery reports paused"
                             : "battery reading back in range");
            b->no_cell = no_cell;
        }
    }
    if (low >= 0) {
        // The button's own LOW flag means nothing without a cell (it compares the same reading)
        b->low = (low == 1) && !b->no_cell;
    }
    if (stuck >= 0 && stuck != b->stuck_key) {
        if (stuck > 0) {
            ESP_LOGW(TAG, "Button 0x%04X: key %d STUCK (line HIGH with nothing pressed); the button ignores it",
                     id, stuck);
        } else {
            ESP_LOGI(TAG, "Button 0x%04X: key %u released, back in use", id, b->stuck_key);
        }
        b->stuck_key = static_cast<uint8_t>(stuck);
    }
    // A call (low == -1) brings a silent button back, but does not say its battery recovered.
    // A stuck key outranks the battery: maintenance has to look at the board either way.
    if (low >= 0 || stuck >= 0 || b->want == 0 || b->want == CC_BTN_MISSING) {
        b->want = b->stuck_key ? CC_BTN_STUCK_KEY : (b->low ? CC_BTN_LOW_BATT : CC_BTN_OK);
    }
}

/** @brief The hub said to forget a button (removed from service). */
static bool button_forget(uint16_t id)
{
    for (size_t i = 0; i < s_button_count; ++i) {
        if (s_buttons[i].id == id) {
            s_buttons[i] = s_buttons[--s_button_count];
            s_buttons_dirty = true;
            return true;
        }
    }
    return false;
}

static bool fwdq_push(const CareConnectPacket &fwd, int64_t now_us);

/**
 * @brief Missing-button check and status reports to the hub. Runs once a second.
 * @return true if the OLED should be redrawn.
 */
static bool buttons_tick(int64_t now_us)
{
    if (now_us < s_next_button_tick_us) {
        return false;
    }
    s_next_button_tick_us = now_us + BUTTON_TICK_US;
    bool changed = false;

    for (size_t i = 0; i < s_button_count; ++i) {
        Button &b = s_buttons[i];
        if (b.want != CC_BTN_MISSING && now_us - b.last_us >= BUTTON_MISSING_US) {
            ESP_LOGW(TAG, "Button 0x%04X silent for %d min: NO SIGNAL", b.id, CONFIG_CC_RELAY_BUTTON_MISSING_MIN);
            b.want = CC_BTN_MISSING;
            changed = true;
            if (s_up != Upstream::OK) {
                buzzer_beep(BEEP_CALL_MS);
            }
        }
        if (b.want == 0) {
            continue;   // Restored after a restart and not heard yet
        }
        const bool batt_moved = b.want != CC_BTN_MISSING && b.batt_mv != 0 && !b.no_cell &&
            (b.batt_mv + BATT_REPORT_STEP_MV <= b.reported_batt_mv || b.reported_batt_mv + BATT_REPORT_STEP_MV <= b.batt_mv);
        if (b.want == b.reported && !batt_moved) {
            continue;
        }
        // Battery news only: OK <-> LOW BATT, or the level moved. At most once an hour per button,
        // so a noisy reading cannot fill the queue and the airtime. The first report goes at once.
        const bool batt_news = (b.want == b.reported) ||
            ((b.want == CC_BTN_OK || b.want == CC_BTN_LOW_BATT) &&
             (b.reported == CC_BTN_OK || b.reported == CC_BTN_LOW_BATT));
        if (batt_news && b.batt_report_us != 0 && now_us - b.batt_report_us < BATT_REPORT_EVERY_US) {
            continue;
        }
        CareConnectPacket ev = {};
        ev.version       = CC_PKT_VERSION;
        ev.type          = CC_TYPE_FWD;
        ev.source_id     = b.id;
        ev.dest_id       = UPSTREAM_ID;
        ev.msg_no        = ++s_evt_seq;
        ev.hops_flags    = cc_inc_hops(0);
        ev.alert_kind    = b.want;
        ev.battery_mv    = b.batt_mv;
        ev.reserved_rssi = RELAY_ID;
        if (!fwdq_push(ev, now_us)) {
            s_evt_seq--;
            break;      // Queue full: try again next tick
        }
        ESP_LOGI(TAG, "Button 0x%04X: %s (%u mV) queued for the hub", b.id, cc_alert_kind_name(b.want), b.batt_mv);
        changed |= (b.reported != b.want);
        b.reported = b.want;
        b.reported_batt_mv = b.batt_mv;
        if (b.want == CC_BTN_OK || b.want == CC_BTN_LOW_BATT) {
            b.batt_report_us = now_us;
        }
    }

    if (s_buttons_dirty) {
#if CONFIG_CC_RELAY_SAVE_QUEUE
        if (s_store_ok) {
            uint16_t ids[BUTTON_TABLE_LEN];
            for (size_t i = 0; i < s_button_count; ++i) {
                ids[i] = s_buttons[i].id;
            }
            if (relay_store_save_buttons(ids, s_button_count)) {
                s_buttons_dirty = false;
            }
        }
#else
        s_buttons_dirty = false;
#endif
    }
    return changed;
}

/**
 * @brief Make room for a call in a full queue: drop the newest button status report that is not
 *        in flight. Its button is marked "not reported", so buttons_tick() queues it again later.
 * @return true if a place was freed.
 */
static bool fwdq_evict_report_for_call(void)
{
    const size_t first = (s_wait == Wait::FWD) ? 1 : 0;
    for (size_t i = s_qlen; i > first; --i) {
        const FwdItem &it = s_q[i - 1];
        if (!cc_is_button_status_kind(it.pkt.alert_kind)) {
            continue;
        }
        ESP_LOGW(TAG, "Queue full: [0x%04X] %s report gives way to a call (sent again later)", it.pkt.source_id,
                 kind_name(it.pkt.alert_kind));
        if (Button *b = button_find(it.pkt.source_id)) {
            b->reported = 0;
        }
        fwdq_remove(i - 1);
        return true;
    }
    return false;
}

/**
 * @brief Flood guard for a new call from a button on this floor.
 *
 * A stuck key wakes its button again and again: on 19 Dec board 1003 sent a NURSE call every 5 s
 * for 13 minutes, filled the queue and delayed every other bed. A repeat of a key is merged
 * (ACKed but not queued again) when the button has sent that key FLOOD_CALLS times within
 * FLOOD_WINDOW_US, or already holds QUEUE_PER_KEY_MAX places with it, and an identical call is
 * still waiting to go to the hub. The hub keeps the first call on screen, so nothing is hidden.
 * @return true if the call should be merged instead of queued.
 */
static bool flood_merge(const CareConnectPacket &alert, int64_t now_us)
{
    Button *b = button_find(alert.source_id);
    if (b) {
        if (b->flood_kind != alert.alert_kind || now_us - b->flood_start_us >= FLOOD_WINDOW_US) {
            b->flood_kind     = alert.alert_kind;
            b->flood_start_us = now_us;
            b->flood_calls    = 0;
        }
        if (b->flood_calls < 255) {
            b->flood_calls++;
        }
    }
    size_t same = 0;
    for (size_t i = 0; i < s_qlen; ++i) {
        same += (s_q[i].pkt.source_id == alert.source_id && s_q[i].pkt.alert_kind == alert.alert_kind) ? 1 : 0;
    }
    if (same == 0) {
        return false;
    }
    const bool flooding = b && b->flood_calls > FLOOD_CALLS;
    return flooding || same >= QUEUE_PER_KEY_MAX;
}

/**
 * @brief No open calls but buttons need attention: list them (rows 1..6).
 */
static void draw_button_problems(int64_t now_us)
{
    display_header("%04X BTN PROBLEMS: %u", RELAY_ID, static_cast<unsigned>(button_problems()));
    uint8_t row = 1;
    for (size_t i = 0; i < s_button_count && row <= REQUEST_LIST_SIZE; ++i) {
        const Button &b = s_buttons[i];
        if (b.want == CC_BTN_MISSING) {
            char age[8];
            format_age(age, sizeof(age), now_us - b.last_us);
            display_print_inverted(row++, "NO SIGNAL %04X %5s", b.id, age);
        } else if (b.want == CC_BTN_STUCK_KEY) {
            display_print_inverted(row++, "STUCK KEY %04X  K%u", b.id, b.stuck_key);
        } else if (b.want == CC_BTN_LOW_BATT) {
            display_print(row++, "LOW BATT  %04X %u.%02uV", b.id, b.batt_mv / 1000, (b.batt_mv % 1000) / 10);
        }
    }
    draw_status_footer();
}

// ---------------------------------------------------------------------------
// Flash copy of the queue and the OLED list
// ---------------------------------------------------------------------------

// A write slower than this is logged (the patient waits 500 ms for its ACK)
constexpr uint32_t STORE_SLOW_MS = 100;

/**
 * @brief Save the queue and the OLED list to flash if either changed.
 *
 * Called before every ACK that promises a call is safe, and once per main-loop pass
 * for everything else (confirmations, clears). A failed save keeps the dirty flag,
 * so the next pass tries again.
 */
static void store_flush(void)
{
#if CONFIG_CC_RELAY_SAVE_QUEUE
    if (!s_store_dirty || !s_store_ok) {
        return;
    }
    static CareConnectPacket q[FWD_QUEUE_LEN];
    static StoredRequest     r[REQUEST_LIST_SIZE];
    for (size_t i = 0; i < s_qlen; ++i) {
        q[i] = s_q[i].pkt;
    }
    for (size_t i = 0; i < s_request_count; ++i) {
        r[i] = { s_requests[i].src, s_requests[i].kind, s_requests[i].count };
    }
    if (relay_store_save(q, s_qlen, r, s_request_count)) {
        s_store_dirty = false;
        if (relay_store_last_write_ms() > STORE_SLOW_MS) {
            ESP_LOGW(TAG, "Flash save took %" PRIu32 " ms", relay_store_last_write_ms());
        }
    }
#else
    s_store_dirty = false;
#endif
}

/**
 * @brief Restore calls and OLED rows saved before a power cut or reboot.
 *
 * Restored calls are retried from the start. They also go into the duplicate filter,
 * so a patient that is still retrying the same call is ACKed again but not queued twice.
 */
static void store_restore(DuplicateFilter &dup, int64_t now_us)
{
#if CONFIG_CC_RELAY_SAVE_QUEUE
    s_store_ok = relay_store_init();
    if (!s_store_ok) {
        return;
    }
    // Buttons we looked after before the restart: each gets a full missing period from now
    uint16_t ids[BUTTON_TABLE_LEN];
    const size_t nb = relay_store_load_buttons(ids, BUTTON_TABLE_LEN);
    for (size_t i = 0; i < nb; ++i) {
        Button &b = s_buttons[s_button_count++];
        b = {};
        b.id      = ids[i];
        b.last_us = now_us;
    }
    if (nb > 0) {
        ESP_LOGI(TAG, "Restored %u known button(s); each must check in within %d min",
                 static_cast<unsigned>(nb), CONFIG_CC_RELAY_BUTTON_MISSING_MIN);
    }

    static CareConnectPacket q[FWD_QUEUE_LEN];
    static StoredRequest     r[REQUEST_LIST_SIZE];
    size_t nq = 0, nr = 0;
    if (!relay_store_load(q, FWD_QUEUE_LEN, &nq, r, REQUEST_LIST_SIZE, &nr)) {
        ESP_LOGI(TAG, "No saved calls (first start or empty flash)");
        return;
    }

    const uint32_t now_ms = static_cast<uint32_t>(now_us / 1000LL);
    // First retry once the radio has settled; the hub state is learned from that exchange
    const int64_t first_try_us = now_us + static_cast<int64_t>(rand_range(1000, 2000)) * 1000LL;
    for (size_t i = 0; i < nq; ++i) {
        s_q[s_qlen++] = { q[i], 0, now_us, first_try_us };
        dup.is_new_and_add(q[i].source_id, q[i].msg_no, now_ms);
        ESP_LOGI(TAG, "Restored [0x%04X] #%u %s from flash", q[i].source_id, q[i].msg_no,
                 kind_name(q[i].alert_kind));
    }
    for (size_t i = 0; i < nr; ++i) {
        // How long a row was open before the restart is not known: its age restarts at 0
        s_requests[s_request_count++] = { r[i].src, r[i].kind, r[i].count, now_us };
    }
    if (nq > 0 || nr > 0) {
        ESP_LOGW(TAG, "Restored %u call(s) waiting for the hub and %u screen row(s) saved before the restart",
                 static_cast<unsigned>(nq), static_cast<unsigned>(nr));
    } else {
        ESP_LOGI(TAG, "No saved calls (queue was empty at the last save)");
    }
#else
    (void)dup;
    (void)now_us;
    ESP_LOGW(TAG, "Saving calls to flash is OFF: a power cut loses calls waiting for the hub");
#endif
}

/**
 * @brief Upstream confirmed (origin, msg): drop it from the queue.
 * @return true if the item was queued here.
 */
static bool fwdq_confirm(uint16_t origin, uint16_t msg_no)
{
    for (size_t i = 0; i < s_qlen; ++i) {
        if (s_q[i].pkt.source_id == origin && s_q[i].pkt.msg_no == msg_no) {
            const int64_t held_ms = (esp_timer_get_time() - s_q[i].first_us) / 1000LL;
            ESP_LOGI(TAG, "%s confirmed [0x%04X] #%u after %u tries, %" PRId64 " ms (queue %u -> %u)",
                     upstream_label(), origin, msg_no, s_q[i].tries, held_ms,
                     static_cast<unsigned>(s_qlen), static_cast<unsigned>(s_qlen - 1));
            if (i == 0 && s_wait == Wait::FWD) {
                s_wait = Wait::NONE;
            }
            test_note_confirmed(origin);
            fwdq_remove(i);
            s_stats.forwarded++;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Radio helpers
// ---------------------------------------------------------------------------

static radio_tx_result_t send_frame(const CareConnectPacket &p, const char *what, radio_prio_t prio = RADIO_PRIO_AUTO)
{
    const radio_tx_result_t res = radio_send(&p, prio);
    if (res == RADIO_TX_FAILED) {
        ESP_LOGE(TAG, "%s to [0x%04X] failed to transmit", what, p.dest_id);
    }
    // RADIO_TX_NO_AIRTIME: the sender retries (patient, child relay, hub); radio_hal logs it
    return res;
}

/**
 * @brief ACK a patient's alert. Echoes msg_no and reports the RSSI we measured.
 */
static void send_patient_ack(const CareConnectPacket &alert, int16_t rssi, radio_prio_t prio)
{
    CareConnectPacket ack = {};
    ack.version       = CC_PKT_VERSION;
    ack.type          = CC_TYPE_ACK;
    ack.source_id     = RELAY_ID;
    ack.dest_id       = alert.source_id;
    ack.msg_no        = alert.msg_no;
    ack.alert_kind    = alert.alert_kind;
    ack.battery_mv    = 3300;
    ack.reserved_rssi = static_cast<uint16_t>(rssi);

    // The button reports its label version in reserved. Behind: the labels follow this ACK,
    // if the routine airtime has room for all six (otherwise next time).
    CareConnectPacket lbl = {};
    lbl.version   = CC_PKT_VERSION;
    lbl.type      = CC_TYPE_LABEL;
    lbl.source_id = RELAY_ID;
    lbl.dest_id   = alert.source_id;
    const bool behind = s_labels.version != 0 && alert.reserved_rssi != s_labels.version &&
                        !(alert.hops_flags & CC_FLAG_BACKUP);   // another floor's button: not our labels
    const bool send_labels = behind &&
        radio_airtime_allows(&lbl, RADIO_PRIO_ROUTINE, CC_KEYS * radio_time_on_air_ext_ms());
    if (send_labels) {
        ack.hops_flags = CC_FLAG_LABELS | CC_KEYS;
    }
    if (send_frame(ack, "ACK", prio) != RADIO_TX_OK || !send_labels) {
        return;
    }
    lbl.msg_no     = s_labels.version;
    lbl.battery_mv = s_labels.version;
    for (uint8_t k = 1; k <= CC_KEYS; ++k) {
        vTaskDelay(pdMS_TO_TICKS(LABEL_GAP_MS));    // The button turns its receiver round
        lbl.alert_kind = k;
        if (radio_send_ext(&lbl, &s_labels.keys[k - 1], RADIO_PRIO_ROUTINE) != RADIO_TX_OK) {
            ESP_LOGW(TAG, "Labels to [0x%04X] stopped at key %u", alert.source_id, k);
            return;
        }
        s_labels_sent++;
    }
    ESP_LOGI(TAG, "Sent label set v%u to [0x%04X] (it had v%u)", s_labels.version, alert.source_id,
             alert.reserved_rssi);
}

/** @brief Confirm a child relay's forward (this relay is its parent). */
static void send_fwd_ack(const CareConnectPacket &fwd)
{
    CareConnectPacket ack = {};
    ack.version       = CC_PKT_VERSION;
    ack.type          = CC_TYPE_FWD_ACK;
    ack.source_id     = RELAY_ID;
    ack.dest_id       = fwd.source_id;      // origin patient
    ack.msg_no        = fwd.msg_no;
    ack.alert_kind    = fwd.alert_kind;
    ack.reserved_rssi = fwd.reserved_rssi;  // floor relay that heard the patient
    send_frame(ack, "FWD_ACK");
}

static void return_home(void)
{
    if (radio_frequency_hz() != s_home_freq_hz) {
        radio_set_frequency(s_home_freq_hz);
    }
    if (radio_sf() != s_home_sf) {
        radio_set_sf(s_home_sf);
    }
}

static bool on_home_settings(void)
{
    return radio_frequency_hz() == s_home_freq_hz && radio_sf() == s_home_sf;
}

enum class UpSend : uint8_t { SENT, BUSY, NO_AIRTIME };

/**
 * @brief Send one frame upstream (on the upstream channel for a one-hop relay).
 *
 * Airtime is checked first, so a frame that must wait costs no retune. Listen before
 * talk: if the channel is busy the frame is not sent and the caller reschedules.
 * After sending, the radio listens on the upstream channel until the reply arrives
 * or the wait times out.
 */
static UpSend upstream_send(const CareConnectPacket &p)
{
    if (!radio_airtime_allows(&p, RADIO_PRIO_AUTO, s_up_toa_ms)) {
        return UpSend::NO_AIRTIME;
    }
    if (s_hop) {
        radio_set_frequency(s_up_freq_hz);
    }
    if (s_up_sf != s_home_sf) {
        radio_set_sf(s_up_sf);
    }
    if (radio_channel_busy()) {
        return_home();
        return UpSend::BUSY;
    }
    const radio_tx_result_t res = radio_send(&p, RADIO_PRIO_AUTO);
    if (res != RADIO_TX_OK) {
        if (res == RADIO_TX_FAILED) {
            ESP_LOGE(TAG, "Upstream transmit failed (type %u)", p.type);
        }
        return_home();
        return res == RADIO_TX_NO_AIRTIME ? UpSend::NO_AIRTIME : UpSend::BUSY;
    }
    // Listen at once: a parent relay replies within milliseconds, before any logging finishes
    radio_start_receive();
    return UpSend::SENT;
}

/** @brief When a frame held for airtime should be tried again (at least 5 s, at most 10 min). */
static int64_t airtime_retry_us(const CareConnectPacket &p, int64_t now_us)
{
    uint32_t wait_s = radio_airtime_wait_s(&p, RADIO_PRIO_AUTO, s_up_toa_ms);
    if (wait_s < 5) {
        wait_s = 5;
    } else if (wait_s > 600) {
        wait_s = 600;
    }
    return now_us + static_cast<int64_t>(wait_s) * 1000000LL;
}

/** @brief Airtime used in the last hour as "0.4%" (into buf). */
static const char *airtime_text(char *buf, size_t len)
{
    const uint32_t pm = radio_airtime_permille();
    snprintf(buf, len, "%" PRIu32 ".%" PRIu32 "%%", pm / 10, pm % 10);
    return buf;
}

static void wait_start(Wait what, int64_t now_us)
{
    s_wait = what;
    s_wait_deadline_us = now_us + ack_window_us();
}

/** Gap between slow retries after `silent_us` without a reply from upstream (see SLOW_STEPS). */
static int64_t slow_retry_us(int64_t silent_us)
{
    for (const auto &step : SLOW_STEPS) {
        if (silent_us < step.until_us) {
            return step.every_us;
        }
    }
    return SLOW_RETRY_LONG_US;
}

static int64_t retry_delay_us(const FwdItem &item, int64_t now_us)
{
    if (item.tries < FAST_TRIES) {
        return static_cast<int64_t>(rand_range(FAST_BACKOFF_MIN_MS, FAST_BACKOFF_SPAN_MS)) * 1000LL;
    }
    // Silent since the last reply from upstream, or since this call arrived if that is later
    const int64_t since_us = (s_up_last_ok_us > item.first_us) ? s_up_last_ok_us : item.first_us;
    return slow_retry_us(now_us - since_us);
}

/**
 * @brief Drive the forward queue and heartbeats. Never blocks.
 */
static bool upstream_tick(int64_t now_us)
{
    bool changed = false;

    // 1. Reply window expired?
    if (s_wait != Wait::NONE && now_us >= s_wait_deadline_us) {
        if (s_wait == Wait::FWD && s_qlen > 0) {
            FwdItem &h = s_q[0];
            h.next_us = now_us + retry_delay_us(h, now_us);
            // A button status report is news, not a call: after the fast tries it retries at most
            // every REPORT_SLOW_RETRY_US, so unconfirmed reports cannot use up the hour's airtime.
            if (cc_is_button_status_kind(h.pkt.alert_kind) && h.tries >= FAST_TRIES &&
                h.next_us < now_us + REPORT_SLOW_RETRY_US) {
                h.next_us = now_us + REPORT_SLOW_RETRY_US;
            }
            if (h.tries == FAST_TRIES) {
                ESP_LOGW(TAG, "No %s reply for [0x%04X] #%u after %d tries; retrying slowly",
                         upstream_label(), h.pkt.source_id, h.pkt.msg_no, FAST_TRIES);
                upstream_lost("forward not confirmed");
                changed = true;
            }
        } else if (s_wait == Wait::HB && s_wait_reply_wanted && !s_wait_heard) {
            s_hb_misses++;
            ESP_LOGW(TAG, "Heartbeat #%u not answered (%d in a row)", s_hb_seq, s_hb_misses);
            if (s_hb_misses >= HB_MISSES_FOR_LOST) {
                upstream_lost("heartbeats not answered");
                changed = true;
            }
        }
        s_wait = Wait::NONE;
        return_home();
    }
    if (s_wait != Wait::NONE) {
        return changed;
    }

    // Calls always go first: a status report at the head (waiting for a retry or for airtime)
    // steps back behind the first waiting call.
    if (fwdq_promote_call()) {
        changed = true;
    }

    // 2. Forward the head of the queue when it is due
    if (s_qlen > 0 && now_us >= s_q[0].next_us) {
        FwdItem &h = s_q[0];
        // In poll mode the hub can reach us only right after our own frames: with calls on
        // the screen, ask it to send its clears after the FWD_ACK (we keep listening then).
        CareConnectPacket out = h.pkt;
        const bool listen = UPSTREAM_IS_HUB && s_poll && s_request_count > 0;
        if (listen) {
            out.hops_flags |= CC_FLAG_LISTEN;
        }
        const UpSend res = upstream_send(out);
        if (res == UpSend::SENT) {
            h.tries++;
            s_stats.fwd_tx++;
            s_air_holding = false;
            s_fwd_listen = listen;
            wait_start(Wait::FWD, esp_timer_get_time());
            ESP_LOGI(TAG, "FWD [0x%04X] #%u %s -> 0x%04X (try %u, queue %u)", h.pkt.source_id, h.pkt.msg_no,
                     kind_name(h.pkt.alert_kind), UPSTREAM_ID, h.tries, static_cast<unsigned>(s_qlen));
        } else if (res == UpSend::NO_AIRTIME) {
            // A status report waiting for routine airtime must not hold up a call behind it:
            // move the first call to the front (nothing is in flight now) and send it next.
            if (!cc_is_call_kind(h.pkt.alert_kind)) {
                for (size_t i = 1; i < s_qlen; ++i) {
                    if (cc_is_call_kind(s_q[i].pkt.alert_kind)) {
                        const FwdItem call = s_q[i];
                        memmove(&s_q[1], &s_q[0], i * sizeof(FwdItem));
                        s_q[0] = call;
                        s_q[0].next_us = now_us;
                        s_store_dirty = true;
                        ESP_LOGI(TAG, "Airtime: [0x%04X] #%u %s goes ahead of button reports", call.pkt.source_id,
                                 call.pkt.msg_no, kind_name(call.pkt.alert_kind));
                        return true;
                    }
                }
            }
            // Not a try: the frame stays first in the queue (and in flash) until airtime frees up
            h.next_us = airtime_retry_us(h.pkt, now_us);
            if (!s_air_holding) {
                s_air_holding = true;
                char air[16];
                ESP_LOGW(TAG, "Airtime limit: holding [0x%04X] #%u %s for %" PRId64 " s (%s of the hour used)",
                         h.pkt.source_id, h.pkt.msg_no, kind_name(h.pkt.alert_kind),
                         (h.next_us - now_us) / 1000000LL, airtime_text(air, sizeof(air)));
                changed = true;
            }
        } else {
            h.next_us = now_us + static_cast<int64_t>(rand_range(BUSY_BACKOFF_MIN_MS, BUSY_BACKOFF_SPAN_MS)) * 1000LL;
        }
        return changed;
    }

    // 3. Heartbeat, when nothing urgent is waiting to go out in the next second.
    //    Not while the hub is lost and calls are queued: each forward retry already asks
    //    the hub, and its FWD_ACK brings the link back. Saves half the airtime of an outage.
    const bool head_due_soon = (s_qlen > 0) && (s_q[0].next_us - now_us) < 1000000LL;
    if (now_us >= s_next_hb_us && s_up == Upstream::LOST && s_qlen > 0) {
        s_next_hb_us = now_us + HB_LOST_INTERVAL_US;
        return changed;
    }
    if (now_us >= s_next_hb_us && !head_due_soon) {
        CareConnectPacket hb = {};
        hb.version       = CC_PKT_VERSION;
        hb.type          = CC_TYPE_HEARTBEAT;
        hb.source_id     = RELAY_ID;
        hb.dest_id       = UPSTREAM_ID;
        hb.msg_no        = ++s_hb_seq;
        hb.alert_kind    = static_cast<uint8_t>(s_qlen > 255 ? 255 : s_qlen);
        const uint32_t up_min = static_cast<uint32_t>(now_us / 60000000LL);
        hb.battery_mv    = static_cast<uint16_t>(up_min > 0xFFFF ? 0xFFFF : up_min);   // uptime in minutes
        hb.reserved_rssi = static_cast<uint16_t>(s_request_count);
        // The hub learns we are alive from every check-in. We need its reply only when nothing
        // from the hub (FWD_ACK, CLEAR, HB_ACK) has proved it alive for HUB_CHECK_US, or while
        // the link is in doubt. That keeps the hub radio's airtime for calls.
        const bool want_reply = (s_up != Upstream::OK) || (now_us - s_up_last_ok_us) >= HUB_CHECK_US;
        // In poll mode the hub can send us CLEARs only now, so listen if the screen has calls
        const bool listen = want_reply || (s_poll && s_request_count > 0);
        hb.hops_flags    = (want_reply ? CC_FLAG_ACK_REQ : 0) | (listen ? CC_FLAG_LISTEN : 0) | (s_poll ? CC_FLAG_POLL : 0);

        // While the hub is lost, check in every 30 s at first and less often as the silence goes
        // on (same steps as forward retries), so a long outage does not use up the hour
        const int64_t lost_us = std::max(HB_LOST_INTERVAL_US, slow_retry_us(now_us - s_up_last_ok_us));
        const int64_t interval_us = (s_up == Upstream::LOST)
            ? lost_us
            : static_cast<int64_t>(CONFIG_CC_RELAY_HEARTBEAT_MS) * 1000LL;
        const UpSend res = upstream_send(hb);
        if (res == UpSend::SENT) {
            if (listen) {
                wait_start(Wait::HB, esp_timer_get_time());
                s_wait_reply_wanted = want_reply;
                s_wait_heard = false;
            } else {
                return_home();
            }
            s_next_hb_us = now_us + interval_us + static_cast<int64_t>(esp_random() % HB_JITTER_MAX_MS) * 1000LL;
            char air[16];
            char skipped[32] = "";
            if (s_hb_skipped > 0) {
                snprintf(skipped, sizeof(skipped), ", after %" PRIu32 " call(s)", s_hb_skipped);
                s_hb_skipped = 0;
            }
            ESP_LOGI(TAG, "Heartbeat #%u -> 0x%04X (queue %u, open %u, airtime %s%s%s)", s_hb_seq, UPSTREAM_ID,
                     static_cast<unsigned>(s_qlen), static_cast<unsigned>(s_request_count), airtime_text(air, sizeof(air)),
                     skipped, want_reply ? ", reply wanted" : (listen ? ", listening for clears" : ""));
        } else if (res == UpSend::NO_AIRTIME) {
            // Routine share used up: check in again when it frees up (the dashboard may show us offline until then)
            s_next_hb_us = airtime_retry_us(hb, now_us);
            if (s_next_hb_us < now_us + interval_us) {
                s_next_hb_us = now_us + interval_us;
            }
        } else {
            s_next_hb_us = now_us + static_cast<int64_t>(rand_range(200, 800)) * 1000LL;
        }
    }
    return changed;
}

// ---------------------------------------------------------------------------
// Accepting a call (real patient or test call)
// ---------------------------------------------------------------------------

/**
 * @brief Queue a new call for the hub and put it on the OLED. Same path for real and test calls.
 * @return false if the forward queue is full (nothing changed).
 */
static bool accept_call(const CareConnectPacket &alert, int16_t rssi, int64_t now_us)
{
    CareConnectPacket fwd = alert;
    fwd.type          = CC_TYPE_FWD;
    fwd.dest_id       = UPSTREAM_ID;
    fwd.hops_flags    = cc_inc_hops(alert.hops_flags) & (CC_FLAG_BACKUP | 0x0F);   // hops + backup only
    fwd.reserved_rssi = RELAY_ID;
    if (!fwdq_push(fwd, now_us)) {
        s_stats.queue_full++;
        return false;
    }
    s_stats.has_last    = true;
    s_stats.last_kind   = alert.alert_kind;
    s_stats.last_src    = alert.source_id;
    s_stats.last_msg_no = alert.msg_no;
    s_stats.last_rssi   = rssi;
    s_stats.last_us     = now_us;
    request_list_add(alert.source_id, alert.alert_kind, now_us);

    if (s_up != Upstream::OK) {
        buzzer_beep(kind_is_urgent(alert.alert_kind) ? BEEP_EMERGENCY_MS : BEEP_CALL_MS);
    }
    return true;
}

/*
 * Test calls, for bench testing with only two boards (relay + hub radio).
 * The relay's own PRG button (GPIO0) creates one call per short press, cycling through
 * EMERGENCY, NURSE, FOOD, CLEANER. A long press (2 s or more) is a check-in from the
 * test button instead, alternating low and normal battery, so button status can be
 * tested too: the test button counts as one of this relay's buttons. CC_RELAY_SELFTEST_INTERVAL_MS > 0 also creates
 * calls automatically at random gaps around that interval. Test calls come from
 * CC_RELAY_TEST_SRC_ID and take exactly the path a patient's call takes after the
 * relay has ACKed it: queue, OLED, forward, hub confirmation, CLEAR.
 */
#if CONFIG_CC_RELAY_TEST_CALLS
constexpr gpio_num_t TEST_BUTTON_PIN     = GPIO_NUM_0;     // Heltec V3 "PRG" button, active low
constexpr int64_t    TEST_DEBOUNCE_US    = 50000LL;
constexpr int64_t    TEST_LONG_PRESS_US  = 2000000LL;
constexpr uint32_t   TEST_REPORT_EVERY   = 50;
constexpr uint16_t   TEST_SRC_ID         = CONFIG_CC_RELAY_TEST_SRC_ID;

static uint16_t s_test_msg = 0;
static uint32_t s_test_made = 0;
static uint32_t s_test_confirmed = 0;
static uint8_t  s_test_next_kind = CC_ALERT_EMERGENCY;
static int64_t  s_test_next_auto_us = 0;
static int      s_btn_last = 1;
static int64_t  s_btn_change_us = 0;
static bool     s_btn_down = false;          // Debounced state of the PRG button
static int64_t  s_btn_down_us = 0;
static bool     s_test_low_next = true;      // Next long press: low battery, then normal, ...

static void test_calls_init(int64_t now_us)
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << TEST_BUTTON_PIN;
    cfg.mode         = GPIO_MODE_INPUT;
    cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type    = GPIO_INTR_DISABLE;
    gpio_config(&cfg);
    s_test_msg = static_cast<uint16_t>(esp_random());
    s_test_next_auto_us = now_us + 5000000LL;
    ESP_LOGI(TAG, "Test calls ON: PRG button = one call from 0x%04X%s", TEST_SRC_ID,
             CONFIG_CC_RELAY_SELFTEST_INTERVAL_MS > 0 ? ", plus automatic calls" : "");
}

static int64_t test_auto_gap_us(void)
{
    // Random gap between half and one and a half times the interval
    const uint32_t base = CONFIG_CC_RELAY_SELFTEST_INTERVAL_MS;
    return static_cast<int64_t>(base / 2 + (esp_random() % (base + 1))) * 1000LL;
}

static bool test_make_call(uint8_t kind, int64_t now_us)
{
    CareConnectPacket alert = {};
    alert.version    = CC_PKT_VERSION;
    alert.type       = CC_TYPE_ALERT;
    alert.source_id  = TEST_SRC_ID;
    alert.dest_id    = CC_HUB_ID;
    alert.msg_no     = ++s_test_msg;
    alert.alert_kind = kind;
    alert.battery_mv = 0;
    if (!accept_call(alert, 0, now_us)) {
        ESP_LOGE(TAG, "TEST call not made: forward queue full");
        s_test_msg--;
        return false;
    }
    s_test_made++;
    button_heard(TEST_SRC_ID, 0, 0, -1, now_us);     // A call proves the (test) button is alive
    ESP_LOGI(TAG, "TEST call #%u %s from 0x%04X queued (%u)", alert.msg_no, kind_name(kind),
             TEST_SRC_ID, static_cast<unsigned>(s_qlen));
    if (s_test_made % TEST_REPORT_EVERY == 0) {
        ESP_LOGI(TAG, "TEST SUMMARY made=%" PRIu32 " confirmed=%" PRIu32 " waiting=%u", s_test_made,
                 s_test_confirmed, static_cast<unsigned>(s_qlen));
    }
    return true;
}

static bool test_calls_tick(int64_t now_us)
{
    bool changed = false;

    // PRG button, acted on at release of a debounced press: short = one call, long = one check-in
    const int level = gpio_get_level(TEST_BUTTON_PIN);
    if (level != s_btn_last) {
        s_btn_last = level;
        s_btn_change_us = now_us;
    } else if (now_us - s_btn_change_us >= TEST_DEBOUNCE_US) {
        if (level == 0 && !s_btn_down) {
            s_btn_down = true;
            s_btn_down_us = s_btn_change_us;
        } else if (level == 1 && s_btn_down) {
            s_btn_down = false;
            if (s_btn_change_us - s_btn_down_us >= TEST_LONG_PRESS_US) {
                const uint16_t mv = s_test_low_next ? 3400 : 3950;
                ESP_LOGI(TAG, "TEST check-in from 0x%04X, battery %u mV%s", TEST_SRC_ID, mv,
                         s_test_low_next ? " LOW" : "");
                button_heard(TEST_SRC_ID, mv, 0, s_test_low_next ? 1 : 0, now_us);
                s_test_low_next = !s_test_low_next;
                changed = true;
            } else {
                changed |= test_make_call(s_test_next_kind, now_us);
                s_test_next_kind = (s_test_next_kind >= CC_ALERT_CLEANER) ? CC_ALERT_EMERGENCY
                                                                         : static_cast<uint8_t>(s_test_next_kind + 1);
            }
        }
    }

    if (CONFIG_CC_RELAY_SELFTEST_INTERVAL_MS > 0 && now_us >= s_test_next_auto_us) {
        s_test_next_auto_us = now_us + test_auto_gap_us();
        changed |= test_make_call(static_cast<uint8_t>(CC_ALERT_EMERGENCY + (esp_random() % 4)), now_us);
    }
    return changed;
}

static void test_note_confirmed(uint16_t origin)
{
    if (origin == TEST_SRC_ID) {
        s_test_confirmed++;
    }
}
#else
static void test_calls_init(int64_t) {}
static bool test_calls_tick(int64_t) { return false; }
static void test_note_confirmed(uint16_t) {}
#endif

// ---------------------------------------------------------------------------
// Incoming frames
// ---------------------------------------------------------------------------

/**
 * @brief Handle one received frame.
 * @return true if the OLED should be redrawn.
 */
static bool handle_frame(const CareConnectPacket &pkt, int16_t rssi, DuplicateFilter &dup, int64_t now_us)
{
    if (pkt.version != CC_PKT_VERSION) {
        return false;
    }

    // While tuned to the upstream channel / SF, only replies from upstream matter.
    // Never ACK the parent floor's patients.
    const bool on_home = on_home_settings();

    switch (pkt.type) {
    case CC_TYPE_FWD_ACK:
        if (pkt.source_id == UPSTREAM_ID) {
            const bool head_in_flight = (s_wait == Wait::FWD);
            upstream_ok(now_us);
            const bool confirmed = fwdq_confirm(pkt.dest_id, pkt.msg_no);
            const bool listened = confirmed && head_in_flight && s_wait == Wait::NONE && s_fwd_listen;
            if (listened) {
                // The hub sends pending clears right after its FWD_ACK: stay on the hub link a little
                wait_start(Wait::LISTEN, esp_timer_get_time());
            } else if (s_wait == Wait::NONE) {
                return_home();
            }
            // The Pi marked us alive when it stored this (it records the relay named in the
            // frame, so only our own calls count, not a child relay's). That is a check-in,
            // unless clears could reach us only after a heartbeat and this forward did not
            // listen for them.
            const bool ours = (pkt.reserved_rssi == RELAY_ID);
            if (confirmed && ours && UPSTREAM_IS_HUB && s_up == Upstream::OK &&
                (listened || !(s_poll && s_request_count > 0))) {
                const int64_t next = now_us + static_cast<int64_t>(CONFIG_CC_RELAY_HEARTBEAT_MS) * 1000LL +
                                     static_cast<int64_t>(esp_random() % HB_JITTER_MAX_MS) * 1000LL;
                if (next > s_next_hb_us) {
                    s_next_hb_us = next;
                    s_hb_skipped++;
                }
            }
            return true;
        }
        return false;

    case CC_TYPE_HB_ACK:
        if (pkt.source_id == UPSTREAM_ID && pkt.dest_id == RELAY_ID) {
            if (s_wait == Wait::HB && pkt.msg_no == s_hb_seq) {
                s_wait = Wait::NONE;
                return_home();
            }
            const bool was_lost = (s_up != Upstream::OK);
            upstream_ok(now_us);
            // Hub is back: retry the queue now instead of waiting out the slow timer
            if (was_lost && s_qlen > 0) {
                s_q[0].next_us = now_us;
            }
            return was_lost;
        }
        return false;

    case CC_TYPE_CLEAR: {
        // Hub on the hub link. In poll mode it arrives while we listen after a check-in.
        if (pkt.dest_id != RELAY_ID || pkt.source_id != CC_HUB_ID) {
            return false;
        }
        bool changed;
        if (pkt.alert_kind == CC_BTN_MISSING) {
            changed = button_forget(pkt.reserved_rssi);
            ESP_LOGI(TAG, "Hub removed button 0x%04X from service%s", pkt.reserved_rssi,
                     changed ? "" : " (not tracked here)");
        } else if (pkt.alert_kind == 0) {
            ESP_LOGI(TAG, "Hub cleared all %u requests", static_cast<unsigned>(s_request_count));
            changed = s_request_count > 0;
            s_request_count = 0;
            s_store_dirty = true;
        } else {
            changed = request_list_remove(pkt.reserved_rssi, pkt.alert_kind);
            ESP_LOGI(TAG, "Hub marked [0x%04X] %s handled%s", pkt.reserved_rssi,
                     kind_name(pkt.alert_kind), changed ? "" : " (not on this screen)");
        }
        CareConnectPacket ack = {};
        ack.version       = CC_PKT_VERSION;
        ack.type          = CC_TYPE_CLEAR_ACK;
        ack.source_id     = RELAY_ID;
        ack.dest_id       = CC_HUB_ID;
        ack.msg_no        = pkt.msg_no;
        ack.alert_kind    = pkt.alert_kind;
        ack.reserved_rssi = pkt.reserved_rssi;
        send_frame(ack, "CLEAR_ACK");     // Same settings we heard it on, so the hub hears the reply
        upstream_ok(now_us);
        if (s_wait == Wait::HB || s_wait == Wait::LISTEN) {
            // More clears may follow: keep listening a little longer
            s_wait_deadline_us = esp_timer_get_time() + ack_window_us();
        }
        return changed;
    }

    case CC_TYPE_LABEL: {
        // Hub on the hub link, like a CLEAR: one key of the floor's label set
        if (pkt.dest_id != RELAY_ID || pkt.source_id != CC_HUB_ID) {
            return false;
        }
        CcLabel l;
        const uint8_t key = pkt.alert_kind;
        const uint16_t ver = pkt.battery_mv;
        bool changed = false;
        if (!radio_last_ext(&l) || key < 1 || key > CC_KEYS || ver == 0) {
            ESP_LOGW(TAG, "Bad LABEL from the hub (key %u, version %u)", key, ver);
        } else if (ver == s_labels.version) {
            // Already in use (the LABEL_ACK was lost): just confirm again
        } else {
            if (ver != s_label_stage.version) {
                s_label_stage = s_labels;           // keys not received yet keep their current meaning
                s_label_stage.version = ver;
                s_label_stage_mask = 0;
            }
            if (key == CC_ALERT_EMERGENCY) {
                l.flags |= CC_LABEL_ENABLED | CC_LABEL_URGENT;   // key 1 is always an urgent call
            }
            s_label_stage.keys[key - 1] = l;
            s_label_stage_mask |= static_cast<uint8_t>(1u << (key - 1));
            char name[CC_LABEL_TEXT_LEN + 1];
            ESP_LOGI(TAG, "Label v%u key %u = \"%s\" icon %u%s (%u of %u)", ver, key,
                     cc_label_text(l, key, name), l.icon, (l.flags & CC_LABEL_URGENT) ? " urgent" : "",
                     static_cast<unsigned>(__builtin_popcount(s_label_stage_mask)), CC_KEYS);
            if (s_label_stage_mask == (1u << CC_KEYS) - 1) {
                s_labels = s_label_stage;
                s_label_stage_mask = 0;
                changed = true;
                const bool saved = relay_store_save_labels(s_labels);
                ESP_LOGI(TAG, "Label set v%u in use%s; buttons update at their next call or check-in",
                         s_labels.version, saved ? " and saved" : " (NOT saved to flash)");
            }
        }
        CareConnectPacket ack = {};
        ack.version       = CC_PKT_VERSION;
        ack.type          = CC_TYPE_LABEL_ACK;
        ack.source_id     = RELAY_ID;
        ack.dest_id       = CC_HUB_ID;
        ack.msg_no        = pkt.msg_no;
        ack.alert_kind    = key;
        ack.battery_mv    = ver;
        ack.reserved_rssi = s_labels.version;     // what is in use now
        send_frame(ack, "LABEL_ACK");
        upstream_ok(now_us);
        if (s_wait == Wait::HB || s_wait == Wait::LISTEN) {
            s_wait_deadline_us = esp_timer_get_time() + ack_window_us();
        }
        return changed;
    }

    default:
        break;
    }

    if (!on_home) {
        return false;
    }

    const uint32_t now_ms = static_cast<uint32_t>(now_us / 1000LL);

    switch (pkt.type) {
    case CC_TYPE_ALERT: {
        if (cc_get_hops(pkt.hops_flags) != 0) {
            return false;   // Old-style relayed alert from legacy firmware; not from a patient
        }
        s_stats.alerts_rx++;
        // A call proves the button is alive. Backup-channel calls come from another floor's button.
        if (pkt.hops_flags & CC_FLAG_BACKUP) {
            if (Button *b = button_find(pkt.source_id)) {
                b->last_us = now_us;
            }
        } else {
            button_heard(pkt.source_id, pkt.battery_mv, rssi, -1, now_us);
        }

        if (!dup.contains(pkt.source_id, pkt.msg_no, now_ms) && flood_merge(pkt, now_us)) {
            // Stuck key or a patient hammering one key: the same call is already waiting for the hub
            dup.is_new_and_add(pkt.source_id, pkt.msg_no, now_ms);
            send_patient_ack(pkt, rssi, RADIO_PRIO_CALL);
            s_stats.merged++;
            ESP_LOGW(TAG, "Flood: %s from [0x%04X] #%u merged with the one already queued (%u merged so far)",
                     kind_name(pkt.alert_kind), pkt.source_id, pkt.msg_no, static_cast<unsigned>(s_stats.merged));
            return true;
        }
        if (!dup.contains(pkt.source_id, pkt.msg_no, now_ms)) {
            if (!accept_call(pkt, rssi, now_us)) {
                // No room: stay silent so the patient keeps retrying until a slot frees up
                ESP_LOGE(TAG, "Forward queue full (%u). Not ACKing [0x%04X] #%u; it will retry.",
                         static_cast<unsigned>(FWD_QUEUE_LEN), pkt.source_id, pkt.msg_no);
                return true;
            }
            dup.is_new_and_add(pkt.source_id, pkt.msg_no, now_ms);
            store_flush();   // In flash before the patient is told it is safe
            send_patient_ack(pkt, rssi, RADIO_PRIO_CALL);
            ESP_LOGI(TAG, "New %s from [0x%04X] #%u, %d dBm, queued (%u)%s", kind_name(pkt.alert_kind),
                     pkt.source_id, pkt.msg_no, rssi, static_cast<unsigned>(s_qlen),
                     (pkt.hops_flags & CC_FLAG_BACKUP) ? " BACKUP: its own floor relay did not answer" : "");
        } else {
            // The patient missed our ACK and retried: ACK again, don't queue twice
            send_patient_ack(pkt, rssi, RADIO_PRIO_CALL);
            s_stats.duplicates++;
            ESP_LOGW(TAG, "Duplicate [0x%04X] #%u re-ACKed", pkt.source_id, pkt.msg_no);
        }
        return true;
    }

    case CC_TYPE_CHECKIN: {
        if (cc_get_hops(pkt.hops_flags) != 0) {
            return false;
        }
        // ACK first (the button waits 500 ms), then note it. Not a call: nothing is queued.
        // Routine airtime: if it is held back, the button is still marked as heard.
        send_patient_ack(pkt, rssi, RADIO_PRIO_ROUTINE);
        const size_t problems_before = button_problems();
        // Older button firmware never sets the stuck flag, so for it this always says "none"
        const int stuck = (pkt.alert_kind & CC_CHECKIN_STUCK_KEY) ? ((pkt.alert_kind >> CC_CHECKIN_KEY_SHIFT) & 0x07) : 0;
        button_heard(pkt.source_id, pkt.battery_mv, rssi, (pkt.alert_kind & CC_CHECKIN_LOW_BATT) ? 1 : 0, now_us,
                     stuck);
        ESP_LOGI(TAG, "Check-in [0x%04X] #%u, %u mV%s%s, %d dBm", pkt.source_id, pkt.msg_no, pkt.battery_mv,
                 (pkt.alert_kind & CC_CHECKIN_LOW_BATT) ? " LOW" : "", stuck ? " STUCK KEY" : "", rssi);
        return button_problems() != problems_before;
    }

    case CC_TYPE_FWD:
        // A child relay on another floor handing us a call (this relay is its parent)
        if (pkt.dest_id != RELAY_ID) {
            return false;
        }
        if (!dup.contains(pkt.source_id, pkt.msg_no, now_ms)) {
            CareConnectPacket fwd = pkt;
            fwd.dest_id    = UPSTREAM_ID;
            fwd.hops_flags = cc_inc_hops(pkt.hops_flags) & (CC_FLAG_BACKUP | 0x0F);
            if (!fwdq_push(fwd, now_us)) {
                s_stats.queue_full++;
                ESP_LOGE(TAG, "Forward queue full; child relay 0x%04X will retry", pkt.reserved_rssi);
                return true;
            }
            dup.is_new_and_add(pkt.source_id, pkt.msg_no, now_ms);
            ESP_LOGI(TAG, "Carrying [0x%04X] #%u for relay 0x%04X (queue %u)", pkt.source_id, pkt.msg_no,
                     pkt.reserved_rssi, static_cast<unsigned>(s_qlen));
        }
        store_flush();   // In flash before the child relay drops it
        send_fwd_ack(pkt);
        return true;

    case CC_TYPE_HEARTBEAT:
        // A child relay checking in with us, asking for a reply
        if (pkt.dest_id == RELAY_ID && (pkt.hops_flags & CC_FLAG_ACK_REQ)) {
            CareConnectPacket ack = {};
            ack.version   = CC_PKT_VERSION;
            ack.type      = CC_TYPE_HB_ACK;
            ack.source_id = RELAY_ID;
            ack.dest_id   = pkt.source_id;
            ack.msg_no    = pkt.msg_no;
            send_frame(ack, "HB_ACK");
        }
        return false;

    default:
        return false;   // ACKs for patients, other relays' traffic, unknown types
    }
}

// ---------------------------------------------------------------------------
// Task
// ---------------------------------------------------------------------------
static void relay_task(void *pvParameters)
{
    (void)pvParameters;

    ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));

    DuplicateFilter dup_filter;
    buzzer_init();
    display_init();

    if (!radio_init()) {
        ESP_LOGE(TAG, "Failed to initialize radio! Task terminating.");
        display_clear();
        display_header("RELAY %04X", RELAY_ID);
        display_print_big(3, "RADIO FAIL");
        display_print(6, "Check SX1262 / reboot");
        display_flush();
        esp_task_wdt_delete(nullptr);
        vTaskDelete(nullptr);
        return;
    }

    radio_set_node_id(RELAY_ID);
    s_home_freq_hz = radio_frequency_hz();
    s_up_freq_hz   = (CONFIG_CC_RELAY_UPSTREAM_FREQ_HZ != 0) ? static_cast<uint32_t>(CONFIG_CC_RELAY_UPSTREAM_FREQ_HZ)
                                                             : s_home_freq_hz;
    s_hop = (s_up_freq_hz != s_home_freq_hz);
    s_home_sf = radio_sf();
    s_up_sf   = (UPSTREAM_IS_HUB && CONFIG_CC_LORA_HUB_SF != 0) ? static_cast<uint8_t>(CONFIG_CC_LORA_HUB_SF) : s_home_sf;
    s_poll    = s_hop || (s_up_sf != s_home_sf);
    if (s_up_sf != s_home_sf) {
        radio_set_sf(s_up_sf);
        s_up_toa_ms = radio_time_on_air_ms();
        radio_set_sf(s_home_sf);
    } else {
        s_up_toa_ms = radio_time_on_air_ms();
    }

    ESP_LOGI(TAG, "Relay 0x%04X on %.4f MHz SF%u -> %s 0x%04X at SF%u%s | heartbeat %d ms | hub reply at least"
             " every %d s",
             RELAY_ID, static_cast<double>(s_home_freq_hz) / 1e6, s_home_sf,
             UPSTREAM_IS_HUB ? "hub" : "parent relay", UPSTREAM_ID, s_up_sf,
             !s_hop ? "" : (UPSTREAM_IS_HUB ? " on the hub's channel" : " on another channel (one hop)"),
             CONFIG_CC_RELAY_HEARTBEAT_MS, CONFIG_CC_RELAY_HUB_CHECK_S);

    s_evt_seq = static_cast<uint16_t>(esp_random());
    cc_label_defaults(&s_labels);
    store_restore(dup_filter, esp_timer_get_time());
    if (relay_store_load_labels(&s_labels)) {
        ESP_LOGI(TAG, "Key labels v%u restored from flash", s_labels.version);
    } else {
        ESP_LOGI(TAG, "No key labels saved: factory names until the hub sends a set");
    }
    s_label_stage.version = 0;

    // First check-in a few seconds after boot so the OLED shows the hub state early
    s_next_hb_us = esp_timer_get_time() + static_cast<int64_t>(rand_range(1000, 3000)) * 1000LL;
    test_calls_init(esp_timer_get_time());

    CareConnectPacket pkt = {};
    int64_t last_display_us = esp_timer_get_time();
    relay_display_update(last_display_us);

    for (;;) {
        bool display_dirty = false;

        if (radio_receive_blocking(&pkt, RX_POLL_MS)) {
            const int16_t rssi = radio_get_last_rssi();
            display_dirty |= handle_frame(pkt, rssi, dup_filter, esp_timer_get_time());
        }

        const int64_t now_us = esp_timer_get_time();
        display_dirty |= test_calls_tick(now_us);
        display_dirty |= buttons_tick(now_us);
        display_dirty |= upstream_tick(now_us);
        store_flush();   // Confirmations, clears, test calls and button reports
        buzzer_tick(now_us);

        // Done after ACK/forward so the ~25 ms I2C flush never delays an ACK
        if (display_dirty || (now_us - last_display_us) >= DISPLAY_REFRESH_US) {
            last_display_us = now_us;
            relay_display_update(now_us);
        }

        ESP_ERROR_CHECK(esp_task_wdt_reset());
    }
}

extern "C" void role_relay_run(void)
{
    ESP_LOGI(TAG, "Starting floor relay 0x%04X...", RELAY_ID);

    BaseType_t ret = xTaskCreatePinnedToCore(relay_task, "relay_task", RELAY_TASK_STACK, nullptr,
                                             RELAY_TASK_PRIO, nullptr, tskNO_AFFINITY);
    assert(ret == pdPASS);
}
