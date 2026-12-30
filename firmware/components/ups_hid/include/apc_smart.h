/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * APC's "Smart signaling" (UPS-Link), spoken over the RS-232 port of older
 * Smart-UPS, Matrix-UPS and Back-UPS Pro models (2400 baud, 8N1). Our own
 * implementation; the facts (letters, flag bits, alert characters) are from
 * NUT's apcsmart driver. Newer Smart-UPS (SMT, SMX) speak Microlink on their
 * serial port instead, which this is not.
 *
 * One letter asks, one line ending "\r\n" answers. Other letters on this port
 * cut the outlets (S, K, Z, @), simulate a power failure (U), start tests or a
 * calibration (W, D, A) or edit settings (-), so the only bytes that may ever
 * be sent are apcs_request()'s. No I/O here: tools/test/test_apc_smart.py
 * compiles and runs it on the host. */
#ifndef UPSA_APC_SMART_H
#define UPSA_APC_SMART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Status bits. All clear: the outlets are off. */
#define APCS_ONLINE         0x08
#define APCS_ON_BATTERY     0x10
#define APCS_OVERLOAD       0x20
#define APCS_BATTERY_LOW    0x40
#define APCS_REPLACE        0x80

typedef enum {
    APCS_HELLO = 0,             /* answered "SM"; readings are refused before it */
    APCS_MODEL, APCS_SERIAL, APCS_FIRMWARE,
    APCS_STATUS,
    APCS_INPUT_V, APCS_OUTPUT_V, APCS_LOAD, APCS_CHARGE, APCS_BATTERY_V,
    APCS_RUNTIME, APCS_FREQUENCY,
    APCS_REQUESTS
} apcs_request_t;
const char *apcs_request(apcs_request_t r);     /* NULL for anything else */

/* The text of a reply of n bytes into out: alert characters, which the UPS may
 * send at any moment, dropped and spaces trimmed. False for no whole line, an
 * empty one, "NA" (this model has no such reading), or one too long for out. */
bool apcs_text(const char *s, size_t n, char *out, size_t cap);
bool apcs_is_hello(const char *s, size_t n);
bool apcs_status(const char *s, size_t n, uint8_t *flags);      /* two hex digits */
/* A number from 0 to max. The runtime ends in ':' and is in minutes. */
bool apcs_number(const char *s, size_t n, float max, float *v);

#endif
