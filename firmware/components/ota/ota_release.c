/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A GitHub release read as it streams in: see ota_release.h. Plain C with no
 * ESP-IDF dependency, so tools/test/test_ota_release.py builds and runs it on
 * the host against real-shaped responses cut at every possible point. */
#include "ota_release.h"

#include <string.h>

enum { K_OTHER = 0, K_TAG, K_HTML, K_BODY, K_ASSETS, K_NAME, K_DL };
enum { S_VALUE = 0, S_STR, S_ESC, S_UNI, S_LIT, S_DONE, S_BAD };

void ota_rel_init(ota_rel_t *r, const char *want, char *body, size_t body_cap)
{
    memset(r, 0, sizeof(*r));
    r->want = want;
    r->body = body;
    r->body_cap = body_cap;
    if (body && body_cap) body[0] = '\0';
}

static int key_id(const char *k)
{
    if (!strcmp(k, "tag_name"))             return K_TAG;
    if (!strcmp(k, "html_url"))             return K_HTML;
    if (!strcmp(k, "body"))                 return K_BODY;
    if (!strcmp(k, "assets"))               return K_ASSETS;
    if (!strcmp(k, "name"))                 return K_NAME;
    if (!strcmp(k, "browser_download_url")) return K_DL;
    return K_OTHER;
}

static void put(ota_rel_t *r, unsigned char c)
{
    if (r->in_key) {
        if (r->key_len < sizeof(r->key) - 1) r->key[r->key_len++] = (char)c;
        else r->key_long = true;
    } else if (r->dst) {
        if (*r->dst_len < r->dst_cap - 1) r->dst[(*r->dst_len)++] = (char)c;
        else *r->dst_cut = true;
    }
}

static void put_cp(ota_rel_t *r, unsigned cp)
{
    if (cp < 0x80) { put(r, (unsigned char)cp); return; }
    if (cp < 0x800) {
        put(r, (unsigned char)(0xC0 | (cp >> 6)));
    } else if (cp < 0x10000) {
        put(r, (unsigned char)(0xE0 | (cp >> 12)));
        put(r, (unsigned char)(0x80 | ((cp >> 6) & 0x3F)));
    } else {
        put(r, (unsigned char)(0xF0 | (cp >> 18)));
        put(r, (unsigned char)(0x80 | ((cp >> 12) & 0x3F)));
        put(r, (unsigned char)(0x80 | ((cp >> 6) & 0x3F)));
    }
    put(r, (unsigned char)(0x80 | (cp & 0x3F)));
}

/* A high surrogate not followed by its low half becomes U+FFFD. */
static void flush_surrogate(ota_rel_t *r)
{
    if (r->u_high) { put_cp(r, 0xFFFD); r->u_high = 0; }
}

/* The level (1-based depth) of the innermost open container, and its key. */
static int parent_key(const ota_rel_t *r)
{
    return (r->depth > 0 && r->ctype[r->depth - 1] == '{') ? r->ckey[r->depth - 1] : -1;
}

/* A value (string, object, list or literal) begins at the current level:
 * decide where a string goes, and note the release, its assets list and
 * each asset as they open. */
static void value_begins(ota_rel_t *r, char what)
{
    int k = parent_key(r);
    r->dst = NULL;

    if (what == '{') {
        if (r->rel_depth == 0 &&
            ((r->depth == 0) ||
             (r->depth == 1 && r->ctype[0] == '[' && r->cidx[0] == 0))) {
            r->rel_depth = r->depth + 1;       /* the level it is about to open */
            r->release_seen = true;
        } else if (r->assets_depth && r->depth == r->assets_depth) {
            r->a_name_len = r->a_url_len = 0;
            r->a_name[0] = r->a_url[0] = '\0';
            r->a_name_cut = r->a_url_cut = false;
        }
        return;
    }
    if (what == '[') {
        if (r->rel_depth > 0 && r->depth == r->rel_depth && k == K_ASSETS)
            r->assets_depth = r->depth + 1;
        return;
    }
    if (what != '"') return;

    if (r->rel_depth > 0 && r->depth == r->rel_depth) {
        if (k == K_TAG) {
            r->dst = r->tag; r->dst_cap = sizeof(r->tag);
            r->dst_len = &r->tag_len; r->dst_cut = &r->tag_cut;
            r->tag_len = 0; r->tag_cut = false; r->tag_found = true;
        } else if (k == K_HTML) {
            r->dst = r->html_url; r->dst_cap = sizeof(r->html_url);
            r->dst_len = &r->html_len; r->dst_cut = &r->html_cut;
            r->html_len = 0; r->html_cut = false;
        } else if (k == K_BODY && r->body && r->body_cap) {
            r->dst = r->body; r->dst_cap = r->body_cap;
            r->dst_len = &r->body_len; r->dst_cut = &r->body_cut;
            r->body_len = 0; r->body_cut = false;
        }
    } else if (r->assets_depth && r->depth == r->assets_depth + 1) {
        if (k == K_NAME) {
            r->dst = r->a_name; r->dst_cap = sizeof(r->a_name);
            r->dst_len = &r->a_name_len; r->dst_cut = &r->a_name_cut;
            r->a_name_len = 0; r->a_name_cut = false;
        } else if (k == K_DL) {
            r->dst = r->a_url; r->dst_cap = sizeof(r->a_url);
            r->dst_len = &r->a_url_len; r->dst_cut = &r->a_url_cut;
            r->a_url_len = 0; r->a_url_cut = false;
        }
    }
}

