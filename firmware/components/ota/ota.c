/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ota.h"
#include "ota_notes.h"
#include "ota_release.h"
#include "ota_version.h"
#include "board.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "netmgr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>

static const char *TAG = "ota";

/* The releases endpoint, not a branch: see the note in ota.h. /latest skips
 * prereleases; the list, newest first, includes them -- one item is enough. */
#define GH_REPO   "https://api.github.com/repos/aronreid/ups-to-esp32/releases"
#define GH_API    GH_REPO "/latest"
/* The ten most recent releases. NOT per_page=1: GitHub does not list them
 * newest first -- v0.09 came back ahead of v0.10-rc1, published half an hour
 * later, and a dev board said "up to date". So the list is scanned and the
 * newest by publish date wins; see newest_tag(). */
#define GH_RECENT GH_REPO "?per_page=10"
#define GH_TAG    GH_REPO "/tags/"

/* GitHub's release JSON is 15-20 KB (each release asset adds ~2.4 KB; see
 * tools/test/test_release_assets.py), almost all of it authorship and URLs.
 * It is read as it streams (ota_release.c) and only the notes are kept:
 * REL_BODY_MAX holds them with room to spare (release.yml keeps them short;
 * a longer body is cut and its start still abridged). REL_TOTAL_MAX bounds
 * how long a surprising response is read. Boards on v0.06 and earlier read
 * the whole response into 16 KB: the release job keeps it under that. */
#define REL_BODY_MAX  4096
#define REL_CHUNK     1024
#define REL_TOTAL_MAX (256 * 1024)

/* The release's "What changed" bullets, abridged for the update card, and
 * where the full notes are. Filled by each successful check. In PSRAM where
 * there is some: text only, copied under s_lock, never near a flash write. */
static EXT_RAM_BSS_ATTR char s_notes[NOTES_MAX_ITEMS * (NOTES_ITEM_CHARS + 1) + 1];
static char s_notes_url[160];
static char s_notes_tag[48];

static ota_status_t     s_st;
static SemaphoreHandle_t s_lock;
static QueueHandle_t     s_q;
static char              s_url[256];
static bool              s_install_automatic;   /* do_install() was started by maybe_auto_install */
static volatile uint32_t s_requests;     /* HTTP requests completed this boot */
static SemaphoreHandle_t s_tls;          /* see ota_tls_take() */
static volatile bool     s_reboot_due;   /* an automatic install finished */
/* When the fleet server last confirmed this board's channel, this boot. An
 * automatic install needs it recent: a board whose server is unreachable --
 * no internet, or the heartbeat blocked on an IoT network -- must not keep
 * acting on a tier it may since have been taken off. Unheard, it only offers,
 * like any production board. */
static volatile int64_t  s_channel_heard_us = -1;
#define CHANNEL_FRESH_US    (48LL * 60 * 60 * 1000000)
static void do_install(void);

typedef enum { REQ_CHECK, REQ_CHECK_AUTO, REQ_INSTALL } req_t;

#define NVS_NS         "upsa"
#define NVS_KEY_AUTO   "ota_auto"
#define NVS_KEY_RC     "ota_rc"      /* v0.09-rc1's on/off; read once to migrate */
#define NVS_KEY_CH     "ota_ch"
#define NVS_KEY_TGT    "ota_tgt"
#define NVS_KEY_AI     "ota_ai"
#define NVS_KEY_RCOPT  "ota_rcopt"   /* the owner's "offer release candidates" */
#define NVS_KEY_TRY    "ota_try"     /* the release last auto-installed ... */
#define NVS_KEY_TRIES  "ota_tries"   /* ... and how many times it was tried */
#define AUTO_TRIES_MAX 2

/* Long enough that GitHub's unauthenticated rate limit is irrelevant, short
 * enough that a security fix is noticed within a day. The first check waits a
 * minute after boot so it never competes with Wi-Fi association or the UPS
 * enumerating. */
#define CHECK_INTERVAL_S    (12 * 60 * 60)
/* Dev and debug boards are kept current: a new build reaches them the same day. */
#define AUTO_INTERVAL_S     (3 * 60 * 60)
#define FIRST_CHECK_S       60
#define OFFLINE_RETRY_S     (5 * 60)
/* Seconds to ticks. Not pdMS_TO_TICKS(12 h in ms): that multiplies by the tick
 * rate in 32 bits first, and 43,200,000 ms x 100 wraps to a 250 second wait.
 * tools/test/test_ota_intervals.py keeps it that way. */
#define S_TO_TICKS(s)       ((TickType_t)(s) * pdMS_TO_TICKS(1000))

/* What a freshly installed image must survive before the rollback is given up.
 * Long enough to cross the failures seen in practice -- a crash on the first
 * HTTP request, a watchdog a minute in, a brownout under Wi-Fi load -- and
 * short enough that a genuinely healthy device is not left one power cut away
 * from an undeserved downgrade. */
#define CONFIRM_MIN_UPTIME_S   300      /* five minutes on its feet          */
#define CONFIRM_MIN_REQUESTS   3        /* and actually answering for them   */

static void set_state(ota_state_t st, const char *err)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.state = st;
    if (err) strlcpy(s_st.error, err, sizeof(s_st.error));
    else     s_st.error[0] = '\0';
    xSemaphoreGive(s_lock);
}

/* Scan text for "key" : "value" and return just past the value, or NULL if
 * it is not all there yet. GitHub pretty-prints ("key": "value"), so any
 * whitespace around the colon is allowed. */
static const char *json_str(const char *p, const char *key, char *out, size_t cap,
                            bool *not_string)
{
    if (not_string) *not_string = false;
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *s = strstr(p, pat);
    if (!s) return NULL;
    s += strlen(pat);
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s != ':') return NULL;
    s++;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s != '"') {
        /* A value that is there but not a string (null on a draft) is not the
         * same as a value that has not arrived yet. */
        if (not_string && *s) *not_string = true;
        return NULL;
    }
    s++;
    const char *e = strchr(s, '"');
    if (!e) return NULL;
    size_t n = (size_t)(e - s) < cap - 1 ? (size_t)(e - s) : cap - 1;
    memcpy(out, s, n);
    out[n] = '\0';
    return e + 1;
}

