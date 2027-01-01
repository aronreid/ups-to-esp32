/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef UPSA_UPS_HID_H
#define UPSA_UPS_HID_H

#include "ups_data.h"
#include "esp_err.h"

/* Start the USB host stack and the UPS polling task.
 *
 * Owns the whole device lifecycle: enumerate, fetch and parse the report
 * descriptor, then poll Feature reports on an interval. Survives the UPS being
 * unplugged, replugged or power-cycled mid-session without a reboot -- that is
 * a hard requirement, not a nicety (project requirement).
 */
esp_err_t ups_hid_start(void);

/* Copy the current snapshot. Thread-safe; takes an internal mutex.
 * Always populated: check .attached before trusting the readings. */
void ups_hid_get(ups_data_t *out);

/* Force a VBUS power-cycle and re-enumeration. Exposed so the web UI can offer
 * a "reset UPS link" button, and so the watchdog can call it automatically. */
esp_err_t ups_hid_recover(void);

/* Commands a UPS may support. Each maps onto one writable Feature usage, and
 * every one is refused with ESP_ERR_NOT_SUPPORTED unless the corresponding bit
 * is set in ups_data_t.caps -- discovered from the descriptor, not assumed. */
typedef enum {
    UPS_CMD_TEST_QUICK,     /* start a quick battery self-test      */
    UPS_CMD_TEST_DEEP,      /* start a deep (runtime calibration)   */
    UPS_CMD_TEST_ABORT,     /* stop a test in progress              */
    UPS_CMD_BEEPER_DISABLE, /* silence it permanently               */
    UPS_CMD_BEEPER_ENABLE,  /* allow it to sound again              */
    UPS_CMD_BEEPER_MUTE,    /* silence the current alarm only       */
    UPS_CMD_LOWBATT_LIMIT,  /* arg = percent, the LB threshold      */
    UPS_CMD_LOAD_OFF,       /* arg = seconds, then the outlets die  */
    UPS_CMD_BATTERY_DATE,   /* arg = HID packed date, see below     */
} ups_cmd_t;

/* Send a command. `arg` is used only by the two commands that take one.
 *
 * UPS_CMD_LOAD_OFF is not like the others: it cuts power to everything the UPS
 * is feeding, and on a finished board that includes this adaptor. There is no
 * matching "on" command on every UPS -- this APC has DelayBeforeShutdown and
 * no DelayBeforeStartup -- so the load stays dead until mains returns. Callers
 * are expected to have confirmed with a human first. */
esp_err_t ups_hid_command(ups_cmd_t cmd, int32_t arg);

/* How many self-test commands the UPS has accepted this boot, and whether it
 * has since been seen on battery, discharging or reporting a test in
 * progress. A page compares the count with the one it saw before its own
 * press, so an answer from before the command is not taken for this test. */
void ups_hid_test_seen(uint16_t *n, bool *seen);

/* The attached UPS's raw HID report descriptor, as the device returned it.
 *
 * This parser is meant to work across UPS makes, and the only way anyone finds
 * out where it does not is by looking at a descriptor it got wrong. Exposing
 * the bytes means a person with an unsupported UPS can send the exact input
 * this firmware saw, and tools/decode-hid.py reads the same file.
 *
 * Returns the length and a copy in `out`, for the caller to free(), or 0 with
 * `out` NULL when nothing is attached (or there is no memory for the copy).
 * With `out` NULL, only the length. */
size_t ups_hid_report_descriptor(uint8_t **out);

/* Stop all USB traffic to the UPS (true) until called again with false: no
 * interrupt pipe, no polls, no enumeration, no commands. Blocks until the
 * polling task has done it. Readings are kept, and go stale meanwhile.
 *
 * For a firmware update. v0.14.4 panicked in ESP-IDF's USB host driver
 * (hcd_dwc.c, assert(buffer_to_parse->urb != NULL), from the USB interrupt)
 * every time it began downloading v0.15 with a CyberPower EC850LCD attached,
 * so the board rebooted on the old image and never updated. The interrupt
 * pipe, new in v0.14.4, keeps a transfer permanently in flight; writing flash
 * stalls interrupts that are not in IRAM. ota.c calls this around the whole
 * download, and tools/test/test_ota_usb_quiet.py keeps it that way. */
esp_err_t ups_hid_quiet(bool quiet);

/* What this boot lets USB do after repeated crashes with a UPS attached
 * (usb_guard.h): 0 normal, 1 enumerated but not polled, 2 USB off. */
int ups_hid_guard_level(void);

