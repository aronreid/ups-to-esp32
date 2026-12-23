/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * FSD, NUT's forced shutdown: a primary upsmon sets it, and every client sees
 * it at the front of ups.status and shuts down.
 *
 * upsd keeps it until upsd restarts, which works there because upsd runs on
 * the primary and goes down with it. This board can stay powered throughout,
 * and a flag kept for good would shut every machine down again as it started.
 * So it ends once the UPS is on mains, but never sooner than NUT_FSD_HOLD_S
 * after it was set: power can come back just after the primary has committed
 * to shutting down, and the others (upsmon asks every 5 s) must still hear.
 *
 * Kept free of ESP-IDF so tools/test/test_nut_fsd.py can run it on the host.
 */
#ifndef UPSA_NUT_FSD_H
#define UPSA_NUT_FSD_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NUT_FSD_HOLD_S 60

/* Seconds since boot when it was set, plus one; 0 is not set. */
typedef _Atomic uint32_t nut_fsd_t;

static inline void nut_fsd_set(nut_fsd_t *f, uint32_t now_s) { atomic_store(f, now_s + 1); }

/* Is it in force? Ends it when its time is up. */
static inline bool nut_fsd_active(nut_fsd_t *f, uint32_t now_s, bool on_mains)
{
    uint32_t at = atomic_load(f);
    if (!at) return false;
    if (!on_mains || now_s - (at - 1) < NUT_FSD_HOLD_S) return true;
    /* Not if another client set it again meanwhile. */
    return !atomic_compare_exchange_strong(f, &at, 0);
}

/* On mains by a NUT status string: OL among its words, and not OB. */
static inline bool nut_status_on_mains(const char *st)
{
    bool ol = false;
    while (*st) {
        size_t n = strcspn(st, " ");
        if (n == 2 && !strncmp(st, "OB", 2)) return false;
        if (n == 2 && !strncmp(st, "OL", 2)) ol = true;
        st += n;
        st += strspn(st, " ");
    }
    return ol;
}

/* "FSD " in front of the status, as upsd sends it. */
static inline void nut_fsd_prefix(char *st, size_t cap)
{
    size_t n = strlen(st);
    if (cap < 5) return;
    if (n > cap - 5) n = cap - 5;
    memmove(st + 4, st, n);
    memcpy(st, "FSD ", 4);
    st[n + 4] = '\0';
}

#endif
