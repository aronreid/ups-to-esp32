/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "webui.h"
#include "ups_hid.h"
#include "netmgr.h"
#include "netmgr_name.h"
#include "lwip/sockets.h"
#include "netmgr_ap.h"
#include "metrics.h"
#include "fleet.h"
#include "crashlog.h"
#include "display.h"
#include "diaglog.h"
#include "esp_mac.h"
#ifndef CONFIG_UPSA_NET_ETHERNET
#include "esp_wifi.h"
#endif
#include "nut_server.h"
#include "snmp.h"
#include "outputs.h"
#include "mqttlink.h"
#include "ota.h"
#include "battdate.h"
#include "auth.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "board.h"
#include "tailnet.h"
#include "outagelog.h"
#include "history.h"
#include "tlscert.h"
#if CONFIG_UPSA_TLS
#include "esp_https_server.h"
#endif
#include "esp_http_server.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "webui";

#if CONFIG_UPSA_TLS
/* The HTTPS server, when it is up; NULL before the certificate is ready, in
 * setup mode, or if it would not start. Port 80 is never turned away while
 * this is NULL, whatever s_require says, so a board whose HTTPS has failed
 * can still be reached. */
static httpd_handle_t s_https;
/* Port 80 answers with a redirect to 443 (NVS "tls"/"require"). */
static bool s_require;
#endif

bool webui_https_required(void)
{
#if CONFIG_UPSA_TLS
    return s_require;
#else
    return false;
#endif
}

/* Defined further down; used by handlers that come first. */
static bool may_read(httpd_req_t *req);
static esp_err_t send_err(httpd_req_t *req, const char *why);

/* The page, gzipped at build time (CMakeLists.txt). */
extern const uint8_t index_html_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_gz_end");

static esp_err_t get_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    /* Never cached: a firmware update changes this page, and a browser that
     * kept the old one showed old controls on new firmware. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    /* No framing: one-click Restart/Install under a transparent overlay.
     * (frame-ancestors in the page's CSP meta is ignored by browsers, and
     * only a header can carry it.) */
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start);
}

/* Append "name":value, or "name":null where the UPS does not report it.
 * null rather than 0 matters: the UI must show "--", and Home Assistant must
 * not graph a fabricated zero. */
/* Escape a string for a JSON string literal.
 *
 * Every string in this response comes from somewhere that can contain a quote:
 * a UPS's own model or manufacturer field, a Wi-Fi SSID someone chose, and --
 * the one that actually broke it -- an OTA error naming the two image
 * identities it refused to swap. An unescaped quote makes the whole document
 * invalid, so the page renders NOTHING rather than one bad field, which is a
 * far worse failure than the message it was trying to report.
 *
 * Writes into caller-provided storage and returns it, so it composes inside a
 * snprintf argument list. Truncates rather than overflowing, always
 * terminates, and never splits an escape across the end. */
