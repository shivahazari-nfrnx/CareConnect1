#include "hub_serial.h"
#include "hub_cmd.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "driver/uart.h"
#include "sdkconfig.h"

static const char *TAG = "hub_serial";

constexpr uart_port_t HUB_UART      = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
constexpr int         UART_RX_BUF   = 1024;
constexpr size_t      PI_LINE_MAX      = 96;
constexpr size_t      EVENT_MAX     = 240;
constexpr uint32_t    READER_STACK  = 3072;
constexpr UBaseType_t READER_PRIO   = 6;     // Above the radio loop: commands are time-critical
constexpr UBaseType_t CMD_QUEUE_LEN = 16;
constexpr uint32_t    PI_TIMEOUT_MS = 30000;
constexpr const char *PREFIX        = "@CC ";

static QueueHandle_t     s_cmd_queue    = nullptr;
static volatile uint32_t s_last_seen_ms = 0;
static volatile bool     s_ever_seen    = false;
static uint32_t          s_bad_lines    = 0;   // Diagnostic counter; a torn read is harmless

static uint32_t now_ms(void)
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
}

uint16_t cc_crc16(const char *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(static_cast<uint8_t>(data[i])) << 8;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021) : static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

static void handle_line(char *line)
{
    const size_t plen = strlen(PREFIX);
    if (strncmp(line, PREFIX, plen) != 0) {
        return;  // Not for us (e.g. stray terminal input)
    }
    char *body = line + plen;
    char *star = strrchr(body, '*');
    if (!star || strlen(star + 1) != 4) {
        s_bad_lines++;
        ESP_LOGW(TAG, "Pi line without CRC dropped: %s", body);
        return;
    }
    const unsigned long got = strtoul(star + 1, nullptr, 16);
    const uint16_t want = cc_crc16(body, static_cast<size_t>(star - body));
    if (got != want) {
        s_bad_lines++;
        ESP_LOGW(TAG, "Pi line with bad CRC dropped (%04lX != %04X)", got, want);
        return;
    }
    *star = '\0';

    s_last_seen_ms = now_ms();
    s_ever_seen = true;

    PiCommand cmd;
    const char *why = nullptr;
    switch (hub_parse_command(body, &cmd, &why)) {
    case HubCmdParse::PING:
        return;
    case HubCmdParse::BAD:
        s_bad_lines++;
        ESP_LOGW(TAG, "Pi command dropped (%s): %s", why, body);
        return;
    case HubCmdParse::COMMAND:
        break;
    }

    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Pi command queue full, dropped: %s", body);
    }
}

static void reader_task(void *pvParameters)
{
    (void)pvParameters;
    char line[PI_LINE_MAX];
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
        } else if (len < PI_LINE_MAX - 1) {
            line[len++] = static_cast<char>(ch);
        } else {
            len = 0;  // Overlong line: discard it
        }
    }
}

void hub_serial_start(void)
{
    s_cmd_queue = xQueueCreate(CMD_QUEUE_LEN, sizeof(PiCommand));

    // RX-only driver on the console UART; TX (ESP_LOG / printf) keeps using the console path
    ESP_ERROR_CHECK(uart_driver_install(HUB_UART, UART_RX_BUF, 0, 0, nullptr, 0));

    BaseType_t ret = xTaskCreate(reader_task, "pi_rx", READER_STACK, nullptr, READER_PRIO, nullptr);
    assert(ret == pdPASS);
    ESP_LOGI(TAG, "Pi serial link listening on UART%d", HUB_UART);
}

bool hub_serial_poll(PiCommand *cmd)
{
    return s_cmd_queue && xQueueReceive(s_cmd_queue, cmd, 0) == pdTRUE;
}

bool hub_serial_pi_connected(void)
{
    return s_ever_seen && (now_ms() - s_last_seen_ms) < PI_TIMEOUT_MS;
}

uint32_t hub_serial_bad_lines(void)
{
    return s_bad_lines;
}

void hub_serial_emit(const char *fmt, ...)
{
    char body[EVENT_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (static_cast<size_t>(n) >= sizeof(body)) {
        n = sizeof(body) - 1;
    }
    // One printf per line: stdout's lock keeps it from interleaving with ESP_LOG output
    printf("%s%s*%04X\n", PREFIX, body, cc_crc16(body, static_cast<size_t>(n)));
    fflush(stdout);
}
