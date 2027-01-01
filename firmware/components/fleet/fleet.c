/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Fleet heartbeat. See fleet.h for what it is and the rules it keeps.
 */
#include "fleet.h"
#include "fleet_sched.h"

#include <math.h>
#include <string.h>
#include <stdio.h>

#include "board.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_ota_ops.h"
#ifndef CONFIG_UPSA_NET_ETHERNET
#include "esp_wifi.h"
#endif
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "netmgr.h"
#include "nut_server.h"
#include "nvs.h"
#include "ota.h"
#include "sdkconfig.h"
#include "ups_hid.h"
#include "crashlog.h"
#include "diaglog.h"

static const char *TAG = "fleet";

#define NVS_NS        "upsa"
#define NVS_KEY_ON    "fl_on"
#define NVS_KEY_STATS "fl_stats"
#define NVS_KEY_BENCH "fl_bench"

/* The check-in's intervals and backoff are in fleet_sched.h. */
/* The first one waits until the board has settled: after Wi-Fi, the UPS
 * enumerating and the update check a minute in. Spread by MAC so a building
 * full of boards powering up together does not arrive in one second. */
#define FIRST_DELAY_S       180
#define FIRST_SPREAD_S      120
/* After a crash, on a board that sends its log: before the update check a
 * minute in, which may install and restart, and the log is only in memory. */
#define CRASH_DELAY_S       30
/* Attached, descriptor read, no readings for this long: send the descriptor. */
#define UNREADABLE_SEND_S   300
/* Skipped, not waited for: below these the board keeps its memory for its job.
 * A TLS handshake to the server needs roughly 40 KB in one piece. */
#if CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC
/* Except where mbedTLS allocates in PSRAM (Rev B): the record buffers and the
 * handshake's working memory are there, and what a check-in still takes from
 * internal RAM is the esp_tls_t (~1.8 KB), the HTTP client's small buffers
 * and a socket. This task's own stack was allocated at start. The margin is
 * for everything else the board does meanwhile; demanding 60 KB here only
 * kept a busy Rev B, which seldom has that much internal RAM free, from ever
 * checking in. */
#define MIN_FREE_INTERNAL   (20 * 1024)
#define MIN_LARGEST_BLOCK   (6 * 1024)
#else
#define MIN_FREE_INTERNAL   (60 * 1024)
#define MIN_LARGEST_BLOCK   (40 * 1024)
#endif
#define HTTP_TIMEOUT_MS     10000
#define DIAGLOG_DAY_S       86400
#define REPLY_MAX           512

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_kick;         /* settings changed: go now */
static fleet_status_t    s_st = { .last_ok_s = -1, .channel = "production" };
static char              s_mac[18];
/* Stats were withdrawn: one heartbeat without them is owed, even if the
 * heartbeat itself was switched off in the same breath, so the server lets go
 * of what it kept. */
static volatile bool     s_clear_owed;
/* The server has not got this UPS's report descriptor and asked for it. Only
 * ever set on a heartbeat that carried stats: the owner's consent, or a test
 * board. */
static volatile bool     s_want_desc;
/* The heartbeat reply asked for the log (diagnostic logs, rc and test boards). */
static bool              s_want_log;
/* The owner pressed "send my UPS info": one descriptor upload is owed, even
 * with the heartbeat off. The result is what the page shows. */
static volatile bool     s_user_desc;
static char              s_desc_result[64];
/* The UPS's descriptor hash last sent because the UPS could not be read, so a
 * UPS that stays unreadable is sent once, not every check-in. */
static char              s_auto_sent[17];
/* The UPS's descriptor hash a Modbus capture was last tried for unasked, so
 * it goes once per boot per UPS, and a server without upload_modbus() (before
 * telemetry/supabase-v4.sql) is not retried on every check-in. */
static char              s_mb_auto_tried[17];
/* ... and the one its check-in was brought forward for: once, or a server
 * that cannot be reached would be retried every 10 s instead of backing off. */
static char              s_mb_forwarded[17];

static void set_error(const char *why)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.last_error, why ? why : "", sizeof(s_st.last_error));
    xSemaphoreGive(s_lock);
}

static const char *reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power-on";
    case ESP_RST_EXT:      return "external";
    case ESP_RST_SW:       return "software";
    case ESP_RST_PANIC:    return "panic";
    case ESP_RST_INT_WDT:  return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT:      return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    default:               return "other";
    }
}

/* A float the UPS did not report is NaN; cJSON would print that as null
 * anyway, but leaving the key out keeps the row small. */
static void add_num(cJSON *o, const char *k, float v)
{
    if (!isnan(v)) cJSON_AddNumberToObject(o, k, v);
}

/* Whether this is one of the project's own test boards: the tier the fleet
 * server last gave it (kept in NVS by ota). */
static bool test_tier(void)
{
    ota_status_t o;
    ota_get(&o);
    return o.channel != OTA_CH_PRODUCTION;
}

/* Device diagnostics, for test boards whose owner ticked stats: what a
 * developer needs to know about the board itself when chasing a problem it
 * reported. Includes its LAN address and hostname, so the fleet site can link
 * to its page -- which is why production boards never send this, and why the
 * fleet server naming a board a test board is not enough to send it. */
