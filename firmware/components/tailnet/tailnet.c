/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Tailscale supervisor. See tailnet.h for what it promises and README.md for
 * how it is built and configured.
 *
 * One task owns the MicroLink instance: it is the only code that creates,
 * rebinds or destroys it. Event handlers only set bits, because
 * microlink_stop() blocks for up to fifteen seconds while its tasks wind
 * down, and doing that inside the default event loop would stall netmgr's own
 * reconnect handling -- the one thing on this board that must never stall.
 * (Up to 25 s; see microlink_stop().)
 */
#include "tailnet.h"
#include "netmgr.h"
#include "microlink.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#ifdef CONFIG_UPSA_NET_ETHERNET
#include "esp_eth.h"
#else
#include "esp_wifi.h"
#endif
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"
#include <string.h>
#include <ctype.h>

#if CONFIG_ML_ENABLE_CONFIG_HTTPD
/* It binds port 80, which the web UI owns, and serves an unauthenticated page
 * that rewrites Wi-Fi and the auth key. Kconfig hides it; this catches an
 * sdkconfig edited by hand. */
#error "MicroLink's config HTTP server must stay off: the web UI owns port 80"
#endif

static const char *TAG = "tailnet";

/* netmgr's namespace, so a factory reset (BOOT pressed five times) clears the
 * key along with Wi-Fi: a board handed on must not stay on its old owner's
 * tailnet. */
#define NVS_NS      "upsa"
#define NVS_KEY_KEY "ts_key"
#define NVS_KEY_ON  "ts_on"
/* Set once the node has registered and its auth key has been erased. From then
 * on the node key MicroLink keeps in its own namespace is the identity; the
 * auth key, the one secret here whose theft reaches beyond the board, is not
 * kept. A new one is asked for only when the control plane stops accepting
 * the node key (microlink_needs_new_key). */
#define NVS_KEY_REG "ts_reg"

/* Tailscale auth keys run to about 60 characters; the headroom is for
 * whatever format comes next, not for accepting junk. */
#define KEY_MAX 128

#define EV_GOT_IP   BIT0
#define EV_LOST     BIT1
#define EV_RECONFIG BIT2

/* How long MicroLink may sit short of CONNECTED, with Wi-Fi up, before it is
 * torn down and built again. Its own coordinator already retries forever with
 * backoff; this is for the case that retrying inside one instance cannot fix
 * -- a wedged task or a socket in a state nothing resets. Long, because a
 * rebuild throws away working DERP and peer state, and doubling after each
 * one so a bad key does not churn the board every few minutes all day. */
#define REBUILD_MIN_US  ((int64_t)10 * 60 * 1000000)
#define REBUILD_MAX_US  ((int64_t)60 * 60 * 1000000)
/* Hostinfo.IPNVersion: the Tailscale release whose capability version
 * MicroLink speaks. MICROLINK_CAPABILITY_VERSION is 131, and 131 first shipped in
 * Tailscale v1.92.0 (tailcfg.go CurrentCapabilityVersion: 130 in v1.90.x,
 * 131 in v1.92.0; the v1.92.0 tag is commit 822adaa25). Without it the admin
 * console shows no version and refuses Edit machine IP ("Device is too old",
 * GitHub #8). version.Long() shape, as Tailscale's own builds send it; the
 * second hash is zeros because there is no other repository. Change it only
 * with MICROLINK_CAPABILITY_VERSION, from the same table: claiming a newer client
 * than the capability version tells the console the board can do things it
 * cannot. */
#define TAILNET_IPN_VERSION "1.92.0-t822adaa25-g000000000"
_Static_assert(MICROLINK_CAPABILITY_VERSION == 131,
               "capability version changed: update TAILNET_IPN_VERSION from tailcfg.go");

/* After a failed microlink_init()/start(), usually no PSRAM or no NVS. */
#define START_RETRY_US  ((int64_t)60 * 1000000)
#define TICK_MS         5000

/* The web server starts before tailnet_start() (main.c), so tailnet_get()
 * and tailnet_configure() can be called while these are still NULL; both
 * check. They are created from static storage, so a low-memory boot cannot
 * leave them NULL for good. */
static StaticEventGroup_t s_ev_buf;
static StaticSemaphore_t s_lock_buf;
static EventGroupHandle_t s_ev;
/* Guards s_ml against the web UI reading it while the task tears it down.
 * Held only for pointer swaps and short reads, never across a stop. */