/* The newest release of any kind, by published_at, from the ten most recent.
 * The response is tens of kilobytes -- every asset's uploader, every body --
 * so it is streamed through a small window rather than parsed: only each
 * release's tag_name and the published_at that follows it are picked out.
 * Assets carry created_at and updated_at but no published_at, so the pairing
 * cannot be fooled by them. */
static esp_err_t newest_tag(char *best, size_t cap)
{
    esp_http_client_config_t cfg = {
        .url = GH_RECENT,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .keep_alive_enable = false,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return ESP_ERR_NO_MEM;
    esp_http_client_set_header(c, "User-Agent", "ups-esp32");
    esp_http_client_set_header(c, "Accept", "application/vnd.github+json");
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) { esp_http_client_cleanup(c); return err; }
    esp_http_client_fetch_headers(c);
    if (esp_http_client_get_status_code(c) != 200) {
        esp_http_client_close(c); esp_http_client_cleanup(c);
        return ESP_FAIL;
    }

    enum { WIN = 2048, CHUNK = 1024 };
    char *win = malloc(WIN + 1);
    if (!win) { esp_http_client_close(c); esp_http_client_cleanup(c); return ESP_ERR_NO_MEM; }
    char cur_tag[48] = "", best_at[24] = "";
    best[0] = '\0';
    int have = 0, r;
    while ((r = esp_http_client_read(c, win + have, (have + CHUNK <= WIN) ? CHUNK : WIN - have)) > 0) {
        have += r;
        win[have] = '\0';
        /* Consume every complete pair in the window. */
        const char *p = win, *q;
        char v[48];
        for (;;) {
            const char *t = strstr(p, "\"tag_name\"");
            const char *a = strstr(p, "\"published_at\"");
            if (t && (!a || t < a)) {
                if (!(q = json_str(p, "tag_name", v, sizeof(v), NULL))) break;   /* cut off */
                strlcpy(cur_tag, v, sizeof(cur_tag));
                p = q;
            } else if (a) {
                bool nonstr;
                if (!(q = json_str(p, "published_at", v, sizeof(v), &nonstr))) {
                    if (!nonstr) break;                    /* cut off */
                    /* "published_at": null -- this release has no date, so it
                     * cannot win; step over it and keep reading. */
                    cur_tag[0] = '\0';
                    p = a + strlen("\"published_at\"");
                    continue;
                }
                /* ISO 8601 in UTC compares as text. */
                if (cur_tag[0] && strcmp(v, best_at) > 0) {
                    strlcpy(best_at, v, sizeof(best_at));
                    strlcpy(best, cur_tag, cap);
                }
                cur_tag[0] = '\0';
                p = q;
            } else {
                break;
            }
        }
        /* Keep the tail, where a key may have been cut in two. */
        int keep = have - (int)(p - win);
        if (keep > 256) keep = 256;
        memmove(win, win + have - keep, keep);
        have = keep;
    }
    free(win);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return best[0] ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/* Fetch one release (api: /latest or /tags/<tag>) and pick out the asset for
 * THIS board. */
static esp_err_t fetch_release(const char *api, char *tag, size_t tag_cap,
                               char *url, size_t url_cap)
{
    esp_http_client_config_t cfg = {
        .url = api,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .keep_alive_enable = false,
        /* Same reason as the download below. The API's headers happen to fit
         * in the 512-byte default, but only just, and a header GitHub adds
         * later would break checking silently. */
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return ESP_ERR_NO_MEM;

    /* GitHub rejects requests with no User-Agent. */
    esp_http_client_set_header(c, "User-Agent", "ups-esp32");
    esp_http_client_set_header(c, "Accept", "application/vnd.github+json");

    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) { esp_http_client_cleanup(c); return err; }

    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        ESP_LOGW(TAG, "GitHub returned %d", status);
        esp_http_client_close(c); esp_http_client_cleanup(c);
        return status == 404 ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    /* Read as it arrives (ota_release.c): the release notes and a chunk at a
     * time, ~6 KB in all, instead of the whole response and a cJSON tree of
     * it, which took ~50 KB at once while TLS was still up. One allocation,
     * freed before returning. */
    struct rel_scratch {
        ota_rel_t rel;
        char      body[REL_BODY_MAX];
        char      chunk[REL_CHUNK];
    } *w = malloc(sizeof(*w));
    if (!w) { esp_http_client_close(c); esp_http_client_cleanup(c); return ESP_ERR_NO_MEM; }

    /* Exactly the asset for this target. A release that ships only the
     * other board's image is not an update for this one. */
    char want[64];
    snprintf(want, sizeof(want), "ups-adaptor-%s.bin", BOARD_OTA_TARGET);
    ota_rel_init(&w->rel, want, w->body, sizeof(w->body));

    size_t total = 0;
    int r;
    bool bad = false, too_big = false;
    while ((r = esp_http_client_read(c, w->chunk, sizeof(w->chunk))) > 0) {
        total += (size_t)r;
        if (total > REL_TOTAL_MAX) { too_big = true; break; }
        if (ota_rel_feed(&w->rel, w->chunk, (size_t)r) != OTA_REL_OK) { bad = true; break; }
        if (w->rel.complete) break;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    const ota_rel_t *rel = &w->rel;

    err = ESP_ERR_NOT_FOUND;
    if (too_big) {
        ESP_LOGE(TAG, "release info is larger than %d bytes; not read", REL_TOTAL_MAX);
        err = ESP_ERR_INVALID_SIZE;
    } else if (bad || r < 0 || !rel->complete) {
        err = ESP_ERR_INVALID_RESPONSE;
    } else if (!rel->release_seen) {
        err = ESP_ERR_NOT_FOUND;           /* an empty list: no release yet */
    } else if (rel->tag_found && !rel->tag_cut) {
        strlcpy(tag, rel->tag, tag_cap);
        /* The tag reaches the page and the URL below: a name release.yml
         * could not have made is refused, not shown. */
        if (!ota_tag_ok(tag)) {
            ESP_LOGW(TAG, "release tag refused");
            free(w);
            return ESP_ERR_INVALID_RESPONSE;
        }

        if (rel->body_cut) ESP_LOGW(TAG, "release notes longer than %d bytes; the start is shown", REL_BODY_MAX - 1);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        ota_abridge_notes(rel->body, s_notes, sizeof(s_notes));
        strlcpy(s_notes_url, rel->html_url, sizeof(s_notes_url));
        strlcpy(s_notes_tag, tag, sizeof(s_notes_tag));
        xSemaphoreGive(s_lock);

        if (rel->url_cut) {
            ESP_LOGW(TAG, "download address too long; refused");
        } else if (rel->url_found) {
            if (!ota_url_ok(rel->url)) {
                ESP_LOGW(TAG, "download address refused (not https from GitHub)");
            } else {
                strlcpy(url, rel->url, url_cap);
                err = ESP_OK;
            }
        }
        if (err != ESP_OK) ESP_LOGW(TAG, "release %s has no %s", tag, want);
    }
    free(w);
    return err;
}

/* Fetch the release this board should be offered, and its asset. */
static esp_err_t fetch_latest(char *tag, size_t tag_cap, char *url, size_t url_cap)
{
    ota_channel_t ch;
    char target[32], running[32];
    bool rc_opt;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ch = s_st.channel;
    strlcpy(target, s_st.target, sizeof(target));
    strlcpy(running, s_st.running, sizeof(running));
    rc_opt = s_st.rc_opt;
    xSemaphoreGive(s_lock);

    /* production: the latest full release, or with the owner's "offer release
     * candidates" the newest of any kind when it is newer (installed by
     * maybe_auto_install). debug: the named release, or the latest full one if none is
     * named yet. dev: the named release, or the newest of any kind. */
    char api[160];
    if (ch != OTA_CH_PRODUCTION && target[0]) {
        snprintf(api, sizeof(api), GH_TAG "%s", target);
        return fetch_release(api, tag, tag_cap, url, url_cap);
    }
    if (ch == OTA_CH_DEV) {
        char newest[48];
        esp_err_t e = newest_tag(newest, sizeof(newest));
        if (e != ESP_OK) return e;
        if (!ota_tag_ok(newest)) { ESP_LOGW(TAG, "release tag refused"); return ESP_ERR_INVALID_RESPONSE; }
        snprintf(api, sizeof(api), GH_TAG "%s", newest);
        return fetch_release(api, tag, tag_cap, url, url_cap);
    }
    if (ch == OTA_CH_PRODUCTION && rc_opt) {
        /* Publish date alone is not enough here: an old rc
         * published again after its full release would be offered to boards
         * on that release. The newest is looked at only when it is newer
         * than this version (or is this version); otherwise, and when it
         * cannot be read or has no image for this board, the latest full
         * release is, as with the switch off. */
        char newest[48];
        if (newest_tag(newest, sizeof(newest)) == ESP_OK && ota_tag_ok(newest) &&
            ota_rc_offer_newest(newest, running)) {
            snprintf(api, sizeof(api), GH_TAG "%s", newest);
            if (fetch_release(api, tag, tag_cap, url, url_cap) == ESP_OK) return ESP_OK;
            ESP_LOGW(TAG, "%s is not usable here; looking at the latest full release", newest);
        }
    }
    return fetch_release(GH_API, tag, tag_cap, url, url_cap);
}

/* A release is stamped with its tag: v0.05, v0.06-rc1. Anything else is a
 * local build -- `git describe` falls back to a bare hash when no tag is an
 * ancestor, or appends -N-gHASH when commits follow one, and -dirty when the
 * tree had edits. Matches what release.yml publishes, not a general semver. */
static bool is_release_version(const char *v)
{
    if (v[0] != 'v' || !isdigit((unsigned char)v[1])) return false;
    return !strstr(v, "-g") && !strstr(v, "dirty");
}

/* Set while the log of a crash waits to be sent (fleet.c). An update that
 * installed first restarted the board, and the log of the crash was gone.
 * Never for long: the update may be the fix. */
#define AUTO_HOLD_MAX_S  180
static volatile bool s_auto_hold;
static volatile bool s_auto_held;       /* an install was put off by it */

static bool auto_hold_now(void)
{
    return s_auto_hold && esp_timer_get_time() < (int64_t)AUTO_HOLD_MAX_S * 1000000;
}

/* Dev and debug boards, and a production board whose owner turned on release
 * candidates, take what they are offered without waiting for a person. Not
 * over a local build (a board being tested by hand), not
 * while a fresh image is still on trial, and at most AUTO_TRIES_MAX times for
 * one release: an image that rolled back, or will not download, is left
 * offered on the page rather than retried forever. */
static void maybe_auto_install(const char *tag)
{
    bool go, named, own;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* The owner's own "release candidates" switch on a production board: they
     * put the board on test versions themselves, so it takes them (and the
     * full release that follows) without waiting, like a project test board.
     * A production board without the switch still never installs by itself. */
    own = s_st.channel == OTA_CH_PRODUCTION && s_st.rc_opt;
    go = (own || (s_st.auto_install && s_st.channel != OTA_CH_PRODUCTION)) &&
         !s_st.dev_build && !s_st.pending_verify;
    named = s_st.target[0] != '\0';
    xSemaphoreGive(s_lock);
    if (!go) return;
    if (auto_hold_now()) {
        ESP_LOGI(TAG, "%s offered; it waits for the crash log to be sent", tag);
        s_auto_held = true;
        return;
    }
    /* The owner's switch only ever moves a board forward. It is stored on the
     * board, so the fleet server has nothing to confirm. */
    if (own && !ota_tag_newer(tag, s_st.running)) {
        ESP_LOGW(TAG, "%s offered, not installed automatically: not provably newer than %s",
                 tag, s_st.running);
        return;
    }
    /* A release the fleet server names installs by itself only if it is
     * provably newer than what is running, so a bad directive cannot walk
     * boards backwards. The dev channel's newest-by-date pick is not named,
     * and a person pressing Install is never checked here. */
    if (named && !ota_tag_newer(tag, s_st.running)) {
        ESP_LOGW(TAG, "%s offered, not installed automatically: not provably newer than %s",
                 tag, s_st.running);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_st.error, "Not installed automatically: not newer than this version",
                sizeof(s_st.error));
        xSemaphoreGive(s_lock);
        return;
    }
    if (!own && (s_channel_heard_us < 0 ||
        esp_timer_get_time() - s_channel_heard_us > CHANNEL_FRESH_US)) {
        ESP_LOGW(TAG, "%s offered, not installed: the fleet server has not confirmed "
                      "this board's channel recently", tag);
        return;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    char tried[48] = "";
    size_t len = sizeof(tried);
    uint8_t tries = 0;
    if (nvs_get_str(h, NVS_KEY_TRY, tried, &len) == ESP_OK && strcmp(tried, tag) == 0) {
        nvs_get_u8(h, NVS_KEY_TRIES, &tries);
    }
    if (tries >= AUTO_TRIES_MAX) {
        nvs_close(h);
        ESP_LOGW(TAG, "%s already tried %u times; offering it instead", tag, tries);
        return;
    }
    nvs_set_str(h, NVS_KEY_TRY, tag);
    nvs_set_u8(h, NVS_KEY_TRIES, tries + 1);
    nvs_commit(h);
    nvs_close(h);

    ESP_LOGW(TAG, "installing %s automatically (%s, attempt %u)", tag,
             own ? "release candidates switch" : ota_channel_name(s_st.channel), tries + 1);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_install_automatic = true;
    xSemaphoreGive(s_lock);
    do_install();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_install_automatic = false;
    s_reboot_due = s_st.state == OTA_INSTALLED;
    xSemaphoreGive(s_lock);
}

static void do_check(bool asked)
{
    ota_state_t before;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    before = s_st.state;
    xSemaphoreGive(s_lock);

    /* The other slot is already written and the boot partition switched: a
     * check must not replace "restart to finish" with a newer verdict. Nor
     * replace the progress of an upload from the page, which runs on the web
     * server's task while this one is free to take a "check now". */
    if (before == OTA_INSTALLED || before == OTA_DOWNLOADING) return;

    if (asked) {
        /* An explicit check means "look again", including at a release this
         * board refused earlier -- see ota_status_t.refused. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.refused[0] = '\0';
        xSemaphoreGive(s_lock);
        set_state(OTA_CHECKING, NULL);
    }

    char tag[48] = "", url[256] = "";
    /* Waits for a heartbeat in flight; those last seconds, not minutes. */
    ota_tls_take(UINT32_MAX);
    esp_err_t err = fetch_latest(tag, sizeof(tag), url, sizeof(url));
    ota_tls_give();
    if (err != ESP_OK) {
        /* A check nobody asked for fails quietly. Wi-Fi drops and GitHub has
         * outages, and waking up to a red error about neither is how people
         * learn to ignore the one that matters. */
        /* Nothing was changed before the fetch on an unasked check: leave
         * the state AND its reason as they were (a FAILED or INCOMPATIBLE
         * kept its state but lost its reason). */
        if (!asked) return;
        set_state(OTA_FAILED, err == ESP_ERR_NOT_FOUND
                  ? "no release with a binary for this board"
                  : err == ESP_ERR_INVALID_SIZE
                  ? "the release information is too large to read"
                  : "could not reach GitHub");
        return;
    }
    /* GitHub answered over HTTPS: Wi-Fi, DNS, the clock and TLS all work. */
    ota_note_proven();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.latest, tag, sizeof(s_st.latest));
    strlcpy(s_url, url, sizeof(s_url));
    /* A plain string comparison, deliberately. Semantic ordering would let this
     * device decide a release is "older" and refuse it, and the most common
     * reason to publish one is to undo a bad one. Different means available. */
    bool differs = strcmp(s_st.running, tag) != 0;
    bool refused = differs && s_st.refused[0] && strcmp(s_st.refused, tag) == 0;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "running %s, latest %s%s", s_st.running, tag,
             refused ? "  -- refused earlier, not offering"
                     : differs ? "  -- UPDATE AVAILABLE" : "");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.checked_once = true;
    xSemaphoreGive(s_lock);
    if (refused) set_state(OTA_INCOMPATIBLE, "the published image is for a different board");
    else         set_state(differs ? OTA_AVAILABLE : OTA_UP_TO_DATE, NULL);
    if (!refused && differs) maybe_auto_install(tag);
}

static esp_err_t (*s_quiet_hook)(bool quiet);

static void do_install_gated(void)
{
    char url[256];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(url, s_url, sizeof(url));
    xSemaphoreGive(s_lock);

    if (!url[0]) { set_state(OTA_FAILED, "check for an update first"); return; }

    /* Already installed and waiting for its restart. A second Install (two
     * presses: the queue holds both) downloaded again into the same slot,
     * the one the boot pointer now names. If that download failed, the
     * update the page had reported as installed was gone. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool installed = s_st.state == OTA_INSTALLED;
    xSemaphoreGive(s_lock);
    if (installed) {
        ESP_LOGW(TAG, "install asked for again: already installed, restart to run it");
        return;
    }

    /* esp_https_ota_begin refuses while the running image is on trial, and
     * says nothing useful about why. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool on_trial = s_st.pending_verify;
    xSemaphoreGive(s_lock);
    if (on_trial) {
        set_state(OTA_FAILED, "the new firmware is still on trial; try again in a few minutes");
        return;
    }

    set_state(OTA_DOWNLOADING, NULL);
    ESP_LOGI(TAG, "installing %s", url);

    esp_http_client_config_t http = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 20000,
        .keep_alive_enable = true,
        /* Release assets redirect to objects.githubusercontent.com, so the
         * client must follow it and re-handshake against the new host. */
        .max_redirection_count = 5,
        /* The default header buffer is 512 bytes and GitHub's redirect does
         * not fit in it: the signed Location URL alone is several hundred, and
         * the whole header block is well past it. The symptom is
         * "HTTP_CLIENT: Out of buffer" followed by "Failed to open HTTP
         * connection", AFTER both certificates validate -- which makes it look
         * like a TLS or memory fault and is neither. */
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
    };
    esp_https_ota_config_t cfg = { .http_config = &http };

    esp_https_ota_handle_t h = NULL;
    esp_err_t err = esp_https_ota_begin(&cfg, &h);
    if (err != ESP_OK || !h) { set_state(OTA_FAILED, "download would not start"); return; }

    /* THE GATE THAT MATTERS. Read what the incoming image calls itself and
     * refuse anything that is not built for this board.
     *
     * The asset filename is only a label: an image built for one board under
     * another board's filename would install and come up with the wrong pin
     * map, and every layer that trusted the name would miss it. The image's
     * own descriptor cannot be got wrong by a naming mistake, so that is what
     * is checked, before a single byte is committed to the other slot. */
    esp_app_desc_t incoming;
    if (esp_https_ota_get_img_desc(h, &incoming) != ESP_OK) {
        esp_https_ota_abort(h);
        set_state(OTA_FAILED, "could not read the image's identity");
        return;
    }
    if (strncmp(incoming.project_name, BOARD_IMAGE_NAME,
                sizeof(incoming.project_name)) != 0) {
        ESP_LOGE(TAG, "REFUSED: image is \"%.32s\", this board runs \"%s\"",
                 incoming.project_name, BOARD_IMAGE_NAME);
        esp_https_ota_abort(h);
        char why[96];
        snprintf(why, sizeof(why), "built as \"%.32s\", this board runs \"%s\"",
                 incoming.project_name, BOARD_IMAGE_NAME);
        /* Remember the tag, so the periodic check stops putting an Install
         * button in front of someone for an image that cannot be installed.
         * The first version of this refused correctly and then offered it
         * again twelve hours later, which reads as a broken page rather than
         * a protected one. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_st.refused, s_st.latest, sizeof(s_st.refused));
        xSemaphoreGive(s_lock);
        set_state(OTA_INCOMPATIBLE, why);
        return;
    }
    /* The name is right; is it the release it was published as? A signed
     * older build uploaded under a newer tag passes every other check. */
    char tag[48];
    bool automatic;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(tag, s_st.latest, sizeof(tag));
    automatic = s_install_automatic;
    xSemaphoreGive(s_lock);
    bool wrong_tag = !ota_image_matches_tag(incoming.version, tag);
    /* An automatic install must also be a step forward from what is running;
     * a person pressing Install can still go back, to a release that is
     * honestly what it says. */
    bool not_newer = automatic && !ota_tag_newer(incoming.version, s_st.running);
    if (wrong_tag || not_newer) {
        ESP_LOGE(TAG, "REFUSED: image says %.32s, published as %s%s",
                 incoming.version, tag, not_newer && !wrong_tag ? " (not newer)" : "");
        esp_https_ota_abort(h);
        char why[96];
        if (wrong_tag) {
            snprintf(why, sizeof(why), "built as %.31s, published as %.31s", incoming.version, tag);
            /* Remembered, as with a wrong project name, so it is not offered again. */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_st.refused, tag, sizeof(s_st.refused));
            xSemaphoreGive(s_lock);
            set_state(OTA_INCOMPATIBLE, why);
        } else {
            snprintf(why, sizeof(why), "not installed automatically: %.31s is not newer", incoming.version);
            set_state(OTA_FAILED, why);
        }
        return;
    }
    ESP_LOGI(TAG, "image identity ok: %.32s %.32s",
             incoming.project_name, incoming.version);

    int total = esp_https_ota_get_image_size(h);
    while ((err = esp_https_ota_perform(h)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        int done = esp_https_ota_get_image_len_read(h);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.progress = (total > 0) ? (done * 100 / total) : 0;
        xSemaphoreGive(s_lock);
    }

    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(h)) {
        esp_https_ota_abort(h);
        set_state(OTA_FAILED, "the download did not complete");
        return;
    }

    err = esp_https_ota_finish(h);
    if (err != ESP_OK) {
        /* A signature or magic-byte failure lands here, which is the case this
         * exists to catch: refuse it rather than boot it. In a signed build
         * (sdkconfig.defaults.signed) esp_ota_end() also checks the image's
         * signature against the key this running app was signed with, and a
         * missing, wrong or broken signature is ESP_ERR_OTA_VALIDATE_FAILED
         * too. The boot slot is not changed; this board keeps running. */
#if CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "REFUSED: the image is not signed with this board's update key, or is damaged");
        }
        set_state(OTA_FAILED, err == ESP_ERR_OTA_VALIDATE_FAILED
                  ? "refused: not signed with the project's key, or damaged; nothing was installed"
                  : "could not finish the install");
#else
        set_state(OTA_FAILED, err == ESP_ERR_OTA_VALIDATE_FAILED
                  ? "the image failed validation and was not installed"
                  : "could not finish the install");
#endif
        return;
    }

    ESP_LOGW(TAG, "update installed; reboot to run it");
    set_state(OTA_INSTALLED, NULL);
}

