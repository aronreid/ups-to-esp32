/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ups_vars.h"
#include "ups_nutstatus.h"
#include "safe_cast.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static bool has(const char *s, const char *sub)
{
    return s && strstr(s, sub);
}

/* The conditions NUT's claim functions add to their USB ID tables, which
 * the generated table cannot carry: several subdrivers list a shared vendor
 * ID and take only devices whose USB strings name them.
 *
 * The Phoenixtec ID 0x06da is the one that bit. mge-hid, idowell-hid and
 * liebert-hid all list 06da:ffff, and mge comes first in NUT's order, so
 * every PowerWalker got the MGE table. NUT's mge_claim() takes 0x06da only
 * for AEG-branded units and idowell_claim() only for GoldenMate packs
 * (Vendor "-BMS-", Product "Smart-Battery"); everything else falls to
 * liebert-hid. The MGE table's Input.[3].PresentStatus.Used row cleared
 * "online" on a PowerWalker VI 3000 RT on mains, which this board reported
 * as OB; NUT, using liebert-hid, says "OL CHRG" for the same unit
 * (networkupstools/nut#1824). mge_claim() likewise takes the KSTAR ID 0x09d6
 * only with Vendor "KSTAR". (NUT master, drivers/mge-hid.c, idowell-hid.c.) */
static bool sub_claims(int sub, uint16_t vid, const char *vendor, const char *product)
{
    const char *name = ups_vartab_subs[sub].name;
    if (!strcmp(name, "mge")) {
        if (vid == 0x06da) return has(vendor, "AEG") || has(product, "AEG");
        if (vid == 0x09d6) return has(vendor, "KSTAR");
    }
    if (!strcmp(name, "idowell") && vid == 0x06da) {
        return has(vendor, "BMS") || has(product, "Smart-Battery");
    }
    return true;
}

int ups_vars_sub_for(uint16_t vid, uint16_t pid, const char *vendor, const char *product)
{
    for (size_t i = 0; i < ups_vartab_id_count; i++) {
        if (ups_vartab_ids[i].vid == vid && ups_vartab_ids[i].pid == pid &&
            sub_claims(ups_vartab_ids[i].sub, vid, vendor, product)) return ups_vartab_ids[i].sub;
    }
    for (size_t i = 0; i < ups_vartab_id_count; i++) {
        if (ups_vartab_ids[i].vid == vid &&
            sub_claims(ups_vartab_ids[i].sub, vid, vendor, product)) return ups_vartab_ids[i].sub;
    }
    return -1;
}

void ups_vars_st_apply(uint32_t *bits, const ups_st_row_t *r, long v)
{
    if (r->nlk == 1 && r->lk[0].value == UPS_ST_NONZERO) {          /* Liebert */
        ups_nutstatus_apply(bits, r->lk[0].token, v == 0);
        return;
    }
    if (r->nlk == 1 && r->lk[0].value == UPS_ST_NONZERO_OFFLINE) {  /* UGREEN */
        ups_nutstatus_apply(bits, r->lk[0].token, v == 0 || (*bits & NST(NST_ONLINE)));
        return;
    }
    for (size_t e = 0; e < r->nlk; e++) {
        if (r->lk[e].value == v) {
            ups_nutstatus_apply(bits, r->lk[e].token, r->lk[e].clear);
            return;
        }
    }
}

bool ups_vars_path_matches(const hid_report_map_t *map, const hid_field_t *f,
                           const uint32_t *path, size_t depth, uint32_t usage)
{
    if ((((uint32_t)f->usage_page << 16) | f->usage) != usage) return false;
    const hid_path_t *p = hid_path(map, f->path);
    return p->depth == depth && memcmp(p->node, path, depth * sizeof(uint32_t)) == 0;
}

bool ups_vars_row_matches(const hid_report_map_t *map, const hid_field_t *f,
                          const ups_vartab_row_t *r)
{
    return ups_vars_path_matches(map, f, &ups_vartab_paths[r->path], r->depth - 1u, r->usage);
}

bool ups_vars_st_matches(const hid_report_map_t *map, const hid_field_t *f,
                         const ups_st_row_t *r)
{
    return ups_vars_path_matches(map, f, &ups_vartab_paths[r->path], r->depth - 1u, r->usage);
}

/* A number NUT would publish, unless it is one no working UPS reports. NUT's
 * own device dumps include an Eaton at 41216 V and a CyberPower at 120%
 * charge; a reading like that is dropped here rather than handed to upsmon. */
