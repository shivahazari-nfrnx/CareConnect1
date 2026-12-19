#include "role_hub_radio.h"

#include <cstdint>
#include <cstring>
#include <cinttypes>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "sdkconfig.h"

#include "careconnect_packet.h"
#include "display.h"
#include "hub_serial.h"
#include "radio_hal.h"

/*
 * Hub radio: the Heltec board on the Raspberry Pi's USB port.
 *
 *   relay --FWD--> radio --"fwd" event--> Pi (stores in SQLite) --"ACK"--> radio --FWD_ACK--> relay
 *   relay --HEARTBEAT--> radio --"hb"--> Pi --"HBACK"--> radio --HB_ACK--> relay
 *   (a FWD or HEARTBEAT with CC_FLAG_LISTEN: the relay listens after the reply, so the Pi
 *    sends that relay's pending CLEARs right then)
 *   Pi --"CLEAR"--> radio --CLEAR--> relay --CLEAR_ACK--> radio --"cleared"--> Pi
 *   Pi --"LABEL"--> radio --LABEL (38-byte frame)--> relay --LABEL_ACK--> radio --"labeled"--> Pi
 *   patient --ALERT (heard directly)--> radio --"direct"--> Pi     (no ACK: the floor relay ACKs patients)
 *
 * The radio listens at the hub-link SF (CC_LORA_HUB_SF, SF9 by default), so it
 * does not hear patient buttons directly. CLEARs go out one at a time: the next
 * waits for the relay's CLEAR_ACK (or a retry timeout), so a burst of clears to a
 * relay listening after its check-in does not collide with the relay's own replies.
 * If a CLEAR gets no answer after one retry, all of that relay's pending clears go back
 * to the Pi unsent ("why":"no_answer"): the relay has stopped listening or cannot reply.
 * Key labels (Update 11) share this queue and its rules: a LABEL is one more downlink item
 * for the relay's listen window, answered by LABEL_ACK and reported as "labeled".
 *
 * The radio never confirms a call by itself, so a relay only drops a call after
 * the Pi has saved it. If the Pi software stops, relays see their forwards go
 * unanswered and switch to "hub lost" on their own screens.
 *
 * Airtime: the radio keeps to an hourly limit (CC_RADIO_AIRTIME_*). FWD_ACKs of calls
 * may use all of it (the kind comes from the forward heard just before; unknown = call);
 * HB_ACKs, CLEARs and confirmations of button status reports only the routine share. A held-back FWD_ACK is
 * covered by the relay's retry; a held-back CLEAR is reported to the Pi as not
 * confirmed, and the Pi sends it again at the relay's next check-in.
 */

static const char *TAG = "role_hub_radio";

constexpr uint32_t    HUB_TASK_STACK = 4096;
constexpr UBaseType_t HUB_TASK_PRIO  = 5;

constexpr int     RX_POLL_MS         = 10;
constexpr int64_t STATUS_INTERVAL_US = 10000000LL;
constexpr int64_t DISPLAY_REFRESH_US = 1000000LL;

// CLEAR delivery. A relay on the SF9 hub link hears us only for about 0.9 s after its own
// frame (and after each CLEAR it hears), so: one quick retry in case a frame was lost, and if
// that gets no answer either, the relay cannot take clears now. Give up on that relay's whole
// round instead of sending the rest into a window that has closed; the Pi tries again later.
constexpr size_t   CLEAR_SLOTS          = 12;     // room for a full label set (6) plus clears
constexpr int      CLEAR_MAX_TRIES      = 2;
constexpr uint32_t CLEAR_RETRY_MIN_MS   = 400;   // a CLEAR_ACK comes back within ~0.25 s at SF9
constexpr uint32_t CLEAR_RETRY_SPAN_MS  = 200;

// One quick listen-before-talk check before each reply
constexpr uint32_t CAD_BACKOFF_MIN_MS  = 10;
constexpr uint32_t CAD_BACKOFF_SPAN_MS = 40;