/* The download holds the TLS gate throughout: a heartbeat waits for it.
 *
 * And the UPS's USB goes quiet for it, however it ends: v0.14.4 panicked in
 * the USB host driver every time it began writing v0.15, so the board rebooted
 * on the old image and never updated (see ups_hid_quiet()).
 * tools/test/test_ota_usb_quiet.py fails if the image is written anywhere
 * but inside this. */
static void do_install(void)
{
    ota_tls_take(UINT32_MAX);
    if (s_quiet_hook && s_quiet_hook(true) != ESP_OK) {
        ESP_LOGW(TAG, "UPS USB would not go quiet; installing anyway");
    }
    do_install_gated();
    if (s_quiet_hook) s_quiet_hook(false);
    ota_tls_give();
}

/* ---- An image uploaded from the page (GitHub #19) --------------------------
 *
 * For a board kept off the internet. Runs on the web server's task, not on
 * ota_task, so it takes the same TLS gate do_install() holds for its whole
 * download: whichever starts first, the other waits or is refused. The gates
 * are do_install_gated()'s, in the same order: not on trial, not already
 * installed, the image's own descriptor names this board before anything is
 * written, and esp_ota_end() checks the signature. */

/* The image header, its first segment header, then the app descriptor:
 * esp_https_ota_get_img_desc() reads the same span. */