static const char *jesc(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    if (cap == 0) return "";
    if (!in) in = "";
    for (size_t i = 0; in[i] != '\0'; i++) {
        unsigned char c = (unsigned char)in[i];
        const char *two = NULL;
        switch (c) {
        case '"':  two = "\\\""; break;
        case '\\': two = "\\\\"; break;
        case '\n': two = "\\n";  break;
        case '\r': two = "\\r";  break;
        case '\t': two = "\\t";  break;
        default: break;
        }
        if (two) {
            if (o + 2 >= cap) break;
            out[o++] = two[0]; out[o++] = two[1];
        } else if (c < 0x20) {
            if (o + 6 >= cap) break;
            o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        } else {
            if (o + 1 >= cap) break;
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return out;
}

static int json_num(char *p, size_t cap, const char *name, float v, bool last)
{
    if (ups_valid(v)) {
        return snprintf(p, cap, "\"%s\":%.2f%s", name, v, last ? "" : ",");
    }
    return snprintf(p, cap, "\"%s\":null%s", name, last ? "" : ",");
}

/* HOW MANY TIMES HAS THIS BOARD CRASHED? Counted in NVS, because uptime
 * and last_reset only describe the CURRENT life: a board that panics,
 * reboots in under a second and rejoins Wi-Fi looks perfectly healthy
 * thirty seconds later, and the only trace is a reset reason nobody reads.
 * One did exactly that here and it was found by chance.
 *
 * Counted by crashlog_init() at boot, before this can be asked. */
static uint32_t crash_count(void)
{
    static bool counted;
    static uint32_t crashes;
    if (!counted) {
        counted = true;
        nvs_handle_t h;
        if (nvs_open("upsa", NVS_READONLY, &h) == ESP_OK) {
            nvs_get_u32(h, "crashes", &crashes);
            nvs_close(h);
        }
    }
    return crashes;
}

/* A reply sent a buffer at a time: "Streamed replies", below. */
typedef struct {
    httpd_req_t *req;
    size_t       n;
    bool         failed;
    char         buf[1024];
} out_t;

/* Scratch for the larger replies below (status, update notes, network,
 * names, SNMP) and the streamed ones. They run only through route(), one at a time under
 * s_req_lock, use their part only during the call and rewrite it in full
 * each time: one union instead of a static each (~4.5 KB of Rev A's RAM).
 * send_err() is called from inside other handlers, so it keeps its own. */
static EXT_RAM_BSS_ATTR union {
    struct {
#if CONFIG_UPSA_TAILSCALE || CONFIG_UPSA_OUTAGE_LOG || CONFIG_UPSA_TLS
        char buf[3840];     /* + the tailscale, outagelog, history and tls objects */
#else
        char buf[3200];
#endif
        /* Escape scratch: two bytes per input byte at worst, plus a terminator. */
        char e1[200], e2[200], e3[200], e4[200], e5[24];
    } status;
    struct { char tag[48], url[160], notes[1024]; } notes;
    struct { char out[1024], a[40], b[40], d[40], e[40], f[40], g[40], h[40], i[40]; } network;
    struct { char out[256]; } names;
    struct { char out[640]; } snmp;
    struct { out_t out; ups_data_t ups; } stream;       /* ups: /metrics reads it as it streams */
} s_scratch;

static esp_err_t get_status(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    __typeof__(s_scratch.status) *const S = &s_scratch.status;   /* under s_req_lock */
    /* Evidence for the OTA confirm gate: the server is answering, not merely
     * listening. Counted here rather than at registration because the bugs
     * that shipped let the device listen and then die on the first request. */
    ota_note_request_served();

    ups_data_t d;
    ups_hid_get(&d);
    ups_hid_link_t lk;
    ups_hid_link_get(&lk);
    const uint32_t up_s = (uint32_t)(esp_timer_get_time() / 1000000);

    const esp_app_desc_t *app = esp_app_get_description();

    /* The reply is built in S->buf (s_scratch), not on the stack: it is a
     * quarter of the server task's stack. Sized with room to spare because
     * snprintf truncates silently and the result is invalid JSON -- the page
     * then shows nothing at all rather than one missing field. */
    int n = 0;
    /* Each append writes only into what is left. Past the end, sizeof(buf)-n
     * went negative, wrapped to a huge size_t, and the next snprintf wrote
     * through static memory: a few long error strings at once (crash, update,
     * join, heartbeat) were enough. A reply that does not fit is now a 500,
     * and the page says it could not read the board. */
#define AT(n)   (S->buf + ((n) < (int)sizeof(S->buf) ? (n) : (int)sizeof(S->buf) - 1))
#define ROOM(n) ((n) < (int)sizeof(S->buf) ? sizeof(S->buf) - (size_t)(n) : 1)
    n += snprintf(AT(n), ROOM(n), "{");
    /* Why the device last restarted, how long it has been up, and the worst
     * the heap has ever been. A board that reboots unattended is otherwise
     * indistinguishable from one that has simply been quiet -- and the reset
     * reason separates a brownout from a panic from someone pulling the plug,
     * which is the difference between a power supply problem and a bug. */
    /* Indexed by esp_reset_reason_t. The first version of this table had the
     * order wrong from index 5 on, so a genuine BROWNOUT -- the one cause this
     * field exists to catch -- displayed as "SDIO". The static assert below
     * pins the end of the table to the enum so a new IDF cannot shift it
     * silently. */
    static const char *RST[] = {
        [ESP_RST_UNKNOWN]   = "unknown",       [ESP_RST_POWERON] = "power-on",
        [ESP_RST_EXT]       = "external",      [ESP_RST_SW]      = "software",
        [ESP_RST_PANIC]     = "panic",         [ESP_RST_INT_WDT] = "interrupt watchdog",
        [ESP_RST_TASK_WDT]  = "task watchdog", [ESP_RST_WDT]     = "watchdog",
        [ESP_RST_DEEPSLEEP] = "deep sleep",    [ESP_RST_BROWNOUT] = "BROWNOUT",
        [ESP_RST_SDIO]      = "SDIO",          [ESP_RST_USB]     = "USB",
        [ESP_RST_JTAG]      = "JTAG",
    };
    _Static_assert(sizeof(RST) / sizeof(RST[0]) == ESP_RST_JTAG + 1,
                   "reset-reason table must match esp_reset_reason_t");
    esp_reset_reason_t rr = esp_reset_reason();

    uint32_t crashes = crash_count();
    const char *why = (rr < sizeof(RST) / sizeof(RST[0])) ? RST[rr] : "unknown";

    n += snprintf(AT(n), ROOM(n),
                  "\"board\":\"%s\",\"image\":\"%s\",\"version\":\"%s\","
                  "\"uptime_s\":%lld,\"last_reset\":\"%s\","
                  "\"crashes\":%u,"
                  "\"heap_free\":%u,\"heap_low\":%u,",
                  jesc(BOARD_NAME, S->e1, sizeof(S->e1)),
                  jesc(BOARD_IMAGE_NAME, S->e2, sizeof(S->e2)),
                  jesc(app->version, S->e3, sizeof(S->e3)),
                  (long long)(esp_timer_get_time() / 1000000),
                  jesc(why, S->e4, sizeof(S->e4)),
                  (unsigned)crashes,
                  (unsigned)esp_get_free_heap_size(),
                  (unsigned)esp_get_minimum_free_heap_size());
    /* Firmware built for another board (board_check.h): the page says so. */
    {
        const char *wf = board_wrong_firmware();
        if (wf) n += snprintf(AT(n), ROOM(n), "\"wrong_firmware\":\"%s\",", jesc(wf, S->e1, sizeof(S->e1)));
        else    n += snprintf(AT(n), ROOM(n), "\"wrong_firmware\":null,");
    }
    /* A board on a cable has no Wi-Fi to show; the page hides the section
     * when it sees this. Absent on Wi-Fi boards. */
#ifdef CONFIG_UPSA_NET_ETHERNET
#define WIRED_JSON "\"wired\":true,"
#else
#define WIRED_JSON ""
#endif
    n += snprintf(AT(n), ROOM(n),
                  "\"wifi\":{" WIRED_JSON "\"state\":%d,\"rescue\":%s,\"ip\":\"%s\",\"ap\":\"%s\","
                  "\"ssid\":\"%s\",\"rssi\":%d,",
                  (int)netmgr_state(), netmgr_rescue() ? "true" : "false",
                  jesc(netmgr_ip(), S->e1, sizeof(S->e1)),
                  jesc(netmgr_ap_ssid(), S->e2, sizeof(S->e2)),
                  jesc(netmgr_ssid(), S->e3, sizeof(S->e3)), netmgr_rssi());
    /* The setup join: its progress, the address it was given and why it
     * failed. The setup page shows the address before the AP goes away,
     * which is the only moment a person can be told it without a router. */
    n += snprintf(AT(n), ROOM(n),
                  "\"host\":\"%s\",\"join\":%d,\"join_ip\":\"%s\","
                  "\"join_err\":\"%s\",",
                  jesc(netmgr_hostname(), S->e1, sizeof(S->e1)), (int)netmgr_join_state(),
                  jesc(netmgr_join_ip(), S->e2, sizeof(S->e2)),
                  jesc(netmgr_join_error(), S->e3, sizeof(S->e3)));
    /* Back from a network it could not move to: which, and why. */
    n += snprintf(AT(n), ROOM(n), "\"try_ssid\":\"%s\",\"try_err\":\"%s\"},",
                  jesc(netmgr_try_ssid(), S->e1, sizeof(S->e1)),
                  jesc(netmgr_try_error(), S->e2, sizeof(S->e2)));
    n += snprintf(AT(n), ROOM(n),
                  "\"nut\":{\"port\":%u,\"name\":\"%s\",\"clients\":%d,\"est_w\":%s},"
                  "\"ups\":{\"attached\":%s,\"mfr\":\"%s\",\"model\":\"%s\","
                  "\"vid\":\"%04x\",\"pid\":\"%04x\",\"status\":%lu,\"guard\":%d,"
                  /* The page's status bar: how the USB link is holding up.
                   * quiet_ago is -1 when the UPS has not gone quiet this boot. */
                  "\"link\":{\"quiet\":%lu,\"quiet_ago\":%ld,\"answering\":%s},",
                  NUT_DEFAULT_PORT, jesc(nut_server_ups_name(), S->e1, sizeof(S->e1)),
                  nut_server_clients(), nut_server_estimate_watts() ? "true" : "false",
                  d.attached ? "true" : "false", jesc(d.mfr, S->e2, sizeof(S->e2)),
                  jesc(d.model, S->e3, sizeof(S->e3)),
                  d.vid, d.pid, (unsigned long)d.status, ups_hid_guard_level(),
                  (unsigned long)lk.went_quiet,
                  lk.last_quiet_s ? (long)(up_s - lk.last_quiet_s) : -1L,
                  /* A missed poll or two is normal; at 3 the UPS has been silent ~6 s. */
                  (d.attached && d.poll_failures < 3) ? "true" : "false");
    n += json_num(AT(n), ROOM(n), "battery_charge",  d.battery_charge,  false);
    n += json_num(AT(n), ROOM(n), "battery_runtime", d.battery_runtime, false);
    n += json_num(AT(n), ROOM(n), "input_voltage",   d.input_voltage,   false);
    n += json_num(AT(n), ROOM(n), "output_voltage",  d.output_voltage,  false);
    n += json_num(AT(n), ROOM(n), "load",            d.ups_load,        false);
    n += json_num(AT(n), ROOM(n), "battery_voltage", d.battery_voltage, false);
    n += json_num(AT(n), ROOM(n), "input_frequency", d.input_frequency, false);
    n += json_num(AT(n), ROOM(n), "realpower",       d.ups_realpower,   false);
    /* What the page shows: the measured watts, or load x rating, saying which. */
    bool est;
    const float watts = ups_power_watts(&d, &est);
    n += json_num(AT(n), ROOM(n), "power",           watts,             false);
    n += snprintf(AT(n), ROOM(n), "\"power_est\":%s,", est ? "true" : "false");
    n += json_num(AT(n), ROOM(n), "realpower_nom",   d.ups_realpower_nom, false);
    n += json_num(AT(n), ROOM(n), "apparentpower",   d.ups_apparentpower, false);
    n += json_num(AT(n), ROOM(n), "lowbatt_limit",   d.lowbatt_limit,   false);
    /* caps drives which controls the page offers: the UPS's own descriptor
     * decides, not a model name. */
    if (d.battery_mfr_date[0]) {
        n += snprintf(AT(n), ROOM(n),
                      "\"battery_mfr_date\":\"%s\",",
                      jesc(d.battery_mfr_date, S->e1, sizeof(S->e1)));
    } else {
        n += snprintf(AT(n), ROOM(n), "\"battery_mfr_date\":null,");
    }
    /* Battery fitted and replace-by dates (GitHub #7, battdate.h). */
    {
        battdate_t bd;
        battdate_get(&d, &bd);
        n += snprintf(AT(n), ROOM(n),
                      "\"battdate\":{\"fitted\":\"%s\",\"fitted_board\":%s,\"ups_has_date\":%s,"
                      "\"years\":%u,\"due\":\"%s\",\"due_fixed\":%s,\"clock\":%s,"
                      "\"overdue\":%s,\"days_left\":%ld},",
                      jesc(bd.fitted, S->e1, sizeof(S->e1)), bd.fitted_board ? "true" : "false",
                      bd.ups_has_date ? "true" : "false", (unsigned)bd.years,
                      jesc(bd.due, S->e2, sizeof(S->e2)), bd.due_fixed ? "true" : "false",
                      bd.clock ? "true" : "false", bd.overdue ? "true" : "false",
                      (long)bd.days_left);
    }
    /* runtime_age_s: how long the UPS's runtime figure has gone unchanged,
     * -1 if never reported. desc: the report descriptor's fingerprint. */
    n += snprintf(AT(n), ROOM(n),
                  "\"runtime_age_s\":%lld,\"desc_hash\":\"%s\",\"desc_len\":%u,",
                  (long long)(d.runtime_changed_us
                              ? (esp_timer_get_time() - d.runtime_changed_us) / 1000000 : -1),
                  jesc(d.desc_hash, S->e1, sizeof(S->e1)), (unsigned)d.desc_len);
    uint16_t test_n;
    bool test_seen;
    ups_hid_test_seen(&test_n, &test_seen);
    n += snprintf(AT(n), ROOM(n),
                  "\"caps\":%lu,\"beeper\":%u,\"test_result\":%u,"
                  "\"test_n\":%u,\"test_seen\":%s",
                  (unsigned long)d.caps, d.beeper, d.test_result,
                  (unsigned)test_n, test_seen ? "true" : "false");
#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
    /* Only in a build that can read a serial UPS: the page shows its card then. */
    ups_hid_serial_t ser;
    ups_hid_serial_get(&ser);
    n += snprintf(AT(n), ROOM(n), ",\"serial\":{\"on\":%s,\"state\":%u,\"maker\":\"%s\"}",
                  ser.on ? "true" : "false", ser.state, ser.maker);
#endif
    ota_status_t o;
    ota_get(&o);
    n += snprintf(AT(n), ROOM(n),
                  "},\"vbus_fault\":%s,"
                  "\"ota\":{\"state\":%d,\"latest\":\"%s\",\"progress\":%d,"
                  "\"pending\":%s,\"auto\":%s,\"checked\":%s,\"dev\":%s,"
                  "\"error\":\"%s\","
                  "\"refused\":\"%s\",\"channel\":\"%s\",\"target\":\"%s\","
                  "\"auto_install\":%s,\"rc\":%s,"
                  "\"trial_left\":%lu,\"keep_in\":%lu},",
                  board_vbus_fault() ? "true" : "false",
                  (int)o.state, jesc(o.latest, S->e1, sizeof(S->e1)), o.progress,
                  o.pending_verify ? "true" : "false",
                  o.auto_check ? "true" : "false",
                  o.checked_once ? "true" : "false",
                  o.dev_build ? "true" : "false",
                  jesc(o.error, S->e2, sizeof(S->e2)), jesc(o.refused, S->e3, sizeof(S->e3)),
                  jesc(ota_channel_name(o.channel), S->e5, sizeof(S->e5)),
                  jesc(o.target, S->e4, sizeof(S->e4)),
                  o.auto_install ? "true" : "false",
                  o.rc_opt ? "true" : "false",
                  (unsigned long)ota_trial_left_s(), (unsigned long)ota_keep_in_s());
    /* Where the last crash happened: the panic's reason and a backtrace to
     * decode against the release's ELF. "" if none has been recorded. */
    n += snprintf(AT(n), ROOM(n), "\"last_crash\":\"%s\",",
                  jesc(crashlog_last(), S->e1, sizeof(S->e1)));
    /* The fleet heartbeat: whether it is built in, what the owner allows, and
     * how the last one went. last_ok is seconds ago, -1 if never this boot. */
    fleet_status_t f;
    fleet_get(&f);
    char desc_res[64];
    fleet_descriptor_result(desc_res, sizeof(desc_res));
    int64_t now_s = esp_timer_get_time() / 1000000;
    n += snprintf(AT(n), ROOM(n),
                  "\"fleet\":{\"configured\":%s,\"enabled\":%s,\"stats\":%s,\"stats_auto\":%s,"
                  "\"channel\":\"%s\",\"sent\":%u,\"last_ok\":%lld,\"error\":\"%s\","
                  "\"desc\":\"%s\"},"
                  "\"auth\":{\"enabled\":%s}",
                  f.configured ? "true" : "false", f.enabled ? "true" : "false",
                  f.stats ? "true" : "false", f.stats_auto ? "true" : "false",
                  jesc(f.channel, S->e2, sizeof(S->e2)),
                  (unsigned)f.sent,
                  (long long)(f.last_ok_s < 0 ? -1 : now_s - f.last_ok_s),
                  jesc(f.last_error, S->e1, sizeof(S->e1)),
                  jesc(desc_res, S->e3, sizeof(S->e3)),
                  auth_enabled() ? "true" : "false");
#if CONFIG_UPSA_TAILSCALE
    /* Present only in a Tailscale build, so the page can tell "not in this
     * firmware" from "off". key_set, never the key: this JSON is served to
     * anyone who can reach the board. */
    tailnet_status_t ts;
    tailnet_get(&ts);
    n += snprintf(AT(n), ROOM(n),
                  ",\"tailscale\":{\"state\":\"%s\",\"enabled\":%s,"
                  "\"key_set\":%s,\"registered\":%s,\"ip\":\"%s\",\"peers\":%d,"
                  "\"key_expiry\":%lld}",
                  jesc(tailnet_state_name(ts.state), S->e2, sizeof(S->e2)), ts.enabled ? "true" : "false",
                  ts.key_set ? "true" : "false", ts.registered ? "true" : "false",
                  jesc(ts.ip, S->e1, sizeof(S->e1)), ts.peers, ts.key_expiry);
#endif
#if CONFIG_UPSA_OUTAGE_LOG
    /* A summary for the page; the outages themselves are /api/outages. */
    outagelog_status_t ol;
    outagelog_status(&ol);
    n += snprintf(AT(n), ROOM(n),
                  ",\"outagelog\":{\"ready\":%s,\"active\":%s,\"clock\":%s,"
                  "\"outages\":%u,\"records\":%u,\"capacity\":%u,\"write_errors\":%u}",
                  ol.ready ? "true" : "false", ol.active ? "true" : "false",
                  ol.clock ? "true" : "false", (unsigned)ol.outages, (unsigned)ol.records,
                  (unsigned)ol.capacity, (unsigned)ol.write_errors);
#endif
#if CONFIG_UPSA_HISTORY
    history_status_t hs;
    history_status(&hs);
    n += snprintf(AT(n), ROOM(n), ",\"history\":{\"ready\":%s,\"days\":%u,\"write_errors\":%u}",
                  hs.ready ? "true" : "false", (unsigned)hs.days, (unsigned)hs.write_errors);
#endif
#if CONFIG_UPSA_HAVE_OLED
    /* Only on firmware that drives a screen: the page shows its card then. */
    n += snprintf(AT(n), ROOM(n), ",\"oled\":{\"present\":%s,\"rot180\":%s,\"small\":%s}",
                  display_present() ? "true" : "false", display_rotated() ? "true" : "false",
                  display_small() ? "true" : "false");
#endif
#if CONFIG_UPSA_TLS
    /* "https": whether this request came in over it, so the page can offer
     * the switch. ca_sha256 is the CA's, to check a download against. */
    n += snprintf(AT(n), ROOM(n),
                  ",\"tls\":{\"on\":%s,\"https\":%s,\"require\":%s,\"port\":443,"
                  "\"ca_sha256\":\"%s\",\"until\":%u}",
                  s_https ? "true" : "false",
                  (s_https && req->handle == s_https) ? "true" : "false",
                  s_require ? "true" : "false", tlscert_ca_sha256(),
                  (unsigned)tlscert_not_after());
#endif
    n += snprintf(AT(n), ROOM(n), "}");

#undef AT
#undef ROOM
    if (n < 0 || n >= (int)sizeof(S->buf)) {
        ESP_LOGE(TAG, "/api/status needs %d bytes, has %u", n, (unsigned)sizeof(S->buf));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "status too long");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, S->buf, n);
}

/* ---- Streamed replies -------------------------------------------------
 *
 * /metrics, the outage log, the history and the Wi-Fi scan are built a
 * fragment at a time. Each fragment used to be its own HTTP chunk: three
 * send() calls apiece (a TLS record each on 443), about five thousand for a
 * full outage list. And nothing looked at whether a send had worked, so with
 * a client that had stopped reading, every later fragment waited out its own
 * send timeout while this task, and the lock both servers share, were held.
 *
 * Fragments now collect here and go out a buffer at a time, and after the
 * first send that fails nothing more is sent: out_end() reports it and the
 * server closes the connection. One reply at a time: handlers run under
 * s_req_lock. */
#define s_out s_scratch.stream.out

static void out_begin(httpd_req_t *req)
{
    s_out.req = req;
    s_out.n = 0;
    s_out.failed = false;
}

static void out_flush(void)
{
    if (s_out.n && !s_out.failed &&
        httpd_resp_send_chunk(s_out.req, s_out.buf, (ssize_t)s_out.n) != ESP_OK) {
        s_out.failed = true;
    }
    s_out.n = 0;
}

/* The emit callback for metrics_render(), history_json() and the outage log. */
static void out_emit(void *ctx, const char *text)
{
    (void)ctx;
    size_t len = strlen(text);
    while (len && !s_out.failed) {
        size_t room = sizeof(s_out.buf) - s_out.n;
        size_t take = len < room ? len : room;
        memcpy(s_out.buf + s_out.n, text, take);
        s_out.n += take;
        text += take;
        len -= take;
        if (s_out.n == sizeof(s_out.buf)) out_flush();
    }
}

/* Send what is left and end the reply. ESP_FAIL if any send failed. */
static esp_err_t out_end(void)
{
    out_flush();
    if (s_out.failed) return ESP_FAIL;
    return httpd_resp_send_chunk(s_out.req, NULL, 0);
}

/* Prometheus scrape target. Streamed line by line through metrics_render(),
 * so its size never has to fit a buffer: the UPS side grows with what the UPS
 * reports. See metrics.h for the naming. */
/* Did this request arrive on the setup/rescue SoftAP? Judged by the address
 * the connection was made TO. The listening socket is dual-stack IPv6, so
 * the address comes back v4-mapped: netmgr_sockaddr_v4() reads either form. */
static bool req_on_ap(httpd_req_t *req)
{
    struct sockaddr_storage here;
    socklen_t hlen = sizeof(here);
    return getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&here, &hlen) == 0 &&
           netmgr_local_is_ap(netmgr_sockaddr_v4(&here, hlen));
}

