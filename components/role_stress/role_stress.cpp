#include "role_stress.h"

#include <cstdint>
#include <cinttypes>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "careconnect_packet.h"
#include "radio_hal.h"

static const char *TAG = "role_stress";

// Test board ID. Add "0299" to hub/devices.json to show a friendly name on the dashboard.
// Test board ID (menuconfig: CC_STRESS_BOARD_ID). Each stress board needs its own.
// Add the IDs to hub/devices.json to show friendly names on the dashboard.
static const uint16_t STRESS_ID = static_cast<uint16_t>(CONFIG_CC_STRESS_BOARD_ID);

// Same retry and channel-check policy as the real patient node
constexpr int      MAX_TX_ATTEMPTS        = 5;
constexpr int      ACK_TIMEOUT_MS         = 500;
constexpr uint32_t BACKOFF_MIN_MS         = 100;
constexpr uint32_t BACKOFF_SPAN_MS        = 300;
constexpr uint32_t URGENT_BACKOFF_MIN_MS  = 50;
constexpr uint32_t URGENT_BACKOFF_SPAN_MS = 150;
constexpr int      CAD_MAX_CHECKS         = 5;
constexpr uint32_t CAD_BACKOFF_MIN_MS     = 20;
constexpr uint32_t CAD_BACKOFF_SPAN_MS    = 60;

constexpr uint32_t    TASK_STACK = 4096;
constexpr UBaseType_t TASK_PRIO  = 5;

struct StressStats {
    uint32_t sent;
    uint32_t acked;
    uint32_t failed;
    uint32_t attempts_total;
    uint64_t rtt_sum_us;          // successful sends only
    uint64_t rtt_max_us;
    uint32_t per_kind_failed[5];  // index = alert kind (1..4)
};

/**
 * @brief Wait for the relay's ACK with our msg_no. Other frames are ignored.
 */
static bool wait_for_ack(uint16_t msg_no, int timeout_ms, int16_t *rssi_out)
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
        if (rx.type == CC_TYPE_ACK && rx.dest_id == STRESS_ID && rx.msg_no == msg_no) {
            *rssi_out = radio_get_last_rssi();
            return true;
        }
        radio_start_receive();  // Not ours, keep listening
    }
}

/**
 * @brief Listen before talk: wait for a quiet channel before transmitting.
 */
static void wait_for_clear_channel(void)
{
    for (int check = 1; check <= CAD_MAX_CHECKS; ++check) {
        if (!radio_channel_busy()) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(CAD_BACKOFF_MIN_MS + (esp_random() % CAD_BACKOFF_SPAN_MS)));
    }
    ESP_LOGW(TAG, "Channel still busy after %d checks, sending anyway", CAD_MAX_CHECKS);
}

/**
 * @brief Send one alert and retry with the same msg_no until ACKed or attempts run out.
 */
static bool send_with_ack(const CareConnectPacket *pkt, int *attempts_out, int16_t *rssi_out)
{
    const bool urgent = (pkt->alert_kind == CC_ALERT_EMERGENCY);

    for (int attempt = 1; attempt <= MAX_TX_ATTEMPTS; ++attempt) {
        *attempts_out = attempt;

        wait_for_clear_channel();

        // No logging between TX and RX, same as the real patient node
        const bool tx_ok = radio_transmit(pkt);
        const bool acked = tx_ok && wait_for_ack(pkt->msg_no, ACK_TIMEOUT_MS, rssi_out);
        if (acked) {
            return true;
        }

        if (attempt < MAX_TX_ATTEMPTS) {
            const uint32_t min_ms = urgent ? URGENT_BACKOFF_MIN_MS : BACKOFF_MIN_MS;
            const uint32_t span   = urgent ? URGENT_BACKOFF_SPAN_MS : BACKOFF_SPAN_MS;
            vTaskDelay(pdMS_TO_TICKS(min_ms + (esp_random() % span)));
        }
    }
    return false;
}

/**
 * @brief Print delivery statistics so far.
 */
