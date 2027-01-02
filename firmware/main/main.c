/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * My UPS Pal: bridges a USB-only UPS to Wi-Fi as a NUT server.
 *
 * Startup order matters:
 *   board   -> GPIO sane, VBUS held off
 *   outputs -> right after board: the expansion-header outputs back at their
 *              start-up level before anything slow runs
 *   netmgr  -> Wi-Fi or provisioning AP
 *   webui   -> setup reachable even if the UPS never enumerates
 *   display -> optional OLED, so bring-up messages have somewhere to go
 *   ups_hid -> raises VBUS and starts polling
 *   nut     -> last, so it never serves a snapshot that was never populated
 *   snmp    -> after nut, whose ups.status it reports; off until turned on
 *   mqtt    -> after nut and outputs, which it publishes; off until turned on
 *   outagelog -> Rev B only; after ups_hid, which it reads, and its quiet hook
 *   history -> Rev B only; after outagelog, whose boot number and clock it uses
 *   tailnet -> Rev B with CONFIG_UPSA_TAILSCALE only; waits for Wi-Fi itself
 */
#include <string.h>
#include "board.h"
#include "netmgr.h"
#include "netmgr_name.h"
#include "ups_hid.h"
#include "nut_server.h"
#include "snmp.h"
#include "outputs.h"
#include "mqttlink.h"
#include "auth.h"
#include "webui.h"
#include "ota.h"
#include "battdate.h"
#include "display.h"
#include "tailnet.h"
#include "outagelog.h"
#include "history.h"
#include "fleet.h"
#include "crashlog.h"
#include "diaglog.h"
#include "improv.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "driver/uart.h"
#if CONFIG_UPSA_NET_ETHERNET
#include "bootloader_random.h"
#endif

static const char *TAG = "main";

/* Single place that maps device state onto the status LEDs. Runs in app_main's
 * own task once everything is started, so there is no extra stack for it. */
