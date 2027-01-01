// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
/* Moving a board that already has a network to another one: tried once,
 * stored only if it works.
 *
 * The new details wait here, in RTC memory, across the restart onto the new
 * network, while flash still holds the old ones. Joined: they are stored.
 * Not joined: the board restarts onto the old network, and this record carries
 * the reason back for the page. A power cut or a crash part way also ends on
 * the old network, because taking the record clears it and only a software
 * restart may take it.
 *
 * No ESP-IDF here beyond netmgr.h's types, so the host can run it
 * (tools/test/test_netmgr_try.py). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "netmgr.h"

#define NETMGR_MOVE_ARMED   0x54525931u     /* "TRY1": join this at the next start */
#define NETMGR_MOVE_FAILED  0x54525946u     /* "TRYF": it did not work, and why */

typedef struct {
    uint32_t magic;
    uint8_t  serial;            /* asked for over the serial console (Improv) */
    char     ssid[33];
    char     pass[65];
    char     why[96];
    netmgr_ipcfg_t ip;
} netmgr_try_rec_t;

static inline void netmgr_try_clear(netmgr_try_rec_t *r) { memset(r, 0, sizeof(*r)); }

static inline void netmgr_try_arm(netmgr_try_rec_t *r, const char *ssid, const char *pass,
                                  const netmgr_ipcfg_t *ip)
{
    netmgr_try_clear(r);
    snprintf(r->ssid, sizeof(r->ssid), "%s", ssid);
    snprintf(r->pass, sizeof(r->pass), "%s", pass ? pass : "");
    if (ip) r->ip = *ip;
    r->magic = NETMGR_MOVE_ARMED;
}

/* At start: is there a network to try? Copied out, and the record cleared
 * whatever the answer, unless it is a failure still to be read. */
static inline bool netmgr_try_take(netmgr_try_rec_t *r, bool sw_restart, netmgr_try_rec_t *out)
{
    if (sw_restart && r->magic == NETMGR_MOVE_FAILED) return false;
    bool ok = sw_restart && r->magic == NETMGR_MOVE_ARMED && r->ssid[0] &&
              memchr(r->ssid, '\0', sizeof(r->ssid)) && memchr(r->pass, '\0', sizeof(r->pass));
    if (ok) *out = *r;
    netmgr_try_clear(r);
    return ok;
}

static inline void netmgr_try_fail(netmgr_try_rec_t *r, const char *ssid, const char *why)
{
    netmgr_try_clear(r);
    snprintf(r->ssid, sizeof(r->ssid), "%s", ssid);
    snprintf(r->why, sizeof(r->why), "%s", why);
    r->magic = NETMGR_MOVE_FAILED;
}

/* At start: did the last try fail? Read once: the next restart forgets it. */
static inline bool netmgr_try_take_failed(netmgr_try_rec_t *r, bool sw_restart,
                                          char *ssid, size_t ssid_cap, char *why, size_t why_cap)
{
    if (r->magic != NETMGR_MOVE_FAILED) return false;
    bool ok = sw_restart && memchr(r->ssid, '\0', sizeof(r->ssid)) &&
              memchr(r->why, '\0', sizeof(r->why));
    if (ok) {
        snprintf(ssid, ssid_cap, "%s", r->ssid);
        snprintf(why, why_cap, "%s", r->why);
    }
    netmgr_try_clear(r);
    return ok;
}