static esp_err_t get_metrics(httpd_req_t *req)
{
    /* Not on the open setup/rescue AP: anyone in radio range could read it. */
    if (req_on_ap(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    ups_data_t *const d = &s_scratch.stream.ups;        /* under s_req_lock */
    ups_hid_get(d);
    const esp_app_desc_t *app = esp_app_get_description();
    metrics_src_t m = {
        .ups = d,
        .ups_name = nut_server_ups_name(),
        .board = BOARD_NAME,
        .version = app->version,
        .hostname = netmgr_hostname(),
        .uptime_s = (uint64_t)(esp_timer_get_time() / 1000000),
        .heap_free = esp_get_free_heap_size(),
        .heap_min_free = esp_get_minimum_free_heap_size(),
        .wifi_rssi = netmgr_rssi(),
        .nut_clients = nut_server_clients(),
        .crashes = crash_count(),
    };
    battdate_t bd;
    battdate_get(d, &bd);
    m.batt_due_known = d->attached && bd.clock && bd.due[0];
    m.batt_days_left = bd.days_left;
    m.batt_overdue = bd.overdue;
    httpd_resp_set_type(req, "text/plain; version=0.0.4; charset=utf-8");
    out_begin(req);
    metrics_render(&m, out_emit, NULL);
    esp_err_t sent = out_end();
    /* A scrape counts toward confirming an update, as /api/status does: a
     * board watched by Prometheus alone never confirmed one. */
    if (sent == ESP_OK) ota_note_request_served();
    return sent;
}

static esp_err_t deny(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

/* A request a browser sent from some OTHER page is refused, always: without
 * this, any web page open on any computer on the LAN could post load.off to
 * the board in the background, and the Origin header is the one thing that
 * page cannot forge. curl and scripts send no Origin and are unaffected. */
/* DNS rebinding: a public page whose name is made to resolve to this board's
 * address has an Origin and a Host that agree (both are its own name), so
 * origin_ok() alone lets it through. On a board with no login yet that is
 * enough to create one from the internet. So until there is a login, the Host
 * must be one of the board's own names. With a login the page's token is the
 * barrier (a rebound page has none), so names an owner has pointed at the
 * board (a DNS alias, a proxy) keep working. The setup network is exempt: its
 * captive portal answers to any name. */
/* "[addr]" or "[addr]:port" naming one of the board's own IPv6 addresses.
 * Compared as 16 bytes, so how the browser wrote the address does not
 * matter. A rebinding page cannot send this: its Host is its own name. */
static bool host_is_own_ip6(const char *host)
{
    if (host[0] != '[') return false;
    const char *end = strchr(host, ']');
    if (!end || (size_t)(end - host - 1) >= 46) return false;
    if (end[1] && end[1] != ':') return false;
    char lit[46];
    memcpy(lit, host + 1, (size_t)(end - host - 1));
    lit[end - host - 1] = '\0';
    struct in6_addr want, mine;
    if (inet_pton(AF_INET6, lit, &want) != 1) return false;
    netmgr_ip6_addr_t a[4];
    int n = netmgr_ip6_addrs(a, 4);
    for (int i = 0; i < n; i++) {
        if (inet_pton(AF_INET6, a[i].addr, &mine) == 1 && !memcmp(&want, &mine, sizeof(mine))) return true;
    }
    return false;
}

static bool host_ok(httpd_req_t *req)
{
    if (auth_enabled() || req_on_ap(req)) return true;
    char host[96] = "";
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK) {
        if (host_is_own_ip6(host)) return true;
        char mdns[64], def_mdns[64], tail[20] = "";
        snprintf(mdns, sizeof(mdns), "%s.local", netmgr_hostname());
        snprintf(def_mdns, sizeof(def_mdns), "%s.local", netmgr_default_hostname());
#if CONFIG_UPSA_TAILSCALE
        tailnet_status_t ts;
        tailnet_get(&ts);
        strlcpy(tail, ts.ip, sizeof(tail));
#endif
        const char *names[] = { netmgr_ip(), netmgr_hostname(), mdns, "192.168.4.1", tail,
                                netmgr_default_hostname(), def_mdns };
        if (authc_host_ok(host, names, sizeof(names) / sizeof(names[0]))) return true;
    }
    ESP_LOGW(TAG, "refused %s sent to another name", req->uri);
    deny(req, "403 Forbidden", "{\"ok\":false,\"error\":\"wrong host\"}");
    return false;
}

static bool origin_ok(httpd_req_t *req)
{
    if (!host_ok(req)) return false;
    char origin[128] = "", host[96] = "";
    esp_err_t oe = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    bool has_origin = oe == ESP_OK || oe == ESP_ERR_HTTPD_RESULT_TRUNC;
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    if (auth_origin_ok(has_origin ? origin : NULL, host)) return true;
    ESP_LOGW(TAG, "refused %s sent from another page (%s)", req->uri, origin);
    deny(req, "403 Forbidden", "{\"ok\":false,\"error\":\"refused: sent from another web page\"}");
    return false;
}

/* The page's token from /api/auth/login, or a username and password as HTTP
 * Basic for scripts -- curl -u user:pass. On failure the answer has been sent.
 * No WWW-Authenticate header on the 401, so a browser shows the page's own
 * login box rather than its native prompt. */
static uint32_t req_src(httpd_req_t *req)
{
    return auth_src_of_fd(httpd_req_to_sockfd(req));
}

static bool logged_in(httpd_req_t *req, const char *why)
{
    char tok[AUTH_TOKEN_LEN + 2];
    if (httpd_req_get_hdr_value_str(req, "X-Auth-Token", tok, sizeof(tok)) == ESP_OK &&
        auth_token_ok(tok)) {
        return true;
    }
    char hdr[160];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        strncmp(hdr, "Basic ", 6) == 0) {
        unsigned char dec[AUTH_USER_MAX + AUTH_PASS_MAX + 4];
        size_t dl = 0;
        if (mbedtls_base64_decode(dec, sizeof(dec) - 1, &dl, (const unsigned char *)hdr + 6,
                                  strlen(hdr + 6)) == 0) {
            dec[dl] = '\0';
            char *colon = strchr((char *)dec, ':');
            if (colon) {
                *colon = '\0';
                auth_result_t r = auth_check(req_src(req), (char *)dec, colon + 1);
                memset(dec, 0, sizeof(dec));
                if (r == AUTH_OK) return true;
                if (r == AUTH_LOCKED) {
                    deny(req, "429 Too Many Requests",
                         "{\"ok\":false,\"login\":true,\"error\":\"too many wrong passwords; wait a minute\"}");
                    return false;
                }
            }
        }
    }
    char out[120];
    snprintf(out, sizeof(out), "{\"ok\":false,\"login\":true,\"error\":\"%s\"}", why);
    deny(req, "401 Unauthorized", out);
    return false;
}

/* The two routes that make a board usable from nothing: the Wi-Fi form and
 * the first login. Nothing else is open on a board with no login, even on its
 * own setup network. */
static bool route_is_setup(httpd_req_t *req)
{
    return !strcmp(req->uri, "/api/wifi") || !strcmp(req->uri, "/api/auth/set");
}

/* EVERY ROUTE THAT CHANGES SOMETHING STARTS HERE, and returns at once if this
 * says no -- it has already answered. tools/test/test_auth.py fails the build
 * if a POST handler does not.
 *
 * THE LOGIN IS REQUIRED. A board with none yet -- fresh, or updated from a
 * release where it was optional -- refuses every change until one is
 * created (/api/auth/set). The one exception is the board's own setup
 * network, and only for the two routes setup needs (route_is_setup): the
 * Wi-Fi form creates the login there. Nothing else (commands, updates,
 * Tailscale, network) is open to the setup network, which anyone in radio
 * range can join. Creating it is open to the first host on the LAN that asks
 * (/api/auth/set takes no login while none exists), and that host then owns
 * the board. Left as it is on purpose; documented in the README. Until
 * someone claims it, nothing else can be changed or cut off. */
static bool may_write(httpd_req_t *req)
{
    if (!origin_ok(req)) return false;
    if (!auth_enabled()) {
        if (netmgr_state() == NETMGR_AP_PROVISIONING && req_on_ap(req) && route_is_setup(req)) return true;
        deny(req, "403 Forbidden",
             "{\"ok\":false,\"needs_login\":true,\"error\":\"create a login for this board first\"}");
        return false;
    }
    return logged_in(req, "log in to change settings");
}

/* Every route that SHOWS something, once a login exists: the whole page sits
 * behind it. Before one exists the page can be read, so it can say so and
 * offer to create one. NUT reads and /metrics stay open, as with upsd -- a
 * monitor needs no login to watch. */
static bool may_read(httpd_req_t *req)
{
    if (!auth_enabled()) return host_ok(req);
    return logged_in(req, "log in");
}

/* A scan blocks the web server's task for two or three seconds, so with no
 * login yet it is for the setup network only: a host on the LAN could loop
 * it. With a login, the login is required, as for every read. */
static bool may_scan(httpd_req_t *req)
{
    if (auth_enabled()) return may_read(req);
    if (req_on_ap(req)) return true;
    deny(req, "403 Forbidden",
         "{\"ok\":false,\"needs_login\":true,\"error\":\"create a login for this board first\"}");
    return false;
}

/* Read the whole request body into body (NUL-terminated); its length, or -1
 * with an error already sent. httpd_req_recv returns what one recv() had, so a
 * body split across segments (likelier over TLS or Tailscale) needs a loop. */
/* The whole body must arrive within this long. */
#define READ_BODY_MAX_US   (4 * 1000 * 1000)

static int read_body(httpd_req_t *req, char *body, size_t cap)
{
    int len = req->content_len;
    if (len <= 0 || len >= (int)cap) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large");
        return -1;
    }
    int got = 0, stalls = 0;
    /* One task serves every request on this server, so a client that sends
     * its body a byte at a time must not hold it: each recv returning a byte
     * resets the socket timeout, so the stall count alone never ends it.
     * An overall limit does (a real browser sends this in one segment). */
    const int64_t t0 = esp_timer_get_time();
    while (got < len) {
        if (esp_timer_get_time() - t0 > READ_BODY_MAX_US) {
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "request too slow");
            return -1;
        }
        int r = httpd_req_recv(req, body + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++stalls < 3) continue;
        if (r <= 0) {
            httpd_resp_send_err(req, r == HTTPD_SOCK_ERR_TIMEOUT ? HTTPD_408_REQ_TIMEOUT
                                                                 : HTTPD_400_BAD_REQUEST,
                                "could not read the request");
            return -1;
        }
        got += r;
    }
    body[got] = '\0';
    return got;
}

/* Read a small JSON body. NULL (and a 400 already sent) if it is not one. */
static cJSON *read_json(httpd_req_t *req, char *body, size_t cap)
{
    if (read_body(req, body, cap) < 0) return NULL;
    cJSON *root = cJSON_Parse(body);
    if (!root) httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not JSON");
    return root;
}

static const char *jstr(const cJSON *root, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

/* Log in: {user, pass} -> {ok, token}. The token goes in X-Auth-Token on
 * every change the page makes. Only the cross-site check applies here -- a
 * login cannot itself require a login. */
static esp_err_t post_auth_login(httpd_req_t *req)
{
    char origin[128] = "", host[96] = "";
    esp_err_t oe = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    if (!auth_origin_ok(oe == ESP_OK || oe == ESP_ERR_HTTPD_RESULT_TRUNC ? origin : NULL, host)) {
        return deny(req, "403 Forbidden",
                    "{\"ok\":false,\"error\":\"refused: sent from another web page\"}");
    }
    char body[192];
    cJSON *root = read_json(req, body, sizeof(body));
    /* ESP_FAIL makes the server close the connection. ESP_OK would make it
     * read and throw away the rest of a body it never got, which a client
     * sending a byte at a time can stretch to minutes. The error is sent. */
    if (!root) return ESP_FAIL;
    char tok[AUTH_TOKEN_LEN + 1] = "";
    auth_result_t r = auth_enabled() ? auth_login(req_src(req), jstr(root, "user"), jstr(root, "pass"), tok)
                                     : AUTH_BAD;
    cJSON_Delete(root);
    memset(body, 0, sizeof(body));
    if (r == AUTH_LOCKED) {
        return deny(req, "429 Too Many Requests",
                    "{\"ok\":false,\"error\":\"too many wrong passwords; wait a minute\"}");
    }
    if (r != AUTH_OK) {
        return deny(req, "401 Unauthorized",
                    auth_enabled() ? "{\"ok\":false,\"error\":\"wrong username or password\"}"
                                   : "{\"ok\":false,\"error\":\"no login is set\"}");
    }
    char out[80];
    snprintf(out, sizeof(out), "{\"ok\":true,\"token\":\"%s\"}", tok);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t post_auth_logout(httpd_req_t *req)
{
    char tok[AUTH_TOKEN_LEN + 2];
    if (httpd_req_get_hdr_value_str(req, "X-Auth-Token", tok, sizeof(tok)) == ESP_OK) {
        auth_logout(tok);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* Set, change or turn off the optional login: {user, pass}, user "" to turn
 * it off. While it is off anyone may set it -- the board is open to them
 * anyway, and it is how the owner opts in. While it is on, only someone
 * logged in may change it. Setting it logs this browser straight in. */
static esp_err_t post_auth_set(httpd_req_t *req)
{
    /* Creating the first login needs no login; changing it does. */
    if (auth_enabled() ? !may_write(req) : !origin_ok(req)) return ESP_OK;
    /* The first login only from this network, never from a routed IPv6
     * client (GitHub #20): whoever creates it owns the board. The routed
     * switch is inactive without a login anyway; this holds regardless. */
    if (!auth_enabled() && !netmgr_fd_local(httpd_req_to_sockfd(req))) {
        deny(req, "403 Forbidden",
             "{\"ok\":false,\"error\":\"create the login from a device on the board's own network\"}");
        return ESP_OK;
    }
    char body[192];
    cJSON *root = read_json(req, body, sizeof(body));
    /* ESP_FAIL makes the server close the connection. ESP_OK would make it
     * read and throw away the rest of a body it never got, which a client
     * sending a byte at a time can stretch to minutes. The error is sent. */
    if (!root) return ESP_FAIL;
    const char *user = jstr(root, "user"), *pass = jstr(root, "pass");
    bool off = !user || !user[0];
    if (off) {
        /* It used to be optional; it is not any more. */
        cJSON_Delete(root);
        memset(body, 0, sizeof(body));
        return send_err(req, "a login is required: choose a username and password");
    }
    if (auth_enabled()) {
        /* Changing a login takes the current password, not only a token: a
         * token stolen or left on a shared computer must not be enough to
         * take the board away from its owner. Creating the first one (above)
         * has nothing to check. */
        char cur[AUTH_USER_MAX + 1] = "";
        const char *old = jstr(root, "old_pass");
        auth_result_t cr = old && auth_username(cur, sizeof(cur)) ? auth_check(req_src(req), cur, old)
                                                                  : AUTH_BAD;
        if (cr != AUTH_OK) {
            cJSON_Delete(root);
            memset(body, 0, sizeof(body));
            if (cr == AUTH_LOCKED) {
                return deny(req, "429 Too Many Requests",
                            "{\"ok\":false,\"error\":\"too many wrong passwords; wait a minute\"}");
            }
            return send_err(req, "the current password is wrong");
        }
    }
    esp_err_t err = auth_set_credentials(off ? NULL : user, pass);
    char tok[AUTH_TOKEN_LEN + 1] = "";
    if (err == ESP_OK && !off) auth_login(req_src(req), user, pass, tok);
    cJSON_Delete(root);
    memset(body, 0, sizeof(body));

    httpd_resp_set_type(req, "application/json");
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"username 1-32 and password "
                               "8-64 characters, no spaces or quotes\"}", HTTPD_RESP_USE_STRLEN);
    }
    if (err != ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"could not save\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    char out[96];
    snprintf(out, sizeof(out), "{\"ok\":true,\"enabled\":%s,\"token\":\"%s\"}",
             off ? "false" : "true", tok);
    return httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t post_ups_reset(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    esp_err_t err = ups_hid_recover();
    httpd_resp_set_type(req, "application/json");
    if (err == ESP_ERR_NOT_SUPPORTED) {
        return httpd_resp_send(req,
            "{\"ok\":false,\"error\":\"this board hardwires VBUS\"}", HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* The setup form. From the setup AP this starts a join and returns at once;
 * the page follows it through /api/status. From a network, it stores and
 * reboots -- and replies BEFORE that, which is why netmgr_provision defers the
 * restart: a page that says "saved" and then loses the socket is correct, a
 * page that reports a failure for something that worked is not. */
/* {"static":bool,"ip","mask","gw","dns"} -> a netmgr_ipcfg_t. False with a
 * reason when a fixed address is asked for and is not usable. */
static bool ipcfg_from_json(const cJSON *o, netmgr_ipcfg_t *c, char *why, size_t n)
{
    memset(c, 0, sizeof(*c));
    if (!cJSON_IsObject(o)) return true;                  /* absent: DHCP */
    c->is_static = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "static"));
    if (!c->is_static) return true;
    const struct { const char *k; char *dst; } f[] = {
        {"ip", c->ip}, {"mask", c->mask}, {"gw", c->gw}, {"dns", c->dns},
    };
    for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, f[i].k);
        if (cJSON_IsString(v)) strlcpy(f[i].dst, v->valuestring, 16);
    }
    return netmgr_ipcfg_check(c, why, n);
}

/* The error body, escaped: why can quote what the person typed. */
static esp_err_t send_err(httpd_req_t *req, const char *why)
{
    static char e[200], out[260];
    snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"%s\"}", jesc(why, e, sizeof(e)));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
}

/* {"keep":true} on a save that restarts the board (GitHub #25): the owner
 * has agreed to keep the firmware on trial, so the restart does not go back
 * to the previous version. Part of the save, not a request of its own before
 * it, so a save that is refused (a bad address, a bad name) does not end the
 * trial for nothing. keep_early() refuses before anything is stored;
 * keep_now() runs once the setting is saved, ahead of the restart, which
 * every one of these defers by a second or so. */
static bool keep_asked(const cJSON *root)
{
    return root && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "keep"));
}

