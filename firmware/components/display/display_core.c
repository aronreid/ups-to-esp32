/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "display_core.h"
#include "font5x7.h"
#include <stdio.h>
#include <string.h>

/* A reading as a whole number that cannot outgrow its line. */
static int whole(float v, int max)
{
    return v >= (float)max ? max : v <= 0 ? 0 : (int)(v + 0.5f);
}

/* Copy t into a line of `cols` characters, cut to fit. */
static void put(char *out, size_t cols, const char *t)
{
    size_t n = strlen(t);
    if (n > cols) n = cols;
    memcpy(out, t, n);
    out[n] = '\0';
}

void display_big_lines(const ups_data_t *d, char out[3][DISP_BIG_COLS + 1])
{
    char t[48];
    out[0][0] = out[1][0] = out[2][0] = '\0';

    if (ups_valid(d->battery_charge)) {
        snprintf(t, sizeof(t), "BATT %d%%", whole(d->battery_charge, 100));
        put(out[0], DISP_BIG_COLS, t);
    }

    if (ups_valid(d->battery_runtime)) {
        /* Rounded down: a UPS with 90 seconds left has 1 minute, not 2. */
        int min = d->battery_runtime >= 99999 * 60.0f ? 99999 : (int)(d->battery_runtime / 60);
        snprintf(t, sizeof(t), min < 100 ? "RUN %d MIN" : min < 1000 ? "RUN %dMIN" : "RUN %dM", min);
        put(out[1], DISP_BIG_COLS, t);
    }

    bool est;
    float w = ups_power_watts(d, &est);
    char watts[16] = "", load[16] = "";
    if (ups_valid(w)) snprintf(watts, sizeof(watts), "%s%dW", est ? "~" : "", whole(w, 99999));
    if (ups_valid(d->ups_load)) snprintf(load, sizeof(load), "%d%%", whole(d->ups_load, 999));

    int room = DISP_BIG_COLS - (int)strlen(watts) - (int)strlen(load);
    if (!watts[0])                 snprintf(t, sizeof(t), "%s%s", load[0] ? "LOAD " : "", load);
    else if (!load[0] || room < 0) snprintf(t, sizeof(t), "%s", watts);     /* watts, if only one fits */
    else {
        if (!room) load[strlen(load) - 1] = '\0';     /* a full line: the gap matters more than the % */
        snprintf(t, sizeof(t), "%s%s%s", watts, room > 1 ? "  " : " ", load);
    }
    put(out[2], DISP_BIG_COLS, t);
}

void display_volts_line(const ups_data_t *d, char out[DISP_SMALL_COLS + 1])
{
    char b[16] = "", i[16] = "", o[16] = "", t[48];
    if (ups_valid(d->battery_voltage)) snprintf(b, sizeof(b), "%.1fV ", (double)d->battery_voltage);
    if (ups_valid(d->input_voltage))   snprintf(i, sizeof(i), "IN %d ", whole(d->input_voltage, 999));
    if (ups_valid(d->output_voltage))  snprintf(o, sizeof(o), "OUT %d", whole(d->output_voltage, 999));
    snprintf(t, sizeof(t), "%s%s%s", b, i, o);
    size_t n = strlen(t);
    if (n && t[n - 1] == ' ') t[n - 1] = '\0';
    put(out, DISP_SMALL_COLS, t);
}

/* Each of the low four bits twice: 0b0101 -> 0b00110011. */
static uint8_t twice(uint8_t v)
{
    uint8_t r = 0;
    for (int i = 0; i < 4; i++) if (v & (1 << i)) r |= (uint8_t)(3 << (2 * i));
    return r;
}

void display_fb_text2x(uint8_t *fb, int row, int col_px, const char *s)
{
    if (row < 0 || row + 1 >= DISP_PAGES || col_px < 0) return;
    uint8_t *top = &fb[row * DISP_W], *bot = top + DISP_W;
    for (int x = col_px; *s && x + 2 * FONT_WIDTH <= DISP_W; s++, x += 2 * FONT_ADVANCE) {
        const uint8_t *g = font5x7[font_index(*s)];
        for (int i = 0; i < FONT_WIDTH; i++) {
            top[x + 2 * i] = top[x + 2 * i + 1] = twice(g[i] & 0x0F);
            bot[x + 2 * i] = bot[x + 2 * i + 1] = twice(g[i] >> 4);
        }
    }
}
