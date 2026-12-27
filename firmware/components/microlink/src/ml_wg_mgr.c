/**
 * @file ml_wg_mgr.c
 * @brief WireGuard Manager Task - Peer Management + DISCO
 *
 * Owns ALL peer state exclusively. Handles:
 * - Peer add/remove/update from coord task (via peer_update_queue)
 * - DISCO ping/pong with rate limiting (matching tailscaled timing)
 * - WireGuard peer provisioning via wireguard-lwip
 * - Direct path discovery and endpoint switching
 *
 * Reference: tailscale/wgengine/magicsock/magicsock.go
 *            tailscale/disco/disco.go
 */

#include "microlink_internal.h"
#include "ml_peer_evict.h"   /* local patch (GitHub #18) */
#include "ml_config_httpd.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_random.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip_addr.h"
#include "lwip/ip.h"
#include "lwip/tcpip.h"
#include "lwip/priv/tcpip_priv.h"   /* tcpip_api_call(): synchronous hand-off to the TCPIP thread */
#include "lwip/sys.h"               /* sys_thread_tcpip(): "am I the TCPIP thread" */
#include "nacl_box.h"
#include "wireguardif.h"
#include "wg_endpoint.h"   /* local patch: underlay endpoint filter */
#include "ml_disco_match.h" /* local patch: which PONGs prove a path */
#include "ml_filter.h"      /* local patch: tailnet ACLs */
#include "wireguard.h"
#include "mbedtls/base64.h"
#include <string.h>
#include <errno.h>

/* Forward declaration for zero-copy path */
extern void wireguardif_network_rx(void *arg, struct udp_pcb *pcb,
                                    struct pbuf *p, const ip_addr_t *addr, u16_t port);

static const char *TAG = "ml_wg_mgr";

/* Forward declarations */
static void disco_send_call_me_maybe(microlink_t *ml, int peer_idx);
static void disco_send_ping_to_peer(microlink_t *ml, int peer_idx, bool force);

/* ============================================================================
 * TCPIP-thread ownership (ups-driver local patch)
 *
 * This firmware builds lwIP with CONFIG_LWIP_TCPIP_CORE_LOCKING=n, so the raw
 * API (udp_sendto, netif_set_*, netif_remove, netif_list itself) and the
 * lwIP timers are only safe from the TCPIP thread; there is no core lock a
 * task could take instead. The vendored code called all of that from this
 * task, and it shared `struct wireguard_device` (peers, keypairs, the
 * ChaCha20-Poly1305 sending counter) between this task and the TCPIP thread
 * with no lock: TX in wireguardif_output() runs on TCPIP, while RX decrypt,
 * keypair rotation, keepalives and handshakes ran here. Two concurrent
 * encrypts on one keypair reuse a nonce; a torn keypair copy makes garbage.
 *
 * Fix shape: the TCPIP thread is the single owner of the WireGuard device
 * and of every raw lwIP call. This task only hands over packets and
 * commands, synchronously, through tcpip_api_call(): the message lives on
 * the caller's stack (no memp allocation that could fail, so a keypair
 * destroy or a shutdown is never dropped), the caller sleeps until the
 * TCPIP thread has run the function, and the TCPIP mailbox is FIFO, so
 * anything lwIP posted to itself before our call (a decrypted packet handed
 * to tcpip_input(), say) has been processed when the call returns. That
 * ordering is what makes the two-phase teardown at the end of
 * ml_wg_mgr_task() safe without a generation counter.
 *
 * Why synchronous and not tcpip_callback(): a one-way message needs a heap
 * context per call and can fail with ERR_MEM, the shutdown ordering would
 * then need its own fence, and the per-packet round trip (two context
 * switches, tens of microseconds) is nothing next to the ChaCha20 decrypt it
 * carries. It also gives natural backpressure: this task cannot flood the
 * 64-entry TCPIP mailbox (CONFIG_LWIP_TCPIP_RECVMBOX_SIZE) faster than lwIP
 * drains it.
 *
 * Handshakes (X25519, about 40 ms a peer at 160 MHz) now also run on the
 * TCPIP thread, as upstream already did for the lazy initiation inside
 * wireguardif_output(). That is deliberate: computing a handshake here and
 * installing only the result would need a split-phase handshake state
 * machine in the vendored protocol code, and the alternative (a device
 * mutex) would have TCPIP's TX path wait out the same 40 ms on the lock.
 * The cost is a pause of all lwIP traffic for one handshake, a few times a
 * minute at most; wireguardif_periodic() already throttles initiations to
 * one per 400 ms tick. sdkconfig.defaults.tailscale gives the TCPIP task
 * 1 KB more stack for it.
 *
 * Thread ownership after this change:
 *   struct wireguard_device and everything in it (peers[], keypairs,
 *   counters, handshake state, endpoints)   TCPIP thread only, through
 *                                            these wrappers or lwIP itself.
 *   netif_list, netif flags, netif address  TCPIP thread only.
 *   s_wg_output_pcb and udp_sendto() on it  TCPIP thread only
 *                                            (wg_udp_output_cb is reached
 *                                            only from device code).
 *   ml->wg_netif                            written on the TCPIP thread
 *                                            (attach/detach callbacks); read
 *                                            by this task between its own
 *                                            attach and detach calls, which
 *                                            sequences it by construction.
 *   ml->peers[] (the DISCO view)            this task, as before.
 *   Diagnostics only: dev->peers[i].last_rx, last_tx, last_initiation_tx,
 *   keypair .valid and .keypair_millis are read by this task without the
 *   hand-off (the trust-expiry policy and the 10 s snapshot). Each is an
 *   aligned 32-bit or bool load, atomic on the S3; a stale or mixed
 *   snapshot of two fields only affects a log line or a DISCO re-probe
 *   decision, never the crypto. dev->public_key is constant after init.
 *
 * wg_on_tcpip() runs fn(ctx) on the TCPIP thread and returns when it has
 * run. If the caller already is the TCPIP thread (sys_thread_tcpip() asks
 * lwIP's port), fn runs inline: posting to our own mailbox and waiting
 * would deadlock. Nothing may block inside an fn (no vTaskDelay, no socket
 * call, no NVS write): the TCPIP thread is every other network user's.
 * ========================================================================== */

typedef struct {
    struct tcpip_api_call_data call;    /* first: tcpip_api_call() hands this back */
    void (*fn)(void *ctx);
    void *ctx;
} wg_tcpip_msg_t;

static err_t wg_tcpip_trampoline(struct tcpip_api_call_data *call)
{
    wg_tcpip_msg_t *m = (wg_tcpip_msg_t *)call;
    m->fn(m->ctx);
    return ERR_OK;
}

static bool wg_on_tcpip(void (*fn)(void *ctx), void *ctx)
{
    if (sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)) {
        fn(ctx);                        /* already the TCPIP thread */
        return true;
    }
    wg_tcpip_msg_t m = { .fn = fn, .ctx = ctx };
    err_t err = tcpip_api_call(wg_tcpip_trampoline, &m.call);
    /* With LWIP_NETCONN_SEM_PER_THREAD (ESP-IDF's setting) the only failure
     * is the first-use allocation of this task's wait semaphore; lwIP's own
     * socket API has the same exposure. fn did not run; nothing to undo. */
    if (err != ERR_OK) {
        ESP_LOGE(TAG, "tcpip_api_call failed: %d", (int)err);
        return false;                   /* local patch (G-B13): the caller cleans up */
    }
    return true;
}

/* Raw UDP PCB the WireGuard device sends through (magicsock mode). Created
 * once, on the TCPIP thread, by wg_netif_attach_cb(); never udp_bind()ed, so
 * it takes no incoming packets; kept across stop/start cycles. */
static struct udp_pcb *s_wg_output_pcb = NULL;

/* --- wrappers: the signatures of the wireguardif_* calls they carry ------- */

typedef struct {
    struct netif *netif;
    u8_t peer_index;
    err_t (*op)(struct netif *, u8_t);
    err_t result;
} wg_peer_op_ctx_t;

static void wg_peer_op_cb(void *arg)
{
    wg_peer_op_ctx_t *c = (wg_peer_op_ctx_t *)arg;
    c->result = c->op(c->netif, c->peer_index);
}

static err_t wg_tcpip_peer_op(err_t (*op)(struct netif *, u8_t), struct netif *netif, u8_t peer_index)
{
    wg_peer_op_ctx_t c = { .netif = netif, .peer_index = peer_index, .op = op, .result = ERR_ARG };
    wg_on_tcpip(wg_peer_op_cb, &c);
    return c.result;
}

static err_t wg_tcpip_connect(struct netif *netif, u8_t peer_index)
{
    return wg_tcpip_peer_op(wireguardif_connect, netif, peer_index);
}

static err_t wg_tcpip_connect_derp(struct netif *netif, u8_t peer_index)
{
    return wg_tcpip_peer_op(wireguardif_connect_derp, netif, peer_index);
}

static err_t wg_tcpip_remove_peer(struct netif *netif, u8_t peer_index)
{
    return wg_tcpip_peer_op(wireguardif_remove_peer, netif, peer_index);
}

/* wireguardif_connect() and then peer->active = false, as one TCPIP-thread
 * step: the DISCO PONG handler fires one direct handshake and keeps the
 * retry cadence itself instead of wireguardif's 5 s timer. */
static err_t wg_connect_passive_op(struct netif *netif, u8_t peer_index)
{
    err_t r = wireguardif_connect(netif, peer_index);
    struct wireguard_device *dev = (struct wireguard_device *)netif->state;
    if (dev && peer_index < WIREGUARD_MAX_PEERS) {
        dev->peers[peer_index].active = false;
    }
    return r;
}

static err_t wg_tcpip_connect_passive(struct netif *netif, u8_t peer_index)
{
    return wg_tcpip_peer_op(wg_connect_passive_op, netif, peer_index);
}

typedef struct {
    struct netif *netif;
    u8_t peer_index;
    ip_addr_t *ip;
    u16_t *port;
    err_t result;
} wg_peer_is_up_ctx_t;

static void wg_peer_is_up_cb(void *arg)
{
    wg_peer_is_up_ctx_t *c = (wg_peer_is_up_ctx_t *)arg;
    c->result = wireguardif_peer_is_up(c->netif, c->peer_index, c->ip, c->port);
}

static err_t wg_tcpip_peer_is_up(struct netif *netif, u8_t peer_index, ip_addr_t *current_ip, u16_t *current_port)
{
    wg_peer_is_up_ctx_t c = { .netif = netif, .peer_index = peer_index,
                              .ip = current_ip, .port = current_port, .result = ERR_ARG };
    wg_on_tcpip(wg_peer_is_up_cb, &c);
    return c.result;
}

typedef struct {
    struct netif *netif;
    u8_t peer_index;
    const ip_addr_t *ip;
    const ip_addr_t *mask;
    u16_t port;
    err_t result;
} wg_peer_addr_ctx_t;

static void wg_update_endpoint_cb(void *arg)
{
    wg_peer_addr_ctx_t *c = (wg_peer_addr_ctx_t *)arg;
    c->result = wireguardif_update_endpoint(c->netif, c->peer_index, c->ip, c->port);
}

static err_t wg_tcpip_update_endpoint(struct netif *netif, u8_t peer_index, const ip_addr_t *ip, u16_t port)
{
    wg_peer_addr_ctx_t c = { .netif = netif, .peer_index = peer_index, .ip = ip, .port = port, .result = ERR_ARG };
    wg_on_tcpip(wg_update_endpoint_cb, &c);
    return c.result;
}

static void wg_add_allowed_ip_cb(void *arg)
{
    wg_peer_addr_ctx_t *c = (wg_peer_addr_ctx_t *)arg;
    c->result = wireguardif_add_allowed_ip(c->netif, c->peer_index, c->ip, c->mask);
}

static err_t wg_tcpip_add_allowed_ip(struct netif *netif, u8_t peer_index, const ip_addr_t *ip, const ip_addr_t *mask)
{
    wg_peer_addr_ctx_t c = { .netif = netif, .peer_index = peer_index, .ip = ip, .mask = mask, .result = ERR_ARG };
    wg_on_tcpip(wg_add_allowed_ip_cb, &c);
    return c.result;
}

typedef struct {
    struct netif *netif;
    struct wireguardif_peer *peer;
    u8_t *peer_index;
    err_t result;
} wg_add_peer_ctx_t;

static void wg_add_peer_cb(void *arg)
{
    wg_add_peer_ctx_t *c = (wg_add_peer_ctx_t *)arg;
    c->result = wireguardif_add_peer(c->netif, c->peer, c->peer_index);
}

static err_t wg_tcpip_add_peer(struct netif *netif, struct wireguardif_peer *p, u8_t *peer_index)
{
    wg_add_peer_ctx_t c = { .netif = netif, .peer = p, .peer_index = peer_index, .result = ERR_ARG };
    wg_on_tcpip(wg_add_peer_cb, &c);
    return c.result;
}

static void wg_periodic_cb(void *arg)
{
    wireguardif_periodic((struct netif *)arg);
}

static void wg_tcpip_periodic(struct netif *netif)
{
    wg_on_tcpip(wg_periodic_cb, netif);
}

typedef struct {
    void *device;
    struct pbuf *p;
    const ip_addr_t *addr;
    u16_t port;
} wg_rx_ctx_t;

static void wg_network_rx_cb(void *arg)
{
    wg_rx_ctx_t *c = (wg_rx_ctx_t *)arg;
    wireguardif_network_rx(c->device, NULL, c->p, c->addr, c->port);   /* frees p */
}

/* Hand one received WireGuard datagram to the device. Takes the pbuf. */
static void wg_tcpip_network_rx(void *device, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    wg_rx_ctx_t c = { .device = device, .p = p, .addr = addr, .port = port };
    /* local patch: if the hand-off failed nobody took p. */
    if (!wg_on_tcpip(wg_network_rx_cb, &c)) pbuf_free(p);
}

/* --- netif attach / detach ----------------------------------------------- */

typedef struct {
    microlink_t *ml;
    struct netif *netif;
} wg_netif_ctx_t;

/* Splice the fully configured netif into netif_list and bring it up. This is
 * what netif_add() does (minus the init callback it insists on), and it has
 * to run on the TCPIP thread: ip_route() walks netif_list for every packet.
 * ml->wg_netif is published here, last, so the TCPIP thread never sees a
 * half-configured device and nothing else sees it before lwIP does. The
 * output PCB is created here too (udp_new() is raw API). */
#if LWIP_IPV6
/* local patch: the tunnel carries IPv4 only (inner IPv6 is
 * dropped on receive, wireguardif.c). A route lookup that ever picked this
 * netif for IPv6 would have called a NULL output_ip6. */
static err_t wg_netif_output_ip6_none(struct netif *netif, struct pbuf *p,
                                      const ip6_addr_t *ipaddr)
{
    (void)netif; (void)p; (void)ipaddr;
    return ERR_RTE;
}
#endif

static void wg_netif_attach_cb(void *arg)
{
    wg_netif_ctx_t *c = (wg_netif_ctx_t *)arg;
    /* local patch: netif_add() would number the netif; the
     * hand splice below left num 0, the loopback netif's, so
     * netif_get_by_index() found this one under the loopback's index. Take
     * the lowest number nothing else uses. */
    {
        u8_t num = 1;
        for (bool clash = true; clash && num < 255; ) {
            clash = false;
            for (struct netif *n = netif_list; n; n = n->next) {
                if (n != c->netif && n->num == num) { clash = true; num++; break; }
            }
        }
        c->netif->num = num;
    }
#if LWIP_IPV6
    c->netif->output_ip6 = wg_netif_output_ip6_none;
#endif
    if (!s_wg_output_pcb) {
        struct udp_pcb *pcb = udp_new();
        if (pcb) {
            /* Source port matches the DISCO socket; tos=0xB8 = DSCP 46 (EF).
             * Not udp_bind()ed: incoming 51820 stays with the DISCO BSD
             * socket; udp_sendto() only needs local_port set. */
            pcb->local_port = 51820;
            pcb->tos = 0xB8;
        } else {
            ESP_LOGE(TAG, "udp_new() for the WG output PCB failed");
        }
        s_wg_output_pcb = pcb;
    }
    /* local patch: WireGuard leaves from the port DISCO and
     * STUN actually hold, set on every attach (the PCB outlives instances).
     * microlink_start() falls back to an ephemeral port when 51820 is taken
     * (an instance still winding down), and data from a fixed
     * 51820 then went out of a port no socket of ours reads. */
    if (s_wg_output_pcb && c->ml->disco_local_port) {
        s_wg_output_pcb->local_port = c->ml->disco_local_port;
    }
    c->netif->next = netif_list;
    netif_list = c->netif;
    netif_set_up(c->netif);
    netif_set_link_up(c->netif);
    c->ml->wg_netif = c->netif;
}

/* Teardown phase 1: unpublish and take the netif out of lwIP. After this
 * returns no new lwIP work can reach the netif: it is not in netif_list
 * (ip_route() cannot pick it), ml->wg_netif is NULL (nothing in this
 * component hands it packets or commands), and the periodic timer, had the
 * vendored code armed one, is cancelled. Packets lwIP already queued to
 * itself for this netif (tcpip_input() from an earlier decrypt) are still
 * in the mailbox; they touch only the netif struct, which stays allocated
 * until phase 2 has drained them. */
static void wg_netif_detach_cb(void *arg)
{
    wg_netif_ctx_t *c = (wg_netif_ctx_t *)arg;
    c->ml->wg_netif = NULL;
    wireguardif_shutdown(c->netif);
    netif_set_link_down(c->netif);
    netif_set_down(c->netif);
    netif_remove(c->netif);
}

/* Teardown phase 2: free the device (every peer's keypairs). Posted after
 * phase 1 returned, so the FIFO mailbox has delivered every message queued
 * before it, including any tcpip_input() of a packet decrypted before the
 * detach. The netif struct itself is freed by the caller once this returns,
 * for the same reason. */
static void wg_device_free_cb(void *arg)
{
    wg_netif_ctx_t *c = (wg_netif_ctx_t *)arg;
    wireguardif_free(c->netif);
}

