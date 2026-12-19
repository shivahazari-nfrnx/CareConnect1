#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Main execution function for the patient role in the nurse call system.
 *
 * Inspects the system wakeup cause (EXT1 button press, timer heartbeat, or cold boot),
 * handles the event accordingly, configures EXT1 wakeup for all 4 call buttons,
 * schedules a 15-minute heartbeat timer wakeup, and enters deep sleep.
 */
void role_patient_run(void);

#ifdef __cplusplus
}
#endif