struct PendingClear {
    bool     used;
    uint16_t relay;
    uint16_t src;       // CLEAR: patient (0 = all)       LABEL: label-set version
    uint8_t  kind;      // CLEAR: kind (0 = all)          LABEL: key 1..6
    uint16_t seq;
    int      tries;
    int64_t  next_us;
    bool     is_label;
    uint8_t  label[sizeof(CcLabel)];
};
static PendingClear s_clears[CLEAR_SLOTS];
static uint16_t     s_clear_seq = 0;

struct HubStats {
    uint32_t rx_frames;
    uint32_t fwd_rx;
    uint32_t direct_rx;
    uint32_t hb_rx;
    uint32_t acks_tx;
    uint32_t hbacks_tx;
    uint32_t clears_tx;     // CLEAR and LABEL frames, including retries
    uint32_t tx_fail;
    uint32_t air_held;      // Replies held back by the airtime limit
    char     last[22];
    int16_t  last_rssi;
};
static HubStats s_stats = {};

// The Pi's "ACK" names the call (patient, msg, relay) but not its kind. The kind decides the
// FWD_ACK's airtime class (calls may use the whole hourly limit, status reports only the
// routine share), so remember the kind of the last forwards heard. Not found = a call.
constexpr size_t KIND_MEMORY = 16;
struct RecentFwd { uint16_t src; uint16_t msg; uint8_t kind; bool used; };
static RecentFwd s_recent[KIND_MEMORY];
static size_t    s_recent_next = 0;

static void remember_fwd_kind(uint16_t src, uint16_t msg, uint8_t kind)
{
    for (auto &r : s_recent) {
        if (r.used && r.src == src && r.msg == msg) { r.kind = kind; return; }
    }
    s_recent[s_recent_next] = { src, msg, kind, true };
    s_recent_next = (s_recent_next + 1) % KIND_MEMORY;
}

/** @return the kind of a recent forward, or 0 if it was not heard here lately. */
static uint8_t recent_fwd_kind(uint16_t src, uint16_t msg)
{
    for (const auto &r : s_recent) {
        if (r.used && r.src == src && r.msg == msg) return r.kind;
    }
    return 0;
}

static radio_tx_result_t transmit(const CareConnectPacket &p, radio_prio_t prio = RADIO_PRIO_AUTO)
{
    if (!radio_airtime_allows(&p, prio, 0)) {
        if ((s_stats.air_held++ % 20) == 0) {
            uint32_t used = 0, limit = 0;
            radio_airtime_stats(&used, &limit, nullptr);
            ESP_LOGW(TAG, "Airtime limit: held back a reply (type %u to 0x%04X); %" PRIu32 " of %" PRIu32 " ms used",
                     p.type, p.dest_id, used, limit);
        }
        return RADIO_TX_NO_AIRTIME;
    }
    // Short listen-before-talk: the relay is waiting for this reply, so wait at most one backoff
    if (radio_channel_busy()) {
        vTaskDelay(pdMS_TO_TICKS(CAD_BACKOFF_MIN_MS + (esp_random() % CAD_BACKOFF_SPAN_MS)));
    }
    const radio_tx_result_t res = radio_send(&p, prio);
    if (res == RADIO_TX_FAILED) {
        s_stats.tx_fail++;
        ESP_LOGE(TAG, "Transmit failed (type %u to 0x%04X)", p.type, p.dest_id);
    } else if (res == RADIO_TX_NO_AIRTIME) {
        s_stats.air_held++;
    }
    radio_start_receive();  // Back to listening straight away (a relay answers a CLEAR within ms)
    return res;
}

/**
 * Tells the Pi how a queued CLEAR or LABEL ended. why = nullptr for none.
 * have: for a LABEL_ACK, the label-set version the relay now uses (-1 = not known).
 */