static bool fmt_num(const char *name, double v, int dec, char *out, size_t cap)
{
    if (isnan(v) || isinf(v)) return false;
    double lo = -1e9, hi = 1e9;
    if (strstr(name, ".voltage"))                  { lo = 0;   hi = 1000; }
    else if (strstr(name, ".frequency"))           { lo = 0;   hi = 100; }
    /* Signed on units that report it: negative while discharging, which is
     * exactly when it matters. Input/output current stay >= 0. */
    else if (!strcmp(name, "battery.current"))     { lo = -1000; hi = 1000; }
    else if (strstr(name, ".current"))             { lo = 0;   hi = 1000; }
    else if (strstr(name, "temperature"))          { lo = -40; hi = 150; }
    else if (!strncmp(name, "battery.charge", 14)) { lo = 0;   hi = 100; }
    else if (!strcmp(name, "ups.load"))            { lo = 0;   hi = 300; }
    else if (strstr(name, "power"))                { lo = 0;   hi = 100000; }
    if (v < lo || v > hi) return false;
    snprintf(out, cap, "%.*f", dec, v);
    return true;
}

void ups_vars_state_init(ups_vars_state_t *st, uint16_t vid, uint16_t pid,
                         bool (*lookup)(void *, const char *, double *), void *ctx)
{
    memset(st, 0, sizeof(*st));
    /* cps-hid.c enables its scale corrections for exactly one ID, through
     * cps_battery_scale() in its device table. */
    st->cps_scale = (vid == 0x0764 && pid == 0x0501);
    st->batt_scale = 1.0;
    st->freq_scale[0] = st->freq_scale[1] = 1.0;
    st->mge_type = ups_mge_type_default;
    st->lookup = lookup;
    st->lookup_ctx = ctx;
}

static double lookup(ups_vars_state_t *st, const char *name)
{
    double v = 0;
    if (st->lookup && st->lookup(st->lookup_ctx, name, &v)) return v;
    return 0;
}

/* cps-hid.c cps_adjust_frequency_scale(), line for line: decide once whether
 * this unit reports hertz or tenths of a hertz, from the nominal frequency
 * and range if it has them, else the 50 Hz and 60 Hz bands. */
static void cps_freq_decide(ups_vars_state_t *st, double freq, int out)
{
    if (st->freq_checked[out]) return;
    double nom  = lookup(st, out ? "output.frequency.nominal" : "input.frequency.nominal");
    double low  = lookup(st, out ? "output.frequency.low"     : "input.frequency.low");
    double high = lookup(st, out ? "output.frequency.high"    : "input.frequency.high");
    if (nom == 0) {
        if      (45 < low && low <= 50)          nom = 50;
        else if (50 <= high && high <= 55)       nom = 50;
        else if (45 < freq && freq <= 55)        nom = 50;
        else if (450 < freq && freq <= 550)      nom = 50;
        else if (55 < low && low <= 60)          nom = 60;
        else if (60 <= high && high <= 65)       nom = 60;
        else if (55 < freq && freq <= 65)        nom = 60;
        else if (550 < freq && freq <= 650)      nom = 60;
    }
    if (low == 0)  low  = (nom == 0) ? 45.0 : nom * 0.95;
    if (high == 0) high = (nom == 0) ? 65.0 : nom * 1.05;
    if (low <= freq && freq <= high) {
        st->freq_scale[out] = 1.0;  st->freq_checked[out] = true;
    } else if (low <= freq / 10.0 && freq / 10.0 <= high) {
        st->freq_scale[out] = 0.1;  st->freq_checked[out] = true;
    }                               /* else: undecided, try again next read */
}

static bool format_inner(ups_vars_state_t *st, const ups_vartab_row_t *r, const hid_field_t *f,
                         const uint8_t *pl, int len, char *out, size_t cap);

/* A battery voltage against its own nominal. Real packs sit near 0.85-1.2x;
 * outside 0.5-1.6x the reading is wrong, not the battery: NUT's own dumps
 * include a PR1500RT2U at 2.3 V on a 22 V pack, and a PowerWalker VI 750
 * (CyberPower 0601) reads 72 V on 12 V. Dropped rather than published. Both
 * numbers wrong by the same factor (an OL1000EXL: 402 on 360) cannot be told
 * apart from right here, and NUT publishes it the same. */
static bool battery_plausible(ups_vars_state_t *st, const char *out)
{
    double nom = lookup(st, "battery.voltage.nominal");
    if (nom <= 0) return true;
    double v = strtod(out, NULL);
    return v >= 0.5 * nom && v <= 1.6 * nom;
}

