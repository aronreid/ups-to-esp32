/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ups_profile.h"
/* Profiles patch a parsed map; they log nothing. hid_apply_quirks() logs
 * which one matched. */

/* ---- CyberPower ------------------------------------------------------- */

static void cps_fixup(hid_report_map_t *map)
{
    /* Placeholder, deliberately doing nothing yet.
     *
     * NUT's cps-hid subdriver corrects output.voltage on several CPS models,
     * and this project originally carried that as a vendor quirk. Capturing a
     * real APC descriptor showed the usual cause of "1230 or 12.3 instead of
     * 123" is not vendor-specific at all: HID's SI Linear base units are
     * centimetres and grams, so a voltage exponent is relative to 10^7, and
     * hid_unit_decimal_offset() now handles that generically for every device.
     *
     * Whether CPS units additionally deviate is UNVERIFIED -- no CyberPower has
     * been captured yet. Capture an EC850LCD with tools/capture-ups.sh, compare
     * against a meter, and either delete this entry or implement a correction
     * with the measurement recorded in the note field. Do not guess. */
    (void)map;
}

/* ---- Tripp Lite ------------------------------------------------------- */
/*
 * Ported from Network UPS Tools' drivers/tripplite-hid.c (GPL-2.0-or-later),
 * which carries these per-product corrections from real units. NOT YET
 * MEASURED HERE on a Tripp Lite unit. The factors apply
 * unchanged because NUT and this parser scale raw values the same way -- by
 * 10^(exponent - 7) for volts, VA and watts, 10^exponent for amps and hertz
 * (libhid.c's HIDUnits table against hid_unit_decimal_offset()) -- so a NUT
 * factor of 0.1 is a decimal shift of -1 here, 100000 is +5, 0.01 is -2.
 *
 * Legacy 09ae:0001 units are not here: they speak a vendor protocol, not HID
 * Power Device, and never reach the parser. See tripplite_legacy.h.
 */

#define PWR HID_PAGE_POWER_DEVICE
#define BAT HID_PAGE_BATTERY_SYSTEM

static void shift_field(hid_report_map_t *map, uint16_t page, uint16_t usage,
                        uint16_t collection, int8_t delta)
{
    for (size_t i = 0; i < map->count; i++) {
        hid_field_t *f = &map->fields[i];
        if (f->usage_page == page && f->usage == usage && f->collection == collection) {
            f->decimal_shift = (int8_t)(f->decimal_shift + delta);
        }
    }
}

/* Some Tripp Lite units (OMNI1000LCD, per NUT) put four PresentStatus flags on
 * the Power Device page instead of Battery System: Charging 0x44, Discharging
 * 0x45, NeedReplacement 0x4B and ACPresent 0xD0. Read where the standard says,
 * a unit like that is never seen to lose mains -- and 0x84:0x44 is really
 * ConfigActivePower, so its 1-bit Charging flag would also be read as a
 * nameplate rating of 0 or 1 W. NUT recognises them only inside PresentStatus;
 * here that is a 1-bit field under PowerSummary, which the real Config*
 * values (multi-bit, in Flow) never are. Harmless on a unit that does it
 * right: such a field does not exist there. */
static void tl_status_page(hid_report_map_t *map)
{
    for (size_t i = 0; i < map->count; i++) {
        hid_field_t *f = &map->fields[i];
        if (f->usage_page == PWR && f->bit_size == 1 &&
            f->collection == HID_COLL_POWER_SUMMARY &&
            (f->usage == 0x44 || f->usage == 0x45 || f->usage == 0x4B || f->usage == 0xD0)) {
            f->usage_page = BAT;
        }
    }
}

/* Power declared in watts or VA with no Unit Exponent. HID's SI Linear base is
 * g*cm^2/s^3, 10^-7 W, so the declared exponent for a reading in watts is 7,
 * which other Tripp Lites carry (3016, 4003: 0xD121 with exponent 7). A
 * 09ae:2012 in the fleet (descriptor hash 5e228606cbea04e2) declares
 * Output.ActivePower as 0xD121 with exponent 0, so ups.realpower would read
 * 300 W as 0.00003. No UPS reports power in units of 100 nW: an exponent of 0
 * on these units is a missing exponent, read as watts. Gated on that exact
 * declaration, so a unit that does it right is untouched. */
