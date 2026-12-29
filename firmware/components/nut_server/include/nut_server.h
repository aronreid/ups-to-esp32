/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * NUT (Network UPS Tools) server, TCP 3493.
 *
 * Implements the read-only subset of the NUT protocol that monitoring clients
 * actually use: Home Assistant's NUT integration, Synology, TrueNAS, unraid
 * and upsmon. See docs/firmware.md for the exact command list.
 */
#ifndef UPSA_NUT_SERVER_H
#define UPSA_NUT_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "ups_data.h"

#define NUT_DEFAULT_PORT 3493

/* Start the listener. Safe to call before Wi-Fi is up: the socket binds to
 * INADDR_ANY and simply accepts nothing until an interface exists. */
esp_err_t nut_server_start(uint16_t port);

/* Clients connected right now, and the name they must address. Both are shown
 * on the status page so the details a NAS needs can be read off the device
 * rather than guessed. */
int nut_server_clients(void);
const char *nut_server_ups_name(void);

/* Whether ups.realpower carries load x rating on a UPS that does not measure
 * watts. On unless turned off. The setter applies it at once and does not save:
 * the workers here run on a PSRAM stack where there is some, so this file makes
 * no flash calls. The caller keeps it in NVS (webui.c saves, main.c reads). */
#define NUT_NVS_NS     "nut"
#define NUT_NVS_EST_W  "est_w"      /* u8; on when missing */
bool nut_server_estimate_watts(void);
void nut_server_set_estimate_watts(bool on);

/* ups.status exactly as a NUT client would get it, and true; or false (and
 * "") when NUT would answer DATA-STALE. Lets SNMP agree with NUT about what
 * the UPS is doing, on the same rules, without a second copy of them. */
bool nut_server_ups_status(const ups_data_t *d, char *status, size_t cap);

#endif /* UPSA_NUT_SERVER_H */
