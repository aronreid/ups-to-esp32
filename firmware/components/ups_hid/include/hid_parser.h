/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Minimal HID report descriptor parser, scoped to the Power Device page.
 *
 * This stays generic on purpose. The EC850LCD is the reference unit, but
 * hardcoding its report IDs would break every other UPS. We walk the
 * descriptor, find the usages we care about, and record where they live.
 */
#ifndef UPSA_HID_PARSER_H
#define UPSA_HID_PARSER_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* USB HID usage pages relevant to a UPS. */
#define HID_PAGE_POWER_DEVICE   0x84
#define HID_PAGE_BATTERY_SYSTEM 0x85

/* Where a single logical value lives inside a report, and how to scale it. */
/* Which report a field lives in. A single report ID can carry both an Input and
 * a Feature report, and they have SEPARATE bit spaces -- observed on a real APC
 * Back-UPS, where report 12 has RemainingCapacity at bit 0 of both. Tracking one
 * cursor per report ID silently corrupts every offset after the first. */
typedef enum {
    HID_ITEM_INPUT = 0,
    HID_ITEM_OUTPUT,
    HID_ITEM_FEATURE,
    HID_ITEM_TYPE_COUNT,
} hid_item_type_t;

/* Significant Power Device collection usages. A value's meaning depends on
 * which collection encloses it: Voltage inside Input is input.voltage, inside
 * Battery it is battery.voltage. Confirmed on a real APC, where Voltage appears
 * three times under Input, Battery and PowerSummary. Without this the three are
 * indistinguishable. */
#define HID_COLL_BATTERY_SYSTEM  0x10
#define HID_COLL_BATTERY         0x12
#define HID_COLL_CHARGER         0x14
#define HID_COLL_POWER_CONVERTER 0x16
#define HID_COLL_OUTLET_SYSTEM   0x18
#define HID_COLL_INPUT           0x1A
#define HID_COLL_OUTPUT          0x1C
#define HID_COLL_FLOW            0x1E
#define HID_COLL_OUTLET          0x20
#define HID_COLL_POWER_SUMMARY   0x24
#define HID_COLL_NONE            0x00

/* Ordered widest first so it packs to 32 bytes with no holes (it was 40 with
 * item_type as an enum among the narrow fields): 256 of them are the bulk of
 * hid_report_map_t. */
typedef struct {
    uint32_t        unit;         /* raw HID Unit field, needed for scaling */
    /* Physical Minimum/Maximum, when the descriptor declares a range that is
     * not the logical one: physical = raw * phys_scale + phys_offset, before
     * decimal_shift. CyberPowers declare their shutdown and startup delays in
     * minutes logically and seconds physically (x60). */
    float           phys_scale;
    float           phys_offset;
    uint16_t        usage_page;
    uint16_t        usage;
    uint16_t        collection;   /* nearest significant enclosing collection */
    uint16_t        bit_offset;   /* within its own report ID + type */
    uint16_t        bit_size;
    uint8_t         report_id;
    uint8_t         item_type;    /* a hid_item_type_t, one byte */
    int8_t          unit_exponent;
    int8_t          decimal_shift;/* precomputed: value = raw * 10^shift */
    bool            has_phys;
    bool            is_signed;
    bool            found;
    /* The full collection path above this field, as NUT writes it:
     * hid_path(map, path). NUT's variable tables name fields by path
     * ("UPS.PowerConverter.Input.Voltage"), and `collection` alone cannot
     * tell Input from PowerConverter.Input, or an Eaton's Input.[1] (the
     * utility) from Input.[2] (the bypass). */
    uint8_t         path;
} hid_field_t;
_Static_assert(sizeof(hid_field_t) == 32, "hid_field_t should pack to 32 bytes");

/* A collection path: page << 16 | usage per level, outermost first. An
 * indexed collection (data byte >= 0x80, as Eaton uses) adds a node
 * HID_PATH_INDEX | n after its own, exactly as NUT's hidparser.c does. */
#define HID_PATH_MAX_DEPTH 10
#define HID_PATH_INDEX     0x00FF0000u
typedef struct {
    uint8_t  depth;
    uint32_t node[HID_PATH_MAX_DEPTH];
} hid_path_t;
#define HID_MAX_PATHS 64
/* Instances read per Main item; Report Count above it still advances the bit
 * cursor but produces no more fields (NUT has the same limit). */
#define HID_MAX_REPORT_COUNT 255

/* A real APC Back-UPS RS 1000G yields 86 power/battery fields across 44 report
 * IDs, so 48 silently truncated. A PowerCOM (0d9f:0004) yields 189 once
 * Constant-flagged readings are kept (hid_parser.c), so 160 truncated too.
 * 32 bytes a field: 256 is 8 KB, needed only while parsing. The board then
 * keeps the fields in use (hid_map_used_size()), PSRAM where there is some. */
#define HID_MAX_FIELDS 256

/* Full size only while parsing. hid_map_compact() then moves the paths in use
 * up against the fields in use, and what a board keeps is that prefix of the
 * struct. So paths are read through hid_path(), never paths[]. cursor[] is
 * the parser's own working space. Code that reads a map never goes past
 * fields[count - 1]; only the parser fills a full-size one. */