static void tl_power_exponent(hid_report_map_t *map)
{
    for (size_t i = 0; i < map->count; i++) {
        hid_field_t *f = &map->fields[i];
        if (f->usage_page == PWR && f->bit_size > 1 &&
            (f->usage == 0x33 || f->usage == 0x34 ||     /* Apparent/ActivePower */
             f->usage == 0x43 || f->usage == 0x44) &&    /* their Config* ratings */
            f->unit == 0xD121 && f->unit_exponent == 0) {
            f->decimal_shift = (int8_t)(f->decimal_shift + 7);
        }
    }
}

/* What every Tripp Lite gets: both corrections are gated on the descriptor
 * showing the fault, and do nothing on a unit that declares it correctly. */
static void tl_common(hid_report_map_t *map)
{
    tl_status_page(map);
    tl_power_exponent(map);
}

/* battery_scale_0dot1: battery voltage reads ten times high. */
static void tl_battery_tenth(hid_report_map_t *map)
{
    tl_common(map);
    shift_field(map, PWR, 0x30, HID_COLL_BATTERY, -1);
}

/* NUT's workaround for a chemistry string the AVR550U (1003) and OMNI1000LCD
 * (2005) firmware gets wrong: report nothing rather than garbage. */
static void tl_battery_tenth_nochem(hid_report_map_t *map)
{
    tl_battery_tenth(map);
    for (size_t i = 0; i < map->count; i++) {
        if (map->fields[i].usage_page == BAT && map->fields[i].usage == 0x89) {
            map->fields[i].found = false;
        }
    }
}

/* smart1500lcdt_scale: battery and I/O voltage x100000, frequency and current
 * x0.01. */
static void tl_smart1500lcdt(hid_report_map_t *map)
{
    tl_common(map);
    shift_field(map, PWR, 0x30, HID_COLL_BATTERY, +5);
    shift_field(map, PWR, 0x30, HID_COLL_INPUT, +5);
    shift_field(map, PWR, 0x30, HID_COLL_OUTPUT, +5);
    shift_field(map, PWR, 0x32, HID_COLL_INPUT, -2);
    shift_field(map, PWR, 0x31, HID_COLL_OUTPUT, -2);
}

/* Minuteman 05dd:a0a0 (Entrust ETR1500LCD, PRO1500RT2U; NUT tripplite-hid.c
 * minuteman_a0a0_fix_report_desc, NUT issue #1852, after the NUT commit our
 * tables came from). Volts, hertz and amperes are reported in tenths but
 * declared with Unit Exponent 1: volts read 0.0 and 59.9 Hz read 599. NUT
 * sets the exponents that mean tenths, 6 for volts (HID's volt is 10^7 of
 * its base units) and -1 for hertz and amperes; here that is a decimal-shift
 * change of +5 and -2, the same as the SMART1500LCDT set above. NUT also
 * widens LogMax 255 on 16-bit fields; we never mask by LogMax, so it is not
 * needed. Checked against captures/nut-issues/05dd-a0a0-minuteman-ups.hex. */
#define HID_UNIT_VOLT    0x00F0D121u
#define HID_UNIT_HERTZ   0x0000F001u
#define HID_UNIT_AMPERE  0x00100001u

static void minuteman_a0a0(hid_report_map_t *map)
{
    for (size_t i = 0; i < map->count; i++) {
        hid_field_t *f = &map->fields[i];
        if (f->bit_size == 1 || f->unit_exponent != 1) continue;     /* flags are not values */
        if (f->unit == HID_UNIT_VOLT) {
            f->decimal_shift = (int8_t)(f->decimal_shift + 5);
            f->unit_exponent = 6;
        } else if (f->unit == HID_UNIT_HERTZ || f->unit == HID_UNIT_AMPERE) {
            f->decimal_shift = (int8_t)(f->decimal_shift - 2);
            f->unit_exponent = -1;
        }
    }
}