/* DISCO message types */
#define DISCO_MSG_PING          0x01
#define DISCO_MSG_PONG          0x02
#define DISCO_MSG_CALL_ME_MAYBE 0x03

/* DISCO magic bytes: "TS" + sparkles emoji UTF-8 */
static const uint8_t DISCO_MAGIC[6] = { 'T', 'S', 0xf0, 0x9f, 0x92, 0xac };

#define DISCO_TXID_LEN 12
#define DISCO_NONCE_LEN 24

/* Check if an IP (host byte order) is a LAN address */
static inline bool is_lan_ip(uint32_t ip) {
    return ((ip >> 24) == 10) ||                       /* 10.x.x.x */
           ((ip >> 16) == 0xC0A8) ||                   /* 192.168.x.x */
           (((ip >> 16) & 0xFFF0) == 0xAC10);          /* 172.16-31.x.x */
}

/* local patch (upstream 3f2216a): copy a netmap (or patch)
 * endpoint list, keeping only what can be a peer's real address. A 100.x
 * endpoint would be routed into the tunnel, loopback/multicast/link-local
 * are no path at all. IPv6 entries are kept: nothing sends to them. */
static void ml_copy_endpoints(ml_peer_t *p, const ml_peer_update_t *u) {
    int n = 0;
    for (int i = 0; i < u->endpoint_count && i < ML_MAX_ENDPOINTS; i++) {
        if (!u->endpoints[i].is_ipv6 &&
            (u->endpoints[i].port == 0 || !wg_endpoint_ip4_is_valid_underlay(u->endpoints[i].ip))) continue;
        p->endpoints[n].ip = u->endpoints[i].ip;
        p->endpoints[n].port = u->endpoints[i].port;
        p->endpoints[n].is_ipv6 = u->endpoints[i].is_ipv6;
        n++;
    }
    p->endpoint_count = n;
}

/* Pending DISCO probe tracking */
typedef struct {
    uint8_t txid[DISCO_TXID_LEN];
    uint32_t dest_ip;
    uint16_t dest_port;
    uint64_t sent_ms;
    int peer_index;
    bool active;
} disco_probe_t;

/* local patch (upstream 2cfc1fb): one probe per destination,
 * so twice the slots. */
#define MAX_PENDING_PROBES 64
/* local patch: in PSRAM where the build allows it (Rev B), not internal RAM. */
static EXT_RAM_BSS_ATTR disco_probe_t pending_probes[MAX_PENDING_PROBES];

/* ============================================================================
 * Base64 Key Encoding (wireguard-lwip API requires base64 keys)
 * ========================================================================== */

static void key_to_base64(const uint8_t *key, char *b64, size_t b64_size) {
    size_t olen = 0;
    mbedtls_base64_encode((unsigned char *)b64, b64_size, &olen, key, 32);
    b64[olen] = '\0';
}

/* ============================================================================
 * UDP Send Helper — routes via BSD socket or zero-copy PCB
 *
 * All direct DISCO/WG UDP sends go through this function.
 * dest_ip is HOST byte order, dest_port is HOST byte order.
 * ========================================================================== */

static inline bool disco_has_udp_path(const microlink_t *ml) {
#ifdef CONFIG_ML_ZERO_COPY_WG
    if (ml->zc.pcb) return true;
#endif
    return (ml->disco_sock4 >= 0);
}

static int disco_udp_sendto(microlink_t *ml, const uint8_t *data, size_t len,
                             uint32_t dest_ip_hbo, uint16_t dest_port) {
    /* local patch: every direct DISCO send (probe rounds, the
     * CallMeMaybe probes, PONGs) goes to an underlay address or nowhere. A
     * tailnet 100.x destination would go out through the tunnel, and a PONG
     * from it would make it the peer's "direct path". */
    if (dest_port == 0 || !wg_endpoint_ip4_is_valid_underlay(dest_ip_hbo)) return -1;
#ifdef CONFIG_ML_ZERO_COPY_WG
    if (ml->zc.pcb) {
        return (ml_zerocopy_send(ml, data, len, dest_ip_hbo, dest_port) == ESP_OK) ? len : -1;
    }
#endif
    if (ml->disco_sock4 < 0) return -1;

    struct sockaddr_in dest;
    memset(&dest, 0, sizeof(dest));
    dest.sin_family = AF_INET;
    dest.sin_port = htons(dest_port);
    dest.sin_addr.s_addr = htonl(dest_ip_hbo);

    return ml_sendto(ml->disco_sock4, data, len, MSG_DONTWAIT,
                  (struct sockaddr *)&dest, sizeof(dest));
}

/* ============================================================================
 * WireGuard Output Callbacks (for magicsock mode)
 * ========================================================================== */

/* Called by wireguard-lwip when a peer has no direct endpoint (DERP relay) */
static err_t wg_derp_output_cb(const uint8_t *peer_public_key,
                                const uint8_t *data, size_t len, void *ctx) {
    microlink_t *ml = (microlink_t *)ctx;
    if (!ml || !ml->derp.connected) {
        /* local patch (T5, G-B8): one line per 10 s, not one per packet. */
        static uint32_t s_derp_down_drops = 0;
        static int64_t s_derp_down_log;
        ++s_derp_down_drops;
        if (ml_drop_log_due(&s_derp_down_log))
            ESP_LOGW(TAG, "DERP output cb: not connected, dropping %d bytes (%lu so far)",
                     (int)len, (unsigned long)s_derp_down_drops);
        return ERR_CONN;
    }

    /* Log WG handshake initiations with key and one-time hex dump */
    if (len >= 4 && data[0] == 0x01) {
        static int init_dump_count = 0;
        const char *hostname = "?";
        for (int i = 0; i < ml->peer_count; i++) {
            if (memcmp(ml->peers[i].public_key, peer_public_key, 32) == 0) {
                hostname = ml->peers[i].hostname;
                break;
            }
        }
        /* Back to ESP_LOGI (compiled out by CONFIG_LOG_MAXIMUM_LEVEL=2) now that
         * the DERP send path is proven working — this fires per handshake init
         * (incl. offline DERP peers retrying ~every 5s) and was steady SD noise.
         * To re-trace the egress, set WG_HS_TRACE=1 in wireguardif.c: its
         * [WG_OUT_OK path=DERP derp_fn=1] line is the equivalent signal.
         * local patch (T5): this firmware logs at INFO, so DEBUG it is. */
        ESP_LOGD(TAG, "WG INIT -> %s len=%d key=%02x%02x%02x%02x%02x%02x%02x%02x",
                 hostname, (int)len,
                 peer_public_key[0], peer_public_key[1],
                 peer_public_key[2], peer_public_key[3],
                 peer_public_key[4], peer_public_key[5],
                 peer_public_key[6], peer_public_key[7]);

        /* Dump first handshake fully for byte-level verification */
        if (init_dump_count < 1 && len == 148) {
            init_dump_count++;
            /* WG handshake init: type(1) reserved(3) sender(4) ephemeral(32)
             * enc_static(48) enc_timestamp(28) mac1(16) mac2(16) = 148 */
            ESP_LOGI(TAG, "  type=%02x res=%02x%02x%02x sender=%02x%02x%02x%02x",
                     data[0], data[1], data[2], data[3],
                     data[4], data[5], data[6], data[7]);
            ESP_LOGI(TAG, "  ephemeral=%02x%02x%02x%02x...%02x%02x%02x%02x",
                     data[8], data[9], data[10], data[11],
                     data[36], data[37], data[38], data[39]);
            ESP_LOGI(TAG, "  mac1=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                     data[116], data[117], data[118], data[119],
                     data[120], data[121], data[122], data[123],
                     data[124], data[125], data[126], data[127],
                     data[128], data[129], data[130], data[131]);
            ESP_LOGI(TAG, "  mac2=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                     data[132], data[133], data[134], data[135],
                     data[136], data[137], data[138], data[139],
                     data[140], data[141], data[142], data[143],
                     data[144], data[145], data[146], data[147]);
        }
    }

    esp_err_t err = ml_derp_queue_send(ml, peer_public_key, data, len);
    return (err == ESP_OK) ? ERR_OK : ERR_MEM;
}

/* wg_udp_output_cb below is called by wireguard-lwip for every packet it
 * sends over direct UDP (magicsock): data from wireguardif_output(), and
 * keepalives, handshake initiations and responses from the RX and periodic
 * paths. All of those now run on the TCPIP thread (see the ownership note
 * at the top of this file), which is the only thread the raw udp_sendto()
 * on s_wg_output_pcb is legal from. BSD sendto() cannot be used here: it
 * posts to the TCPIP thread and waits, a deadlock from that thread. */

/* Pin the magicsock WG output PCB to a specific upstream netif via
 * udp_bind_netif. Called from main code to support Phase 1.5e exit-node
 * mode where netif_default is flipped to the WG netif. */
static void pin_wg_output_cb(void *ctx)
{
    udp_bind_netif(s_wg_output_pcb, (const struct netif *)ctx);
}

esp_err_t microlink_pin_wg_output_netif(microlink_t *ml, struct netif *upstream)
{
    /* Remember the upstream (STA) netif so the coord + DERP tasks can pin
     * their own self-origin sockets to it on (re)connect — see
     * ml_bind_sock_to_upstream(). upstream == NULL (exit-node off) clears it. */
    if (ml) ml->upstream_netif = (void *)upstream;
    if (!s_wg_output_pcb) return ESP_ERR_INVALID_STATE;
    wg_on_tcpip(pin_wg_output_cb, (void *)upstream);   /* synchronous; see the ownership note */
    return ESP_OK;
}

/* SPIRAM-backed custom pbuf used by wg_udp_output_cb. The wrapper struct
 * itself stays on INTERNAL heap (tiny — ~32 B) because lwIP and the WiFi
 * driver may touch pbuf metadata from contexts where SPIRAM access is
 * unsafe (cache-disable windows during SPI flash writes). Only the bulk
 * data payload lives in SPIRAM — that buffer is only read by the WiFi
 * driver's TX path, which already handles SPIRAM→internal-DMA copy
 * transparently. */
typedef struct {
    struct pbuf_custom pc;
    void *data_spiram;
} ml_spiram_pbuf_t;

static void ml_spiram_pbuf_free_fn(struct pbuf *p) {
    /* pbuf_custom.pbuf == p; ml_spiram_pbuf_t starts at pc which is the
     * same address. Free the SPIRAM payload first, then the wrapper. */
    ml_spiram_pbuf_t *wrap = (ml_spiram_pbuf_t *)p;
    heap_caps_free(wrap->data_spiram);
    heap_caps_free(wrap);
}

static err_t wg_udp_output_cb(uint32_t dest_ip, uint16_t dest_port,
                                const uint8_t *data, size_t len, void *ctx) {
    microlink_t *ml = (microlink_t *)ctx;
    if (!ml) return ERR_CONN;

    /* Log WG packets sent via direct UDP.
     * local patch (T5): DEBUG; at INFO this was one 115200-baud console line
     * per packet, on the TCPIP thread. */
    uint32_t ip_host = ntohl(dest_ip);
    (void)ip_host;   /* unused when DEBUG is compiled out */
    ESP_LOGD(TAG, "WG UDP TX: %d bytes -> %d.%d.%d.%d:%d type=%d",
             (int)len,
             (int)((ip_host >> 24) & 0xFF), (int)((ip_host >> 16) & 0xFF),
             (int)((ip_host >> 8) & 0xFF), (int)(ip_host & 0xFF),
             (int)dest_port,
             len >= 1 ? data[0] : -1);

    /* Raw PCB send: TCPIP thread only. The caller chain guarantees it; the
     * check is cheap (a task-handle compare) and reports a regression once. */
    if (!sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            ESP_LOGE(TAG, "wg_udp_output_cb off the TCPIP thread; packet dropped");
        }
        return ERR_IF;
    }
    if (!s_wg_output_pcb) return ERR_CONN;

    /* local patch: never send WireGuard to a non-underlay
     * address. A 100.x destination is routed into the WireGuard netif, which
     * encrypts it and comes back here: unbounded recursion on the TCPIP
     * thread. wireguardif refuses to store such an endpoint; this is the
     * last line. */
    if (dest_port == 0 || !wg_endpoint_ip4_is_valid_underlay(ip_host)) return ERR_RTE;

    /* Throughput-stability fix (2026-05-24, re-applied after the WiFi
     * channel-mismatch fix uncovered this as the residual stutter
     * source): the original `pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM)`
     * goes to lwIP's internal-DRAM pool. Under sustained ~140 pps to a
     * single peer that pool fragments, and 1312-byte mem_malloc starts
     * failing (-1 ERR_MEM) at ~5/sec, producing visible speedtest
     * stuttering. Move the per-packet payload to SPIRAM via the
     * standard pbuf_alloced_custom() pattern — we have 8 MB of SPIRAM
     * idle and the ~10 us extra latency is invisible next to the WG
     * crypto cost. Wrapper struct stays on INTERNAL heap (tiny, ~16 B)
     * because lwIP/WiFi may touch pbuf metadata from contexts where
     * SPIRAM access is unsafe (cache-disable windows). */
    /* PBUF_TRANSPORT headroom so lwIP can prepend UDP+IP+Ether headers
     * in-place into the SPIRAM buffer instead of allocating a new
     * internal-DRAM pbuf for them per packet. lwIP positions the payload
     * at `payload_mem + LWIP_MEM_ALIGN_SIZE(layer_offset)`, so the
     * memcpy offset MUST match that exact computation (the earlier
     * attempt used the raw layer value and shipped corrupted data
     * because the aligned offset was 2 B off — fixed here by using the
     * same LWIP_MEM_ALIGN_SIZE macro for both sides). */
    const u16_t hdr_offset = (u16_t)LWIP_MEM_ALIGN_SIZE((u16_t)PBUF_TRANSPORT);
    const u16_t total_len = (u16_t)(hdr_offset + len);
    ml_spiram_pbuf_t *wrap = heap_caps_malloc(sizeof(*wrap),
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!wrap) return ERR_MEM;
    wrap->data_spiram = heap_caps_malloc(total_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wrap->data_spiram) {
        heap_caps_free(wrap);
        return ERR_MEM;
    }
    memcpy((uint8_t *)wrap->data_spiram + hdr_offset, data, len);
    wrap->pc.custom_free_function = ml_spiram_pbuf_free_fn;
    struct pbuf *p = pbuf_alloced_custom(PBUF_TRANSPORT, (u16_t)len, PBUF_REF,
                                          &wrap->pc, wrap->data_spiram, total_len);
    if (!p) {
        heap_caps_free(wrap->data_spiram);
        heap_caps_free(wrap);
        return ERR_MEM;
    }

    ip_addr_t dst;
    IP_SET_TYPE_VAL(dst, IPADDR_TYPE_V4);
    ip4_addr_set_u32(ip_2_ip4(&dst), dest_ip);  /* already network byte order */

    err_t err = udp_sendto(s_wg_output_pcb, p, &dst, dest_port);
    pbuf_free(p);
    return err;
}

/* ============================================================================
 * WireGuard Interface Initialization
 * ========================================================================== */

/* local patch (upstream 82f05fd/a379946): tailnet packet filter
 * hooks, called by wireguardif on the TCPIP thread. The filter's local
 * address follows ml->vpn_ip, which the coord task can change at any time;
 * the per-instance cache only saves taking the filter lock per packet. */
static bool wg_filter_rx_cb(void *ctx, const uint8_t *pkt, size_t len) {
    microlink_t *ml = (microlink_t *)ctx;
    uint32_t self = ml->vpn_ip;
    if (self != ml->filter_local_ip) {
        ml_filter_set_local(self);
        ml->filter_local_ip = self;
    }
    return ml_filter_check_inbound(pkt, len, (uint32_t)ml_get_time_ms());
}

static void wg_filter_tx_cb(void *ctx, const uint8_t *pkt, size_t len) {
    (void)ctx;
    ml_filter_note_outbound(pkt, len, (uint32_t)ml_get_time_ms());
}

