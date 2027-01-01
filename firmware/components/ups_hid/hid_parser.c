/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hid_parser.h"
#include "ups_profile.h"
#include "esp_log.h"
#include <string.h>
#include <stddef.h>
#include <math.h>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#else
#define EXT_RAM_BSS_ATTR        /* the host tests compile this file too */
#endif

static const char *TAG = "hid_parse";

static const uint32_t *s_vendor_keep;
static size_t          s_vendor_keep_n;

void hid_parser_keep_vendor(const uint32_t *sorted, size_t count)
{
    s_vendor_keep = sorted;
    s_vendor_keep_n = count;
}

static bool vendor_kept(uint32_t u)
{
    size_t lo = 0, hi = s_vendor_keep_n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (s_vendor_keep[mid] == u) return true;
        if (s_vendor_keep[mid] < u) lo = mid + 1; else hi = mid;
    }
    return false;
}

/* ---- Unit decoding ---------------------------------------------------- */

int hid_unit_decimal_offset(uint32_t unit)
{
    if (unit == 0) return 0;                  /* dimensionless: %, counts */

    uint8_t system = unit & 0x0F;
    /* Only SI Linear (1) and SI Rotation (2) use cm/g bases. English systems
     * are not seen on UPSes; treat anything else as needing no shift rather
     * than guessing. */
    if (system != 1 && system != 2) return 0;

    /* Signed 4-bit nibbles: length at bits 4-7, mass at bits 8-11. */
    int8_t len  = (int8_t)((unit >> 4) & 0x0F);
    int8_t mass = (int8_t)((unit >> 8) & 0x0F);
    if (len  > 7) len  -= 16;
    if (mass > 7) mass -= 16;

    /* 1 m = 10^2 cm, 1 kg = 10^3 g. */
    return 2 * len + 3 * mass;
}

/* ---- Descriptor walk -------------------------------------------------- */

static hid_item_type_t main_tag_to_type(uint8_t tag, bool *is_data)
{
    *is_data = true;
    switch (tag) {
    case 0x8: return HID_ITEM_INPUT;
    case 0x9: return HID_ITEM_OUTPUT;
    case 0xB: return HID_ITEM_FEATURE;
    default:  *is_data = false; return HID_ITEM_INPUT;
    }
}

size_t hid_map_compact(hid_report_map_t *map)
{
    size_t n = map->count < HID_MAX_FIELDS ? map->count : HID_MAX_FIELDS;
    size_t np = map->path_count < HID_MAX_PATHS ? map->path_count : HID_MAX_PATHS;
    size_t at = offsetof(hid_report_map_t, fields) + n * sizeof(hid_field_t);
    memmove((char *)map + at, hid_path(map, 0), np * sizeof(hid_path_t));
    map->paths_at = at;
    return at + np * sizeof(hid_path_t);
}

