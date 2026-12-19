#include "hub_link.h"

#include <cstdio>
#include <cstring>
#include <cinttypes>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "driver/uart.h"
#include "sdkconfig.h"

static const char *TAG = "hub_link";

constexpr uart_port_t HUB_UART          = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
constexpr int         UART_RX_BUF       = 512;
constexpr size_t      HUB_LINE_MAX      = 64;
constexpr uint32_t    READER_STACK      = 3072;
constexpr UBaseType_t READER_PRIO       = 4;
constexpr UBaseType_t CMD_QUEUE_LEN     = 8;
constexpr uint32_t    HUB_TIMEOUT_MS    = 30000;
constexpr const char *PREFIX            = "@CC ";

static QueueHandle_t     s_cmd_queue    = nullptr;
static volatile uint32_t s_last_seen_ms = 0;
static volatile bool     s_ever_seen    = false;

static uint32_t now_ms(void)
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
}

static void handle_line(const char *line)
{
    if (strncmp(line, PREFIX, strlen(PREFIX)) != 0) {
        return;  // Not for us (e.g. stray terminal input)
    }
    const char *body = line + strlen(PREFIX);

    s_last_seen_ms = now_ms();
    s_ever_seen = true;

    unsigned src = 0, kind = 0;
    HubCommand cmd = {};
    if (strcmp(body, "PING") == 0) {
        return;
    } else if (strcmp(body, "CLEARALL") == 0) {
        cmd.type = HubCommand::CLEAR_ALL;
    } else if (sscanf(body, "CLEAR %x %u", &src, &kind) == 2) {
        cmd.type = HubCommand::CLEAR;
        cmd.src  = static_cast<uint16_t>(src);
        cmd.kind = static_cast<uint8_t>(kind);
    } else {
        ESP_LOGW(TAG, "Unknown hub command: %s", body);
        return;
    }

    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Hub command queue full, dropped: %s", body);
    }
}

static void reader_task(void *pvParameters)
{
    (void)pvParameters;
    char line[HUB_LINE_MAX];
    size_t len = 0;
    uint8_t ch;

    for (;;) {
        if (uart_read_bytes(HUB_UART, &ch, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (ch == '\n' || ch == '\r') {
            if (len > 0) {
                line[len] = '\0';
                handle_line(line);
                len = 0;
            }
        } else if (len < HUB_LINE_MAX - 1) {
            line[len++] = static_cast<char>(ch);
        } else {
            len = 0;  // Overlong line: discard it
        }
    }
}

void hub_link_start(void)
{
    s_cmd_queue = xQueueCreate(CMD_QUEUE_LEN, sizeof(HubCommand));

    // RX-only driver on the console UART; TX (ESP_LOG / printf) keeps using the console path
    ESP_ERROR_CHECK(uart_driver_install(HUB_UART, UART_RX_BUF, 0, 0, nullptr, 0));

    BaseType_t ret = xTaskCreate(reader_task, "hub_rx", READER_STACK, nullptr, READER_PRIO, nullptr);
    assert(ret == pdPASS);
    ESP_LOGI(TAG, "Hub serial link listening on UART%d", HUB_UART);
}

bool hub_link_poll_command(HubCommand* cmd)
{
    return s_cmd_queue && xQueueReceive(s_cmd_queue, cmd, 0) == pdTRUE;
}

bool hub_link_connected(void)
{
    return s_ever_seen && (now_ms() - s_last_seen_ms) < HUB_TIMEOUT_MS;
}

// Each event is one printf: stdout's lock keeps it from interleaving with ESP_LOG lines

void hub_emit_boot(uint16_t relay_id)
{
    printf("%s{\"ev\":\"boot\",\"relay\":\"%04X\"}\n", PREFIX, relay_id);
    fflush(stdout);
}

void hub_emit_alert(uint16_t relay_id, const CareConnectPacket& pkt, int16_t rssi)
{
    printf("%s{\"ev\":\"alert\",\"relay\":\"%04X\",\"src\":\"%04X\",\"kind\":%u,\"msg\":%u,"
           "\"rssi\":%d,\"hops\":%u,\"batt\":%u}\n",
           PREFIX, relay_id, pkt.source_id, pkt.alert_kind, pkt.msg_no,
           rssi, cc_get_hops(pkt.hops_flags), pkt.battery_mv);
    fflush(stdout);
}

void hub_emit_status(uint16_t relay_id, uint32_t uptime_s, uint32_t alerts_rx, uint32_t forwarded,
                     uint32_t duplicates, uint16_t heartbeats, uint32_t open_requests)
{
    printf("%s{\"ev\":\"status\",\"relay\":\"%04X\",\"uptime\":%" PRIu32 ",\"rx\":%" PRIu32
           ",\"fwd\":%" PRIu32 ",\"dup\":%" PRIu32 ",\"hb\":%u,\"open\":%" PRIu32 "}\n",
           PREFIX, relay_id, uptime_s, alerts_rx, forwarded, duplicates, heartbeats, open_requests);
    fflush(stdout);
}

void hub_emit_cleared(uint16_t relay_id, uint16_t src, uint8_t kind, bool found)
{
    printf("%s{\"ev\":\"cleared\",\"relay\":\"%04X\",\"src\":\"%04X\",\"kind\":%u,\"found\":%s}\n",
           PREFIX, relay_id, src, kind, found ? "true" : "false");
    fflush(stdout);
}