static void report_downlink(const PendingClear &c, bool ok, const char *why, int have = -1)
{
    if (c.is_label) {
        if (why) {
            hub_serial_emit(R"({"ev":"labeled","relay":"%04X","key":%u,"ver":%u,"ok":%s,"why":"%s"})",
                            c.relay, c.kind, c.src, ok ? "true" : "false", why);
        } else {
            hub_serial_emit(R"({"ev":"labeled","relay":"%04X","key":%u,"ver":%u,"ok":%s,"have":%d})",
                            c.relay, c.kind, c.src, ok ? "true" : "false", have);
        }
    } else if (why) {
        hub_serial_emit(R"({"ev":"cleared","relay":"%04X","src":"%04X","kind":%u,"ok":%s,"why":"%s"})",
                        c.relay, c.src, c.kind, ok ? "true" : "false", why);
    } else {
        hub_serial_emit(R"({"ev":"cleared","relay":"%04X","src":"%04X","kind":%u,"ok":%s})",
                        c.relay, c.src, c.kind, ok ? "true" : "false");
    }
}

/** Same checks as transmit(), for a 38-byte LABEL frame. */
static radio_tx_result_t transmit_ext(const CareConnectPacket &p, const uint8_t *ext)
{
    if (radio_channel_busy()) {
        vTaskDelay(pdMS_TO_TICKS(CAD_BACKOFF_MIN_MS + (esp_random() % CAD_BACKOFF_SPAN_MS)));
    }
    const radio_tx_result_t res = radio_send_ext(&p, ext, RADIO_PRIO_ROUTINE);
    if (res == RADIO_TX_FAILED) {
        s_stats.tx_fail++;
        ESP_LOGE(TAG, "Transmit failed (LABEL to 0x%04X)", p.dest_id);
    } else if (res == RADIO_TX_NO_AIRTIME) {
        s_stats.air_held++;
    }
    radio_start_receive();
    return res;
}

/** Sends a CLEAR or LABEL. If the airtime limit holds it back, the slot is freed and the Pi told. */
static void send_clear(PendingClear &c)
{
    CareConnectPacket p = {};
    p.version       = CC_PKT_VERSION;
    p.type          = c.is_label ? CC_TYPE_LABEL : CC_TYPE_CLEAR;
    p.source_id     = CC_HUB_ID;
    p.dest_id       = c.relay;
    p.msg_no        = c.seq;
    p.alert_kind    = c.kind;
    if (c.is_label) {
        p.battery_mv    = c.src;    // label-set version
    } else {
        p.reserved_rssi = c.src;    // patient
    }
    const radio_tx_result_t res = c.is_label ? transmit_ext(p, c.label) : transmit(p);
    if (res == RADIO_TX_NO_AIRTIME) {
        // The relay listens only right after its check-in, so a late frame would not be heard.
        // Hand it back: the Pi sends it again at the relay's next check-in.
        report_downlink(c, false, "airtime");
        c.used = false;
        return;
    }
    c.tries++;
    c.next_us = esp_timer_get_time() + static_cast<int64_t>(CLEAR_RETRY_MIN_MS + (esp_random() % CLEAR_RETRY_SPAN_MS)) * 1000LL;
    s_stats.clears_tx++;
}

static void handle_command(const PiCommand &cmd)
{
    CareConnectPacket p = {};
    p.version   = CC_PKT_VERSION;
    p.source_id = CC_HUB_ID;

    switch (cmd.type) {
    case PiCommand::ACK:
        p.type          = CC_TYPE_FWD_ACK;
        p.dest_id       = cmd.a;        // origin patient
        p.msg_no        = cmd.b;
        p.reserved_rssi = cmd.c;        // floor relay
        p.alert_kind    = recent_fwd_kind(cmd.a, cmd.b);
        // A confirmation of a call uses the call share of the airtime; one we cannot place is
        // treated as a call too, so a nurse call is never left unconfirmed for routine traffic
        if (transmit(p, p.alert_kind == 0 ? RADIO_PRIO_CALL : RADIO_PRIO_AUTO) != RADIO_TX_NO_AIRTIME) {
            s_stats.acks_tx++;
        }
        break;

    case PiCommand::HBACK:
        p.type    = CC_TYPE_HB_ACK;
        p.dest_id = cmd.a;
        p.msg_no  = cmd.b;
        if (transmit(p) != RADIO_TX_NO_AIRTIME) {
            s_stats.hbacks_tx++;
        }
        break;

    case PiCommand::CLEAR:
    case PiCommand::LABEL: {
        const bool is_label = (cmd.type == PiCommand::LABEL);
        PendingClear *slot = nullptr;
        for (auto &c : s_clears) {
            // A newer label for the same key replaces one not sent yet
            if (is_label && c.used && c.is_label && c.tries == 0 && c.relay == cmd.a && c.kind == cmd.c) {
                report_downlink(c, false, "replaced");
                slot = &c;
                break;
            }
        }
        for (auto &c : s_clears) {
            if (slot) break;
            if (!c.used) { slot = &c; break; }
        }
        if (!slot) {
            // Oldest pending item gives way; report it as not confirmed
            slot = &s_clears[0];
            report_downlink(*slot, false, nullptr);
        }
        // Sent by clears_tick, after any item that is still waiting for its answer.
        // CLEAR: a = relay, b = patient, c = kind.   LABEL: a = relay, b = version, c = key.
        *slot = {};
        slot->used     = true;
        slot->relay    = cmd.a;
        slot->src      = cmd.b;
        slot->kind     = static_cast<uint8_t>(cmd.c);
        slot->seq      = ++s_clear_seq;
        slot->is_label = is_label;
        if (is_label) {
            memcpy(slot->label, cmd.label, sizeof(slot->label));
        }
        break;
    }
    }
}