static void status_supervisor(void)
{
    /* An image installed over the air boots on trial and the bootloader reverts
     * it unless it says otherwise. Confirming in app_main instead would confirm
     * an image that panics a second later, so it happens here, from the loop
     * that is running once everything else is up.
     *
     * KEEP ASKING UNTIL IT TAKES. ota_confirm() refuses an image that has not
     * yet earned confirmation -- five minutes of uptime and three served HTTP
     * requests -- and the first opportunity to ask is seconds after boot. This
     * used to ask once and latch, so the gate refused it once and was never
     * asked again: v0.03 ran for eleven minutes still on trial, one power cut
     * away from silently downgrading itself. */
    bool confirmed = false;

    for (;;) {
        if (!confirmed) {
            confirmed = ota_confirm();
        }
        /* The USB task stuck in ESP-IDF's USB host driver (the unfixed
         * usb_host_endpoint_halt() hang): readings would stay stale for good
         * and nothing else notices on Rev A. A restart is the only way out. */
        if (ups_hid_task_hung()) {
            ESP_LOGE(TAG, "the USB task has not run for a minute: hung, restarting");
            esp_restart();
        }
        ups_data_t d;
        ups_hid_get(&d);
        battdate_prime(&d);         /* for readers that may not read flash */

        board_status_t st;
        if (board_vbus_fault()) {
            st = BOARD_STATUS_FAULT;
        } else {
            switch (netmgr_state()) {
            case NETMGR_AP_PROVISIONING: st = BOARD_STATUS_PROVISIONING; break;
            case NETMGR_STA_CONNECTING:
            case NETMGR_STA_RETRYING:    st = BOARD_STATUS_CONNECTING;   break;
            case NETMGR_STA_CONNECTED:
                st = d.attached ? BOARD_STATUS_ONLINE : BOARD_STATUS_NO_UPS;
                break;
            default:                     st = BOARD_STATUS_BOOTING;      break;
            }
        }
        board_status_set(st);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* Press BOOT five times within four seconds: clear Wi-Fi and the optional
 * login (both live in the "upsa" namespace netmgr_factory_reset erases), and
 * restart into setup. Forgetting the password costs a walk to the board.
 *
 * NOT "HOLD BOOT AT POWER-ON", which is what this used to be and cannot work:
 * BOOT is GPIO0, the S3's download-mode strap, so holding it while power comes
 * up starts the ROM flasher and this firmware never runs to see it. A board
 * given the wrong network had no way back without a serial cable.
 *
 * AND NOT "HOLD FOR TEN SECONDS". On Rev A, GPIO0 is also driven by the
 * CH340C's auto-reset transistor: a serial terminal that raises DTR alone --
 * `screen` does -- holds GPIO0 low exactly as a held button does, and would
 * wipe the network of anyone watching the console. A serial line cannot tap
 * the pin five times, and an esptool reset restarts the chip, counter and all.
 *
 * Presses are counted on the debounced falling edge: a held-low line is one
 * press, whatever its length. */
#define FACTORY_PRESSES   5
#define FACTORY_WINDOW_MS 4000

#define FACTORY_POLL_MS   25

typedef struct {
    bool stable, prev;
    int count;
    TickType_t first;
} factory_gesture_t;

/* One sample of the button, every FACTORY_POLL_MS. */
static void factory_gesture_poll(factory_gesture_t *g)
{
    bool raw = board_factory_button_pressed();
    if (raw != g->prev) { g->prev = raw; return; }   /* same reading twice */
    if (raw == g->stable) return;
    g->stable = raw;
    if (!g->stable) return;                           /* presses, not releases */

    TickType_t now = xTaskGetTickCount();
    if (g->count == 0 || now - g->first > pdMS_TO_TICKS(FACTORY_WINDOW_MS)) {
        g->count = 0;
        g->first = now;
    }
    if (++g->count >= 2) {
        ESP_LOGI(TAG, "BOOT pressed %d of %d for a Wi-Fi and login reset", g->count, FACTORY_PRESSES);
    }
    if (g->count >= FACTORY_PRESSES) {
        ESP_LOGW(TAG, "BOOT pressed %d times: clearing Wi-Fi and login, restarting into setup",
                 FACTORY_PRESSES);
        netmgr_factory_reset();                       /* restarts */
    }
}

/* Type "clear-login" into the USB-C serial console (115200) to remove the
 * login and nothing else: Wi-Fi, address and settings stay, and the page asks
 * for a new login. The same trust as the BOOT gesture -- someone with the
 * board's cable in hand -- without opening a case or losing the network,
 * which is what a forgotten password on a board in a closet otherwise costs.
 * A whole line must match, so log noise or a terminal's echo cannot trip it.
 *
 * On a board with no button to read (BOARD_HAS_FACTORY_BTN), "factory-reset"
 * does what five BOOT presses do elsewhere. */
typedef struct {
    char line[32];
    size_t n;
} serial_cmd_t;

static void serial_cmd_feed(serial_cmd_t *s, uint8_t c)
{
    if (c != '\r' && c != '\n') {
        if (!c && !s->n) return;             /* line noise as the cable goes in */
        if (c && s->n < sizeof(s->line) - 1) s->line[s->n++] = (char)c;
        else s->n = sizeof(s->line);         /* too long, or a NUL: never matches */
        return;
    }
    if (s->n < sizeof(s->line)) {
        s->line[s->n] = 0;
        if (strcmp(s->line, "clear-login") == 0) {
            esp_err_t err = auth_set_credentials(NULL, NULL);
            ESP_LOGW(TAG, "serial: login %s", err == ESP_OK ? "cleared; set a new one on the web page"
                                                             : esp_err_to_name(err));
        } else if (strcmp(s->line, "bench-on") == 0 || strcmp(s->line, "bench-off") == 0) {
            /* Marks this board a project test board for the fleet check-in:
             * with the server naming it one too, it sends stats and device
             * details by itself. Needs the cable, like clear-login. */
            bool on = strcmp(s->line, "bench-on") == 0;
            esp_err_t err = fleet_set_bench(on);
            ESP_LOGW(TAG, "serial: bench board %s", err == ESP_OK ? (on ? "on" : "off") : esp_err_to_name(err));
#if !BOARD_HAS_FACTORY_BTN
        } else if (strcmp(s->line, "factory-reset") == 0) {
            ESP_LOGW(TAG, "serial: clearing the login and all settings, restarting");
            netmgr_factory_reset();                   /* restarts */
#endif
        } else if (s->n) {
            ESP_LOGI(TAG, "serial: unknown command (try clear-login, "
#if !BOARD_HAS_FACTORY_BTN
                          "factory-reset, "
#endif
                          "bench-on, bench-off)");
        }
    }
    s->n = 0;
}

/* The BOOT gesture and the serial command share one task (they were two,
 * 2.5 KB of internal stack each): it waits for a console byte until the next
 * button sample is due. Both end in NVS writes (netmgr_factory_reset,
 * auth_set_credentials), so its stack stays in internal RAM.
 *
 * It is also the console's only reader, so Improv Wi-Fi (improv.h, the
 * browser installer setting Wi-Fi) is fed from here: a byte inside an Improv
 * frame never reaches the line reader, and the line so far is dropped when
 * a frame starts, so a frame cannot be read as a command. */
static void local_cmd_task(void *arg)
{
    const uart_port_t port = CONFIG_ESP_CONSOLE_UART_NUM;
    bool serial = uart_driver_install(port, 256, 0, 0, NULL, 0) == ESP_OK;
    if (!serial) ESP_LOGW(TAG, "serial console commands unavailable");
    factory_gesture_t g = { 0 };
    serial_cmd_t s = { 0 };
    TickType_t next = xTaskGetTickCount() + pdMS_TO_TICKS(FACTORY_POLL_MS);
    for (;;) {
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(next - now) <= 0) {
            factory_gesture_poll(&g);
            if (serial) improv_serial_poll();
            next = now + pdMS_TO_TICKS(FACTORY_POLL_MS);
            continue;
        }
        uint8_t c;
        if (!serial) vTaskDelay(next - now);
        else if (uart_read_bytes(port, &c, 1, next - now) == 1) {
            if (improv_serial_byte(c)) s.n = 0;
            else serial_cmd_feed(&s, c);
        }
    }
}

#if CONFIG_UPSA_MEM_DIAG
/* Heap and stacks, measured. Stack is reported as bytes NEVER used, so a task
 * sized with a small figure here is the one to look at, and a large one is
 * memory given back by shrinking its stack. */
static void mem_diag_task(void *arg)
{
    /* Room for every task: with fewer slots than tasks, uxTaskGetSystemState
     * returns 0 and nothing is printed. Rev B has 31-37. In PSRAM where
     * there is some; only this task touches it. */
    static EXT_RAM_BSS_ATTR TaskStatus_t st[48];
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        ESP_LOGI("memdiag", "heap internal free %u, lowest %u, largest block %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        UBaseType_t n = uxTaskGetSystemState(st, sizeof(st) / sizeof(st[0]), NULL);
        for (UBaseType_t i = 0; i < n; i++) {
            ESP_LOGI("memdiag", "  stack unused %5u  %s",
                     (unsigned)st[i].usStackHighWaterMark, st[i].pcTaskName);
        }
    }
}
#endif

#if CONFIG_UPSA_CRASH_TEST
/* See Kconfig UPSA_CRASH_TEST. Not static and not inlined, so the recorded
 * backtrace names it. */
void __attribute__((noinline)) crash_test_spin(void)
{
    portDISABLE_INTERRUPTS();
    for (volatile uint32_t i = 0; ; i++) { }
}

static void crash_test_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(60 * 1000));
    ESP_LOGE(TAG, "CRASH TEST: spinning with interrupts off");
    crash_test_spin();
}
#endif