typedef struct {
    size_t      count;
    size_t      path_count;
    size_t      paths_at;               /* where the paths are, in bytes from the start */
    hid_field_t fields[HID_MAX_FIELDS];
    hid_path_t  paths[HID_MAX_PATHS];   /* distinct paths, shared by fields */
    uint16_t    cursor[256][HID_ITEM_TYPE_COUNT];   /* next bit, per report ID and type */
} hid_report_map_t;

/* Path `i` of `map`, full size or compacted. */
static inline const hid_path_t *hid_path(const hid_report_map_t *map, size_t i)
{
    return (const hid_path_t *)((const char *)map + map->paths_at) + i;
}

/* Close the gap between the fields and the paths in use, and return the bytes
 * of `map` that then matter. A board keeps that much and frees the rest (an
 * APC Back-UPS uses 86 of the 256 fields and 10 of the 64 paths). Once, after
 * the last change to the fields. Never memset, copy or sizeof() such a copy
 * as a whole hid_report_map_t. */
size_t hid_map_compact(hid_report_map_t *map);

/* Walk a raw report descriptor and record every Power Device / Battery System
 * field found. Returns the number of fields recorded. */
size_t hid_parse_report_descriptor(const uint8_t *desc, size_t len,
                                   hid_report_map_t *out);

/* Look up a parsed field by usage, preferring a Feature report because that is
 * where UPSes put authoritative values. NULL if the UPS does not report it. */
/* A physical value (the form hid_extract() returns) back to the raw value to
 * write, through decimal_shift and the physical range. `round_up` for delays:
 * a CyberPower counts its shutdown delay in whole minutes, and rounding 20 s
 * DOWN would be 0, which is "now". Never sooner than asked. Returns false if
 * the result is negative or does not fit the field. */
/* The field's bits as an unsigned integer: no sign, range or exponent. For
 * things that are not quantities, a string descriptor index above all: an
 * APC's iManufacturer (3) inherits a stale unit exponent and would scale to
 * 0.03, which NUT then also truncates to index 0 and loses. */
uint32_t hid_extract_raw(const hid_field_t *f, const uint8_t *report, size_t len);

bool hid_to_raw(const hid_field_t *f, double physical, bool round_up, uint32_t *raw);

/* Is this report descriptor a UPS's: does a top-level collection belong to
 * the USB Power Pages (0x84-0x87: Power Device, Battery System...)? On a composite
 * device the UPS is not always the first HID interface: a Liebert PSI5
 * (10af:0002) has a 27-byte vendor tunnel on interface 0 and the UPS on 1. */
bool hid_is_power_device(const uint8_t *desc, size_t len);

/* Vendor-page usages (page << 16 | usage, sorted) worth keeping. Fields on
 * pages 0x84/0x85 are always kept; a field on a vendor page (>= 0xFF00) only
 * if its usage is in this list. NULL (the default): no vendor fields. An
 * Eaton carries 350+ vendor fields, and a table reads a few dozen. */
void hid_parser_keep_vendor(const uint32_t *sorted, size_t count);

const hid_field_t *hid_find(const hid_report_map_t *map,
                            uint16_t usage_page, uint16_t usage);

/* As hid_find, but restricted to one report type. */
const hid_field_t *hid_find_typed(const hid_report_map_t *map,
                                  uint16_t usage_page, uint16_t usage,
                                  hid_item_type_t type);

/* Find a usage inside a specific collection. This is the lookup that
 * disambiguates Voltage between input, output and battery. */
const hid_field_t *hid_find_in(const hid_report_map_t *map,
                               uint16_t usage_page, uint16_t usage,
                               uint16_t collection);

/* Decimal offset between HID's base units and the conventional SI unit.
 *
 * HID SI Linear measures in centimetres and grams, not metres and kilograms, so
 * a quantity's reported exponent is relative to cm/g. offset = 2*len + 3*mass,
 * which gives 7 for volts and watts, 0 for amps, seconds, hertz and
 * dimensionless values. The true scale is then 10^(exponent - offset).
 *
 * This is the generic explanation for UPS voltages arriving as 1230 or 12.3
 * instead of 123. It is not vendor-specific and needs no per-model table. */
int hid_unit_decimal_offset(uint32_t unit);

/* Extract and scale one field from a received report payload. */
float hid_extract(const hid_field_t *f, const uint8_t *report, size_t len);

/* Look up this device's profile and apply any corrections it defines.
 *
 * Returns the matched profile, or NULL when the generic path applies -- the
 * expected outcome for a conformant UPS. Keyed on VID/PID, never on model
 * string. See ups_profile.h for how to add a model. */
struct ups_profile;
const struct ups_profile *hid_apply_quirks(hid_report_map_t *map,
                                           uint16_t vid, uint16_t pid);

/* A status row's value. A 1-bit item is a flag: set or not, whatever Unit
 * or Unit Exponent it declares. Scaled as declared, a set bit with exponent
 * -2 rounds to 0 (a Legrand then reads "on battery" on mains; NUT fixed it
 * in legrand-hid.c, e1bf3e009). Only status rows read flags this way: other
 * 1-bit fields (a test result, the beeper status) are enumerations whose
 * scaling is left as declared. */
static inline long hid_status_value(const hid_field_t *f, float v)
{
    return f->bit_size == 1 ? (v != 0.0f) : lroundf(v);
}

#endif /* UPSA_HID_PARSER_H */
