#pragma once

#include <stdint.h>

#include "careconnect_packet.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the SX1262 radio on Heltec V3.
 *
 * Configures the SPI bus (SCK=9, MISO=11, MOSI=10), initializes the
 * SX1262 via RadioLib (NSS=8, DIO1=14, RST=12, BUSY=13), sets LoRa
 * parameters from menuconfig (CC_LORA_FREQ_HZ, CC_LORA_SF, CC_LORA_TX_DBM;
 * 125 kHz BW, CR 4/5, sync 0x12), and enables TCXO + DIO2 RF switch.
 *
 * @return true on success, false on failure.
 */
bool radio_init(void);

/**
 * @brief This board's device ID, sent as the "sender" of every signed frame.
 *
 * Call once after radio_init(). Frames sent before it carry sender 0.
 */
void radio_set_node_id(uint16_t id);

/**
 * @brief Transmit a CareConnect packet over LoRa.
 *
 * With CC_LORA_SECURE (default) the packet goes out as a signed 24-byte frame
 * (see cc_secure.h): ~62 ms at SF7, ~206 ms at SF9. Radio returns to standby after TX.
 *
 * @param pkt Pointer to the packet to transmit.
 * @return true on success, false on failure.
 */
bool radio_transmit(const CareConnectPacket* pkt);

/** @brief Share of the hourly airtime limit a frame may use (see CC_RADIO_AIRTIME_*). */
typedef enum {
    RADIO_PRIO_AUTO = 0,    ///< From the frame: calls and their ACKs/forwards are CALL, everything else ROUTINE
    RADIO_PRIO_CALL,        ///< May use the whole limit
    RADIO_PRIO_ROUTINE,     ///< Only the routine share (CC_RADIO_AIRTIME_ROUTINE_PCT)
} radio_prio_t;

typedef enum {
    RADIO_TX_OK = 0,
    RADIO_TX_FAILED,        ///< Radio error
    RADIO_TX_NO_AIRTIME,    ///< Held back: it would go over the hourly airtime limit. Nothing was sent.
} radio_tx_result_t;

/**
 * @brief Transmit like radio_transmit(), within the hourly airtime limit.
 *
 * Every frame sent is counted (time on air at the current SF). A frame that would go over
 * its share of the limit is not sent and RADIO_TX_NO_AIRTIME is returned: retry it later,
 * radio_airtime_wait_s() says when it will fit.
 */
radio_tx_result_t radio_send(const CareConnectPacket* pkt, radio_prio_t prio);

/**
 * @brief Send a frame with a 14-byte extension (a LABEL frame carrying a CcLabel), like radio_send().
 *
 * Signed: 38 bytes on air (~82 ms at SF7, ~267 ms at SF9), counted against the airtime limit.
 */
radio_tx_result_t radio_send_ext(const CareConnectPacket* pkt, const void* ext, radio_prio_t prio);

/**
 * @brief The extension of the frame radio_try_read() / radio_receive_blocking() returned last.
 * @param out 14 bytes (a CcLabel)
 * @return false if that frame had none (copies nothing)
 */
bool radio_last_ext(void* out);

/** @brief Time on air of a frame with an extension at the current settings, in ms. */
uint32_t radio_time_on_air_ext_ms(void);

/**
 * @brief Would this frame fit under the airtime limit now?
 * @param toa_ms  Its time on air; 0 = at the current SF. Pass the upstream SF's value
 *                before switching to it, so a refused frame costs no retune.
 */
bool radio_airtime_allows(const CareConnectPacket* pkt, radio_prio_t prio, uint32_t toa_ms);

/** @brief Seconds until such a frame fits (0 = now). */
uint32_t radio_airtime_wait_s(const CareConnectPacket* pkt, radio_prio_t prio, uint32_t toa_ms);

/**
 * @brief Airtime in the last hour.
 * @param used_ms   Out: time on air in the last 60 minutes
 * @param limit_ms  Out: the hourly limit (0 when CC_RADIO_AIRTIME_LIMIT is off)
 * @param held      Out: frames held back since start-up
 */
void radio_airtime_stats(uint32_t *used_ms, uint32_t *limit_ms, uint32_t *held);

/** @brief Airtime used in the last hour, in 0.1 % of the hour (10 = 1 %). */
uint32_t radio_airtime_permille(void);

/**
 * @brief Put the radio into continuous receive mode.
 *
 * After calling this, use radio_try_read() to poll for received packets.
 *
 * @return true on success, false on failure.
 */
bool radio_start_receive(void);

/**
 * @brief Non-blocking check for a received packet.
 *
 * Call after radio_start_receive(). If a packet has been received (DIO1
 * interrupt fired), reads the data into *pkt. The caller must call
 * radio_start_receive() again to resume listening.
 *
 * @param pkt Output: received packet data.
 * @return true if a valid packet was read, false if nothing available.
 */
bool radio_try_read(CareConnectPacket* pkt);

/**
 * @brief Blocking receive with timeout.
 *
 * Internally calls radio_start_receive() and polls radio_try_read()
 * until a packet arrives or the timeout expires.
 *
 * @param pkt      Output: received packet data.
 * @param timeout_ms  Maximum time to wait in milliseconds.
 * @return true if a packet was received, false on timeout.
 */
bool radio_receive_blocking(CareConnectPacket* pkt, int timeout_ms);

/**
 * @brief Put the SX1262 into lowest-power sleep mode.
 *
 * Call this before entering ESP32 deep sleep to minimize total system current.
 */
void radio_sleep(void);

/**
 * @brief Channel activity detection (listen before talk).
 *
 * Runs one SX1262 CAD scan (a few milliseconds). Leaves the radio in standby.
 *
 * @return true if LoRa activity is on the channel right now.
 */
bool radio_channel_busy(void);

/** @brief Sender ID of the last accepted frame (0 with CC_LORA_SECURE off). */
uint16_t radio_last_sender(void);

/**
 * @brief Frames dropped by the signature check since start-up.
 * @param bad_mic  Out: frames with a wrong signature (no network key, other network, or damaged)
 * @param replayed Out: correctly signed frames whose counter was not new (played back)
 */
void radio_auth_stats(uint32_t *bad_mic, uint32_t *replayed);

/**
 * @brief Get the RSSI of the last received packet.
 *
 * @return RSSI in dBm (negative value), or 0 if no packet has been received.
 */
int16_t radio_get_last_rssi(void);

/**
 * @brief Retune to another channel (used only by a relay that hands its traffic
 * to a relay on another floor). Leaves the radio in standby: call
 * radio_start_receive() afterwards to listen on the new channel.
 */
bool radio_set_frequency(uint32_t freq_hz);

/** @brief Current channel in Hz. */
uint32_t radio_frequency_hz(void);

/** @brief Time on air of one CareConnect frame at the current settings, in ms. */
uint32_t radio_time_on_air_ms(void);

/**
 * @brief Change the spreading factor (relay-to-hub link uses a slower, longer-range SF
 * than the floor). Leaves the radio in standby: call radio_start_receive() afterwards.
 * radio_time_on_air_ms() follows the new setting.
 */
bool radio_set_sf(uint8_t sf);

/** @brief Current spreading factor. */
uint8_t radio_sf(void);

#ifdef __cplusplus
}
#endif