/* A start-up step that failed. On an image still on trial, abort: the
 * bootloader then rolls back to the last good one, which is the point of the
 * trial. On a confirmed image an abort only restarts into the same failure,
 * for ever, and a board in a closet stuck in that loop cannot even fetch the
 * update that would fix it. So log it and carry on with what does work. */
static void start_failed(const char *what, esp_err_t err)
{
    ESP_LOGE(TAG, "%s did not start: %s", what, esp_err_to_name(err));
    esp_ota_img_states_t st;
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGE(TAG, "this image is on trial: restarting so it rolls back");
        abort();
    }
}

/* The check-in's feature flags: which optional features are switched on.
 * Each is a yes or a no read from the setting's own component; no name,
 * address, key or other value is looked at beyond "is it the default".
 * Runs on the fleet task (fleet.h). A feature this build or board lacks is
 * left out (no `has` bit), which is different from having it switched off. */
void fleet_features(fleet_features_t *out)
{
    uint16_t has = 0, on = 0;
#define FLAG(bit, v) do { has |= 1u << (bit); if (v) on |= 1u << (bit); } while (0)
    FLAG(FLEET_F_LOGIN, auth_enabled());
    {
        netmgr_ipcfg_t ip;
        netmgr_ipcfg_get(&ip, NULL);
        FLAG(FLEET_F_FIXED_IP, ip.is_static);
    }
    FLAG(FLEET_F_IP6, netmgr_ip6_enabled());
    FLAG(FLEET_F_IP6_ROUTED, netmgr_ip6_routed());
    {
        snmp_cfg_t c;
        snmp_get_cfg(&c);
        FLAG(FLEET_F_SNMP, c.agent);
        FLAG(FLEET_F_TRAPS, c.traps);
    }
    {
        mqtt_cfg_t c;
        mqttlink_get_cfg(&c);
        FLAG(FLEET_F_MQTT, c.enabled);
        FLAG(FLEET_F_MQTT_HA, c.enabled && c.discovery);
    }
    if (outputs_available()) {
        out_cfg_t c;
        outputs_get_cfg(&c);
        bool any = false;
        for (int i = 0; i < OUT_N; i++) any = any || c.pin[i].mode != OUT_MODE_OFF;
        FLAG(FLEET_F_OUT, any);
        FLAG(FLEET_F_OUT_MQTT, c.mqtt_control);
    }
#if CONFIG_UPSA_TAILSCALE
    {
        tailnet_status_t t;
        tailnet_get(&t);
        FLAG(FLEET_F_TAILSCALE, t.enabled);
    }
#endif
#if CONFIG_UPSA_TLS
    FLAG(FLEET_F_HTTPS_ONLY, webui_https_required());
#endif
    if (display_present()) FLAG(FLEET_F_ROTATED, display_rotated());
    {
        char host[NETMGR_NAME_MAX + 1], ups[NETMGR_NAME_MAX + 1];
        netmgr_names_get(host, sizeof(host), ups, sizeof(ups));
        FLAG(FLEET_F_RENAMED, host[0] || ups[0]);
    }
#undef FLAG
    out->has = has;
    out->on = on;
}