static cJSON *diag_object(void);
cJSON *fleet_diag(void) { return diag_object(); }

static cJSON *diag_object(void)
{
    cJSON *g = cJSON_CreateObject();
    if (!g) return NULL;
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    char s[72];
#if CONFIG_IDF_TARGET_ESP32P4
#define CHIP_NAME "ESP32-P4"
#else
#define CHIP_NAME "ESP32-S3"
#endif
    snprintf(s, sizeof(s), CHIP_NAME " rev %d.%d, %d cores",
             ci.revision / 100, ci.revision % 100, ci.cores);
    cJSON_AddStringToObject(g, "chip", s);
    uint32_t flash = 0;
    if (esp_flash_get_size(NULL, &flash) == ESP_OK) cJSON_AddNumberToObject(g, "flash_mb", flash >> 20);
    cJSON_AddStringToObject(g, "idf", esp_get_idf_version());
    const esp_app_desc_t *app = esp_app_get_description();
    char elf[17];
    esp_app_get_elf_sha256(elf, sizeof(elf));
    cJSON_AddStringToObject(g, "elf", elf);
    snprintf(s, sizeof(s), "%s %s", app->date, app->time);
    cJSON_AddStringToObject(g, "built", s);
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run) cJSON_AddStringToObject(g, "slot", run->label);

    cJSON_AddNumberToObject(g, "heap_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(g, "heap_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(g, "heap_block", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    nvs_handle_t h;
    uint32_t crashes = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "crashes", &crashes);          /* crashlog.c counts them */
        nvs_close(h);
    }
    cJSON_AddNumberToObject(g, "crashes", crashes);

    cJSON_AddStringToObject(g, "ip", netmgr_ip());
    cJSON_AddStringToObject(g, "host", netmgr_hostname());
#ifndef CONFIG_UPSA_NET_ETHERNET
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) cJSON_AddNumberToObject(g, "wifi_ch", ap.primary);
#endif

    ups_data_t d;
    ups_hid_get(&d);
    cJSON_AddNumberToObject(g, "ups_poll_failures", d.poll_failures);
    ups_hid_link_t l;
    ups_hid_link_get(&l);
    cJSON_AddNumberToObject(g, "ups_light", l.light);
    cJSON_AddNumberToObject(g, "ups_went_quiet", l.went_quiet);
    cJSON_AddNumberToObject(g, "ups_answered_s", l.last_answered_s);
    cJSON_AddNumberToObject(g, "ups_recoveries", l.recoveries);
    cJSON_AddNumberToObject(g, "ups_port_cycles", l.port_cycles);
    cJSON_AddNumberToObject(g, "ups_port_held", l.port_cycles_held);
    cJSON_AddNumberToObject(g, "ups_came_back", l.came_back);
    cJSON_AddNumberToObject(g, "ups_ipipe_errs", l.ipipe_errs);
    cJSON_AddNumberToObject(g, "ups_ipipe_off", l.ipipe_off);
    cJSON_AddNumberToObject(g, "usb_stray", l.usb_stray);
    cJSON_AddNumberToObject(g, "usb_restored", l.usb_restored);
    cJSON_AddNumberToObject(g, "usb_multi_pkt", l.usb_multi_pkt);
    cJSON_AddBoolToObject(g, "vbus_fault", board_vbus_fault());

    ota_status_t o;
    ota_get(&o);
    cJSON_AddStringToObject(g, "ota_latest", o.latest);
    cJSON_AddNumberToObject(g, "ota_state", o.state);
    cJSON_AddBoolToObject(g, "ota_on_trial", o.pending_verify);
    cJSON_AddBoolToObject(g, "ota_rc", o.rc_opt);
    if (o.error[0]) cJSON_AddStringToObject(g, "ota_error", o.error);
    return g;
}

/* The extras. Which UPS, how it is doing, how the board is doing -- opt-in on
 * production boards, automatic on test boards, which also add diagnostics.
 * Deliberately never the UPS serial or the Wi-Fi name. */