static bool keep_early(bool keep, char *why, size_t cap)
{
    uint32_t in = keep ? ota_keep_in_s() : 0;
    if (!in) return false;
    snprintf(why, cap, "this version is too new to keep: try again in %lu seconds",
             (unsigned long)in);
    return true;
}

static void keep_now(bool keep)
{
    if (keep && ota_keep() != ESP_OK) {
        ESP_LOGW(TAG, "could not keep the firmware on trial: this restart goes back");
    }
}

static esp_err_t post_wifi(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[448];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not JSON");
        return ESP_FAIL;
    }
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    const cJSON *pass = cJSON_GetObjectItemCaseSensitive(root, "pass");
    netmgr_ipcfg_t ip;
    char why[80];
    if (!ipcfg_from_json(cJSON_GetObjectItemCaseSensitive(root, "ip"), &ip, why, sizeof(why))) {
        cJSON_Delete(root);
        return send_err(req, why);
    }

    /* The setup form's login: REQUIRED on a board that has none. Saved before
     * the join, and checked first so a bad one is reported rather than the
     * board leaving setup unprotected. Ignored if a login already exists:
     * changing it is /api/auth/set's job, behind that login. */
    const char *au = jstr(root, "admin_user"), *ap = jstr(root, "admin_pass");
    if (!auth_enabled() && !(au && au[0])) {
        cJSON_Delete(root);
        return send_err(req, "choose a username and password for this board");
    }
    /* Everything else is checked before the login is committed: it is saved
     * once, so a retry with a corrected form would be silently ignored. */
    if (!cJSON_IsString(ssid) || !ssid->valuestring[0]) {
        cJSON_Delete(root);
        return send_err(req, "a network name is required");
    }
    bool setup = netmgr_state() == NETMGR_AP_PROVISIONING;
    bool keep = !setup && keep_asked(root);
    if (keep_early(keep, why, sizeof(why))) {
        cJSON_Delete(root);
        return send_err(req, why);
    }
    bool made_login = false;
    if (au && au[0] && !auth_enabled()) {
        esp_err_t aerr = auth_set_credentials(au, ap);
        if (aerr != ESP_OK) {
            cJSON_Delete(root);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_send(req, aerr == ESP_ERR_INVALID_ARG
                ? "{\"ok\":false,\"error\":\"login: username 1-32 and password 8-64 "
                  "characters, no spaces or quotes\"}"
                : "{\"ok\":false,\"error\":\"could not save the login\"}",
                HTTPD_RESP_USE_STRLEN);
        }
        made_login = true;
    }

    esp_err_t err = netmgr_provision(ssid->valuestring,
                                     cJSON_IsString(pass) ? pass->valuestring : "", &ip);
    cJSON_Delete(root);
    if (err != ESP_OK && made_login) auth_set_credentials(NULL, NULL);   /* roll back */

    httpd_resp_set_type(req, "application/json");
    if (err != ESP_OK) {
        return httpd_resp_send(req,
            err == ESP_ERR_INVALID_ARG
              ? "{\"ok\":false,\"error\":\"a network name is required\"}"
              : err == ESP_ERR_INVALID_STATE
              ? "{\"ok\":false,\"error\":\"already trying a network, one moment\"}"
              : "{\"ok\":false,\"error\":\"could not start joining\"}",
            HTTPD_RESP_USE_STRLEN);
    }
    if (setup) {
        return httpd_resp_send(req, "{\"ok\":true,\"joining\":true}",
                               HTTPD_RESP_USE_STRLEN);
    }
    keep_now(keep);
    ESP_LOGI(TAG, "provisioned, restarting");
    return httpd_resp_send(req, "{\"ok\":true,\"restarting\":true}",
                           HTTPD_RESP_USE_STRLEN);
}

static esp_err_t get_scan(httpd_req_t *req)
{
    if (!may_scan(req)) return ESP_OK;
    netmgr_ap_t aps[16];
    int n = netmgr_scan(aps, sizeof(aps) / sizeof(aps[0]));

    httpd_resp_set_type(req, "application/json");
    if (n < 0) {
        return httpd_resp_send(req, "{\"ok\":false,\"nets\":[]}",
                               HTTPD_RESP_USE_STRLEN);
    }

    out_begin(req);
    out_emit(NULL, "{\"ok\":true,\"nets\":[");
    for (int i = 0; i < n; i++) {
        char tail[48];
        /* The SSID goes through cJSON's escaper: an apostrophe or a backslash
         * in a network name would otherwise produce JSON the page cannot
         * parse, and people do name networks like that. It is sent as a chunk
         * of its own, not squeezed into a fixed buffer: 32 bytes of quotes
         * escape to 192, and a truncated entry broke the whole array. */
        cJSON *str = cJSON_CreateString(aps[i].ssid);
        char *esc = str ? cJSON_PrintUnformatted(str) : NULL;
        out_emit(NULL, i ? ",{\"ssid\":" : "{\"ssid\":");
        out_emit(NULL, esc ? esc : "\"?\"");
        snprintf(tail, sizeof(tail), ",\"rssi\":%d,\"secure\":%s}", aps[i].rssi,
                 aps[i].secure ? "true" : "false");
        cJSON_free(esc);
        cJSON_Delete(str);
        out_emit(NULL, tail);
    }
    out_emit(NULL, "]}");
    return out_end();
}

/* Anything we do not serve, while provisioning, is a captive-portal probe.
 *
 * Phones fetch a known URL after joining and decide from the answer whether
 * the network is usable; a redirect makes them show the setup page by
 * themselves. On a normal network this same handler is an ordinary 404, since
 * redirecting every stray request would break a browser rather than help it.
 */
static esp_err_t get_catchall(httpd_req_t *req)
{
    if (netmgr_state() != NETMGR_AP_PROVISIONING) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such page");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

/* UPS commands. Everything here is refused by ups_hid_command() unless the
 * attached UPS's descriptor actually carries the usage, so a request for a
 * self-test on a UPS that has none is a 501 rather than a silent no-op. */
/* NUT's own instcmd names, so the HTTP API and the NUT server speak one
 * vocabulary and the dispatch on 3493 is a lookup rather than a translation.
 * battery.charge.low and battery.date are NUT read-write VARIABLES rather than
 * commands; they are accepted here too because this API has no SET VAR. */
static const struct { const char *name; ups_cmd_t cmd; bool takes_arg; } CMDS[] = {
    { "test.battery.start.quick", UPS_CMD_TEST_QUICK,     false },
    { "test.battery.start.deep",  UPS_CMD_TEST_DEEP,      false },
    { "test.battery.stop",        UPS_CMD_TEST_ABORT,     false },
    { "beeper.disable",           UPS_CMD_BEEPER_DISABLE, false },
    { "beeper.enable",            UPS_CMD_BEEPER_ENABLE,  false },
    { "beeper.mute",              UPS_CMD_BEEPER_MUTE,    false },
    { "battery.charge.low",       UPS_CMD_LOWBATT_LIMIT,  true  },
    { "load.off",                 UPS_CMD_LOAD_OFF,       true  },
    { "battery.date",             UPS_CMD_BATTERY_DATE,   true  },
};

/* The number a command was sent with: true and *out when it is a whole number
 * an int32_t holds, false for none, NaN, a fraction or anything out of range.
 * Compiled on the host by tools/test/test_cmd_arg.py. */
static bool cmd_arg(bool is_number, double v, int32_t *out)
{
    if (!is_number || v != v || v < -2147483648.0 || v > 2147483647.0) return false;
    if (v != (double)(int32_t)v) return false;
    *out = (int32_t)v;
    return true;
}

static esp_err_t post_cmd(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[160];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not JSON");
        return ESP_FAIL;
    }
    const cJSON *jc = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    const cJSON *ja = cJSON_GetObjectItemCaseSensitive(root, "arg");
    /* A command that takes a number gets one or is refused. A missing one used
     * to run as 0, and the page sends exactly that for an emptied box (NaN
     * goes out as null): a 0 % low-battery limit, or the outlets cut with no
     * delay. The range test also keeps the cast below defined. */
    int32_t arg = 0;
    bool arg_ok = cmd_arg(cJSON_IsNumber(ja), cJSON_IsNumber(ja) ? ja->valuedouble : 0.0, &arg);

    esp_err_t err = ESP_ERR_INVALID_ARG;
    bool need_number = false;
    const char *name = cJSON_IsString(jc) ? jc->valuestring : "";
    for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++) {
        if (strcmp(name, CMDS[i].name) != 0) continue;
        if (CMDS[i].takes_arg && !arg_ok) { need_number = true; break; }
        if (!CMDS[i].takes_arg) arg = 0;
        ESP_LOGI(TAG, "command %s arg %ld", name, (long)arg);
        err = ups_hid_command(CMDS[i].cmd, arg);
        break;
    }
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    }
    const char *why = "the UPS refused it";
    if (err == ESP_ERR_NOT_SUPPORTED)      why = "this UPS does not support that";
    else if (err == ESP_ERR_INVALID_STATE) why = "no UPS is attached";
    else if (need_number)                  why = "a whole number is required";
    else if (err == ESP_ERR_INVALID_ARG)   why = "unknown command";
    else if (err == ESP_ERR_TIMEOUT)       why = "the UPS did not answer";
    else if (err == ESP_ERR_NOT_ALLOWED)   why = "a deep test needs a fully charged battery (100 %)";

    char out[128];
    int n = snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"%s\"}", why);
    return httpd_resp_send(req, out, n);
}

/* The raw report descriptor, exactly as the UPS returned it.
 *
 * Served as a file rather than as JSON so that
 *     curl -O http://ups-esp32-XXXX.local/api/descriptor
 * produces a capture byte-identical to the ones under captures/, which
 * tools/decode-hid.py already reads. This firmware's parsing is generic by
 * design, and a descriptor it handles badly is the only useful bug report. */
static esp_err_t get_descriptor(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    uint8_t *desc = NULL;
    size_t len = ups_hid_report_descriptor(&desc);
    if (!len) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no UPS attached");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"report-descriptor.bin\"");
    esp_err_t sent = httpd_resp_send(req, (const char *)desc, len);
    free(desc);
    return sent;
}

/* What the board and an APC Smart-UPS said to each other over Modbus
 * (ups_hid_modbus_json), as a file a tester can send back:
 *     curl -o modbus.json http://ups-esp32-XXXX.local/api/modbus
 * No Smart-UPS with Modbus has been tested here, so this is how its raw
 * registers get checked against NUT's reading of the same unit. */
#define MODBUS_JSON_MAX 8192
static esp_err_t get_modbus(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    char *buf = malloc(MODBUS_JSON_MAX);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    size_t n = ups_hid_modbus_json(buf, MODBUS_JSON_MAX);
    if (!n) {
        free(buf);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "capture too large");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"modbus.json\"");
    esp_err_t err = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return err;
}

/* The offered release's abridged notes, for the update card. A route of its
 * own rather than part of /api/status: it is up to a kilobyte, it changes only
 * when a check finds something new, and the page fetches it once per release
 * rather than every three seconds. Built with cJSON because the text is a
 * person's, from a tag message, and may hold anything. */
static esp_err_t get_ota_notes(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    __typeof__(s_scratch.notes) *const S = &s_scratch.notes;   /* under s_req_lock */
    ota_get_notes(S->tag, sizeof(S->tag), S->url, sizeof(S->url), S->notes, sizeof(S->notes));

    cJSON *root = cJSON_CreateObject();
    cJSON *items = root ? cJSON_AddArrayToObject(root, "notes") : NULL;
    char *out = NULL;
    if (items) {
        cJSON_AddStringToObject(root, "tag", S->tag);
        cJSON_AddStringToObject(root, "url", S->url);
        for (char *line = S->notes, *next; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = '\0';
            cJSON_AddItemToArray(items, cJSON_CreateString(line));
        }
        out = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    if (!out) return httpd_resp_send(req, "{\"tag\":\"\",\"url\":\"\",\"notes\":[]}",
                                     HTTPD_RESP_USE_STRLEN);
    esp_err_t err = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    cJSON_free(out);
    return err;
}

static esp_err_t post_ota_check(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    /* Check in too: if the project has moved this board to another tier or
     * named a release for it, the reply says so and triggers its own check. */
    fleet_checkin_soon();
    esp_err_t err = ota_check();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, err == ESP_OK ? "{\"ok\":true}"
                           : "{\"ok\":false,\"error\":\"busy\"}",
                           HTTPD_RESP_USE_STRLEN);
}

/* The owner keeps the new image now instead of waiting out its trial
 * (GitHub #25): a restart on trial goes back to the old version, and the
 * settings that need one would otherwise quietly undo the update. */
static esp_err_t post_ota_keep(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    esp_err_t err = ota_keep();
    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    char out[112];
    if (err == ESP_ERR_INVALID_STATE && ota_keep_in_s() > 0) {
        snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"give it %lu more seconds first\"}",
                 (unsigned long)ota_keep_in_s());
    } else if (err == ESP_ERR_INVALID_STATE) {
        strlcpy(out, "{\"ok\":false,\"error\":\"not ready yet, try again in a moment\"}", sizeof(out));
    } else {
        strlcpy(out, "{\"ok\":false,\"error\":\"could not mark this version as kept\"}", sizeof(out));
    }
    return httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
}

