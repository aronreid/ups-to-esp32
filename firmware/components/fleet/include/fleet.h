/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Fleet heartbeat: a few times a day the board tells the project's database
 * that it is alive and which firmware it runs, and the reply says which update
 * channel it follows. With the owner's opt-in it also sends anonymous stats
 * about the UPS and the board's health. See telemetry/supabase.sql for exactly
 * what is kept, and README "Fleet reporting" for what the owner is told.
 *
 * NOTHING HERE MAY GET IN THE WAY OF THE BOARD'S JOB. It runs in its own task
 * at the lowest application priority, never subscribes to the task watchdog,
 * skips a round rather than wait for memory or for the TLS gate, gives up on a
 * slow server within seconds, and backs off when the server is away. A board
 * that never reaches the server behaves exactly like one built without this.
 */
#ifndef UPSA_FLEET_H
#define UPSA_FLEET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool     configured;     /* built with an endpoint and a key            */
    bool     enabled;        /* owner allows the heartbeat (default on)     */
    bool     stats;          /* owner opted in to the extra stats (off)     */
    /* A dev or debug board -- one of the project's own test boards, as the
     * fleet server last said. Display only: it never turns sending on. A
     * board also marked as a bench board (bench) sends stats and device
     * diagnostics by itself; a production board never sends diagnostics. */
    bool     stats_auto;
    /* Set at the bench over the serial console ("bench-on"), never by the
     * network. A board sends stats and device diagnostics automatically only
     * when this AND the server's test tier both hold. */
    bool     bench;
    char     channel[12];    /* production, debug or dev, from the server   */
    uint32_t sent;           /* heartbeats answered this boot               */
    int64_t  last_ok_s;      /* uptime at the last answered one, -1 if none */
    char     last_error[48]; /* why the last attempt failed, "" if it didn't */
} fleet_status_t;

esp_err_t fleet_start(void);
void      fleet_get(fleet_status_t *out);
/* Persisted. Turning either on sends a heartbeat soon; turning stats off
 * sends one without them, which clears what the server kept. */
esp_err_t fleet_set(bool enabled, bool stats);
/* The local test-board mark. Persisted. */
esp_err_t fleet_set_bench(bool on);
/* Check in within seconds rather than at the next interval, if allowed. The
 * page's "check now" does, so a board has its current tier and target -- a
 * change there triggers another update check by itself. */
void      fleet_checkin_soon(void);

/* "Send my UPS info": the UPS's report descriptor, model and USB id, on the
 * owner's request, whether or not stats are ticked. It also checks in once,
 * because the server takes a descriptor only from a board it knows. Returns
 * at once; fleet_descriptor_result() says how it went: "" never asked,
 * "sending", "sent", or "failed: ...". */
void      fleet_send_descriptor(void);
void      fleet_descriptor_result(char *out, size_t n);

/* Separately, with the check-in on, a board whose UPS enumerated but gives no
 * readings for five minutes sends that descriptor once, unasked: a model the
 * parser cannot read is exactly the case the project cannot fix blind. */

/* The device diagnostics a test board sends (chip, build, memory, address,
 * crash count, update state), as a cJSON object the caller must delete. The
 * page's Debug card shows the same, plus what only makes sense locally. */
/* Which optional features are switched on, for the check-in: on or off only,
 * never a setting's value. One bit per feature, in the order of the keys in
 * fleet.c. `has` marks the features this build and board have at all (a board
 * without Tailscale, HTTPS, an expansion header or a screen leaves those out of the
 * check-in); `on` marks the ones switched on. */
enum {
    FLEET_F_LOGIN,          /* a login is set                              */
    FLEET_F_FIXED_IP,       /* a fixed IPv4 address, not DHCP              */
    FLEET_F_IP6,            /* IPv6 on                                     */
    FLEET_F_IP6_ROUTED,     /* answer IPv6 from other networks             */
    FLEET_F_SNMP,           /* SNMP agent                                  */
    FLEET_F_TRAPS,          /* SNMP traps                                  */
    FLEET_F_MQTT,           /* MQTT                                        */
    FLEET_F_MQTT_HA,        /* MQTT with Home Assistant discovery          */
    FLEET_F_OUT,            /* an expansion header pin set up as a switch  */
    FLEET_F_OUT_MQTT,       /* MQTT may operate those                      */
    FLEET_F_TAILSCALE,      /* Tailscale                                   */
    FLEET_F_HTTPS_ONLY,     /* Require HTTPS                               */
    FLEET_F_ROTATED,        /* screen turned 180 degrees                   */
    FLEET_F_RENAMED,        /* the board or the UPS has a name of its own  */
    FLEET_F_COUNT
};

typedef struct {
    uint16_t has;
    uint16_t on;
} fleet_features_t;

/* Who answers "which features are on": the application defines this (main.c),
 * and the fleet component itself knows none of these settings. Called on the
 * fleet task just before a check-in is built. The fleet component's own
 * definition is weak and reports nothing, so a build without one sends no
 * feature flags. Bound at link time: it costs no RAM. */
void      fleet_features(fleet_features_t *out);

struct cJSON;
struct cJSON *fleet_diag(void);

#endif /* UPSA_FLEET_H */