/** A relay did not answer a CLEAR (twice): hand back all its pending clears, unsent. */
static void give_up_round(uint16_t relay)
{
    int n = 0;
    for (auto &c : s_clears) {
        if (!c.used || c.relay != relay) {
            continue;
        }
        report_downlink(c, false, "no_answer");
        c.used = false;
        n++;
    }
    ESP_LOGW(TAG, "Relay %04X did not answer a CLEAR; %d clear(s) handed back to the Pi", relay, n);
}

static void clears_tick(int64_t now_us)
{
    // One clear in flight at a time: wait for its CLEAR_ACK or its retry time
    PendingClear *next = nullptr;
    for (auto &c : s_clears) {
        if (!c.used) {
            continue;
        }
        if (c.tries > 0 && now_us < c.next_us) {
            return;
        }
        if (c.tries >= CLEAR_MAX_TRIES) {
            give_up_round(c.relay);
            return;     // the next round (another relay's) starts on the next tick
        }
        // Oldest first (sequence numbers may wrap)
        if (!next || static_cast<int16_t>(c.seq - next->seq) < 0) {
            next = &c;
        }
    }
    if (next) {
        send_clear(*next);
    }
}

static void handle_frame(const CareConnectPacket &pkt, int16_t rssi)
{
    if (pkt.version != CC_PKT_VERSION) {
        return;
    }
    s_stats.rx_frames++;

    switch (pkt.type) {
    case CC_TYPE_FWD:
        if (pkt.dest_id != CC_HUB_ID) {
            return;     // A child relay's handover to its parent; the parent will forward it
        }
        s_stats.fwd_rx++;
        remember_fwd_kind(pkt.source_id, pkt.msg_no, pkt.alert_kind);
        hub_serial_emit("{\"ev\":\"fwd\",\"src\":\"%04X\",\"msg\":%u,\"kind\":%u,\"hops\":%u,\"via\":\"%04X\","
                        "\"batt\":%u,\"rssi\":%d,\"backup\":%s,\"listen\":%s}",
                        pkt.source_id, pkt.msg_no, pkt.alert_kind, cc_get_hops(pkt.hops_flags), pkt.reserved_rssi,
                        pkt.battery_mv, rssi, (pkt.hops_flags & CC_FLAG_BACKUP) ? "true" : "false",
                        (pkt.hops_flags & CC_FLAG_LISTEN) ? "true" : "false");
        snprintf(s_stats.last, sizeof(s_stats.last), "FWD %04X %.5s %04X", pkt.source_id,
                 cc_alert_kind_name(pkt.alert_kind), pkt.reserved_rssi);
        s_stats.last_rssi = rssi;
        break;

    case CC_TYPE_ALERT:
        if (cc_get_hops(pkt.hops_flags) != 0) {
            return;
        }
        s_stats.direct_rx++;
        hub_serial_emit("{\"ev\":\"direct\",\"src\":\"%04X\",\"msg\":%u,\"kind\":%u,\"batt\":%u,\"rssi\":%d,"
                        "\"backup\":%s}",
                        pkt.source_id, pkt.msg_no, pkt.alert_kind, pkt.battery_mv, rssi,
                        (pkt.hops_flags & CC_FLAG_BACKUP) ? "true" : "false");
        snprintf(s_stats.last, sizeof(s_stats.last), "DIR %04X %.9s", pkt.source_id,
                 cc_alert_kind_name(pkt.alert_kind));
        s_stats.last_rssi = rssi;
        break;

    case CC_TYPE_HEARTBEAT:
        if (pkt.dest_id != CC_HUB_ID) {
            return;
        }
        s_stats.hb_rx++;
        // poll/listen tell the Pi when the relay can hear clears (SF9 hub link: only right after this)
        hub_serial_emit("{\"ev\":\"hb\",\"relay\":\"%04X\",\"seq\":%u,\"queue\":%u,\"open\":%u,\"up_min\":%u,"
                        "\"rssi\":%d,\"ack\":%s,\"listen\":%s,\"poll\":%s}",
                        pkt.source_id, pkt.msg_no, pkt.alert_kind, pkt.reserved_rssi, pkt.battery_mv, rssi,
                        (pkt.hops_flags & CC_FLAG_ACK_REQ) ? "true" : "false",
                        (pkt.hops_flags & CC_FLAG_LISTEN) ? "true" : "false",
                        (pkt.hops_flags & CC_FLAG_POLL) ? "true" : "false");
        snprintf(s_stats.last, sizeof(s_stats.last), "HB  %04X q%u", pkt.source_id, pkt.alert_kind);
        s_stats.last_rssi = rssi;
        break;

    case CC_TYPE_CLEAR_ACK:
    case CC_TYPE_LABEL_ACK:
        if (pkt.dest_id != CC_HUB_ID) {
            return;
        }
        for (auto &c : s_clears) {
            if (c.used && c.relay == pkt.source_id && c.seq == pkt.msg_no &&
                c.is_label == (pkt.type == CC_TYPE_LABEL_ACK)) {
                report_downlink(c, true, nullptr, c.is_label ? static_cast<int>(pkt.reserved_rssi) : -1);
                c.used = false;
            }
        }
        break;

    default:
        break;  // Patient ACKs, our own replies heard back, other floors' traffic
    }
}

