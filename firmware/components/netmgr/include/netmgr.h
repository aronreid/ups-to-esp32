/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Wi-Fi lifecycle and provisioning state.
 *
 * Two modes, chosen automatically:
 *   - Credentials in NVS  -> STA, connect, and reconnect forever on dropout.
 *   - No credentials, or  -> SoftAP "ups-esp32-XXXX" + captive portal, so
 *     BOOT pressed 5 times    setup happens in a browser with no app and no
 *                             serial console.
 *
 * Reconnection is not optional. Several existing ESP32 NUT servers never
 * recover from an AP reboot and need a physical reset; a device in a closet
 * behind a UPS must not have that failure mode (project requirement).
 */
#ifndef UPSA_NETMGR_H
#define UPSA_NETMGR_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

typedef enum {
    NETMGR_BOOTING,
    NETMGR_AP_PROVISIONING,  /* SoftAP up, waiting for setup */
    NETMGR_STA_CONNECTING,
    NETMGR_STA_CONNECTED,
    NETMGR_STA_RETRYING,     /* lost the AP, backing off and retrying */
} netmgr_state_t;

esp_err_t netmgr_start(void);
netmgr_state_t netmgr_state(void);
/* In setup because the stored network would not have this board for half an
 * hour, not because it has none (netmgr.c, "Rescue"). */
bool netmgr_rescue(void);

/* True if local_addr (network byte order, a connection's getsockname()) is
 * the setup/rescue SoftAP's own address. The AP is open, so NUT and /metrics
 * refuse anything that arrives on it. False when the AP is not running. */
bool netmgr_local_is_ap(uint32_t local_addr);

/* Called by the web UI setup form. Two behaviours:
 *
 *   From the setup AP: join the network WITHOUT restarting, while the AP stays
 *   up, so the page the person is looking at can tell them the address the
 *   router handed out -- or that the password was wrong -- before they leave.
 *   Credentials are stored only once an address arrives. Progress is read
 *   with netmgr_join_state(). Returns ESP_ERR_INVALID_STATE mid-attempt.
 *
 *   Already on a network: restart a beat later, so the HTTP reply gets out
 *   first, and try the new one with the old one still stored. It is stored
 *   once it gives an address (netmgr_try_state); if it does not within half a
 *   minute the board restarts onto the old one and says why
 *   (netmgr_try_error). ESP_ERR_INVALID_STATE while such a move is under way. */
/* A fixed IPv4 address, or DHCP. Strings, dotted quad; dns may be "" to use
 * the gateway. */
typedef struct {
    bool is_static;
    char ip[16], mask[16], gw[16], dns[16];
} netmgr_ipcfg_t;

/* ip may be NULL: DHCP. In setup it is stored only if the join succeeds AND
 * the gateway answers from the fixed address, so a typo is never saved. */
esp_err_t netmgr_provision(const char *ssid, const char *pass, const netmgr_ipcfg_t *ip);

/* Check a configuration; false with a reason a person can act on. */
bool netmgr_ipcfg_check(const netmgr_ipcfg_t *c, char *why, size_t why_len);
/* The stored configuration, and whether the fixed address failed this
 * session -- the gateway did not answer from it -- so DHCP is in use. */
void netmgr_ipcfg_get(netmgr_ipcfg_t *out, bool *fell_back);
/* Store it and restart onto it. The page is reached over the old address. */
esp_err_t netmgr_ipcfg_set(const netmgr_ipcfg_t *c, char *why, size_t why_len);
/* What the interface actually has now. */
void netmgr_ipcfg_current(netmgr_ipcfg_t *out);

typedef enum {
    NETMGR_JOIN_IDLE,
    NETMGR_JOIN_TRYING,
    NETMGR_JOIN_OK,       /* has an address; setup AP closes by restart soon */
    NETMGR_JOIN_FAILED,   /* see netmgr_join_error(); the form can retry */
} netmgr_join_t;

netmgr_join_t netmgr_join_state(void);
/* The address the network gave during a setup join, "" until it has one. */
const char *netmgr_join_ip(void);
/* Why the last setup join failed, in words for a person; "" if it has not. */
const char *netmgr_join_error(void);

/* A move from one network to another, this session. */
typedef enum {
    NETMGR_TRY_NONE,
    NETMGR_TRY_RUNNING,   /* on trial: the old network is still the stored one */
    NETMGR_TRY_OK,        /* it worked, and is stored */
    NETMGR_TRY_FAILED,    /* restarting onto the old network in a second */
} netmgr_try_t;
netmgr_try_t netmgr_try_state(void);
/* The move was asked for over the serial console: mark it right after
 * netmgr_provision(), read it after the restart. */