static esp_err_t wg_init_interface(microlink_t *ml) {
    /* Convert our WG private key to base64 */
    char privkey_b64[64];
    key_to_base64(ml->wg_private_key, privkey_b64, sizeof(privkey_b64));

    /* Allocate lwIP netif */
    struct netif *netif = (struct netif *)calloc(1, sizeof(struct netif));
    if (!netif) {
        ESP_LOGE(TAG, "Failed to allocate WG netif");
        return ESP_FAIL;
    }

    /* Prepare init data */
    struct wireguardif_init_data wg_init = {0};
    wg_init.private_key = privkey_b64;
    wg_init.listen_port = 51820;
    wg_init.bind_netif = NULL;

    /* Disable internal socket binding (we use magicsock mode) */
    wireguardif_disable_socket_bind();

    /* Initialize WireGuard netif */
    netif->state = &wg_init;
    err_t err = wireguardif_init(netif);
    if (err != ERR_OK) {
        ESP_LOGE(TAG, "wireguardif_init failed: %d", err);
        free(netif);
        return ESP_FAIL;
    }

    /* Set IP addresses: our VPN IP (or temporary until we get one) */
    if (ml->vpn_ip != 0) {
        uint8_t a = (ml->vpn_ip >> 24) & 0xFF;
        uint8_t b = (ml->vpn_ip >> 16) & 0xFF;
        uint8_t c = (ml->vpn_ip >> 8) & 0xFF;
        uint8_t d = ml->vpn_ip & 0xFF;
        IP4_ADDR(&netif->ip_addr.u_addr.ip4, a, b, c, d);
    } else {
        IP4_ADDR(&netif->ip_addr.u_addr.ip4, 100, 64, 0, 1);  /* temp */
    }
    IP4_ADDR(&netif->netmask.u_addr.ip4, 255, 192, 0, 0);     /* /10 */
    IP4_ADDR(&netif->gw.u_addr.ip4, 0, 0, 0, 0);

    /* tcpip_input: the device hands a decrypted packet to lwIP as a mailbox
     * message rather than calling ip_input() inline. The decrypt itself now
     * runs on the TCPIP thread (wg_tcpip_network_rx), so this is a post to
     * our own mailbox: it keeps the 2026-05-24 throughput behaviour and
     * keeps ip_input() out of the receive path's call depth. */
    netif->input = tcpip_input;

    /* Register output callbacks for magicsock mode. Device fields, written
     * before lwIP can see the netif, so no hand-off is needed yet. */
    wireguardif_set_derp_output(netif, wg_derp_output_cb, ml);
#if defined(CONFIG_ML_PACKET_FILTER_ENFORCE) || defined(CONFIG_ML_PACKET_FILTER_LOG)
    wireguardif_set_ip_filter(netif, wg_filter_rx_cb, wg_filter_tx_cb, ml);   /* local patch */
#else
    /* local patch: the destination check still runs with the filter off */
    wireguardif_set_ip_filter(netif, wg_filter_rx_cb, NULL, ml);
#endif
    wireguardif_set_udp_output(netif, wg_udp_output_cb, ml);

    /* On cellular AT socket bridge, force all WG output through DERP relay.
     * AT sockets are TCP-only, so direct UDP is impossible.
     * PPP mode has real lwIP sockets with UDP, so allow direct connections. */
#if CONFIG_ML_ENABLE_CELLULAR
    {
        bool at_ready = ml_at_socket_is_ready();
        ESP_LOGI(TAG, "Cellular mode: at_socket_ready=%d, force_derp=%d", at_ready, at_ready);
        if (at_ready) {
            wireguardif_force_derp_output(netif, true);
            ESP_LOGI(TAG, "Cellular AT socket: forcing DERP output (direct UDP disabled)");
        } else {
            ESP_LOGI(TAG, "Cellular PPP mode: direct UDP ENABLED");
        }
    }
#endif

    /* Everything above configured a netif lwIP cannot see yet. Attach it on
     * the TCPIP thread (wg_netif_attach_cb): output PCB, netif_list splice,
     * up, and only then ml->wg_netif. Synchronous: from here on
     * ml->wg_netif is set and the device is live. */
    {
        wg_netif_ctx_t actx = { .ml = ml, .netif = netif };
        wg_on_tcpip(wg_netif_attach_cb, &actx);
    }

    /* Verify WG device public key matches our expected key */
    {
        struct wireguard_device *dev = (struct wireguard_device *)netif->state;
        if (dev) {
            bool match = (memcmp(dev->public_key, ml->wg_public_key, 32) == 0);
            ESP_LOGI(TAG, "WG device pubkey: %02x%02x%02x%02x... %s ml->wg_public_key",
                     dev->public_key[0], dev->public_key[1],
                     dev->public_key[2], dev->public_key[3],
                     match ? "MATCHES" : "MISMATCH!");
            if (!match) {
                ESP_LOGE(TAG, "  Expected: %02x%02x%02x%02x...",
                         ml->wg_public_key[0], ml->wg_public_key[1],
                         ml->wg_public_key[2], ml->wg_public_key[3]);
            }
        }
    }

    ESP_LOGI(TAG, "WireGuard interface initialized (magicsock mode)");
    return ESP_OK;
}

/* Keep the netif address equal to the control plane's VPN IP. The write is
 * netif_set_ipaddr() on the TCPIP thread (it also moves TCP PCBs that held
 * the old address; the bare store into netif->ip_addr this replaces did
 * not, and came from the wrong thread). A no-op when already equal, so the
 * 10 s self-heal in the task loop can simply call it.
 *
 * netif->state is cleared for the duration of the call. netif_set_ipaddr()
 * runs every lwIP extended status callback, and esp_netif's one
 * (netif_callback_fn -> esp_netif_internal_dhcpc_cb) maps a netif to its
 * esp_netif_t by reading netif->state (LWIP_ESP_NETIF_DATA is 0 without
 * bridge or PPP). This netif is not an esp_netif: its state is the
 * WireGuard device, which esp_netif then read as an esp_netif_t and
 * followed a garbage ip_info pointer: LoadProhibited on CPU1 in the
 * tcpip thread (v0.19 field crash, bt 0x4206b459 .. wg_set_vpn_ip_cb).
 * With state NULL, esp_netif sees "not configured yet" and returns.
 * Nothing on the address-change path uses the WireGuard device (it moves
 * PCBs and issues reports; no output, no status_callback on this netif),
 * and this runs on the TCPIP thread, so nothing else can observe the NULL. */
static void wg_set_vpn_ip_cb(void *arg) {
    microlink_t *ml = (microlink_t *)arg;
    struct netif *netif = (struct netif *)ml->wg_netif;
    if (!netif || ml->vpn_ip == 0) return;
    ip4_addr_t want;
    ip4_addr_set_u32(&want, lwip_htonl(ml->vpn_ip));
    if (!ip4_addr_cmp(&want, netif_ip4_addr(netif))) {
        void *device = netif->state;
        netif->state = NULL;
        netif_set_ipaddr(netif, &want);
        netif->state = device;
    }
}

static void wg_update_vpn_ip(microlink_t *ml) {
    if (ml->wg_netif && ml->vpn_ip != 0) {
        wg_on_tcpip(wg_set_vpn_ip_cb, ml);
    }
}

/* ============================================================================
 * Peer Management (owned exclusively by this task)
 * ========================================================================== */

static int find_peer_by_key(microlink_t *ml, const uint8_t *pubkey) {
    for (int i = 0; i < ml->peer_count; i++) {
        if (ml->peers[i].active && memcmp(ml->peers[i].public_key, pubkey, 32) == 0) {
            return i;
        }
    }
    return -1;
}

static int find_peer_by_ip(microlink_t *ml, uint32_t vpn_ip) {
    for (int i = 0; i < ml->peer_count; i++) {
        if (ml->peers[i].active && ml->peers[i].vpn_ip == vpn_ip) {
            return i;
        }
    }
    return -1;
}

static int find_peer_by_disco_key(microlink_t *ml, const uint8_t *disco_key) {
    /* local patch: an all-zero key is "none", never a match
     * (a netmap peer without a DiscoKey has a zeroed one). */
    static const uint8_t zero_key[32] = {0};
    if (memcmp(disco_key, zero_key, 32) == 0) return -1;
    for (int i = 0; i < ml->peer_count; i++) {
        if (ml->peers[i].active && memcmp(ml->peers[i].disco_key, disco_key, 32) == 0) {
            return i;
        }
    }
    return -1;
}

/* Shared DISCO secret with peer p, derived on first use and again after the
 * peer's disco key changed (see ml_peer_t.disco_shared). NULL on failure. */
static const uint8_t *disco_shared_key(microlink_t *ml, ml_peer_t *p) {
    if (!p->disco_shared_valid || memcmp(p->disco_shared_for, p->disco_key, 32) != 0) {
        if (nacl_box_beforenm(p->disco_shared, p->disco_key, ml->disco_private_key) != 0) {
            p->disco_shared_valid = false;
            return NULL;
        }
        memcpy(p->disco_shared_for, p->disco_key, 32);
        p->disco_shared_valid = true;
    }
    return p->disco_shared;
}

static int find_peer_by_node_id(microlink_t *ml, uint64_t node_id) {
    if (node_id == 0) return -1;
    for (int i = 0; i < ml->peer_count; i++) {
        if (ml->peers[i].active && ml->peers[i].node_id == node_id) {
            return i;
        }
    }
    return -1;
}


/* Register one microlink peer into the wireguard-lwip peer table and set
 * p->wg_peer_index (or -1 on failure). Shared by add_peer() (MapResponse-
 * driven) and the post-init reconciliation pass in the wg_mgr task: peers
 * that entered ml->peers[] before the WG interface existed (NVS-preloaded
 * cache) would otherwise stay DISCO-visible but WireGuard-dead — ping
 * pongs, every TCP connection times out. */
static void wg_register_peer(microlink_t *ml, ml_peer_t *p) {
    /* Add to wireguard-lwip */
    if (ml->wg_netif) {
        struct netif *netif = (struct netif *)ml->wg_netif;

        /* Convert peer public key to base64 */
        char peer_b64[64];
        key_to_base64(p->public_key, peer_b64, sizeof(peer_b64));

        struct wireguardif_peer wg_peer;
        wireguardif_peer_init(&wg_peer);

        wg_peer.public_key = peer_b64;
        wg_peer.preshared_key = NULL;

        /* Allowed IP: PEER's VPN IP
         * wireguard-lwip uses allowed_ip for TWO purposes:
         * 1. Outbound routing: peer_lookup_by_allowed_ip() matches DESTINATION
         *    IP to find which peer to route to (wireguardif.c:338)
         * 2. Inbound validation: checks decrypted packet SOURCE IP matches
         *    peer's allowed_source_ips (wireguardif.c:507)
         * Must be set to the PEER's VPN IP for both to work correctly. */
        uint8_t ip_a = (p->vpn_ip >> 24) & 0xFF;
        uint8_t ip_b = (p->vpn_ip >> 16) & 0xFF;
        uint8_t ip_c = (p->vpn_ip >> 8) & 0xFF;
        uint8_t ip_d = p->vpn_ip & 0xFF;
        IP4_ADDR(&wg_peer.allowed_ip.u_addr.ip4, ip_a, ip_b, ip_c, ip_d);
        IP4_ADDR(&wg_peer.allowed_mask.u_addr.ip4, 255, 255, 255, 255);

        /* Set endpoint if available, otherwise leave blank for DERP-only */
        if (p->endpoint_count > 0 && !p->endpoints[0].is_ipv6 && p->endpoints[0].ip != 0 &&
            wg_endpoint_ip4_is_valid_underlay(p->endpoints[0].ip)) {   /* local patch */
            uint8_t ea = (p->endpoints[0].ip >> 24) & 0xFF;
            uint8_t eb = (p->endpoints[0].ip >> 16) & 0xFF;
            uint8_t ec = (p->endpoints[0].ip >> 8) & 0xFF;
            uint8_t ed = p->endpoints[0].ip & 0xFF;
            IP4_ADDR(&wg_peer.endpoint_ip.u_addr.ip4, ea, eb, ec, ed);
            wg_peer.endport_port = p->endpoints[0].port;
        } else {
            ip_addr_set_any(false, &wg_peer.endpoint_ip);
            wg_peer.endport_port = 0;
        }

        wg_peer.keep_alive = 25;

        u8_t wg_peer_idx = WIREGUARDIF_INVALID_INDEX;
        err_t wg_err = wg_tcpip_add_peer(netif, &wg_peer, &wg_peer_idx);

        if (wg_err == ERR_OK && wg_peer_idx != WIREGUARDIF_INVALID_INDEX) {
            p->wg_peer_index = wg_peer_idx;

            /* Verify the WG internal peer key matches what we passed */
            struct wireguard_device *dev = (struct wireguard_device *)netif->state;
            if (dev && wg_peer_idx < WIREGUARD_MAX_PEERS) {
                struct wireguard_peer *wp = &dev->peers[wg_peer_idx];
                bool key_match = (memcmp(wp->public_key, p->public_key, 32) == 0);
                ESP_LOGI(TAG, "WG peer added: wg_idx=%d internal_key=%02x%02x%02x%02x %s",
                         wg_peer_idx,
                         wp->public_key[0], wp->public_key[1],
                         wp->public_key[2], wp->public_key[3],
                         key_match ? "KEY_OK" : "KEY_MISMATCH!");
            }

            /* DON'T initiate handshakes to all peers on add.
             * Tailscale uses lazy peer config: remote peers only add us to their
             * wireguard-go when they need to send traffic. Our handshake initiations
             * to idle peers get silently dropped (peer has no WG entry for us).
             * Instead, we wait for the peer to initiate when they need to reach us.
             * The WG session is established on-demand, matching Tailscale's model. */
            ESP_LOGI(TAG, "WG peer ready (passive), waiting for peer-initiated handshake");

            /* Phase 1.5e — if this peer is the configured exit node, attach
             * 0.0.0.0/0 to its allowed_source_ips so wireguard-lwip will
             * deliver/accept internet-bound traffic via this tunnel. */
            if (ml->config.exit_node_ip != 0 &&
                p->vpn_ip == ml->config.exit_node_ip &&
                p->is_exit_node) {
                ip_addr_t any_ip, any_mask;
                ip_addr_set_zero_ip4(&any_ip);
                ip_addr_set_zero_ip4(&any_mask);
                IP_SET_TYPE_VAL(any_ip, IPADDR_TYPE_V4);
                IP_SET_TYPE_VAL(any_mask, IPADDR_TYPE_V4);
                err_t r = wg_tcpip_add_allowed_ip(netif, wg_peer_idx,
                                                      &any_ip, &any_mask);
                ESP_LOGI(TAG, "Exit-node attach 0.0.0.0/0 for %s -> %d",
                         p->hostname, (int)r);

                /* Don't wait for the 30s DERP-only fallback timer or for the
                 * peer to send us an INITIATION first. The exit node is the
                 * one peer we positively need a session with on boot, and
                 * the 105-style hairpin-NAT peers never produce a direct-UDP
                 * PONG so the existing has_direct_path-gated handshake never
                 * fires. Fire one DERP handshake init right now. */
                wg_tcpip_connect_derp(netif, (u8_t)wg_peer_idx);
                p->derp_fallback_active = true;
                ESP_LOGW(TAG, "Exit-node DERP handshake init -> %s", p->hostname);
            }
        } else {
            ESP_LOGW(TAG, "wireguardif_add_peer failed: %d", wg_err);
            p->wg_peer_index = -1;
        }
    }
}
/* local patch (GitHub #18): peers refused for lack of room wait here, so one
 * that contacts the board can be promoted (ml_peer_evict.h). wg_mgr only. */
static int wait_find_key(microlink_t *ml, const uint8_t *key) {
    for (int i = 0; i < ML_WAIT_MAX; i++)
        if (ml->wait[i] && memcmp(ml->wait[i]->public_key, key, 32) == 0) return i;
    return -1;
}

static void wait_drop(microlink_t *ml, int i) {
    free(ml->wait[i]);
    ml->wait[i] = NULL;
    ml->wait_try_ms[i] = 0;
}

static void wait_put(microlink_t *ml, const ml_peer_update_t *u) {
    int i = wait_find_key(ml, u->public_key);
    if (i < 0) {
        for (int j = 0; j < ML_WAIT_MAX; j++) if (!ml->wait[j]) { i = j; break; }
        if (i < 0) return;      /* list full: the peer stays out, as upstream */
        ml->wait[i] = ml_psram_calloc(1, sizeof(ml_peer_update_t));
        if (!ml->wait[i]) return;
        ml->wait_try_ms[i] = 0;
    }
    memcpy(ml->wait[i], u, sizeof(*u));
    ml->wait[i]->action = ML_PEER_ADD;
}

static void wait_remove(microlink_t *ml, const ml_peer_update_t *u) {
    for (int i = 0; i < ML_WAIT_MAX; i++) {
        if (!ml->wait[i]) continue;
        bool hit = u->has_node_id
            ? (ml->wait[i]->has_node_id && ml->wait[i]->node_id == u->node_id)
            : memcmp(ml->wait[i]->public_key, u->public_key, 32) == 0;
        if (hit) wait_drop(ml, i);
    }
}

static void wait_clear(microlink_t *ml) {
    for (int i = 0; i < ML_WAIT_MAX; i++) if (ml->wait[i]) wait_drop(ml, i);
}

static int add_peer_as(microlink_t *ml, const ml_peer_update_t *update, int incoming);
static void remove_peer_idx(microlink_t *ml, int idx);

static int add_peer(microlink_t *ml, const ml_peer_update_t *update) {
    /* A netmap entry: online (or not said) may take an offline peer's slot. */
    bool on = update->has_online ? update->online : true;
    int idx = add_peer_as(ml, update, on ? ML_EVICT_IN_ONLINE : ML_EVICT_IN_OFFLINE);
    if (idx < 0) {
        /* Refused for room (or the allowlist): wait, unless not allowed at all. */
        if (ml_config_peer_is_allowed(ml->config_httpd, update->vpn_ip) &&
            find_peer_by_key(ml, update->public_key) < 0) {
            wait_put(ml, update);
        }
    } else {
        int w = wait_find_key(ml, update->public_key);
        if (w >= 0) wait_drop(ml, w);
    }
    return idx;
}

