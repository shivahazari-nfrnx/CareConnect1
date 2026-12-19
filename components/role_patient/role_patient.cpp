#include "role_patient.h"

#include <cstdint>
#include <cinttypes>
#include <cstring>
#include <ctime>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "careconnect_packet.h"
#include "display.h"
#include "radio_hal.h"

static const char *TAG = "role_patient";

// Counter stored in RTC slow memory; retains value across deep sleep cycles
RTC_DATA_ATTR static uint16_t msg_counter = 0;

/*
 * Automatic test calls (CONFIG_CC_PATIENT_AUTOTEST_S > 0, test only): the timer wake sends a
 * call instead of a check-in, cycling keys 2..6. Counts survive deep sleep (RTC memory) and
 * restart at power-on. "First" is the msg number of the first test call, so the Pi's loss
 * report can be compared with these numbers.
 */
struct AutoTestStats {
    uint32_t sent;          // test calls made
    uint32_t ok;            // confirmed by the own floor's relay
    uint32_t backup;        // confirmed only on the backup channel
    uint32_t failed;        // not confirmed by any relay
    uint32_t tries;         // radio attempts for all of them (retries show interference)
    uint16_t first_msg;
    uint8_t  next_key;
};
RTC_DATA_ATTR static AutoTestStats s_auto = {};
static int s_last_attempt = 0;     // attempt that got the ACK (or the last one tried)

/*
 * Stuck keys. A key line that stays HIGH with nothing pressed (stuck switch, short, flux) used to
 * wake the button again straight after every call: on 19 Dec board 1003 sent a NURSE call every
 * 5 s for 13 minutes and filled its relay's queue. Now a key still HIGH STUCK_DETECT_MS after a
 * wake is marked stuck: the button reports it once in a check-in, leaves that key out of its wake
 * sources, and looks again every STUCK_RECHECK_S. When it reads LOW it is back in use (another
 * check-in says so). The call that started it was already sent: a press is never lost.
 */
constexpr int      STUCK_DETECT_MS  = 10000;   // longer than any real press, even a held one
constexpr uint32_t STUCK_RECHECK_S  = 60;
RTC_DATA_ATTR static uint8_t  s_stuck_mask = 0;     // bit k-1: key k is stuck
RTC_DATA_ATTR static bool     s_recheck = false;    // the timer wake is only a stuck-key re-check
RTC_DATA_ATTR static uint32_t s_planned_wake_s = 0; // when the normal timer wake (check-in / test call) is due
static uint32_t rtc_now_s() { return static_cast<uint32_t>(time(nullptr)); }  // keeps running in deep sleep

#if CONFIG_CC_PATIENT_AUTOTEST_S > 0
#if CONFIG_CC_PATIENT_AUTOTEST_EMERGENCY
constexpr uint8_t AT_FIRST_KEY = 1;
#else
constexpr uint8_t AT_FIRST_KEY = 2;    // no emergency alarms during the test
#endif
#endif

#if CONFIG_CC_PATIENT_AUTOTEST_RANDOM
/*
 * Random test calls (-AutoTest <s> -Random): quiet single calls, bursts and long silences, see
 * autotest_random.h. The state lives in RTC memory, so bursts and the hourly cap carry on across
 * deep sleep. Time is the system clock, which keeps running in deep sleep (starts at 0 at power-on).
 */
#include "autotest_random.h"

RTC_DATA_ATTR static AtRandomState s_rand = {};

constexpr AtRandomCfg AT_CFG = {
    /* mean_quiet_s    */ CONFIG_CC_PATIENT_AUTOTEST_S,
    /* min_quiet_s     */ 15,
    /* burst_pct       */ CONFIG_CC_PATIENT_AUTOTEST_BURST_PCT,
    /* burst_min       */ 3,
    /* burst_max       */ CONFIG_CC_PATIENT_AUTOTEST_BURST_MAX,
    /* burst_gap_max_s */ CONFIG_CC_PATIENT_AUTOTEST_BURST_GAP_S,
    /* lull_pct        */ CONFIG_CC_PATIENT_AUTOTEST_LULL_PCT,
    /* lull_min_s      */ 20 * 60,
    /* lull_max_s      */ 40 * 60,
    /* max_gap_s       */ 40 * 60,    // the relay reports a button silent for 50 min as NO SIGNAL
    /* max_per_hour    */ CONFIG_CC_PATIENT_AUTOTEST_MAX_PER_HOUR,
};

static uint32_t at_rnd() { return esp_random(); }
static uint32_t at_now_s() { return static_cast<uint32_t>(time(nullptr)); }
#endif

/*
 * Keys (Update 11): six keys, key n sends a call of kind n. What a key means (name, icon,
 * urgent or not) is the floor's label set, set by staff on the dashboard. It reaches the
 * button over LoRa: every call and check-in reports the version the button has, and when
 * the relay has a newer one it says so in its ACK and sends the six labels straight after.
 * The button saves them in flash and shows them on the OLED. Key 1 is always EMERGENCY.
 * A key that staff have not set up still sends its call (a press is never lost); the
 * screen says "not set up" and the dashboard shows it as KEY 5 / KEY 6.
 */

// Check-in: the button wakes this often (counted from its last wake) and tells its relay it is alive
constexpr uint64_t CHECKIN_TIMER_US = static_cast<uint64_t>(CONFIG_CC_PATIENT_CHECKIN_MIN) * 60ULL * 1000000ULL;
constexpr int      CHECKIN_TRIES    = 3;

// Patient device ID (menuconfig: CC_PATIENT_ID). Every bed's button needs its own.
constexpr uint16_t PATIENT_ID = CONFIG_CC_PATIENT_ID;