static cJSON *stats_object(bool diag)
{
    cJSON *s = cJSON_CreateObject();
    if (!s) return NULL;
    ups_data_t d;
    ups_hid_get(&d);
    cJSON_AddBoolToObject(s, "ups_attached", d.attached);
    if (d.attached) {
        char id[10];
        snprintf(id, sizeof(id), "%04x:%04x", d.vid, d.pid);
        cJSON_AddStringToObject(s, "ups_id", id);
        cJSON_AddStringToObject(s, "ups_mfr", d.mfr);
        cJSON_AddStringToObject(s, "ups_model", d.model);
        cJSON_AddNumberToObject(s, "ups_status", d.status);
        add_num(s, "battery_charge", d.battery_charge);
        add_num(s, "battery_runtime_s", d.battery_runtime);
        add_num(s, "load_pct", d.ups_load);
        add_num(s, "input_v", d.input_voltage);
        add_num(s, "realpower_nom_w", d.ups_realpower_nom);
        if (d.battery_mfr_date[0]) cJSON_AddStringToObject(s, "battery_date", d.battery_mfr_date);
        /* Which descriptor this UPS has, so the project can see every model
         * in the field and which it has not tested. */
        if (d.desc_hash[0]) {
            cJSON_AddStringToObject(s, "desc_hash", d.desc_hash);
            cJSON_AddNumberToObject(s, "desc_len", d.desc_len);
        }
        if (d.runtime_changed_us) {
            cJSON_AddNumberToObject(s, "runtime_age_s",
                                    (double)((esp_timer_get_time() - d.runtime_changed_us) / 1000000));
        }
    }
    cJSON_AddNumberToObject(s, "heap_low", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(s, "rssi", netmgr_rssi());
    cJSON_AddNumberToObject(s, "nut_clients", nut_server_clients());
    if (diag) {
        cJSON *g = diag_object();
        if (g) cJSON_AddItemToObject(s, "diag", g);
    }
    return s;
}

/* The check-in's "p_features" keys, by FLEET_F_ bit. */
static const char *const FEATURE_KEYS[FLEET_F_COUNT] = {
    [FLEET_F_LOGIN]      = "login",
    [FLEET_F_FIXED_IP]   = "fixed_ip",
    [FLEET_F_IP6]        = "ip6",
    [FLEET_F_IP6_ROUTED] = "ip6_routed",
    [FLEET_F_SNMP]       = "snmp",
    [FLEET_F_TRAPS]      = "traps",
    [FLEET_F_MQTT]       = "mqtt",
    [FLEET_F_MQTT_HA]    = "mqtt_ha",
    [FLEET_F_OUT]        = "out",
    [FLEET_F_OUT_MQTT]   = "out_mqtt",
    [FLEET_F_TAILSCALE]  = "tailscale",
    [FLEET_F_HTTPS_ONLY] = "https_only",
    [FLEET_F_ROTATED]    = "rotated",
    [FLEET_F_RENAMED]    = "renamed",
};

/* The application's answer replaces this one (see fleet.h). */
__attribute__((weak)) void fleet_features(fleet_features_t *out) { (void)out; }

/* Which optional features are switched on: {"mqtt":true,"snmp":false,...},
 * true or false only. The keys are constants, so cJSON keeps a pointer to
 * each, not a copy. Not inlined: the settings fleet_features() reads are off
 * this task's stack again before the TLS handshake. */
static __attribute__((noinline)) cJSON *features_object(void)
{
    fleet_features_t f = { 0 };
    fleet_features(&f);
    if (!f.has) return NULL;
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    for (int i = 0; i < FLEET_F_COUNT; i++) {
        if (!(f.has & (1u << i))) continue;
        cJSON *v = cJSON_CreateBool((f.on >> i) & 1);
        if (v) cJSON_AddItemToObjectCS(o, FEATURE_KEYS[i], v);
    }
    return o;
}

/* One heartbeat. Returns the interval the server asked for, or -1. */
static int send_heartbeat(bool with_stats, bool with_diag, bool with_features)
{
    cJSON *b = cJSON_CreateObject();
    if (!b) { set_error("out of memory"); return -1; }
    cJSON_AddStringToObject(b, "p_mac", s_mac);
    cJSON_AddStringToObject(b, "p_version", esp_app_get_description()->version);
    cJSON_AddStringToObject(b, "p_board", BOARD_IMAGE_NAME);
    cJSON_AddNumberToObject(b, "p_uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(b, "p_reset_reason", reset_reason());
    /* Where the last crash happened, if there was one: code addresses and the
     * panic's own reason, nothing about the owner. */
    const char *crash = crashlog_last();
    cJSON_AddItemToObject(b, "p_crash", crash[0] ? cJSON_CreateString(crash) : cJSON_CreateNull());
    /* The owner chose "offer release candidates" on the page (GitHub #23), so
     * the project can see which boards run an rc by choice. A setting, not a
     * reading: sent whatever the stats consent. Needs telemetry/supabase-v6.sql
     * on the server, which accepts it. */
    ota_status_t o;
    ota_get(&o);
    cJSON_AddBoolToObject(b, "p_rc", o.rc_opt);
    /* Which optional features are switched on, so the project can see what
     * is used. Settings, not readings, and only on or off, never a value:
     * sent whatever the stats consent, like p_rc, but only with the check-in
     * on. The one heartbeat a board with the check-in off still sends (to
     * withdraw its stats, or with "send my UPS info") leaves them out, and
     * the server then lets go of the ones it kept. Needs
     * telemetry/supabase-v8.sql on the server, which accepts it. */
    cJSON *ft = with_features ? features_object() : NULL;
    if (ft) cJSON_AddItemToObjectCS(b, "p_features", ft);
    /* Explicit null when opted out: the server then clears what it kept. */
    cJSON *st = with_stats ? stats_object(with_diag) : NULL;
    cJSON_AddItemToObject(b, "p_stats", st ? st : cJSON_CreateNull());
    char *body = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    if (!body) { set_error("out of memory"); return -1; }

    esp_http_client_config_t cfg = {
        .url = CONFIG_UPSA_FLEET_URL "/rest/v1/rpc/heartbeat",
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .keep_alive_enable = false,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { free(body); set_error("out of memory"); return -1; }
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "User-Agent", "ups-esp32");
    esp_http_client_set_header(c, "apikey", CONFIG_UPSA_FLEET_KEY);
    /* Supabase's older anon keys are JWTs and go in Authorization as well; the
     * newer publishable keys are not, and are refused there. */
    if (strncmp(CONFIG_UPSA_FLEET_KEY, "sb_publishable_", 15) != 0) {
        esp_http_client_set_header(c, "Authorization", "Bearer " CONFIG_UPSA_FLEET_KEY);
    }

    int interval = -1;
    int len = strlen(body);
    esp_err_t err = esp_http_client_open(c, len);
    if (err == ESP_OK && esp_http_client_write(c, body, len) == len) {
        esp_http_client_fetch_headers(c);
        int status = esp_http_client_get_status_code(c);
        char reply[REPLY_MAX];
        int got = 0, r;
        while (got < REPLY_MAX - 1 &&
               (r = esp_http_client_read(c, reply + got, REPLY_MAX - 1 - got)) > 0) {
            got += r;
        }
        reply[got] = '\0';
        cJSON *j = status == 200 ? cJSON_Parse(reply) : NULL;
        const cJSON *ch = j ? cJSON_GetObjectItemCaseSensitive(j, "channel") : NULL;
        /* A proxy or CDN can answer 200 with a page, nothing, or a body cut
         * short. That is not a check-in: acting on it would demote a dev board
         * to production and refresh the "channel heard" time. */
        if (status == 200 && cJSON_IsString(ch)) {
            const cJSON *iv = j ? cJSON_GetObjectItemCaseSensitive(j, "interval_s") : NULL;
            const cJSON *tg = j ? cJSON_GetObjectItemCaseSensitive(j, "target") : NULL;
            const cJSON *ai = j ? cJSON_GetObjectItemCaseSensitive(j, "auto_install") : NULL;
            const cJSON *wd = j ? cJSON_GetObjectItemCaseSensitive(j, "want_descriptor") : NULL;
            s_want_desc = with_stats && cJSON_IsTrue(wd);
            const cJSON *wl = j ? cJSON_GetObjectItemCaseSensitive(j, "want_log") : NULL;
            s_want_log = cJSON_IsTrue(wl);
            const char *name = ch->valuestring;
            ota_channel_t och = strcmp(name, "dev") == 0   ? OTA_CH_DEV
                              : strcmp(name, "debug") == 0 ? OTA_CH_DEBUG : OTA_CH_PRODUCTION;
            /* Zero or less from the server would read as a failed check-in
             * to fleet_task (got <= 0): backoff, and "could not reach the
             * server" on the page, after a good one. */
            interval = cJSON_IsNumber(iv) && iv->valueint > 0 ? iv->valueint
                                                              : FLEET_DEFAULT_INTERVAL_S;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_st.channel, ota_channel_name(och), sizeof(s_st.channel));
            s_st.sent++;
            s_st.last_ok_s = esp_timer_get_time() / 1000000;
            s_st.last_error[0] = '\0';
            xSemaphoreGive(s_lock);
            ota_set_channel(och, cJSON_IsString(tg) ? tg->valuestring : "",
                            cJSON_IsTrue(ai));
            cJSON_Delete(j);
            /* A full HTTPS round trip: proof enough that a fresh image works. */
            ota_note_proven();
            ESP_LOGI(TAG, "heartbeat ok%s, channel %s", with_stats ? " with stats" : "",
                     ota_channel_name(och));
        } else {
            char why[48];
            if (status == 200) snprintf(why, sizeof(why), "reply was not a channel answer");
            else               snprintf(why, sizeof(why), "server answered %d", status);
            set_error(why);
            ESP_LOGW(TAG, "heartbeat refused: %d %.120s", status, reply);
            cJSON_Delete(j);
        }
    } else {
        set_error("could not reach the server");
        ESP_LOGW(TAG, "heartbeat: %s", esp_err_to_name(err));
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    free(body);
    return interval;
}

/* Send the UPS's report descriptor, once, when the server asks: it keeps one
 * copy of each distinct descriptor, the raw material for supporting a new
 * model. Hex, checked against its hash on the server. */
/* Why the last upload failed, in words, for the page. A v0.10 board asked
 * for its descriptor never delivered it and said nothing anywhere but its
 * serial console; the button has to be able to say what went wrong. */
static char s_upload_why[48];

/* POST one JSON body to an RPC on the fleet server. On failure, why is in
 * s_upload_why. */
static esp_http_client_handle_t rpc_client(const char *fn)
{
    char url[160];
    snprintf(url, sizeof(url), "%s/rest/v1/rpc/%s", CONFIG_UPSA_FLEET_URL, fn);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        strlcpy(s_upload_why, "out of memory", sizeof(s_upload_why));
        return NULL;
    }
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "apikey", CONFIG_UPSA_FLEET_KEY);
    if (strncmp(CONFIG_UPSA_FLEET_KEY, "sb_publishable_", 15) != 0) {
        esp_http_client_set_header(c, "Authorization", "Bearer " CONFIG_UPSA_FLEET_KEY);
    }
    return c;
}