static int add_peer_as(microlink_t *ml, const ml_peer_update_t *update, int incoming) {
    /* Peer allowlist filter: don't waste WG slots on non-allowed peers.
     * Still process updates for existing peers (they may become allowed later). */
    if (!ml_config_peer_is_allowed(ml->config_httpd, update->vpn_ip)) {
        return -1;  /* Silently skip — peer not in allowlist */
    }

    /* Check if peer already exists */
    int idx = find_peer_by_key(ml, update->public_key);
    bool is_new = idx < 0;
    if (idx >= 0) {
        ESP_LOGI(TAG, "Updating existing peer %s (idx=%d)", update->hostname, idx);
    } else {
        /* local patch (upstream 944055b): the same NodeID under
         * a different node key is a key rotation sent as a full record
         * (Peers or PeersChanged) instead of a PeersChangedPatch. Drop the
         * old key's slot and WireGuard peer first: otherwise the rotated-out
         * key stays installed and accepted, and both WireGuard peers own
         * the same /32, until a full netmap sweeps it (a delta-only stream
         * may never send one). */
        if (update->has_node_id) {
            int old_idx = find_peer_by_node_id(ml, update->node_id);
            if (old_idx >= 0) {
                ESP_LOGI(TAG, "Peer %s rotated its node key, re-installing",
                         ml->peers[old_idx].hostname);
                remove_peer_idx(ml, old_idx);
            }
        }

        /* Find free slot */
        idx = -1;
        for (int i = 0; i < ML_MAX_PEERS; i++) {
            if (!ml->peers[i].active) {
                idx = i;
                break;
            }
        }

        /* Peer table full — evict LRU non-priority peer if incoming peer is priority */
        if (idx < 0 && ml->config.priority_peer_ip != 0 &&
            update->vpn_ip == ml->config.priority_peer_ip) {
            uint64_t oldest_ms = UINT64_MAX;
            int evict_idx = -1;
            for (int i = 0; i < ML_MAX_PEERS; i++) {
                if (!ml->peers[i].active) continue;
                if (ml->peers[i].vpn_ip == ml->config.priority_peer_ip) continue;
                uint64_t last_activity = ml->peers[i].last_send_ms;
                if (ml->peers[i].last_pong_recv_ms > last_activity)
                    last_activity = ml->peers[i].last_pong_recv_ms;
                if (last_activity < oldest_ms) {
                    oldest_ms = last_activity;
                    evict_idx = i;
                }
            }
            if (evict_idx >= 0) {
                char evict_ip[16];
                microlink_ip_to_str(ml->peers[evict_idx].vpn_ip, evict_ip);
                ESP_LOGW(TAG, "Evicting LRU peer %s (%s) for priority peer %s",
                         ml->peers[evict_idx].hostname, evict_ip, update->hostname);
                if (ml->peers[evict_idx].wg_peer_index >= 0 && ml->wg_netif) {
                    wg_tcpip_remove_peer((struct netif *)ml->wg_netif,
                                            ml->peers[evict_idx].wg_peer_index);
                }
                ml->peers[evict_idx].active = false;
                idx = evict_idx;
            }
        }

        /* local patch (GitHub #18): a full table also makes room: a netmap
         * peer that is online takes an offline peer's slot, and a waiting
         * peer that contacted the board takes an offline or idle one. Never
         * a peer with a WireGuard session. Rule in ml_peer_evict.h. */
        if (idx < 0) {
            ml_evict_view_t *view = ml->evict_view;
            uint64_t now = ml_get_time_ms();
            for (int i = 0; i < ML_MAX_PEERS; i++) {
                const ml_peer_t *q = &ml->peers[i];
                uint64_t act = q->last_send_ms;
                if (q->last_pong_recv_ms > act) act = q->last_pong_recv_ms;
                if (q->peer_added_ms > act) act = q->peer_added_ms;
                bool up = false;
                if (q->active && q->wg_peer_index >= 0 && ml->wg_netif) {
                    up = wg_tcpip_peer_is_up((struct netif *)ml->wg_netif,
                                             (u8_t)q->wg_peer_index, NULL, NULL) == ERR_OK;
                }
                view[i] = (ml_evict_view_t){
                    .active = q->active,
                    .protect = q->is_exit_node ||
                               (ml->config.priority_peer_ip != 0 &&
                                q->vpn_ip == ml->config.priority_peer_ip),
                    .session_up = up,
                    .online = q->online,
                    .last_activity_ms = act,
                };
            }
            int ev = ml_peer_pick_evict(view, ML_MAX_PEERS, now, incoming);
            if (ev >= 0) {
                ESP_LOGW(TAG, "Peer table full: %s (%s, idle %llus) makes room for %s",
                         ml->peers[ev].hostname, ml->peers[ev].online ? "online" : "offline",
                         (unsigned long long)((now - view[ev].last_activity_ms) / 1000),
                         update->hostname);
                if (ml->peers[ev].wg_peer_index >= 0 && ml->wg_netif) {
                    wg_tcpip_remove_peer((struct netif *)ml->wg_netif,
                                         ml->peers[ev].wg_peer_index);
                }
                ml->peers[ev].active = false;
                idx = ev;
            }
        }

        if (idx < 0) {
            ESP_LOGW(TAG, "Peer table full (%d slots), cannot add %s",
                     ML_MAX_PEERS, update->hostname);
            return -1;
        }
        if (idx >= ml->peer_count) {
            ml->peer_count = idx + 1;
        }
    }

    ml_peer_t *p = &ml->peers[idx];
    if (is_new) {
        /* local patch: nothing of the slot's last peer stays behind. */
        memset(p, 0, sizeof(*p));
        p->wg_peer_index = -1;
    } else if (p->vpn_ip != update->vpn_ip && p->wg_peer_index >= 0 && ml->wg_netif) {
        /* local patch: WireGuard keeps the address a peer was added with as
         * the only one it may send from, so a new address needs a new entry. */
        wg_tcpip_remove_peer((struct netif *)ml->wg_netif, (u8_t)p->wg_peer_index);
        p->wg_peer_index = -1;
    }
    p->vpn_ip = update->vpn_ip;
    memcpy(p->public_key, update->public_key, 32);
    memcpy(p->disco_key, update->disco_key, 32);
    strncpy(p->hostname, update->hostname, sizeof(p->hostname) - 1);
    p->hostname[sizeof(p->hostname) - 1] = '\0';
    p->derp_region = update->derp_region;
    p->active = true;

    /* Copy endpoints (local patch: underlay only, see ml_copy_endpoints) */
    ml_copy_endpoints(p, update);

    /* Initialize DISCO rate limiting state */
    p->last_ping_sent_ms = 0;
    p->last_pong_recv_ms = 0;
    p->trust_until_ms = 0;
    p->last_send_ms = 0;
    p->last_cmm_rx_ms = 0;
    p->best_last_pong_ms = 0;
    p->disco_shared_valid = false;
    p->last_upgrade_ms = 0;
    p->has_direct_path = false;
    p->best_ip = 0;
    p->best_port = 0;
    p->wg_peer_index = -1;
    p->peer_added_ms = ml_get_time_ms();
    p->derp_fallback_active = false;
    p->is_exit_node = update->is_exit_node;
    p->subnet_route_count = update->subnet_route_count;
    if (p->subnet_route_count > MICROLINK_MAX_PEER_ROUTES) {
        p->subnet_route_count = MICROLINK_MAX_PEER_ROUTES;
    }
    for (int r = 0; r < p->subnet_route_count; r++) {
        p->subnet_routes[r] = update->subnet_routes[r];
    }
    /* Liveness flag from control plane. has_online=false means the field was
     * absent in this MapResponse; default to true rather than offline so a
     * silent control plane doesn't grey out the whole peer list. */
    p->online = update->has_online ? update->online : true;
    if (update->has_node_id) {
        p->node_id = update->node_id;
    }

    char ip_str[16];
    microlink_ip_to_str(update->vpn_ip, ip_str);
    ESP_LOGI(TAG, "Peer added: %s (%s) idx=%d endpoints=%d derp=%d key=%02x%02x%02x%02x%02x%02x%02x%02x",
             p->hostname, ip_str, idx, p->endpoint_count, p->derp_region,
             p->public_key[0], p->public_key[1], p->public_key[2], p->public_key[3],
             p->public_key[4], p->public_key[5], p->public_key[6], p->public_key[7]);

    wg_register_peer(ml, p);

    /* Persist to NVS for fast boot next time */
    ml_peer_nvs_save(p);

    /* Send CallMeMaybe to trigger peer-initiated handshake (NAT traversal).
     * Skip on cellular: our endpoints are behind carrier-grade NAT and
     * unreachable — all traffic goes through DERP relay. */
    if (!ml_at_socket_is_ready()) {
        disco_send_call_me_maybe(ml, idx);
    }

    /* Immediately probe known endpoints (throttled to avoid flooding with 100s of peers).
     * Only force-ping if fewer than 5 peers added in the last second;
     * the periodic probe (every 15s) will handle the rest.
     * Skip on cellular: direct probes fill DERP TX queue (~0.6s each on AT socket),
     * blocking time-critical WG handshake responses. */
    if (!ml_at_socket_is_ready()) {
        static uint64_t last_burst_ms = 0;
        static int burst_count = 0;
        uint64_t add_now = ml_get_time_ms();
        if (add_now - last_burst_ms > 1000) {
            burst_count = 0;
            last_burst_ms = add_now;
        }
        if (burst_count < 5) {
            disco_send_ping_to_peer(ml, idx, true);
            burst_count++;
        }
    }

    /* Notify app via callback */
    if (ml->peer_cb) {
        microlink_peer_info_t info = {
            .vpn_ip = p->vpn_ip,
            .online = true,
            .direct_path = false,
        };
        strncpy(info.hostname, p->hostname, sizeof(info.hostname) - 1);
        memcpy(info.public_key, p->public_key, 32);
        ml->peer_cb(ml, &info, ml->peer_cb_data);
    }

    return idx;
}

static void remove_peer(microlink_t *ml, const ml_peer_update_t *update) {
    /* local patch (#18): a removed (or ACL-revoked) peer stops waiting too. */
    wait_remove(ml, update);
    /* PeersRemoved identifies the peer by NodeID (#42); the authoritative
     * sweep and the legacy nodekey form identify it by public key. */
    int idx = update->has_node_id ? find_peer_by_node_id(ml, update->node_id)
                                  : find_peer_by_key(ml, update->public_key);
    if (idx < 0) {
        if (update->has_node_id)
            ESP_LOGW(TAG, "PeersRemoved for unknown NodeID=%llu — ignored",
                     (unsigned long long)update->node_id);
        return;
    }

    remove_peer_idx(ml, idx);
}

/* Drop table slot idx: its WireGuard peer, its NVS cache entry, the slot. */
static void remove_peer_idx(microlink_t *ml, int idx) {
    /* Remove from wireguard-lwip */
    if (ml->wg_netif && ml->peers[idx].wg_peer_index >= 0) {
        struct netif *netif = (struct netif *)ml->wg_netif;
        wg_tcpip_remove_peer(netif, (u8_t)ml->peers[idx].wg_peer_index);
    }
    ml->peers[idx].wg_peer_index = -1;

    char ip_str[16];
    microlink_ip_to_str(ml->peers[idx].vpn_ip, ip_str);
    ESP_LOGI(TAG, "Peer removed: %s (%s)", ml->peers[idx].hostname, ip_str);

    /* Drop the NVS cache entry too, or the peer resurrects at next boot
     * (#32 — removed/ACL-revoked peers must stay gone across reboots). */
    ml_peer_nvs_remove(ml->peers[idx].public_key);

    ml->peers[idx].active = false;

    /* Compact peer_count */
    while (ml->peer_count > 0 && !ml->peers[ml->peer_count - 1].active) {
        ml->peer_count--;
    }
}

static void process_peer_updates(microlink_t *ml) {
    ml_peer_update_t *update;
    while (xQueueReceive(ml->peer_update_queue, &update, 0) == pdTRUE) {
        if (!update) continue;
        switch (update->action) {
        case ML_PEER_ADD:
            add_peer(ml, update);
            break;
        case ML_PEER_REMOVE:
            remove_peer(ml, update);
            break;
        case ML_PEER_WAIT_CLEAR:
            wait_clear(ml);
            break;
        case ML_PEER_UPDATE_ENDPOINT:
            /* Delta from PeersChangedPatch. Look up by NodeID first (the
             * canonical key in PeerChange), fall back to nodekey when the
             * patch carried a key rotation. is_exit_node is NOT touched
             * here — the patch doesn't carry AllowedIPs, so we'd otherwise
             * clobber the exit-node flag on any endpoint-only update. */
            {
                int idx = -1;
                if (update->has_node_id) {
                    idx = find_peer_by_node_id(ml, update->node_id);
                }
                if (idx < 0) {
                    /* All-zero public_key means "patch carried no Key"; skip lookup. */
                    static const uint8_t zero_key[32] = {0};
                    if (memcmp(update->public_key, zero_key, 32) != 0) {
                        idx = find_peer_by_key(ml, update->public_key);
                    }
                }
                if (idx >= 0) {
                    ml_peer_t *p = &ml->peers[idx];
                    if (update->endpoint_count > 0) {
                        ml_copy_endpoints(p, update);   /* local patch: underlay only */
                    }
                    if (update->derp_region > 0) {
                        p->derp_region = update->derp_region;
                    }
                    if (update->has_online) {
                        p->online = update->online;
                    }
                    ESP_LOGI(TAG, "Peer patched: %s (NodeID=%llu eps=%d derp=%d online=%d)",
                             p->hostname, (unsigned long long)p->node_id,
                             p->endpoint_count, p->derp_region, p->online);
                } else {
                    ESP_LOGW(TAG, "Patch for unknown peer (NodeID=%llu) — ignored",
                             (unsigned long long)update->node_id);
                }
            }
            break;
        }
        free(update);
    }
    /* local patch (T6): one NVS write for the whole batch, not one per peer.
     * Runs on wg_mgr, whose stack is internal (flash writes need that). */
    ml_peer_nvs_flush();
}

/* ============================================================================
 * DISCO Protocol
 * ========================================================================== */

/* local patch (upstream 2cfc1fb): dest_ip/dest_port is the one
 * address this ping is sent to (host order), 0/0 for the relay. It is kept
 * with the probe so that a PONG proves a direct path only to that address
 * (ml_disco_match.h). Build one ping per destination. */
static void disco_build_ping(microlink_t *ml, int peer_idx,
                               uint32_t dest_ip, uint16_t dest_port,
                               uint8_t *out, size_t *out_len) {
    ml_peer_t *p = &ml->peers[peer_idx];

    /* Plaintext: [type(1)][version(1)][txid(12)][nodekey(32)] = 46 bytes */
    uint8_t plaintext[46];
    plaintext[0] = DISCO_MSG_PING;
    plaintext[1] = 0;  /* version */

    /* Generate random transaction ID */
    uint8_t txid[DISCO_TXID_LEN];
    esp_fill_random(txid, DISCO_TXID_LEN);
    memcpy(plaintext + 2, txid, DISCO_TXID_LEN);
    memcpy(plaintext + 14, ml->wg_public_key, 32);

    /* Generate random nonce */
    uint8_t nonce[DISCO_NONCE_LEN];
    esp_fill_random(nonce, DISCO_NONCE_LEN);

    /* Encrypt with NaCl box: our disco private key -> peer's disco public key */
    uint8_t ciphertext[46 + NACL_BOX_MACBYTES];
    const uint8_t *shared = disco_shared_key(ml, p);
    if (!shared) { *out_len = 0; return; }
    nacl_box_afternm(ciphertext, plaintext, sizeof(plaintext), nonce, shared);

    /* Build packet: magic(6) + our_disco_pubkey(32) + nonce(24) + ciphertext(62) = 124 bytes */
    size_t pos = 0;
    memcpy(out + pos, DISCO_MAGIC, 6); pos += 6;
    memcpy(out + pos, ml->disco_public_key, 32); pos += 32;
    memcpy(out + pos, nonce, DISCO_NONCE_LEN); pos += DISCO_NONCE_LEN;
    memcpy(out + pos, ciphertext, sizeof(ciphertext)); pos += sizeof(ciphertext);
    *out_len = pos;

    /* Track pending probe */
    bool registered = false;
    for (int i = 0; i < MAX_PENDING_PROBES; i++) {
        if (!pending_probes[i].active) {
            memcpy(pending_probes[i].txid, txid, DISCO_TXID_LEN);
            pending_probes[i].peer_index = peer_idx;
            pending_probes[i].dest_ip = dest_ip;
            pending_probes[i].dest_port = dest_port;
            pending_probes[i].sent_ms = ml_get_time_ms();
            pending_probes[i].active = true;
            registered = true;
            ESP_LOGD(TAG, "Probe registered slot=%d peer=%s txid=%02x%02x%02x%02x",
                     i, p->hostname, txid[0], txid[1], txid[2], txid[3]);
            break;
        }
    }
    if (!registered) {
        /* Rate-limited: when the table saturates this fires many times a second,
         * and the logging itself starves the task watchdog (observed: reboot
         * loop under a DISCO storm from a single busy peer). One line every
         * 10 s says the same thing without becoming the fault it is reporting.
         * (Throttle pattern lifted from timmills' #36 series.) */
        static uint64_t last_full_log_ms = 0;
        static uint32_t full_suppressed = 0;
        uint64_t now_ms = ml_get_time_ms();
        if (now_ms - last_full_log_ms > 10000) {
            ESP_LOGW(TAG, "DISCO probe table full (%d slots), pong will be unmatched"
                          " (%lu more suppressed in the last 10s)",
                     MAX_PENDING_PROBES, (unsigned long)full_suppressed);
            last_full_log_ms = now_ms;
            full_suppressed = 0;
        } else {
            full_suppressed++;
        }
    }
}

static void disco_build_pong(microlink_t *ml, int peer_idx,
                               const uint8_t *txid,
                               uint32_t src_ip, uint16_t src_port,
                               uint8_t *out, size_t *out_len) {
    ml_peer_t *p = &ml->peers[peer_idx];

    /* Plaintext: [type(1)][version(1)][txid(12)][src_addr(18)] = 32 bytes */
    /* src_addr: IPv6-mapped IPv4 (16 bytes) + port (2 bytes big-endian) */
    uint8_t plaintext[32];
    plaintext[0] = DISCO_MSG_PONG;
    plaintext[1] = 0;
    memcpy(plaintext + 2, txid, DISCO_TXID_LEN);

    /* IPv6-mapped IPv4: ::ffff:A.B.C.D */
    memset(plaintext + 14, 0, 10);
    plaintext[24] = 0xff;
    plaintext[25] = 0xff;
    plaintext[26] = (src_ip >> 24) & 0xFF;
    plaintext[27] = (src_ip >> 16) & 0xFF;
    plaintext[28] = (src_ip >> 8) & 0xFF;
    plaintext[29] = src_ip & 0xFF;
    plaintext[30] = (src_port >> 8) & 0xFF;
    plaintext[31] = src_port & 0xFF;

    /* Generate random nonce */
    uint8_t nonce[DISCO_NONCE_LEN];
    esp_fill_random(nonce, DISCO_NONCE_LEN);

    /* Encrypt */
    uint8_t ciphertext[32 + NACL_BOX_MACBYTES];
    const uint8_t *shared = disco_shared_key(ml, p);
    if (!shared) { *out_len = 0; return; }
    nacl_box_afternm(ciphertext, plaintext, sizeof(plaintext), nonce, shared);

    /* Build packet */
    size_t pos = 0;
    memcpy(out + pos, DISCO_MAGIC, 6); pos += 6;
    memcpy(out + pos, ml->disco_public_key, 32); pos += 32;
    memcpy(out + pos, nonce, DISCO_NONCE_LEN); pos += DISCO_NONCE_LEN;
    memcpy(out + pos, ciphertext, sizeof(ciphertext)); pos += sizeof(ciphertext);
    *out_len = pos;
}

