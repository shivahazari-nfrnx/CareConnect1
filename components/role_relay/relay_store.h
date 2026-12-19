#pragma once

#include <cstddef>
#include <cstdint>

#include "careconnect_packet.h"

/*
 * Relay state kept in flash (NVS), so a power cut or reboot does not lose calls.
 *
 * What is saved, as one record:
 *   - the forward queue: calls the relay has ACKed to the patient but the hub has
 *     not confirmed yet (the ready-to-send FWD frames, in queue order);
 *   - the request list on the OLED: open calls (patient, kind, repeat count).
 *
 * The relay saves after every change and BEFORE it ACKs a patient or a child relay,
 * so an ACKed call is always in flash. Retry counters and timers are not saved:
 * after a restart every restored call is retried from the start.
 */

struct StoredRequest {
    uint16_t src;
    uint8_t  kind;
    uint8_t  count;
};

/** @brief Open NVS (initialising it if needed). Returns false if flash storage is unusable. */
bool relay_store_init(void);

/**
 * @brief Load the saved state.
 * @param q       Out: saved FWD frames, in queue order (at most q_max)
 * @param q_len   Out: number of frames
 * @param r       Out: saved OLED rows, newest first (at most r_max)
 * @param r_len   Out: number of rows
 * @return true if a valid record was found (counts may be 0); false if nothing was saved
 *         or the record was from an older firmware layout (then it is ignored).
 */
bool relay_store_load(CareConnectPacket *q, size_t q_max, size_t *q_len,
                      StoredRequest *r, size_t r_max, size_t *r_len);

/**
 * @brief Save the whole state. Skips the flash write when nothing changed since the last save.
 * @return true when the state is in flash (written now or already identical).
 */
bool relay_store_save(const CareConnectPacket *q, size_t q_len, const StoredRequest *r, size_t r_len);

/**
 * @brief Save the IDs of the buttons this relay looks after (written only when the list changes).
 */
bool relay_store_save_buttons(const uint16_t *ids, size_t n);

/** @brief Load the saved button IDs. Returns the number loaded (0 if none). */
size_t relay_store_load_buttons(uint16_t *ids, size_t max);

/** @brief Save the floor's key labels (Update 11). Written only when the Pi sends a change. */
bool relay_store_save_labels(const CcLabelSet &set);

/** @brief Load the saved key labels. Returns false (set untouched) when none are saved. */
bool relay_store_load_labels(CcLabelSet *set);

/** @brief Time the last real flash write took, in ms (for the log). */
uint32_t relay_store_last_write_ms(void);