bool ups_vars_format(ups_vars_state_t *st, const ups_vartab_row_t *r, const hid_field_t *f,
                     const uint8_t *pl, int len, char *out, size_t cap)
{
    if (!format_inner(st, r, f, pl, len, out, cap)) return false;
    if (!strcmp(r->name, "battery.voltage") && !battery_plausible(st, out)) return false;
    return true;
}

/* mge-hid.c's "switch (mge_type & 0xFF00)": is this unit's series listed? */
static bool mge_series(uint16_t type, const uint16_t *list, size_t n)
{
    for (size_t i = 0; i < n; i++) if ((type & 0xFF00) == list[i]) return true;
    return false;
}

bool ups_vars_row_live(uint16_t mge_type, const ups_vartab_row_t *r)
{
    if (r->conv == VCONV_MGE_BATTVOLT)
        return mge_series(mge_type, ups_mge_battvolt_series, ups_mge_battvolt_series_count);
    if (r->conv == VCONV_MGE_BATTVOLT_NOM)
        return mge_series(mge_type, ups_mge_battnom_series, ups_mge_battnom_series_count);
    return true;
}

static bool format_inner(ups_vars_state_t *st, const ups_vartab_row_t *r, const hid_field_t *f,
                         const uint8_t *pl, int len, char *out, size_t cap)
{
    double v = hid_extract(f, pl, (size_t)len);
    long iv = ups_f2l(v);
    switch (r->conv) {
    case VCONV_NONE:   return fmt_num(r->name, v, r->decimals, out, cap);
    case VCONV_DIV10:  return fmt_num(r->name, v * 0.1, 1, out, cap);
    case VCONV_DIV100: return fmt_num(r->name, v * 0.01, 1, out, cap);
    case VCONV_BEEPER: {
        static const char *w[] = { NULL, "disabled", "enabled", "muted" };
        if (iv < 1 || iv > 3) return false;
        snprintf(out, cap, "%s", w[iv]);
        return true;
    }
    case VCONV_TEST: {                      /* NUT's test_read_info, verbatim */
        static const char *w[] = { NULL, "Done and passed", "Done and warning",
            "Done and error", "Aborted", "In progress", "No test initiated", "Test scheduled" };
        if (iv < 1 || iv > 7) return false;
        snprintf(out, cap, "%s", w[iv]);
        return true;
    }
    case VCONV_YESNO:
        if (iv != 0 && iv != 1) return false;
        snprintf(out, cap, "%s", iv ? "yes" : "no");
        return true;
    case VCONV_ONOFF:
        if (iv != 0 && iv != 1) return false;
        snprintf(out, cap, "%s", iv ? "on" : "off");
        return true;
    case VCONV_DATE:                        /* NUT's date_conversion_fun */
        if (iv == 0) { snprintf(out, cap, "not set"); return true; }
        snprintf(out, cap, "%04ld/%02ld/%02ld", 1980 + (iv >> 9), (iv >> 5) & 0x0F, iv & 0x1F);
        return true;
    case VCONV_KELVIN:                      /* 273..373 is Kelvin, else Celsius */
        return fmt_num(r->name, (v >= 273 && v <= 373) ? v - 273.15 : v, 1, out, cap);
    case VCONV_HEX:
        snprintf(out, cap, "%08lx", (unsigned long)iv);
        return true;
    case VCONV_CPS_BATTCHARGE:             /* cps_battcharge_fun */
        return fmt_num(r->name, v < 100.0 ? v : 100.0, 0, out, cap);
    case VCONV_CPS_BATTVOLT:               /* cps_battvolt_fun */
        if (st->cps_scale && !st->batt_checked) {
            /* cps_adjust_battery_scale(). NUT publishes the unscaled value
             * until the nominal is known; a value that may be 1.5x wrong is
             * held back here instead. */
            double nom = lookup(st, "battery.voltage.nominal");
            if (nom == 0) {
                /* Not for the whole attachment, though: a unit with no
                 * nominal, or whose read of it keeps failing, never had a
                 * battery.voltage at all. After
                 * CPS_BATT_NOMINAL_WAITS tries, the unscaled value, as NUT
                 * publishes it; a nominal that turns up later still decides. */
                if (st->batt_waits < CPS_BATT_NOMINAL_WAITS) {
                    st->batt_waits++;
                    return false;
                }
                return fmt_num(r->name, v, 1, out, cap);
            }
            if (v / nom > 1.4) st->batt_scale = 2.0 / 3;
            st->batt_checked = true;
        }
        return fmt_num(r->name, st->batt_scale * v, 1, out, cap);
    case VCONV_CPS_INFREQ:
    case VCONV_CPS_OUTFREQ: {              /* cps_input_freq_fun, cps_output_freq_fun */
        int o = (r->conv == VCONV_CPS_OUTFREQ);
        if (st->cps_scale) cps_freq_decide(st, v, o);
        return fmt_num(r->name, st->freq_scale[o] * v, 1, out, cap);
    }
    case VCONV_TEMP_NOSENSOR:              /* vertiv_temperature_fun */
        if (v >= 65534 || v <= 0) return false;
        return fmt_num(r->name, v, 1, out, cap);
    case VCONV_RUNTIME_UNKNOWN:            /* ugreen_runtime_fun */
        if (iv == UPS_RUNTIME_UNKNOWN) return false;
        return fmt_num(r->name, v, r->decimals, out, cap);
    case VCONV_MGE_BATTVOLT:               /* mge_battery_voltage_fun */
        if (!mge_series(st->mge_type, ups_mge_battvolt_series, ups_mge_battvolt_series_count))
            return false;
        return fmt_num(r->name, v, 1, out, cap);
    case VCONV_MGE_BATTVOLT_NOM:           /* mge_battery_voltage_nominal_fun */
        if (!mge_series(st->mge_type, ups_mge_battnom_series, ups_mge_battnom_series_count))
            return false;
        if (st->mge_type == ups_mge_battnom_fixed_type) v = ups_mge_battnom_fixed_volts;
        return fmt_num(r->name, v, 0, out, cap);
    case VCONV_STRINGID:
    default:
        return false;
    }
}