static SemaphoreHandle_t s_lock;
static microlink_t *s_ml;
/* Instances microlink_destroy() could not free because a task was still
 * running on them. Only this task touches them: it retries
 * microlink_reap() on every pass until each is freed. Before, such an
 * instance was dropped: about 7 KB of internal RAM and up to about 600 KB of
 * PSRAM lost each time, in exactly the state the rebuild timer fires in
 * (Wi-Fi up, internet down). */
#define ZOMBIES_MAX 4
static microlink_t *s_zombie[ZOMBIES_MAX];

/* Settings. Written by tailnet_configure() under s_lock, read by the task. */
static bool s_enabled;
static char s_key[KEY_MAX + 1];
static bool s_forget_pending;
static bool s_registered;           /* registered, and the auth key erased */
/* The key MicroLink was started with. It reads it later, from its own task,
 * so it must outlive bring_up(); it is wiped once the node has registered. */
static char s_key_live[KEY_MAX + 1];

static tailnet_state_t s_state = TAILNET_OFF;

const char *tailnet_state_name(tailnet_state_t s)
{
    switch (s) {
    case TAILNET_OFF:        return "off";
    case TAILNET_NO_KEY:     return "no key";
#ifdef CONFIG_UPSA_NET_ETHERNET
    case TAILNET_WAITING:    return "waiting for the network";
#else
    case TAILNET_WAITING:    return "waiting for Wi-Fi";
#endif
    case TAILNET_CONNECTING: return "connecting";
    case TAILNET_CONNECTED:  return "connected";
    case TAILNET_ERROR:      return "error";
    case TAILNET_KEY_REFUSED: return "key refused";
    case TAILNET_TOO_LARGE:  return "tailnet too large";
    }
    return "?";
}

static void load_settings(void)
{
    nvs_handle_t h;
    s_enabled = false;
    s_key[0] = '\0';
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t on = 0, reg = 0;
    size_t len = sizeof(s_key);
    nvs_get_u8(h, NVS_KEY_ON, &on);
    nvs_get_u8(h, NVS_KEY_REG, &reg);
    s_registered = reg != 0;
    if (nvs_get_str(h, NVS_KEY_KEY, s_key, &len) != ESP_OK) s_key[0] = '\0';
    nvs_close(h);
    s_enabled = on != 0;
}

/* A Tailscale auth key: "tskey-" and then letters, digits and dashes. Checked
 * so a stray paste -- an API key, a URL, a key with a trailing newline -- is
 * refused at the form rather than failing silently at the control plane. */
static bool key_plausible(const char *k)
{
    size_t n = strlen(k);
    if (n < 16 || n > KEY_MAX || strncmp(k, "tskey-", 6) != 0) return false;
    for (size_t i = 0; i < n; i++) {
        if (!isalnum((unsigned char)k[i]) && k[i] != '-' && k[i] != '_') return false;
    }
    return true;
}

static esp_err_t task_start(void);

esp_err_t tailnet_configure(bool enabled, const char *key, bool forget)
{
    if (!forget && key && key[0] && !key_plausible(key)) return ESP_ERR_INVALID_ARG;
    /* Not started yet: refuse rather than store a change the task would not
     * be told about (the page says "could not save" and can be retried). */
    if (!s_lock || !s_ev) return ESP_ERR_INVALID_STATE;
    /* Before anything is stored, so a change is never kept that nobody acts on. */
    esp_err_t err = enabled || forget ? task_start() : ESP_OK;
    if (err != ESP_OK) return err;

    nvs_handle_t h;
    err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (forget) {
        nvs_erase_key(h, NVS_KEY_KEY);
        nvs_erase_key(h, NVS_KEY_REG);
        enabled = false;
    } else if (key && key[0]) {
        err = nvs_set_str(h, NVS_KEY_KEY, key);
        if (err == ESP_OK) nvs_erase_key(h, NVS_KEY_REG);    /* a new key: register afresh */
    }
    if (err == ESP_OK) err = nvs_set_u8(h, NVS_KEY_ON, enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_enabled = enabled;
    if (forget) {
        s_key[0] = '\0';
        s_registered = false;
        s_forget_pending = true;
    } else if (key && key[0]) {
        strlcpy(s_key, key, sizeof(s_key));
        s_registered = false;
    }
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "settings changed: %s%s", enabled ? "on" : "off",
             forget ? ", key and identity forgotten" : "");
    xEventGroupSetBits(s_ev, EV_RECONFIG);
    return ESP_OK;
}

