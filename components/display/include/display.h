#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the onboard SSD1306 128x64 OLED on Heltec V3.x.
 *
 * Enables the Vext rail (GPIO 36 LOW), creates the I2C bus (SDA=17, SCL=18
 * by default), resets the panel (RST=21) and turns it on with a blank screen.
 *
 * If the panel is missing or disabled in menuconfig, this returns false and
 * every other display_* call becomes a no-op, so callers never need to check.
 *
 * Layout: 8 text rows (0..7), 21 characters per row in the small font.
 * Drawing calls only update the framebuffer; call display_flush() to show it.
 *
 * @return true if the display is ready.
 */
bool display_init(void);

/**
 * @brief Clear the whole framebuffer.
 */
void display_clear(void);

/**
 * @brief Draw an inverted (white bar) header on row 0.
 */
void display_header(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/**
 * @brief Draw one line of small text (6x8 cells, 21 chars), replacing the row.
 *
 * @param row Text row 0..7.
 */
void display_print(uint8_t row, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/**
 * @brief Same as display_print(), but white-on-black (for highlighting a row).
 *
 * @param row Text row 0..7.
 */
void display_print_inverted(uint8_t row, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/**
 * @brief Draw centered double-size text (12x16 cells, 10 chars) on rows row and row+1.
 *
 * @param row Top text row 0..6.
 */
void display_print_big(uint8_t row, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/**
 * @brief Push the framebuffer to the panel (~25 ms over 400 kHz I2C).
 */
void display_flush(void);

/**
 * @brief Draw one of the 8x8 key icons (CC_ICON_* numbers; 0 draws nothing) at pixel column x.
 * Small: inside text row `row`. Big: 16x16 over rows `row` and `row + 1`.
 * Call after the text of those rows, which clears them.
 */
void display_icon(uint8_t row, int x, uint8_t icon, bool big);

/** @brief Panel brightness 0..255 (SSD1306 contrast). The panel starts at the driver default. */
void display_set_contrast(uint8_t level);

/**
 * @brief Turn the panel off (lowest OLED current). Call before deep sleep.
 */
void display_sleep(void);

#ifdef __cplusplus
}
#endif