void ups_vars_split_model(uint16_t vid, const char *product, char *model, size_t model_cap,
                          char *fw, size_t fw_cap)
{
    if (fw_cap) fw[0] = '\0';
    if (!model_cap) return;
    const char *at = vid == 0x051D ? strstr(product, "FW:") : NULL;
    if (!at) {
        snprintf(model, model_cap, "%s", product);
        return;
    }
    size_t mlen = (size_t)(at - product);
    while (mlen && product[mlen - 1] == ' ') mlen--;
    snprintf(model, model_cap, "%.*s", (int)mlen, product);
    const char *f = at + 3;
    while (*f == ' ') f++;
    const char *usb = strstr(f, "USB FW:");
    size_t flen = usb ? (size_t)(usb - f) : strlen(f);
    while (flen && f[flen - 1] == ' ') flen--;
    if (fw_cap) snprintf(fw, fw_cap, "%.*s", (int)flen, f);
}

uint16_t ups_vars_mge_model(const char *product, const char *imodel, char *out, size_t cap)
{
    /* NUT compares iModel whole, and some table rows end in a space because
     * the unit's string does ("1600 "). Both sides are stripped here: the
     * board's string reads drop trailing spaces. */
    size_t ml = strlen(imodel);
    while (ml && imodel[ml - 1] == ' ') ml--;
    if (!ml) {                              /* nothing to add: as it was */
        if (out != product) snprintf(out, cap, "%s", product);
        return ups_mge_type_default;
    }
    const char *prod = product[0] ? product : "unknown";    /* as NUT, for a failed read */
    uint16_t type = ups_mge_type_default;
    const char *name = NULL;
    for (const uint8_t *p = ups_mge_models; *p && !name; ) {     /* layout: ups_vartab.h */
        bool mine = !strcmp(prod, (const char *)p);
        p += strlen((const char *)p) + 1;
        for (unsigned n = *p++; n; n--) {
            uint16_t t = (uint16_t)((p[0] << 8) | p[1]);
            const char *im = (const char *)p + 2;
            const char *nm = im + strlen(im) + 1;
            p = (const uint8_t *)nm + strlen(nm) + 1;
            if (!mine || name || strlen(im) != ml || memcmp(imodel, im, ml)) continue;
            type = t;                       /* NUT's first match wins */
            name = nm;
        }
    }
    if (name && !name[0]) name = NULL;      /* a series, but no name of its own */
    char tmp[64];                           /* `out` may be `product` */
    if (name) snprintf(tmp, sizeof(tmp), "%s", name);
    else      snprintf(tmp, sizeof(tmp), "%s %.*s", prod, (int)ml, imodel);
    snprintf(out, cap, "%s", tmp);
    return type;
}
