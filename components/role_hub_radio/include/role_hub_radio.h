#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the hub radio role: the Heltec board plugged into the Raspberry Pi.
 *
 * Listens on the LoRa channel, reports relay forwards, heartbeats and directly
 * heard patient alerts to the Pi over USB serial, and transmits the Pi's replies
 * (FWD_ACK, HB_ACK, CLEAR). It never acknowledges a call on its own: the Pi
 * stores each call first, then tells this board to send the FWD_ACK.
 */
void role_hub_radio_run(void);

#ifdef __cplusplus
}
#endif