void netmgr_try_mark_serial(void);
bool netmgr_try_serial(void);
/* Back on the old network after a move that failed: the network it could not
 * join, and why. Both "" otherwise, and after the next restart. */
const char *netmgr_try_ssid(void);
const char *netmgr_try_error(void);

/* This board's own name: ups-esp32-XXXX, the last four hex digits of its
 * AP MAC. The setup AP, the mDNS name and the DHCP hostname all use it, so
 * two boards on one network never answer to the same name and the one on a
 * sticker is the one in the router's client list. */
const char *netmgr_hostname(void);

/* Names an owner can set (netmgr_name.c). Unset, the board is the default
 * ups-esp32-XXXX and the UPS is "ups". A board with a name of its own still
 * answers to <default>.local, so setups made before the rename keep working;
 * the setup AP keeps the default name, as printed on the board. */
const char *netmgr_default_hostname(void);
/* The NUT UPS name (ups@host) and the Prometheus ups label. */
const char *netmgr_ups_name(void);
/* The stored names, "" for each one left at its default. */
void netmgr_names_get(char *host, size_t host_cap, char *ups, size_t ups_cap);
/* Store both ("" or NULL = back to the default) and restart onto them. */
esp_err_t netmgr_names_set(const char *host, const char *ups, char *why, size_t why_len);
/* For netmgr.c / netmgr_eth.c only. */
void netmgr_names_load(const char *default_host, char *host_out, size_t cap);
void netmgr_names_mdns_alias(uint32_t ip4_addr);
/* Again with the last IPv4 address, when an IPv6 one arrives. */
void netmgr_names_mdns_alias_refresh(void);

/* The provisioning AP's name, or "" when not provisioning. The setup page
 * shows it so someone can tell which of two boards they are talking to. */
const char *netmgr_ap_ssid(void);

/* The network this device is on, or trying to join; "" before either. */
const char *netmgr_ssid(void);

/* Associated signal strength in dBm, or 0 when not associated. */
int netmgr_rssi(void);

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;
} netmgr_ap_t;

/* Visible networks, strongest first, duplicates collapsed. Blocks for a couple
 * of seconds. Returns how many were written, or -1. */
int netmgr_scan(netmgr_ap_t *out, int max);

/* Wipe stored credentials and reboot into SoftAP provisioning. */
esp_err_t netmgr_factory_reset(void);

/* Dotted-quad of the current address, or "0.0.0.0". For the status page. */
const char *netmgr_ip(void);

/* IPv6 (netmgr_ip6.c): "IPv4 only" (the default) or "IPv4 + IPv6", SLAAC
 * with DNS from router adverts or stateless DHCPv6. Read once at boot. */
bool netmgr_ip6_enabled(void);
/* Store the setting and restart onto it a beat later. */
esp_err_t netmgr_ip6_set(bool on);

typedef struct {
    char addr[46];
    const char *scope;          /* "link-local", "local" (ULA) or "global" */
} netmgr_ip6_addr_t;
/* The LAN interface's IPv6 addresses now; 0 with the setting off. */
int netmgr_ip6_addrs(netmgr_ip6_addr_t *out, int max);

/* May this client talk to the board? IPv4: yes. IPv6: only from this
 * network (netmgr_ip6.h has the rule). sa is a struct sockaddr *. */
bool netmgr_sockaddr_ok(const void *sa, unsigned len);
/* The same for a connected socket. False if it cannot say who is there. */
bool netmgr_fd_ok(int fd);

/* The same, but on this network only, whatever the routed switch says: for
 * what must never be done from elsewhere (creating the first login). */
bool netmgr_sockaddr_local(const void *sa, unsigned len);
bool netmgr_fd_local(int fd);

/* "Answer IPv6 from other networks" (GitHub #20), off by default. Takes
 * effect at once, and only while IPv6 is on and a login is set
 * (netmgr_ip6_routed_active); auth_init() registers the login check. */
bool netmgr_ip6_routed(void);
bool netmgr_ip6_routed_active(void);
esp_err_t netmgr_ip6_routed_set(bool on);
void netmgr_ip6_login_hook(bool (*has_login)(void));
/* A client's address as text, IPv4 shown plain even from a v4-mapped one. */
void netmgr_sockaddr_str(const void *sa, unsigned len, char *out, size_t cap);

#endif /* UPSA_NETMGR_H */
