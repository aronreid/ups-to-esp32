/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "apc_smart.h"
#include <string.h>

const char *apcs_request(apcs_request_t r)
{
    static const char *const q[APCS_REQUESTS] = {
        [APCS_HELLO] = "Y", [APCS_MODEL] = "\001", [APCS_SERIAL] = "n", [APCS_FIRMWARE] = "b",
        [APCS_STATUS] = "Q", [APCS_INPUT_V] = "L", [APCS_OUTPUT_V] = "O", [APCS_LOAD] = "P",
        [APCS_CHARGE] = "f", [APCS_BATTERY_V] = "B", [APCS_RUNTIME] = "j", [APCS_FREQUENCY] = "F",
    };
    return (unsigned)r < APCS_REQUESTS ? q[r] : NULL;
}

bool apcs_text(const char *s, size_t n, char *out, size_t cap)
{
    if (!n || s[n - 1] != '\n' || !cap) return false;
    size_t o = 0;
    for (size_t i = 0; i + 1 < n; i++) {
        char c = s[i];
        if (c == '\n') return false;                    /* two replies run together */
        if (c == '\r' || c == '\0' || strchr("|&$!%+#?=", c)) continue;
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) return false;
        if (c == ' ' && !o) continue;
        if (o + 1 >= cap) return false;
        out[o++] = c;
    }
    while (o && out[o - 1] == ' ') o--;
    out[o] = '\0';
    return o && strcmp(out, "NA");
}

bool apcs_is_hello(const char *s, size_t n)
{
    char t[8];
    return apcs_text(s, n, t, sizeof(t)) && !strcmp(t, "SM");
}

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10
         : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

bool apcs_status(const char *s, size_t n, uint8_t *flags)
{
    char t[8];
    if (!apcs_text(s, n, t, sizeof(t)) || strlen(t) != 2 || hex(t[0]) < 0 || hex(t[1]) < 0) return false;
    *flags = (uint8_t)(hex(t[0]) * 16 + hex(t[1]));
    return true;
}

bool apcs_number(const char *s, size_t n, float max, float *v)
{
    char t[16];
    if (!apcs_text(s, n, t, sizeof(t))) return false;
    size_t len = strlen(t);
    if (t[len - 1] == ':') t[--len] = '\0';
    float x = 0, unit = 1;
    int digits = 0;
    bool point = false;
    for (size_t i = 0; i < len; i++) {
        if (t[i] == '.' && !point) { point = true; continue; }
        if (t[i] < '0' || t[i] > '9') return false;
        digits++;
        if (point) x += (float)(t[i] - '0') * (unit /= 10);
        else x = x * 10 + (float)(t[i] - '0');
    }
    if (!digits || x > max) return false;
    *v = x;
    return true;
}