void app_main(void)
{
#if CONFIG_UPSA_NET_ETHERNET
    /* esp_random() is only true random while a noise source feeds it. On the
     * other boards that is the running Wi-Fi radio. With no radio it is the
     * SAR ADC, which the bootloader turns off before it starts the app. On
     * again here, before the first key, salt or token, and left on: nothing
     * in this firmware uses the ADC. */
    bootloader_random_enable();
#endif
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    /* First, before anything can crash again: what the last crash left. */
    crashlog_init();
    /* Before the web and NUT servers, which ask it on every write. */
    ESP_ERROR_CHECK(auth_init());

    ESP_ERROR_CHECK(board_init());
    /* Never fatal: a board whose outputs will not start still serves NUT. */
    if ((err = outputs_init()) != ESP_OK) ESP_LOGE(TAG, "outputs did not start: %s", esp_err_to_name(err));
    board_status_set(BOARD_STATUS_BOOTING);

    /* No-ops unless CONFIG_UPSA_HAVE_OLED, and tolerant of an absent module.
     * Never fatal: an optional display must not take the NUT server down
     * (an I2C driver error, or no memory for its task). The screen's
     * orientation and text size are read here: display.c makes no flash
     * calls. */
#if CONFIG_UPSA_HAVE_OLED
    {
        nvs_handle_t h;
        uint8_t rot = 0, small = 0;
        if (nvs_open(DISPLAY_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, DISPLAY_NVS_ROT, &rot) != ESP_OK) rot = 0;
            if (nvs_get_u8(h, DISPLAY_NVS_SMALL, &small) != ESP_OK) small = 0;
            nvs_close(h);
        }
        display_set_rotated(rot != 0);
        display_set_small(small != 0);
    }