static bool rpc_result(esp_http_client_handle_t c, esp_err_t err)
{
    int st = esp_http_client_get_status_code(c);
    bool ok = err == ESP_OK && st == 200;
    if (err != ESP_OK) {
        snprintf(s_upload_why, sizeof(s_upload_why), "could not reach the server (%s)",
                 esp_err_to_name(err));
    } else if (st != 200) {
        snprintf(s_upload_why, sizeof(s_upload_why), "server answered %d", st);
    }
    esp_http_client_cleanup(c);
    return ok;
}

static bool post_rpc(const char *fn, const char *body)
{
    esp_http_client_handle_t c = rpc_client(fn);
    if (!c) return false;
    esp_http_client_set_post_field(c, body, strlen(body));
    return rpc_result(c, esp_http_client_perform(c));
}

static bool upload_descriptor(void)
{
    uint8_t *desc;
    size_t len = ups_hid_report_descriptor(&desc);
    ups_data_t d;
    ups_hid_get(&d);
    if (!len || !d.desc_hash[0]) {
        free(desc);
        strlcpy(s_upload_why, "no UPS descriptor to send", sizeof(s_upload_why));
        return false;
    }
    if (len > 4096) {
        free(desc);
        snprintf(s_upload_why, sizeof(s_upload_why), "descriptor too large (%u bytes)", (unsigned)len);
        return false;
    }
    strlcpy(s_upload_why, "out of memory", sizeof(s_upload_why));
    char *hex = malloc(len * 2 + 1);
    for (size_t i = 0; hex && i < len; i++) snprintf(hex + 2 * i, 3, "%02x", desc[i]);
    free(desc);
    if (!hex) return false;
    cJSON *b = cJSON_CreateObject();
    char id[10];
    snprintf(id, sizeof(id), "%04x:%04x", d.vid, d.pid);
    cJSON_AddStringToObject(b, "p_mac", s_mac);
    cJSON_AddStringToObject(b, "p_hash", d.desc_hash);
    cJSON_AddStringToObject(b, "p_ups_id", id);
    cJSON_AddStringToObject(b, "p_model", d.model);
    cJSON_AddStringToObject(b, "p_hex", hex);
    free(hex);
    char *body = b ? cJSON_PrintUnformatted(b) : NULL;
    cJSON_Delete(b);
    if (!body) return false;

    bool ok = post_rpc("upload_descriptor", body);
    ESP_LOGI(TAG, "report descriptor %s: %s", d.desc_hash, ok ? "sent" : s_upload_why);
    free(body);
    return ok;
}