/* Installing writes the other slot and leaves the running image alone, so this
 * is safe to trigger and only takes effect on the reboot that follows. */
static esp_err_t post_ota_install(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    esp_err_t err = ota_install();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, err == ESP_OK ? "{\"ok\":true}"
                           : "{\"ok\":false,\"error\":\"busy\"}",
                           HTTPD_RESP_USE_STRLEN);
}

/* Install from a file: the request body is the image (the release asset the
 * board would download), streamed through ota_upload_*() so it is never held
 * in RAM. For a board with no internet access (GitHub #19). A login is
 * required, as for every change: may_write() refuses outright on a board with
 * none, so nobody on the LAN can push a file to an unclaimed board. The image
 * gets the same gates as a pulled update (ota.h), the signature included.
 *
 * If the board refuses the file partway (wrong board), the rest of the body is
 * read and dropped so the browser gets the reason rather than a reset
 * connection. A sender that stops sending is given up after ~10 s of
 * silence, and the whole transfer after 3 minutes. */
#define UPLOAD_CHUNK      4096
#define UPLOAD_IDLE_TRIES 5                     /* recv_wait_timeout is 2 s */
#define UPLOAD_MAX_US     (180LL * 1000000)

static esp_err_t upload_reply(httpd_req_t *req, bool ok, const char *why)
{
    /* Both strings come from outside: the version is read from the uploaded
     * file's own descriptor. jesc() as everywhere (test_json_escape.py). */
    char out[256], e[128];
    if (ok) {
        ota_status_t st;
        ota_get(&st);
        snprintf(out, sizeof(out), "{\"ok\":true,\"version\":\"%s\"}", jesc(st.latest, e, sizeof(e)));
    } else {
        snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"%s\"}", jesc(why, e, sizeof(e)));
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t post_ota_upload(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char why[112] = "";
    size_t total = req->content_len;
    if (ota_upload_begin(total, why, sizeof(why)) != ESP_OK) {
        ota_upload_end(false, NULL, 0);          /* releases, if begin got that far */
        httpd_resp_set_hdr(req, "Connection", "close");
        upload_reply(req, false, why[0] ? why : "could not start");
        return ESP_FAIL;                         /* close: the body was not read */
    }
    char *buf = malloc(UPLOAD_CHUNK);
    size_t left = total;
    bool ok = buf != NULL, refused = false;
    int idle = 0;
    int64_t deadline = esp_timer_get_time() + UPLOAD_MAX_US;
    while (left > 0 && buf) {
        int n = httpd_req_recv(req, buf, left < UPLOAD_CHUNK ? left : UPLOAD_CHUNK);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++idle < UPLOAD_IDLE_TRIES &&
            esp_timer_get_time() < deadline) continue;
        if (n <= 0 || esp_timer_get_time() >= deadline) { ok = false; break; }
        idle = 0;
        left -= (size_t)n;
        if (!refused && ota_upload_write(buf, (size_t)n, why, sizeof(why)) != ESP_OK) {
            refused = true;                       /* keep reading, drop the rest */
        }
    }
    free(buf);
    esp_err_t e = ota_upload_end(ok && !refused && left == 0, why, sizeof(why));
    if (left) httpd_resp_set_hdr(req, "Connection", "close");
    upload_reply(req, e == ESP_OK, why[0] ? why : "the upload did not complete; nothing was installed");
    return left ? ESP_FAIL : ESP_OK;
}

/* Turns the periodic CHECK on or off. There is deliberately no equivalent for
 * installing: that always needs a person, so there is nothing to configure. */
/* {"enabled":bool,"stats":bool}: the owner's fleet reporting choices. */
static esp_err_t post_fleet(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[96];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */

    cJSON *root = cJSON_Parse(body);
    const cJSON *en = root ? cJSON_GetObjectItemCaseSensitive(root, "enabled") : NULL;
    const cJSON *st = root ? cJSON_GetObjectItemCaseSensitive(root, "stats") : NULL;
    esp_err_t err = (cJSON_IsBool(en) && cJSON_IsBool(st))
                    ? fleet_set(cJSON_IsTrue(en), cJSON_IsTrue(st))
                    : ESP_ERR_INVALID_ARG;
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, err == ESP_OK ? "{\"ok\":true}"
                           : "{\"ok\":false,\"error\":\"bad request\"}",
                           HTTPD_RESP_USE_STRLEN);
}

/* "Send my UPS info": the owner's one-click report of a UPS that does not
 * work. Returns at once; /api/status carries fleet.desc, how it went. */
static esp_err_t post_fleet_descriptor(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    if (!ups_hid_report_descriptor(NULL)) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"no UPS attached\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    fleet_send_descriptor();
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* The address: what is stored, what is in use, and whether a fixed address
 * failed its gateway check this session. */
static esp_err_t get_network(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    __typeof__(s_scratch.network) *const S = &s_scratch.network;   /* under s_req_lock */
    netmgr_ipcfg_t c, cur;
    bool fell_back;
    netmgr_ipcfg_get(&c, &fell_back);
    netmgr_ipcfg_current(&cur);
    int n = snprintf(S->out, sizeof(S->out),
             "{\"static\":%s,\"ip\":\"%s\",\"mask\":\"%s\",\"gw\":\"%s\",\"dns\":\"%s\","
             "\"fell_back\":%s,\"current\":{\"static\":%s,\"ip\":\"%s\",\"mask\":\"%s\","
             "\"gw\":\"%s\",\"dns\":\"%s\"},\"ip6\":%s,\"ip6_routed\":%s,"
             "\"ip6_routed_active\":%s,\"ip6_addrs\":[",
             c.is_static ? "true" : "false", jesc(c.ip, S->a, sizeof(S->a)), jesc(c.mask, S->b, sizeof(S->b)),
             jesc(c.gw, S->d, sizeof(S->d)), jesc(c.dns, S->e, sizeof(S->e)), fell_back ? "true" : "false",
             cur.is_static ? "true" : "false", jesc(cur.ip, S->f, sizeof(S->f)),
             jesc(cur.mask, S->g, sizeof(S->g)), jesc(cur.gw, S->h, sizeof(S->h)), jesc(cur.dns, S->i, sizeof(S->i)),
             netmgr_ip6_enabled() ? "true" : "false", netmgr_ip6_routed() ? "true" : "false",
             netmgr_ip6_routed_active() ? "true" : "false");
    /* The addresses only lwIP wrote: hex digits, colons and dots. */
    netmgr_ip6_addr_t v6[4];
    int k = netmgr_ip6_addrs(v6, 4);
    for (int j = 0; j < k && n > 0 && n < (int)sizeof(S->out); j++) {
        n += snprintf(S->out + n, sizeof(S->out) - n, "%s{\"addr\":\"%s\",\"scope\":\"%s\"}",
                      j ? "," : "", v6[j].addr, v6[j].scope);
    }
    if (n > 0 && n < (int)sizeof(S->out)) snprintf(S->out + n, sizeof(S->out) - n, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, S->out, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t post_network(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[256];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */
    cJSON *root = cJSON_Parse(body);
    netmgr_ipcfg_t c;
    char why[80] = "not JSON";
    bool keep = keep_asked(root);
    bool ok = root && ipcfg_from_json(root, &c, why, sizeof(why)) &&
              !keep_early(keep, why, sizeof(why)) &&
              netmgr_ipcfg_set(&c, why, sizeof(why)) == ESP_OK;
    cJSON_Delete(root);
    if (!ok) return send_err(req, why);
    keep_now(keep);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true,\"restarting\":true}", HTTPD_RESP_USE_STRLEN);
}

/* {"ip6":bool}: IPv4 only, or IPv4 + IPv6. Store and restart: the sockets
 * and the interface take it at start. */
static esp_err_t post_ipv6(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[64];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;
    cJSON *root = cJSON_Parse(body);
    const cJSON *v = root ? cJSON_GetObjectItemCaseSensitive(root, "ip6") : NULL;
    const cJSON *r = root ? cJSON_GetObjectItemCaseSensitive(root, "routed") : NULL;
    bool bad = (!v && !r) || (v && !cJSON_IsBool(v)) || (r && !cJSON_IsBool(r));
    bool on = cJSON_IsTrue(v), routed = cJSON_IsTrue(r);
    bool keep = keep_asked(root);
    cJSON_Delete(root);
    if (bad) return send_err(req, "ip6 and routed must be true or false");
    char early[80];
    if (v && on != netmgr_ip6_enabled() && keep_early(keep, early, sizeof(early))) {
        return send_err(req, early);
    }
    /* "Answer IPv6 from other networks" (GitHub #20): only with a login and
     * IPv6 on; takes effect at once. */
    if (r) {
        if (routed && !auth_enabled()) return send_err(req, "set a login first");
        if (routed && !(v ? on : netmgr_ip6_enabled())) return send_err(req, "turn IPv6 on first");
        if (netmgr_ip6_routed_set(routed) != ESP_OK) return send_err(req, "could not save the setting");
    }
    httpd_resp_set_type(req, "application/json");
    if (!v || on == netmgr_ip6_enabled()) {
        return httpd_resp_send(req, "{\"ok\":true,\"restarting\":false}", HTTPD_RESP_USE_STRLEN);
    }
    if (netmgr_ip6_set(on) != ESP_OK) return send_err(req, "could not save the setting");
    keep_now(keep);
    return httpd_resp_send(req, "{\"ok\":true,\"restarting\":true}", HTTPD_RESP_USE_STRLEN);
}

/* The board and UPS names: {"host","ups"} as stored ("" = the default),
 * the defaults, and what is in use now. */
static esp_err_t get_names(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    __typeof__(s_scratch.names) *const S = &s_scratch.names;   /* under s_req_lock */
    char h[NETMGR_NAME_MAX + 1], u[NETMGR_NAME_MAX + 1];
    netmgr_names_get(h, sizeof(h), u, sizeof(u));
    snprintf(S->out, sizeof(S->out),
             "{\"host\":\"%s\",\"ups\":\"%s\",\"default_host\":\"%s\",\"default_ups\":\"ups\","
             "\"host_now\":\"%s\",\"ups_now\":\"%s\"}",
             h, u, netmgr_default_hostname(), netmgr_hostname(), netmgr_ups_name());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, S->out, HTTPD_RESP_USE_STRLEN);
}

/* POST /api/nut {"estimate":true|false}: whether NUT sends watts worked out
 * from load and rating when the UPS does not measure them. */
static esp_err_t post_nut(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[48];
    cJSON *root = read_json(req, body, sizeof(body));
    if (!root) return ESP_FAIL;
    const cJSON *e = cJSON_GetObjectItemCaseSensitive(root, "estimate");
    bool valid = cJSON_IsBool(e);
    bool on = cJSON_IsTrue(e);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    if (!valid) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"expected {\\\"estimate\\\":true|false}\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NUT_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NUT_NVS_EST_W, on ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"could not save the setting\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    nut_server_set_estimate_watts(on);
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
/* POST /api/serial {"on":true|false}: read a UPS through a USB-to-serial
 * adapter. An adapter already plugged in has the port power-cycled, so it is
 * opened, or let go, now. A UPS on USB is not touched. */
static esp_err_t post_serial(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[48];
    cJSON *root = read_json(req, body, sizeof(body));
    if (!root) return ESP_FAIL;
    const cJSON *e = cJSON_GetObjectItemCaseSensitive(root, "on");
    bool valid = cJSON_IsBool(e);
    bool on = cJSON_IsTrue(e);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    if (!valid) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"expected {\\\"on\\\":true|false}\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(UPS_SER_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, UPS_SER_NVS_ON, on ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"could not save the setting\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    ups_hid_serial_t was;
    ups_hid_serial_get(&was);
    ups_hid_serial_set(on);
    if (on != was.on && was.state != UPS_SER_NONE && ups_hid_recover() != ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":true,\"replug\":true}", HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}
#endif

/* {"host","ups"}: either may be "" for the default. Stores and restarts. The
 * names are checked (netmgr_name.h) to characters that need no JSON escape. */
static esp_err_t post_names(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[160];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */
    cJSON *root = cJSON_Parse(body);
    char why[96] = "not JSON";
    bool ok = false, keep = false;
    if (root) {
        const cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "host");
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "ups");
        keep = keep_asked(root);
        if ((h && !cJSON_IsString(h)) || (u && !cJSON_IsString(u))) {
            strlcpy(why, "names must be text", sizeof(why));
        } else if (keep_early(keep, why, sizeof(why))) {
            /* why is set */
        } else {
            char cur_h[NETMGR_NAME_MAX + 1], cur_u[NETMGR_NAME_MAX + 1];
            netmgr_names_get(cur_h, sizeof(cur_h), cur_u, sizeof(cur_u));
            /* An absent field keeps what is stored. */
            ok = netmgr_names_set(h ? h->valuestring : cur_h, u ? u->valuestring : cur_u,
                                  why, sizeof(why)) == ESP_OK;
        }
    }
    cJSON_Delete(root);
    if (!ok) return send_err(req, why);
    keep_now(keep);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true,\"restarting\":true}", HTTPD_RESP_USE_STRLEN);
}

/* Battery dates (GitHub #7): {"fitted":"YYYY-MM-DD"|"", "years":N,
 * "due":"YYYY-MM-DD"|""}. Each field is optional: absent leaves it, "" clears
 * a date. The fitted date is kept here only for a UPS that has none of its
 * own; for one that does, the page writes it to the UPS (battery.date). */
static esp_err_t post_battery(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[160];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */
    cJSON *root = cJSON_Parse(body);
    char why[96] = "not JSON";
    bool ok = false;
    if (root) {
        const cJSON *f = cJSON_GetObjectItemCaseSensitive(root, "fitted");
        const cJSON *y = cJSON_GetObjectItemCaseSensitive(root, "years");
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "due");
        if ((f && !cJSON_IsString(f)) || (u && !cJSON_IsString(u)) || (y && !cJSON_IsNumber(y))) {
            strlcpy(why, "dates must be text and years a number", sizeof(why));
        } else if (y && (y->valuedouble != (int)y->valuedouble)) {
            strlcpy(why, "years must be a whole number", sizeof(why));
        } else {
            ups_data_t d;
            ups_hid_get(&d);
            if (!d.attached) strlcpy(why, "no UPS attached", sizeof(why));
            else ok = battdate_set(&d, f ? f->valuestring : NULL, y ? (int)y->valuedouble : -1,
                                   u ? u->valuestring : NULL, why, sizeof(why)) == ESP_OK;
        }
    }
    cJSON_Delete(root);
    if (!ok) return send_err(req, why);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* Everything about the board itself, for the page's Debug card: what a test
 * board sends the fleet (fleet_diag) plus what only makes sense locally. */
