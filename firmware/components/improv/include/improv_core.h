/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Improv Wi-Fi over serial (https://www.improv-wifi.com/serial/): framing,
 * checksums and the RPC payloads. Pure C with no ESP-IDF in it, so
 * tools/test/test_improv.py compiles it on the host and feeds it packets.
 *
 * A frame, both ways:
 *   "IMPROV" | version (1) | type | length | data[length] | checksum
 * The checksum is the low byte of the sum of every byte before it. Browsers
 * add a newline after the checksum; the board sends one before and after a
 * frame, so a frame never starts in the middle of a log line.
 *
 * The console carries the log as well, so the parser sees every byte typed or
 * sent to the board. It takes a byte only once a whole "IMPROV" header has
 * arrived, and a frame that stops arriving is dropped after a second, so
 * stray bytes can never hold the console's own commands up for long.
 */
#ifndef UPSA_IMPROV_CORE_H
#define UPSA_IMPROV_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IMPROV_VERSION          1
#define IMPROV_HDR_LEN          9           /* "IMPROV", version, type, length */
#define IMPROV_FRAME_MAX        (IMPROV_HDR_LEN + 255 + 1)
#define IMPROV_STALL_MS         1000        /* a frame must arrive within this */

/* Packet types. */
#define IMPROV_TYPE_STATE       0x01
#define IMPROV_TYPE_ERROR       0x02
#define IMPROV_TYPE_RPC         0x03
#define IMPROV_TYPE_RPC_RESULT  0x04

/* States. */
#define IMPROV_STATE_READY          0x02    /* "authorized": send Wi-Fi settings */
#define IMPROV_STATE_PROVISIONING   0x03
#define IMPROV_STATE_PROVISIONED    0x04

/* Errors. */
#define IMPROV_ERR_NONE             0x00
#define IMPROV_ERR_INVALID_RPC      0x01
#define IMPROV_ERR_UNKNOWN_RPC      0x02
#define IMPROV_ERR_UNABLE_TO_CONNECT 0x03
#define IMPROV_ERR_UNKNOWN          0xFF

/* RPC commands. */
#define IMPROV_CMD_WIFI_SETTINGS    0x01
#define IMPROV_CMD_GET_STATE        0x02
#define IMPROV_CMD_GET_INFO         0x03
#define IMPROV_CMD_GET_NETWORKS     0x04

static const char improv_magic[6] = { 'I', 'M', 'P', 'R', 'O', 'V' };

typedef struct {
    uint8_t buf[IMPROV_FRAME_MAX];
    uint16_t n;             /* bytes of the frame (or header) so far */
    bool done;              /* buf holds a finished frame; cleared by the next byte */
    uint32_t last_ms;       /* when the last byte of an unfinished frame came */
} improv_parser_t;

/* What one byte was. */
typedef enum {
    IMPROV_PASS = 0,    /* not part of a frame: the console line reader gets it */
    IMPROV_TAKEN,       /* inside a frame (from the header's last letter on)    */
    IMPROV_PACKET,      /* the last byte of a good frame: see improv_packet()   */
    IMPROV_BAD,         /* the last byte of a frame that failed its checksum or
                           version: dropped, and nothing is answered            */
} improv_byte_t;

static inline void improv_parser_init(improv_parser_t *p)
{
    memset(p, 0, sizeof(*p));
}

static inline improv_byte_t improv_parse(improv_parser_t *p, uint8_t c, uint32_t now_ms)
{
    if (p->done) { p->n = 0; p->done = false; }
    if (p->n && (uint32_t)(now_ms - p->last_ms) > IMPROV_STALL_MS) p->n = 0;   /* stalled */
    p->last_ms = now_ms;

    if (p->n < sizeof(improv_magic)) {
        if (c != (uint8_t)improv_magic[p->n]) {
            /* Not the next letter. It may still start a new header. */
            p->n = 0;
            if (c != (uint8_t)improv_magic[0]) return IMPROV_PASS;
        }
        p->buf[p->n++] = c;
        return p->n == sizeof(improv_magic) ? IMPROV_TAKEN : IMPROV_PASS;
    }

    p->buf[p->n++] = c;
    if (p->n < IMPROV_HDR_LEN) return IMPROV_TAKEN;
    uint16_t total = (uint16_t)(IMPROV_HDR_LEN + p->buf[8] + 1);
    if (p->n < total) return IMPROV_TAKEN;

    p->done = true;
    uint8_t sum = 0;
    for (uint16_t i = 0; i < total - 1; i++) sum = (uint8_t)(sum + p->buf[i]);
    if (sum != p->buf[total - 1] || p->buf[6] != IMPROV_VERSION) return IMPROV_BAD;
    return IMPROV_PACKET;
}

/* An unfinished frame is waiting for more bytes. */
static inline bool improv_busy(const improv_parser_t *p)
{
    return !p->done && p->n >= sizeof(improv_magic);
}

/* The finished frame's type and data. Valid after IMPROV_PACKET, until the
 * next byte is parsed. */
static inline uint8_t improv_packet(const improv_parser_t *p, const uint8_t **data, uint8_t *len)
{
    *data = p->buf + IMPROV_HDR_LEN;
    *len = p->buf[8];
    return p->buf[7];
}

/* An RPC packet's command and its own data. False if the lengths disagree. */
static inline bool improv_rpc(const uint8_t *data, uint8_t len,
                              uint8_t *cmd, const uint8_t **arg, uint8_t *arg_len)
{
    if (len < 2 || (unsigned)data[1] + 2 != len) return false;
    *cmd = data[0];
    *arg = data + 2;
    *arg_len = data[1];
    return true;
}

/* Wi-Fi settings: ssid length, ssid, password length, password. The network
 * name is 1 to 32 bytes and the password 0 to 64, neither with a NUL in it
 * (they become C strings), and the lengths must add up to the whole. */
static inline bool improv_wifi_settings(const uint8_t *arg, uint8_t len,
                                        char ssid[33], char pass[65])
{
    if (len < 2) return false;
    uint8_t sl = arg[0];
    if (sl < 1 || sl > 32 || 1u + sl + 1u > len) return false;
    uint8_t pl = arg[1 + sl];
    if (pl > 64 || 1u + sl + 1u + pl != len) return false;
    if (memchr(arg + 1, 0, sl) || memchr(arg + 2 + sl, 0, pl)) return false;
    memcpy(ssid, arg + 1, sl);
    ssid[sl] = 0;
    memcpy(pass, arg + 2 + sl, pl);
    pass[pl] = 0;
    return true;
}

/* One frame into out, checksum included, no newlines. 0 if it does not fit.
 * A len of 10 puts 0x0A in the header, which ESP Web Tools cannot read (see
 * improv_result); the board's own state and error frames are 1 long. */
static inline size_t improv_frame(uint8_t *out, size_t cap, uint8_t type,
                                  const uint8_t *data, size_t len)
{
    if (len > 255 || cap < IMPROV_HDR_LEN + len + 1) return 0;
    memcpy(out, improv_magic, sizeof(improv_magic));
    out[6] = IMPROV_VERSION;
    out[7] = type;
    out[8] = (uint8_t)len;
    if (len) memcpy(out + IMPROV_HDR_LEN, data, len);
    uint8_t sum = 0;
    for (size_t i = 0; i < IMPROV_HDR_LEN + len; i++) sum = (uint8_t)(sum + out[i]);
    out[IMPROV_HDR_LEN + len] = sum;
    return IMPROV_HDR_LEN + len + 1;
}

/* An RPC result frame: command, total length, then each string with its
 * length in front. n may be 0 (the empty result that ends a network list).
 * 0 if the strings do not fit one frame. */
static inline size_t improv_result(uint8_t *out, size_t cap, uint8_t cmd,
                                   const char *const *strs, int n)
{
    uint8_t d[255];
    size_t k = 2;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(strs[i]);
        if (l > 255 || k + 1 + l > sizeof(d)) return 0;
        d[k++] = (uint8_t)l;
        memcpy(d + k, strs[i], l);
        k += l;
    }
    d[0] = cmd;
    d[1] = (uint8_t)(k - 2);
    /* ESP Web Tools starts over on every 0x0A it sees before a header is
     * complete, the length byte included, so a frame 10 bytes long never
     * reaches it. One byte past the strings is ignored by readers (they
     * stop at d[1]), so such a result is sent 11 long. */
    if (k == 10) d[k++] = 0;
    return improv_frame(out, cap, IMPROV_TYPE_RPC_RESULT, d, k);
}

/* The URL the browser offers once the board is on Wi-Fi: the address the
 * setup page shows (http://<ip>/), or the board's .local name when it has no
 * address yet. */
static inline void improv_url(char *out, size_t cap, const char *ip, const char *host)
{
    if (ip && ip[0] && strcmp(ip, "0.0.0.0") != 0) {
        snprintf(out, cap, "http://%s/", ip);
    } else {
        snprintf(out, cap, "http://%s.local/", host);
    }
}

#endif /* UPSA_IMPROV_CORE_H */
