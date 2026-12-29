/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What the screen's double-size page says, and drawing text at twice the font's
 * size. No ESP-IDF here, so it is tested on the host.
 */
#ifndef UPSA_DISPLAY_CORE_H
#define UPSA_DISPLAY_CORE_H

#include <stdint.h>
#include "ups_data.h"

#define DISP_W          128
#define DISP_PAGES      8         /* rows of 8 pixels */
#define DISP_BIG_COLS   10        /* 12 px a character, room for the 3 px burn-in shift */
#define DISP_SMALL_COLS 21

/* Battery, runtime, and watts with load. A line is "" when the UPS gives none
 * of it. Watts worked out from load are marked ~. */
void display_big_lines(const ups_data_t *d, char out[3][DISP_BIG_COLS + 1]);

/* "26.7V IN 120 OUT 121": battery, input and output voltage, those given. */
void display_volts_line(const ups_data_t *d, char out[DISP_SMALL_COLS + 1]);

/* Draw s at twice the size into rows `row` and `row + 1` of a 128x64
 * page-major frame. Clipped at the right edge and the last row. */
void display_fb_text2x(uint8_t *fb, int row, int col_px, const char *s);

#endif /* UPSA_DISPLAY_CORE_H */