static void draw_display(int64_t now_us)
{
    const uint32_t up_s = static_cast<uint32_t>(now_us / 1000000LL);
    display_clear();
    display_header("HUB RADIO %04X", CC_HUB_ID);
    const uint32_t air_pm = radio_airtime_permille();
    display_print(1, "%.4f SF%u Air%" PRIu32 ".%" PRIu32 "%%", static_cast<double>(radio_frequency_hz()) / 1e6,
                  radio_sf(), air_pm / 10, air_pm % 10);
    if (hub_serial_pi_connected()) {
        display_print(2, "Pi: OK   up %02" PRIu32 ":%02" PRIu32, up_s / 3600, (up_s / 60) % 60);
    } else {
        display_print_inverted(2, "Pi: NOT CONNECTED");
    }
    display_print(3, "FWD %" PRIu32 " DIR %" PRIu32 " HB %" PRIu32, s_stats.fwd_rx, s_stats.direct_rx, s_stats.hb_rx);
    display_print(4, "ACK %" PRIu32 " HBA %" PRIu32 " CLR %" PRIu32, s_stats.acks_tx, s_stats.hbacks_tx,
                  s_stats.clears_tx);
    if (s_stats.last[0]) {
        display_print(5, "%s", s_stats.last);
        display_print(6, "  %d dBm", s_stats.last_rssi);
    }
    uint32_t bad_sig = 0, replayed = 0;
    radio_auth_stats(&bad_sig, &replayed);
    if (bad_sig + replayed > 0) {
        display_print_inverted(7, "Fake/replay %" PRIu32 "/%" PRIu32, bad_sig, replayed);
    } else {
        display_print(7, "Bad lines %" PRIu32 " TXerr %" PRIu32, hub_serial_bad_lines(), s_stats.tx_fail);
    }
    display_flush();
}