static void disco_send_ping_to_peer(microlink_t *ml, int peer_idx, bool force) {
    ml_peer_t *p = &ml->peers[peer_idx];
    uint64_t now = ml_get_time_ms();

    /* Rate limit: don't ping more often than DISCO_PING_INTERVAL_MS (skip if forced) */
    if (!force && now - p->last_ping_sent_ms < ML_DISCO_PING_INTERVAL_MS) {
        return;
    }

    /* Any shared key at all? Without one no ping can be built. */
    if (!disco_shared_key(ml, p)) return;

    uint8_t pkt[256];
    size_t pkt_len = 0;
    bool direct_sent = false;

    /* local patch (upstream 2cfc1fb): one ping, with its own
     * txid, per destination below (ml_disco_match.h). */

    /* If we have a known working direct path, send there FIRST.
     * This is critical for heartbeat pings to renew trust_until_ms.
     * A DERP pong would arrive with via_derp=true and NOT renew trust. */
    if (p->has_direct_path && p->best_ip != 0 && p->best_port != 0 &&
        wg_endpoint_ip4_is_valid_underlay(p->best_ip)) {
        disco_build_ping(ml, peer_idx, p->best_ip, p->best_port, pkt, &pkt_len);
        if (pkt_len > 0) {
            disco_udp_sendto(ml, pkt, pkt_len, p->best_ip, p->best_port);
            direct_sent = true;
        }
    }

    /* Also try direct UDP to all known endpoints from MapResponse */
    {
        bool has_udp = disco_has_udp_path(ml);
        if (has_udp) {
            for (int i = 0; i < p->endpoint_count && i < ML_MAX_ENDPOINTS; i++) {
                if (!p->endpoints[i].is_ipv6 && p->endpoints[i].ip != 0 &&
                    wg_endpoint_ip4_is_valid_underlay(p->endpoints[i].ip)) {
                    /* Skip if same as best_ip (already sent) */
                    if (p->endpoints[i].ip == p->best_ip &&
                        p->endpoints[i].port == p->best_port) continue;
                    disco_build_ping(ml, peer_idx, p->endpoints[i].ip, p->endpoints[i].port,
                                     pkt, &pkt_len);
                    if (pkt_len == 0) continue;
                    int ret = disco_udp_sendto(ml, pkt, pkt_len, p->endpoints[i].ip, p->endpoints[i].port);
                    if (!direct_sent) {  /* Log only first direct send per peer */
                        /* local patch (T5): every probe round, so DEBUG. */
                        ESP_LOGD(TAG, "  direct probe -> %d.%d.%d.%d:%d (%d eps, ret=%d)",
                                 (int)((p->endpoints[i].ip >> 24) & 0xFF),
                                 (int)((p->endpoints[i].ip >> 16) & 0xFF),
                                 (int)((p->endpoints[i].ip >> 8) & 0xFF),
                                 (int)(p->endpoints[i].ip & 0xFF),
                                 (int)p->endpoints[i].port,
                                 p->endpoint_count, ret);
                    }
                    direct_sent = true;
                }
            }
        }
        if (!has_udp) {
            ESP_LOGW(TAG, "  no UDP path for %s (sock4=%d)", p->hostname, ml->disco_sock4);
        } else if (!direct_sent && p->endpoint_count > 0) {
            ESP_LOGW(TAG, "  %s: %d eps but none usable (all IPv6?)", p->hostname, p->endpoint_count);
        }
    }

    /* Send via DERP as fallback (or always for initial probes).
     * Skip DERP for heartbeat pings when direct path is active to avoid
     * DERP pong stealing the probe match from the direct pong. */
    if (!p->has_direct_path || !direct_sent) {
        disco_build_ping(ml, peer_idx, 0, 0, pkt, &pkt_len);
        if (pkt_len > 0) {
            ml_derp_queue_send(ml, p->public_key, pkt, pkt_len);
            ESP_LOGD(TAG, "DISCO PING -> %s via DERP", p->hostname);
        }
    } else {
        ESP_LOGD(TAG, "DISCO PING -> %s via direct %d.%d.%d.%d:%d",
                 p->hostname,
                 (int)((p->best_ip >> 24) & 0xFF), (int)((p->best_ip >> 16) & 0xFF),
                 (int)((p->best_ip >> 8) & 0xFF), (int)(p->best_ip & 0xFF),
                 (int)p->best_port);
    }

    p->last_ping_sent_ms = now;
}

static void process_disco_ping(microlink_t *ml, const ml_rx_packet_t *pkt,
                                 const uint8_t *sender_disco_key,
                                 const uint8_t *decrypted, size_t decrypted_len) {
    if (decrypted_len < 14) return;

    /* Extract txid from decrypted payload */
    const uint8_t *txid = decrypted + 2;

    /* Find peer by disco key */
    int peer_idx = find_peer_by_disco_key(ml, sender_disco_key);
    if (peer_idx < 0) {
        ESP_LOGW(TAG, "DISCO ping from unknown peer");
        return;
    }

    ml_peer_t *p = &ml->peers[peer_idx];

    ESP_LOGD(TAG, "DISCO PING from %s (via %s)",
             p->hostname, pkt->via_derp ? "DERP" : "direct");

    /* Nothing is sent from here beyond the PONG below -- a PING must not
     * trigger a PING, or two nodes chase each other. (The reference client
     * also files the source as a candidate endpoint; that is deliberately
     * not done here: without latency-based path selection a second
     * answering address makes best_ip/best_port flap between the two and,
     * with no data flowing, every flap forces a WireGuard handshake --
     * observed with a NAT'd container peer whose pings leave from a port
     * other than its listening one.) */

    /* Build PONG */
    uint8_t pong[256];
    size_t pong_len = 0;
    disco_build_pong(ml, peer_idx, txid, pkt->src_ip, pkt->src_port,
                     pong, &pong_len);

    if (pong_len == 0) return;

    /* One PONG, back to where the PING came from (reference client
     * handlePingLocked: a single sendDiscoMessage to the source -- the
     * source address for a direct PING, DERP for a DERP PING). The old
     * fan-out (source + every LAN endpoint of the peer + always a DERP copy)
     * cost the pinger an "unmatched PONG" per extra copy and a DERP round
     * trip per PING for nothing: a direct PING proves the direct return
     * path already, and a peer probing our LAN address gets its PONG from
     * that PING on its own. DERP only if the direct send itself fails. */
    if (!pkt->via_derp && pkt->src_ip != 0 && pkt->src_port != 0) {
        if (disco_udp_sendto(ml, pong, pong_len, pkt->src_ip, pkt->src_port) < 0) {
            ml_derp_queue_send(ml, p->public_key, pong, pong_len);
            ESP_LOGD(TAG, "PONG -> %s via DERP (direct send failed)", p->hostname);
        } else {
            ESP_LOGD(TAG, "PONG -> %s direct", p->hostname);
        }
    } else {
        ml_derp_queue_send(ml, p->public_key, pong, pong_len);
        ESP_LOGD(TAG, "PONG -> %s via DERP", p->hostname);
    }
}

static void process_disco_pong(microlink_t *ml, const ml_rx_packet_t *pkt,
                                 const uint8_t *sender_disco_key,
                                 const uint8_t *decrypted, size_t decrypted_len) {
    if (decrypted_len < 14) return;

    const uint8_t *txid = decrypted + 2;
    uint64_t now = ml_get_time_ms();

    /* Match transaction ID */
    bool matched = false;
    for (int i = 0; i < MAX_PENDING_PROBES; i++) {
        if (!pending_probes[i].active) continue;
        if (memcmp(pending_probes[i].txid, txid, DISCO_TXID_LEN) != 0) continue;

        int peer_idx = pending_probes[i].peer_index;
        if (peer_idx < 0 || peer_idx >= ml->peer_count) {
            pending_probes[i].active = false;
            continue;
        }

        ml_peer_t *p = &ml->peers[peer_idx];
        uint64_t rtt_ms = now - pending_probes[i].sent_ms;

        /* local patch (upstream 2cfc1fb): the PONG must be sealed
         * by the disco key of the peer that was pinged, and a direct one
         * must come back from exactly the address that txid went to. The
         * probe stays open for the real PONG otherwise. */
        if (memcmp(sender_disco_key, p->disco_key, 32) != 0) {
            continue;
        }
        ml_pong_path_t path = ml_disco_pong_path(pkt->via_derp, pkt->src_ip, pkt->src_port,
                                                 pending_probes[i].dest_ip,
                                                 pending_probes[i].dest_port);
        if (path == ML_PONG_REJECT) {
            continue;
        }

        ESP_LOGD(TAG, "DISCO PONG from %s: RTT=%llu ms (via %s)",
                 p->hostname, (unsigned long long)rtt_ms,
                 pkt->via_derp ? "DERP" : "direct");

        p->last_pong_recv_ms = now;

        /* If direct reply, update best path -- but stick to the current one
         * while it still answers. A peer can answer from two addresses (its
         * LAN address and its public NAT mapping are both in the netmap and
         * both get our ping; a NAT may also flip ports), and following every
         * PONG made best_ip/best_port flap between them; with no data
         * flowing, every flap forced a WireGuard handshake below (measured:
         * one per 3 s toward such a peer). The reference client keeps
         * bestAddr while it is trusted (trustUDPAddrDuration, 6.5 s) and
         * only moves on clearly better latency; without per-endpoint
         * latency here the rule is: keep the best while it answered within
         * that window, let another address take over once it went quiet. */
        if (path == ML_PONG_DIRECT && p->has_direct_path &&
            (p->best_ip != pkt->src_ip || p->best_port != pkt->src_port) &&
            (now - p->best_last_pong_ms) < ML_DISCO_BEST_STICKY_MS) {
            ESP_LOGD(TAG, "PONG from %s via %d.%d.%d.%d:%d, keeping best %d.%d.%d.%d:%d (answered %llu ms ago)",
                     p->hostname,
                     (int)((pkt->src_ip >> 24) & 0xFF), (int)((pkt->src_ip >> 16) & 0xFF),
                     (int)((pkt->src_ip >> 8) & 0xFF), (int)(pkt->src_ip & 0xFF), (int)pkt->src_port,
                     (int)((p->best_ip >> 24) & 0xFF), (int)((p->best_ip >> 16) & 0xFF),
                     (int)((p->best_ip >> 8) & 0xFF), (int)(p->best_ip & 0xFF), (int)p->best_port,
                     (unsigned long long)(now - p->best_last_pong_ms));
            pending_probes[i].active = false;
            matched = true;
            break;
        }
        if (path == ML_PONG_DIRECT) {
            p->best_ip = pkt->src_ip;
            p->best_port = pkt->src_port;
            p->best_last_pong_ms = now;
            p->has_direct_path = true;
            p->trust_until_ms = now + ML_DISCO_TRUST_DURATION_MS;
            /* Phase 1.5g — a direct PONG arrived; clear the DERP-only flag so
             * we'll switch back to direct (handled by wireguardif_update_endpoint
             * a few lines below with the new pkt->src_ip:src_port). */
            p->derp_fallback_active = false;

            /* Update WireGuard endpoint to direct path.
             * Always update the stored endpoint. Only force a handshake if we
             * already have an active WG session (peer has us in their config).
             * For idle peers, the next incoming initiation will use this endpoint. */
            if (ml->wg_netif && p->wg_peer_index >= 0) {
                struct netif *netif = (struct netif *)ml->wg_netif;
                ip_addr_t ep_ip;
                IP_SET_TYPE_VAL(ep_ip, IPADDR_TYPE_V4);
                ip4_addr_set_u32(ip_2_ip4(&ep_ip), htonl(pkt->src_ip));
                wg_tcpip_update_endpoint(netif, (u8_t)p->wg_peer_index,
                                             &ep_ip, pkt->src_port);

                /* Only call connect (forces handshake) if:
                 * 1. Peer has an active WG session, AND
                 * 2. The endpoint actually changed (avoid re-handshake on every heartbeat PONG) */
                ip_addr_t cur_ip;
                u16_t cur_port;
                err_t is_up = wg_tcpip_peer_is_up(netif, (u8_t)p->wg_peer_index,
                                                       &cur_ip, &cur_port);
                if (is_up == ERR_OK) {
                    /* Check if endpoint actually changed */
                    uint32_t cur_ip_u32 = ip4_addr_get_u32(ip_2_ip4(&cur_ip));
                    uint32_t new_ip_u32 = htonl(pkt->src_ip);
                    if (cur_ip_u32 != new_ip_u32 || cur_port != pkt->src_port) {
                        /* Throughput-collapse fix (2026-05-24): peers behind
                         * carrier-grade NAT (here: dk-tailscale-lxc, observed
                         * port flipping every 30-60 s between :41641 and
                         * :41642) generate continuous endpoint-changed PONGs.
                         * The old code unconditionally re-handshaked on every
                         * flip — each handshake stalls TX ~5-15 s, which is
                         * what the user sees as "speedtest collapses to
                         * 0.07 Mbps".
                         *
                         * wireguardif_update_endpoint() above already updated
                         * peer->ip:port — the next TX packet goes to the new
                         * endpoint with the EXISTING valid keypair. WireGuard
                         * authenticates by key, not by endpoint, so the peer
                         * still decrypts our packets correctly.
                         *
                         * Only force a fresh handshake when the encrypted
                         * data path is ALSO stale (no RX in 5+ s) — at that
                         * point the keypair may genuinely be out of sync. */
                        struct wireguard_device *dev = (struct wireguard_device *)netif->state;
                        uint32_t last_rx_age_ms = 0xFFFFFFFF;
                        if (dev && p->wg_peer_index < WIREGUARD_MAX_PEERS) {
                            struct wireguard_peer *wp = &dev->peers[p->wg_peer_index];
                            if (wp->last_rx) {
                                uint32_t now_wg = wireguard_sys_now();
                                uint32_t age = now_wg - wp->last_rx;
                                last_rx_age_ms = (age > 0x7FFFFFFFu) ? 0 : age;
                            }
                        }
                        bool data_alive = (last_rx_age_ms < 5000);
                        if (data_alive) {
                            ESP_LOGI(TAG, "WG endpoint port flip (NAT-rebind) for %s "
                                          "%d.%d.%d.%d:%d -> :%d; data alive "
                                          "(last_rx=%ums), reusing keypair (no handshake)",
                                     p->hostname,
                                     (int)((cur_ip_u32 >> 0) & 0xFF), (int)((cur_ip_u32 >> 8) & 0xFF),
                                     (int)((cur_ip_u32 >> 16) & 0xFF), (int)((cur_ip_u32 >> 24) & 0xFF),
                                     (int)cur_port, (int)pkt->src_port,
                                     (unsigned)last_rx_age_ms);
                        } else {
                            /* No data lately either -- still no reason for a
                             * handshake. WireGuard authenticates by key and
                             * roams by design: the existing keypair keeps
                             * working at the new address, and a peer that
                             * really lost the session is caught by the WG
                             * timers and by the DERP retry above (up != OK).
                             * The forced handshake that used to sit here
                             * fought wireguardif's own roaming on a
                             * dual-homed peer -- DISCO's best said one of its
                             * addresses, its WireGuard packets arrived from
                             * the other, so the endpoint changed on every
                             * heartbeat and re-handshaked every 3 s for ever.
                             * The reference client never handshakes on an
                             * endpoint change. */
                            ESP_LOGD(TAG, "WG endpoint re-pointed to direct: %d.%d.%d.%d:%d for %s "
                                          "(last_rx=%ums, session kept)",
                                     (int)((pkt->src_ip >> 24) & 0xFF), (int)((pkt->src_ip >> 16) & 0xFF),
                                     (int)((pkt->src_ip >> 8) & 0xFF), (int)(pkt->src_ip & 0xFF),
                                     (int)pkt->src_port, p->hostname,
                                     (unsigned)last_rx_age_ms);
                        }
                    }
                } else {
                    ESP_LOGD(TAG, "WG endpoint stored (no session): %d.%d.%d.%d:%d for %s",
                             (int)((pkt->src_ip >> 24) & 0xFF), (int)((pkt->src_ip >> 16) & 0xFF),
                             (int)((pkt->src_ip >> 8) & 0xFF), (int)(pkt->src_ip & 0xFF),
                             (int)pkt->src_port, p->hostname);
                    /* Direct-path discovered but no WG session yet. Fire a one-shot
                     * handshake init via direct UDP, but rate-limit so a dropped or
                     * unanswered init gets another try every INITIAL_HANDSHAKE_RETRY_MS.
                     * The original implementation set a single boolean and gave up —
                     * any peer whose first init was lost stayed forever without a
                     * session even though subsequent direct PONGs kept arriving.
                     * We still clear peer->active right after wireguardif_connect()
                     * so the WG layer doesn't busy-loop retries at 5 s; the retry
                     * cadence comes from this DISCO PONG handler instead. */
                    #define INITIAL_HANDSHAKE_RETRY_MS 30000ULL
                    bool first_try = (p->last_init_handshake_ms == 0);
                    bool retry_due = !first_try &&
                                     (now - p->last_init_handshake_ms > INITIAL_HANDSHAKE_RETRY_MS);
                    if (first_try || retry_due) {
                        p->last_init_handshake_ms = now;
                        wg_tcpip_update_endpoint(netif, (u8_t)p->wg_peer_index,
                                                     &ep_ip, pkt->src_port);
                        /* connect, then peer->active = false, one TCPIP step */
                        wg_tcpip_connect_passive(netif, (u8_t)p->wg_peer_index);
                        ESP_LOGI(TAG, "WG direct handshake %s to %s",
                                 first_try ? "init" : "retry", p->hostname);
                    }
                    #undef INITIAL_HANDSHAKE_RETRY_MS
                }
            }
        }

        pending_probes[i].active = false;
        matched = true;
        break;
    }

    if (!matched) {
        /* Rate-limited for the same reason as the probe-table-full warning
         * above: a peer retrying eagerly against us produces a continuous
         * unmatched-pong stream, and logging every one of them starved the
         * task watchdog into a reboot loop (field-observed on the bench under
         * fire from one aggressive peer). The lookup work is also skipped
         * while suppressed — it only feeds the log line. */
        static uint64_t last_unmatched_log_ms = 0;
        static uint32_t unmatched_suppressed = 0;
        uint64_t now_ms = ml_get_time_ms();
        if (now_ms - last_unmatched_log_ms > 10000) {
            /* Find peer by disco key for logging */
            int peer_idx = find_peer_by_disco_key(ml, sender_disco_key);
            const char *name = peer_idx >= 0 ? ml->peers[peer_idx].hostname : "?";
            int active_count = 0;
            for (int i = 0; i < MAX_PENDING_PROBES; i++) {
                if (pending_probes[i].active) active_count++;
            }
            ESP_LOGW(TAG, "DISCO PONG unmatched from %s (via %s) txid=%02x%02x%02x%02x, active_probes=%d"
                          " (%lu more suppressed in the last 10s)",
                     name, pkt->via_derp ? "DERP" : "direct",
                     txid[0], txid[1], txid[2], txid[3], active_count,
                     (unsigned long)unmatched_suppressed);
            last_unmatched_log_ms = now_ms;
            unmatched_suppressed = 0;
        } else {
            unmatched_suppressed++;
        }
    }
}