// ACK / retry policy. One 14-byte frame is ~46 ms on air at SF7 (~165 ms at SF9), so a
// 500 ms window covers the relay's turnaround plus the ACK itself. Random backoff
// between attempts avoids colliding with the relay's heartbeat/forward twice in a row.
constexpr int      PRIMARY_TRIES   = CONFIG_CC_PATIENT_PRIMARY_TRIES;
#if CONFIG_CC_PATIENT_BACKUP_FREQ_HZ != 0
constexpr int      BACKUP_TRIES    = CONFIG_CC_PATIENT_BACKUP_TRIES;
#endif
constexpr int      ACK_TIMEOUT_MS  = 500;
constexpr uint32_t BACKOFF_MIN_MS  = 100;
constexpr uint32_t BACKOFF_SPAN_MS = 300;

// Emergency calls retry sooner, so the most urgent alerts get through first
constexpr uint32_t URGENT_BACKOFF_MIN_MS  = 50;
constexpr uint32_t URGENT_BACKOFF_SPAN_MS = 150;

// Listen before talk: check for channel activity before each transmit
constexpr int      CAD_MAX_CHECKS      = 5;
constexpr uint32_t CAD_BACKOFF_MIN_MS  = 20;
constexpr uint32_t CAD_BACKOFF_SPAN_MS = 60;

// Minimum time the OLED result stays readable before the node sleeps
constexpr int64_t DISPLAY_HOLD_MS = 2500;

// Key n is KEY_PINS[n - 1]; -1 = not fitted
static const int KEY_PINS[CC_KEYS] = {
    CONFIG_CC_BTN_EMERGENCY, CONFIG_CC_BTN_NURSE, CONFIG_CC_BTN_FOOD, CONFIG_CC_BTN_CLEANER,
    CONFIG_CC_BTN_KEY5, CONFIG_CC_BTN_KEY6,
};

// Labels: after an ACK that says labels follow, how long to listen for all of them
constexpr int LABEL_FRAME_WAIT_MS = 150;     // per frame: ~62 ms on air at SF7, plus the relay's gap

constexpr int64_t SYNC_HOLD_US = 3000000LL;  // keys 2 + 3 held this long: fetch the labels again

static CcLabelSet s_labels;
static uint8_t    s_status_row = 5;          // OLED row for "try n/m" and results (7 on the key list)
static bool       s_labels_new = false;      // A new set arrived during this wake

static const char *NVS_NS  = "cc_patient";
static const char *NVS_LBL = "labels";
constexpr uint8_t  LABELS_FORMAT = 1;

static void labels_load(void)
{
    cc_label_defaults(&s_labels);
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        if (nvs_flash_erase() == ESP_OK) err = nvs_flash_init();
    }
    nvs_handle_t h;
    if (err != ESP_OK || nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;     // Nothing saved yet: factory names
    }
    uint8_t buf[1 + sizeof(CcLabelSet)];
    size_t len = sizeof(buf);
    if (nvs_get_blob(h, NVS_LBL, buf, &len) == ESP_OK && len == sizeof(buf) && buf[0] == LABELS_FORMAT) {
        memcpy(&s_labels, buf + 1, sizeof(s_labels));
    }
    nvs_close(h);
}

static bool labels_save(const CcLabelSet &set)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    uint8_t buf[1 + sizeof(CcLabelSet)];
    buf[0] = LABELS_FORMAT;
    memcpy(buf + 1, &set, sizeof(set));
    const bool ok = nvs_set_blob(h, NVS_LBL, buf, sizeof(buf)) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

static const char *key_name(uint8_t key, char out[CC_LABEL_TEXT_LEN + 1])
{
    return cc_label_text(s_labels.keys[key - 1], key, out);
}

static bool key_urgent(uint8_t key)
{
    return key == CC_ALERT_EMERGENCY || (key >= 1 && key <= CC_KEYS && (s_labels.keys[key - 1].flags & CC_LABEL_URGENT));
}

/** Big icon and name of one key, rows 2..3 (a name over 8 characters uses the small font). */
static void draw_key_big(uint8_t key)
{
    char name[CC_LABEL_TEXT_LEN + 1];
    key_name(key, name);
    const CcLabel &l = s_labels.keys[key - 1];
    if (strlen(name) <= 8) {
        display_print_big(2, "%s", name);
        display_icon(2, 0, l.icon, true);
    } else {
        display_print(2, "  %s", name);
        display_icon(2, 0, l.icon, false);
    }
    if (!(l.flags & CC_LABEL_ENABLED)) {
        display_print(4, "(key not set up)");
    }
}

/** Ready screen: what each fitted key does, with its icon. */
static void draw_key_list(void)
{
    for (uint8_t k = 1; k <= CC_KEYS; ++k) {
        char name[CC_LABEL_TEXT_LEN + 1];
        const CcLabel &l = s_labels.keys[k - 1];
        if (KEY_PINS[k - 1] < 0) {
            display_print(k, "  %u (no key)", k);
            continue;
        }
        display_print(k, "  %u %-12s%s", k, key_name(k, name), (l.flags & CC_LABEL_ENABLED) ? "" : " -");
        display_icon(k, 0, l.icon, false);
    }
}

/**
 * @brief After an ACK with CC_FLAG_LABELS: receive the relay's label frames and save the set.
 * The set is used only when every key arrived, so the button never mixes two versions.
 */