size_t hid_parse_report_descriptor(const uint8_t *desc, size_t len,
                                   hid_report_map_t *out)
{
    memset(out, 0, sizeof(*out));
    out->paths_at = offsetof(hid_report_map_t, paths);

    /* Bit cursors are per report ID AND per report type: one report ID can
     * carry both an Input and a Feature report with independent bit spaces.
     * They are needed only here: at the end of the map, past what is kept. */
    uint16_t (*cursor)[HID_ITEM_TYPE_COUNT] = out->cursor;

    uint16_t usage_page = 0;
    uint8_t  report_id = 0;
    uint16_t report_size = 0, report_count = 0;
    bool clamp_said = false;
    int8_t   unit_exponent = 0;
    uint32_t unit = 0;
    int32_t  logical_min = 0;   /* sign of the range decides is_signed */
    int32_t  logical_max = 0;
    int32_t  phys_min = 0, phys_max = 0;
    bool     have_phys_min = false, have_phys_max = false;

    /* page << 16 | usage. A 2-byte Usage takes the Usage Page in force when
     * it is declared; a 4-byte one carries its own page. As NUT. */
    uint32_t usages[32];
    size_t   usage_count = 0;
    /* More usages declared than the list holds: instances past the list get
     * none, rather than copies of the 32nd at other offsets. */
    bool     usage_overflow = false;
    int32_t  usage_min = -1, usage_max = -1;
    /* A 4-byte Usage Minimum carries its own page, as a 4-byte Usage does;
     * 0 is "the Usage Page in force". */
    uint16_t range_page = 0;

    /* Collection stack, as path nodes. A Collection takes its identity from
     * the FIRST usage declared before it (NUT's UsageTab[0]); an indexed one
     * pushes a second node, HID_PATH_INDEX | n. Deeper than
     * HID_PATH_MAX_DEPTH is clamped rather than overflowing. */
    uint32_t coll_node[HID_PATH_MAX_DEPTH];
    bool     coll_indexed[HID_PATH_MAX_DEPTH];  /* the node above is an index */
    size_t   coll_depth = 0;
    /* Collections opened past HID_PATH_MAX_DEPTH: not on the stack, so their
     * End Collection must not pop one that is. */
    size_t   coll_over = 0;
    size_t   dropped_paths = 0;

    size_t truncated = 0;

    for (size_t i = 0; i < len; ) {
        uint8_t item = desc[i++];
        if (item == 0xFE) {                     /* long item: skip payload */
            if (i >= len) break;
            uint8_t sz = desc[i];
            i += 2 + sz;
            continue;
        }
        uint8_t size = item & 0x03;
        if (size == 3) size = 4;
        uint8_t type = (item >> 2) & 0x03;
        uint8_t tag  = (item >> 4) & 0x0F;

        if (i + size > len) break;
        uint32_t data = 0;
        for (uint8_t b = 0; b < size; b++) data |= (uint32_t)desc[i + b] << (8 * b);
        /* Sign-extend for the items where it matters. */
        int32_t sdata = (int32_t)data;
        /* Not for 4 bytes: the cast already has the sign, and a 32-bit
         * shift is undefined (it wrapped to 0 and turned every negative
         * 4-byte minimum into -1). */
        if (size && size < 4 && (data & (1u << (size * 8 - 1)))) {
            sdata = (int32_t)(data | (0xFFFFFFFFu << (size * 8)));
        }
        i += size;

        if (type == 1) {                        /* Global */
            switch (tag) {
            case 0x0: usage_page = (uint16_t)data; break;
            case 0x1: logical_min = sdata; break;
            case 0x2: logical_max = sdata; break;
            case 0x3: phys_min = sdata; have_phys_min = true; break;
            case 0x4: phys_max = sdata; have_phys_max = true; break;
            case 0x5:
                unit_exponent = (int8_t)(data & 0x0F);
                if (unit_exponent > 7) unit_exponent -= 16;
                break;
            case 0x6: unit = data; break;
            case 0x7: report_size = (uint16_t)data; break;
            case 0x8: report_id = (uint8_t)data; break;
            case 0x9: report_count = (uint16_t)data; break;
            default: break;
            }
        } else if (type == 2) {                 /* Local */
            switch (tag) {
            case 0x0:
                if (usage_count < 32) {
                    usages[usage_count++] = (size == 4) ? data
                                          : ((uint32_t)usage_page << 16) | (data & 0xFFFF);
                } else {
                    usage_overflow = true;
                }
                break;
            /* The usage part only, 16 bits: a 4-byte one's page is kept
             * apart, not OR-ed with the current page again, and a page of
             * 0x8000 or above no longer turns the range negative. */
            case 0x1:
                usage_min = (int32_t)(data & 0xFFFF);
                range_page = (size == 4) ? (uint16_t)(data >> 16) : 0;
                break;
            case 0x2: usage_max = (int32_t)(data & 0xFFFF); break;
            default: break;
            }
        } else if (type == 0) {                 /* Main */
            if (tag == 0x0A) {                  /* Collection */
                if (coll_over || coll_depth >= HID_PATH_MAX_DEPTH) {
                    coll_over++;
                } else {
                    coll_node[coll_depth] = usage_count ? usages[0] : 0;
                    coll_indexed[coll_depth] = false;
                    coll_depth++;
                    if (data >= 0x80 && coll_depth < HID_PATH_MAX_DEPTH) {
                        coll_node[coll_depth] = HID_PATH_INDEX | (data & 0x7F);
                        coll_indexed[coll_depth] = true;
                        coll_depth++;
                    }
                }
                usage_count = 0;
                usage_overflow = false;
                usage_min = usage_max = -1;
                range_page = 0;
                continue;
            }
            if (tag == 0x0C) {                  /* End Collection */
                if (coll_over) {
                    coll_over--;
                } else {
                    if (coll_depth && coll_indexed[coll_depth - 1]) coll_depth--;
                    if (coll_depth) coll_depth--;
                }
                usage_count = 0;
                usage_overflow = false;
                usage_min = usage_max = -1;
                range_page = 0;
                continue;
            }

            bool is_data;
            hid_item_type_t itype = main_tag_to_type(tag, &is_data);

            if (is_data) {
                /* Nearest enclosing collection that actually disambiguates a
                 * value. UPS and PresentStatus wrap everything and say nothing,
                 * so they are skipped. */
                uint16_t enclosing = HID_COLL_NONE;
                for (size_t d = coll_depth; d-- > 0; ) {
                    if ((coll_node[d] >> 16) != HID_PAGE_POWER_DEVICE) continue;
                    uint16_t c = (uint16_t)coll_node[d];
                    if (c == HID_COLL_BATTERY_SYSTEM || c == HID_COLL_BATTERY ||
                        c == HID_COLL_CHARGER || c == HID_COLL_POWER_CONVERTER ||
                        c == HID_COLL_OUTLET_SYSTEM || c == HID_COLL_INPUT ||
                        c == HID_COLL_OUTPUT || c == HID_COLL_FLOW ||
                        c == HID_COLL_OUTLET || c == HID_COLL_POWER_SUMMARY) {
                        enclosing = c;
                        break;
                    }
                }
                /* Constant is NOT padding. Many UPSes flag their read-only
                 * readings Constant (0x23, 0xA3): charge, runtime, ACPresent on
                 * APC Smart-UPS, most of an Eaton, several CyberPowers. Taking
                 * the flag as "skip" left those units at 2-17 fields out of
                 * 500-2000 descriptor bytes and no status at all. NUT's parser
                 * keeps them too. Padding is a Constant item with NO usage,
                 * and the u >= 0 test below already skips that. */
                /* This item's path: an existing entry, or a new one. */
                uint8_t path_ix = 0;
                {
                    size_t p;
                    for (p = 0; p < out->path_count; p++) {
                        const hid_path_t *hp = &out->paths[p];
                        if (hp->depth == coll_depth &&
                            !memcmp(hp->node, coll_node, coll_depth * sizeof(uint32_t))) break;
                    }
                    if (p == out->path_count) {
                        if (out->path_count < HID_MAX_PATHS) {
                            out->paths[p].depth = (uint8_t)coll_depth;
                            memcpy(out->paths[p].node, coll_node, coll_depth * sizeof(uint32_t));
                            out->path_count++;
                        } else {
                            p = 0;          /* counted and reported below */
                            dropped_paths++;
                        }
                    }
                    path_ix = (uint8_t)p;
                }
                int shift = unit_exponent - hid_unit_decimal_offset(unit);
                /* As NUT's libhid.c logical_to_physical(): a physical range
                 * applies only if both ends are declared, not both zero, and
                 * both ranges are the right way round. Equal ranges are 1:1. */
                bool  phys = have_phys_min && have_phys_max &&
                             !(phys_min == 0 && phys_max == 0) &&
                             phys_max > phys_min && logical_max > logical_min &&
                             !(phys_min == logical_min && phys_max == logical_max);
                /* Each end widened before subtracting: with extreme 4-byte
                 * values the int32_t difference overflowed. */
                float pscale = phys ? (float)(((double)phys_max - (double)phys_min) /
                                              ((double)logical_max - (double)logical_min)) : 1.0f;
                float poff   = phys ? (float)((double)phys_min - (double)logical_min * pscale)
                                    : 0.0f;

                /* At most HID_MAX_REPORT_COUNT instances per Main item, as NUT
                 * does: Report Count is 16 bits, and a device that sets 65535
                 * and sends thousands of one-byte Main items made this loop
                 * ~2.6e8 steps per enumeration, stalling ups_task. The bits
                 * of the rest still advance the cursor, so later fields keep
                 * their offsets. */
                uint16_t n_inst = report_count > HID_MAX_REPORT_COUNT ? HID_MAX_REPORT_COUNT : report_count;
                if (report_count > HID_MAX_REPORT_COUNT && !clamp_said) {
                    clamp_said = true;
                    ESP_LOGW(TAG, "Report Count %u is more than %d; only the first %d are read",
                             (unsigned)report_count, HID_MAX_REPORT_COUNT, HID_MAX_REPORT_COUNT);
                }
                for (uint16_t n = 0; n < n_inst; n++) {
                    /* Usage for this instance: explicit list first, then a
                     * Usage Minimum/Maximum range, else repeat the last one. */
                    int64_t u = -1;           /* page << 16 | usage */
                    if (n < usage_count) {
                        u = usages[n];
                    } else if (usage_min >= 0 && usage_max >= usage_min) {
                        int32_t ranged = usage_min + (int32_t)n - (int32_t)usage_count;
                        if (ranged <= usage_max) {
                            u = ((uint32_t)(range_page ? range_page : usage_page) << 16) |
                                (uint32_t)ranged;
                        }
                    } else if (usage_count && !usage_overflow) {
                        u = usages[usage_count - 1];
                    }
                    uint16_t upage = (uint16_t)((uint64_t)u >> 16);
                    bool relevant = (upage == HID_PAGE_POWER_DEVICE ||
                                     upage == HID_PAGE_BATTERY_SYSTEM ||
                                     (upage >= 0xFF00 && u >= 0 && vendor_kept((uint32_t)u)));

                    if (relevant && u >= 0) {
                        if (out->count < HID_MAX_FIELDS) {
                            hid_field_t *f = &out->fields[out->count++];
                            f->usage_page    = upage;
                            f->usage         = (uint16_t)u;
                            f->path          = path_ix;
                            f->collection    = enclosing;
                            f->report_id     = report_id;
                            f->item_type     = (uint8_t)itype;
                            f->bit_offset    = cursor[report_id][itype];
                            f->bit_size      = report_size;
                            f->unit_exponent = unit_exponent;
                            f->unit          = unit;
                            f->decimal_shift = (int8_t)shift;
                            f->has_phys      = phys;
                            f->phys_scale    = pscale;
                            f->phys_offset   = poff;
                            f->is_signed     = (logical_min < 0);
                            f->found         = true;
                        } else {
                            truncated++;
                        }
                    }
                    cursor[report_id][itype] += report_size;
                }
                cursor[report_id][itype] += (uint16_t)((uint32_t)(report_count - n_inst) * report_size);
            }
            /* Local items reset after every Main item, global ones persist. */
            usage_count = 0;
            usage_overflow = false;
            usage_min = usage_max = -1;
            range_page = 0;
        }
    }

    if (dropped_paths) {
        ESP_LOGE(TAG, "more than %d distinct collection paths; %u fields share "
                      "path 0 -- raise HID_MAX_PATHS", HID_MAX_PATHS, (unsigned)dropped_paths);
    }
    if (truncated) {
        ESP_LOGE(TAG, "descriptor has more fields than HID_MAX_FIELDS (%d); "
                      "dropped %u -- raise the limit",
                 HID_MAX_FIELDS, (unsigned)truncated);
    }
    ESP_LOGI(TAG, "parsed %u power/battery fields from %u descriptor bytes",
             (unsigned)out->count, (unsigned)len);
    return out->count;
}