static void process_disco_packet(microlink_t *ml, const ml_rx_packet_t *pkt) {
    if (pkt->len < 62) return;  /* magic(6) + key(32) + nonce(24) = 62 minimum */

    /* Verify DISCO magic */
    if (memcmp(pkt->data, DISCO_MAGIC, 6) != 0) return;

    ESP_LOGD(TAG, "DISCO RX: %d bytes via %s, disco_key=%02x%02x%02x%02x",
             (int)pkt->len, pkt->via_derp ? "DERP" : "direct",
             pkt->data[6], pkt->data[7], pkt->data[8], pkt->data[9]);

    /* Extract sender's disco public key */
    const uint8_t *sender_disco_key = pkt->data + 6;

    /* Extract nonce */
    const uint8_t *nonce = pkt->data + 38;

    /* Decrypt ciphertext */
    const uint8_t *ciphertext = pkt->data + 62;
    size_t ciphertext_len = pkt->len - 62;

    if (ciphertext_len < NACL_BOX_MACBYTES) return;

    /* Identify the sender by its disco key BEFORE touching the crypto
     * (reference client: discoInfoForKnownPeerLocked only for keys that
     * belong to a peer). A key that matches no peer -- a rotation the netmap
     * has not delivered yet, or a stranger -- is dropped without an X25519;
     * the handlers below could do nothing with it anyway. */
    int sender_idx = find_peer_by_disco_key(ml, sender_disco_key);
    if (sender_idx < 0) {
        /* local patch (GitHub #18): a netmap peer that was refused a slot
         * and is now contacting the board gets one, from an offline or idle
         * peer. At most one try per peer every 5 s; this packet is still
         * dropped, the peer's next ping finds it in the table. */
        for (int w = 0; w < ML_WAIT_MAX; w++) {
            ml_peer_update_t *u = ml->wait[w];
            if (!u || memcmp(u->disco_key, sender_disco_key, 32) != 0) continue;
            uint64_t t = ml_get_time_ms();
            if (ml->wait_try_ms[w] && t - ml->wait_try_ms[w] < 5000) break;
            ml->wait_try_ms[w] = t;
            ESP_LOGI(TAG, "Waiting peer %s contacted the board, asking for a slot", u->hostname);
            if (add_peer_as(ml, u, ML_EVICT_IN_WANTED) >= 0) {
                wait_drop(ml, w);
                ml_peer_nvs_flush();
            }
            break;
        }
        static uint64_t last_unknown_log_ms = 0;
        static uint32_t unknown_suppressed = 0;
        uint64_t now_ms = ml_get_time_ms();
        if (now_ms - last_unknown_log_ms > 10000) {
            ESP_LOGD(TAG, "DISCO from unknown disco key %02x%02x%02x%02x... via %s dropped"
                          " (%lu more in the last 10 s)",
                     sender_disco_key[0], sender_disco_key[1],
                     sender_disco_key[2], sender_disco_key[3],
                     pkt->via_derp ? "DERP" : "direct", (unsigned long)unknown_suppressed);
            last_unknown_log_ms = now_ms;
            unknown_suppressed = 0;
        } else {
            unknown_suppressed++;
        }
        return;
    }
    const uint8_t *shared = disco_shared_key(ml, &ml->peers[sender_idx]);
    if (!shared) return;

    size_t plaintext_len = ciphertext_len - NACL_BOX_MACBYTES;
    uint8_t *plaintext = malloc(plaintext_len);
    if (!plaintext) return;

    if (nacl_box_open_afternm(plaintext, ciphertext, ciphertext_len, nonce, shared) != 0) {
        /* The sender is a known peer, so a MAC failure means OUR key material
         * for it is stale (#31); the prefix lets it be correlated externally. */
        static uint64_t last_bad_mac_log_ms = 0;
        uint64_t bad_now_ms = ml_get_time_ms();
        if (bad_now_ms - last_bad_mac_log_ms > 10000) {
            last_bad_mac_log_ms = bad_now_ms;
            ESP_LOGW(TAG, "DISCO decrypt failed (from %s via %s, disco_key=%02x%02x%02x%02x...)",
                     ml->peers[sender_idx].hostname,
                     pkt->via_derp ? "DERP" : "direct",
                     sender_disco_key[0], sender_disco_key[1],
                     sender_disco_key[2], sender_disco_key[3]);
        }
        free(plaintext);
        return;
    }

    if (plaintext_len < 2) {
        free(plaintext);
        return;
    }

    uint8_t msg_type = plaintext[0];
    switch (msg_type) {
    case DISCO_MSG_PING:
        process_disco_ping(ml, pkt, sender_disco_key, plaintext, plaintext_len);
        break;
    case DISCO_MSG_PONG:
        process_disco_pong(ml, pkt, sender_disco_key, plaintext, plaintext_len);
        break;
    case DISCO_MSG_CALL_ME_MAYBE:
        {
            /* CallMeMaybe: after type(1)+version(1), payload is N x 18-byte entries
             * Each entry: 16-byte IP (IPv6 or IPv4-mapped) + 2-byte port (big-endian) */
            int peer_idx = find_peer_by_disco_key(ml, sender_disco_key);
            if (peer_idx < 0) {
                ESP_LOGW(TAG, "CallMeMaybe from unknown peer");
                break;
            }

            const uint8_t *ep_data = plaintext + 2;
            size_t ep_data_len = plaintext_len - 2;
            int ep_count = ep_data_len / 18;

            ESP_LOGD(TAG, "CallMeMaybe from %s: %d endpoints (udp_path=%d, at_sock=%d)",
                     ml->peers[peer_idx].hostname, ep_count,
                     disco_has_udp_path(ml), ml_at_socket_is_ready());

            /* No CallMeMaybe in reply. The reference client (magicsock
             * handleCallMeMaybe) only pings the endpoints it was given; it
             * sends its own CallMeMaybe when IT has traffic for us and no
             * trusted direct path. microlink used to echo one back, so two
             * microlink nodes without a WireGuard session bounced
             * CallMeMaybe -> ping burst -> CallMeMaybe between each other for
             * ever (esphome-tailscale#46: ~9 DISCO packets/s from one peer).
             * The peer learns our address from the source of the pings below
             * and from the PONGs we send to its own pings; we learn its from
             * the PONGs to our probes of its netmap endpoints.
             *
             * Per-peer floor on the burst: a well-behaved peer sends at most
             * one CallMeMaybe per heartbeat (3 s); faster than that is an
             * older microlink echoing ours, and every probe below costs an
             * X25519. A suppressed burst is simply dropped: the peer's next
             * CallMeMaybe or our next probe round covers it. */
            ml_peer_t *cp = &ml->peers[peer_idx];
            uint64_t cmm_now = ml_get_time_ms();
            bool burst_ok = (cp->last_cmm_rx_ms == 0) ||
                            (cmm_now - cp->last_cmm_rx_ms >= ML_DISCO_CMM_BURST_FLOOR_MS);
            if (burst_ok) {
                cp->last_cmm_rx_ms = cmm_now;
            } else {
                ESP_LOGD(TAG, "CallMeMaybe burst from %s suppressed (%llu ms after the previous one)",
                         cp->hostname, (unsigned long long)(cmm_now - cp->last_cmm_rx_ms));
            }

            /* Probe each endpoint with a DISCO ping.
             * Skip on cellular: direct UDP impossible, saves TX queue capacity. */
            for (int i = 0; !ml_at_socket_is_ready() && i < ep_count && i < ML_MAX_ENDPOINTS; i++) {
                const uint8_t *entry = ep_data + (i * 18);
                uint16_t port = (entry[16] << 8) | entry[17];

                /* Check for IPv4-mapped IPv6: ::ffff:A.B.C.D */
                bool is_v4_mapped = true;
                for (int j = 0; j < 10; j++) {
                    if (entry[j] != 0) { is_v4_mapped = false; break; }
                }
                if (entry[10] != 0xff || entry[11] != 0xff) is_v4_mapped = false;

                ESP_LOGD(TAG, "  CMM ep[%d]: v4mapped=%d port=%d bytes=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                         i, is_v4_mapped, port,
                         entry[0], entry[1], entry[2], entry[3],
                         entry[4], entry[5], entry[6], entry[7],
                         entry[8], entry[9], entry[10], entry[11],
                         entry[12], entry[13], entry[14], entry[15]);

                if (!is_v4_mapped || port == 0) continue;

                uint32_t ip = ((uint32_t)entry[12] << 24) |
                              ((uint32_t)entry[13] << 16) |
                              ((uint32_t)entry[14] << 8) |
                              (uint32_t)entry[15];
                /* local patch (upstream 2e567c6): never probe a
                 * tunnel-internal, loopback, multicast or broadcast address. */
                if (!wg_endpoint_ip4_is_valid_underlay(ip)) continue;

                if (!burst_ok) continue;

                /* Send DISCO ping to this endpoint */
                if (disco_has_udp_path(ml)) {
                    uint8_t ping_pkt[256];
                    size_t ping_len = 0;
                    disco_build_ping(ml, peer_idx, ip, port, ping_pkt, &ping_len);

                    if (ping_len > 0) {
                        int ret = disco_udp_sendto(ml, ping_pkt, ping_len, ip, port);
                        ESP_LOGD(TAG, "CMM probe -> %d.%d.%d.%d:%d (%d bytes, ret=%d)",
                                 (int)((ip >> 24) & 0xFF), (int)((ip >> 16) & 0xFF),
                                 (int)((ip >> 8) & 0xFF), (int)(ip & 0xFF),
                                 (int)port, (int)ping_len, ret);
                    }
                } else {
                    ESP_LOGW(TAG, "CMM probe skipped: no UDP path (sock4=%d)", ml->disco_sock4);
                }
            }

            /* Also force-ping peer's known endpoints from MapResponse */
            if (burst_ok) {
                disco_send_ping_to_peer(ml, peer_idx, true);
            }
        }
        break;
    default:
        ESP_LOGW(TAG, "Unknown DISCO message type: 0x%02x", msg_type);
        break;
    }

    free(plaintext);
    /* pkt->data is freed by the caller */
}

/* ============================================================================
 * WireGuard Packet Processing
 * ========================================================================== */

static void process_wg_packet(microlink_t *ml, const ml_rx_packet_t *pkt) {
    /* local patch (T5): per received packet, so DEBUG, not INFO. */
    ESP_LOGD(TAG, "WG RX: %d bytes, via_derp=%d, type=%d, from=%02x%02x%02x%02x",
             (int)pkt->len, pkt->via_derp,
             pkt->len >= 4 ? pkt->data[0] : -1,
             pkt->src_pubkey[0], pkt->src_pubkey[1], pkt->src_pubkey[2], pkt->src_pubkey[3]);
    if (!ml->wg_netif) {
        free(pkt->data);
        return;
    }

    struct netif *netif = (struct netif *)ml->wg_netif;
    void *device = netif->state;
    if (!device) {
        free(pkt->data);
        return;
    }

    /* Allocate PBUF_RAM and copy data so the pbuf OWNS its data: the device
     * decrypts into a fresh pbuf and posts that to tcpip_input(), and this
     * one is freed by wireguardif_network_rx() when it is done with it. */
    struct pbuf *p = pbuf_alloc(PBUF_RAW, pkt->len, PBUF_RAM);
    if (!p) {
        free(pkt->data);
        return;
    }
    pbuf_take(p, pkt->data, pkt->len);
    free(pkt->data);  /* Original data no longer needed — pbuf has its own copy */

    /* Build source address */
    ip_addr_t addr;
    if (pkt->via_derp) {
        ip_addr_set_any(false, &addr);
    } else {
        IP_SET_TYPE_VAL(addr, IPADDR_TYPE_V4);
        ip4_addr_set_u32(ip_2_ip4(&addr), htonl(pkt->src_ip));
    }

    /* Hand the datagram to the device on the TCPIP thread, which owns the
     * peer and keypair state it will touch (decrypt, keypair rotation, the
     * keepalive or handshake reply it may send). Returns when done. */
    wg_tcpip_network_rx(device, p, &addr, pkt->src_port);
}

/* ============================================================================
 * SendCallMeMaybe (client-initiated NAT traversal)
 *
 * Sends our local endpoints (LAN + STUN) to a peer via DERP, telling them
 * "connect to me at these addresses". Peer will then initiate WireGuard
 * handshakes to each endpoint, bypassing NAT asymmetry.
 *
 * Reference: tailscale/wgengine/magicsock/magicsock.go (sendCallMeMaybe)
 * ========================================================================== */

static void disco_send_call_me_maybe(microlink_t *ml, int peer_idx) {
    ml_peer_t *p = &ml->peers[peer_idx];

    /* Build plaintext: [type(1)][version(1)][endpoints(N * 18)] */
    uint8_t plaintext[2 + 3 * 18];  /* Up to 3 endpoints */
    int pt_len = 0;
    int ep_count = 0;

    plaintext[pt_len++] = DISCO_MSG_CALL_ME_MAYBE;
    plaintext[pt_len++] = 0;  /* version */

    /* 1. Local LAN IP endpoint (critical for same-network peers) */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
            uint32_t local_ip = ntohl(ip_info.ip.addr);
            uint16_t local_port = ml->disco_local_port;

            if (local_port > 0) {
                /* IPv6-mapped IPv4: ::ffff:A.B.C.D */
                memset(plaintext + pt_len, 0, 10); pt_len += 10;
                plaintext[pt_len++] = 0xff;
                plaintext[pt_len++] = 0xff;
                plaintext[pt_len++] = (local_ip >> 24) & 0xFF;
                plaintext[pt_len++] = (local_ip >> 16) & 0xFF;
                plaintext[pt_len++] = (local_ip >> 8) & 0xFF;
                plaintext[pt_len++] = local_ip & 0xFF;
                plaintext[pt_len++] = (local_port >> 8) & 0xFF;
                plaintext[pt_len++] = local_port & 0xFF;
                ep_count++;

                ESP_LOGD(TAG, "CMM endpoint: LAN %lu.%lu.%lu.%lu:%u",
                         (unsigned long)((local_ip >> 24) & 0xFF),
                         (unsigned long)((local_ip >> 16) & 0xFF),
                         (unsigned long)((local_ip >> 8) & 0xFF),
                         (unsigned long)(local_ip & 0xFF), local_port);
            }
        }
    }

    /* 2. STUN public endpoint (for cross-NAT peers) */
    if (ml->stun_public_ip != 0) {
        uint32_t pub_ip = ml->stun_public_ip;
        uint16_t pub_port = (ml->stun_public_port != 0) ? ml->stun_public_port : ml->disco_local_port;

        memset(plaintext + pt_len, 0, 10); pt_len += 10;
        plaintext[pt_len++] = 0xff;
        plaintext[pt_len++] = 0xff;
        plaintext[pt_len++] = (pub_ip >> 24) & 0xFF;
        plaintext[pt_len++] = (pub_ip >> 16) & 0xFF;
        plaintext[pt_len++] = (pub_ip >> 8) & 0xFF;
        plaintext[pt_len++] = pub_ip & 0xFF;
        plaintext[pt_len++] = (pub_port >> 8) & 0xFF;
        plaintext[pt_len++] = pub_port & 0xFF;
        ep_count++;

        ESP_LOGD(TAG, "CMM endpoint: STUN %lu.%lu.%lu.%lu:%u",
                 (unsigned long)((pub_ip >> 24) & 0xFF),
                 (unsigned long)((pub_ip >> 16) & 0xFF),
                 (unsigned long)((pub_ip >> 8) & 0xFF),
                 (unsigned long)(pub_ip & 0xFF), pub_port);
    }

    if (ep_count == 0) {
        ESP_LOGW(TAG, "CMM: no endpoints available for %s", p->hostname);
        return;
    }

    /* Encrypt with NaCl box */
    uint8_t nonce[DISCO_NONCE_LEN];
    esp_fill_random(nonce, DISCO_NONCE_LEN);

    uint8_t ciphertext[sizeof(plaintext) + NACL_BOX_MACBYTES];
    const uint8_t *shared = disco_shared_key(ml, p);
    if (!shared) return;
    nacl_box_afternm(ciphertext, plaintext, pt_len, nonce, shared);

    /* Build packet: magic(6) + disco_pubkey(32) + nonce(24) + ciphertext */
    uint8_t pkt[256];
    size_t pos = 0;
    memcpy(pkt + pos, DISCO_MAGIC, 6); pos += 6;
    memcpy(pkt + pos, ml->disco_public_key, 32); pos += 32;
    memcpy(pkt + pos, nonce, DISCO_NONCE_LEN); pos += DISCO_NONCE_LEN;
    size_t ct_len = pt_len + NACL_BOX_MACBYTES;
    memcpy(pkt + pos, ciphertext, ct_len); pos += ct_len;

    /* Send via DERP */
    esp_err_t err = ml_derp_queue_send(ml, p->public_key, pkt, pos);
    if (err == ESP_OK) {
        ESP_LOGD(TAG, "CallMeMaybe sent to %s (%d endpoints)", p->hostname, ep_count);
    } else {
        ESP_LOGW(TAG, "CallMeMaybe send failed for %s: %d", p->hostname, err);
    }
}

