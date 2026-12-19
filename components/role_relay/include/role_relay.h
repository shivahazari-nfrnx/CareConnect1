#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the Floor Relay (F2) role.
 *
 * Configures the LoRa DIO1 interrupt GPIO, creates the relay FreeRTOS task,
 * and returns immediately so that app_main is not blocked.
 */
void role_relay_run(void);

#ifdef __cplusplus
}
#endif