/* ---- Vertiv GXT5 and EcoFlow: runtime in minutes ---------------------- */
/* RunTimeToEmpty is in seconds by the HID spec; these send minutes. NUT
 * multiplies by 60 in vertiv-hid.c (vertiv_runtime_fun: a GXT5 at full
 * charge and 9% load sends 36-38) and ecoflow-hid.c. Done here, as a
 * physical scale, so the page and MQTT get seconds as well as NUT. */
static void runtime_in_minutes(hid_report_map_t *map)
{
    for (size_t i = 0; i < map->count; i++) {
        hid_field_t *f = &map->fields[i];
        if (f->usage_page != BAT || f->usage != 0x68 || f->bit_size == 1) continue;
        if (!f->has_phys) { f->has_phys = true; f->phys_scale = 1.0f; f->phys_offset = 0.0f; }
        f->phys_scale *= 60.0f;
        f->phys_offset *= 60.0f;
    }
}

/* Vertiv GXT5 (10af:1000; NUT vertiv-hid.c vertiv_fix_report_desc). Some
 * Volt-unit items carry Unit Exponent 5 where 7 gives volts: a 40 V battery
 * read 0.4 and 239 V mains 2.39. Exponent 5 -> 7 is a decimal shift of +2.
 * Gated on that exact declaration, so a corrected unit is untouched. */
static void vertiv_gxt5(hid_report_map_t *map)
{
    runtime_in_minutes(map);
    for (size_t i = 0; i < map->count; i++) {
        hid_field_t *f = &map->fields[i];
        if (f->bit_size > 1 && f->unit == 0x00F0D121u && f->unit_exponent == 5) {
            f->decimal_shift = (int8_t)(f->decimal_shift + 2);
            f->unit_exponent = 7;
        }
    }
}

/* ---- GoldenMate (iDowell) LiFePO4 packs -------------------------------- */
/* Ported from NUT's drivers/idowell-hid.c, idowell_fix_status_usage(). Feature
 * report 1 declares seven 1-bit PresentStatus flags, but selects the Battery
 * System page for ACPresent and never switches back, so Good (0x84:0x61) and
 * ShutdownImminent (0x84:0x69) are declared as 0x85:0x61 and 0x85:0x69,
 * AtRateTimeToEmpty and AverageTimeToEmpty: run-time counters, meaningless as
 * single bits, and ignored. Put them back on the Power Device page. Scoped as
 * NUT scopes it: report 1, Feature, 1 bit, directly under PresentStatus, so a
 * pack with corrected firmware, or any other device on the shared Phoenixtec
 * ID, is left alone. Checked against
 * captures/nut-issues/075d-0300-smart-battery-291b.hex. */
#define HID_USAGE_PRESENT_STATUS ((uint32_t)HID_PAGE_POWER_DEVICE << 16 | 0x02)

static void idowell_status_usage(hid_report_map_t *map)
{
    for (size_t i = 0; i < map->count; i++) {
        hid_field_t *f = &map->fields[i];
        if (f->report_id != 1 || f->item_type != HID_ITEM_FEATURE || f->bit_size != 1 ||
            f->usage_page != BAT || (f->usage != 0x61 && f->usage != 0x69) ||
            f->path >= map->path_count) {
            continue;
        }
        const hid_path_t *p = &map->paths[f->path];
        if (p->depth && p->node[p->depth - 1] == HID_USAGE_PRESENT_STATUS) {
            f->usage_page = PWR;
        }
    }
}

#define TL(pid_, fix_) { .vid = 0x09AE, .pid = (pid_), .name = "Tripp Lite", \
    .note = "NUT tripplite-hid.c correction, not yet measured here", .fixup = (fix_) }

/* ---- Table ------------------------------------------------------------ */

/* Deliberately almost empty. The generic path is the product: descriptor
 * parsing plus unit-aware scaling covers conformant devices, which is most of
 * them. Add an entry only for a measured deviation. */