/* Public wrapper for UDP API to trigger CallMeMaybe.
 * Skip on cellular: our endpoints are behind CGNAT and unreachable. */
void ml_wg_mgr_send_cmm(microlink_t *ml, uint32_t peer_vpn_ip) {
    if (ml_at_socket_is_ready()) return;  /* cellular: CMM useless */
    int idx = find_peer_by_ip(ml, peer_vpn_ip);
    if (idx >= 0) {
        disco_send_call_me_maybe(ml, idx);
    }
}

/* On-demand WG handshake trigger (called from TCP/UDP API when session needed).
 *
 * Dual-path strategy:
 * 1. DERP: Always send via DERP relay (reliable, works through all NATs)
 * 2. Direct: If DISCO has discovered a direct endpoint, ALSO send the
 *    handshake init directly to the peer's UDP port. This is critical
 *    because the direct path hits magicsock's receiveIPv4() handler which
 *    calls noteRecvActivity() → maybeReconfigWireguardLocked() to re-add
 *    trimmed peers to wireguard-go. The DERP path alone does NOT trigger
 *    this re-add for WG handshake packets, so idle peers silently drop
 *    DERP-only handshake inits.
 *
 * The direct handshake arrives at the peer's magicsock UDP socket, wakes
 * the lazy peer, and wireguard-go processes the init and responds. */
esp_err_t ml_wg_mgr_trigger_handshake(microlink_t *ml, uint32_t dest_vpn_ip) {
    if (!ml || !ml->wg_netif) return ESP_ERR_INVALID_STATE;

    int idx = find_peer_by_ip(ml, dest_vpn_ip);
    if (idx < 0) return ESP_ERR_NOT_FOUND;

    ml_peer_t *p = &ml->peers[idx];
    if (p->wg_peer_index < 0) return ESP_ERR_INVALID_STATE;

    struct netif *netif = (struct netif *)ml->wg_netif;

    /* Don't destroy an existing valid session */
    err_t is_up = wg_tcpip_peer_is_up(netif, (u8_t)p->wg_peer_index, NULL, NULL);
    if (is_up == ERR_OK) return ESP_OK;

    /* Path 1: DERP (reliable fallback) */
    wg_tcpip_connect_derp(netif, (u8_t)p->wg_peer_index);
    ESP_LOGW(TAG, "WG handshake triggered (DERP) to %s", p->hostname);

    /* Path 2: Direct UDP (if DISCO has a known endpoint).
     * This wakes the peer's magicsock via receiveIPv4 → noteRecvActivity.
     * Set connect_ip first, then call wireguardif_connect which copies
     * connect_ip → ip and starts a second handshake to the direct endpoint. */
    if (p->best_ip != 0 && p->best_port != 0) {
        ip_addr_t ep_ip;
        IP_SET_TYPE_VAL(ep_ip, IPADDR_TYPE_V4);
        ip4_addr_set_u32(ip_2_ip4(&ep_ip), htonl(p->best_ip));
        /* local patch (upstream 3f2216a): connect only if the
         * endpoint was taken; on ERR_ARG connect would re-force the old one. */
        if (wg_tcpip_update_endpoint(netif, (u8_t)p->wg_peer_index,
                                     &ep_ip, p->best_port) != ERR_OK) {
            return ESP_OK;
        }
        wg_tcpip_connect(netif, (u8_t)p->wg_peer_index);
        ESP_LOGW(TAG, "WG handshake triggered (direct) to %s at %d.%d.%d.%d:%d",
                 p->hostname,
                 (int)((p->best_ip >> 24) & 0xFF), (int)((p->best_ip >> 16) & 0xFF),
                 (int)((p->best_ip >> 8) & 0xFF), (int)(p->best_ip & 0xFF),
                 (int)p->best_port);
    }

    return ESP_OK;
}

bool ml_wg_mgr_peer_is_up(microlink_t *ml, uint32_t vpn_ip) {
    if (!ml || !ml->wg_netif) return false;
    int idx = find_peer_by_ip(ml, vpn_ip);
    if (idx < 0) return false;
    ml_peer_t *p = &ml->peers[idx];
    if (p->wg_peer_index < 0) return false;
    struct netif *netif = (struct netif *)ml->wg_netif;
    ip_addr_t cur_ip;
    u16_t cur_port;
    bool up = wg_tcpip_peer_is_up(netif, (u8_t)p->wg_peer_index, &cur_ip, &cur_port) == ERR_OK;
    if (up) {
        /* Verify WG internal peer key matches our DISCO peer */
        struct wireguard_device *dev = (struct wireguard_device *)netif->state;
        if (dev && p->wg_peer_index < WIREGUARD_MAX_PEERS) {
            struct wireguard_peer *wp = &dev->peers[p->wg_peer_index];
            bool key_match = (memcmp(wp->public_key, p->public_key, 32) == 0);
            ESP_LOGI(TAG, "WG peer UP: %s wg_idx=%d ep=%s:%u key=%02x%02x%02x%02x %s",
                     p->hostname, p->wg_peer_index,
                     ip_addr_isany(&cur_ip) ? "DERP" : ipaddr_ntoa(&cur_ip),
                     cur_port,
                     wp->public_key[0], wp->public_key[1],
                     wp->public_key[2], wp->public_key[3],
                     key_match ? "KEY_OK" : "KEY_MISMATCH!");
        }
    }
    return up;
}

/* ============================================================================
 * Periodic DISCO probing (rate-limited per tailscaled timing)
 * ========================================================================== */

/* Max upgrade probes per call to spread DISCO load across ticks.
 * With 16 allowed peers: full probe cycle = 8 ticks × 1s = 8s,
 * well within the 15s upgrade interval. */
#define DISCO_PROBES_PER_TICK 2

static int disco_probe_start_idx = 0;

static void disco_periodic_probes(microlink_t *ml) {
    uint64_t now = ml_get_time_ms();
    int upgrade_probes_sent = 0;

    /* Rotate start index so we don't always process peers in the same order */
    int start = disco_probe_start_idx;
    if (start >= ml->peer_count) start = 0;

    for (int n = 0; n < ml->peer_count; n++) {
        int i = (start + n) % ml->peer_count;
        ml_peer_t *p = &ml->peers[i];
        if (!p->active) continue;

        /* Peer allowlist filter: check early so we can skip expensive work.
         * Inbound DISCO pings from any peer are still answered (don't break remote). */
        bool peer_allowed = ml_config_peer_is_allowed(
            ml->config_httpd, p->vpn_ip);

        /* Check if direct path trust has expired (always runs, not throttled).
         *
         * Throughput-collapse fix (2026-05-24): the old code unconditionally
         * called wireguardif_connect_derp() on trust-expiry, which ZEROES
         * peer->ip:port. Under heavy AP+STA radio contention (phone
         * speedtest), DISCO PINGs starve much sooner than the encrypted
         * WG data path. All 3-4 active peers' direct paths "expired" at
         * the same time even though encrypted data was still flowing on
         * the direct UDP endpoint. They were all forced onto the single
         * shared DERP TCP socket, whose send queue immediately overflowed
         * (ERR_WOULDBLOCK), and the speedtest TCP collapsed and stayed
         * collapsed because the back-off never recovered.
         *
         * New policy:
         *   1. Read peer->last_rx from the WG layer to see if encrypted
         *      data is still flowing on the direct endpoint.
         *   2. If data IS flowing (last_rx < 30 s old), KEEP the direct
         *      endpoint intact — only clear has_direct_path so the upgrade
         *      probe re-fires, and burst 3 DISCO PINGs to recover trust.
         *   3. If data is ALSO stale, then the path really is dead and the
         *      old behaviour (zero endpoint + DERP handshake) is correct.
         */
        if (p->has_direct_path && now > p->trust_until_ms) {
            /* Look up WG-side last_rx age before deciding. */
            uint32_t last_rx_age_ms = 0xFFFFFFFF;
            if (ml->wg_netif && p->wg_peer_index >= 0 &&
                p->wg_peer_index < WIREGUARD_MAX_PEERS) {
                struct netif *netif = (struct netif *)ml->wg_netif;
                struct wireguard_device *dev = (struct wireguard_device *)netif->state;
                if (dev) {
                    struct wireguard_peer *wp = &dev->peers[p->wg_peer_index];
                    if (wp->last_rx) {
                        uint32_t now_wg = wireguard_sys_now();
                        uint32_t age = now_wg - wp->last_rx;
                        /* Saturate against the unsigned wrap that fires
                         * when last_rx is updated mid-read. */
                        last_rx_age_ms = (age > 0x7FFFFFFFu) ? 0 : age;
                    }
                }
            }

            bool data_flowing = (last_rx_age_ms < 30000);

            p->has_direct_path = false;

            if (peer_allowed) {
                if (data_flowing) {
                    /* PINGs stale but data alive — KEEP the direct endpoint.
                     * Don't call wireguardif_connect_derp(): zeroing peer->ip
                     * here is the exact pessimisation that caused the
                     * throughput collapse. Send ONE re-probe (the 3-burst
                     * earlier version cost ~5 ms ChaCha20-Poly1305 per PING
                     * and with 11 peers triggering at the same tick blocked
                     * disco_periodic_probes for 280+ ms — that was the
                     * remaining stutter source the operator was seeing). */
                    ESP_LOGI(TAG, "Direct path PING-stale for %s but data flowing "
                                  "(last_rx=%ums) - keeping endpoint, single PING",
                             p->hostname, (unsigned)last_rx_age_ms);
                    if (!ml_at_socket_is_ready()) {
                        disco_send_ping_to_peer(ml, i, true);
                    }
                } else {
                    /* Encrypted data ALSO stopped — the direct path is really
                     * dead. Fall back to DERP. */
                    bool session_up = false;
                    if (ml->wg_netif && p->wg_peer_index >= 0) {
                        struct netif *netif = (struct netif *)ml->wg_netif;
                        session_up = (wg_tcpip_peer_is_up(netif, (u8_t)p->wg_peer_index,
                                                             NULL, NULL) == ERR_OK);
                        if (session_up) {
                            ESP_LOGI(TAG, "Direct path to %s expired (last_rx=%ums), "
                                          "reverting to DERP", p->hostname,
                                     (unsigned)last_rx_age_ms);
                            wg_tcpip_connect_derp(netif, (u8_t)p->wg_peer_index);
                            ESP_LOGI(TAG, "  WG session active, falling back to DERP for %s", p->hostname);
                        }
                    }
                    if (!session_up) {
                        /* No WireGuard session behind this path, nothing to
                         * fall back: this is the once-a-minute re-probe of a
                         * session-less peer (see the heartbeat gate below). */
                        ESP_LOGD(TAG, "Direct path to %s (no WG session): re-probe after %u s",
                                 p->hostname, (unsigned)(ML_DISCO_TRUST_DURATION_MS / 1000));
                    }
                    /* One force-ping to try re-establishing direct path. */
                    if (!ml_at_socket_is_ready()) {
                        disco_send_ping_to_peer(ml, i, true);
                    }
                }
            }
        }

        if (!peer_allowed) continue;

        /* Phase 1.5g / 1.9h — DERP-only fallback with periodic retry.
         * For peers with no direct UDP path (hairpin NAT, VLAN isolation),
         * we have to actively fire the WG handshake over DERP — they will
         * never INITIATE against us first. The original 1.5g logic was
         * single-shot, so a peer whose first INIT was dropped stayed
         * forever in `WG peer ready (passive)`. Now we retry every 30 s
         * until wireguardif_peer_is_up() reports the session is up.
         * Skips peers with a direct PONG (those use the regular endpoint
         * upgrade path), and clears the retry flag in process_disco_pong()
         * when a direct PONG eventually wins. */
        /* (2026-05-30) Gate on the WireGuard DATA plane (up != ERR_OK), NOT
         * the DISCO control-plane has_direct_path latch. A peer whose DISCO
         * PONGs keep arriving (has_direct_path stays true, trust_until_ms
         * re-armed every <60 s) but whose encrypted WG handshake never
         * completes (lastrx=never, hs_attempts climbing) was previously
         * skipped here forever — that is the exit-node-after-roam/reboot
         * wedge that black-holed all AP-client internet (direct=1, derp_fb=0,
         * lastrx=never). A healthy direct peer has a valid keypair
         * (up == ERR_OK) so it never enters this block; the 2026-05-24
         * throughput case (keypair valid, DISCO pings starved) is likewise
         * untouched. The 30 s attempt cadence is uniform so PONGs that clear
         * derp_fallback_active can't make us re-fire faster than every 30 s. */
        if (p->wg_peer_index >= 0 && ml->wg_netif && p->online &&
            now - p->peer_added_ms > 30000) {
            struct netif *netif = (struct netif *)ml->wg_netif;
            err_t up = wg_tcpip_peer_is_up(netif, (u8_t)p->wg_peer_index,
                                                NULL, NULL);
            bool first_attempt = !p->derp_fallback_active;
            bool attempt_due = (p->last_derp_attempt_ms == 0) ||
                               (now - p->last_derp_attempt_ms > 30000);
            if (up != ERR_OK && attempt_due) {
                wg_tcpip_connect_derp(netif, (u8_t)p->wg_peer_index);
                p->derp_fallback_active = true;
                p->last_derp_attempt_ms = now;
                ESP_LOGW(TAG, "DERP handshake %s -> %s (no WG session in %llus)",
                         first_attempt ? "init" : "retry",
                         p->hostname,
                         (unsigned long long)((now - p->peer_added_ms) / 1000));
            }
        }

        /* Probe for direct path upgrade (every UPGRADE_INTERVAL when on DERP).
         * Skip on cellular: direct paths impossible through carrier-grade NAT.
         * Throttled to DISCO_PROBES_PER_TICK to spread load and reduce jitter. */
        /* ... and not toward a peer the netmap marks offline: nobody answers,
         * each probe still costs an X25519 plus a DERP send, and on a
         * 13-peer router with 8 of them offline that alone kept every
         * 1 s tick above the 30 ms SLOW mark. p->online is the netmap
         * Node.Online tri-state (unknown => true), so this only skips peers
         * the control plane has explicitly reported offline; the next
         * PeersChanged delta that flips them back re-enables probing. */
        if (!ml_at_socket_is_ready() && !p->has_direct_path && p->online &&
            now - p->last_upgrade_ms > ML_DISCO_UPGRADE_INTERVAL_MS) {
            if (upgrade_probes_sent < DISCO_PROBES_PER_TICK) {
                disco_send_ping_to_peer(ml, i, false);
                p->last_upgrade_ms = now;
                upgrade_probes_sent++;
            }
        }

        /* Heartbeat on active direct paths (every HEARTBEAT interval).
         * MUST use force=true because HEARTBEAT_MS (3s) < PING_INTERVAL_MS (5s),
         * so the rate limiter would always block heartbeat pings.
         * Heartbeats are NEVER throttled — they're time-critical for trust_until_ms.
         *
         * Only behind a WireGuard session, though. The reference client
         * heartbeats a peer only while it has traffic for it
         * (sessionActiveTimeout) and sends an idle one nothing; here the
         * heartbeat protects the single data-plane endpoint of a live session,
         * so it runs for as long as the session does, but a peer that never
         * completed a handshake gets no heartbeat at all -- its address is
         * refreshed once a minute by the trust-expiry re-probe above. Before
         * this gate every session-less peer was pinged every 3 s for ever
         * (esphome-tailscale#46, direction 3). */
        if (p->has_direct_path &&
            now - p->last_ping_sent_ms > ml->t_disco_heartbeat_ms) {
            bool session_up = false;
            if (ml->wg_netif && p->wg_peer_index >= 0) {
                session_up = (wg_tcpip_peer_is_up((struct netif *)ml->wg_netif,
                                                     (u8_t)p->wg_peer_index, NULL, NULL) == ERR_OK);
            }
            if (session_up) {
                disco_send_ping_to_peer(ml, i, true);
            }
        }
    }

    /* Advance rotating start index for next call */
    disco_probe_start_idx = (start + DISCO_PROBES_PER_TICK) % (ml->peer_count > 0 ? ml->peer_count : 1);

    /* Expire old pending probes.
     * MUST refresh 'now' because disco_send_ping_to_peer() above may have
     * registered probes with sent_ms NEWER than our stale 'now' from the top
     * of this function. Without refresh, now - sent_ms underflows to ~UINT64_MAX
     * which is always > PING_TIMEOUT_MS, causing immediate false expiry. */
    now = ml_get_time_ms();
    for (int i = 0; i < MAX_PENDING_PROBES; i++) {
        if (pending_probes[i].active &&
            now - pending_probes[i].sent_ms > ML_DISCO_PING_TIMEOUT_MS) {
            pending_probes[i].active = false;
        }
    }
}

/* ============================================================================
 * Throughput-collapse diagnostics — periodic state snapshot
 *
 * Logged every 10 s while the wg_mgr loop runs. Captures the full per-peer
 * WG session state plus the DISCO probe-pool depth so we can correlate the
 * 2-minute throughput collapse against rekey events, keypair destruction,
 * endpoint drift, and probe leakage.
 *
 * Output format is a single ESP_LOGW line per peer (greppable with [WG_SNAP])
 * and one summary line ([WG_SNAP_SUM]). Keep field order stable across
 * commits — the operator analyses logs by column position.
 * ========================================================================== */