bool hid_is_power_device(const uint8_t *desc, size_t len)
{
    uint16_t page = 0;
    uint32_t first_usage = 0;
    bool have_usage = false;
    int depth = 0;
    for (size_t i = 0; i < len; ) {
        uint8_t item = desc[i++];
        if (item == 0xFE) {
            if (i >= len) break;
            i += 2 + desc[i];
            continue;
        }
        uint8_t size = item & 0x03;
        if (size == 3) size = 4;
        uint8_t type = (item >> 2) & 0x03, tag = (item >> 4) & 0x0F;
        if (i + size > len) break;
        uint32_t data = 0;
        for (uint8_t b = 0; b < size; b++) data |= (uint32_t)desc[i + b] << (8 * b);
        i += size;
        if (type == 1 && tag == 0x0) page = (uint16_t)data;
        else if (type == 2 && tag == 0x0 && !have_usage) {
            first_usage = (size == 4) ? data : ((uint32_t)page << 16) | (data & 0xFFFF);
            have_usage = true;
        } else if (type == 0) {
            if (tag == 0x0A) {                          /* Collection */
                uint16_t cp = (uint16_t)(first_usage >> 16);
                /* The Power Pages are 0x84-0x87 (USB PDC spec); a Belkin-
                 * family unit (0001:0000) opens its UPS collection on 0x86. */
                if (depth == 0 && have_usage && cp >= 0x84 && cp <= 0x87) return true;
                depth++;
            } else if (tag == 0x0C && depth) {
                depth--;
            }
            have_usage = false;                         /* locals reset per main item */
        }
    }
    return false;
}

