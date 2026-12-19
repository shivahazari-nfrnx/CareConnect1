#pragma once

#include <cstdint>

#include "careconnect_packet.h"

/**
 * @brief USB serial link between the floor relay and the Raspberry Pi hub.
 *
 * The relay's console UART (CP210x USB bridge) carries both normal ESP_LOG output
 * and machine-readable hub lines. Hub lines are prefixed with "@CC " so the Pi
 * can ignore everything else:
 *
 *   Relay -> Pi:  @CC {"ev":"alert","relay":"F201","src":"0201","kind":1,"msg":39126,"rssi":-6,"hops":0}
 *                 @CC {"ev":"status",...}  @CC {"ev":"cleared",...}  @CC {"ev":"boot",...}
 *   Pi -> Relay:  @CC PING
 *                 @CC CLEAR 0201 1        (patient 0x0201, kind 1 handled)
 *                 @CC CLEARALL
 */

struct HubCommand {
    enum Type : uint8_t { CLEAR, CLEAR_ALL } type;
    uint16_t src;
    uint8_t  kind;
};

/**
 * @brief Install the console UART RX driver and start the command reader task.
 */
void hub_link_start(void);

/**
 * @brief Non-blocking: fetch the next command sent by the hub.
 *
 * Commands are queued by the reader task and consumed by relay_task, so all
 * request-list state stays owned by a single task.
 */
bool hub_link_poll_command(HubCommand* cmd);

/**
 * @brief True if the hub sent PING (or any command) within the last 30 s.
 */
bool hub_link_connected(void);

void hub_emit_boot(uint16_t relay_id);
void hub_emit_alert(uint16_t relay_id, const CareConnectPacket& pkt, int16_t rssi);
void hub_emit_status(uint16_t relay_id, uint32_t uptime_s, uint32_t alerts_rx, uint32_t forwarded,
                     uint32_t duplicates, uint16_t heartbeats, uint32_t open_requests);
void hub_emit_cleared(uint16_t relay_id, uint16_t src, uint8_t kind, bool found);