#define UP_DESC_AT   (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))
#define UP_HEAD_LEN  (UP_DESC_AT + sizeof(esp_app_desc_t))

static bool                   s_up_active;     /* between begin and end */
static esp_ota_handle_t       s_up_handle;
static const esp_partition_t *s_up_part;
static size_t                 s_up_size, s_up_seen;
static bool                   s_up_checked;    /* descriptor passed the gate */
static bool                   s_up_open;       /* esp_ota_begin succeeded */
static bool                   s_up_quiet;      /* this upload asked for USB quiet */
static uint8_t               *s_up_head;       /* first UP_HEAD_LEN bytes, held back */

static esp_err_t up_refuse(char *why, size_t cap, const char *msg)
{
    if (why && cap) strlcpy(why, msg, cap);
    set_state(OTA_FAILED, msg);
    return ESP_FAIL;
}

esp_err_t ota_upload_begin(size_t size, char *why, size_t why_cap)
{
    if (s_up_active) {
        if (why && why_cap) strlcpy(why, "another upload is in progress", why_cap);
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool on_trial  = s_st.pending_verify;
    bool installed = s_st.state == OTA_INSTALLED;
    bool busy      = s_st.state == OTA_DOWNLOADING;
    xSemaphoreGive(s_lock);
    if (on_trial) {
        if (why && why_cap) strlcpy(why, "the new firmware is still on trial; try again in a few minutes", why_cap);
        return ESP_ERR_INVALID_STATE;
    }
    if (installed) {
        if (why && why_cap) strlcpy(why, "an update is already installed: restart the board first", why_cap);
        return ESP_ERR_INVALID_STATE;
    }
    if (busy || !ota_tls_take(0)) {
        if (why && why_cap) strlcpy(why, "another update is in progress", why_cap);
        return ESP_ERR_INVALID_STATE;
    }
    s_up_active = true;
    s_up_seen = 0; s_up_checked = false; s_up_open = false; s_up_size = size;

    s_up_part = esp_ota_get_next_update_partition(NULL);
    if (!s_up_part) return up_refuse(why, why_cap, "no spare firmware slot");
    if (size < UP_HEAD_LEN || size > s_up_part->size) {
        char msg[96];
        snprintf(msg, sizeof(msg), "a firmware file is %u KB at most; this one is %u KB",
                 (unsigned)(s_up_part->size / 1024), (unsigned)(size / 1024));
        return up_refuse(why, why_cap, size < UP_HEAD_LEN ? "that file is too small to be firmware" : msg);
    }
    s_up_head = malloc(UP_HEAD_LEN);
    if (!s_up_head) return up_refuse(why, why_cap, "not enough memory to start");

    /* As do_install(): the UPS's USB goes quiet while the slot is written. */
    s_up_quiet = true;
    if (s_quiet_hook && s_quiet_hook(true) != ESP_OK) {
        ESP_LOGW(TAG, "UPS USB would not go quiet; installing anyway");
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.latest, "the uploaded file", sizeof(s_st.latest));
    s_st.progress = 0;
    xSemaphoreGive(s_lock);
    set_state(OTA_DOWNLOADING, NULL);
    ESP_LOGI(TAG, "upload: %u bytes into %s", (unsigned)size, s_up_part->label);
    return ESP_OK;
}

esp_err_t ota_upload_write(const void *data, size_t len, char *why, size_t why_cap)
{
    if (!s_up_active) return ESP_ERR_INVALID_STATE;
    const uint8_t *p = data;
    if (s_up_seen + len > s_up_size) return up_refuse(why, why_cap, "the file is longer than it said");

    if (!s_up_checked) {
        /* Hold back the head until the descriptor can be read: nothing is
         * written to the spare slot for a file that is not this board's. */
        size_t take = UP_HEAD_LEN - s_up_seen;
        if (take > len) take = len;
        memcpy(s_up_head + s_up_seen, p, take);
        s_up_seen += take; p += take; len -= take;
        if (s_up_seen < UP_HEAD_LEN) return ESP_OK;

        const esp_app_desc_t *d = (const esp_app_desc_t *)(s_up_head + UP_DESC_AT);
        if (s_up_head[0] != ESP_IMAGE_HEADER_MAGIC || d->magic_word != ESP_APP_DESC_MAGIC_WORD) {
            return up_refuse(why, why_cap, "that file is not firmware for this board");
        }
        if (strncmp(d->project_name, BOARD_IMAGE_NAME, sizeof(d->project_name)) != 0) {
            ESP_LOGE(TAG, "REFUSED upload: image is \"%.32s\", this board runs \"%s\"",
                     d->project_name, BOARD_IMAGE_NAME);
            char msg[96];
            snprintf(msg, sizeof(msg), "built as \"%.32s\", this board runs \"%s\"",
                     d->project_name, BOARD_IMAGE_NAME);
            return up_refuse(why, why_cap, msg);
        }
        ESP_LOGI(TAG, "upload identity ok: %.32s %.32s", d->project_name, d->version);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_st.latest, d->version, sizeof(s_st.latest));
        xSemaphoreGive(s_lock);
        if (esp_ota_begin(s_up_part, OTA_WITH_SEQUENTIAL_WRITES, &s_up_handle) != ESP_OK) {
            return up_refuse(why, why_cap, "could not start writing the spare slot");
        }
        s_up_open = true;
        s_up_checked = true;
        if (esp_ota_write(s_up_handle, s_up_head, UP_HEAD_LEN) != ESP_OK) {
            return up_refuse(why, why_cap, "could not write the spare slot");
        }
    }
    if (len) {
        if (esp_ota_write(s_up_handle, p, len) != ESP_OK) {
            return up_refuse(why, why_cap, "could not write the spare slot");
        }
        s_up_seen += len;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.progress = (int)((uint64_t)s_up_seen * 100 / s_up_size);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t ota_upload_end(bool complete, char *why, size_t why_cap)
{
    if (!s_up_active) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool failed = s_st.state == OTA_FAILED;   /* a write already refused it */
    xSemaphoreGive(s_lock);

    if (!complete || failed || !s_up_checked || s_up_seen != s_up_size) {
        if (s_up_open) esp_ota_abort(s_up_handle);
        if (!failed) up_refuse(why, why_cap, "the upload did not complete; nothing was installed");
        else if (why && why_cap) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(why, s_st.error, why_cap);
            xSemaphoreGive(s_lock);
        }
        ret = ESP_FAIL;
    } else {
        /* Validates the image, and its signature in a signed build: the same
         * call esp_https_ota_finish() makes for a pulled update. */
        esp_err_t err = esp_ota_end(s_up_handle);
        if (err != ESP_OK) {
#if CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT
            if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
                ESP_LOGE(TAG, "REFUSED upload: not signed with this board's update key, or damaged");
            }
            up_refuse(why, why_cap, err == ESP_ERR_OTA_VALIDATE_FAILED
                      ? "refused: not signed with the project's key, or damaged; nothing was installed"
                      : "could not finish the install");
#else
            up_refuse(why, why_cap, err == ESP_ERR_OTA_VALIDATE_FAILED
                      ? "the image failed validation and was not installed"
                      : "could not finish the install");
#endif
            ret = ESP_FAIL;
        } else if (esp_ota_set_boot_partition(s_up_part) != ESP_OK) {
            up_refuse(why, why_cap, "could not switch to the new firmware");
            ret = ESP_FAIL;
        } else {
            ESP_LOGW(TAG, "uploaded update installed; reboot to run it");
            set_state(OTA_INSTALLED, NULL);
        }
    }
    free(s_up_head); s_up_head = NULL;
    s_up_open = false;
    s_up_active = false;
    /* Quiet is counted, and the history's flash writes ask for it too: only
     * what this upload took is given back. */
    if (s_up_quiet && s_quiet_hook) s_quiet_hook(false);
    s_up_quiet = false;
    ota_tls_give();
    return ret;
}

