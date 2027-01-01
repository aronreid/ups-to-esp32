/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The pure half of NUT's variable tables: which table a UPS gets, whether a
 * row matches a field, and how a value is formatted and sanity-checked. No
 * ESP-IDF, so tools/test/test_vars.py runs exactly this code on the host
 * against real descriptors and NUT's own decoded values. ups_hid.c does the
 * USB reads and holds the results.
 */
#ifndef UPSA_UPS_VARS_H
#define UPSA_UPS_VARS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hid_parser.h"
#include "ups_vartab.h"

/* NUT's subdriver for a USB ID: exact VID:PID first, then the vendor; -1 for
 * none (the common rows). `vendor` and `product` are the device's USB
 * strings (NULL if unknown): some of NUT's claims depend on them. */
int  ups_vars_sub_for(uint16_t vid, uint16_t pid, const char *vendor, const char *product);

/* An APC's USB product string carries its firmware after the model:
 * "Back-UPS ES 650G1 FW:906.W1 .D", sometimes with "USB FW:..." after that.
 * As NUT's apc-hid.c apc_format_model() does: the model is the part before
 * " FW:", the firmware the part after it, up to " USB FW:". Only for APC
 * (0x051D); anything else, or a string without "FW:", is copied unchanged
 * with fw empty. */
void ups_vars_split_model(uint16_t vid, const char *product, char *model, size_t model_cap,
                          char *fw, size_t fw_cap);

/* An Eaton/MGE's model as NUT's mge-hid.c mge_format_model() names it, from
 * the USB product string and the UPS's own iModel string (or, where that is
 * empty, its nominal VA as a whole number): the table's name for the pair
 * ("Ellipse PRO" + "1600" is "Eaton 5S1600"), else "<product> <imodel>".
 * An empty `imodel` leaves the product string as the model. Returns NUT's
 * series type for the unit (ups_mge_type_default when the table has no row),
 * which decides whether PowerSummary's voltage is the battery's. */
uint16_t ups_vars_mge_model(const char *product, const char *imodel, char *out, size_t cap);

/* Can row `r` ever give a value on an Eaton/MGE of series type `mge_type`?
 * False only for the PowerSummary voltage rows on a series NUT does not take
 * them from: such a row is not bound, so it costs no slot and no USB read. */
bool ups_vars_row_live(uint16_t mge_type, const ups_vartab_row_t *r);

/* Is `f` the field `usage` under exactly these collections? */
bool ups_vars_path_matches(const hid_report_map_t *map, const hid_field_t *f,
                           const uint32_t *path, size_t depth, uint32_t usage);

/* Is field `f` of `map` the one row `r` names: same usage, same full path? */
bool ups_vars_row_matches(const hid_report_map_t *map, const hid_field_t *f,
                          const ups_vartab_row_t *r);

/* Is field `f` the one status row `r` names: same usage, same full path? */
bool ups_vars_st_matches(const hid_report_map_t *map, const hid_field_t *f,
                         const ups_st_row_t *r);

/* One status row's value through its lookup, as NUT's process_boolean_info()
 * with the row's info_lkp_t: sets or clears a token in `bits`. */
void ups_vars_st_apply(uint32_t *bits, const ups_st_row_t *r, long v);

/* RunTimeToEmpty a UGREEN sends on mains for "unknown" (ugreen-hid.c): no
 * runtime, rather than about 18 hours. */
#define UPS_RUNTIME_UNKNOWN 65535

/* What a UPS's own corrections have decided so far (cps-hid.c's statics, one
 * set per attached UPS), and how to look up another variable's current value
 * (battery.voltage.nominal, input.frequency.nominal...). Zero it, then call
 * ups_vars_state_init() at each attach. */
typedef struct {
    bool   cps_scale;               /* 0764:0501: NUT's cps_battery_scale() */
    bool   batt_checked;
    double batt_scale;
    uint16_t batt_waits;            /* reads held back waiting for the nominal */
    bool   freq_checked[2];         /* [0] input, [1] output */
    double freq_scale[2];
    uint16_t mge_type;              /* mge-hid.c's mge_type, from ups_vars_mge_model() */
    bool (*lookup)(void *ctx, const char *name, double *value);
    void  *lookup_ctx;
} ups_vars_state_t;

/* CyberPower battery voltage: reads held back waiting for
 * battery.voltage.nominal before the unscaled value is published. */
#define CPS_BATT_NOMINAL_WAITS 30

void ups_vars_state_init(ups_vars_state_t *st, uint16_t vid, uint16_t pid,
                         bool (*lookup)(void *, const char *, double *), void *ctx);

/* The value NUT would publish for row `r` from one report's payload, or false
 * for no value: not in the lookup, outside what any working UPS reports, or
 * (CyberPower battery voltage) not decidable yet. VCONV_STRINGID needs a USB
 * read and is not handled here (false). */
bool ups_vars_format(ups_vars_state_t *st, const ups_vartab_row_t *r, const hid_field_t *f,
                     const uint8_t *payload, int len, char *out, size_t cap);

#endif