#endif
    if ((err = display_init()) != ESP_OK) ESP_LOGE(TAG, "display did not start: %s", esp_err_to_name(err));
    display_line(0, "BOOTING");

    ESP_ERROR_CHECK(netmgr_start());
    /* Right after the network: the browser installer asks for Improv within
     * seconds of restarting the board, and everything the task touches
     * (auth, netmgr, NVS) is up by now. */
    xTaskCreate(local_cmd_task, "local_cmd", 2560, NULL, 2, NULL);
    /* Without the page, NUT and updates are still worth having. */
    if ((err = webui_start()) != ESP_OK) start_failed("web page", err);
    if ((err = display_start()) != ESP_OK) ESP_LOGE(TAG, "display did not start: %s", esp_err_to_name(err));
    /* The rest of the board is still worth having without any one of these:
     * no UPS reading still leaves the page and updates, and no NUT server
     * still leaves the page. ota_start() most of all, as the way out. */
#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
    {
        nvs_handle_t h;
        uint8_t on = 0;
        if (nvs_open(UPS_SER_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, UPS_SER_NVS_ON, &on) != ESP_OK) on = 0;
            nvs_close(h);
        }
        ups_hid_serial_set(on != 0);
    }
#endif
    if ((err = ups_hid_start()) != ESP_OK) start_failed("USB host", err);
    {
        nvs_handle_t h;
        uint8_t est = 1;
        if (nvs_open(NUT_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, NUT_NVS_EST_W, &est) != ESP_OK) est = 1;
            nvs_close(h);
        }
        nut_server_set_estimate_watts(est != 0);
    }
    if ((err = nut_server_start(NUT_DEFAULT_PORT)) != ESP_OK) start_failed("NUT server", err);
    /* An extra, like the fleet heartbeat: never start_failed()'s business. */
    if ((err = snmp_start()) != ESP_OK) ESP_LOGE(TAG, "SNMP did not start: %s", esp_err_to_name(err));
    if ((err = mqttlink_start()) != ESP_OK) ESP_LOGE(TAG, "MQTT did not start: %s", esp_err_to_name(err));
    ota_set_quiet_hook(ups_hid_quiet);   /* no UPS USB traffic while an update writes */
    if ((err = ota_start()) != ESP_OK) start_failed("updates", err);
    diaglog_poll();    /* release-candidate and test boards keep their log from here */
    crashlog_usb_trace_print();   /* the USB events before a crash, into that log */
#if CONFIG_UPSA_OUTAGE_LOG
    /* Not start_failed()'s business: a board without its log still serves NUT. */
    if ((err = outagelog_start()) != ESP_OK) {
        ESP_LOGE(TAG, "outage log did not start: %s", esp_err_to_name(err));
    }
#endif
#if CONFIG_UPSA_HISTORY
    if ((err = history_start()) != ESP_OK) {
        ESP_LOGE(TAG, "history did not start: %s", esp_err_to_name(err));
    }
#endif
#if CONFIG_UPSA_TAILSCALE
    /* Not start_failed()'s business either way: Tailscale is an extra way in;
     * a board that fails to start it must still serve NUT on the LAN. */
    esp_err_t terr = tailnet_start();
    if (terr != ESP_OK) {
        ESP_LOGE(TAG, "Tailscale did not start: %s", esp_err_to_name(terr));
    }
#endif
    /* NOT ESP_ERROR_CHECK. The heartbeat is an extra; a board that cannot
     * start it must still serve NUT, not boot-loop. */
    if (fleet_start() != ESP_OK) ESP_LOGE(TAG, "fleet heartbeat did not start");

#if CONFIG_UPSA_CRASH_TEST
    xTaskCreate(crash_test_task, "crashtest", 2048, NULL, 1, NULL);
#endif
#if CONFIG_UPSA_MEM_DIAG
    xTaskCreate(mem_diag_task, "memdiag", 3072, NULL, 1, NULL);
#endif

    ESP_LOGI(TAG, "%s up", BOARD_NAME);

    status_supervisor();   /* never returns */
}