/* ---- Lookup ----------------------------------------------------------- */

const hid_field_t *hid_find_typed(const hid_report_map_t *map,
                                  uint16_t usage_page, uint16_t usage,
                                  hid_item_type_t type)
{
    for (size_t i = 0; i < map->count; i++) {
        const hid_field_t *f = &map->fields[i];
        if (f->usage_page == usage_page && f->usage == usage && f->item_type == type) {
            return f;
        }
    }
    return NULL;
}

const hid_field_t *hid_find_in(const hid_report_map_t *map,
                               uint16_t usage_page, uint16_t usage,
                               uint16_t collection)
{
    /* Feature first, as in hid_find. */
    for (int pass = 0; pass < 2; pass++) {
        hid_item_type_t want = pass ? HID_ITEM_INPUT : HID_ITEM_FEATURE;
        for (size_t i = 0; i < map->count; i++) {
            const hid_field_t *f = &map->fields[i];
            if (f->usage_page == usage_page && f->usage == usage &&
                f->collection == collection && f->item_type == want) {
                return f;
            }
        }
    }
    return NULL;
}

const hid_field_t *hid_find(const hid_report_map_t *map,
                            uint16_t usage_page, uint16_t usage)
{
    /* Feature first: that is where UPSes keep authoritative values, and the
     * same usage often appears as both Input and Feature. */
    const hid_field_t *f = hid_find_typed(map, usage_page, usage, HID_ITEM_FEATURE);
    if (f) return f;
    return hid_find_typed(map, usage_page, usage, HID_ITEM_INPUT);
}