void ota_set_quiet_hook(esp_err_t (*hook)(bool quiet))
{
    s_quiet_hook = hook;
}

bool ota_tls_take(uint32_t wait_ms)
{
    return xSemaphoreTake(s_tls, wait_ms == UINT32_MAX ? portMAX_DELAY
                                                       : pdMS_TO_TICKS(wait_ms)) == pdTRUE;
}

void ota_tls_give(void)
{
    xSemaphoreGive(s_tls);
}

static void ota_task(void *arg)
{
    TickType_t wait = S_TO_TICKS(FIRST_CHECK_S);

    for (;;) {
        req_t req;
        bool offline = false;
        bool asked = xQueueReceive(s_q, &req, wait) == pdTRUE;
        s_auto_held = false;            /* this look decides again */
        if (asked) {
            if (req == REQ_CHECK)           do_check(true);    /* a person asked */
            else if (req == REQ_CHECK_AUTO) do_check(false);   /* the fleet moved us */
            else                            do_install();
        } else {
            /* The timer fired. Only look if permitted and actually online. */
            bool may;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            /* A dev or debug board checks whatever "check daily" says: the
             * project put it on that channel to be kept current. */
            may = (s_st.auto_check || s_st.auto_install)
                  && s_st.state != OTA_INSTALLED && s_st.state != OTA_DOWNLOADING;
            xSemaphoreGive(s_lock);
            if (may && netmgr_state() == NETMGR_STA_CONNECTED) do_check(false);
            /* Offline when it came due (a router still booting after a power
             * cut): look again soon rather than in twelve hours. */
            else if (may) offline = true;
        }
        wait = S_TO_TICKS(offline ? OFFLINE_RETRY_S
                                  : s_auto_held ? AUTO_HOLD_MAX_S
                                  : s_st.auto_install ? AUTO_INTERVAL_S : CHECK_INTERVAL_S);
        /* An automatic install runs the new image at once: nobody is there to
         * press Restart. It goes on trial and rolls back by itself if bad. */
        if (s_reboot_due) {
            ESP_LOGW(TAG, "restarting into the new image");
            vTaskDelay(pdMS_TO_TICKS(3000));
            esp_restart();
        }
    }
}

