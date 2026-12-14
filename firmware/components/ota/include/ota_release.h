/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef UPSA_OTA_RELEASE_H
#define UPSA_OTA_RELEASE_H

#include <stdbool.h>
#include <stddef.h>

/* A GitHub release (an object, or the first item of a list) read as it
 * arrives, a chunk at a time, keeping only what the update check uses. The
 * response is ~20 KB of authorship and URLs; reading it whole and parsing it
 * into a tree took ~50 KB of heap at once on a board with no PSRAM.
 *
 * Only keys of the release object itself count (tag_name, html_url, body),
 * and of the objects in its "assets" list (name, browser_download_url):
 * "html_url" inside "author" or "uploader" is someone's profile, not the
 * release, and is ignored however the response is ordered.
 *
 * The state is a fixed struct, no allocation; the release notes go into a
 * buffer the caller gives, cut (and flagged) if they do not fit. */

#define OTA_REL_TAG_MAX   48
#define OTA_REL_HTML_MAX  160
#define OTA_REL_URL_MAX   256
#define OTA_REL_NAME_MAX  64
#define OTA_REL_DEPTH_MAX 12

typedef enum { OTA_REL_OK = 0, OTA_REL_BAD = -1 } ota_rel_result_t;

typedef struct {
    /* Results. */
    char   tag[OTA_REL_TAG_MAX];
    bool   tag_found, tag_cut;
    char   html_url[OTA_REL_HTML_MAX];
    char  *body;            /* the caller's buffer; "" when absent or null */
    size_t body_cap, body_len;
    bool   body_cut;
    char   url[OTA_REL_URL_MAX];   /* browser_download_url of the wanted asset */
    bool   url_found, url_cut;
    bool   release_seen;    /* a release object began (not an empty list) */
    bool   complete;        /* the top-level value closed */

    /* Reader state. */
    const char *want;       /* asset name to find */
    int    depth;
    char   ctype[OTA_REL_DEPTH_MAX];   /* '{' or '[' per level */
    unsigned char ckey[OTA_REL_DEPTH_MAX];  /* key id at each object level */
    unsigned short cidx[OTA_REL_DEPTH_MAX]; /* item index at each list level */
    int    rel_depth;       /* depth of the release object, 0 until known */
    int    assets_depth;    /* depth of the assets list, 0 when not in it */
    int    state;           /* tokenizer state */
    bool   expect_key;      /* in an object, before a key */
    bool   in_key;          /* the string being read is a key */
    char   key[24];
    size_t key_len;
    bool   key_long;
    char  *dst;             /* where the current string value goes, or NULL */
    size_t dst_cap, *dst_len;
    bool  *dst_cut;
    size_t scratch_len;
    unsigned u_val;         /* \uXXXX being read */
    int    u_n;
    unsigned u_high;        /* a pending high surrogate */
    char   a_name[OTA_REL_NAME_MAX];
    size_t a_name_len;
    bool   a_name_cut;
    char   a_url[OTA_REL_URL_MAX];
    size_t a_url_len;
    bool   a_url_cut;
    size_t tag_len, html_len;
    bool   html_cut;
} ota_rel_t;

/* want: the asset name to look for, e.g. "ups-adaptor-reva.bin". body/cap:
 * where the release notes go (cap >= 1). */
void ota_rel_init(ota_rel_t *r, const char *want, char *body, size_t body_cap);

/* Feed the next chunk. OTA_REL_BAD once the text is not JSON (or nests deeper
 * than this reader follows); further feeds keep returning it. */
ota_rel_result_t ota_rel_feed(ota_rel_t *r, const char *data, size_t n);

#endif