static void dump_wg_state_snapshot(microlink_t *ml) {
    if (!ml || !ml->wg_netif) return;
    struct netif *netif = (struct netif *)ml->wg_netif;
    struct wireguard_device *dev = (struct wireguard_device *)netif->state;
    if (!dev) return;

    uint64_t now_ms = ml_get_time_ms();
    uint32_t now_wg = wireguard_sys_now();

    int active_probes = 0;
    uint64_t oldest_probe_age_ms = 0;
    for (int i = 0; i < MAX_PENDING_PROBES; i++) {
        if (!pending_probes[i].active) continue;
        active_probes++;
        uint64_t age = now_ms - pending_probes[i].sent_ms;
        if (age > oldest_probe_age_ms) oldest_probe_age_ms = age;
    }

    int linkup_peers = 0;
    for (int i = 0; i < ml->peer_count; i++) {
        ml_peer_t *p = &ml->peers[i];
        if (!p->active) continue;
        int wgi = p->wg_peer_index;
        if (wgi < 0 || wgi >= WIREGUARD_MAX_PEERS) continue;
        struct wireguard_peer *wp = &dev->peers[wgi];

        /* Saturate wrap-around: WG-side timestamps can be updated in the
         * gap between our now_wg sample and the per-peer read, producing
         * a subtraction that wraps to 4294967xxx ms. Anything > INT32_MAX
         * is really "just happened". */
        #define SAT_AGE(ts) ((ts) ? \
            (((uint32_t)(now_wg - (ts)) > 0x7FFFFFFFu) ? 0 : (uint32_t)(now_wg - (ts))) \
            : 0xFFFFFFFF)
        uint32_t last_rx_age = SAT_AGE(wp->last_rx);
        uint32_t last_tx_age = SAT_AGE(wp->last_tx);
        uint32_t last_init_age = SAT_AGE(wp->last_initiation_tx);
        uint32_t curr_age = wp->curr_keypair.valid ? SAT_AGE(wp->curr_keypair.keypair_millis) : 0xFFFFFFFF;
        uint32_t prev_age = wp->prev_keypair.valid ? SAT_AGE(wp->prev_keypair.keypair_millis) : 0xFFFFFFFF;
        #undef SAT_AGE

        if (wp->curr_keypair.valid || wp->prev_keypair.valid) linkup_peers++;

        uint32_t ep_ip_u32 = ip_addr_isany(&wp->ip) ? 0 : ip4_addr_get_u32(ip_2_ip4(&wp->ip));
        uint64_t last_pong_age = p->last_pong_recv_ms ? (now_ms - p->last_pong_recv_ms) : 0;

        /* local patch (T5): every 10 s per peer, so DEBUG, not WARN. */
        ESP_LOGD(TAG,
            "[WG_SNAP] %s wgi=%d ep=%u.%u.%u.%u:%u "
            "curr=%c(age=%lums cnt=%lu) prev=%c(age=%lums) "
            "lastrx=%lums lasttx=%lums lastinit=%lums "
            "send_hs=%d hs_attempts=%u "
            "direct=%d derp_fb=%d pong_age=%llums",
            p->hostname, wgi,
            (unsigned)((ep_ip_u32 >> 0) & 0xFF), (unsigned)((ep_ip_u32 >> 8) & 0xFF),
            (unsigned)((ep_ip_u32 >> 16) & 0xFF), (unsigned)((ep_ip_u32 >> 24) & 0xFF),
            (unsigned)wp->port,
            wp->curr_keypair.valid ? 'Y' : 'N', (unsigned long)curr_age,
            (unsigned long)wp->curr_keypair.sending_counter,
            wp->prev_keypair.valid ? 'Y' : 'N', (unsigned long)prev_age,
            (unsigned long)last_rx_age, (unsigned long)last_tx_age,
            (unsigned long)last_init_age,
            (int)wp->send_handshake, (unsigned)wp->handshake_attempts,
            (int)p->has_direct_path, (int)p->derp_fallback_active,
            (unsigned long long)last_pong_age);
    }

    ESP_LOGD(TAG,   /* local patch (T5): periodic, DEBUG */
        "[WG_SNAP_SUM] peers=%d linkup=%d active_probes=%d oldest_probe_age=%llums "
        "heap_internal_free=%u",
        ml->peer_count, linkup_peers, active_probes,
        (unsigned long long)oldest_probe_age_ms,
        (unsigned)esp_get_free_internal_heap_size());
}

/* ============================================================================
 * WG Manager Task
 * ========================================================================== */

void ml_wg_mgr_task(void *arg) {
    microlink_t *ml = (microlink_t *)arg;
    ESP_LOGI(TAG, "WG Manager task started (Core %d)", xPortGetCoreID());

    /* Initialize probe tracking */
    memset(pending_probes, 0, sizeof(pending_probes));

    /* Load cached peers from NVS for fast boot */
    int cached = ml_peer_nvs_load_all(ml->peers, ML_MAX_PEERS);
    if (cached > 0) {
        ml->peer_count = cached;
        ESP_LOGI(TAG, "Pre-loaded %d cached peers from NVS", cached);
    }

    /* Wait for registration OR shutdown before proceeding */
    EventBits_t wait_bits = xEventGroupWaitBits(ml->events,
                         ML_EVT_COORD_REGISTERED | ML_EVT_SHUTDOWN_REQUEST,
                         pdFALSE, pdFALSE, portMAX_DELAY);

    if (wait_bits & ML_EVT_SHUTDOWN_REQUEST) {
        ESP_LOGI(TAG, "Shutdown requested before registration, exiting");
        ml_task_exiting(ml);
        vTaskDelete(NULL);
        return;  /* Not reached */
    }

    ESP_LOGI(TAG, "Coord registered, initializing WireGuard...");

    /* Initialize WireGuard interface (magicsock mode) */
    if (wg_init_interface(ml) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init WireGuard, continuing without tunneling");
    } else {
        /* Update VPN IP if coord already set it */
        wg_update_vpn_ip(ml);

        /* Reconcile peers that entered ml->peers[] before the WG interface
         * existed — the NVS pre-load above lands cache entries with
         * active=true but wg_peer_index == -1. Without this pass they stay
         * DISCO-visible yet WireGuard-dead (ping pongs, every TCP times
         * out) until a full netmap happens to re-deliver them. */
        int reconciled = 0;
        for (int i = 0; i < ml->peer_count; i++) {
            ml_peer_t *rp = &ml->peers[i];
            if (rp->active && rp->wg_peer_index < 0 && rp->vpn_ip != 0) {
                wg_register_peer(ml, rp);
                if (rp->wg_peer_index >= 0) reconciled++;
            }
        }
        if (reconciled > 0) {
            ESP_LOGI(TAG, "Reconciled %d cached peer(s) into WireGuard", reconciled);
        }

        xEventGroupSetBits(ml->events, ML_EVT_WG_READY);
    }

    ESP_LOGI(TAG, "Accepting peer updates");

    uint64_t last_disco_probe_ms = 0;
    uint64_t last_wg_periodic_ms = 0;
    uint64_t last_snapshot_ms = 0;
    bool derp_was_connected = false;
    bool stun_cmm_sent = false;  /* One-shot: send CMMs after first STUN result */

    /* Per-iteration work budget (#46). This task runs at priority 7 on the
     * same core as the host application's main loop (ESPHome loopTask is
     * priority 1 on core 1). The queue drains below used to run until the
     * queues were empty and only then sleep 10 ms; under a sustained DISCO
     * exchange (a peer that keeps probing because its WireGuard session never
     * completes) packets arrived faster than one X25519 decrypt + reply, the
     * drains never ended, and the priority-1 loop got no CPU for >5 s --
     * the task watchdog then aborted the whole device. Now each drain is
     * bounded by a burst count and a time window and the iteration ALWAYS
     * reaches the 10 ms sleep, so lower-priority tasks are guaranteed a
     * share of the core no matter how hard a peer pushes. The WireGuard
     * drains get their OWN windows, never charged for the DISCO work: the
     * data plane must not lose frames because discovery was busy. Excess
     * packets wait in the queue for the next iteration (DISCO is lossy by
     * design; the queues are bounded and net_io drops on overflow). */
    #define WG_MGR_DISCO_BUDGET_MS  40   /* DISCO drain: burst + time, whichever first */
    #define WG_MGR_DISCO_BURST      8
    #define WG_MGR_WG_BUDGET_MS     30   /* each WG drain: its OWN budget, never charged for DISCO */
    #define WG_MGR_WG_BURST         64
    uint32_t disco_rx_10s = 0;          /* DISCO packets processed, per 10 s summary */
    uint32_t budget_hits_10s = 0;       /* iterations that hit the DISCO burst/time budget with work left */
    uint64_t budget_start_ms = 0;
    #define WG_MGR_BUDGET_LEFT(ms) ((ml_get_time_ms() - budget_start_ms) < (ms))

    while (!(xEventGroupGetBits(ml->events) & ML_EVT_SHUTDOWN_REQUEST)) {
        budget_start_ms = ml_get_time_ms();   /* DISCO budget window */

        /* Process peer updates from coord task */
        process_peer_updates(ml);

        /* Track DERP connection state for DISCO.
         * Note: We DON'T re-initiate WG handshakes on DERP connect because
         * Tailscale peers use lazy config and would drop our initiations.
         * WG sessions are established on-demand when peers initiate to us. */
        {
            EventBits_t bits = xEventGroupGetBits(ml->events);
            bool derp_connected_now = (bits & ML_EVT_DERP_CONNECTED) != 0;
            if (derp_connected_now && !derp_was_connected) {
                ESP_LOGI(TAG, "DERP connected, %d peers ready for incoming handshakes",
                         ml->peer_count);
            }
            derp_was_connected = derp_connected_now;
        }

        /* After STUN completes, broadcast CallMeMaybe to all peers.
         * Peers need to know our public endpoint (from STUN) to send direct
         * probes. Without this, our initial CMMs during peer-add have 0
         * endpoints because STUN hasn't finished yet. */
        if (!stun_cmm_sent && !ml_at_socket_is_ready() &&
            ml->stun_public_ip != 0 && ml->peer_count > 0) {
            stun_cmm_sent = true;
            int cmm_count = 0;
            for (int i = 0; i < ml->peer_count; i++) {
                if (!ml->peers[i].active) continue;
                if (ml->peers[i].has_direct_path) continue;
                disco_send_call_me_maybe(ml, i);
                cmm_count++;
            }
            ESP_LOGI(TAG, "STUN complete — sent CallMeMaybe to %d peers", cmm_count);
        }

        /* Process DISCO packets */
#ifdef CONFIG_ML_ZERO_COPY_WG
        /* Zero-copy mode: drain SPSC ring buffer (PCB callback → wg_mgr) */
        {
            uint8_t tail = __atomic_load_n(&ml->zc.rx_tail, __ATOMIC_RELAXED);
            uint8_t head = __atomic_load_n(&ml->zc.rx_head, __ATOMIC_ACQUIRE);
            int zc_n = 0;
            while (tail != head && zc_n++ < WG_MGR_DISCO_BURST && WG_MGR_BUDGET_LEFT(WG_MGR_DISCO_BUDGET_MS)) {
                ml_zc_disco_entry_t *entry = &ml->zc.rx_ring[tail];
                ml_rx_packet_t disco_pkt = {
                    .data = entry->data,
                    .len = entry->len,
                    .src_ip = ntohl(entry->src_ip_nbo),
                    .src_port = entry->src_port,
                    .via_derp = false,
                };
                process_disco_packet(ml, &disco_pkt);
                disco_rx_10s++;
                /* Don't free — data is in the ring buffer, not heap-allocated */
                tail = (tail + 1) % ML_ZC_DISCO_RING_SIZE;
                head = __atomic_load_n(&ml->zc.rx_head, __ATOMIC_ACQUIRE);
            }
            __atomic_store_n(&ml->zc.rx_tail, tail, __ATOMIC_RELEASE);
        }
#endif
        /* Queue-based path: DISCO from DERP relay + fallback when zero-copy disabled */
        ml_rx_packet_t disco_pkt;
        for (int n = 0; n < WG_MGR_DISCO_BURST && WG_MGR_BUDGET_LEFT(WG_MGR_DISCO_BUDGET_MS) &&
                        xQueueReceive(ml->disco_rx_queue, &disco_pkt, 0) == pdTRUE; n++) {
            process_disco_packet(ml, &disco_pkt);
            free(disco_pkt.data);
            disco_rx_10s++;
        }
        if (uxQueueMessagesWaiting(ml->disco_rx_queue) > 0) budget_hits_10s++;

        /* Process WireGuard packets */
        ml_rx_packet_t wg_pkt;
        budget_start_ms = ml_get_time_ms();   /* WG data plane: fresh window, not charged for DISCO */
        for (int n = 0; n < WG_MGR_WG_BURST && WG_MGR_BUDGET_LEFT(WG_MGR_WG_BUDGET_MS) &&
                        xQueueReceive(ml->wg_rx_queue, &wg_pkt, 0) == pdTRUE; n++) {
            process_wg_packet(ml, &wg_pkt);
        }

        /* Run WireGuard periodic processing (handshakes, keepalives, rekeys)
         * on the TCPIP thread, synchronously; this task only sets the pace.
         * It used to run here to keep X25519 off the TCPIP thread, but that
         * made keypair rotation and keepalive sends race TX and used the raw
         * API from the wrong thread (see the ownership note at the top). The
         * one-initiation-per-tick throttle inside wireguardif_periodic()
         * bounds the pause at about one handshake per 400 ms. The SLOW log
         * below now measures time the TCPIP thread was held, which is what
         * matters for the rest of the board. */
        uint64_t now = ml_get_time_ms();
        if (ml->wg_netif && now - last_wg_periodic_ms >= 400) {
            uint64_t t0 = now;
            wg_tcpip_periodic((struct netif *)ml->wg_netif);
            uint64_t dt = ml_get_time_ms() - t0;
            last_wg_periodic_ms = now;
            /* Throughput-collapse diag: only log when actually slow (>30ms),
             * routine fast ticks are noise. */
            if (dt > 30) {
                ESP_LOGW(TAG, "wireguardif_periodic SLOW: %llu ms",
                         (unsigned long long)dt);
            }
        }

        /* Periodic DISCO probes (every 1s check) */
        now = ml_get_time_ms();
        if (now - last_disco_probe_ms > 1000) {
            uint64_t t0 = now;
            disco_periodic_probes(ml);
            uint64_t dt = ml_get_time_ms() - t0;
            last_disco_probe_ms = now;
            if (dt > 30) {
                ESP_LOGW(TAG, "disco_periodic_probes SLOW: %llu ms",
                         (unsigned long long)dt);
            }
        }

        /* Re-drain WG RX after the (sometimes 30-66ms) periodic + disco work
         * above. This single task owns both the wg_rx_queue consumer AND the
         * slow crypto/probe paths; without this second drain, download frames
         * pile up in wg_rx_queue and overflow (→ DERP-RX drops → TCP backoff →
         * the sustained rate falls well below the burst peak) while the task
         * was busy. 2026-05-27. Bounded like the first drain, with its own
         * window so the slow periodic work above cannot starve it (#46). */
        budget_start_ms = ml_get_time_ms();
        for (int n = 0; n < WG_MGR_WG_BURST && WG_MGR_BUDGET_LEFT(WG_MGR_WG_BUDGET_MS) &&
                        xQueueReceive(ml->wg_rx_queue, &wg_pkt, 0) == pdTRUE; n++) {
            process_wg_packet(ml, &wg_pkt);
        }

        /* Throughput-collapse diag: full state snapshot every 10 s. */
        if (now - last_snapshot_ms >= 10000) {
            /* Self-heal: keep the netif address in sync with the control
             * plane's VPN-IP assignment. wg_init_interface can run before
             * the (streamed) netmap delivers the real address — a netif
             * stuck on the temp 100.64.0.1 silently drops every inbound
             * packet addressed to the real tailnet IP. */
            if (ml->wg_netif && ml->vpn_ip != 0) {
                struct netif *sn = (struct netif *)ml->wg_netif;
                uint32_t cur_ip = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&sn->ip_addr)));
                if (cur_ip != ml->vpn_ip) {
                    wg_update_vpn_ip(ml);
                    ESP_LOGW(TAG, "WG netif address re-synced to control-plane VPN IP");
                }
            }
            dump_wg_state_snapshot(ml);
            /* One line per 10 s instead of 2-10 lines per packet: keeps a
             * DISCO storm visible (and attributable to the budget) at INFO
             * without the per-packet logging that helped starve the host
             * loop in the first place (#46). */
            if (disco_rx_10s > 0) {
                /* local patch (T5): every 10 s in normal use, so DEBUG. */
                ESP_LOGD(TAG, "DISCO: %lu packets in 10 s (%lu.%lu/s), %lu iterations budget-capped",
                         (unsigned long)disco_rx_10s, (unsigned long)(disco_rx_10s / 10),
                         (unsigned long)(disco_rx_10s % 10), (unsigned long)budget_hits_10s);
            }
            disco_rx_10s = 0;
            budget_hits_10s = 0;
            last_snapshot_ms = now;
        }

        /* Yield - 10ms loop rate for minimum packet processing latency.
         * Each wake is cheap: queue check + event bits check, no crypto.
         * This sleep is what hands the core to lower-priority tasks; the
         * budgets above guarantee it is reached every iteration (#46). */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    #undef WG_MGR_BUDGET_LEFT

    /* Shut the WireGuard interface down, in two synchronous TCPIP-thread
     * steps (see wg_netif_detach_cb / wg_device_free_cb): first unpublish
     * and remove the netif, then free the device once the mailbox has
     * drained whatever lwIP queued for it in between. Both calls block this
     * task until they have run, and neither can fail to be delivered, so
     * no callback can run after the free and nothing is leaked. The struct
     * wireguard_device behind netif->state (every peer's keypairs; ~14.7 KB
     * on the S3 build) used to leak on each stop/start cycle. */
    if (ml->wg_netif) {
        wg_netif_ctx_t dctx = { .ml = ml, .netif = (struct netif *)ml->wg_netif };
        wg_on_tcpip(wg_netif_detach_cb, &dctx);
        wg_on_tcpip(wg_device_free_cb, &dctx);
        free(dctx.netif);
    }

    ESP_LOGI(TAG, "WG Manager task exiting");
    ml_task_exiting(ml);
    vTaskDelete(NULL);
}