/* A UPS on its RS-232 port through a USB-to-serial adapter: experimental, only
 * in a build with CONFIG_UPSA_SERIAL_EXPERIMENTAL. The owner's switch, off
 * until turned on, and what is in the UPS port, for the page. A change
 * reaches an adapter already plugged in at the next enumeration
 * (ups_hid_recover()). */
#define UPS_SER_NVS_NS  "upsser"
#define UPS_SER_NVS_ON  "on"
enum {                      /* index.html's serialSays() has the same list */
    UPS_SER_NONE = 0,       /* no serial adapter */
    UPS_SER_OFF,            /* one is plugged in; the switch is off */
    UPS_SER_SILENT,         /* open; no UPS has answered */
    UPS_SER_UNKNOWN,        /* something answered that is not a UPS we know */
    UPS_SER_ECHO,           /* our own question came back */
    UPS_SER_UPS,            /* a UPS has said who it is */
    UPS_SER_UNSUPPORTED,    /* a serial adapter with a chip we do not open */
    UPS_SER_FAILED,         /* the adapter does not take its settings, or stopped */
};
typedef struct { bool on; uint8_t state; const char *maker; } ups_hid_serial_t;
void ups_hid_serial_set(bool on);
void ups_hid_serial_get(ups_hid_serial_t *out);

/* True when the USB polling task has not been round its loop for a minute:
 * stuck inside ESP-IDF's USB host driver, where nothing in this firmware can
 * unblock it. The caller restarts the board. False before the task starts and
 * when USB is off. */
bool ups_hid_task_hung(void);

/* How the UPS link has been holding up this boot, for the debug page: whether
 * the UPS is read lightly and why (link_recovery.h), and what the automatic
 * recovery has had to do. */
typedef struct {
    int      light;             /* LIGHT_POLL_*: 0 no, 1 model, 2 learned */
    uint32_t went_quiet;        /* times it stopped answering after answering */
    uint32_t last_answered_s;   /* how long it answered before it last went quiet */
    uint32_t last_quiet_s;      /* uptime (s) when it last went quiet, 0 if it has not */
    uint32_t recoveries;        /* automatic recovery attempts */
    uint32_t port_cycles;       /* of them, host port power cycles */
    uint32_t port_cycles_held;  /* port cycles not done: a transfer was still out */
    uint32_t came_back;         /* recoveries followed by a good poll */
    uint32_t ipipe_errs;        /* interrupt endpoint transfers that failed */
    uint32_t ipipe_off;         /* times listening on it was given up */
    uint32_t usb_stray;         /* stray host channel interrupts ignored (USB stack) */
    uint32_t usb_restored;      /* transfer pointers lost under the USB driver and put back */
    uint32_t usb_multi_pkt;     /* interrupt reports that took more than one packet */
} ups_hid_link_t;
void ups_hid_link_get(ups_hid_link_t *out);

/* The UPS link log: the last few things that happened on the USB link this
 * boot, oldest first, for the Debug card (never the check-in). It exists to
 * see what a UPS that goes quiet is doing: whether control requests time
 * out or fail, whether its interrupt reports keep coming, and which step of
 * the recovery gets stuck. A repeat of the last event bumps `rep` instead of
 * taking a new slot. */
enum {
    UPS_LL_ATTACH = 1,      /* a: USB address */
    UPS_LL_GONE,            /* a: 1 if our own port power cycle took it off */
    UPS_LL_CTRL_FAIL,       /* first failed control request after a good one.
                             * a: 1 timed out (parked), 2 failed (b: status),
                             *    3 not sent: an earlier one still parked */
    UPS_LL_QUIET,           /* a: seconds it answered; b: seconds since its
                             * last interrupt report, -1 if none */
    UPS_LL_RECOVER,         /* a: attempt; b: seconds since the last
                             * interrupt report, -1 if none */
    UPS_LL_VBUS,            /* after the VBUS cycle. a: 1 if the UPS left */
    UPS_LL_CLOSE_FAIL,      /* could not close it. a: 1 interrupt transfer
                             * would not cancel, 2 control transfer parked,
                             * 3 a one-shot interrupt transfer parked, 4 the
                             * USB stack refused the close; b: seconds it
                             * has been parked */
    UPS_LL_PORT_HELD,       /* port cycle not done; a and b as CLOSE_FAIL */
    UPS_LL_PORT_CYCLE,      /* port powered off */
    UPS_LL_ENUM_FAIL,       /* enumeration failed */
    UPS_LL_BACK,            /* answering again. a: recovery attempts */
    UPS_LL_LATE,            /* a parked transfer came back. a: status;
                             * b: seconds it was parked */
    UPS_LL_ABORT,           /* a parked transfer given up on (GitHub #5).
                             * a: 0 the USB stack was asked to cancel it,
                             *    b: seconds it had been parked;
                             *    1 it came back cancelled, b: seconds the
                             *    cancel took;
                             *    2 a feature report cancelled twice in a
                             *    row is no longer read, b: its ID
                             *    (link_recovery.h) */
    UPS_LL_PORT_CONN,       /* the USB port saw a device connect (count
                             * since boot in a). Any USB setup failure
                             * follows as ENUM_STAGE; a UPS that never
                             * appears with neither logged never connected */
    UPS_LL_ENUM_STAGE,      /* USB setup (ESP-IDF's enumeration) failed.
                             * a: stage (usb_host_enum_stage_name());
                             * b: status | got << 8 | want << 20 (bytes,
                             *    12 bits each; status 255 = none) */
};
typedef struct {
    uint32_t t_s;           /* seconds since boot */
    uint8_t  code;          /* UPS_LL_* */
    uint8_t  rep;           /* times repeated, saturating */
    int16_t  a;
    int32_t  b;
} ups_link_event_t;
#define UPS_LINK_LOG_N 24
/* Copies up to `cap` events, oldest first; returns how many. */
size_t ups_hid_link_log(ups_link_event_t *out, size_t cap);