static void hub_task(void *pvParameters)
{
    (void)pvParameters;

    ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));
    display_init();
    hub_serial_start();

    if (!radio_init()) {
        ESP_LOGE(TAG, "Failed to initialize radio! Task terminating.");
        hub_serial_emit("{\"ev\":\"error\",\"what\":\"radio init failed\"}");
        display_clear();
        display_header("HUB RADIO %04X", CC_HUB_ID);
        display_print_big(3, "RADIO FAIL");
        display_flush();
        esp_task_wdt_delete(nullptr);
        vTaskDelete(nullptr);
        return;
    }

    radio_set_node_id(CC_HUB_ID);
    if (CONFIG_CC_LORA_HUB_SF != 0 && !radio_set_sf(CONFIG_CC_LORA_HUB_SF)) {
        hub_serial_emit("{\"ev\":\"error\",\"what\":\"could not set hub link SF\"}");
    }
    ESP_LOGI(TAG, "Listening at %.4f MHz SF%u (hub link), %u ms per frame", static_cast<double>(radio_frequency_hz()) / 1e6,
             radio_sf(), static_cast<unsigned>(radio_time_on_air_ms()));
    hub_serial_emit("{\"ev\":\"boot\",\"radio\":\"%04X\",\"freq\":%" PRIu32 ",\"sf\":%u}",
                    CC_HUB_ID, radio_frequency_hz(), radio_sf());

    CareConnectPacket pkt = {};
    int64_t last_status_us = 0;
    int64_t last_display_us = 0;

    for (;;) {
        // Pi replies first: a relay is waiting for each one
        PiCommand cmd;
        while (hub_serial_poll(&cmd)) {
            handle_command(cmd);
        }

        if (radio_receive_blocking(&pkt, RX_POLL_MS)) {
            handle_frame(pkt, radio_get_last_rssi());
        }

        const int64_t now_us = esp_timer_get_time();
        clears_tick(now_us);

        if (now_us - last_status_us >= STATUS_INTERVAL_US) {
            last_status_us = now_us;
            uint32_t bad_sig = 0, replayed = 0, air_ms = 0, air_limit_ms = 0;
            radio_auth_stats(&bad_sig, &replayed);
            radio_airtime_stats(&air_ms, &air_limit_ms, nullptr);
            hub_serial_emit("{\"ev\":\"status\",\"radio\":\"%04X\",\"uptime\":%" PRIu32 ",\"rx\":%" PRIu32
                            ",\"fwd\":%" PRIu32 ",\"direct\":%" PRIu32 ",\"hb\":%" PRIu32 ",\"acks\":%" PRIu32
                            ",\"bad_lines\":%" PRIu32 ",\"tx_fail\":%" PRIu32 ",\"bad_sig\":%" PRIu32
                            ",\"replayed\":%" PRIu32 ",\"air_ms\":%" PRIu32 ",\"air_limit_ms\":%" PRIu32
                            ",\"air_held\":%" PRIu32 "}",
                            CC_HUB_ID, static_cast<uint32_t>(now_us / 1000000LL), s_stats.rx_frames,
                            s_stats.fwd_rx, s_stats.direct_rx, s_stats.hb_rx, s_stats.acks_tx,
                            hub_serial_bad_lines(), s_stats.tx_fail, bad_sig, replayed, air_ms, air_limit_ms,
                            s_stats.air_held);
        }
        if (now_us - last_display_us >= DISPLAY_REFRESH_US) {
            last_display_us = now_us;
            draw_display(now_us);
        }

        ESP_ERROR_CHECK(esp_task_wdt_reset());
    }
}

extern "C" void role_hub_radio_run(void)
{
    ESP_LOGI(TAG, "Starting hub radio 0x%04X...", CC_HUB_ID);
    BaseType_t ret = xTaskCreatePinnedToCore(hub_task, "hub_radio", HUB_TASK_STACK, nullptr, HUB_TASK_PRIO,
                                             nullptr, tskNO_AFFINITY);
    assert(ret == pdPASS);
}