static void receive_labels(const CareConnectPacket &ack)
{
    const int count = ack.hops_flags & 0x0F;
    CcLabelSet set = s_labels;
    uint16_t ver = 0;
    uint8_t mask = 0;
    const int64_t deadline_us = esp_timer_get_time() + static_cast<int64_t>(count * LABEL_FRAME_WAIT_MS) * 1000LL;
    CareConnectPacket rx = {};
    while (mask != (1u << CC_KEYS) - 1) {
        const int64_t left_ms = (deadline_us - esp_timer_get_time()) / 1000LL;
        if (left_ms <= 0 || !radio_receive_blocking(&rx, static_cast<int>(left_ms))) {
            break;
        }
        CcLabel l;
        if (rx.type != CC_TYPE_LABEL || rx.dest_id != PATIENT_ID || rx.source_id != ack.source_id ||
            rx.alert_kind < 1 || rx.alert_kind > CC_KEYS || rx.battery_mv == 0 || !radio_last_ext(&l)) {
            radio_start_receive();
            continue;
        }
        if (ver != rx.battery_mv) {     // first frame, or the relay moved on: start again
            ver = rx.battery_mv;
            mask = 0;
        }
        set.keys[rx.alert_kind - 1] = l;
        mask |= static_cast<uint8_t>(1u << (rx.alert_kind - 1));
    }
    if (mask != (1u << CC_KEYS) - 1) {
        ESP_LOGW(TAG, "Labels: got %d of %d frames; keeping v%u, will ask again next time",
                 __builtin_popcount(mask), CC_KEYS, s_labels.version);
        return;
    }
    set.version = ver;
    set.keys[0].flags |= CC_LABEL_ENABLED | CC_LABEL_URGENT;
    if (memcmp(&set, &s_labels, sizeof(set)) == 0) {
        ESP_LOGI(TAG, "Key labels v%u from relay %04X: already have them", ver, ack.source_id);
        return;     // the staff gesture asked again: nothing new, no flash write
    }
    const bool saved = labels_save(set);
    ESP_LOGI(TAG, "Key labels v%u from relay %04X%s (had v%u)", ver, ack.source_id,
             saved ? ", saved" : ", NOT saved to flash", s_labels.version);
    s_labels = set;
    s_labels_new = true;
}

/**
 * @brief Battery voltage in mV, or 0 when no battery input is configured or the reading fails.
 *
 * Reads the battery through a resistor divider on an ADC pin (8 samples, calibrated),
 * switching the divider on with an optional control pin first so it draws no current
 * during sleep. Heltec V3: battery on GPIO 1, divider 390k/100k (x4.9), control GPIO 37.
 */
static uint16_t read_battery_mv(void)
{
#if CONFIG_CC_PATIENT_BATT_ADC_GPIO >= 0
    adc_unit_t unit;
    adc_channel_t chan;
    if (adc_oneshot_io_to_channel(CONFIG_CC_PATIENT_BATT_ADC_GPIO, &unit, &chan) != ESP_OK) {
        ESP_LOGE(TAG, "GPIO %d is not an ADC pin; battery not measured", CONFIG_CC_PATIENT_BATT_ADC_GPIO);
        return 0;
    }

#if CONFIG_CC_PATIENT_BATT_CTRL_GPIO >= 0
    const gpio_num_t ctrl = static_cast<gpio_num_t>(CONFIG_CC_PATIENT_BATT_CTRL_GPIO);
    gpio_reset_pin(ctrl);
    gpio_set_direction(ctrl, GPIO_MODE_OUTPUT);
    gpio_set_level(ctrl, CONFIG_CC_PATIENT_BATT_CTRL_ON_LEVEL);
    vTaskDelay(pdMS_TO_TICKS(10));   // Let the divider settle
#endif

    adc_oneshot_unit_handle_t adc = nullptr;
    adc_oneshot_unit_init_cfg_t unit_cfg = {};
    unit_cfg.unit_id  = unit;
    unit_cfg.ulp_mode = ADC_ULP_MODE_DISABLE;
    uint32_t mv = 0;
    if (adc_oneshot_new_unit(&unit_cfg, &adc) == ESP_OK) {
        adc_oneshot_chan_cfg_t chan_cfg = {};
        chan_cfg.atten    = ADC_ATTEN_DB_12;
        chan_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
        adc_oneshot_config_channel(adc, chan, &chan_cfg);

        adc_cali_handle_t cali = nullptr;
        adc_cali_curve_fitting_config_t cali_cfg = {};
        cali_cfg.unit_id  = unit;
        cali_cfg.chan     = chan;
        cali_cfg.atten    = ADC_ATTEN_DB_12;
        cali_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
        const bool calibrated = adc_cali_create_scheme_curve_fitting(&cali_cfg, &cali) == ESP_OK;

        constexpr int SAMPLES = 8;
        int good = 0;
        for (int i = 0; i < SAMPLES; ++i) {
            int raw = 0, pin_mv = 0;
            if (adc_oneshot_read(adc, chan, &raw) != ESP_OK) {
                continue;
            }
            if (!calibrated || adc_cali_raw_to_voltage(cali, raw, &pin_mv) != ESP_OK) {
                pin_mv = raw * 3100 / 4095;    // Uncalibrated estimate
            }
            mv += static_cast<uint32_t>(pin_mv);
            good++;
        }
        mv = good ? (mv / good) * CONFIG_CC_PATIENT_BATT_DIVIDER_X1000 / 1000U : 0;

        if (calibrated) {
            adc_cali_delete_scheme_curve_fitting(cali);
        }
        adc_oneshot_del_unit(adc);
    }

#if CONFIG_CC_PATIENT_BATT_CTRL_GPIO >= 0
    gpio_set_level(ctrl, !CONFIG_CC_PATIENT_BATT_CTRL_ON_LEVEL);
#endif
    ESP_LOGI(TAG, "Battery %" PRIu32 " mV", mv);
    return static_cast<uint16_t>(mv > 0xFFFF ? 0xFFFF : mv);
#else
    return 0;   // Not measured (USB-powered dev board)
#endif
}

// A cell that still runs the board reads 2.8-4.25 V. Below: no cell, or the battery switch is off and
// the board runs on USB (the ADC floats). Above: the ADC sees the USB charger. Neither is "low".
constexpr uint16_t BATT_NO_CELL_MV   = 2800;
constexpr uint16_t BATT_EXT_POWER_MV = 4250;

static bool battery_low(uint16_t mv)
{
    return mv >= BATT_NO_CELL_MV && mv <= BATT_EXT_POWER_MV && mv < CONFIG_CC_PATIENT_LOW_BATT_MV;
}

/**
 * @brief Initialize pins and configure RTC pull-down resistors for deep sleep.
 */
