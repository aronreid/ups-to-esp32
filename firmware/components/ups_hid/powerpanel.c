/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "powerpanel.h"
#include <string.h>

const char *pp_request(pp_request_t r)
{
    switch (r) {
    case PP_WAKE:   return "\r\r";
    case PP_IDENT:  return "P4\r";
    case PP_RATING: return "P2\r";
    case PP_STATUS: return "D\r";
    default:        return NULL;
    }
}

/* '#', something, '\r' and nothing after it. */
static bool framed(const char *s, size_t n) { return n >= 3 && s[0] == '#' && s[n - 1] == '\r'; }

/* A plain decimal number at s[*i], up to end: digits and at most one point.
 * Leaves *i on the byte after it. */
static bool number(const char *s, size_t *i, size_t end, float *v)
{
    float whole = 0, unit = 1;
    int digits = 0;
    bool point = false;
    for (; *i < end; (*i)++) {
        char c = s[*i];
        if (c == '.' && !point) { point = true; continue; }
        if (c < '0' || c > '9') break;
        if (++digits > 9) return false;
        if (point) whole += (float)(c - '0') * (unit /= 10);
        else whole = whole * 10 + (float)(c - '0');
    }
    *v = whole;
    return digits > 0;
}

/* The comma-separated field at s[*i], trimmed and cut to fit. */
static bool text(const char *s, size_t *i, size_t end, char *out, size_t cap)
{
    size_t a = *i, b;
    while (*i < end && s[*i] != ',') {
        if ((unsigned char)s[*i] < 0x20 || (unsigned char)s[*i] > 0x7e) return false;
        (*i)++;
    }
    b = *i;
    if (*i < end) (*i)++;                   /* past the comma */
    while (a < b && s[a] == ' ') a++;
    while (b > a && s[b - 1] == ' ') b--;
    size_t len = b - a < cap - 1 ? b - a : cap - 1;
    memcpy(out, s + a, len);
    out[len] = '\0';
    return true;
}

static bool has_letter(const char *t)
{
    for (; *t; t++) if ((*t >= 'A' && *t <= 'Z') || (*t >= 'a' && *t <= 'z')) return true;
    return false;
}

bool pp_parse_ident(const char *s, size_t n, pp_ident_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!framed(s, n)) return false;
    size_t i = 1, end = n - 1;
    if (!text(s, &i, end, out->model, sizeof(out->model)) ||
        !text(s, &i, end, out->firmware, sizeof(out->firmware)) ||
        !text(s, &i, end, out->serial, sizeof(out->serial)) ||
        !text(s, &i, end, out->mfr, sizeof(out->mfr))) return false;
    if (strspn(out->serial, "0") == strlen(out->serial)) out->serial[0] = '\0';
    return out->model[0] && has_letter(out->mfr);       /* a rating's fourth field is a number */
}

bool pp_parse_rating(const char *s, size_t n, pp_rating_t *out)
{
    if (!framed(s, n)) return false;
    size_t i = 1, end = n - 1;
    float *f[] = { &out->va, &out->watts, &out->voltage };
    for (int k = 0; k < 3; k++) {
        if (!number(s, &i, end, f[k])) return false;
        if (i < end && s[i++] != ',') return false;
    }
    return out->va > 0 && out->va <= 100000 && out->watts > 0 && out->watts <= out->va &&
           out->voltage > 0 && out->voltage <= 500;
}

bool pp_parse_status(const char *s, size_t n, pp_status_t *out)
{
    *out = (pp_status_t){ PP_ABSENT, PP_ABSENT, PP_ABSENT, PP_ABSENT, PP_ABSENT,
                          PP_ABSENT, PP_ABSENT, PP_ABSENT, PP_ABSENT, 0 };
    if (!framed(s, n)) return false;
    size_t i = 1, end = n - 1;
    bool flags = false;
    while (i < end) {
        char tag = s[i++];
        if (tag == 'S') {       /* raw bytes to the end: any of them may look like a letter */
            if (i >= end) return false;
            out->flags = (uint8_t)s[i];
            flags = true;
            break;
        }
        if (tag < 'A' || tag > 'Z') return false;
        /* The output frequency is H, HF, or a second F, by model. */
        if (tag == 'H' && i < end && s[i] == 'F') i++;
        else if (tag == 'F' && out->input_frequency != PP_ABSENT) tag = 'H';
        float v;
        if (!number(s, &i, end, &v)) return false;
        switch (tag) {
        case 'I': out->input_voltage = v; break;
        case 'O': out->output_voltage = v; break;
        case 'L': out->load = v; break;
        case 'B': out->charge = v; break;
        case 'V': out->battery_voltage = v; break;
        case 'T': out->temperature = v; break;
        case 'F': out->input_frequency = v; break;
        case 'H': out->output_frequency = v; break;
        case 'R': out->runtime_s = v * 60; break;
        default: break;         /* a field we have no use for */
        }
    }
    return flags && out->input_voltage >= 0 && out->input_voltage <= 500 &&
           out->output_voltage >= 0 && out->output_voltage <= 500 &&
           out->load >= 0 && out->load <= 300 && out->charge >= 0 && out->charge <= 100;
}