/* The control requests that timed out this boot, the last UPS_STUCK_N of
 * them, kept apart from the link log so the recovery events that follow a
 * stuck request cannot push it out. For a UPS that goes quiet (GitHub #5):
 * whether it is always the same report, after how many answered requests,
 * and whether it lands next to the UPS's own interrupt reports. Debug card
 * only, never the check-in. */
typedef struct {
    uint32_t t_s;               /* seconds since boot it was sent */
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;            /* for GET/SET_REPORT: report type << 8 | ID */
    uint16_t wIndex;
    uint16_t wLength;
    uint32_t answered;          /* control requests answered since the attach */
    int32_t  gap_ms;            /* since the previous control request was sent, -1 none */
    int32_t  ir_before_ms;      /* last interrupt report before it was sent, -1 none */
    int32_t  ir_after_ms;       /* first interrupt report after it was sent, -1 none yet */
    int32_t  back_s;            /* it came back this long after it was sent, -1 not yet */
    uint8_t  cancelled;         /* it came back because the board gave up on it;
                                 * 2: and that report is no longer read */
} ups_stuck_req_t;
#define UPS_STUCK_N 4
/* Copies up to `cap` entries, oldest first; returns how many. */
size_t ups_hid_stuck_log(ups_stuck_req_t *out, size_t cap);

/* NUT variables from NUT's per-vendor tables (ups_vartab.h), beyond the fixed
 * set in ups_data_t. Count includes ones not read yet; _get() returns false
 * for those. `name` points at flash and stays valid. */
size_t      ups_hid_var_count(void);
bool        ups_hid_var_get(size_t i, const char **name, char *value, size_t cap);
bool        ups_hid_var_find(const char *name, char *value, size_t cap);
const char *ups_hid_var_table(void);   /* which NUT subdriver's table, or "common" */

/* APC Modbus over USB (apc_modbus.h), as JSON for /api/modbus: the transport
 * found, counters, the last raw registers and the last few exchanges with
 * their reply frames in hex. Returns the length written, or 0 if it did not
 * fit in cap (a cut-off object is not JSON). */
size_t      ups_hid_modbus_json(char *buf, size_t cap);
/* 0: this UPS has no Modbus transport. 1: it has, but there is not much to
 * show yet. 2: a capture is worth sending (a minute of answers, or none). */
int         ups_hid_modbus_state(void);

/* NUT's own ups.status, ups.alarm and input.transfer.reason for this UPS, as
 * usbhid-ups builds them (ups_nutstatus.h). False when not in use: no status
 * row reporting the power state, or not read yet. `status` may be empty (no
 * power state at all), which NUT reports as data stale. */
bool ups_hid_nut_status(char *status, size_t scap, char *alarm, size_t acap,
                        const char **reason);

/* The NUT status tokens (ups_nutstatus.h NST() bits) behind ups_hid_nut_status(),
 * published with it. False when that is false. */
bool ups_hid_nut_bits(uint32_t *bits);

/* UPS_CMD_BATTERY_DATE takes the HID packed form: bits 0-4 day, 5-8 month,
 * 9-15 year since 1980. ESP_OK means the UPS ACKed the transfer, NOT that it
 * kept the value -- read battery_mfr_date back to find out. */
#define UPS_PACK_DATE(y, m, d) \
    ((int32_t)((((y) - 1980) & 0x7F) << 9 | ((m) & 0x0F) << 5 | ((d) & 0x1F)))

#endif /* UPSA_UPS_HID_H */
