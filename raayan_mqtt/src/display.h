/*
 * Tiny text UI for the ILI9341 (no LVGL).
 * Uses only display_write() + a built-in 5x7 font. ~3 KB flash, ~2 KB RAM.
 */
#ifndef UI_DISPLAY_H
#define UI_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/drivers/rtc.h>

#define UI_RGB(r, g, b) \
	((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define UI_GREEN  UI_RGB(0, 220, 0)
#define UI_YELLOW UI_RGB(255, 200, 0)
#define UI_ORANGE UI_RGB(255, 120, 0)
#define UI_RED    UI_RGB(255, 0, 0)

/* Returns 0 on success, negative errno if the display is not ready. */
int ui_init(void);

/* Redraws only the lines whose text changed. */
void ui_show_status(float temp_c, bool sensor_ok, const char *state_text,
		    uint16_t state_color, const struct rtc_time *t);

#endif