/* What the board and an APC Smart-UPS said over Modbus (ups_hid_modbus_json,
 * the same JSON as /api/modbus), to upload_modbus() in supabase-v4.sql.
 * `reason` is "owner" or "auto". Its readings are why an unasked one needs
 * the stats box: see the call in fleet_task. */
#define MODBUS_JSON_MAX 8192
static bool upload_modbus(const char *reason)
{
    ups_data_t d;
    ups_hid_get(&d);
    strlcpy(s_upload_why, "out of memory", sizeof(s_upload_why));
    char *json = malloc(MODBUS_JSON_MAX);
    if (!json) return false;
    if (!ups_hid_modbus_json(json, MODBUS_JSON_MAX)) {
        free(json);
        strlcpy(s_upload_why, "capture too large", sizeof(s_upload_why));
        return false;
    }
    char id[10];
    snprintf(id, sizeof(id), "%04x:%04x", d.vid, d.pid);
    cJSON *b = cJSON_CreateObject();
    if (b) {
        cJSON_AddStringToObject(b, "p_mac", s_mac);
        cJSON_AddStringToObject(b, "p_hash", d.desc_hash);
        cJSON_AddStringToObject(b, "p_ups_id", id);
        cJSON_AddStringToObject(b, "p_model", d.model);
        cJSON_AddStringToObject(b, "p_version", esp_app_get_description()->version);
        cJSON_AddStringToObject(b, "p_reason", reason);
        cJSON_AddRawToObject(b, "p_capture", json);     /* already JSON */
    }
    char *body = b ? cJSON_PrintUnformatted(b) : NULL;
    cJSON_Delete(b);
    free(json);
    if (!body) return false;
    bool ok = post_rpc("upload_modbus", body);
    ESP_LOGI(TAG, "Modbus capture (%s): %s", reason, ok ? "sent" : s_upload_why);
    free(body);
    return ok;
}

/* Append src's text to dst as the inside of a JSON string, never past end.
 * Control characters are \u-escaped and a byte that is not valid UTF-8 becomes
 * '?', so the server never gets a body it cannot parse. Returns the new end. */
