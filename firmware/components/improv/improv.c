/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Improv Wi-Fi over serial: the board's side. Framing and payloads are in
 * improv_core.h (host-tested); this file answers them from netmgr.
 *
 * Setting Wi-Fi goes through netmgr_provision(), the same call the setup page
 * makes, so the same rules hold:
 *   - In setup (no network, or rescue): join with the setup network still up,
 *     store the details only once the network gives an address, then answer
 *     "provisioned" with the address the setup page would show.
 *   - Already set up: restart and try the new network, with the old one still
 *     stored. The answer is sent after the restart, once the new one works, or
 *     when netmgr gives up on it and goes back (netmgr_try.h). It comes inside
 *     the 45 s the browser waits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "improv.h"
#include "improv_core.h"
#include "netmgr.h"
#include "ota.h"
#include "board.h"
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

static const char *TAG = "improv";

#define SCAN_MAX           16

#if CONFIG_IDF_TARGET_ESP32P4
#define CHIP_NAME          "ESP32-P4"
#else
#define CHIP_NAME          "ESP32-S3"
#endif

/* Half a kilobyte, made when the first byte arrives or the first answer goes
 * out, then kept: most boards never have anything on their serial console. */
typedef struct {
    improv_parser_t p;
    uint8_t tx[IMPROV_FRAME_MAX + 2];
} improv_io_t;
static improv_io_t *s_io;
static bool io_ready(void)
{
    if (!s_io && (s_io = calloc(1, sizeof(*s_io)))) improv_parser_init(&s_io->p);
    return s_io != NULL;
}
static bool s_joining;                  /* a setup join this started */
static bool s_answered;                 /* a move asked for before the restart */

/* tx[1..n] holds a frame: send it with a newline either side. Raw through
 * the UART driver, because stdout would turn a 0x0A byte inside the frame
 * into CR LF. The stdout lock keeps every log line out of the middle of it,
 * and whatever stdout still held goes out first. */
static void send_tx(size_t n)
{
    if (!n) return;
    s_io->tx[0] = '\n';
    s_io->tx[n + 1] = '\n';
    flockfile(stdout);
    fflush(stdout);
    uart_write_bytes(CONFIG_ESP_CONSOLE_UART_NUM, s_io->tx, n + 2);
    funlockfile(stdout);
}

static void send_frame(uint8_t type, const uint8_t *data, size_t len)
{
    if (!io_ready()) return;
    send_tx(improv_frame(s_io->tx + 1, sizeof(s_io->tx) - 2, type, data, len));
}

static void send_state(uint8_t st) { send_frame(IMPROV_TYPE_STATE, &st, 1); }
static void send_error(uint8_t err) { send_frame(IMPROV_TYPE_ERROR, &err, 1); }

static void send_result(uint8_t cmd, const char *const *strs, int n)
{
    if (!io_ready()) return;
    size_t len = improv_result(s_io->tx + 1, sizeof(s_io->tx) - 2, cmd, strs, n);
    if (len) send_tx(len);
    else send_error(IMPROV_ERR_UNKNOWN);
}

static void url_now(char *out, size_t cap)
{
    const char *ip = netmgr_state() == NETMGR_AP_PROVISIONING ? netmgr_join_ip() : netmgr_ip();
    improv_url(out, cap, ip, netmgr_hostname());
}

static void send_provisioned(uint8_t cmd)
{
    char url[64];
    url_now(url, sizeof(url));
    const char *s[] = { url };
    send_state(IMPROV_STATE_PROVISIONED);
    send_result(cmd, s, 1);
}

static uint8_t state_now(void)
{
    switch (netmgr_state()) {
    case NETMGR_AP_PROVISIONING:
        if (netmgr_join_state() == NETMGR_JOIN_OK) return IMPROV_STATE_PROVISIONED;
        return s_joining ? IMPROV_STATE_PROVISIONING : IMPROV_STATE_READY;
    case NETMGR_STA_CONNECTING:
    case NETMGR_STA_CONNECTED:
    case NETMGR_STA_RETRYING:
        if (netmgr_try_state() == NETMGR_TRY_RUNNING) return IMPROV_STATE_PROVISIONING;
        /* It has a network. Joining it, or rejoining, is not a reason to ask
         * for another: the installer offers "Change Wi-Fi" for that. */
        return IMPROV_STATE_PROVISIONED;
    default:
        return IMPROV_STATE_READY;
    }
}

static void wifi_settings(const uint8_t *arg, uint8_t len)
{
    char ssid[33], pass[65];
    if (!improv_wifi_settings(arg, len, ssid, pass)) { send_error(IMPROV_ERR_INVALID_RPC); return; }

    bool setup = netmgr_state() == NETMGR_AP_PROVISIONING;
    /* A restart while new firmware is on trial goes back to the old version.
     * The page asks first (GitHub #25); there is nobody to ask here. */
    if (!setup && ota_trial_left_s()) {
        memset(pass, 0, sizeof(pass));
        ESP_LOGW(TAG, "serial Wi-Fi settings not taken: new firmware is on trial, "
                      "try again in %lus", (unsigned long)ota_trial_left_s());
        send_error(IMPROV_ERR_UNKNOWN);
        return;
    }
    esp_err_t err = netmgr_provision(ssid, pass, NULL);
    memset(pass, 0, sizeof(pass));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "serial Wi-Fi settings for \"%s\" not taken: %s", ssid, esp_err_to_name(err));
        send_error(err == ESP_ERR_INVALID_ARG ? IMPROV_ERR_INVALID_RPC : IMPROV_ERR_UNKNOWN);
        return;
    }
    ESP_LOGI(TAG, "serial Wi-Fi settings for \"%s\"%s", ssid,
             setup ? ": joining" : ": restarting to try it");
    if (!setup) netmgr_try_mark_serial();
    s_joining = setup;
    send_error(IMPROV_ERR_NONE);
    send_state(IMPROV_STATE_PROVISIONING);
}