static const ups_profile_t s_profiles[] = {
    {
        .vid   = 0x0764,
        .pid   = UPS_PID_ANY,
        .name  = "CyberPower",
        .note  = "reserved pending a capture; the voltage-scaling problem this "
                 "was created for turned out to be generic HID unit handling, "
                 "so this entry may prove unnecessary",
        .fixup = cps_fixup,
    },
    /* Tripp Lite, per product. Protocols 1xxx-2xxx report battery voltage x10;
     * 3016/3024 need NUT's SMART1500LCDT set; every other Tripp Lite is
     * correct as reported and gets only the status-page fix, below. */
    TL(0x1003, tl_battery_tenth_nochem),
    TL(0x1007, tl_battery_tenth), TL(0x1008, tl_battery_tenth),
    TL(0x1009, tl_battery_tenth), TL(0x1010, tl_battery_tenth),
    TL(0x2005, tl_battery_tenth_nochem),
    TL(0x2007, tl_battery_tenth), TL(0x2008, tl_battery_tenth),
    TL(0x2009, tl_battery_tenth), TL(0x2010, tl_battery_tenth),
    TL(0x2011, tl_battery_tenth), TL(0x2012, tl_battery_tenth),
    TL(0x2013, tl_battery_tenth), TL(0x2014, tl_battery_tenth),
    TL(0x3016, tl_smart1500lcdt), TL(0x3024, tl_smart1500lcdt),
    {
        .vid   = 0x09AE,
        .pid   = UPS_PID_ANY,
        .name  = "Tripp Lite",
        .note  = "status flags moved to the Battery System page where a unit "
                 "misplaces them (NUT tripplite-hid.c); power read as watts "
                 "where the exponent is missing",
        .fixup = tl_common,
    },
    {
        .vid   = 0x05DD,
        .pid   = 0xA0A0,
        .name  = "Minuteman",
        .note  = "NUT tripplite-hid.c minuteman_a0a0_fix_report_desc: volts, "
                 "hertz and amperes declared with exponent 1 but sent in tenths",
        .fixup = minuteman_a0a0,
    },
    {
        .vid   = 0x10AF,
        .pid   = 0x1000,
        .name  = "Vertiv",
        .note  = "NUT vertiv-hid.c: runtime in minutes, Volt exponent 5 for 7",
        .fixup = vertiv_gxt5,
    },
    {
        .vid   = 0x3746,
        .pid   = 0xFFFF,
        .name  = "EcoFlow",
        .note  = "NUT ecoflow-hid.c: runtime in minutes",
        .fixup = runtime_in_minutes,
    },
    /* GoldenMate packs: their own ID, and the Phoenixtec ID they share with
     * other makers (the fixup checks the descriptor, not just the ID). */
    {
        .vid   = 0x075D,
        .pid   = 0x0300,
        .name  = "GoldenMate",
        .note  = "NUT idowell-hid.c idowell_fix_status_usage: Good and "
                 "ShutdownImminent declared on the Battery System page",
        .fixup = idowell_status_usage,
    },
    {
        .vid   = 0x06DA,
        .pid   = 0xFFFF,
        .name  = "Phoenixtec",
        .note  = "GoldenMate status-page fix; does nothing on other units",
        .fixup = idowell_status_usage,
    },
    /* Nothing for APC (0x051D). A Back-UPS RS 1000G was captured and parses
     * correctly on the generic path, which is the intended outcome. Same
     * expectation for Eaton/MGE (0x0463) and PowerCOM (0x0D9F) until a
     * capture proves otherwise. */
};

#define PROFILE_COUNT (sizeof(s_profiles) / sizeof(s_profiles[0]))

const ups_profile_t *ups_profile_find(uint16_t vid, uint16_t pid)
{
    const ups_profile_t *wildcard = NULL;

    for (size_t i = 0; i < PROFILE_COUNT; i++) {
        const ups_profile_t *p = &s_profiles[i];
        if (p->vid != vid) continue;
        if (p->pid == pid) return p;                  /* exact wins outright */
        if (p->pid == UPS_PID_ANY && !wildcard) wildcard = p;
    }
    return wildcard;   /* may be NULL: the generic path, which is fine */
}

const char *ups_profile_name(const ups_profile_t *p)
{
    return p ? p->name : "generic";
}
