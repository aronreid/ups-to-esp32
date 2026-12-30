/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * CyberPower's text protocol, spoken over the RS-232 port of some of its
 * UPSes (2400 baud, 8N1). Our own implementation; the facts (requests, field
 * letters, flag bits) are from NUT's powerpanel driver, powerp-txt.c.
 *
 * This is the decoding half: no I/O, so tools/test/test_powerpanel.py compiles
 * and runs it on the host. Read-only: the only bytes that may ever be sent are
 * pp_request()'s. Other letters on this port start tests, change settings or
 * cut the outlets, and NUT's own start-up sends "C" (cancel shutdown), which
 * is not copied here.
 *
 *   P4  identity:  #<model>,<firmware>,<serial>,<maker>\r
 *   P2  rating:    #<VA>,<watts>,<nominal V>,<Hz low>,<Hz high>[,..]\r
 *   D   readings:  #I<in V>O<out V>L<load %>B<charge %>...S<flag bytes>\r
 *
 * D is a request for calibration on an old APC serial UPS, so it is sent only
 * after P4 was answered as above.
 */
#ifndef UPSA_POWERPANEL_H
#define UPSA_POWERPANEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PP_ABSENT (-1.0f)

/* The first flag byte. */
#define PP_ON_BATTERY   0x40
#define PP_BATTERY_LOW  0x20
#define PP_TEST         0x08        /* a byte of 0 is: outlets off */

typedef enum { PP_WAKE = 0, PP_IDENT, PP_RATING, PP_STATUS, PP_REQUESTS } pp_request_t;
const char *pp_request(pp_request_t r);         /* NULL for anything else */

typedef struct { char model[32], firmware[32], serial[32], mfr[32]; } pp_ident_t;
typedef struct { float va, watts, voltage; } pp_rating_t;
typedef struct {
    float input_voltage, output_voltage, load, charge;          /* always given */
    float input_frequency, output_frequency, battery_voltage;   /* PP_ABSENT if not */
    float temperature, runtime_s;
    uint8_t flags;
} pp_status_t;

/* Each takes a reply of n bytes (not NUL-terminated) and is false for anything
 * that is not that reply, whole: no '#', no '\r', too few fields, a value out
 * of any UPS's range. */
bool pp_parse_ident(const char *s, size_t n, pp_ident_t *out);
bool pp_parse_rating(const char *s, size_t n, pp_rating_t *out);
bool pp_parse_status(const char *s, size_t n, pp_status_t *out);

#endif
