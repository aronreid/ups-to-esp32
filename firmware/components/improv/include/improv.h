/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Improv Wi-Fi over the USB-C serial console: the browser installer (ESP Web
 * Tools) sets the board's Wi-Fi straight after installing, and shows the
 * board's address once it has joined. Physical access, like clear-login and
 * the BOOT gesture: whoever holds the cable may set the network.
 *
 * Both calls belong to the one task that reads the console (main.c,
 * local_cmd_task), which installed the UART driver for reading; nothing else
 * reads UART0. Replies go out with the console's stdout lock held, so a log
 * line never lands inside a reply.
 */
#ifndef UPSA_IMPROV_H
#define UPSA_IMPROV_H

#include <stdbool.h>
#include <stdint.h>

/* One byte read from the console. True when it belongs to an Improv frame,
 * so the console's line reader must not see it. */
bool improv_serial_byte(uint8_t c);

/* Every few tens of milliseconds from the same task: reports how a Wi-Fi
 * join it started is going. */
void improv_serial_poll(void);

#endif /* UPSA_IMPROV_H */