void tailnet_get(tailnet_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) {                   /* before tailnet_start(): report off */
        out->state = TAILNET_OFF;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->state = s_state;
    out->enabled = s_enabled;
    out->key_set = s_key[0] != '\0';
    out->registered = s_registered;
    if (s_ml && s_state == TAILNET_CONNECTED) {
        uint32_t ip = microlink_get_vpn_ip(s_ml);
        if (ip) microlink_ip_to_str(ip, out->ip);
        out->peers = microlink_get_peer_count(s_ml);
    }
    /* The node key's expiry from the netmap, so the page can
     * warn before the board drops off the tailnet. */
    if (s_ml) out->key_expiry = (long long)microlink_get_key_expiry(s_ml);
    xSemaphoreGive(s_lock);
}

/* The LAN coming and going: the station, or the cable on a board without a
 * radio (which has no WIFI_EVENT to register for). */
#ifdef CONFIG_UPSA_NET_ETHERNET
#define EVENT_GOT_IP     IP_EVENT_ETH_GOT_IP
#define EVENT_LOST_BASE  ETH_EVENT
#define EVENT_LOST_ID    ETHERNET_EVENT_DISCONNECTED
#else
#define EVENT_GOT_IP     IP_EVENT_STA_GOT_IP
#define EVENT_LOST_BASE  WIFI_EVENT
#define EVENT_LOST_ID    WIFI_EVENT_STA_DISCONNECTED
#endif

/* Event handlers: record and return. See the note at the top of the file. */
static void on_net_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == EVENT_GOT_IP) {
        xEventGroupSetBits(s_ev, EV_GOT_IP);
    } else if (base == EVENT_LOST_BASE && id == EVENT_LOST_ID) {
        xEventGroupSetBits(s_ev, EV_LOST);
    }
}

static void set_state(tailnet_state_t st)
{
    if (st == s_state) return;
    ESP_LOGI(TAG, "%s -> %s", tailnet_state_name(s_state), tailnet_state_name(st));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state = st;
    xSemaphoreGive(s_lock);
}

/* An instance whose stop timed out is kept here and freed by
 * microlink_reap() once its last task has exited, never freed under a running
 * task. */
static void keep_zombie(microlink_t *ml)
{
    for (int i = 0; i < ZOMBIES_MAX; i++) {
        if (!s_zombie[i]) {
            s_zombie[i] = ml;
            ESP_LOGW(TAG, "a stopped instance is still winding down; it is freed when it has");
            return;
        }
    }
    /* Four stuck at once means something holds them for good; the old
     * behaviour (a logged leak) rather than an unbounded list. */
    ESP_LOGE(TAG, "too many stopped instances still winding down; this one is leaked");
}

static void reap_zombies(void)
{
    for (int i = 0; i < ZOMBIES_MAX; i++) {
        if (s_zombie[i] && microlink_reap(s_zombie[i])) {
            s_zombie[i] = NULL;
            ESP_LOGI(TAG, "a stopped instance has been freed");
        }
    }
}

/* Detach under the lock, stop outside it. microlink_destroy() stops first and
 * waits for the tasks; if one will not exit it frees nothing (no
 * use-after-free under a running task) and the instance waits in s_zombie. */
static void teardown(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    microlink_t *ml = s_ml;
    s_ml = NULL;
    xSemaphoreGive(s_lock);
    if (!ml) return;
    ESP_LOGI(TAG, "stopping Tailscale");
    if (!microlink_destroy(ml)) keep_zombie(ml);
}

/* The node has registered and has an address: erase the auth key from flash
 * and from RAM. The node key MicroLink keeps is the identity from here on. */
static void erase_auth_key(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, NVS_KEY_KEY);
    nvs_set_u8(h, NVS_KEY_REG, 1);
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return;               /* kept, and tried again next time */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_key, 0, sizeof(s_key));
    s_registered = true;
    xSemaphoreGive(s_lock);
    memset(s_key_live, 0, sizeof(s_key_live));
    ESP_LOGI(TAG, "registered: the auth key is erased");
}

/* Node key rotated for the auth key now in use: at most once per
 * key, so a key that is refused anyway does not rotate on every attempt. */
static bool s_rotated;

/* The node key was refused: forget that we were registered, so the page asks
 * for a new auth key. */
static void forget_registration(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_REG);
        nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_registered = false;
    xSemaphoreGive(s_lock);
}