/* Every NUT variable NUT's own table found on this UPS (ups_vartab.h), with
 * its current value: what a NUT client sees beyond the page's own cards.
 * {"table":"apc","vars":[["battery.type","PbAc"],...]}. */
static esp_err_t get_vars(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = root ? cJSON_AddArrayToObject(root, "vars") : NULL;
    char *out = NULL;
    if (arr) {
        cJSON_AddStringToObject(root, "table", ups_hid_var_table());
        size_t n = ups_hid_var_count();
        for (size_t i = 0; i < n; i++) {
            const char *name;
            char v[40];
            if (!ups_hid_var_get(i, &name, v, sizeof(v))) continue;
            cJSON *pair = cJSON_CreateArray();
            if (!pair) break;
            cJSON_AddItemToArray(pair, cJSON_CreateString(name));
            cJSON_AddItemToArray(pair, cJSON_CreateString(v));
            cJSON_AddItemToArray(arr, pair);
        }
        out = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    if (!out) return httpd_resp_send(req, "{\"table\":\"\",\"vars\":[]}", HTTPD_RESP_USE_STRLEN);
    esp_err_t err = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    cJSON_free(out);
    return err;
}

static esp_err_t get_debug(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    cJSON *o = fleet_diag();
    if (!o) o = cJSON_CreateObject();
    if (!o) { httpd_resp_send_500(req); return ESP_FAIL; }
    uint8_t mac[6];
    char s[40];
    esp_read_mac(mac, BOARD_ID_MAC_TYPE);
    snprintf(s, sizeof(s), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    cJSON_AddStringToObject(o, "mac", s);
    cJSON_AddNumberToObject(o, "cpu_mhz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    cJSON_AddNumberToObject(o, "tasks", uxTaskGetNumberOfTasks());
    /* The least stack this server's task has had left, in bytes: the one
     * answering, so over HTTPS it is the HTTPS server's. What its size was
     * set by. */
    cJSON_AddNumberToObject(o, "stack_left", uxTaskGetStackHighWaterMark(NULL));
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(o, "reset_reason", esp_reset_reason());
    cJSON_AddStringToObject(o, "last_crash", crashlog_last());
    /* The UPS link log (ups_hid.h), oldest first: [seconds since boot,
     * event, a, b, repeats]. Here only, never in the check-in. */
    {
        ups_link_event_t ev[UPS_LINK_LOG_N];
        size_t n = ups_hid_link_log(ev, UPS_LINK_LOG_N);
        cJSON *arr = cJSON_AddArrayToObject(o, "ups_log");
        for (size_t i = 0; arr && i < n; i++) {
            const double v[5] = { ev[i].t_s, ev[i].code, ev[i].a, ev[i].b, ev[i].rep };
            cJSON *e = cJSON_CreateDoubleArray(v, 5);
            if (!e) break;
            cJSON_AddItemToArray(arr, e);
        }
    }
    /* The control requests that got stuck (ups_hid.h), oldest first:
     * [seconds since boot, bmRequestType, bRequest, wValue, wIndex, wLength,
     *  answered since attach, ms since the previous request, ms since the last
     *  interrupt report, ms to the next one, seconds until it came back]. */
    {
        ups_stuck_req_t st[UPS_STUCK_N];
        size_t n = ups_hid_stuck_log(st, UPS_STUCK_N);
        cJSON *arr = cJSON_AddArrayToObject(o, "ups_stuck");
        for (size_t i = 0; arr && i < n; i++) {
            const double v[12] = { st[i].t_s, st[i].bmRequestType, st[i].bRequest,
                                   st[i].wValue, st[i].wIndex, st[i].wLength,
                                   st[i].answered, st[i].gap_ms, st[i].ir_before_ms,
                                   st[i].ir_after_ms, st[i].back_s, st[i].cancelled };
            cJSON *e = cJSON_CreateDoubleArray(v, 12);
            if (!e) break;
            cJSON_AddItemToArray(arr, e);
        }
    }
    nvs_stats_t ns;
    if (nvs_get_stats(NULL, &ns) == ESP_OK) {
        snprintf(s, sizeof(s), "%u of %u entries", (unsigned)ns.used_entries,
                 (unsigned)ns.total_entries);
        cJSON_AddStringToObject(o, "nvs", s);
    }
    netmgr_ipcfg_t c;
    netmgr_ipcfg_current(&c);
    cJSON_AddStringToObject(o, "mask", c.mask);
    cJSON_AddStringToObject(o, "gw", c.gw);
    cJSON_AddStringToObject(o, "dns", c.dns);
    cJSON_AddBoolToObject(o, "ip_fixed", c.is_static);
    cJSON_AddStringToObject(o, "ssid", netmgr_ssid());
    cJSON_AddNumberToObject(o, "rssi", netmgr_rssi());
    ota_status_t ot;
    ota_get(&ot);
    cJSON_AddStringToObject(o, "tier", ota_channel_name(ot.channel));
    cJSON_AddStringToObject(o, "tier_target", ot.target);
    /* ota_rc is already in fleet_diag()'s part. Diagnostic logs: on for
     * release-candidate and test boards (diaglog.h); -1 = none sent yet. */
    cJSON_AddBoolToObject(o, "diag_logs", diaglog_enabled());
    cJSON_AddNumberToObject(o, "diag_logs_ago_s", diaglog_last_upload_ago_s());
    if (outputs_available()) {
        cJSON_AddNumberToObject(o, "out_levels", outputs_levels());
        cJSON_AddNumberToObject(o, "out_boot", outputs_boot_levels());
    }
    cJSON_AddBoolToObject(o, "auto_install", ot.auto_install);
    fleet_status_t f;
    fleet_get(&f);
    cJSON_AddNumberToObject(o, "checkins", f.sent);
    cJSON_AddNumberToObject(o, "last_checkin_s_ago",
                            f.last_ok_s < 0 ? -1 : (double)(esp_timer_get_time() / 1000000 - f.last_ok_s));
    char *js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!js) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, js, HTTPD_RESP_USE_STRLEN);
    free(js);
    return err;
}

static esp_err_t post_ota_auto(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[64];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */

    /* {"enabled":bool} is the daily check; {"rc":bool} is "offer release
     * candidates" (GitHub #23). One route for both: the route table is full. */
    cJSON *root = cJSON_Parse(body);
    const cJSON *en = root ? cJSON_GetObjectItemCaseSensitive(root, "enabled") : NULL;
    const cJSON *rc = root ? cJSON_GetObjectItemCaseSensitive(root, "rc") : NULL;
    esp_err_t err = cJSON_IsBool(en) ? ota_set_auto_check(cJSON_IsTrue(en))
                  : cJSON_IsBool(rc) ? ota_set_rc_opt(cJSON_IsTrue(rc))
                                     : ESP_ERR_INVALID_ARG;
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, err == ESP_OK ? "{\"ok\":true}"
                           : "{\"ok\":false,\"error\":\"bad request\"}",
                           HTTPD_RESP_USE_STRLEN);
}

#if CONFIG_UPSA_TAILSCALE
/* Tailscale settings: {"enabled":bool, "key":"tskey-...", "forget":bool}.
 * key is optional -- omitted or "" keeps the stored one, so the switch can be
 * flipped without pasting the key again, and the page never needs it back.
 * Behind the login (may_write) like every other change. Written before the
 * login existed, this took an auth key from anyone on the LAN -- enough to
 * join the board to someone else's tailnet. */
static esp_err_t post_tailscale(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[256];
    int got = read_body(req, body, sizeof(body));
    if (got < 0) return ESP_FAIL;               /* the error has been sent */

    cJSON *root = cJSON_Parse(body);
    /* The body held the key; it has been parsed and is not needed again. */
    memset(body, 0, sizeof(body));
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not JSON");
        return ESP_FAIL;
    }
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    const cJSON *key = cJSON_GetObjectItemCaseSensitive(root, "key");
    const cJSON *forget = cJSON_GetObjectItemCaseSensitive(root, "forget");

    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (cJSON_IsBool(en)) {
        err = tailnet_configure(cJSON_IsTrue(en),
                                cJSON_IsString(key) ? key->valuestring : NULL,
                                cJSON_IsTrue(forget));
    }
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    if (err == ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send(req,
        err == ESP_ERR_INVALID_ARG
          ? "{\"ok\":false,\"error\":\"that does not look like a Tailscale auth key (tskey-...)\"}"
          : "{\"ok\":false,\"error\":\"could not save the setting\"}",
        HTTPD_RESP_USE_STRLEN);
}
#endif

/* SNMP settings and counters. The community is never sent back: like the
 * Tailscale key, the page only learns whether one is saved. */
static esp_err_t get_snmp(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    __typeof__(s_scratch.snmp) *const S = &s_scratch.snmp;   /* under s_req_lock */
    snmp_cfg_t c;
    snmp_status_t st;
    snmp_get_cfg(&c);
    snmp_get_status(&st);
    char h[40], l[136], k[136];
    snprintf(S->out, sizeof(S->out),
             "{\"agent\":%s,\"traps\":%s,\"community_set\":%s,\"trap_host\":\"%s\",\"trap_port\":%u,"
             "\"location\":\"%s\",\"contact\":\"%s\",\"listening\":%s,\"answered\":%lu,"
             "\"bad_community\":%lu,\"rate_limited\":%lu,\"traps_sent\":%lu,\"trap_errors\":%lu}",
             c.agent ? "true" : "false", c.traps ? "true" : "false",
             c.community[0] ? "true" : "false", jesc(c.trap_host, h, sizeof(h)), c.trap_port,
             jesc(c.location, l, sizeof(l)), jesc(c.contact, k, sizeof(k)),
             st.listening ? "true" : "false", (unsigned long)st.agent.answered,
             (unsigned long)st.agent.bad_community, (unsigned long)st.rate_limited,
             (unsigned long)st.traps_sent, (unsigned long)st.trap_errors);
    memset(&c, 0, sizeof(c));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, S->out, HTTPD_RESP_USE_STRLEN);
}

static void copy_str(const cJSON *root, const char *key, char *dst, size_t cap, bool *too_long)
{
    const char *v = jstr(root, key);
    if (!v) return;
    if (strlen(v) >= cap) *too_long = true;
    else strlcpy(dst, v, cap);
}

/* {agent, traps, community, trap_host, trap_port, location, contact}: every
 * field optional, an absent or empty community keeps the saved one. */