static void networks(void)
{
    netmgr_ap_t *aps = calloc(SCAN_MAX, sizeof(*aps));
    int n = aps ? netmgr_scan(aps, SCAN_MAX) : -1;
    for (int i = 0; i < n; i++) {
        char rssi[8];
        snprintf(rssi, sizeof(rssi), "%d", aps[i].rssi);
        const char *s[] = { aps[i].ssid, rssi, aps[i].secure ? "YES" : "NO" };
        send_result(IMPROV_CMD_GET_NETWORKS, s, 3);
    }
    free(aps);
    send_result(IMPROV_CMD_GET_NETWORKS, NULL, 0);      /* the end of the list */
}

static void handle(const uint8_t *data, uint8_t len)
{
    uint8_t cmd, alen;
    const uint8_t *arg;
    if (!improv_rpc(data, len, &cmd, &arg, &alen)) { send_error(IMPROV_ERR_INVALID_RPC); return; }

    switch (cmd) {
    case IMPROV_CMD_WIFI_SETTINGS:
        wifi_settings(arg, alen);
        break;
    case IMPROV_CMD_GET_STATE: {
        uint8_t st = state_now();
        if (st == IMPROV_STATE_PROVISIONED) send_provisioned(cmd);
        else send_state(st);
        break;
    }
    case IMPROV_CMD_GET_INFO: {
        /* The firmware name is the board's, as the installer's manifests
         * name it, so the installer offers "Update" for the same board. */
        const esp_app_desc_t *app = esp_app_get_description();
        const char *s[] = { BOARD_NAME, app->version, CHIP_NAME, netmgr_hostname() };
        send_result(cmd, s, 4);
        break;
    }
    case IMPROV_CMD_GET_NETWORKS:
        networks();
        break;
    default:
        send_error(IMPROV_ERR_UNKNOWN_RPC);
        break;
    }
}

/* A request runs in a task of its own, made for it and gone after it. Joining
 * a network from setup goes deep into the Wi-Fi driver and overflowed the
 * console task's 2.5 KB (a blank Rev A restarted when given its Wi-Fi); this
 * way the room is taken only while it is needed. Internal RAM: it writes NVS.
 * The console task waits, so nothing else touches s_io meanwhile. */
#define RPC_STACK  4096
typedef struct { const uint8_t *data; uint8_t len; TaskHandle_t from; } rpc_job_t;

static void rpc_task(void *arg)
{
    rpc_job_t *j = arg;
    handle(j->data, j->len);
    ESP_LOGD(TAG, "request done, %u bytes of stack never used",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    xTaskNotifyGive(j->from);       /* j is on the waiting task's stack */
    vTaskDelete(NULL);
}

static void run_rpc(const uint8_t *data, uint8_t len)
{
    rpc_job_t j = { data, len, xTaskGetCurrentTaskHandle() };
    if (xTaskCreate(rpc_task, "improv", RPC_STACK, &j, 2, NULL) == pdPASS) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    } else {
        ESP_LOGE(TAG, "no memory for a request");
        send_error(IMPROV_ERR_UNKNOWN);
    }
}

bool improv_serial_byte(uint8_t c)
{
    if (!io_ready()) return false;
    improv_byte_t r = improv_parse(&s_io->p, c, (uint32_t)(esp_timer_get_time() / 1000));
    if (r == IMPROV_PACKET) {
        const uint8_t *data;
        uint8_t len;
        if (improv_packet(&s_io->p, &data, &len) == IMPROV_TYPE_RPC) run_rpc(data, len);
    }
    return r != IMPROV_PASS;
}

void improv_serial_poll(void)
{
    if (!s_answered && netmgr_try_serial()) {
        netmgr_try_t t = netmgr_try_state();
        if (t == NETMGR_TRY_OK) {
            s_answered = true;
            send_provisioned(IMPROV_CMD_WIFI_SETTINGS);
        } else if (t == NETMGR_TRY_FAILED) {
            s_answered = true;
            send_error(IMPROV_ERR_UNABLE_TO_CONNECT);
            send_state(IMPROV_STATE_PROVISIONED);       /* on the old network */
        }
    }
    if (s_joining) {
        netmgr_join_t j = netmgr_join_state();
        if (j == NETMGR_JOIN_OK) {
            s_joining = false;
            send_provisioned(IMPROV_CMD_WIFI_SETTINGS);
        } else if (j == NETMGR_JOIN_FAILED) {
            s_joining = false;
            ESP_LOGW(TAG, "serial Wi-Fi: %s", netmgr_join_error());
            send_error(IMPROV_ERR_UNABLE_TO_CONNECT);
            send_state(IMPROV_STATE_READY);
        }
    }
}