static char *json_put(char *dst, char *end, const char *src, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)src[i];
        char tmp[6];
        size_t k = 0;
        if (c == '"' || c == '\\') { tmp[k++] = '\\'; tmp[k++] = (char)c; }
        else if (c == '\n') { tmp[k++] = '\\'; tmp[k++] = 'n'; }
        else if (c == '\r') { tmp[k++] = '\\'; tmp[k++] = 'r'; }
        else if (c == '\t') { tmp[k++] = '\\'; tmp[k++] = 't'; }
        else if (c < 0x20 || c == 0x7f) {
            memcpy(tmp, "\\u00", 4); tmp[4] = hex[c >> 4]; tmp[5] = hex[c & 15]; k = 6;
        } else if (c < 0x80) tmp[k++] = (char)c;
        else {
            size_t more = c >= 0xC2 && c <= 0xDF ? 1 : (c & 0xF0) == 0xE0 ? 2
                        : c >= 0xF0 && c <= 0xF4 ? 3 : 0;
            bool ok = more && i + more < n;
            for (size_t m = 1; ok && m <= more; m++) {
                if (((unsigned char)src[i + m] & 0xC0) != 0x80) ok = false;
            }
            if (ok) {      /* copy the whole sequence or none of it */
                if (dst + 1 + more > end) break;
                memcpy(dst, src + i, more + 1);
                dst += more + 1;
                i += more;
                continue;
            }
            tmp[k++] = '?';
        }
        if (dst + k > end) break;
        memcpy(dst, tmp, k);
        dst += k;
    }
    return dst;
}

/* A piece of the log, from start, that ends neither past n nor inside a
 * UTF-8 sequence, so json_put() escapes it exactly as it would the whole
 * text. Counting and sending use the same pieces, so the length sent in
 * Content-Length is the length written. */
#define LOG_PIECE 128
static size_t piece_end(const char *t, size_t start, size_t n)
{
    size_t e = start + LOG_PIECE < n ? start + LOG_PIECE : n;
    if (e < n) {
        size_t back = e;
        while (back > start && ((unsigned char)t[back] & 0xC0) == 0x80) back--;
        if (back > start) e = back;
    }
    return e;
}

static esp_err_t write_all(esp_http_client_handle_t c, const char *p, size_t n)
{
    while (n) {
        int w = esp_http_client_write(c, p, (int)n);
        if (w <= 0) return ESP_FAIL;
        p += w;
        n -= (size_t)w;
    }
    return ESP_OK;
}

/* The board's recent log lines, scrubbed, to upload_log() (supabase-v7.sql).
 * The argument names are a fixed contract with the server. The text is
 * snapshotted into one heap buffer (PSRAM where there is any; fleet's stack
 * is 6 KB and the log can be 16 KB) and escaped into the request a piece at
 * a time, never as a second, twice-as-large copy: on a board without PSRAM
 * that copy and the TLS session were the deepest dip in the heap. */
static bool upload_log(const char *reason)
{
    strlcpy(s_upload_why, "out of memory", sizeof(s_upload_why));
    size_t cap = diaglog_capacity();
    if (cap > DIAGLOG_UPLOAD_MAX) cap = DIAGLOG_UPLOAD_MAX;
    if (!cap) { strlcpy(s_upload_why, "diagnostic log is off", sizeof(s_upload_why)); return false; }
    /* The snapshot, then room for one escaped piece (6 bytes per input byte
     * at worst, a \u00XX) and the JSON around the text. */
    enum { ESC_MAX = 6 * LOG_PIECE, HEAD_MAX = 320 };
    char *text = heap_caps_malloc(cap + 1 + ESC_MAX + HEAD_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!text) text = malloc(cap + 1 + ESC_MAX + HEAD_MAX);
    bool ok = false;
    if (text) {
        char *esc = text + cap + 1, *head = esc + ESC_MAX;
        size_t n = diaglog_snapshot(text, cap + 1);
        int h = snprintf(head, HEAD_MAX,
                         "{\"p_mac\":\"%s\",\"p_version\":\"%s\",\"p_board\":\"%s\","
                         "\"p_uptime_s\":%lld,\"p_reason\":\"%s\",\"p_body\":\"",
                         s_mac, esp_app_get_description()->version, BOARD_IMAGE_NAME,
                         (long long)(esp_timer_get_time() / 1000000), reason);
        if (h > 0 && h < HEAD_MAX) {
            size_t total = (size_t)h + 2;               /* + the closing "} */
            for (size_t i = 0, e; i < n; i = e) {
                e = piece_end(text, i, n);
                total += (size_t)(json_put(esc, esc + ESC_MAX, text + i, e - i) - esc);
            }
            esp_http_client_handle_t c = rpc_client("upload_log");
            if (c) {
                esp_err_t err = esp_http_client_open(c, (int)total);
                if (err == ESP_OK) err = write_all(c, head, (size_t)h);
                for (size_t i = 0, e; err == ESP_OK && i < n; i = e) {
                    e = piece_end(text, i, n);
                    char *p = json_put(esc, esc + ESC_MAX, text + i, e - i);
                    err = write_all(c, esc, (size_t)(p - esc));
                }
                if (err == ESP_OK) err = write_all(c, "\"}", 2);
                if (err == ESP_OK && esp_http_client_fetch_headers(c) < 0) err = ESP_FAIL;
                esp_http_client_close(c);
                ok = rpc_result(c, err);
            }
        }
    }
    free(text);
    diaglog_note_upload(ok);
    ESP_LOGI(TAG, "diagnostic log (%s): %s", reason, ok ? "sent" : s_upload_why);
    return ok;
}