static esp_err_t post_snmp(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[512];
    cJSON *root = read_json(req, body, sizeof(body));
    memset(body, 0, sizeof(body));             /* it held the community */
    if (!root) return ESP_FAIL;
    snmp_cfg_t c;
    snmp_get_cfg(&c);
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(root, "agent");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "traps");
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(root, "trap_port");
    if (cJSON_IsBool(a)) c.agent = cJSON_IsTrue(a);
    if (cJSON_IsBool(t)) c.traps = cJSON_IsTrue(t);
    bool too_long = false, bad_port = false;
    const char *comm = jstr(root, "community");
    if (comm && comm[0]) {
        if (strlen(comm) >= sizeof(c.community)) too_long = true;
        else strlcpy(c.community, comm, sizeof(c.community));
    }
    copy_str(root, "trap_host", c.trap_host, sizeof(c.trap_host), &too_long);
    copy_str(root, "location", c.location, sizeof(c.location), &too_long);
    copy_str(root, "contact", c.contact, sizeof(c.contact), &too_long);
    if (port) {
        if (cJSON_IsNumber(port) && port->valuedouble >= 1 && port->valuedouble <= 65535 &&
            port->valuedouble == (double)(int)port->valuedouble) c.trap_port = (uint16_t)port->valueint;
        else bad_port = true;
    }
    cJSON_Delete(root);

    char why[120] = "";
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (too_long) strlcpy(why, "a field is too long", sizeof(why));
    else if (bad_port) strlcpy(why, "the trap port must be 1 to 65535", sizeof(why));
    else err = snmp_set_cfg(&c, why, sizeof(why));
    memset(&c, 0, sizeof(c));
    if (err != ESP_OK) return send_err(req, why[0] ? why : "could not save the settings");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t post_snmp_test(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char why[96] = "";
    if (snmp_send_test(why, sizeof(why)) != ESP_OK) return send_err(req, why);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* ---- Outputs (the expansion header's four pins) ---------------------------
 * GET: the settings, each output's state and the press log. POST: either the
 * settings ({mqtt_control, outputs:[{n, mode, name, active_low, restore,
 * pulse_ms}]}, every field optional) or an action ({n, on} for a Switch,
 * {n, press:true} for a Button). One route for both keeps the table small. */
static esp_err_t get_outputs(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    out_cfg_t c;
    outputs_get_cfg(&c);
    const size_t cap = 4096;
    char *out = malloc(cap);
    out_log_t *lg = malloc(sizeof(out_log_t) * OUT_LOG_N);
    if (!out || !lg) {
        free(out);
        free(lg);
        return send_err(req, "out of memory");
    }
    size_t o = (size_t)snprintf(out, cap, "{\"available\":%s,\"mqtt_control\":%s,\"outputs\":[",
                                outputs_available() ? "true" : "false", c.mqtt_control ? "true" : "false");
    for (int i = 0; i < OUT_N && o < cap; i++) {
        char nm[OUT_NAME_MAX * 2];
        o += (size_t)snprintf(out + o, cap - o,
                              "%s{\"n\":%d,\"pin\":%d,\"gpio\":%d,\"mode\":\"%s\",\"name\":\"%s\","
                              "\"active_low\":%s,\"restore\":%s,\"pulse_ms\":%u,\"on\":%s}",
                              i ? "," : "", i + 1, outputs_header_pin(i), outputs_gpio(i),
                              out_mode_name(c.pin[i].mode), jesc(c.pin[i].name, nm, sizeof(nm)),
                              c.pin[i].active_low ? "true" : "false", c.pin[i].restore ? "true" : "false",
                              c.pin[i].pulse_ms, outputs_is_on(i) ? "true" : "false");
    }
    int n = outputs_log(lg, OUT_LOG_N);
    if (o < cap) o += (size_t)snprintf(out + o, cap - o, "],\"log\":[");
    for (int k = 0; k < n && o < cap; k++) {
        o += (size_t)snprintf(out + o, cap - o, "%s[%lu,%lld,%d,%d,\"%s\",%d]", k ? "," : "",
                              (unsigned long)lg[k].up_s, (long long)lg[k].epoch, lg[k].idx + 1,
                              lg[k].act, out_src_name(lg[k].src), lg[k].ok);
    }
    if (o < cap) o += (size_t)snprintf(out + o, cap - o, "],\"uptime_s\":%lu}",
                                      (unsigned long)(esp_timer_get_time() / 1000000));
    free(lg);
    if (o >= cap) {
        free(out);
        return send_err(req, "too much to send");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, out, (ssize_t)o);
    free(out);
    return err;
}

static esp_err_t post_outputs(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[1024];
    cJSON *root = read_json(req, body, sizeof(body));
    if (!root) return ESP_FAIL;
    char why[160] = "";
    esp_err_t err = ESP_OK;
    const cJSON *jn = cJSON_GetObjectItemCaseSensitive(root, "n");
    if (cJSON_IsNumber(jn)) {
        /* An action. */
        int i = jn->valueint - 1;
        const cJSON *on = cJSON_GetObjectItemCaseSensitive(root, "on");
        const cJSON *press = cJSON_GetObjectItemCaseSensitive(root, "press");
        if (cJSON_IsBool(on)) err = outputs_set(i, cJSON_IsTrue(on), OUT_SRC_PAGE, why, sizeof(why));
        else if (cJSON_IsTrue(press)) err = outputs_press(i, OUT_SRC_PAGE, why, sizeof(why));
        else { err = ESP_ERR_INVALID_ARG; strlcpy(why, "say on or press", sizeof(why)); }
    } else {
        /* Settings. */
        out_cfg_t c;
        outputs_get_cfg(&c);
        const cJSON *mc = cJSON_GetObjectItemCaseSensitive(root, "mqtt_control");
        if (cJSON_IsBool(mc)) c.mqtt_control = cJSON_IsTrue(mc);
        const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "outputs");
        const cJSON *it;
        cJSON_ArrayForEach(it, arr) {
            const cJSON *n = cJSON_GetObjectItemCaseSensitive(it, "n");
            if (!cJSON_IsNumber(n) || n->valueint < 1 || n->valueint > OUT_N) {
                err = ESP_ERR_INVALID_ARG;
                strlcpy(why, "no such output", sizeof(why));
                break;
            }
            out_pin_cfg_t *p = &c.pin[n->valueint - 1];
            const char *mode = jstr(it, "mode");
            if (mode) {
                int m = out_mode_parse(mode);
                if (m < 0) { err = ESP_ERR_INVALID_ARG; strlcpy(why, "unknown mode", sizeof(why)); break; }
                p->mode = (uint8_t)m;
            }
            const char *name = jstr(it, "name");
            if (name) {
                if (strlen(name) >= sizeof(p->name)) {
                    err = ESP_ERR_INVALID_ARG;
                    strlcpy(why, "a name is too long", sizeof(why));
                    break;
                }
                strlcpy(p->name, name, sizeof(p->name));
            }
            const cJSON *al = cJSON_GetObjectItemCaseSensitive(it, "active_low");
            if (cJSON_IsBool(al)) p->active_low = cJSON_IsTrue(al);
            const cJSON *rs = cJSON_GetObjectItemCaseSensitive(it, "restore");
            if (cJSON_IsBool(rs)) p->restore = cJSON_IsTrue(rs);
            const cJSON *pm = cJSON_GetObjectItemCaseSensitive(it, "pulse_ms");
            if (pm) {
                if (!cJSON_IsNumber(pm) || pm->valuedouble < OUT_PULSE_MIN_MS ||
                    pm->valuedouble > OUT_PULSE_MAX_MS) {
                    err = ESP_ERR_INVALID_ARG;
                    strlcpy(why, "the press must be 0.1 to 10 seconds", sizeof(why));
                    break;
                }
                p->pulse_ms = (uint16_t)pm->valuedouble;
            }
        }
        if (err == ESP_OK) err = outputs_set_cfg(&c, why, sizeof(why));
    }
    cJSON_Delete(root);
    if (err != ESP_OK) return send_err(req, why[0] ? why : "could not do that");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* ---- MQTT ------------------------------------------------------------------
 * The password is never sent to the page: pass_set says whether one is saved. */
static esp_err_t get_mqtt(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    mqtt_cfg_t c;
    mqttlink_status_t st;
    mqttlink_get_cfg(&c);
    mqttlink_get_status(&st);
    char out[640], h[MQTT_HOST_MAX * 2], u[MQTT_USER_MAX * 2], e[136], b[MQTT_BASE_MAX * 2];
    snprintf(out, sizeof(out),
             "{\"enabled\":%s,\"discovery\":%s,\"host\":\"%s\",\"port\":%u,\"user\":\"%s\","
             "\"pass_set\":%s,\"connected\":%s,\"connects\":%lu,\"published\":%lu,\"commands\":%lu,"
             "\"last_error\":\"%s\",\"base\":\"%s\"}",
             c.enabled ? "true" : "false", c.discovery ? "true" : "false",
             jesc(c.host, h, sizeof(h)), c.port, jesc(c.user, u, sizeof(u)),
             c.pass[0] ? "true" : "false", st.connected ? "true" : "false",
             (unsigned long)st.connects, (unsigned long)st.published, (unsigned long)st.commands,
             jesc(st.last_error, e, sizeof(e)), jesc(st.base, b, sizeof(b)));
    memset(&c, 0, sizeof(c));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
}

/* {enabled, discovery, host, port, user, pass, clear_pass}: every field
 * optional; an absent or empty password keeps the saved one. */
static esp_err_t post_mqtt(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[512];
    cJSON *root = read_json(req, body, sizeof(body));
    memset(body, 0, sizeof(body));             /* it held the password */
    if (!root) return ESP_FAIL;
    mqtt_cfg_t c;
    mqttlink_get_cfg(&c);
    c.pass[0] = '\0';                          /* empty: keep the saved one */
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    const cJSON *di = cJSON_GetObjectItemCaseSensitive(root, "discovery");
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(root, "port");
    if (cJSON_IsBool(en)) c.enabled = cJSON_IsTrue(en);
    if (cJSON_IsBool(di)) c.discovery = cJSON_IsTrue(di);
    bool clear = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "clear_pass"));
    bool too_long = false, bad_port = false;
    copy_str(root, "host", c.host, sizeof(c.host), &too_long);
    copy_str(root, "user", c.user, sizeof(c.user), &too_long);
    copy_str(root, "pass", c.pass, sizeof(c.pass), &too_long);
    if (port) {
        if (cJSON_IsNumber(port) && port->valuedouble >= 1 && port->valuedouble <= 65535 &&
            port->valuedouble == (double)(int)port->valuedouble) c.port = (uint16_t)port->valueint;
        else bad_port = true;
    }
    cJSON_Delete(root);
    char why[120] = "";
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (too_long) strlcpy(why, "a field is too long", sizeof(why));
    else if (bad_port) strlcpy(why, "the port must be 1 to 65535", sizeof(why));
    else err = mqttlink_set_cfg(&c, clear, why, sizeof(why));
    memset(&c, 0, sizeof(c));
    if (err != ESP_OK) return send_err(req, why[0] ? why : "could not save the settings");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

#if CONFIG_UPSA_OUTAGE_LOG
/* The outage log, newest first. Streamed: up to a hundred outages. */
static esp_err_t get_outages(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    out_begin(req);
    outagelog_json_list(out_emit, NULL, 100);
    return out_end();
}

/* One outage's readings: /api/outages/samples?id=N. */
static esp_err_t get_outage_samples(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    char q[32], v[12];
    uint32_t id = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "id", v, sizeof(v)) == ESP_OK) {
        id = (uint32_t)strtoul(v, NULL, 10);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    out_begin(req);
    if (!outagelog_json_samples(id, out_emit, NULL)) {
        /* Nothing has gone out unless a whole buffer filled first, which a
         * refusal never does: it is decided before the first fragment. */
        if (s_out.failed) return ESP_FAIL;
        return send_err(req, "no such outage");
    }
    return out_end();
}

#if CONFIG_UPSA_HISTORY
/* Long history for the chart: /api/history?span=SECONDS&points=N. */
static esp_err_t get_history(httpd_req_t *req)
{
    if (!may_read(req)) return ESP_OK;
    char q[48], v[12];
    uint32_t span = 3600, points = 300;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "span", v, sizeof(v)) == ESP_OK) span = (uint32_t)strtoul(v, NULL, 10);
        if (httpd_query_key_value(q, "points", v, sizeof(v)) == ESP_OK) points = (uint32_t)strtoul(v, NULL, 10);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    out_begin(req);
    history_json(span, points, out_emit, NULL);
    return out_end();
}
#endif

/* Forget the outages recorded so far. Nothing is erased; see outagelog_clear(). */
static esp_err_t post_outages_clear(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    esp_err_t err = outagelog_clear();
    if (err != ESP_OK) return send_err(req, "could not clear the outage log");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}
#endif

static esp_err_t post_reboot(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    ESP_LOGW(TAG, "reboot requested over HTTP");
    vTaskDelay(pdMS_TO_TICKS(400));      /* let the reply leave first */
    esp_restart();
    return ESP_OK;
}

/* Not served here: a factory reset. Clearing the network is what makes a board
 * in a closet unreachable, so the only way to ask for it is to be standing in
 * front of it, pressing BOOT five times -- see factory_gesture_poll in main.c. Firmware
 * update lives under /api/ota (check, install, auto) and pulls a published
 * release rather than accepting an uploaded image. */

/* One place that knows how many routes there are, used both to size the
 * server's handler table and to walk it. */
#if CONFIG_UPSA_HAVE_OLED
/* The screen turned 180 degrees and its text size: {"rot180":true|false},
 * {"small":true|false} or both. Saved, and shown at once. */
