#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Stress-test role: sends random alerts continuously and logs ACK statistics.
 *
 * For SPARE TEST BOARDS ONLY. Never flash this onto a board that is on a ward.
 * Build it in its own directory:  idf.py -B build_stress -DCC_ROLE_STRESS=1 build
 */
void role_stress_run(void);

#ifdef __cplusplus
}
#endif
