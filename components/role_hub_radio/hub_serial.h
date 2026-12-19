#pragma once

#include <cstdint>
#include <cstddef>

/**
 * @brief USB serial link between the hub radio and the Raspberry Pi.
 *
 * Protocol lines share the console with normal ESP_LOG output, so they carry an
 * "@CC " prefix and end with "*" plus a CRC-16/CCITT-FALSE of the text between
 * the prefix and the "*", as 4 uppercase hex digits. Lines with a bad or missing
 * CRC are dropped; the LoRa retry logic covers the loss.
 *
 *   Radio -> Pi:  @CC {"ev":"fwd","src":"0201","msg":123,...}*1A2B
 *   Pi -> Radio:  @CC PING*xxxx
 *                 @CC ACK 0201 123 F201*xxxx      store done: send FWD_ACK for (src, msg) via relay
 *                 @CC HBACK F201 17*xxxx          answer relay F201's heartbeat #17
 *                 @CC CLEAR F201 0201 2*xxxx      call handled: remove patient 0201 kind 2 from F201's screen
 *                 @CC CLEAR F201 0 0*xxxx         clear F201's whole list
 *                 @CC LABEL F501 5 7 5 1 5741544552*xxxx
 *                         key 5 of relay F501's floor, label-set version 7, icon 5 (water), flags 1
 *                         (CC_LABEL_*), name as hex ("WATER"; "-" for an empty name)
 */

struct PiCommand {
    enum Type : uint8_t { ACK, HBACK, CLEAR, LABEL } type;
    uint16_t a;     // ACK: patient   HBACK: relay   CLEAR: relay              LABEL: relay
    uint16_t b;     // ACK: msg_no    HBACK: seq     CLEAR: patient (0 = all)  LABEL: version
    uint16_t c;     // ACK: via relay                CLEAR: kind (0 = all)     LABEL: key
    uint8_t  label[14];   // LABEL: the CcLabel to send
};

uint16_t cc_crc16(const char *data, size_t len);

/** @brief Install the console UART RX driver and start the command reader task. */
void hub_serial_start(void);

/** @brief Non-blocking: next command from the Pi. */
bool hub_serial_poll(PiCommand *cmd);

/** @brief True if a valid line from the Pi arrived within the last 30 s. */
bool hub_serial_pi_connected(void);

/** @brief Lines dropped because of a bad CRC or unknown command. */
uint32_t hub_serial_bad_lines(void);

/**
 * @brief Send one JSON event to the Pi: prefix, body, CRC, newline, in a single write.
 * printf-style; the body must not contain '*' or a newline.
 */
void hub_serial_emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