esp_err_t ota_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_q    = xQueueCreate(2, sizeof(req_t));
    s_tls  = xSemaphoreCreateMutex();
    if (!s_lock || !s_q || !s_tls) return ESP_ERR_NO_MEM;

    const esp_app_desc_t *app = esp_app_get_description();
    strlcpy(s_st.running, app->version, sizeof(s_st.running));
    s_st.dev_build = !is_release_version(s_st.running);

    /* Default ON for CHECKING only, and the page says what that means. A
     * device that never looks can never tell its owner an update exists, and
     * the owner still has to press install. */
    s_st.auto_check = true;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, NVS_KEY_AUTO, &v) == ESP_OK) s_st.auto_check = v != 0;
        if (nvs_get_u8(h, NVS_KEY_CH, &v) == ESP_OK && v <= OTA_CH_DEV) {
            s_st.channel = (ota_channel_t)v;
        } else if (nvs_get_u8(h, NVS_KEY_RC, &v) == ESP_OK && v) {
            s_st.channel = OTA_CH_DEV;          /* v0.09-rc1 called this "rc" */
        }
        size_t len = sizeof(s_st.target);
        if (nvs_get_str(h, NVS_KEY_TGT, s_st.target, &len) != ESP_OK) s_st.target[0] = '\0';
        if (nvs_get_u8(h, NVS_KEY_AI, &v) == ESP_OK) s_st.auto_install = v != 0;
        if (nvs_get_u8(h, NVS_KEY_RCOPT, &v) == ESP_OK) s_st.rc_opt = v != 0;
        nvs_close(h);
    }

    /* If the running image is awaiting verification, this boot is the trial.
     * main confirms it once the device is demonstrably working. */
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(run, &st) == ESP_OK) {
        s_st.pending_verify = (st == ESP_OTA_IMG_PENDING_VERIFY);
        if (s_st.pending_verify) {
            ESP_LOGW(TAG, "running a NEW image on trial; it rolls back unless confirmed");
        }
    }

    if (xTaskCreate(ota_task, "ota", 6144, NULL, 4, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "ready, running %s for target %s", s_st.running, BOARD_OTA_TARGET);
    return ESP_OK;
}