/* ---- Extraction ------------------------------------------------------- */

/* 10^n. Not pow(): that and powf() add 4 KB of flash for this alone. Exact to
 * 10^22, and a unit exponent is single digits. */
static double pow10i(int n)
{
    double p = 1.0;
    for (int k = n < 0 ? -n : n; k > 0; k--) p *= 10.0;
    return n < 0 ? 1.0 / p : p;
}

float hid_extract(const hid_field_t *f, const uint8_t *report, size_t len)
{
    if (!f || !f->found || f->bit_size == 0 || f->bit_size > 32) return 0.0f;

    /* bit_offset is relative to the payload; the caller strips the report ID. */
    uint32_t raw = 0;
    for (uint16_t b = 0; b < f->bit_size; b++) {
        uint16_t bit = f->bit_offset + b;
        if (bit / 8 >= len) break;
        if (report[bit / 8] & (1u << (bit % 8))) raw |= 1u << b;
    }

    float v;
    if (f->is_signed && f->bit_size < 32 && (raw & (1u << (f->bit_size - 1)))) {
        v = (float)(int32_t)(raw | (0xFFFFFFFFu << f->bit_size));
    } else if (f->is_signed && f->bit_size == 32) {
        /* A 32-bit signed field needs no extension, just the cast. Missing
         * it turned Eaton's, APC Smart-UPS's and PowerWalker's delay of -1
         * ("no countdown") into 4294967295 s (NUT's logs: -1). */
        v = (float)(int32_t)raw;
    } else {
        v = (float)raw;
    }

    if (f->has_phys) v = v * f->phys_scale + f->phys_offset;
    /* decimal_shift already accounts for HID's cm/g base units. */
    return v * (float)pow10i(f->decimal_shift);
}

bool hid_to_raw(const hid_field_t *f, double physical, bool round_up, uint32_t *raw)
{
    if (!f || !f->found || f->bit_size == 0 || f->bit_size > 32) return false;
    double x = physical / pow10i(f->decimal_shift);
    if (f->has_phys && f->phys_scale != 0.0f) x = (x - f->phys_offset) / f->phys_scale;
    /* Refuse before rounding: rounding -5 s up gives 0, which is "now". */
    if (x < 0) return false;
    /* A tiny epsilon so 60 s / 60 is 1 minute, not 2 from float noise. */
    x = round_up ? ceil(x - 1e-6) : floor(x + 0.5);
    if (x < 0) return false;
    /* A signed field (Logical Minimum below 0, as APC and CyberPower declare
     * DelayBeforeShutdown, -1 = no countdown) holds only half the range as
     * positive: 40000 s into a 16-bit signed field went out as -25536, which
     * such a UPS may read as "cancel". */
    double hi = f->is_signed
              ? ((f->bit_size >= 32) ? 2147483647.0 : (double)((1ull << (f->bit_size - 1)) - 1))
              : ((f->bit_size >= 32) ? 4294967295.0 : (double)((1ull << f->bit_size) - 1));
    if (x > hi) return false;
    *raw = (uint32_t)x;
    return true;
}

uint32_t hid_extract_raw(const hid_field_t *f, const uint8_t *report, size_t len)
{
    if (!f || !f->found || f->bit_size == 0 || f->bit_size > 32) return 0;
    uint32_t raw = 0;
    for (uint16_t b = 0; b < f->bit_size; b++) {
        uint16_t bit = f->bit_offset + b;
        if (bit / 8 >= len) break;
        if (report[bit / 8] & (1u << (bit % 8))) raw |= 1u << b;
    }
    return raw;
}

/* ---- Profiles --------------------------------------------------------- */

const ups_profile_t *hid_apply_quirks(hid_report_map_t *map,
                                      uint16_t vid, uint16_t pid)
{
    const ups_profile_t *p = ups_profile_find(vid, pid);

    ESP_LOGI(TAG, "device %04x:%04x -> profile \"%s\"",
             vid, pid, ups_profile_name(p));

    if (p && p->fixup) p->fixup(map);
    return p;
}