static void init_button_gpio(void)
{
    for (const int p : KEY_PINS) {
        const gpio_num_t pin = static_cast<gpio_num_t>(p);
        if (p >= 0 && rtc_gpio_is_valid_gpio(pin)) {
            rtc_gpio_init(pin);
            rtc_gpio_set_direction(pin, RTC_GPIO_MODE_INPUT_ONLY);
            rtc_gpio_pulldown_en(pin);
            rtc_gpio_pullup_dis(pin);
        }
    }
}

/** @brief Keys whose line reads HIGH right now (bit k-1 = key k). */
static uint8_t keys_high_now(void)
{
    uint8_t mask = 0;
    for (uint8_t k = 1; k <= CC_KEYS; ++k) {
        const int pin = KEY_PINS[k - 1];
        // Read from the RTC IO subsystem directly (the pins are routed through the RTC IO MUX)
        if (pin >= 0 && rtc_gpio_get_level(static_cast<gpio_num_t>(pin)) == 1) {
            mask |= static_cast<uint8_t>(1u << (k - 1));
        }
    }
    return mask;
}

/**
 * @brief Wait until all buttons are physically released (LOW) before sleeping.
 *
 * Keys already known to be stuck are not waited for. After 3 s the levels are logged; a key
 * still HIGH after STUCK_DETECT_MS is returned as newly stuck.
 * @return keys still HIGH at the end (bit k-1 = key k), 0 when all are released.
 */