static void print_summary(const StressStats &s)
{
    const uint32_t rate_x10   = s.sent ? (s.acked * 1000U) / s.sent : 0;   // delivery rate in tenths of a percent
    const uint32_t avg_rtt_ms = s.acked ? static_cast<uint32_t>(s.rtt_sum_us / s.acked / 1000ULL) : 0;
    const uint32_t max_rtt_ms = static_cast<uint32_t>(s.rtt_max_us / 1000ULL);
    const uint32_t att_x100   = s.sent ? (s.attempts_total * 100U) / s.sent : 0;

    ESP_LOGI(TAG, "SUMMARY sent=%" PRIu32 " acked=%" PRIu32 " failed=%" PRIu32
             " delivery=%" PRIu32 ".%" PRIu32 "%% avg_rtt=%" PRIu32 " ms max_rtt=%" PRIu32
             " ms avg_attempts=%" PRIu32 ".%02" PRIu32,
             s.sent, s.acked, s.failed, rate_x10 / 10, rate_x10 % 10,
             avg_rtt_ms, max_rtt_ms, att_x100 / 100, att_x100 % 100);
    ESP_LOGI(TAG, "SUMMARY failed by kind: EMERGENCY=%" PRIu32 " NURSE=%" PRIu32
             " FOOD=%" PRIu32 " CLEANER=%" PRIu32,
             s.per_kind_failed[1], s.per_kind_failed[2], s.per_kind_failed[3], s.per_kind_failed[4]);
}

static void stress_task(void *pvParameters)
{
    (void)pvParameters;

    StressStats stats = {};

    uint32_t gap_min = CONFIG_CC_STRESS_GAP_MIN_MS;
    uint32_t gap_max = CONFIG_CC_STRESS_GAP_MAX_MS;
    if (gap_max < gap_min) {
        const uint32_t tmp = gap_min;
        gap_min = gap_max;
        gap_max = tmp;
    }
    const uint32_t gap_span    = gap_max - gap_min + 1U;
    const uint32_t report_every = CONFIG_CC_STRESS_REPORT_EVERY;

    if (!radio_init()) {
        ESP_LOGE(TAG, "Radio init failed. Stress test stopped.");
        vTaskDelete(nullptr);
        return;
    }
    radio_set_node_id(STRESS_ID);

    ESP_LOGI(TAG, "STRESS TEST running | ID 0x%04X | gap %" PRIu32 "-%" PRIu32
             " ms | summary every %" PRIu32 " alerts", STRESS_ID, gap_min, gap_max, report_every);

    uint16_t msg_no = static_cast<uint16_t>(esp_random());

    for (;;) {
        // Random pause, like a patient pressing a button at random
        vTaskDelay(pdMS_TO_TICKS(gap_min + (esp_random() % gap_span)));

        // Random kind: 1 EMERGENCY, 2 NURSE, 3 FOOD, 4 CLEANER
        CareConnectPacket pkt = {};
        pkt.version    = CC_PKT_VERSION;
        pkt.type       = CC_TYPE_ALERT;
        pkt.source_id  = STRESS_ID;
        pkt.dest_id    = CC_DEST_GATEWAY;
        pkt.msg_no     = ++msg_no;
        pkt.hops_flags = 0;
        pkt.alert_kind = static_cast<uint8_t>(CC_ALERT_EMERGENCY + (esp_random() % 4U));
        pkt.battery_mv = 3910;

        int attempts = 0;
        int16_t ack_rssi = 0;
        const int64_t t0 = esp_timer_get_time();
        const bool ok = send_with_ack(&pkt, &attempts, &ack_rssi);
        const uint64_t rtt_us = static_cast<uint64_t>(esp_timer_get_time() - t0);

        stats.sent++;
        stats.attempts_total += static_cast<uint32_t>(attempts);

        if (ok) {
            stats.acked++;
            stats.rtt_sum_us += rtt_us;
            if (rtt_us > stats.rtt_max_us) {
                stats.rtt_max_us = rtt_us;
            }
            ESP_LOGI(TAG, "#%u %-9s OK      attempts=%d rtt=%" PRIu32 " ms ack_rssi=%d dBm",
                     pkt.msg_no, cc_alert_kind_name(pkt.alert_kind), attempts,
                     static_cast<uint32_t>(rtt_us / 1000ULL), ack_rssi);
        } else {
            stats.failed++;
            stats.per_kind_failed[pkt.alert_kind]++;
            ESP_LOGW(TAG, "#%u %-9s FAILED  attempts=%d (NOT DELIVERED)",
                     pkt.msg_no, cc_alert_kind_name(pkt.alert_kind), attempts);
        }

        if (stats.sent % report_every == 0) {
            print_summary(stats);
        }
    }
}

extern "C" void role_stress_run(void)
{
    ESP_LOGI(TAG, "Starting stress test role...");

    BaseType_t ret = xTaskCreatePinnedToCore(
        stress_task,
        "stress_task",
        TASK_STACK,
        nullptr,
        TASK_PRIO,
        nullptr,
        tskNO_AFFINITY
    );
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create stress task");
    }
}