/* The UPS is attached and its descriptor was read, yet there are no readings:
 * charge and status both absent. A model the parser cannot read looks exactly
 * like this, and its descriptor is what the project needs to fix that. */
static bool ups_unreadable(void)
{
    ups_data_t d;
    ups_hid_get(&d);
    return d.desc_hash[0] && !ups_valid(d.battery_charge) && d.status == UPS_STATUS_UNKNOWN;
}

void fleet_send_descriptor(void)
{
    if (!s_kick || !s_st.configured) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_desc_result, "sending", sizeof(s_desc_result));
    xSemaphoreGive(s_lock);
    s_user_desc = true;
    xSemaphoreGive(s_kick);
}

/* As ota_get(): callable before fleet_start(), and after one that failed. */
void fleet_descriptor_result(char *out, size_t n)
{
    if (!s_lock) { if (n) out[0] = '\0'; return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(out, s_desc_result, n);
    xSemaphoreGive(s_lock);
}

static bool crashed_last_boot(void)
{
    esp_reset_reason_t rr = esp_reset_reason();
    return rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT ||
           rr == ESP_RST_WDT;
}

static void fleet_task(void *arg)
{
    /* Seconds until the next attempt, counted only while connected. */
    uint8_t mac[6];
    esp_read_mac(mac, BOARD_ID_MAC_TYPE);
    int32_t due = FIRST_DELAY_S + (mac[5] * 256 + mac[4]) % FIRST_SPREAD_S;
    if (crashed_last_boot() && diaglog_enabled()) due = CRASH_DELAY_S;
    int32_t interval = FLEET_DEFAULT_INTERVAL_S;
    int fails = 0;
    int unreadable_s = 0;   /* how long the UPS has been attached yet unreadable */
    bool log_boot_done = false;   /* the once-per-boot crash and first daily requests */
    int64_t last_daily_s = -DIAGLOG_DAY_S;

    for (;;) {
        /* A settings change cuts the wait short. */
        if (xSemaphoreTake(s_kick, pdMS_TO_TICKS(10 * 1000)) == pdTRUE) {
            if (due > 5) due = 5;
            continue;
        }
        diaglog_poll();     /* the gate follows rc_opt and the tier */
        fleet_status_t st;
        fleet_get(&st);
        unreadable_s = ups_unreadable() ? unreadable_s + 10 : 0;
        if (!st.configured || !(st.enabled || s_clear_owed || s_user_desc)) continue;
        if (netmgr_state() != NETMGR_STA_CONNECTED) continue;
        /* A Modbus capture is owed: readings, so only with stats ticked (or
         * on a test board), and with the check-in on. It goes with the next
         * check-in, brought forward so it does not wait hours. */
        bool mb_owed = false;
        {
            ups_data_t d;
            ups_hid_get(&d);
            mb_owed = fleet_mb_owed(st.enabled && (st.stats || (st.stats_auto && st.bench)),
                                    ups_hid_modbus_state(), d.desc_hash,
                                    s_mb_auto_tried, s_mb_forwarded, &due);
        }
        if ((due -= 10) > 0) continue;

        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < MIN_FREE_INTERNAL ||
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < MIN_LARGEST_BLOCK) {
            set_error("deferred: memory is busy");
            due = FLEET_RETRY_S;
            continue;
        }
        /* The update check or a download has the TLS gate: come back later
         * rather than queue behind it. */
        if (!ota_tls_take(0)) { due = 120; continue; }
        /* A project test board sends diagnostics and stats by itself, but only
         * if it was marked a bench board locally (serial console) AND the
         * server names it a test board. The server's say-so alone
         * (st.stats_auto, the tier it last named) never turns anything on. */
        bool auto_ = st.stats_auto && st.enabled && st.bench;
        int got = send_heartbeat((st.stats || auto_) && st.enabled, auto_, st.enabled);
        if (got > 0 && s_user_desc) {
            /* The owner asked: send it whatever the stats box says. */
            s_user_desc = false;
            bool ok = upload_descriptor();
            /* And, for an APC Smart-UPS with Modbus, what it said over that. */
            bool mb = ok && ups_hid_modbus_state() > 0;
            bool mb_ok = mb && upload_modbus("owner");
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (!ok) snprintf(s_desc_result, sizeof(s_desc_result), "failed: %s", s_upload_why);
            else if (!mb) strlcpy(s_desc_result, "sent", sizeof(s_desc_result));
            else if (mb_ok) strlcpy(s_desc_result, "sent, with the Modbus capture", sizeof(s_desc_result));
            else snprintf(s_desc_result, sizeof(s_desc_result), "sent; Modbus: %s", s_upload_why);
            xSemaphoreGive(s_lock);
        } else if (got <= 0 && s_user_desc) {
            /* Nothing went out: say so rather than leave "sending" up. */
            s_user_desc = false;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_desc_result, "failed: could not reach the server", sizeof(s_desc_result));
            xSemaphoreGive(s_lock);
        } else if (got > 0 && st.enabled && unreadable_s >= UNREADABLE_SEND_S) {
            /* A UPS it cannot read: its descriptor, once, without waiting for
             * anyone to tick a box. Only with the check-in on. */
            ups_data_t d;
            ups_hid_get(&d);
            if (strcmp(d.desc_hash, s_auto_sent) != 0 && upload_descriptor()) {
                strlcpy(s_auto_sent, d.desc_hash, sizeof(s_auto_sent));
            }
            s_want_desc = false;
        } else if (got > 0 && s_want_desc) {
            s_want_desc = false;
            upload_descriptor();
        }
        if (got > 0) {
            /* Diagnostic logs (rc and test boards only: diaglog's gate). The
             * boot after a crash, then once a day, when the server asks and
             * when something else asked (diaglog_request_upload). One upload
             * per check-in, under the same TLS gate. */
            if (!log_boot_done && diaglog_enabled()) {
                log_boot_done = true;
                if (crashed_last_boot()) diaglog_request_upload("crash");
            }
            int64_t now = esp_timer_get_time() / 1000000;
            if (diaglog_enabled() && now - last_daily_s >= DIAGLOG_DAY_S) {
                last_daily_s = now;
                diaglog_request_upload("daily");
            }
            if (s_want_log) { s_want_log = false; diaglog_request_upload("asked"); }
            const char *why = diaglog_take_request();
            if (why) {
                if (upload_log(why)) ota_hold_auto_install(false);
                else diaglog_upload_failed(why);    /* the next check-in tries again */
            }
        }
        if (got > 0 && mb_owed) {
            /* An APC Smart-UPS's Modbus capture, once per boot per UPS. Tried
             * once whatever happens, so a server without upload_modbus()
             * costs one request, not one every check-in. */
            ups_data_t d;
            ups_hid_get(&d);
            strlcpy(s_mb_auto_tried, d.desc_hash, sizeof(s_mb_auto_tried));
            upload_modbus("auto");
        }
        ota_tls_give();
        if (got > 0) s_clear_owed = false;

        due = fleet_after_checkin(got, &interval, &fails);
    }
}