static esp_err_t post_oled(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[48];
    cJSON *root = read_json(req, body, sizeof(body));
    if (!root) return ESP_FAIL;
    const cJSON *rot = cJSON_GetObjectItemCaseSensitive(root, "rot180");
    const cJSON *sm = cJSON_GetObjectItemCaseSensitive(root, "small");
    bool has_rot = rot != NULL, has_small = sm != NULL;
    bool valid = (has_rot || has_small) && (!has_rot || cJSON_IsBool(rot))
              && (!has_small || cJSON_IsBool(sm));
    bool want_rot = cJSON_IsTrue(rot), want_small = cJSON_IsTrue(sm);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    if (!valid) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"expected {\\\"rot180\\\":true|false} or {\\\"small\\\":true|false}\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    /* Saved here, not in display.c, which runs on a PSRAM stack on Rev B. */
    nvs_handle_t h;
    esp_err_t err = nvs_open(DISPLAY_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        if (has_rot) err = nvs_set_u8(h, DISPLAY_NVS_ROT, want_rot ? 1 : 0);
        if (err == ESP_OK && has_small) err = nvs_set_u8(h, DISPLAY_NVS_SMALL, want_small ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"could not save the setting\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    if (has_rot) {
        display_set_rotated(want_rot);
        ESP_LOGI(TAG, "screen %s", want_rot ? "rotated 180 degrees" : "the normal way up");
    }
    if (has_small) {
        display_set_small(want_small);
        ESP_LOGI(TAG, "screen text %s", want_small ? "small" : "large");
    }
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

#endif

#if CONFIG_UPSA_TLS
/* The board's CA, to install so the browser stops warning. No login: it is a
 * public certificate, and a plain link from the page could not carry the
 * page's token. */
static esp_err_t get_tls_ca(httpd_req_t *req)
{
    const char *pem = tlscert_ca_pem();
    if (!pem) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no certificate yet");
        return ESP_FAIL;
    }
    char cd[96];
    snprintf(cd, sizeof(cd), "attachment; filename=\"%s-ca.crt\"", netmgr_hostname());
    httpd_resp_set_type(req, "application/x-x509-ca-cert");
    httpd_resp_set_hdr(req, "Content-Disposition", cd);
    return httpd_resp_send(req, pem, HTTPD_RESP_USE_STRLEN);
}

/* {"require":true}: port 80 redirects to 443. Refused while HTTPS is not up,
 * since that would leave nothing to redirect to. */
static esp_err_t post_tls(httpd_req_t *req)
{
    if (!may_write(req)) return ESP_OK;
    char body[64];
    cJSON *root = read_json(req, body, sizeof(body));
    if (!root) return ESP_FAIL;
    const cJSON *rq = cJSON_GetObjectItemCaseSensitive(root, "require");
    bool want = cJSON_IsTrue(rq);
    bool valid = cJSON_IsBool(rq);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    if (!valid) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"expected {\\\"require\\\":true|false}\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    if (want && !s_https) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"HTTPS is not running on this board\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open("tls", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, "require", want ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"could not save the setting\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    s_require = want;
    ESP_LOGI(TAG, "port 80 %s", want ? "now redirects to HTTPS" : "serves the page again");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

/* Port 80's answer to everything while HTTPS is required. 302 and 307, not
 * 301 and 308: a browser keeps a permanent redirect for good, and port 80
 * would stay unreachable from it after the setting is turned off. */
static esp_err_t to_https(httpd_req_t *req)
{
    char host[96] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    char *port = host[0] == '[' ? strstr(host, "]:") : strchr(host, ':');
    if (port) port[host[0] == '[' ? 1 : 0] = '\0';
    if (!host[0]) snprintf(host, sizeof(host), "%s", netmgr_ip());
    char loc[8 + sizeof(host) + CONFIG_HTTPD_MAX_URI_LEN];
    snprintf(loc, sizeof(loc), "https://%s%s", host, req->uri);
    httpd_resp_set_status(req, req->method == HTTP_GET || req->method == HTTP_HEAD
                               ? "302 Found" : "307 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", loc);
    return httpd_resp_send(req, NULL, 0);
}
#endif

/* Every route goes through here, with the real handler in user_ctx. Two
 * servers (80 and, on Rev B, 443) run the same handlers on two tasks, and
 * several handlers keep their buffers static on the understanding that one
 * server answers one request at a time: the lock keeps that true across
 * both. */
typedef esp_err_t (*handler_fn)(httpd_req_t *req);
static SemaphoreHandle_t s_req_lock;

static esp_err_t route(httpd_req_t *req)
{
    handler_fn h = (handler_fn)req->user_ctx;
    /* On every reply, the API's JSON included, not only the page: no MIME
     * sniffing, and no Referer sent from the page to anywhere (it would carry
     * the board's address). Two of httpd's max_resp_headers (8); the most any
     * handler adds is get_root's three. HSTS is left out on purpose: the
     * board's certificate is from its own CA and TLS can be turned off. */
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    /* Over IPv6, only clients on this network (netmgr_ip6.h). IPv4 always
     * passes. The refusal is said, then the connection closed (ESP_FAIL):
     * closing with no reply showed as "Empty reply from server", which reads
     * as a crash, not a rule (GitHub #20). It names no board or product. */
    if (!netmgr_fd_ok(httpd_req_to_sockfd(req))) {
        ESP_LOGW(TAG, "refused %s from outside this network", req->uri);
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_sendstr(req,
            "Refused: over IPv6 this device answers only devices on its own network "
            "(link-local, unique local fc00::/7, or its own /64).\n"
            "Open it by its IPv4 address, its .local name, or its unique local (fd...) address.\n");
        return ESP_FAIL;
    }
#if CONFIG_UPSA_TLS
    if (s_require && s_https && req->handle != s_https &&
        netmgr_state() != NETMGR_AP_PROVISIONING) {
        return to_https(req);
    }
#endif
    /* Login keeps its body on its own stack and touches none of what the lock
     * protects, so it must not wait for the lock while a slow client holds
     * it: it reads its body (up to 4 s) before anything else. */
    if (h == post_auth_login) return h(req);
    /* Nor do the page itself, the CA download and the catch-all: they send
     * from flash or their own stack. The page is 39 KB to anyone who asks,
     * login or not, and a client that asked and then did not read held the
     * lock, and with it the other server, for the length of the send. */
    if (h == get_root || h == get_catchall) return h(req);
#if CONFIG_UPSA_TLS
    if (h == get_tls_ca) return h(req);
#endif
    xSemaphoreTake(s_req_lock, portMAX_DELAY);
    esp_err_t r = h(req);
    xSemaphoreGive(s_req_lock);
    return r;
}

/* The page's routes: how many there are sizes each server's handler table. */
#if CONFIG_UPSA_TAILSCALE
#define ROUTES_TAILSCALE 1
#else
#define ROUTES_TAILSCALE 0
#endif
#if CONFIG_UPSA_OUTAGE_LOG
#define ROUTES_OUTAGELOG 3
#else
#define ROUTES_OUTAGELOG 0
#endif
#if CONFIG_UPSA_HISTORY
#define ROUTES_HISTORY 1
#else
#define ROUTES_HISTORY 0
#endif
#if CONFIG_UPSA_TLS
#define ROUTES_TLS 2
#else
#define ROUTES_TLS 0
#endif
#if CONFIG_UPSA_HAVE_OLED
#define ROUTES_OLED 1
#else
#define ROUTES_OLED 0
#endif
#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
#define ROUTES_SERIAL 1
#else
#define ROUTES_SERIAL 0
#endif
#define ROUTE_COUNT (38 + ROUTES_TAILSCALE + ROUTES_OUTAGELOG + ROUTES_HISTORY + ROUTES_TLS + ROUTES_OLED + ROUTES_SERIAL)

/* Order matters: the server tries these in turn and the wildcard route
 * matches everything, so it has to be last or it swallows the API. */
static const struct { const char *uri; httpd_method_t method; handler_fn fn; } ROUTES[] = {
    { "/",                     HTTP_GET,  get_root },
    { "/api/status",           HTTP_GET,  get_status },
    { "/metrics",              HTTP_GET,  get_metrics },
    { "/api/scan",             HTTP_GET,  get_scan },
    { "/api/descriptor",       HTTP_GET,  get_descriptor },
    { "/api/modbus",           HTTP_GET,  get_modbus },
    { "/api/wifi",             HTTP_POST, post_wifi },
    { "/api/ups/reset",        HTTP_POST, post_ups_reset },
    { "/api/cmd",              HTTP_POST, post_cmd },
    { "/api/ota/notes",        HTTP_GET,  get_ota_notes },
    { "/api/ota/check",        HTTP_POST, post_ota_check },
    { "/api/ota/install",      HTTP_POST, post_ota_install },
    { "/api/ota/keep",         HTTP_POST, post_ota_keep },
    { "/api/ota/auto",         HTTP_POST, post_ota_auto },
    { "/api/ota/upload",       HTTP_POST, post_ota_upload },
    { "/api/battery",          HTTP_POST, post_battery },
    { "/api/fleet",            HTTP_POST, post_fleet },
    { "/api/fleet/descriptor", HTTP_POST, post_fleet_descriptor },
    { "/api/network",          HTTP_GET,  get_network },
    { "/api/network",          HTTP_POST, post_network },
    { "/api/ipv6",             HTTP_POST, post_ipv6 },
    { "/api/names",            HTTP_GET,  get_names },
    { "/api/names",            HTTP_POST, post_names },
    { "/api/nut",              HTTP_POST, post_nut },
#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
    { "/api/serial",           HTTP_POST, post_serial },
#endif
    { "/api/debug",            HTTP_GET,  get_debug },
    { "/api/vars",             HTTP_GET,  get_vars },
    { "/api/reboot",           HTTP_POST, post_reboot },
    { "/api/auth/login",       HTTP_POST, post_auth_login },
    { "/api/auth/logout",      HTTP_POST, post_auth_logout },
    { "/api/auth/set",         HTTP_POST, post_auth_set },
    { "/api/snmp",             HTTP_GET,  get_snmp },
    { "/api/snmp",             HTTP_POST, post_snmp },
    { "/api/snmp/test",        HTTP_POST, post_snmp_test },
    { "/api/outputs",          HTTP_GET,  get_outputs },
    { "/api/outputs",          HTTP_POST, post_outputs },
    { "/api/mqtt",             HTTP_GET,  get_mqtt },
    { "/api/mqtt",             HTTP_POST, post_mqtt },
#if CONFIG_UPSA_TAILSCALE
    { "/api/tailscale",        HTTP_POST, post_tailscale },
#endif
#if CONFIG_UPSA_OUTAGE_LOG
    { "/api/outages",          HTTP_GET,  get_outages },
    { "/api/outages/samples",  HTTP_GET,  get_outage_samples },
    { "/api/outages/clear",    HTTP_POST, post_outages_clear },
#endif
#if CONFIG_UPSA_HISTORY
    { "/api/history",          HTTP_GET,  get_history },
#endif
#if CONFIG_UPSA_TLS
    { "/api/tls/ca",           HTTP_GET,  get_tls_ca },
    { "/api/tls",              HTTP_POST, post_tls },
#endif
#if CONFIG_UPSA_HAVE_OLED
    { "/api/oled",             HTTP_POST, post_oled },
#endif
    { "/*",                    HTTP_GET,  get_catchall },
};
_Static_assert(sizeof(ROUTES) / sizeof(ROUTES[0]) == ROUTE_COUNT,
               "ROUTE_COUNT sizes the handler table; adding a route without "
               "updating it is how this boot-looped");

static void register_routes(httpd_handle_t server)
{
    for (size_t i = 0; i < ROUTE_COUNT; i++) {
        httpd_uri_t u = {
            .uri = ROUTES[i].uri, .method = ROUTES[i].method,
            .handler = route, .user_ctx = (void *)ROUTES[i].fn,
        };
        /* NOT ESP_ERROR_CHECK. A route that will not register is a missing
         * page; aborting here turns that into a device that never boots, which
         * is how this shipped as a boot loop. Say which one failed and carry
         * on -- a web UI short one endpoint still lets someone reach the rest
         * and reflash. */
        esp_err_t rerr = httpd_register_uri_handler(server, &u);
        if (rerr != ESP_OK) {
            ESP_LOGE(TAG, "could not register %s: %s -- continuing without it",
                     ROUTES[i].uri, esp_err_to_name(rerr));
        }
    }
}

#if CONFIG_UPSA_TLS
/* The HTTPS server's task stack. Internal RAM, as the plain server's is:
 * handlers write NVS, which a PSRAM stack may not. Measured on Rev B
 * at 9 KB: 3.9 KB used at the deepest, through
 * handshakes, /api/scan and every page route; the plain server's deepest is
 * 3.3 KB of its 6.5. 7 KB keeps the same 3 KB of margin. /api/debug's
 * stack_left, asked over HTTPS, reads it. */
#define HTTPS_STACK 7168

static esp_err_t https_start(void)
{
    const uint8_t *crt, *key;
    size_t crt_len, key_len;
    if (!tlscert_get(&crt, &crt_len, &key, &key_len)) return ESP_ERR_INVALID_STATE;
    httpd_ssl_config_t c = HTTPD_SSL_CONFIG_DEFAULT();
    c.httpd.uri_match_fn = httpd_uri_match_wildcard;
    c.httpd.max_uri_handlers = ROUTE_COUNT + 4;
    c.httpd.stack_size = HTTPS_STACK;
    /* Each open TLS session holds its own buffers (PSRAM, but still); a
     * page needs one or two. The least recently used goes first. */
    c.httpd.max_open_sockets = 3;
    c.httpd.lru_purge_enable = true;
    c.servercert = crt;
    c.servercert_len = crt_len;
    c.prvtkey_pem = key;            /* DER: mbedTLS takes either */
    c.prvtkey_len = key_len;
    /* The handshake runs inside this server's one task, so a client that
     * connects and says nothing holds HTTPS for as long as this. A LAN
     * handshake on the S3 takes well under a second. */
    c.tls_handshake_timeout_ms = 3000;
    /* The same for headers: a client sending one byte at a time restarts the
     * receive timer with every byte. Short timeouts and a 512-byte header
     * cap (sdkconfig.defaults) bound what one connection can hold. */
    c.httpd.recv_wait_timeout = 2;
    c.httpd.send_wait_timeout = 5;
    httpd_handle_t h = NULL;
    esp_err_t err = httpd_ssl_start(&h, &c);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTPS server would not start: %s", esp_err_to_name(err));
        return err;
    }
    register_routes(h);
    s_https = h;
    return ESP_OK;
}

/* Loads (or, the first time, makes) the certificates and starts HTTPS; and
 * later, when the board's address or name has moved, issues a new server
 * certificate and restarts HTTPS on it. A task of its own, created for each
 * job and gone after: key generation wants a stack the main task does not
 * have, and NVS wants it in internal RAM. */
static volatile bool s_tls_busy;        /* a tls task is running: do not start another */

static void tls_task(void *arg)
{
    bool first = arg != NULL;
    if (first) {
        /* The first certificate should name the address the board is on;
         * a minute, and then without it (a later check adds it). */
        for (int i = 0; i < 60 && !strcmp(netmgr_ip(), "0.0.0.0"); i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        int64_t t0 = esp_timer_get_time();
        if (tlscert_load() == ESP_OK && https_start() == ESP_OK) {
            ESP_LOGI(TAG, "HTTPS on port 443, https://%s.local/ (%lld ms)%s", netmgr_hostname(),
                     (long long)((esp_timer_get_time() - t0) / 1000),
                     s_require ? "; port 80 redirects to it" : "");
        }
    } else if (tlscert_load() == ESP_OK) {      /* a no-op once loaded; retries a failed load */
        bool fresh = tlscert_refresh();
        if (s_https && fresh) {
            httpd_handle_t old = s_https;
            s_https = NULL;
            httpd_ssl_stop(old);
            https_start();
        } else if (!s_https && https_start() == ESP_OK) {
            /* A start that failed at boot (memory, sockets while Tailscale came
             * up) or after a renewal is tried again on every check. */
            ESP_LOGI(TAG, "HTTPS on port 443 after a retry");
        }
    }
    ESP_LOGI(TAG, "tls task stack headroom %u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    s_tls_busy = false;
    vTaskDelete(NULL);
}

/* Every ten minutes: has the address or name moved, or the end come near? */
static void tls_check(void *arg)
{
    (void)arg;
    if (!s_tls_busy && (!s_https || tlscert_stale())) {
        s_tls_busy = true;
        if (xTaskCreate(tls_task, "tls", 8192, NULL, 3, NULL) != pdPASS) s_tls_busy = false;
    }
}

static void tls_begin(void)
{
    nvs_handle_t h;
    uint8_t rq = 0;
    if (nvs_open("tls", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "require", &rq);
        nvs_close(h);
    }
    s_require = rq != 0;
    s_tls_busy = true;
    if (xTaskCreate(tls_task, "tls", 8192, (void *)1, 3, NULL) != pdPASS) {
        s_tls_busy = false;             /* tls_check will try again */
        ESP_LOGE(TAG, "no memory to start HTTPS");
    }
    const esp_timer_create_args_t ta = { .callback = tls_check, .name = "tls_check" };
    esp_timer_handle_t t;
    if (esp_timer_create(&ta, &t) == ESP_OK) {
        esp_timer_start_periodic(t, 10LL * 60 * 1000 * 1000);
    }
}
#endif

esp_err_t webui_start(void)
{
    s_req_lock = xSemaphoreCreateMutex();
    if (!s_req_lock) return ESP_ERR_NO_MEM;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.lru_purge_enable = true;
    /* Headers are parsed on this server's one task, and each byte received
     * restarts the timer, so the default 5 s lets a trickling client hold
     * port 80. See the same setting on the HTTPS server. */
    cfg.recv_wait_timeout = 2;
    cfg.send_wait_timeout = 5;
    /* The default is 8 and this serves more than 24. Exceeding it used to
     * abort inside ESP_ERROR_CHECK, which boot-looped the device -- it is set
     * from the table rather than a round number so adding a route cannot
     * reintroduce that. */
    cfg.max_uri_handlers = ROUTE_COUNT + 4;
    /* The default 4 KB is not enough. get_status alone holds a ups_data_t, an
     * ota_status_t and a 1.5 KB JSON buffer, and get_scan holds sixteen AP
     * records -- measured as a stack overflow in task httpd that reset the
     * board within seconds of ANY request arriving, including the status
     * page's own three-second poll. It grew that way one endpoint at a time
     * and nothing complained until a UPS was attached and the responses got
     * longer.
     *
     * The large reply buffers now live in s_scratch, not on this stack.
     * Measured with CONFIG_UPSA_MEM_DIAG over every GET route, Wi-Fi scans
     * (get_scan's sixteen AP records), a login and a firmware upload, the
     * deepest it went was 3.8 KB. 5.75 KB keeps 2 KB of margin on top. */
    cfg.stack_size = 5888;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }
    register_routes(server);

    if (netmgr_state() == NETMGR_AP_PROVISIONING) {
        ESP_LOGI(TAG, "setup page at http://192.168.4.1/ on \"%s\"",
                 netmgr_ap_ssid());
    } else {
        ESP_LOGI(TAG, "web UI on port 80, http://%s.local/", netmgr_hostname());
#if CONFIG_UPSA_TLS
        /* Not in setup mode: the setup page is the board's own access
         * point, and a phone joining it expects plain HTTP. */
        tls_begin();
#endif
    }
    return ESP_OK;
}