void ota_get_notes(char *tag, size_t tag_cap, char *url, size_t url_cap,
                   char *notes, size_t notes_cap)
{
    if (!s_lock) {
        if (tag_cap) tag[0] = '\0';
        if (url_cap) url[0] = '\0';
        if (notes_cap) notes[0] = '\0';
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(tag, s_notes_tag, tag_cap);
    strlcpy(url, s_notes_url, url_cap);
    strlcpy(notes, s_notes, notes_cap);
    xSemaphoreGive(s_lock);
}

/* The getters below are called by the page and the display from the moment
 * the web server is up, which is before ota_start(), and for good if
 * ota_start() failed (main.c carries on). Taking a mutex that was never made
 * asserts: every page load then crashed the board. Before start they answer
 * with nothing. */
void ota_get(ota_status_t *out)
{
    if (!s_lock) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
}

static esp_err_t enqueue(req_t r)
{
    if (!s_q) return ESP_ERR_INVALID_STATE;
    return xQueueSend(s_q, &r, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t ota_check(void)   { return enqueue(REQ_CHECK); }

esp_err_t ota_set_auto_check(bool enabled)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, NVS_KEY_AUTO, enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.auto_check = enabled;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "periodic update check %s", enabled ? "enabled" : "disabled");
    return ESP_OK;
}

esp_err_t ota_set_rc_opt(bool enabled)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool same = s_st.rc_opt == enabled;
    xSemaphoreGive(s_lock);
    if (same) return ESP_OK;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, NVS_KEY_RCOPT, enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.rc_opt = enabled;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "release candidates %s", enabled ? "offered" : "not offered");
    /* What is on offer just changed: look now. The setting is saved either
     * way, so a full queue is not this call failing. */
    (void)enqueue(REQ_CHECK);
    return ESP_OK;
}