esp_err_t fleet_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_kick = xSemaphoreCreateBinary();
    if (!s_lock || !s_kick) return ESP_ERR_NO_MEM;

    uint8_t mac[6];
    esp_read_mac(mac, BOARD_ID_MAC_TYPE);
    snprintf(s_mac, sizeof(s_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    s_st.configured = CONFIG_UPSA_FLEET_URL[0] && CONFIG_UPSA_FLEET_KEY[0];
    /* The heartbeat is on unless the owner turned it off; the extras are off
     * unless the owner turned them on. The page says so, next to both. */
    s_st.enabled = true;
    s_st.stats = false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, NVS_KEY_ON, &v) == ESP_OK)    s_st.enabled = v != 0;
        if (nvs_get_u8(h, NVS_KEY_STATS, &v) == ESP_OK) s_st.stats = v != 0;
        if (nvs_get_u8(h, NVS_KEY_BENCH, &v) == ESP_OK) s_st.bench = v != 0;
        nvs_close(h);
    }

    diaglog_set_kick(fleet_checkin_soon);
    if (s_st.configured && s_st.enabled && crashed_last_boot() && diaglog_enabled())
        ota_hold_auto_install(true);
    /* Priority 1: below every task that does the board's job. */
    if (xTaskCreate(fleet_task, "fleet", 6144, NULL, 1, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "last restart: %s", reset_reason());
    ESP_LOGI(TAG, "%s; heartbeat %s, stats %s",
             s_st.configured ? "configured" : "no endpoint built in",
             s_st.enabled ? "on" : "off", s_st.stats ? "on" : "off");
    return ESP_OK;
}

void fleet_get(fleet_status_t *out)
{
    if (!s_lock) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
    out->stats_auto = test_tier();
}

esp_err_t fleet_set_bench(bool on)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_u8(h, NVS_KEY_BENCH, on ? 1 : 0);
    err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.bench = on;
    xSemaphoreGive(s_lock);
    fleet_checkin_soon();
    return ESP_OK;
}

void fleet_checkin_soon(void)
{
    if (s_kick && s_st.configured && s_st.enabled) xSemaphoreGive(s_kick);
}

esp_err_t fleet_set(bool enabled, bool stats)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_u8(h, NVS_KEY_ON, enabled ? 1 : 0);
    nvs_set_u8(h, NVS_KEY_STATS, stats ? 1 : 0);
    err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool stats_dropped = s_st.stats && !stats;
    s_st.enabled = enabled;
    s_st.stats = stats;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "heartbeat %s, stats %s", enabled ? "on" : "off", stats ? "on" : "off");
    /* Send soon: to report on at once, or to clear stats the owner withdrew. */
    if (stats_dropped) s_clear_owed = true;
    if (enabled || stats_dropped) xSemaphoreGive(s_kick);
    return ESP_OK;
}