static bool bring_up(void)
{
    /* microlink_init() copies the config struct but not the strings it points
     * at, and reads the key later, from its coordinator task, when it
     * registers. So the key it is given has to outlive this call and must not
     * change under it: a copy only this task writes, and only between
     * instances -- teardown() has always run before this. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_key_live, s_key, sizeof(s_key_live));
    xSemaphoreGive(s_lock);

    /* The board's own name, so the tailnet's machine list, the router's
     * client list and the setup AP all show the same ups-esp32-XXXX.
     * netmgr_hostname() is static storage. */
    microlink_config_t cfg = {
        .auth_key = s_key_live,      /* "" once registered: MicroLink needs a string, not a key */
        .device_name = netmgr_hostname(),
        .ipn_version = TAILNET_IPN_VERSION,
        .enable_derp = true,
        .enable_stun = true,
        .enable_disco = true,
        .max_peers = 0,              /* 0: CONFIG_ML_MAX_PEERS */
    };

    microlink_t *ml = microlink_init(&cfg);
    if (!ml) {
        ESP_LOGE(TAG, "microlink_init failed");
        return false;
    }
    if (microlink_start(ml) != ESP_OK) {
        ESP_LOGE(TAG, "microlink_start failed");
        if (!microlink_destroy(ml)) keep_zombie(ml);
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ml = ml;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Tailscale starting as %s", netmgr_hostname());
    return true;
}

static void tailnet_task(void *arg)
{
    int64_t started_us = 0;          /* when this instance last started or rebound */
    int64_t rebuild_after_us = REBUILD_MIN_US;
    int64_t retry_at_us = 0;         /* after a failed start */
    int64_t erase_retry_us = 0;      /* the auth key erase, after a failed commit */
    bool was_connected = false;

    for (;;) {
        EventBits_t ev = xEventGroupWaitBits(s_ev, EV_GOT_IP | EV_LOST | EV_RECONFIG,
                                             pdTRUE, pdFALSE, pdMS_TO_TICKS(TICK_MS));
        int64_t now = esp_timer_get_time();
        reap_zombies();

        if (ev & EV_RECONFIG) {
            /* Any change of key or switch: start from nothing, so a new key is
             * never mixed with an instance registered under the old one. */
            teardown();
            bool forget;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            forget = s_forget_pending;
            s_forget_pending = false;
            xSemaphoreGive(s_lock);
            if (forget) {
                /* Node and machine keys too, so the next key registers a new
                 * machine instead of reviving the old one on another tailnet. */
                microlink_factory_reset();
            }
            retry_at_us = 0;
            rebuild_after_us = REBUILD_MIN_US;
            was_connected = false;
            s_rotated = false;
        }

        bool enabled, have_key, registered;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        enabled = s_enabled;
        have_key = s_key[0] != '\0';
        registered = s_registered;
        xSemaphoreGive(s_lock);

        if (!enabled || (!have_key && !registered)) {
            teardown();
            set_state(enabled ? TAILNET_NO_KEY : TAILNET_OFF);
            continue;
        }

        /* netmgr is the one source of truth for "on the network". */
        bool online = netmgr_state() == NETMGR_STA_CONNECTED;

        if (!s_ml) {
            if (!online) { set_state(TAILNET_WAITING); continue; }
            if (now < retry_at_us) continue;
            if (bring_up()) {
                started_us = now;
                set_state(TAILNET_CONNECTING);
            } else {
                retry_at_us = now + START_RETRY_US;
                set_state(TAILNET_ERROR);
            }
            continue;
        }

        /* A Wi-Fi dropout is left to MicroLink: its sockets fail and its
         * coordinator backs off and retries by itself. Tearing it down here
         * would cost a full re-registration for every router blip. When the
         * address comes back -- possibly a different one -- the control and
         * DERP links are forced to reconnect now instead of whenever their
         * backoff next wakes, which is what gets the tailnet address
         * answering again within seconds of Wi-Fi. */
        if ((ev & EV_GOT_IP) && online) {
            ESP_LOGI(TAG, "Wi-Fi is back, rebinding");
            if (microlink_rebind(s_ml) != ESP_OK) {
                teardown();              /* rebuilt on the next pass */
                continue;
            }
            started_us = now;
        }

        /* The control plane has stopped accepting the node key: expired
         * (NodeKeyExpired, Node.Expired) or the node was deleted (AuthURL).
         * Like tailscaled, the board moves to a new
         * node key and sends the old one as OldNodeKey; re-sending the
         * expired key with a new auth key is what kept it off the tailnet.
         * With no auth key kept it needs the owner: back to "no key", and the
         * next key registers with the new node key. With a key, it is tried
         * again at once; refused after a rotation, the key itself is bad. */
        if (microlink_needs_new_key(s_ml)) {
            teardown();
            bool rotated_now = false;
            if (!s_rotated && microlink_rotate_node_key() == ESP_OK) {
                s_rotated = true;
                rotated_now = true;
            }
            if (!have_key) {
                ESP_LOGW(TAG, "the node key is no longer accepted; a new auth key is needed");
                forget_registration();
            } else if (rotated_now) {
                /* Rebuilt on the next pass, with the new node key. */
                ESP_LOGW(TAG, "the node key was refused; registering again with a new node key");
            } else {
                /* Already rotated for this key (or could not rotate): the
                 * auth key is not being accepted. Wait, doubling, until the
                 * owner enters another (EV_RECONFIG starts over). */
                ESP_LOGW(TAG, "the node key was refused again; the auth key is not accepted");
                retry_at_us = now + rebuild_after_us;
                rebuild_after_us = rebuild_after_us * 2 > REBUILD_MAX_US
                                 ? REBUILD_MAX_US : rebuild_after_us * 2;
                set_state(TAILNET_KEY_REFUSED);
            }
            continue;
        }

        microlink_state_t ms = microlink_get_state(s_ml);
        /* MicroLink goes on saying connected for a while after the network has
         * gone. The instance stays, to be rebound when the address is back. */
        bool connected = online && ms == ML_STATE_CONNECTED;
        if (connected && !was_connected) {
            tailnet_status_t st;
            set_state(TAILNET_CONNECTED);
            tailnet_get(&st);
            ESP_LOGI(TAG, "on the tailnet as %s", st.ip[0] ? st.ip : "(no address yet)");
            rebuild_after_us = REBUILD_MIN_US;
        } else if (!connected) {
            /* Say why, instead of "connecting" for ever.
             * MicroLink holds off for minutes in both cases. */
            set_state(!online ? TAILNET_WAITING
                      : microlink_register_refused(s_ml) ? TAILNET_KEY_REFUSED
                      : microlink_netmap_too_large(s_ml) ? TAILNET_TOO_LARGE
                      : TAILNET_CONNECTING);
        }
        /* On every connected tick, not only the one it became connected:
         * the address can arrive a tick later, and a failed commit is tried
         * again (a minute apart) instead of leaving the key in flash until
         * the next reconnect. Only once MicroLink's own keys
         * are in flash: keys that failed to save are different
         * after a restart, and then the auth key is the only way back. */
        if (connected && have_key && now >= erase_retry_us && microlink_get_vpn_ip(s_ml) != 0) {
            if (microlink_keys_saved(s_ml)) erase_auth_key();
            else ESP_LOGW(TAG, "the node keys are not saved; keeping the auth key");
            erase_retry_us = now + 60LL * 1000 * 1000;
        }
        if (connected) started_us = now;   /* measures time spent NOT connected */
        was_connected = connected;

        /* Down too long with Wi-Fi up: rebuild. Wi-Fi being down is not
         * Tailscale's fault and is netmgr's to fix, so it does not count. */
        if (!connected && online && now - started_us > rebuild_after_us) {
            ESP_LOGW(TAG, "not on the tailnet for %llds with Wi-Fi up, rebuilding",
                     (long long)((now - started_us) / 1000000));
            teardown();
            rebuild_after_us = rebuild_after_us * 2 > REBUILD_MAX_US
                             ? REBUILD_MAX_US : rebuild_after_us * 2;
        } else if (!online) {
            started_us = now;
        }
    }
}

/* The task, the first time there is something for it to do: a board with
 * Tailscale off does not carry its stack. From tailnet_start() and, later,
 * the web server's task (tailnet_configure()), never both at once. */
static esp_err_t task_start(void)
{
    static bool s_running;
    if (s_running) return ESP_OK;
    /* Most of MicroLink runs in its own tasks, but microlink_init() generates
     * three Curve25519 key pairs on the first run, and microlink_destroy()
     * frees TLS state, both on this stack. 6 KB is a guess with margin, not a
     * measurement: CONFIG_UPSA_MEM_DIAG reports what it really uses. */
    if (xTaskCreate(tailnet_task, "tailnet", 6144, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_running = true;
    return ESP_OK;
}

esp_err_t tailnet_start(void)
{
    if (s_lock) return ESP_ERR_INVALID_STATE;     /* already started */
    /* Settings first, then the handles: once s_lock is visible the web UI
     * may read s_enabled and s_key. */
    load_settings();
    s_ev = xEventGroupCreateStatic(&s_ev_buf);
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    ESP_LOGI(TAG, "Tailscale %s%s", s_enabled ? "on" : "off",
             s_enabled && !s_key[0] ? ", but no auth key is stored" : "");

    esp_err_t err = esp_event_handler_instance_register(
        IP_EVENT, EVENT_GOT_IP, on_net_event, NULL, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(
            EVENT_LOST_BASE, EVENT_LOST_ID, on_net_event, NULL, NULL);
    }
    if (err != ESP_OK) return err;
    return s_enabled ? task_start() : ESP_OK;
}