static void string_ends(ota_rel_t *r)
{
    flush_surrogate(r);
    if (r->in_key) {
        r->key[r->key_len] = '\0';
        r->ckey[r->depth - 1] = (unsigned char)(r->key_long ? K_OTHER : key_id(r->key));
        r->in_key = false;
        r->expect_key = false;
    } else if (r->dst) {
        r->dst[*r->dst_len] = '\0';
        r->dst = NULL;
    }
}

static bool open_container(ota_rel_t *r, char c)
{
    if (r->depth >= OTA_REL_DEPTH_MAX) return false;
    value_begins(r, c);
    r->ctype[r->depth] = c;
    r->ckey[r->depth] = K_OTHER;
    r->cidx[r->depth] = 0;
    r->depth++;
    r->expect_key = (c == '{');
    return true;
}

static bool close_container(ota_rel_t *r, char c)
{
    if (r->depth == 0 || r->ctype[r->depth - 1] != (c == '}' ? '{' : '[')) return false;
    if (c == '}' && r->assets_depth && r->depth == r->assets_depth + 1) {
        /* An asset ends: is it this board's image? The first one wins. */
        if (!r->url_found && !r->a_name_cut && r->want && !strcmp(r->a_name, r->want)) {
            if (r->a_url_cut) {
                r->url_cut = true;
            } else if (r->a_url_len) {
                memcpy(r->url, r->a_url, r->a_url_len + 1);
                r->url_found = true;
            }
        }
    }
    if (c == ']' && r->assets_depth == r->depth) r->assets_depth = 0;
    if (c == '}' && r->rel_depth == r->depth) r->rel_depth = -1;   /* only the first */
    r->depth--;
    r->expect_key = false;
    if (r->depth == 0) { r->complete = true; r->state = S_DONE; }
    return true;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool is_lit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '-' || c == '+' || c == '.';
}

ota_rel_result_t ota_rel_feed(ota_rel_t *r, const char *data, size_t n)
{
    for (size_t i = 0; i < n; ) {
        char c = data[i];
        switch (r->state) {
        case S_BAD:
            return OTA_REL_BAD;
        case S_DONE:
            return OTA_REL_OK;          /* anything after the value is ignored */
        case S_LIT:
            if (is_lit(c)) { i++; continue; }
            r->state = S_VALUE;         /* look at this character again */
            continue;
        case S_ESC:
            r->state = S_STR;
            switch (c) {
            case 'n': flush_surrogate(r); put(r, '\n'); break;
            case 't': flush_surrogate(r); put(r, '\t'); break;
            case 'r': flush_surrogate(r); put(r, '\r'); break;
            case 'b': flush_surrogate(r); put(r, '\b'); break;
            case 'f': flush_surrogate(r); put(r, '\f'); break;
            case '/': case '\\': case '"': flush_surrogate(r); put(r, (unsigned char)c); break;
            case 'u': r->state = S_UNI; r->u_val = 0; r->u_n = 0; break;
            default:  r->state = S_BAD; return OTA_REL_BAD;
            }
            i++;
            continue;
        case S_UNI: {
            int h = hexval(c);
            if (h < 0) { r->state = S_BAD; return OTA_REL_BAD; }
            r->u_val = (r->u_val << 4) | (unsigned)h;
            i++;
            if (++r->u_n < 4) continue;
            r->state = S_STR;
            unsigned u = r->u_val;
            if (u >= 0xD800 && u <= 0xDBFF) {
                flush_surrogate(r);
                r->u_high = u;
            } else if (u >= 0xDC00 && u <= 0xDFFF) {
                if (r->u_high) {
                    put_cp(r, 0x10000 + ((r->u_high - 0xD800) << 10) + (u - 0xDC00));
                    r->u_high = 0;
                } else {
                    put_cp(r, 0xFFFD);
                }
            } else {
                flush_surrogate(r);
                put_cp(r, u);
            }
            continue;
        }
        case S_STR:
            if (c == '"') { string_ends(r); r->state = S_VALUE; }
            else if (c == '\\') r->state = S_ESC;
            else if ((unsigned char)c < 0x20) { r->state = S_BAD; return OTA_REL_BAD; }
            else { flush_surrogate(r); put(r, (unsigned char)c); }
            i++;
            continue;
        case S_VALUE:
        default:
            i++;
            switch (c) {
            case ' ': case '\t': case '\n': case '\r': case ':':
                break;
            case ',':
                if (r->depth == 0) { r->state = S_BAD; return OTA_REL_BAD; }
                if (r->ctype[r->depth - 1] == '{') r->expect_key = true;
                else r->cidx[r->depth - 1]++;
                break;
            case '{': case '[':
                if (!open_container(r, c)) { r->state = S_BAD; return OTA_REL_BAD; }
                break;
            case '}': case ']':
                if (!close_container(r, c)) { r->state = S_BAD; return OTA_REL_BAD; }
                break;
            case '"':
                if (r->depth > 0 && r->ctype[r->depth - 1] == '{' && r->expect_key) {
                    r->in_key = true; r->key_len = 0; r->key_long = false;
                    r->dst = NULL;
                } else {
                    r->in_key = false;
                    value_begins(r, '"');
                }
                r->u_high = 0;
                r->state = S_STR;
                break;
            default:
                if (!is_lit(c) || r->depth == 0) { r->state = S_BAD; return OTA_REL_BAD; }
                r->state = S_LIT;
                break;
            }
            continue;
        }
    }
    return r->state == S_BAD ? OTA_REL_BAD : OTA_REL_OK;
}