static uint8_t wait_for_all_buttons_released(void)
{
    ESP_LOGI(TAG, "Checking button levels...");

    int stable_low_count = 0;
    const int warn_cycles = 150;                        // ~3 s
    const int max_wait_cycles = STUCK_DETECT_MS / 20;
    uint8_t high = 0;

    for (int cycles = 0; cycles < max_wait_cycles; ++cycles) {
        high = keys_high_now() & static_cast<uint8_t>(~s_stuck_mask);
        if (!high) {
            stable_low_count++;
            if (stable_low_count >= 3) { // Stable LOW for ~60ms
                ESP_LOGI(TAG, "All buttons LOW (released and debounced)%s.", s_stuck_mask ? ", except the stuck key" : "");
                return 0;
            }
        } else {
            stable_low_count = 0;
        }
        if (cycles == warn_cycles) {
            ESP_LOGW(TAG, "WARNING: Button pin still HIGH after 3s. Current RTC levels:");
            for (const int pin : KEY_PINS) {
                if (pin >= 0) {
                    ESP_LOGW(TAG, "  GPIO %d = %lu", pin, (unsigned long)rtc_gpio_get_level(static_cast<gpio_num_t>(pin)));
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return high;
}

/**
 * @brief Listen for an ACK from the relay matching msg_no.
 *
 * Packets that are not our ACK (other patients' alerts, relay forwards and
 * heartbeats) are ignored and listening continues until the deadline.
 */
static bool wait_for_ack(uint16_t msg_no, int timeout_ms, CareConnectPacket* ack_out)
{
    const int64_t deadline_us = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
    CareConnectPacket rx = {};

    for (;;) {
        const int64_t remaining_ms = (deadline_us - esp_timer_get_time()) / 1000LL;
        if (remaining_ms <= 0) {
            return false;
        }
        if (!radio_receive_blocking(&rx, static_cast<int>(remaining_ms))) {
            return false;
        }
        if (rx.type == CC_TYPE_ACK && rx.dest_id == PATIENT_ID && rx.msg_no == msg_no) {
            if (rx.hops_flags & CC_FLAG_LABELS) {
                radio_start_receive();  // The first label frame follows within ~20 ms
            }
            ESP_LOGI(TAG, "ACK received from [0x%04X] for Msg #%u (relay saw us at %d dBm, we hear relay at %d dBm)",
                     rx.source_id, rx.msg_no, static_cast<int16_t>(rx.reserved_rssi), radio_get_last_rssi());
            *ack_out = rx;
            return true;
        }
        radio_start_receive(); // Not ours — keep listening
    }
}

/**
 * @brief Wait for a quiet channel before transmitting (listen before talk).
 *
 * If the channel stays busy after CAD_MAX_CHECKS, transmit anyway: a late call
 * is better than a dropped one, and the ACK retry logic still applies.
 */
static void wait_for_clear_channel(void)
{
    for (int check = 1; check <= CAD_MAX_CHECKS; ++check) {
        if (!radio_channel_busy()) {
            return;
        }
        const uint32_t wait_ms = CAD_BACKOFF_MIN_MS + (esp_random() % CAD_BACKOFF_SPAN_MS);
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
    ESP_LOGW(TAG, "Channel still busy after %d checks, sending anyway", CAD_MAX_CHECKS);
}

/**
 * @brief Transmit an alert and retry with the same msg_no until a relay ACKs it.
 *
 * Retries reuse msg_no so the relay's DuplicateFilter forwards the alert only
 * once, while still ACKing every copy it hears. The same msg_no is kept on the
 * backup channel too, so the hub stores the call once even if both relays got it.
 */
static bool send_alert_with_ack(const CareConnectPacket* pkt, CareConnectPacket* ack_out, int max_attempts,
                                const char *where)
{
    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
        s_last_attempt = attempt;
        display_print(s_status_row, "%s try %d/%d", where, attempt, max_attempts);
        display_flush();

        wait_for_clear_channel();

        // No logging or display updates between TX and RX: the relay's ACK starts within milliseconds
        const bool tx_ok = radio_transmit(pkt);
        const bool acked = tx_ok && wait_for_ack(pkt->msg_no, ACK_TIMEOUT_MS, ack_out);

        if (acked) {
            if (ack_out->hops_flags & CC_FLAG_LABELS) {
                receive_labels(*ack_out);
            }
            ESP_LOGI(TAG, "Alert Msg #%u delivered on %s attempt %d/%d", pkt->msg_no, where, attempt, max_attempts);
            return true;
        }

        ESP_LOGW(TAG, "%s attempt %d/%d for Msg #%u: %s", where, attempt, max_attempts, pkt->msg_no,
                 tx_ok ? "no ACK" : "TX failed");

        if (attempt < max_attempts) {
            const bool urgent = (pkt->type == CC_TYPE_ALERT && key_urgent(pkt->alert_kind));
            const uint32_t backoff_min  = urgent ? URGENT_BACKOFF_MIN_MS  : BACKOFF_MIN_MS;
            const uint32_t backoff_span = urgent ? URGENT_BACKOFF_SPAN_MS : BACKOFF_SPAN_MS;
            const uint32_t backoff_ms = backoff_min + (esp_random() % backoff_span);
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
        }
    }
    return false;
}

/**
 * @brief Check in with the own floor's relay: battery, label version and any stuck key.
 * @param label_sync  staff gesture: ask the relay for the whole label set
 * @param ui_on       the OLED is on (show the result)
 */
static void send_checkin(bool label_sync, bool ui_on)
{
    if (!radio_init()) {
        ESP_LOGE(TAG, "Radio initialization failed! Check-in skipped.");
        return;
    }
    radio_set_node_id(PATIENT_ID);
    msg_counter++;
    CareConnectPacket pkt = {};
    pkt.version       = CC_PKT_VERSION;
    pkt.type          = CC_TYPE_CHECKIN;
    pkt.source_id     = PATIENT_ID;
    pkt.dest_id       = CC_DEST_GATEWAY;
    pkt.msg_no        = msg_counter;
    pkt.battery_mv    = read_battery_mv();
    pkt.alert_kind    = battery_low(pkt.battery_mv) ? CC_CHECKIN_LOW_BATT : 0;
    if (s_stuck_mask) {
        // The lowest stuck key; the relay shows it and reports STUCK KEY to the hub
        const uint8_t key = static_cast<uint8_t>(__builtin_ctz(s_stuck_mask) + 1);
        pkt.alert_kind |= CC_CHECKIN_STUCK_KEY | static_cast<uint8_t>(key << CC_CHECKIN_KEY_SHIFT);
    }
    pkt.reserved_rssi = label_sync ? 0 : s_labels.version;   // 0: "send me everything"
#if CONFIG_CC_PATIENT_PRIMARY_FREQ_HZ != 0
    radio_set_frequency(CONFIG_CC_PATIENT_PRIMARY_FREQ_HZ);
#endif
    // Own floor only: if this floor's relay is down, the hub already shows it offline
    CareConnectPacket ack = {};
    if (send_alert_with_ack(&pkt, &ack, CHECKIN_TRIES, "Check-in")) {
        ESP_LOGI(TAG, "Check-in #%u confirmed by relay %04X (battery %u mV%s%s)", pkt.msg_no, ack.source_id,
                 pkt.battery_mv, (pkt.alert_kind & CC_CHECKIN_LOW_BATT) ? ", LOW" : "",
                 (pkt.alert_kind & CC_CHECKIN_STUCK_KEY) ? ", STUCK KEY" : "");
        display_print(s_status_row, "Check-in OK %04X", ack.source_id);
        if (label_sync) {
            display_print_big(2, s_labels_new ? "UPDATED" : "NO CHANGE");
            display_print(4, "Labels v%u", s_labels.version);
        } else if (s_labels_new && ui_on) {
            draw_key_list();
        }
    } else {
        ESP_LOGW(TAG, "Check-in #%u not confirmed; the relay will report this button if it stays silent",
                 pkt.msg_no);
        display_print(s_status_row, "Check-in: no relay");
    }
    display_flush();
    radio_sleep();
}

extern "C" void role_patient_run(void)
{
    uint8_t alert_kind = 0;
    bool    label_sync = false;     // Staff gesture: check in now asking for the whole label set
    bool    auto_test  = false;     // This call is an automatic test call
    bool    recheck_only = false;   // Timer wake only to look at a stuck key again
    bool    stuck_report = false;   // A stuck key was released: tell the relay

    labels_load();

    // 1. Inspect wakeup cause
    const esp_sleep_wakeup_cause_t wakeup_cause = esp_sleep_get_wakeup_cause();

    switch (wakeup_cause) {
        case ESP_SLEEP_WAKEUP_EXT1: {
            const uint64_t ext1_status = esp_sleep_get_ext1_wakeup_status();
            ESP_LOGI(TAG, "Wakeup triggered by EXT1 (status mask: 0x%016" PRIx64 ")", ext1_status);

#if CONFIG_CC_PATIENT_LABEL_SYNC
            // Keys 2 and 3 down together: wait up to 3 s. Held = label sync, let go = a key 2 call.
            init_button_gpio();
            const auto down = [](int key) {
                return KEY_PINS[key - 1] >= 0 && rtc_gpio_get_level(static_cast<gpio_num_t>(KEY_PINS[key - 1])) == 1;
            };
            if (!(ext1_status & (1ULL << CONFIG_CC_BTN_EMERGENCY)) && down(2) && down(3)) {
                const int64_t t0 = esp_timer_get_time();
                while (down(2) && down(3) && esp_timer_get_time() - t0 < SYNC_HOLD_US) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                label_sync = (esp_timer_get_time() - t0 >= SYNC_HOLD_US);
            }
            if (label_sync) {
                ESP_LOGI(TAG, "[SYNC] Keys 2+3 held: asking the relay for the key labels");
                break;
            }
#endif
            // Key 1 first, then 2..6: the most urgent key wins if several woke us
            for (uint8_t k = 1; k <= CC_KEYS; ++k) {
                if (KEY_PINS[k - 1] >= 0 && (ext1_status & (1ULL << KEY_PINS[k - 1]))) {
                    alert_kind = k;
                    break;
                }
            }
            if (alert_kind != 0) {
                msg_counter++;
                char name[CC_LABEL_TEXT_LEN + 1];
                ESP_LOGI(TAG, "[%s] Key %u (GPIO %d) pressed: %s | Msg Counter: %u",
                         key_urgent(alert_kind) ? "ALARM" : "CALL", alert_kind, KEY_PINS[alert_kind - 1],
                         key_name(alert_kind, name), msg_counter);
            } else {
                ESP_LOGW(TAG, "EXT1 wakeup triggered, but GPIO did not match configured buttons (mask: 0x%016" PRIx64 ")",
                         ext1_status);
            }
            break;
        }

        case ESP_SLEEP_WAKEUP_TIMER: {
            if (s_recheck) {
                s_recheck = false;
                init_button_gpio();
                const uint8_t released = s_stuck_mask & static_cast<uint8_t>(~keys_high_now());
                if (released) {
                    s_stuck_mask &= static_cast<uint8_t>(~released);
                    stuck_report = true;
                    ESP_LOGI(TAG, "[STUCK] Key line(s) 0x%02X read LOW again: back in use (still stuck: 0x%02X)",
                             released, s_stuck_mask);
                }
                if (rtc_now_s() + 1 < s_planned_wake_s) {
                    recheck_only = true;    // the normal check-in or test call is not due yet
                    ESP_LOGI(TAG, "[STUCK] Re-check only; next normal wake in %lu s",
                             (unsigned long)(s_planned_wake_s - rtc_now_s()));
                    break;
                }
            }
#if CONFIG_CC_PATIENT_AUTOTEST_S > 0
            {
#if CONFIG_CC_PATIENT_AUTOTEST_RANDOM
                if (s_rand.checkin_next) {
                    // Hourly cap reached and the wait was too long to stay silent: check in only
                    at_window(s_rand, at_now_s());
                    ESP_LOGI(TAG, "[AUTOTEST] Cap of %d calls in 60 min reached (%lu now): check-in only",
                             CONFIG_CC_PATIENT_AUTOTEST_MAX_PER_HOUR, (unsigned long)at_hour_calls(s_rand));
                    break;
                }
                alert_kind = at_pick_key(s_rand, AT_FIRST_KEY, CC_KEYS, at_rnd);
                at_count_call(s_rand, at_now_s());
#else
                if (s_auto.next_key < AT_FIRST_KEY || s_auto.next_key > CC_KEYS) s_auto.next_key = AT_FIRST_KEY;
                alert_kind = s_auto.next_key;
                s_auto.next_key = (alert_kind >= CC_KEYS) ? AT_FIRST_KEY : alert_kind + 1;
#endif
                auto_test = true;
                msg_counter++;
                if (s_auto.sent == 0) s_auto.first_msg = msg_counter;
                s_auto.sent++;
#if CONFIG_CC_PATIENT_AUTOTEST_RANDOM
                ESP_LOGI(TAG, "[AUTOTEST] Call %lu: key %u, Msg #%u (%s%s, %lu calls in 60 min)",
                         (unsigned long)s_auto.sent, alert_kind, msg_counter, at_phase_name(s_rand.phase),
                         (s_rand.phase == AT_PHASE_BURST && s_rand.burst_key) ? " same key" : "",
                         (unsigned long)at_hour_calls(s_rand));
#else
                ESP_LOGI(TAG, "[AUTOTEST] Call %lu: key %u, Msg #%u", (unsigned long)s_auto.sent, alert_kind,
                         msg_counter);
#endif
            }
#else
            ESP_LOGI(TAG, "[CHECK-IN] %d-minute check-in. Msg Counter: %u", CONFIG_CC_PATIENT_CHECKIN_MIN, msg_counter);
#endif
            break;
        }

        case ESP_SLEEP_WAKEUP_UNDEFINED:
        default: {
            // RTC memory was wiped, so msg_counter restarted. Start from a random value so
            // our first alerts don't collide with (src, msg_no) pairs the relay still remembers.
            msg_counter = static_cast<uint16_t>(esp_random());
            s_auto = {};
            s_stuck_mask = 0;
            s_recheck = false;
#if CONFIG_CC_PATIENT_AUTOTEST_RANDOM
            s_rand = {};
#endif
            ESP_LOGI(TAG, "Initial power-on / cold boot (cause: %d). Msg Counter randomized to: %u",
                     wakeup_cause, msg_counter);
            break;
        }
    }

    // 2. Show activity on the OLED. Skipped on timer check-ins, where nobody is watching.
    const bool cold_boot = (wakeup_cause != ESP_SLEEP_WAKEUP_EXT1 && wakeup_cause != ESP_SLEEP_WAKEUP_TIMER);
    bool ui_on = false;
    int64_t ui_since_us = 0;

    if ((alert_kind != 0 || cold_boot || label_sync) && display_init()) {
        ui_on = true;
        display_set_contrast(CONFIG_CC_PATIENT_OLED_CONTRAST);
        display_clear();
        if (alert_kind != 0) {
            display_header("%s %04X  #%u", auto_test ? "AUTO" : "PATIENT", PATIENT_ID, msg_counter);
            draw_key_big(alert_kind);
        } else if (label_sync) {
            display_header("PATIENT %04X LABELS", PATIENT_ID);
            display_print_big(2, "UPDATING");
            display_print(4, "Have v%u", s_labels.version);
        } else {
            display_header("PATIENT %04X v%u %.1f", PATIENT_ID, s_labels.version,
                           static_cast<double>(CONFIG_CC_LORA_FREQ_HZ) / 1e6);
            draw_key_list();
#if CONFIG_CC_PATIENT_AUTOTEST_RANDOM
            display_print(7, "AUTO RANDOM ~%ds", CONFIG_CC_PATIENT_AUTOTEST_S);
#elif CONFIG_CC_PATIENT_AUTOTEST_S > 0
            display_print(7, "AUTO TEST every %ds", CONFIG_CC_PATIENT_AUTOTEST_S);
#else
            display_print(7, "READY  SF%d", CONFIG_CC_LORA_SF);
#endif
            s_status_row = 7;
        }
        display_flush();
        ui_since_us = esp_timer_get_time();
    }

    // 3. If a button triggered the wakeup, transmit the CareConnect alert packet via LoRa
    if (alert_kind != 0) {
        if (radio_init()) {
            radio_set_node_id(PATIENT_ID);
            CareConnectPacket pkt = {};
            pkt.version       = CC_PKT_VERSION;      // 1
            pkt.type          = CC_TYPE_ALERT;        // 1 = Alert
            pkt.source_id     = PATIENT_ID;
            pkt.dest_id       = CC_DEST_GATEWAY;      // 0x0100 = Gateway
            pkt.msg_no        = msg_counter;
            pkt.hops_flags    = 0;                    // 0 hops
            pkt.alert_kind    = alert_kind;
            pkt.battery_mv    = read_battery_mv();
            pkt.reserved_rssi = s_labels.version;     // The relay sends newer labels after its ACK

            ESP_LOGI(TAG, "Transmitting CareConnect Packet: Ver=%u, Type=%u, Src=0x%04X, Dest=0x%04X, MsgNo=%u, Alert=%u, Batt=%u mV",
                     pkt.version, pkt.type, pkt.source_id, pkt.dest_id, pkt.msg_no, pkt.alert_kind, pkt.battery_mv);

#if CONFIG_CC_PATIENT_PRIMARY_FREQ_HZ != 0
            radio_set_frequency(CONFIG_CC_PATIENT_PRIMARY_FREQ_HZ);
#endif
            CareConnectPacket ack = {};
            bool delivered = send_alert_with_ack(&pkt, &ack, PRIMARY_TRIES, "Own floor");
            bool via_backup = false;
#if CONFIG_CC_PATIENT_BACKUP_FREQ_HZ != 0
            if (!delivered) {
                // Own floor's relay is silent: hand the same call to a neighbouring floor's relay
                ESP_LOGW(TAG, "No answer on own floor channel; trying backup channel %.4f MHz",
                         static_cast<double>(CONFIG_CC_PATIENT_BACKUP_FREQ_HZ) / 1e6);
                if (radio_set_frequency(CONFIG_CC_PATIENT_BACKUP_FREQ_HZ)) {
                    pkt.hops_flags |= CC_FLAG_BACKUP;
                    delivered = send_alert_with_ack(&pkt, &ack, BACKUP_TRIES, "Backup");
                    via_backup = delivered;
                }
            }
#endif
            if (delivered) {
                ESP_LOGI(TAG, "LoRa alert ACKNOWLEDGED by relay %04X%s", ack.source_id,
                         via_backup ? " on the BACKUP channel" : "");
                if (s_labels_new) {
                    // The key may have a new meaning now: show what the staff will see
                    draw_key_big(alert_kind);
                    display_print(4, "Labels updated v%u", s_labels.version);
                }
                display_print(5, "SENT  %04X%s", ack.source_id, via_backup ? " BACKUP" : "");
                display_print(6, "Signal %d dBm", radio_get_last_rssi());
            } else {
                ESP_LOGE(TAG, "LoRa alert NOT acknowledged by any relay!");
                display_print(5, "NOT DELIVERED!");
                display_print(6, "No relay in range?");
            }
            if (auto_test) {
                s_auto.tries += static_cast<uint32_t>(s_last_attempt);
                if (!delivered)      s_auto.failed++;
                else if (via_backup) s_auto.backup++;
                else                 s_auto.ok++;
                // One line per test call, easy to grep in a long log: AUTOTEST,<id>,<msg>,...
                ESP_LOGI(TAG, "AUTOTEST,%04X,msg=%u,key=%u,result=%s,try=%d,rssi=%d,sent=%lu,ok=%lu,backup=%lu,"
                         "failed=%lu,tries=%lu,first_msg=%u", PATIENT_ID, msg_counter, alert_kind,
                         !delivered ? "FAILED" : via_backup ? "BACKUP" : "OK", s_last_attempt,
                         delivered ? radio_get_last_rssi() : 0, (unsigned long)s_auto.sent, (unsigned long)s_auto.ok,
                         (unsigned long)s_auto.backup, (unsigned long)s_auto.failed, (unsigned long)s_auto.tries,
                         s_auto.first_msg);
                display_print(7, "ok%lu bk%lu fail%lu /%lu", (unsigned long)s_auto.ok, (unsigned long)s_auto.backup,
                              (unsigned long)s_auto.failed, (unsigned long)s_auto.sent);
                s_status_row = 7;   // keep the counts on screen (no "Sleeping...")
            }

            // Put SX1262 to sleep immediately after TX
            radio_sleep();
        } else {
            ESP_LOGE(TAG, "Radio initialization failed! Skipping TX.");
            display_print(5, "RADIO INIT FAILED!");
        }
        display_flush();
        ui_since_us = esp_timer_get_time();
    }

    // 3b. Check-in: on the timer wakeup, and once at power-on so the relay learns this button at once.
    //     A call (above) already proves the button is alive, so a press needs no check-in.
    //     A stuck-key re-check wakes without a check-in, unless the key was released.
    if (stuck_report ||
        (alert_kind == 0 && ((wakeup_cause == ESP_SLEEP_WAKEUP_TIMER && !recheck_only) || cold_boot || label_sync))) {
        send_checkin(label_sync, ui_on);
    }

    // 4. Configure GPIOs and wait for physical button release. A key still HIGH after
    //    STUCK_DETECT_MS is stuck: report it once and leave it out of the wake sources.
    init_button_gpio();
    const uint8_t new_stuck = wait_for_all_buttons_released();
    if (new_stuck) {
        s_stuck_mask |= new_stuck;
        for (uint8_t k = 1; k <= CC_KEYS; ++k) {
            if (new_stuck & (1u << (k - 1))) {
                ESP_LOGE(TAG, "[STUCK] Key %u (GPIO %d) still HIGH after %d s: ignoring it until it "
                         "reads LOW, re-checking every %lu s", k, KEY_PINS[k - 1], STUCK_DETECT_MS / 1000,
                         (unsigned long)STUCK_RECHECK_S);
            }
        }
        if (ui_on) {
            display_print(5, "KEY %d STUCK", __builtin_ctz(new_stuck) + 1);
            display_print(6, "Reported. Check board");
            display_flush();
        }
        send_checkin(false, ui_on);
    } else if (!recheck_only && (s_stuck_mask & static_cast<uint8_t>(~keys_high_now()))) {
        // Another key woke us and the stuck key reads LOW now: back in use straight away
        const uint8_t released = s_stuck_mask & static_cast<uint8_t>(~keys_high_now());
        s_stuck_mask &= static_cast<uint8_t>(~released);
        ESP_LOGI(TAG, "[STUCK] Key line(s) 0x%02X read LOW again: back in use (still stuck: 0x%02X)", released,
                 s_stuck_mask);
        send_checkin(false, ui_on);
    }

    // 5. Keep the result readable for DISPLAY_HOLD_MS, then switch the OLED off
    if (ui_on) {
        if (s_status_row != 7) {
            display_print(7, "Sleeping...");
        }
        display_flush();
        const int64_t shown_ms = (esp_timer_get_time() - ui_since_us) / 1000LL;
        if (shown_ms < DISPLAY_HOLD_MS) {
            vTaskDelay(pdMS_TO_TICKS(DISPLAY_HOLD_MS - shown_ms));
        }
        display_sleep();
    }

    // 6. Configure deep sleep wakeup sources. A stuck key is left out: it would wake us at once.
    uint64_t ext1_mask = 0;
    for (uint8_t k = 1; k <= CC_KEYS; ++k) {
        const int pin = KEY_PINS[k - 1];
        if (pin >= 0 && !(s_stuck_mask & (1u << (k - 1)))) ext1_mask |= 1ULL << pin;
    }

    // Ensure SX1262 is sleeping
    radio_sleep();

    // Keep RTC peripherals power domain ON during sleep so internal pull-downs remain active
    ESP_ERROR_CHECK(esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON));

    // Configure EXT1 wakeup on ANY button going HIGH (3.3V)
    if (ext1_mask != 0) {
        ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup(ext1_mask, ESP_EXT1_WAKEUP_ANY_HIGH));
    }
    ESP_LOGI(TAG, "EXT1 wakeup enabled for GPIO mask: 0x%016" PRIx64 " (Mode: ESP_EXT1_WAKEUP_ANY_HIGH)%s", ext1_mask,
             s_stuck_mask ? ", stuck key left out" : "");

    // When the next normal timer wake is due: check-in, or the next automatic test call
    uint64_t timer_us = 0;
    if (recheck_only) {
        // Only looked at a stuck key: keep the schedule that was already set
        const uint32_t now_s = rtc_now_s();
        timer_us = static_cast<uint64_t>(s_planned_wake_s > now_s ? s_planned_wake_s - now_s : 1) * 1000000ULL;
    } else {
#if CONFIG_CC_PATIENT_AUTOTEST_RANDOM
        // Random test mode: quiet call, burst, long silence or hourly cap (autotest_random.h)
        const uint32_t gap_s = at_next_gap_s(s_rand, AT_CFG, at_now_s(), AT_FIRST_KEY, CC_KEYS, at_rnd);
        timer_us = static_cast<uint64_t>(gap_s) * 1000000ULL;
        // One line per wake, easy to grep: AUTOTEST-NEXT,<id>,...
        ESP_LOGI(TAG, "AUTOTEST-NEXT,%04X,phase=%s,in=%lus,burst_left=%u,burst_key=%u,calls_60min=%lu,"
                 "bursts=%lu,lulls=%lu,capped=%lu,next=%s", PATIENT_ID, at_phase_name(s_rand.phase),
                 (unsigned long)gap_s, s_rand.burst_left, s_rand.burst_key, (unsigned long)at_hour_calls(s_rand),
                 (unsigned long)s_rand.bursts, (unsigned long)s_rand.lulls, (unsigned long)s_rand.capped,
                 s_rand.checkin_next ? "CHECKIN" : "CALL");
#elif CONFIG_CC_PATIENT_AUTOTEST_S > 0
        // Test mode: the next automatic call replaces the check-in (a call also tells the relay we
        // are alive). +-10 % random so several buttons do not stay in step and collide every time.
        const uint64_t base_us = static_cast<uint64_t>(CONFIG_CC_PATIENT_AUTOTEST_S) * 1000000ULL;
        const uint64_t span_us = base_us / 5;
        timer_us = base_us - span_us / 2 + (span_us ? (static_cast<uint64_t>(esp_random()) % span_us) : 0);
        ESP_LOGI(TAG, "AUTOTEST mode: next automatic call in %lu s", static_cast<unsigned long>(timer_us / 1000000ULL));
#else
        // Next check-in, counted from now (a call resets it)
        timer_us = CHECKIN_TIMER_US;
        ESP_LOGI(TAG, "Next check-in in %d minutes", CONFIG_CC_PATIENT_CHECKIN_MIN);
#endif
    }
    // With a stuck key, wake at least every STUCK_RECHECK_S to see whether it has been released
    s_recheck = false;
    if (s_stuck_mask) {
        s_planned_wake_s = rtc_now_s() + static_cast<uint32_t>(timer_us / 1000000ULL);
        if (timer_us > static_cast<uint64_t>(STUCK_RECHECK_S) * 1000000ULL) {
            timer_us = static_cast<uint64_t>(STUCK_RECHECK_S) * 1000000ULL;
            s_recheck = true;
        }
    }
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(timer_us));

    // 7. Enter deep sleep
    ESP_LOGI(TAG, "Entering deep sleep. Press button (3.3V to GPIO) to wake...");
    vTaskDelay(pdMS_TO_TICKS(100)); // Allow serial logs to flush
    esp_deep_sleep_start();
}
