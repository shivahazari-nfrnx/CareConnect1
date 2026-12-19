#include "esp_log.h"
#include "role_patient.h"
#include "role_relay.h"
#include "role_stress.h"
#include "role_hub_radio.h"

static const char *TAG = "main";

/**
 * @brief Role selection (set per build directory from main/CMakeLists.txt):
 *   CARECONNECT_ROLE_IS_RELAY  -> Floor Relay (LoRa RX, dedup, ACK, forward queue to the hub, OLED list)
 *   CARECONNECT_ROLE_IS_STRESS -> Stress test (random alerts, spare test boards only)
 *   CARECONNECT_ROLE_IS_HUB_RADIO -> Hub radio on the Raspberry Pi's USB (LoRa <-> Pi bridge)
 *   neither                    -> Patient Call Button Node (deep sleep, EXT1 wakeup, LoRa TX, sleep)
 */
#ifndef CARECONNECT_ROLE_IS_RELAY
#define CARECONNECT_ROLE_IS_RELAY 0
#endif
#ifndef CARECONNECT_ROLE_IS_STRESS
#define CARECONNECT_ROLE_IS_STRESS 0
#endif
#ifndef CARECONNECT_ROLE_IS_HUB_RADIO
#define CARECONNECT_ROLE_IS_HUB_RADIO 0
#endif

extern "C" void app_main(void)
{
#if CARECONNECT_ROLE_IS_RELAY
    ESP_LOGI(TAG, "Starting CareConnect Nurse Call System (Role: Floor Relay)...");
    role_relay_run();
    ESP_LOGI(TAG, "Floor Relay initialized. FreeRTOS relay_task running in background.");
#elif CARECONNECT_ROLE_IS_HUB_RADIO
    ESP_LOGI(TAG, "Starting CareConnect Nurse Call System (Role: Hub Radio)...");
    role_hub_radio_run();
#elif CARECONNECT_ROLE_IS_STRESS
    ESP_LOGI(TAG, "Starting CareConnect Nurse Call System (Role: Stress Test)...");
    role_stress_run();
#else
    ESP_LOGI(TAG, "Starting CareConnect Nurse Call System (Role: Patient Node)...");
    role_patient_run();
#endif
}