const char *ota_channel_name(ota_channel_t ch)
{
    return ch == OTA_CH_DEV ? "dev" : ch == OTA_CH_DEBUG ? "debug" : "production";
}

#define tag_ok ota_tag_ok

esp_err_t ota_set_channel(ota_channel_t ch, const char *target, bool auto_install)
{
    if (ch > OTA_CH_DEV) ch = OTA_CH_PRODUCTION;
    char tgt[32] = "";
    if (target && target[0] && tag_ok(target)) strlcpy(tgt, target, sizeof(tgt));
    /* Production never installs by itself, whatever the server says. */
    if (ch == OTA_CH_PRODUCTION) auto_install = false;
    bool first = s_channel_heard_us < 0;
    s_channel_heard_us = esp_timer_get_time();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool same = s_st.channel == ch && strcmp(s_st.target, tgt) == 0 &&
                s_st.auto_install == auto_install;
    xSemaphoreGive(s_lock);
    /* Called on every heartbeat: flash is written only when it changes. */
    if (same) {
        /* The first check-in of a boot confirms the channel. A board that
         * installs by itself looks again now: its first check (60 s after
         * boot) always comes before the first check-in (3-5 minutes), so it
         * refused for want of a confirmed channel and then waited the full
         * three hours. (Never production: auto_install is false there.) */
        if (first && auto_install) (void)enqueue(REQ_CHECK_AUTO);
        return ESP_OK;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_u8(h, NVS_KEY_CH, (uint8_t)ch);
    nvs_set_str(h, NVS_KEY_TGT, tgt);
    nvs_set_u8(h, NVS_KEY_AI, auto_install ? 1 : 0);
    err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.channel = ch;
    strlcpy(s_st.target, tgt, sizeof(s_st.target));
    s_st.auto_install = auto_install;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "update channel %s%s%s, %s", ota_channel_name(ch),
             tgt[0] ? " -> " : "", tgt, auto_install ? "installs automatically" : "offers only");
    /* Look again now rather than in up to twelve hours. */
    return enqueue(REQ_CHECK_AUTO);
}

void ota_note_proven(void)
{
    if (s_requests < CONFIRM_MIN_REQUESTS) s_requests = CONFIRM_MIN_REQUESTS;
}

void ota_hold_auto_install(bool hold)
{
    s_auto_hold = hold;
    if (!hold && s_auto_held) (void)enqueue(REQ_CHECK_AUTO);
}

esp_err_t ota_install(void) { return enqueue(REQ_INSTALL); }

void ota_note_request_served(void) { s_requests++; }

bool ota_confirm(void)
{
    if (!s_lock) return false;      /* ota_start() has not run, or failed */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool pending = s_st.pending_verify;
    xSemaphoreGive(s_lock);
    if (!pending) return true;      /* nothing on trial: nothing to earn */

    uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);
    if (up < CONFIRM_MIN_UPTIME_S || s_requests < CONFIRM_MIN_REQUESTS) {
        static uint32_t last_log;
        if (up - last_log >= 60) {           /* once a minute, not every tick */
            last_log = up;
            ESP_LOGI(TAG, "on trial: %lus of %ds, %lu of %d requests served",
                     (unsigned long)up, CONFIRM_MIN_UPTIME_S,
                     (unsigned long)s_requests, CONFIRM_MIN_REQUESTS);
        }
        return false;
    }

    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGW(TAG, "image confirmed good after %lus and %lu requests; "
                      "rollback cancelled", (unsigned long)up,
                 (unsigned long)s_requests);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.pending_verify = false;
        xSemaphoreGive(s_lock);
        return true;
    }
    return false;      /* esp_ota_mark_app_valid failed; try again next tick */
}

static bool trial_pending(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool pending = s_st.pending_verify;
    xSemaphoreGive(s_lock);
    return pending;
}

static uint32_t uptime_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

uint32_t ota_trial_left_s(void)
{
    uint32_t up = uptime_s();
    return trial_pending() && up < CONFIRM_MIN_UPTIME_S ? CONFIRM_MIN_UPTIME_S - up : 0;
}

uint32_t ota_keep_in_s(void)
{
    uint32_t up = uptime_s();
    return trial_pending() && up < OTA_KEEP_MIN_UPTIME_S ? OTA_KEEP_MIN_UPTIME_S - up : 0;
}

/* Runs on the web server's task while status_supervisor may be in
 * ota_confirm(): marking the image valid twice is harmless, and whichever
 * comes second finds nothing pending. */
esp_err_t ota_keep(void)
{
    /* Not "nothing on trial": nothing is known yet, so do not say it is kept. */
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (!trial_pending()) return ESP_OK;
    uint32_t up = uptime_s();
    if (up < OTA_KEEP_MIN_UPTIME_S) return ESP_ERR_INVALID_STATE;
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return ESP_FAIL;
    ESP_LOGW(TAG, "image kept by the owner after %lus and %lu requests; "
                  "rollback cancelled", (unsigned long)up, (unsigned long)s_requests);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.pending_verify = false;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}
