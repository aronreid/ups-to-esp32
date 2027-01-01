/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ups_hid.h"
#include "hid_parser.h"
#include "usb_desc_check.h"
#include "safe_cast.h"
#include "tripplite_legacy.h"
#include "megatec.h"
#include "powerpanel.h"
#include "apc_smart.h"
#include "serial_adapter.h"
#include "apc_modbus.h"
#include "status_hold.h"
#include "link_recovery.h"
#include "ups_identity.h"
#include "test_guard.h"
#include "report_io.h"
#include "usb_guard.h"
#include "enum_fail_upload.h"
#include "ups_task_link.h"
#include "ups_vartab.h"
#include "ups_vars.h"
#include "ups_nutstatus.h"
#include "board.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "usb/usb_host.h"
#include "usb/usb_helpers.h"
#include "mbedtls/sha256.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ups_hid";

/* See usb_guard.h. RTC_NOINIT: survives the panic restart it exists to count. */
static RTC_NOINIT_ATTR usb_guard_state_t s_guard;
static usb_guard_level_t s_guard_level;
static int64_t s_live_until_us;

#define POLL_INTERVAL_MS      2000
#define FAILURES_BEFORE_RESET 5     /* ~10s of silence before a VBUS cycle */
/* After restoring VBUS, how long to wait for a bus-powered UPS to report that
 * it went away. A self-powered one never does; see do_recover(). */
#define VBUS_GONE_WAIT_MS     1500

/* How long to hold the last known status through an all-zero reading before
 * giving up and forcing a VBUS recovery. A CyberPower EC850LCD reported no
 * status bits for ~2 minutes after a test; this
 * is comfortably longer than that observed glitch, short enough that a UPS
 * genuinely gone quiet still gets recovered well inside a shutdown script's
 * patience. */
#define STATUS_HOLD_US (5LL * 60 * 1000000)
_Static_assert(STATUS_HOLD_UNKNOWN == (uint32_t)UPS_STATUS_UNKNOWN,
               "status_hold.h's stand-in for UPS_STATUS_UNKNOWN drifted");

/* Recovery backoff. A UPS that is simply unplugged must not have its VBUS
 * cycled every ten seconds forever, but one that may yet come back must not be
 * abandoned either. Start at 10s and double to a 5 minute ceiling, reset on the
 * first good poll. */
#define RECOVERY_BACKOFF_MIN_US (10LL * 1000 * 1000)
#define RECOVERY_BACKOFF_MAX_US (300LL * 1000 * 1000)

static ups_data_t       s_data;
/* The attached UPS's parsed descriptor, holding only the fields it has
 * (map_parse()); NULL when none is parsed. Owned by ups_task: allocated,
 * freed and read nowhere else, so it needs no lock (do_recover_body()). */
static hid_report_map_t *s_map;
static SemaphoreHandle_t s_lock;

/* Kept outside ups_data_t because ups_hid_recover() resets that wholesale. */
static int64_t s_next_recovery_us;
static int64_t s_recovery_backoff_us = RECOVERY_BACKOFF_MIN_US;
/* Automatic recoveries since the UPS last answered: link_recovery.h. */
static uint32_t s_recover_attempt;
/* The DEV_GONE being torn down was caused by our own VBUS cycle (A-B7). */
static bool     s_gone_by_vbus;

/* Light polling, link_recovery.h. Chosen at each enumeration; the learned
 * USB ID is kept until restart, through unplugs and recoveries. ups_task
 * only. */
static int      s_light;                    /* LIGHT_POLL_* */
static uint32_t s_light_tick;
static bool     s_learned;
static uint16_t s_learned_vid, s_learned_pid;
/* When the UPS began answering this time (its first good poll since attach
 * or recovery), 0 while it is not answering. */
static int64_t  s_answering_since_us;
/* How many planned reports carry a status flag (build_poll_plan()). */
static size_t   s_poll_status_n;

/* The host port power cycle (link_recovery.h). ups_task powers the port off
 * and tears the UPS down as for an unplug; usb_lib_task powers it on again,
 * because the hub driver's own port recovery runs in that task and a power-on
 * from another task could land in the middle of it. */
#define PORT_OFF_MS          1000
#define PORT_GONE_WAIT_MS    2000
/* How long port_cycle_start() waits for a parked control transfer to come
 * back before it leaves the port on. */
#define PORT_CYCLE_RECLAIM_MS 2000
#define PORT_ON_GIVE_UP_US   (15LL * 1000 * 1000)
static volatile bool    s_port_off;         /* powered off by us, not yet on */
static volatile bool    s_port_on_ready;    /* the UPS is closed: power on at s_port_on_at_us */
static volatile int64_t s_port_on_at_us, s_port_off_since_us;
/* Since when ups_task has waited for the UPS to enumerate again after our
 * own port power cycle, 0 when it is not waiting (link_recovery.h). */
static int64_t s_port_cycle_wait_us;

/* What the debug page shows: ups_hid_link_get(). Under s_lock. */
static ups_hid_link_t s_link;

/* The UPS link log (ups_hid.h). Written from ups_task, sometimes inside
 * s_lock, read by the web server: its own spinlock, never s_lock. */
static ups_link_event_t s_linklog[UPS_LINK_LOG_N];
static uint32_t         s_linklog_n;            /* events written, ever */
static portMUX_TYPE     s_linklog_mux = portMUX_INITIALIZER_UNLOCKED;

static void linklog(uint8_t code, int32_t a, int32_t b)
{
    uint32_t t = (uint32_t)(esp_timer_get_time() / 1000000);
    if (a > INT16_MAX) a = INT16_MAX;
    if (a < INT16_MIN) a = INT16_MIN;
    portENTER_CRITICAL(&s_linklog_mux);
    ups_link_event_t *last = s_linklog_n ? &s_linklog[(s_linklog_n - 1) % UPS_LINK_LOG_N] : NULL;
    if (last && last->code == code && last->a == a) {
        if (last->rep < UINT8_MAX) last->rep++;
        last->b = b;
    } else {
        s_linklog[s_linklog_n % UPS_LINK_LOG_N] =
            (ups_link_event_t){ .t_s = t, .code = code, .a = (int16_t)a, .b = b };
        s_linklog_n++;
    }
    portEXIT_CRITICAL(&s_linklog_mux);
}

size_t ups_hid_link_log(ups_link_event_t *out, size_t cap)
{
    if (!out) return 0;
    portENTER_CRITICAL(&s_linklog_mux);
    uint32_t total = s_linklog_n;
    size_t n = total < UPS_LINK_LOG_N ? total : UPS_LINK_LOG_N;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) {
        out[i] = s_linklog[(total - n + i) % UPS_LINK_LOG_N];
    }
    portEXIT_CRITICAL(&s_linklog_mux);
    return n;
}

/* The stuck-request log (ups_hid.h). Written only from ups_task (ctrl_run,
 * ctrl_reclaim, and ipipe_cb, which that task's event pump runs), read by the
 * web server: under s_linklog_mux. */
static ups_stuck_req_t s_stuck[UPS_STUCK_N];
static uint32_t        s_stuck_n;               /* entries written, ever */
static uint32_t        s_ctrl_answered;         /* since the attach */
static int64_t         s_ctrl_prev_us;          /* last control request sent */
/* The least time from one control request's answer to the next request, 0
 * for none. CyberPower 0764:0501 units can refuse a request sent within
 * about 100 us of their previous answer, and after a run of refusals stop
 * answering until a USB reset: NUT's cps-hid.c sets 100 us for them
 * (usb_request_min_gap_us, NUT issue #3808). Set per attachment. */
static uint32_t        s_ctrl_gap_us;
static int64_t         s_ctrl_end_us;           /* last answer, 0 if none */
/* The least time from the UPS's last interrupt report to the next control
 * request, 0 for none (interrupt_gap_us(), link_recovery.h). Set per
 * attachment, once the model is known. */
static uint32_t        s_ipipe_gap_us;
static int64_t         s_stuck_sent_us;         /* the newest entry's send time */

static ups_stuck_req_t *stuck_newest(void)
{
    return s_stuck_n ? &s_stuck[(s_stuck_n - 1) % UPS_STUCK_N] : NULL;
}

size_t ups_hid_stuck_log(ups_stuck_req_t *out, size_t cap)
{
    if (!out) return 0;
    portENTER_CRITICAL(&s_linklog_mux);
    uint32_t total = s_stuck_n;
    size_t n = total < UPS_STUCK_N ? total : UPS_STUCK_N;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) out[i] = s_stuck[(total - n + i) % UPS_STUCK_N];
    portEXIT_CRITICAL(&s_linklog_mux);
    return n;
}

/* The first interrupt report since the newest stuck request was sent. */
static void stuck_note_report(int64_t now_us)
{
    portENTER_CRITICAL(&s_linklog_mux);
    ups_stuck_req_t *e = stuck_newest();
    if (e && e->ir_after_ms < 0 && e->back_s < 0) {
        e->ir_after_ms = (int32_t)((now_us - s_stuck_sent_us) / 1000);
    }
    portEXIT_CRITICAL(&s_linklog_mux);
}

/* For the log: when the control transfer now parked was parked, when the
 * interrupt pipe last brought a report, and whether a failure since the last
 * good control request has been logged yet. */
static int64_t s_ctrl_parked_us;
static int64_t s_ipipe_last_us;
static bool    s_ctrl_fail_logged;
static int32_t secs_since(int64_t us)
{
    return us ? (int32_t)((esp_timer_get_time() - us) / 1000000) : -1;
}

/* A failed enumeration is tried again, on its own backoff. NEW_DEV fires once
 * per attach, so a UPS that fumbled its first descriptor read (a slow one, or
 * one still waking after a VBUS recovery) used to sit at "not detected" until
 * someone replugged it: the empty-port logic below kept the recovery idle,
 * because with nothing open there was nothing failing. */
#define ENUM_RETRY_MIN_US (2LL * 1000 * 1000)
#define ENUM_RETRY_MAX_US (60LL * 1000 * 1000)
static bool    s_enum_retry;            /* try s_dev_addr again at s_enum_retry_at_us */
static int64_t s_enum_retry_at_us;
static int64_t s_enum_backoff_us = ENUM_RETRY_MIN_US;
/* Enumeration failed and the device could not be closed (a control transfer
 * still parked): it counts as failing polls, so do_recover() takes over. */
static bool    s_enum_stuck;
/* The failure will not change on a retry: the address has gone, or the
 * device is not HID at all. */
static bool    s_enum_final;

static void ups_data_reset(ups_data_t *d)
{
    memset(d, 0, sizeof(*d));
    d->battery_charge    = UPS_VALUE_ABSENT;
    d->battery_runtime   = UPS_VALUE_ABSENT;
    d->battery_voltage   = UPS_VALUE_ABSENT;
    d->input_voltage     = UPS_VALUE_ABSENT;
    d->input_frequency   = UPS_VALUE_ABSENT;
    d->output_voltage    = UPS_VALUE_ABSENT;
    d->ups_load          = UPS_VALUE_ABSENT;
    d->ups_realpower     = UPS_VALUE_ABSENT;
    d->ups_realpower_nom = UPS_VALUE_ABSENT;
    d->ups_apparentpower = UPS_VALUE_ABSENT;
    d->status            = UPS_STATUS_UNKNOWN;
    d->battery_mfr_date[0] = '\0';
}

/* Values are read with GET_REPORT(Feature) on each poll. Feature, not Input:
 * a UPS keeps the authoritative reading there, and an Input report of the same
 * usage only arrives when the device chooses to send one.
 *           esp_hid's host component is input-report oriented and will not do
 *           this for us -- issue the control transfers directly. */

/* ---- USB host plumbing ------------------------------------------------ */

#define USB_CLIENT_EVENT_TIMEOUT_MS 100
#define CTRL_TIMEOUT_MS             1000
/* GET_DESCRIPTOR(Report) alone may take longer. Some UPSes build the
 * descriptor before they answer: an Eaton 3S Gen2 (0463:ffff, 926 bytes)
 * took more than two seconds every time, so a 1 s wait gave up on it, the
 * attach failed and the same thing happened at every retry. NUT waits 5 s
 * (USB_TIMEOUT in usb-common.h) and Linux's usbhid at least as long. 15 s
 * covers a slow answer with room to spare and stays well inside the 30 s
 * loop budget and the 60 s hang backstop; it is read once per attach. */
#define REPORT_DESC_TIMEOUT_MS      15000
/* NUT allows 6144. 2048 turned away real units: an Eaton (2053 bytes) and a
 * Legrand Keor DK 3K (2149) among the NUT issue captures, and three more sit
 * within 500 bytes of it. tools/test/test_nut_descriptors.py fails if any
 * capture outgrows this. */
#define REPORT_DESC_MAX             4096

#define USB_CLASS_HID               0x03
#define HID_DESC_TYPE               0x21
#define HID_REPORT_DESC_TYPE        0x22
#define REQ_GET_DESCRIPTOR          0x06
#define REQ_GET_REPORT              0x01
#define REQ_SET_REPORT              0x09
#define REPORT_TYPE_OUTPUT          0x02
#define REPORT_TYPE_FEATURE         0x03

static usb_host_client_handle_t s_client;
static usb_device_handle_t      s_dev;
static uint8_t                  s_dev_addr;
static bool                     s_dev_pending;
static uint8_t                  s_hid_iface = 0xFF;
static uint16_t                 s_report_desc_len;
static SemaphoreHandle_t        s_ctrl_done;
/* Legacy Tripp Lite (09ae:0001): a vendor protocol instead of HID Power
 * Device, answered on the interrupt IN endpoint. See tripplite_legacy.h. */
static bool                     s_legacy;
/* A Megatec Q1 UPS (megatec.h): read over one of the transports below, never
 * the HID poll. Set only after a reply that parses as a Q1 line. */
static bool                     s_q1;
static mq_xport_t               s_q1_xport;
static mq_dialect_t             s_q1_dialect;
static int                      s_q1_hunnox_step;   /* 0 = preamble not yet sent */
static float                    s_q1_nom_batt = MQ_ABSENT;
static float                    s_q1_pack;          /* mq_charge_estimate()'s multiplier, 0 until chosen */
/* A USB-to-serial adapter (serial_adapter.h) where the UPS would be. s_ser: it is open
 * and set up. s_ser_ups: a UPS on its other end has said who it is. Until then
 * nothing is attached and nothing is failing: the UPS may be plugged into the
 * adapter at any time, so it is asked again every SER_ASK_EVERY polls. */
#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
static bool                     s_ser, s_ser_ups;
static void ser_clear(void) { s_ser = s_ser_ups = false; }
static bool                     s_ser_on;           /* the owner's switch */
/* For the page. Apart from ser_clear(): an adapter that is found but not
 * opened is a failed enumeration, and is still plugged in. */
static volatile uint8_t         s_ser_state;        /* UPS_SER_* */
static const char *volatile     s_ser_maker = "";
static void ser_left(void) { s_ser_state = UPS_SER_NONE; }
#else
enum { s_ser = 0, s_ser_ups = 0 };      /* compiled out */
static inline void ser_clear(void) { }
static inline void ser_left(void) { }
#endif
static uint8_t                  s_intr_ep;          /* 0 if the interface has none */
static uint16_t                 s_intr_mps;
static uint8_t                  s_intr_out_ep;      /* interrupt OUT, 0 if none */
/* APC Modbus over USB (apc_modbus.h): the descriptor carries the transport,
 * on these report IDs. The rest of its state is with NUT's variables. */
static bool                     s_mb;
static uint8_t                  s_mb_to, s_mb_from;
static bool mb_store_get(void);
static tl_config_t              s_tl;
/* EXT_RAM_BSS_ATTR: in PSRAM on a board that has it (it is a no-op without
 * CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY, so Rev A keeps them internal).
 * Safe for the ups_hid statics marked so: no ISR touches
 * them, no USB transfer reads or writes them directly (ctrl_in() and
 * intr_in() copy out of the transfer's own buffer), and they are not used
 * while the cache is off. */

/* The report descriptor, as the UPS returned it. As large as the largest one
 * read since start (most are 1 to 2 KB), in PSRAM where there is some, and
 * kept through replugs. ups_task writes it; others copy it under s_lock
 * (ups_hid_report_descriptor()). */
static uint8_t                 *s_report_desc;
static uint16_t                 s_report_desc_cap;

/* Worked out at enumeration; defined with the M1 polling code below. */
static void build_poll_plan(void);

/* The control table lives with the write path further down, but enumeration
 * and the poll plan both come first and need to see it. Kept in step with the
 * table by the static assert beside it. */
#define CTRL_COUNT 4
static const hid_field_t *s_ctrl_field[CTRL_COUNT];
static uint32_t discover_caps(void);

/* ManufacturerDate, Battery System 0x85. Neither a reading nor a control, so
 * it gets its own slot: read once per poll like everything else, but decoded
 * into text rather than a float. */
static const hid_field_t *s_date_field;

/* A command from another task, executed by the polling task. Declared here
 * because the poll loop and ups_hid_start are both above the definitions. */
typedef struct {
    ups_cmd_t cmd;
    int32_t   arg;
    /* Not a UPS command: a board-level VBUS power cycle, queued here so it
     * executes in ups_task like everything else that touches the report map. */
    bool      recover;
    /* Not a UPS command either: start (quiet_on) or end a quiet spell, see
     * ups_hid_quiet(). */
    bool      quiet;
    bool      quiet_on;
    /* Echoed in the answer (cmd_answer_t, ups_task_link.h), so a caller can
     * tell its own answer from a late one to a request that timed out. */
    uint32_t  seq;
    /* When the caller stops waiting for the answer (esp_timer, us). A UPS
     * command still queued then is answered ESP_ERR_TIMEOUT and NOT sent: a
     * load.off or a test the caller was told had timed out must not happen
     * anyway, later. Quiet and recover requests always run. */
    int64_t   deadline_us;
} cmd_req_t;
#define CMD_SEND_MARGIN_US (1000LL * 1000)
/* Up to CMD_Q_DEPTH requests queued, each answered; room for all of their
 * answers plus the one ups_task may be finishing, so ups_task, which never
 * waits to post, cannot drop an answer behind late ones nobody reads. */
#define CMD_Q_DEPTH    4
#define CMD_DONE_DEPTH (CMD_Q_DEPTH + 2)
static QueueHandle_t s_cmd_q;
static QueueHandle_t s_cmd_done;           /* cmd_answer_t */
static uint32_t      s_cmd_seq;            /* under s_call_lock */
/* call_task(): one request to ups_task at a time. ups_hid_quiet(): quiet
 * spells nest. */
static SemaphoreHandle_t s_call_lock, s_quiet_lock;
/* No USB traffic to the UPS: no interrupt pipe, no polls, no enumeration, no
 * commands. Set and cleared only in ups_task, by ups_hid_quiet(). */
static bool s_quiet;
/* The re-read of the UPS after a test command (see the command loop in
 * ups_task): not before s_test_recover_at_us, 0 if none is owed, and dropped
 * if it could not be done by s_test_recover_until_us. */
static int64_t s_test_recover_at_us, s_test_recover_until_us;
#define TEST_RECOVER_DELAY_US   (15LL * 1000 * 1000)
/* After any other command, so the power cycle neither follows it at once nor
 * swallows the next one. */
#define TEST_RECOVER_CMD_GAP_US (10LL * 1000 * 1000)
/* Longer than any deep test seen (40 minutes, APC RS 1000G). */
#define TEST_RECOVER_GIVE_UP_US (90LL * 60 * 1000 * 1000)
/* For the page (GitHub #26): how many test commands the UPS has accepted
 * this boot, and whether the UPS has been seen to act on the last one (on
 * battery, discharging or "in progress"). The board reads the UPS more often
 * than the page reads the board, and a short test fits between two page
 * polls. Written by ups_task only. */
static volatile uint16_t s_test_n;
static volatile bool     s_test_seen;
static esp_err_t execute_cmd(const cmd_req_t *r);
static esp_err_t do_recover_ex(bool port_cycle);
static inline esp_err_t do_recover(void) { return do_recover_ex(false); }
static void bind_vars(uint16_t vid, uint16_t pid, const char *mfr, const char *model);  /* NUT's tables */
static void mge_name(ups_data_t *d);        /* an Eaton/MGE's model, as NUT names it */
static uint16_t s_mge_type;                 /* and its series, for bind_vars() */
static void vars_clear(void);

static void ctrl_cb(usb_transfer_t *xfer)
{
    s_ctrl_end_us = esp_timer_get_time();      /* runs in ups_task, from handle_events */
    xSemaphoreGive((SemaphoreHandle_t)xfer->context);
}

/* A control transfer that timed out, still owned by the USB stack.
 *
 * THIS IS WHY BOARDS ON A CYBERPOWER CRASHED. ctrl_in and ctrl_out used to
 * free a transfer that had not completed in CTRL_TIMEOUT_MS -- while it was
 * still queued on the control pipe. The pipe's queue then pointed into freed
 * memory, the next allocation (a TLS handshake is the big one: an update
 * check) wrote over it, and when the stack next flushed the control pipe it
 * walked a corrupted list inside its critical section until the interrupt
 * watchdog reset the board. Recorded on a CyberPower EC850LCD, twice, v0.09:
 * hcd_pipe_command -> _pipe_cmd_flush -> _buffer_flush_all, from
 * usbh_process's handle_ep0_flush. An APC, which always answers in time,
 * never hit it.
 *
 * ESP-IDF has no public way to cancel a control transfer, and closing a
 * device with one in flight trips an assert. So a late one is PARKED: no new
 * control transfer is submitted until it completes -- when the UPS answers,
 * or the device goes away -- and only then is it freed. Only one control
 * transfer is ever in flight, so the shared completion semaphore stays
 * unambiguous. */
static usb_transfer_t *s_ctrl_parked;

/* A parked transfer this old is given up on (GitHub #5). Some UPSes (an APC
 * Back-UPS BX1600MI, for one) stop answering one control request for good
 * while their interrupt reports keep coming: parked for hours, the request
 * held EP0, so nothing else could be sent, the port could not be cycled and
 * the device could not be closed, and the UPS read as stale until it was
 * unplugged. A UPS that is only slow answers within a second or two, so this
 * is far beyond any late answer seen.
 *
 * usb_host_transfer_abort_control() is the project's patch to ESP-IDF's USB
 * stack (firmware/patches/usb-ep0-abort.patch): the stack halts EP0, hands
 * the transfer back through its callback with status CANCELED, and makes EP0
 * ready for a fresh SETUP, as it already does after an EP0 error. The
 * transfer is freed only once it has come back, as for any parked one.
 *
 * Three seconds parked (four after it was sent), so the cancel lands before
 * the polls missed meanwhile reach FAILURES_BEFORE_RESET and start the
 * recovery ladder. At 20 s it fired together with the second
 * recovery, so every cancel came with a port power cycle, and a UPS that
 * would simply have answered the next request was never given the chance.
 * Timeline with 2 s polls: sent at 0, parked at +1 s (that poll's next
 * request waits 2 s for it: miss 1 at +3 s), miss 2 at +5 s, where the third
 * poll asks for the cancel; back within about 3 s (the BX1600MI's rc3 log),
 * so reclaimed in that poll's wait or the next one's, by about +8 s. The
 * fifth miss, which starts the ladder, would come at about +11 s. A report
 * cancelled twice is then dropped (link_recovery.h). */
#define CTRL_ABORT_AFTER_US   (3LL * 1000 * 1000)
/* Asked to cancel, and not handed back in this long: the stack itself is
 * stuck (its halt waits for the channel without a limit), and the transfer
 * can never be freed or EP0 used again. Nothing short of a restart recovers
 * that, and staying up means a UPS that reads as stale until someone
 * notices. */
#define CTRL_ABORT_GIVE_UP_US (15LL * 1000 * 1000)
static int64_t s_ctrl_abort_us;             /* when the cancel was asked, 0 if not */
static volatile bool s_dev_gone;            /* defined with the client callback, below */

static void ctrl_abort_stale(void)
{
    int64_t now = esp_timer_get_time();
    if (s_ctrl_abort_us) {
        /* Not if it is back and only waiting to be collected: nobody
         * collects during a quiet spell, and that is not the stack stuck. */
        if (now - s_ctrl_abort_us > CTRL_ABORT_GIVE_UP_US && uxSemaphoreGetCount(s_ctrl_done) == 0) {
            ESP_LOGE(TAG, "a control transfer asked to cancel %llds ago has not come back: "
                          "the USB stack is stuck, restarting",
                     (long long)((now - s_ctrl_abort_us) / 1000000));
            /* Soon after boot it counts against this UPS like a hang
             * (usb_guard.h), or one that does this every time is a restart
             * a minute for ever. */
            usb_guard_note_hung(&s_guard, now);
            esp_restart();
        }
        return;
    }
    /* Gone: the stack flushes EP0 itself and the transfer comes back. */
    if (now - s_ctrl_parked_us < CTRL_ABORT_AFTER_US || !s_dev || s_dev_gone) return;
    /* Back already, only not collected yet (after a quiet spell, say):
     * nothing to cancel, and ctrl_reclaim() takes it next. */
    if (uxSemaphoreGetCount(s_ctrl_done) != 0) return;
    esp_err_t e = usb_host_transfer_abort_control(s_client, s_dev);
    ESP_LOGW(TAG, "control transfer parked %llds: asked the USB stack to cancel it (%s)",
             (long long)((now - s_ctrl_parked_us) / 1000000), esp_err_to_name(e));
    linklog(UPS_LL_ABORT, 0, secs_since(s_ctrl_parked_us));
    /* Whatever the answer, it is asked once. ESP_ERR_NOT_FOUND means the
     * stack has already finished with it and the callback is on its way; the
     * give-up above covers a transfer that then never arrives. */
    s_ctrl_abort_us = now;
}

/* Feature reports given up on twice in a row, no longer asked for
 * (link_recovery.h). Zeroed by build_poll_plan(), at every
 * enumeration. ups_task only. */
static report_drop_t s_drop;
static bool report_droppable(uint8_t rid);

/* A cancelled request came back: count it against its report, and drop the
 * report from what is read if this is its second time. True if dropped. */
static bool ctrl_cancel_noted(const usb_transfer_t *xfer)
{
    const usb_setup_packet_t *sp = (const usb_setup_packet_t *)xfer->data_buffer;
    int rid = ctrl_feature_rid(sp->bmRequestType, sp->bRequest, sp->wValue);
    if (rid < 0 || !report_droppable((uint8_t)rid)) return false;
    if (!report_drop_note_cancel(&s_drop, (uint8_t)rid)) return false;
    ESP_LOGW(TAG, "feature report 0x%02x has been given up on %d times in a row: "
                  "no longer reading it until the UPS is enumerated again",
             rid, CTRL_CANCELS_BEFORE_DROP);
    linklog(UPS_LL_ABORT, 2, rid);
    return true;
}

/* Reclaim the parked transfer if it has completed, waiting up to wait_ms.
 * True when nothing is parked any more. A transfer parked for
 * CTRL_ABORT_AFTER_US is cancelled first. */
static bool ctrl_reclaim(int wait_ms)
{
    if (!s_ctrl_parked) return true;
    ctrl_abort_stale();
    for (int waited = 0; ; waited += 10) {
        if (xSemaphoreTake(s_ctrl_done, 0) == pdTRUE) {
            /* Cancelled by us. The stack also hands a transfer back
             * CANCELED when it flushes EP0 for its own reasons (the UPS
             * left); that is a late completion, not a cancel of ours. */
            bool cancelled = s_ctrl_parked->status == USB_TRANSFER_STATUS_CANCELED &&
                             s_ctrl_abort_us != 0;
            bool dropped = false;
            if (cancelled) {
                ESP_LOGW(TAG, "cancelled control transfer came back; freed, EP0 free again");
                linklog(UPS_LL_ABORT, 1, secs_since(s_ctrl_abort_us));
                dropped = ctrl_cancel_noted(s_ctrl_parked);
            } else {
                ESP_LOGW(TAG, "late control transfer completed (status %d); freed",
                         s_ctrl_parked->status);
                linklog(UPS_LL_LATE, s_ctrl_parked->status, secs_since(s_ctrl_parked_us));
            }
            portENTER_CRITICAL(&s_linklog_mux);
            ups_stuck_req_t *e = stuck_newest();
            if (e && e->back_s < 0) {
                /* When it came back (ctrl_cb's stamp), not when it was
                 * collected: after a quiet spell or a recovery those differ
                 * by tens of seconds. */
                int64_t back_us = s_ctrl_end_us > s_stuck_sent_us ? s_ctrl_end_us
                                                                  : esp_timer_get_time();
                e->back_s = (int32_t)((back_us - s_stuck_sent_us) / 1000000);
                e->cancelled = dropped ? 2 : cancelled;
            }
            portEXIT_CRITICAL(&s_linklog_mux);
            if (!cancelled) s_ctrl_answered++;      /* late, but answered */
            usb_host_transfer_free(s_ctrl_parked);
            s_ctrl_parked = NULL;
            s_ctrl_abort_us = 0;
            return true;
        }
        if (waited >= wait_ms) return false;
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
}

/* A parked transfer that did not come back within one 2 s wait will not come
 * back within the next either. Each control transfer used to wait its own
 * 2 s, and one ups_task loop (16 poll reports, 8 status reports, 4 table
 * reads, Modbus) could add up to ~59 s, inside the 60 s that marks the task
 * as hung. After the first wait that fails, the rest of the loop's control
 * transfers fail at once; ups_task clears this at the top of every loop.
 *
 * A UPS that answers every transfer just late (each one parked, then
 * reclaimed by the next) never fails a wait, so the loop also has a budget:
 * past CTRL_LOOP_BUDGET_US of it, the rest of its transfers fail too. 28
 * reports at a slow-but-working 0.9 s each fit; with a VBUS recovery after
 * it, the loop stays well inside the 60 s. */
#define CTRL_LOOP_BUDGET_US (30LL * 1000 * 1000)
static bool    s_ctrl_failfast;
static int64_t s_loop_start_us;             /* ups_task's current loop began */

/* ctrl_in()/ctrl_out(): the control pipe free, or fail (see above). */
static bool ctrl_pipe_free(void)
{
    if (!s_ctrl_failfast && s_loop_start_us &&
        esp_timer_get_time() - s_loop_start_us > CTRL_LOOP_BUDGET_US) {
        ESP_LOGW(TAG, "USB reads this round have taken over %llds; the rest wait for the next",
                 (long long)(CTRL_LOOP_BUDGET_US / 1000000));
        s_ctrl_failfast = true;
    }
    if (s_ctrl_failfast) {
        /* Still take a transfer that has come back, but do not wait. */
        if (s_ctrl_parked) ctrl_reclaim(0);
        return false;
    }
    if (ctrl_reclaim(2000)) return true;
    s_ctrl_failfast = true;
    return false;
}

/* How long ctrl_run() waits. CTRL_TIMEOUT_MS except while report_desc_in()
 * reads the report descriptor. ups_task only. */
static int s_ctrl_wait_ms = CTRL_TIMEOUT_MS;

/* Submit a control transfer and wait for it. False on refusal or timeout; a
 * timed-out transfer is parked, never freed -- see s_ctrl_parked. */
static bool ctrl_run(usb_transfer_t *xfer)
{
    xSemaphoreTake(s_ctrl_done, 0);         /* nothing else is in flight */
    if (s_ctrl_gap_us && s_ctrl_end_us) {
        int64_t since = esp_timer_get_time() - s_ctrl_end_us;
        if (since >= 0 && since < (int64_t)s_ctrl_gap_us) esp_rom_delay_us((uint32_t)(s_ctrl_gap_us - since));
    }
    if (s_ipipe_gap_us && s_ipipe_last_us) {
        int64_t since = esp_timer_get_time() - s_ipipe_last_us;
        if (since >= 0 && since < (int64_t)s_ipipe_gap_us) esp_rom_delay_us((uint32_t)(s_ipipe_gap_us - since));
    }
    int64_t sent_us = esp_timer_get_time();
    int64_t prev_us = s_ctrl_prev_us;
    if (usb_host_transfer_submit_control(s_client, xfer) != ESP_OK) return false;
    s_ctrl_prev_us = sent_us;
    /* Transfer callbacks are delivered from usb_host_client_handle_events,
     * which this same task owns. Blocking on the semaphore without pumping
     * events deadlocks: the callback that would give it can never run. So
     * pump while waiting. */
    for (int waited = 0; waited < s_ctrl_wait_ms; waited += 10) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
        if (xSemaphoreTake(s_ctrl_done, 0) == pdTRUE) {
            s_ctrl_answered++;
            if (waited >= CTRL_TIMEOUT_MS) {
                const usb_setup_packet_t *sp = (const usb_setup_packet_t *)xfer->data_buffer;
                ESP_LOGW(TAG, "slow control transfer (%02x %02x %04x %u) answered after %d ms",
                         sp->bmRequestType, sp->bRequest, sp->wValue, sp->wLength, waited);
            }
            return true;
        }
    }
    const usb_setup_packet_t *sp = (const usb_setup_packet_t *)xfer->data_buffer;
    ESP_LOGW(TAG, "control transfer timed out (%02x %02x %04x %04x %u, %lu answered before it); "
                  "parked until the UPS answers", sp->bmRequestType, sp->bRequest, sp->wValue,
             sp->wIndex, sp->wLength, (unsigned long)s_ctrl_answered);
    ups_stuck_req_t e = {
        .t_s = (uint32_t)(sent_us / 1000000),
        .bmRequestType = sp->bmRequestType, .bRequest = sp->bRequest,
        .wValue = sp->wValue, .wIndex = sp->wIndex, .wLength = sp->wLength,
        .answered = s_ctrl_answered,
        .gap_ms = prev_us ? (int32_t)((sent_us - prev_us) / 1000) : -1,
        .ir_before_ms = s_ipipe_last_us && s_ipipe_last_us <= sent_us
                        ? (int32_t)((sent_us - s_ipipe_last_us) / 1000) : -1,
        .ir_after_ms = s_ipipe_last_us > sent_us
                       ? (int32_t)((s_ipipe_last_us - sent_us) / 1000) : -1,
        .back_s = -1,
    };
    portENTER_CRITICAL(&s_linklog_mux);
    s_stuck[s_stuck_n % UPS_STUCK_N] = e;
    s_stuck_n++;
    s_stuck_sent_us = sent_us;
    portEXIT_CRITICAL(&s_linklog_mux);
    s_ctrl_parked = xfer;
    s_ctrl_parked_us = esp_timer_get_time();
    if (!s_ctrl_fail_logged) { linklog(UPS_LL_CTRL_FAIL, 1, 0); s_ctrl_fail_logged = true; }
    return false;
}

/* Close the device -- but never with a control transfer in flight, which
 * ESP-IDF asserts on. True if it was closed. */
static bool ipipe_stop(void);
static void ipipe_start(void);
static bool intr_reclaim(int wait_ms);
static int64_t s_intr_parked_since(void);
static volatile bool s_dev_gone;         /* defined with the client callback, below */

/* A close or a port cycle was refused after the interrupt pipe was stopped
 * for it. If the UPS is still there and starts answering again, polling
 * resumes, and without this nothing started the pipe again until the next
 * enumeration: no change reports, and no APC Modbus, for the rest of the
 * attachment. */
static void ipipe_resume(void)
{
    if (s_dev && !s_dev_gone) ipipe_start();
}

static bool dev_close_safely(void)
{
    /* The standing interrupt transfer first: releasing the interface with it
     * still submitted is refused, and freeing it under the stack is how this
     * driver corrupted the heap once before. */
    if (!ipipe_stop()) {
        linklog(UPS_LL_CLOSE_FAIL, 1, 0);
        ESP_LOGE(TAG, "the interrupt transfer will not cancel; not closing the device yet");
        return false;
    }
    if (!ctrl_reclaim(1000)) {
        linklog(UPS_LL_CLOSE_FAIL, 2, secs_since(s_ctrl_parked_us));
        ESP_LOGE(TAG, "a control transfer is still in flight; not closing the device yet");
        ipipe_resume();
        return false;
    }
    if (!intr_reclaim(1000)) {
        linklog(UPS_LL_CLOSE_FAIL, 3, secs_since(s_intr_parked_since()));
        ESP_LOGE(TAG, "an interrupt transfer is still in flight; not closing the device yet");
        ipipe_resume();
        return false;
    }
    /* ESP-IDF refuses the release while a transfer is out on the interface,
     * and then the close because an interface is still claimed. Unchecked,
     * the caller forgot a device that was still open: it was never freed,
     * the port never recovered and no UPS was ever announced again. */
    usb_host_interface_release(s_client, s_dev, s_hid_iface);
    esp_err_t e = usb_host_device_close(s_client, s_dev);
    if (e != ESP_OK) {
        linklog(UPS_LL_CLOSE_FAIL, 4, 0);
        ESP_LOGE(TAG, "the USB stack would not close the device (%s); not closed yet",
                 esp_err_to_name(e));
        return false;
    }
    return true;
}

/* Blocking control OUT transfer: same shape as ctrl_in, with the payload
 * copied in after the setup packet instead of read out of it. Returns true if
 * the device ACKed. */
static bool ctrl_out(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                     uint16_t wIndex, const uint8_t *data, uint16_t len)
{
    if (!ctrl_pipe_free()) {                /* the control pipe is still busy */
        if (!s_ctrl_fail_logged) { linklog(UPS_LL_CTRL_FAIL, 3, 0); s_ctrl_fail_logged = true; }
        return false;
    }
    usb_transfer_t *xfer = NULL;
    if (usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + len, 0, &xfer) != ESP_OK) {
        return false;
    }

    usb_setup_packet_t *setup = (usb_setup_packet_t *)xfer->data_buffer;
    setup->bmRequestType = bmRequestType;
    setup->bRequest      = bRequest;
    setup->wValue        = wValue;
    setup->wIndex        = wIndex;
    setup->wLength       = len;
    if (len) memcpy(xfer->data_buffer + sizeof(usb_setup_packet_t), data, len);

    xfer->device_handle    = s_dev;
    xfer->bEndpointAddress = 0;
    xfer->num_bytes        = sizeof(usb_setup_packet_t) + len;
    xfer->callback         = ctrl_cb;
    xfer->context          = s_ctrl_done;

    if (!ctrl_run(xfer)) {
        if (xfer != s_ctrl_parked) usb_host_transfer_free(xfer);   /* refused */
        return false;
    }
    bool ok = xfer->status == USB_TRANSFER_STATUS_COMPLETED;
    if (ok) {
        s_ctrl_fail_logged = false;
    } else if (!s_ctrl_fail_logged) {
        linklog(UPS_LL_CTRL_FAIL, 2, xfer->status);
        s_ctrl_fail_logged = true;
    }
    usb_host_transfer_free(xfer);
    return ok;
}

/* Blocking control IN transfer. Returns bytes of payload, or -1. */
/* The attached device's EP0 max packet size, from its device descriptor. 64
 * until one is known: a multiple of every legal EP0 size, so rounding to it is
 * never too small. */
static uint8_t s_ep0_mps = 64;

/* The data stage of a control IN is sized in whole packets, not to wLength.
 * The host controller writes whatever packet the device sends, and some UPSes
 * answer a GET_REPORT with a full packet longer than the report asked for (an
 * APC Back-UPS ES 600M1 does, on its first feature poll). With the buffer cut
 * to exactly wLength, ESP-IDF's HCD does not fail the transfer: it asserts
 * (hcd_dwc.c, _buffer_parse_ctrl), and the board reboots and does it again on
 * every boot, off the network, until the UPS is unplugged. ESP-IDF documents
 * usb_round_up_to_mps() for exactly this; intr_in() already did it. */
static int ctrl_in(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                   uint16_t wIndex, uint16_t wLength, uint8_t *out)
{
    if (!ctrl_pipe_free()) {                /* the control pipe is still busy */
        if (!s_ctrl_fail_logged) { linklog(UPS_LL_CTRL_FAIL, 3, 0); s_ctrl_fail_logged = true; }
        return -1;
    }
    size_t data = usb_round_up_to_mps(wLength, s_ep0_mps);
    usb_transfer_t *xfer = NULL;
    if (usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + data, 0, &xfer) != ESP_OK) {
        return -1;
    }

    usb_setup_packet_t *setup = (usb_setup_packet_t *)xfer->data_buffer;
    setup->bmRequestType = bmRequestType;
    setup->bRequest      = bRequest;
    setup->wValue        = wValue;
    setup->wIndex        = wIndex;
    setup->wLength       = wLength;

    xfer->device_handle    = s_dev;
    xfer->bEndpointAddress = 0;
    xfer->num_bytes        = sizeof(usb_setup_packet_t) + data;
    xfer->callback         = ctrl_cb;
    xfer->context          = s_ctrl_done;

    int got = -1;
    if (!ctrl_run(xfer)) {
        if (xfer != s_ctrl_parked) usb_host_transfer_free(xfer);   /* refused */
        return -1;
    }
    if (xfer->status != USB_TRANSFER_STATUS_COMPLETED && !s_ctrl_fail_logged) {
        /* A STALL is how a UPS says it has no such report: not a deaf UPS,
         * and the poll plan meets it all the time, so it is not logged. */
        if (xfer->status != USB_TRANSFER_STATUS_STALL) {
            linklog(UPS_LL_CTRL_FAIL, 2, xfer->status);
            s_ctrl_fail_logged = true;
        }
    }
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        s_ctrl_fail_logged = false;
        got = xfer->actual_num_bytes - sizeof(usb_setup_packet_t);
        if (got < 0) got = 0;
        if (got > wLength) got = wLength;
        if (out && got > 0) memcpy(out, xfer->data_buffer + sizeof(usb_setup_packet_t), got);
    }
    usb_host_transfer_free(xfer);
    return got;
}

/* Set by client_event_cb, acted on by ups_task at a point where no control
 * transfer is in flight. See the DEV_GONE case for why the teardown cannot
 * happen in the callback. */
static volatile bool s_dev_gone;

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    switch (msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        s_dev_addr = msg->new_dev.address;
        s_dev_pending = true;
        s_enum_retry = false;               /* a fresh attach starts afresh */
        s_enum_backoff_us = ENUM_RETRY_MIN_US;
        /* A crash from here until USB_GUARD_LIVE_US passes is charged to it. */
        s_guard.live = 1;
        s_live_until_us = esp_timer_get_time() + USB_GUARD_LIVE_US;
        ESP_LOGI(TAG, "USB device attached at address %u", s_dev_addr);
        linklog(UPS_LL_ATTACH, s_dev_addr, 0);
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        /* Heap is logged on every attach and detach so a leak across
         * plug cycles is VISIBLE. Repeated enumeration is where USB stacks
         * leak handles, and it will not show up as a failure for hundreds of
         * cycles -- by which time it is a field fault.
         * The board must survive replugging indefinitely. */
        ESP_LOGW(TAG, "USB device disconnected (heap %u free, %u low-water)",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)esp_get_minimum_free_heap_size());
        /* FLAG ONLY. Do not release the interface or close the device here.
         *
         * This callback is dispatched by usb_host_client_handle_events(), and
         * ctrl_in()/ctrl_out() have to CALL that while waiting for a control
         * transfer to complete -- this task owns the event pump, so blocking
         * without pumping would deadlock. The consequence is that a device
         * disconnecting mid-poll runs this callback from INSIDE the transfer
         * wait, and the old code then released the interface and closed the
         * device handle while that transfer was still submitted against it,
         * after which ctrl_in() freed the transfer the stack still owned.
         *
         * Unplugging a UPS during a poll is not an exotic case; it is the
         * project requirement that this board survive being
         * unplugged mid-session. The attach path already had this right --
         * USB_HOST_CLIENT_EVENT_NEW_DEV only sets s_dev_pending and lets
         * ups_task open the device at a safe point. Detach now matches. */
        s_dev_gone = true;
        linklog(UPS_LL_GONE, s_port_off ? 1 : 0, 0);
        break;
    default:
        break;
    }
}

/* A UPS that has stopped answering must stop reporting numbers.
 *
 * An unplug clears everything through ups_data_reset(), but a UPS that is
 * still enumerated and has simply gone deaf -- the exact failure the VBUS
 * recovery exists for -- took a different path: `attached` went false and the
 * last good readings stayed behind it. The web UI then showed "UPS not
 * detected" next to a 100% battery and 120 V input, and NUT would have served
 * the same numbers to a client deciding whether to shut a NAS down.
 *
 * Identity is deliberately kept. Knowing WHICH UPS stopped answering is useful
 * and cannot be stale in any way that matters; a voltage can. */
static void invalidate_readings(ups_data_t *d)
{
    d->battery_charge    = UPS_VALUE_ABSENT;
    d->battery_runtime   = UPS_VALUE_ABSENT;
    d->battery_voltage   = UPS_VALUE_ABSENT;
    d->input_voltage     = UPS_VALUE_ABSENT;
    d->input_frequency   = UPS_VALUE_ABSENT;
    d->output_voltage    = UPS_VALUE_ABSENT;
    d->ups_load          = UPS_VALUE_ABSENT;
    d->ups_realpower     = UPS_VALUE_ABSENT;
    d->ups_realpower_nom = UPS_VALUE_ABSENT;
    d->ups_apparentpower = UPS_VALUE_ABSENT;
    d->status            = UPS_STATUS_UNKNOWN;
}

/* ups_task asks usb_lib_task to power the root port off (port_cycle_start()). */
static volatile bool      s_port_off_req;
static volatile esp_err_t s_port_off_err;

static void usb_lib_task(void *arg)
{
    for (;;) {
        uint32_t flags = 0;
        /* While the port is off (port_cycle_start()), wake often enough to
         * power it on at the time ups_task set. */
        usb_host_lib_handle_events(s_port_off ? pdMS_TO_TICKS(100) : portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
        if (s_port_off_req) {
            /* Here, straight after the hub driver has handled its events, and
             * not in ups_task: ESP-IDF's hub_root_stop() ASSERTS that the
             * power-off succeeded, and it fails whenever a root port event
             * (a disconnect, a port error) is raised and not yet handled.
             * A UPS being recovered is exactly when those arrive. From
             * ups_task, on the other core, the call could land in that gap
             * at any time; here only an interrupt in the last few
             * instructions can still open it. */
            s_port_off_err = usb_host_lib_set_root_port_power(false);
            s_port_off_req = false;
        }
        if (s_port_off && s_port_on_ready && esp_timer_get_time() >= s_port_on_at_us) {
            /* Here, not in ups_task: the hub driver recovers the port inside
             * usb_host_lib_handle_events() above, in this task, and refuses
             * a power-on (ESP_ERR_INVALID_STATE) until it has. So this
             * retries until the port is ready, and never interleaves. */
            esp_err_t e = usb_host_lib_set_root_port_power(true);
            if (e == ESP_OK) {
                s_port_on_ready = false;
                s_port_off = false;
                ESP_LOGI(TAG, "USB port powered on again");
            } else if (esp_timer_get_time() - s_port_off_since_us > PORT_ON_GIVE_UP_US) {
                /* Left off, the UPS can never come back. */
                ESP_LOGE(TAG, "the USB port would not power on again in %llds (%s): restarting",
                         (long long)(PORT_ON_GIVE_UP_US / 1000000), esp_err_to_name(e));
                esp_restart();
            }
        }
    }
}

/* Walk the configuration descriptor for a HID interface and its report
 * descriptor length. Generic: matches on class, never on VID/PID. */
/* Every HID interface on the device, in order. A composite device can have
 * several, and the UPS is not always the first: a Liebert PSI5 (10af:0002)
 * puts a 27-byte vendor tunnel on interface 0 and the UPS on 1; NUT's Arduino
 * and Powervar subdrivers name interfaces 2 and 1. choose_hid_interface()
 * picks by content, not by a table of numbers. */
#define MAX_HID_IFACES 4
static struct { uint8_t iface; uint16_t desc_len; uint8_t ep; uint16_t mps; uint8_t ep_out; } s_hid_cand[MAX_HID_IFACES];
static size_t s_hid_cand_n;

static bool find_hid_interface(const usb_config_desc_t *cfg)
{
    int offset = 0;
    const usb_standard_desc_t *d = (const usb_standard_desc_t *)cfg;
    int cur = -1;                           /* index in s_hid_cand, or -1 */

    s_hid_cand_n = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != NULL) {
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t *i = (const usb_intf_desc_t *)d;
            cur = -1;
            /* The walker vouches for two bytes only (usb_desc_check.h). */
            if (!usb_desc_fits(offset, d->bLength, cfg->wTotalLength, sizeof(usb_intf_desc_t))) break;
            if (i->bInterfaceClass == USB_CLASS_HID && i->bAlternateSetting == 0 &&
                s_hid_cand_n < MAX_HID_IFACES) {
                cur = (int)s_hid_cand_n;
                s_hid_cand[cur].iface = i->bInterfaceNumber;
                s_hid_cand[cur].desc_len = 0;
                s_hid_cand[cur].ep = 0;
                s_hid_cand[cur].mps = 0;
                s_hid_cand[cur].ep_out = 0;
            }
        } else if (cur >= 0 && d->bDescriptorType == HID_DESC_TYPE) {
            /* HID descriptor: wDescriptorLength is at offset 7. */
            const uint8_t *raw = (const uint8_t *)d;
            if (usb_desc_fits(offset, d->bLength, cfg->wTotalLength, 9) && !s_hid_cand[cur].desc_len) {
                s_hid_cand[cur].desc_len = (uint16_t)(raw[7] | (raw[8] << 8));
                if ((size_t)cur == s_hid_cand_n) s_hid_cand_n++;
            }
        } else if (cur >= 0 && d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            /* The endpoint descriptors follow the HID descriptor. The IN
             * endpoint carries the interrupt pipe and the legacy Tripp Lite
             * replies; the OUT one, APC Modbus requests (apc_modbus.h). */
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)d;
            if (!usb_desc_fits(offset, d->bLength, cfg->wTotalLength, sizeof(usb_ep_desc_t))) break;
            if ((ep->bEndpointAddress & 0x80) && (ep->bmAttributes & 0x03) == 0x03 &&
                !s_hid_cand[cur].ep) {
                s_hid_cand[cur].ep = ep->bEndpointAddress;
                s_hid_cand[cur].mps = ep->wMaxPacketSize & 0x7FF;
            } else if (!(ep->bEndpointAddress & 0x80) && (ep->bmAttributes & 0x03) == 0x03 &&
                       !s_hid_cand[cur].ep_out) {
                s_hid_cand[cur].ep_out = ep->bEndpointAddress;
            }
        }
    }
    if (!s_hid_cand_n) return false;
    s_hid_iface = s_hid_cand[0].iface;      /* the default: the first */
    s_report_desc_len = s_hid_cand[0].desc_len;
    s_intr_ep = s_hid_cand[0].ep;
    s_intr_mps = s_hid_cand[0].mps;
    s_intr_out_ep = s_hid_cand[0].ep_out;
    return true;
}

static int ctrl_in(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                   uint16_t wIndex, uint16_t wLength, uint8_t *out);

/* GET_DESCRIPTOR(Report) on an interface, with REPORT_DESC_TIMEOUT_MS. */
static int report_desc_in(uint16_t iface, uint16_t len, uint8_t *out)
{
    s_ctrl_wait_ms = REPORT_DESC_TIMEOUT_MS;
    int n = ctrl_in(0x81, REQ_GET_DESCRIPTOR, (uint16_t)(HID_REPORT_DESC_TYPE << 8),
                    iface, len, out);
    s_ctrl_wait_ms = CTRL_TIMEOUT_MS;
    return n;
}

/* Room for a descriptor of `len` bytes. */
static bool report_desc_room(uint16_t len)
{
    if (len <= s_report_desc_cap) return true;
    uint8_t *b = heap_caps_malloc_prefer(len, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
    if (!b) {
        ESP_LOGE(TAG, "no memory for a %u-byte report descriptor", len);
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t *old = s_report_desc;
    s_report_desc = b;
    s_report_desc_cap = len;
    xSemaphoreGive(s_lock);
    free(old);
    return true;
}

/* With more than one HID interface, the first whose report descriptor is a
 * UPS's (hid_is_power_device()). None is: keep the first, as before. */
static void choose_hid_interface(void)
{
    if (s_hid_cand_n < 2) return;
    for (size_t k = 0; k < s_hid_cand_n; k++) {
        uint16_t len = s_hid_cand[k].desc_len;
        if (!len || len > REPORT_DESC_MAX || !report_desc_room(len)) continue;
        int n = report_desc_in(s_hid_cand[k].iface, len, s_report_desc);
        if (n > 0 && hid_is_power_device(s_report_desc, (size_t)n)) {
            s_hid_iface = s_hid_cand[k].iface;
            s_report_desc_len = s_hid_cand[k].desc_len;
            s_intr_ep = s_hid_cand[k].ep;
            s_intr_mps = s_hid_cand[k].mps;
            s_intr_out_ep = s_hid_cand[k].ep_out;
            ESP_LOGI(TAG, "%u HID interfaces; the UPS is interface %u",
                     (unsigned)s_hid_cand_n, s_hid_iface);
            return;
        }
    }
    ESP_LOGW(TAG, "%u HID interfaces, none a UPS descriptor; using interface %u",
             (unsigned)s_hid_cand_n, s_hid_iface);
}

/* True for an ending that halts the endpoint: not a cancel of ours, and not
 * the device going away. */
static bool xfer_halted(const usb_transfer_t *x)
{
    return x->status == USB_TRANSFER_STATUS_ERROR || x->status == USB_TRANSFER_STATUS_STALL ||
           x->status == USB_TRANSFER_STATUS_OVERFLOW || x->status == USB_TRANSFER_STATUS_TIMED_OUT;
}

/* ---- One-shot interrupt transfers ---------------------------------------
 *
 * intr_in() and intr_out() run one transfer and wait for it. One that times
 * out is still owned by the USB stack: it is CANCELLED (halt, flush, clear)
 * and its completion awaited before it is freed; freeing a transfer the stack
 * still holds is how this driver once corrupted the heap on unplug.
 *
 * One that does not come back even when cancelled is PARKED in its slot, as
 * a control transfer is in s_ctrl_parked, and freed when it does complete.
 * It used to be forgotten ("leaking"), which left three holes: the device was
 * closed and the port powered off with it still on the wire (the v0.20.1
 * crash, by another road), the close was refused by ESP-IDF unnoticed so the
 * UPS never came back, and its late completion, on a semaphore every
 * interrupt transfer shared, was taken for the next transfer's, which was
 * then freed while in flight. Each slot has its own completion flag now, a
 * parked slot refuses a new transfer, and dev_close_safely() and
 * port_cycle_start() will not go ahead while one is parked. */
typedef struct {
    usb_transfer_t *x;              /* in flight or parked; NULL when free */
    volatile bool   done;           /* its callback has run */
    int64_t         since_us;       /* when it was parked */
} intr_slot_t;
static intr_slot_t s_intr_slot_in, s_intr_slot_out;

static void intr_cb(usb_transfer_t *x) { ((intr_slot_t *)x->context)->done = true; }

/* Free a parked transfer that has come back. True when the slot is free. */
static bool intr_slot_reclaim(intr_slot_t *sl)
{
    if (!sl->x) return true;
    if (!sl->done) return false;
    ESP_LOGW(TAG, "late interrupt transfer completed (status %d); freed", sl->x->status);
    linklog(UPS_LL_LATE, sl->x->status, secs_since(sl->since_us));
    usb_host_transfer_free(sl->x);
    sl->x = NULL;
    return true;
}

/* Both slots free, waiting up to wait_ms for parked ones to come back. */
static bool intr_reclaim(int wait_ms)
{
    for (int waited = 0; ; waited += 10) {
        bool in = intr_slot_reclaim(&s_intr_slot_in), out = intr_slot_reclaim(&s_intr_slot_out);
        if (in && out) return true;
        if (waited >= wait_ms) return false;
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
}

/* Run xfer on ep and wait. True when it completed in time: the caller reads
 * it and then calls intr_slot_free(). False otherwise, with the transfer
 * already freed, or parked in the slot if it would not cancel. */
static bool intr_run(intr_slot_t *sl, usb_transfer_t *xfer, uint8_t ep, int timeout_ms)
{
    if (!intr_slot_reclaim(sl)) {           /* the last one is still out there */
        usb_host_transfer_free(xfer);
        return false;
    }
    xfer->callback = intr_cb;
    xfer->context  = sl;
    sl->x = xfer;
    sl->done = false;
    if (usb_host_transfer_submit(xfer) != ESP_OK) {
        usb_host_transfer_free(xfer);
        sl->x = NULL;
        return false;
    }
    for (int waited = 0; waited < timeout_ms && !sl->done; waited += 10) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
    if (sl->done) return true;
    usb_host_endpoint_halt(s_dev, ep);
    usb_host_endpoint_flush(s_dev, ep);
    for (int waited = 0; waited < 500 && !sl->done; waited += 10) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
    usb_host_endpoint_clear(s_dev, ep);
    if (!sl->done) {
        sl->since_us = esp_timer_get_time();
        ESP_LOGE(TAG, "interrupt transfer on endpoint 0x%02x would not cancel; parked", ep);
        return false;
    }
    usb_host_transfer_free(xfer);
    sl->x = NULL;
    return false;
}

/* When the longest-parked interrupt transfer was parked, for the link log. */
static int64_t s_intr_parked_since(void)
{
    int64_t a = s_intr_slot_in.x ? s_intr_slot_in.since_us : 0;
    int64_t b = s_intr_slot_out.x ? s_intr_slot_out.since_us : 0;
    return a && (!b || a < b) ? a : b;
}

static void intr_slot_free(intr_slot_t *sl)
{
    usb_host_transfer_free(sl->x);
    sl->x = NULL;
}

/* Blocking interrupt IN read. Returns bytes read, or -1 on timeout or error. */
static int intr_in(uint8_t *out, size_t cap, int timeout_ms)
{
    if (!s_intr_ep) return -1;
    size_t mps = s_intr_mps ? s_intr_mps : TL_PKT;
    /* Whole packets, and only as many as one TL_PKT reply needs. ESP-IDF ends
     * an interrupt IN transfer on a short packet or a full buffer, nothing
     * else: asking for 64 bytes on an 8-byte endpoint left every exact 8-byte
     * reply waiting for seven more, so each query timed out and the UPS was
     * never found. */
    size_t want = mps;
    while (want < TL_PKT) want += mps;
    if (want > cap) return -1;

    usb_transfer_t *xfer = NULL;
    if (usb_host_transfer_alloc(want, 0, &xfer) != ESP_OK) return -1;
    xfer->device_handle    = s_dev;
    xfer->bEndpointAddress = s_intr_ep;
    xfer->num_bytes        = want;
    if (!intr_run(&s_intr_slot_in, xfer, s_intr_ep, timeout_ms)) return -1;
    int got = -1;
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        got = xfer->actual_num_bytes;
        if (got > (int)cap) got = (int)cap;
        memcpy(out, xfer->data_buffer, got);
    } else if (xfer_halted(xfer) && s_dev && !s_dev_gone) {
        /* An error halts the endpoint; uncleared, every later read is refused. */
        usb_host_endpoint_flush(s_dev, s_intr_ep);
        usb_host_endpoint_clear(s_dev, s_intr_ep);
    }
    intr_slot_free(&s_intr_slot_in);
    return got;
}

/* ---- The interrupt pipe ------------------------------------------------
 *
 * A UPS also sends Input reports on its interrupt endpoint when something
 * changes. NUT maps them by path onto the same variables and status tokens
 * as the polled Feature reports, so a change shows up before the next poll.
 * One transfer stands submitted; its callback only copies the bytes and sets
 * a flag, and ups_task does the rest and resubmits at a safe point. Stopping
 * it (dev_close_safely, every way a device is closed) cancels it, waits for
 * its completion, and only then frees it -- or refuses to close.
 *
 * Not used for the legacy Tripp Lite protocol (it talks on this endpoint
 * itself), nor while usb_guard.h has stopped polling. */
static usb_transfer_t  *s_ipipe;
static volatile bool    s_ipipe_busy, s_ipipe_ready;
static uint8_t          s_ipipe_buf[64];
static volatile int     s_ipipe_len;
static bool             s_ipipe_on;
/* A transfer that ends in an error leaves the endpoint halted in the host
 * controller, and every later submit is refused until it is cleared.
 *
 * For most UPSes the pipe only brings a status change in before the next
 * poll, so the first error simply ends listening for this attachment and
 * polling carries every reading. Clearing the endpoint and resubmitting
 * straight after each error re-arms the host controller's channel in the
 * same breath as its error, which the USB stack's interrupt handler did not
 * survive on some UPSes (see firmware/patches/usb-stray-chan-guard.patch).
 *
 * APC Modbus rides on the pipe, and without it its readings go (mb_poll), so
 * with Modbus the endpoint is recovered, gently: the retry waits
 * IPIPE_RETRY_US, doubling per error up to IPIPE_RETRY_MAX_US, then the
 * endpoint is halted, flushed and cleared and the transfer resubmitted.
 * IPIPE_ERR_MAX errors with no good transfer between them, each within
 * IPIPE_ERR_SPAN_US of the last, give the pipe up. */
#define IPIPE_ERR_MAX       5
#define IPIPE_ERR_SPAN_US   (60 * 1000000LL)
#define IPIPE_RETRY_US      (1000000LL)
#define IPIPE_RETRY_MAX_US  (8000000LL)
static volatile bool    s_ipipe_err;
static int              s_ipipe_errs;
static int64_t          s_ipipe_err_us;
static int64_t          s_ipipe_retry_us;   /* Modbus: retry after this; 0 = error not yet seen */
/* For the debug page and check-in (ups_hid_link_get): this boot's interrupt
 * transfer errors, and the times listening was given up. ups_task only. */
static uint32_t         s_ipipe_err_n, s_ipipe_off_n;

static void ipipe_cb(usb_transfer_t *x)
{
    if (x->status == USB_TRANSFER_STATUS_COMPLETED) {
        s_ipipe_errs = 0;
        if (x->actual_num_bytes > 0) {
            int n = x->actual_num_bytes;
            if (n > (int)sizeof(s_ipipe_buf)) n = sizeof(s_ipipe_buf);
            memcpy(s_ipipe_buf, x->data_buffer, n);
            s_ipipe_len = n;
            s_ipipe_ready = true;
            s_ipipe_last_us = esp_timer_get_time();
            if (s_ctrl_parked) stuck_note_report(s_ipipe_last_us);
        }
    } else if (xfer_halted(x)) {
        s_ipipe_err = true;
    }
    s_ipipe_busy = false;
}

static void ipipe_start(void)
{
    s_ipipe_on = false;
    if (!s_intr_ep || s_legacy || s_q1 || s_guard_level != USB_GUARD_NORMAL || s_ipipe || s_quiet) return;
    size_t mps = s_intr_mps ? s_intr_mps : 8;
    size_t want = mps;                      /* whole packets, at least 64 bytes */
    while (want < sizeof(s_ipipe_buf)) want += mps;
    if (usb_host_transfer_alloc(want, 0, &s_ipipe) != ESP_OK) { s_ipipe = NULL; return; }
    s_ipipe->device_handle    = s_dev;
    s_ipipe->bEndpointAddress = s_intr_ep;
    s_ipipe->num_bytes        = want;
    s_ipipe->callback         = ipipe_cb;
    s_ipipe->context          = NULL;
    s_ipipe_busy = s_ipipe_ready = false;
    s_ipipe_err = false;
    s_ipipe_errs = 0;
    s_ipipe_retry_us = 0;
    s_ipipe_on = true;
    ESP_LOGI(TAG, "listening on interrupt endpoint 0x%02x", s_intr_ep);
}

static void ipipe_kick(void)
{
    if (!s_ipipe_on || s_ipipe_busy || s_dev_gone || !s_dev || s_quiet) return;
    if (s_ipipe_err) {
        int64_t now = esp_timer_get_time();
        if (!s_ipipe_retry_us) {            /* a new error */
            s_ipipe_err_n++;
            if (!s_mb) {
                s_ipipe_err = false;
                s_ipipe_on = false;
                s_ipipe_off_n++;
                ESP_LOGW(TAG, "interrupt transfer failed; not listening (polling carries on)");
                return;
            }
            if (now - s_ipipe_err_us > IPIPE_ERR_SPAN_US) s_ipipe_errs = 0;
            s_ipipe_err_us = now;
            if (++s_ipipe_errs > IPIPE_ERR_MAX) {
                s_ipipe_err = false;
                s_ipipe_on = false;
                s_ipipe_off_n++;
                ESP_LOGW(TAG, "interrupt endpoint failed %d times running; not listening", IPIPE_ERR_MAX);
                return;
            }
            int64_t wait = IPIPE_RETRY_US << (s_ipipe_errs - 1);
            if (wait > IPIPE_RETRY_MAX_US) wait = IPIPE_RETRY_MAX_US;
            s_ipipe_retry_us = now + wait;
            ESP_LOGW(TAG, "interrupt transfer failed; retrying in %d s (%d of %d)",
                     (int)(wait / 1000000), s_ipipe_errs, IPIPE_ERR_MAX);
            return;
        }
        if (now < s_ipipe_retry_us) return;
        s_ipipe_err = false;
        s_ipipe_retry_us = 0;
        usb_host_endpoint_halt(s_dev, s_intr_ep);   /* already halted by the error: a no-op */
        usb_host_endpoint_flush(s_dev, s_intr_ep);
        usb_host_endpoint_clear(s_dev, s_intr_ep);
    }
    s_ipipe_busy = true;
    if (usb_host_transfer_submit(s_ipipe) != ESP_OK) {
        s_ipipe_busy = false;
        s_ipipe_on = false;                 /* polling carries on regardless */
        ESP_LOGW(TAG, "interrupt endpoint refused a transfer; not listening");
    }
}

static bool ipipe_stop(void)
{
    s_ipipe_on = false;
    if (!s_ipipe) return true;
    if (s_ipipe_busy && s_dev) {
        usb_host_endpoint_halt(s_dev, s_intr_ep);
        usb_host_endpoint_flush(s_dev, s_intr_ep);
        for (int w = 0; w < 500 && s_ipipe_busy; w += 10) {
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
        }
        usb_host_endpoint_clear(s_dev, s_intr_ep);
        if (s_ipipe_busy) return false;     /* still the stack's: do not free */
    } else if (s_mb && s_dev && !s_dev_gone && (s_ipipe_err || s_ipipe_retry_us)) {
        /* Stopped while waiting to retry after an error: the endpoint is
         * still halted from it, and ipipe_start() forgets that. Left so, the
         * next transfer is refused and a Modbus UPS loses its readings until
         * it is enumerated again. Clear it now, as the retry would have. */
        usb_host_endpoint_halt(s_dev, s_intr_ep);
        usb_host_endpoint_flush(s_dev, s_intr_ep);
        usb_host_endpoint_clear(s_dev, s_intr_ep);
    }
    usb_host_transfer_free(s_ipipe);
    s_ipipe = NULL;
    s_ipipe_ready = false;
    return true;
}

/* How long going quiet waits for a parked control transfer it cancelled. A
 * cancel comes back within about 0.1 s normally and 3 s at most in
 * field logs (GitHub #5); past this the spell starts anyway, as before. */
#define QUIET_RECLAIM_MS 3000

/* A control transfer parked when a quiet spell begins (the UPS never
 * answered it) would otherwise stay on the wire through the whole spell, and
 * an update's spell lasts minutes, then be cancelled the moment it ended.
 * A UPS that parks a transfer every few minutes hit the USB crash this
 * guards against while an update downloaded. So cancel it and take it back first, while the
 * USB stack is otherwise idle, and write flash with nothing in flight. */
static void ctrl_settle_for_quiet(void)
{
    if (!s_ctrl_parked) return;
    if (!s_ctrl_abort_us && s_dev && !s_dev_gone && uxSemaphoreGetCount(s_ctrl_done) == 0) {
        esp_err_t e = usb_host_transfer_abort_control(s_client, s_dev);
        ESP_LOGW(TAG, "quiet: cancelling the parked control transfer first (%s)", esp_err_to_name(e));
        linklog(UPS_LL_ABORT, 0, secs_since(s_ctrl_parked_us));
        s_ctrl_abort_us = esp_timer_get_time();
    }
    if (!ctrl_reclaim(QUIET_RECLAIM_MS)) {
        ESP_LOGW(TAG, "quiet: the parked control transfer has not come back; pausing anyway");
    }
}

/* Start or end a quiet spell. ups_task only: see ups_hid_quiet(). Quiet takes
 * effect at once for anything not yet sent; a parked control transfer is
 * cancelled and the interrupt pipe's standing transfer stopped here, while
 * nothing else is touching flash. */
static esp_err_t set_quiet(bool on)
{
    if (on) {
        ctrl_settle_for_quiet();            /* before s_quiet: it pumps USB events */
    }
    s_quiet = on;
    if (on) {
        ESP_LOGI(TAG, "quiet: UPS USB traffic paused");
        return ipipe_stop() ? ESP_OK : ESP_ERR_TIMEOUT;
    }
    ESP_LOGI(TAG, "quiet over: UPS USB traffic resumed");
    if (s_ipipe) s_ipipe_on = true;         /* a cancel that never came back */
    else if (s_dev && !s_dev_gone && s_guard_level == USB_GUARD_NORMAL) ipipe_start();
    return ESP_OK;
}

/* One legacy command and its reply. The UPS answers on the interrupt endpoint
 * a moment later, and echoes its PREVIOUS reply if it did not take this
 * command, so a reply counts only if it starts with this command's letter.
 *
 * Bounded well below NUT's loop, which can block for 100 s: this runs in
 * ups_task, and a stuck poll holds up the command queue and the recovery
 * logic behind it. Three sends, each read up to three times. */
static bool tl_xfer(const char *msg, size_t len, uint8_t reply[TL_PKT])
{
    uint8_t pkt[TL_PKT];
    tl_build_cmd((const uint8_t *)msg, len, pkt);
    for (int send = 0; send < 3; send++) {
        if (!ctrl_out(0x21, REQ_SET_REPORT, (uint16_t)(REPORT_TYPE_FEATURE << 8),
                      s_hid_iface, pkt, TL_PKT)) {
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(100));     /* NUT: replies take 80-90 ms */
        for (int rx = 0; rx < 3; rx++) {
            uint8_t buf[64];
            int n = intr_in(buf, sizeof(buf), 400);
            if (n >= TL_PKT && tl_reply_is_for(pkt, buf)) {
                memcpy(reply, buf, TL_PKT);
                return true;
            }
        }
    }
    return false;
}

/* Legacy enumeration: which protocol, watchdog off, configuration. */
static bool tl_enumerate(ups_data_t *local)
{
    if (!s_intr_ep) {
        ESP_LOGE(TAG, "legacy Tripp Lite without an interrupt IN endpoint");
        return false;
    }

    uint8_t r[TL_PKT];
    if (!tl_xfer("\0", 2, r)) {
        ESP_LOGE(TAG, "legacy Tripp Lite: no answer to the protocol query");
        return false;
    }
    uint16_t proto = tl_protocol_from_reply(r);
    tl_config_init(&s_tl, tl_decode_protocol(proto));
    ESP_LOGI(TAG, "legacy Tripp Lite, protocol %04x: %s", proto, tl_model_name(s_tl.model));

    /* The watchdog powers the load off if nothing talks to the UPS in time.
     * NUT turns it off on every model but SMARTPRO, which has none. */
    if (s_tl.model != TL_SMARTPRO && !tl_xfer("W\0", 3, r)) {
        ESP_LOGW(TAG, "legacy Tripp Lite: could not turn the watchdog off");
    }
    if (tl_xfer("V", 2, r)) tl_decode_v(&s_tl, r);
    ESP_LOGI(TAG, "legacy Tripp Lite: %d V input, %d V battery",
             s_tl.input_nominal, s_tl.battery_nominal);

    if (!local->mfr[0]) strlcpy(local->mfr, "Tripp Lite", sizeof(local->mfr));
    local->caps = 0;        /* no controls ported: tests and shutdown stay NUT-only */
    s_legacy = true;
    return true;
}

/* One legacy poll into d. False only when the UPS stops answering; an
 * unrecognised status code keeps the readings and reports the status as
 * unknown, rather than counting as a failure -- which would send a unit that
 * always says it into the VBUS recovery loop. */
static void tl_nst_publish(uint32_t tl_status, bool stale);   /* with NUT's status, below */

static bool tl_poll(ups_data_t *d)
{
    char cmds[4];
    size_t n = tl_poll_commands(s_tl.model, cmds);
    tl_reading_t rd;
    tl_reading_init(&rd);
    for (size_t i = 0; i < n; i++) {
        char msg[2] = { cmds[i], 0 };
        uint8_t r[TL_PKT];
        if (!tl_xfer(msg, 2, r)) return false;
        switch (cmds[i]) {
        case 'S': tl_decode_s(&s_tl, r, &rd); break;
        case 'B': tl_decode_b(&s_tl, r, &rd); break;
        case 'D': tl_decode_d(&s_tl, r, &rd); break;
        case 'T': tl_decode_t(&s_tl, r, &rd); break;
        case 'L': tl_decode_l(&s_tl, r, &rd); break;
        default: break;
        }
    }
    tl_estimate_charge(&rd);

    uint32_t st = 0;
    if (rd.status & TL_ST_OL)   st |= UPS_STATUS_ONLINE;
    if (rd.status & TL_ST_OB)   st |= UPS_STATUS_ONBATT | UPS_STATUS_DISCHARGE;
    if (rd.status & TL_ST_LB)   st |= UPS_STATUS_LOWBATT;
    if (rd.status & TL_ST_RB)   st |= UPS_STATUS_REPLACEBATT;
    if (rd.status & TL_ST_OVER) st |= UPS_STATUS_OVERLOAD;
    d->status = rd.stale ? UPS_STATUS_UNKNOWN : st;

    tl_nst_publish(rd.status, rd.stale);

    d->battery_charge  = rd.battery_charge;
    d->battery_voltage = rd.battery_voltage;
    d->input_voltage   = rd.input_voltage;
    d->input_frequency = rd.input_frequency;
    d->output_voltage  = rd.output_voltage;
    d->ups_load        = rd.load;
    return true;
}

/* ---- Megatec Q1 over USB ----------------------------------------------- */

/* GET_DESCRIPTOR(String) idx, narrowed from UTF-16 by bLength. Returns the
 * characters written, or -1. */
static int q1_get_string(uint8_t idx, uint16_t langid, uint16_t want, char *out, size_t cap)
{
    uint8_t buf[256];
    if (want > sizeof(buf)) want = sizeof(buf);
    int n = ctrl_in(0x80, REQ_GET_DESCRIPTOR, (uint16_t)(0x0300 | idx), langid, want, buf);
    if (n < 2) return -1;
    size_t len = buf[0];
    if (len > (size_t)n) len = (size_t)n;
    size_t o = 0;
    for (size_t i = 2; i + 1 < len && o + 1 < cap; i += 2) {
        out[o++] = buf[i + 1] ? '?' : (char)buf[i];
    }
    out[o] = '\0';
    return (int)o;
}

/* The 0001:0000 family: the command IS the string index, the reply is the
 * string. hunnox wants a fixed preamble once and one rotating extra read
 * before each command, in the order a Windows client was captured using
 * (NUT nutdrv_qx); its replies are read 102 bytes at most. */
static int q1_string_cmd(const char *cmd, char *out, size_t cap)
{
    uint8_t idx = mq_string_index(s_q1_dialect, cmd);
    if (!idx) return -1;
    char scratch[128];
    uint16_t want = 255;
    if (s_q1_dialect == MQ_DIALECT_HUNNOX) {
        want = 102;
        if (s_q1_hunnox_step == 0) {
            q1_get_string(0x00, 0x0409, want, scratch, sizeof(scratch));
            q1_get_string(0x00, 0x0409, want, scratch, sizeof(scratch));
            q1_get_string(0x01, 0x0409, want, scratch, sizeof(scratch));
            vTaskDelay(pdMS_TO_TICKS(10));
            s_q1_hunnox_step = 1;
        }
        static const uint8_t rot[] = { 0x0d, 0x03, 0x0c };
        uint8_t extra = rot[s_q1_hunnox_step - 1];
        if (extra != idx) q1_get_string(extra, 0x0409, want, scratch, sizeof(scratch));
        s_q1_hunnox_step = s_q1_hunnox_step % 3 + 1;
    }
    int tries = s_q1_dialect == MQ_DIALECT_KRAULER ? 3 : 1;
    for (int t = 0; t < tries; t++) {
        int n = q1_get_string(idx, 0x0409, want, out, cap);
        if (n <= 0) continue;
        if (n >= 10 && strncasecmp(out, "UPS No Ack", 10) == 0) continue;
        /* krauler puts something else in the first byte; the reply is still
         * the Q1/F/I line after it. */
        if (s_q1_dialect == MQ_DIALECT_KRAULER) out[0] = strcmp(cmd, "Q1") == 0 ? '(' : '#';
        return n;
    }
    return -1;
}

/* Cypress-style "USB to serial": the command as HID SET_REPORT(0x0200) in
 * zero-padded 8-byte pieces, the reply from the interrupt IN endpoint in
 * 8-byte reads until '\r'. */
#define Q1_CYPRESS_REPLY_US (3LL * 1000 * 1000)
static int q1_cypress_cmd(const char *cmd, char *out, size_t cap)
{
    if (!s_intr_ep) return -1;
    char line[16];
    int len = snprintf(line, sizeof(line), "%s\r", cmd);
    if (len <= 0 || len >= (int)sizeof(line)) return -1;
    for (int i = 0; i < len; i += 8) {
        uint8_t chunk[8] = { 0 };
        memcpy(chunk, line + i, (size_t)(len - i < 8 ? len - i : 8));
        if (!ctrl_out(0x21, REQ_SET_REPORT, 0x0200, s_hid_iface, chunk, sizeof(chunk))) return -1;
    }
    /* A whole reply within Q1_CYPRESS_REPLY_US. Each read waits up to 1 s,
     * and one that dribbles a byte at a time with no '\r' kept this loop
     * going for up to ~119 reads, past the 60 s that marks ups_task hung
     *. A real reply is a few 8-byte packets in milliseconds. */
    int64_t until = esp_timer_get_time() + Q1_CYPRESS_REPLY_US;
    size_t o = 0;
    while (o + 8 < cap && esp_timer_get_time() < until) {
        uint8_t buf[64];
        int n = intr_in(buf, sizeof(buf), 1000);
        if (n <= 0) break;
        for (int i = 0; i < n && o + 1 < cap; i++) out[o++] = buf[i] ? (char)buf[i] : ' ';
        if (memchr(out, '\r', o)) break;
    }
    out[o] = '\0';
    return o ? (int)o : -1;
}

static int q1_cmd(const char *cmd, char *out, size_t cap)
{
    switch (s_q1_xport) {
    case MQ_XPORT_STRING:  return q1_string_cmd(cmd, out, cap);
    case MQ_XPORT_CYPRESS: return q1_cypress_cmd(cmd, out, cap);
    default:               return -1;
    }
}

/* Q1 into d. False when the UPS stops answering or answers something that is
 * not a Q1 line (counted as a failure, like a HID read that fails). */
static bool q1_poll(ups_data_t *d)
{
    char r[128];
    int n = q1_cmd("Q1", r, sizeof(r));
    mq_q1_t q;
    if (n <= 0 || !mq_parse_q1(r, (size_t)n, &q)) return false;

    uint32_t st = (q.bits & MQ_UTILITY_FAIL) ? (UPS_STATUS_ONBATT | UPS_STATUS_DISCHARGE)
                                             : UPS_STATUS_ONLINE;
    if (q.bits & MQ_BATTERY_LOW) st |= UPS_STATUS_LOWBATT;
    d->status = st;
    d->input_voltage   = q.input_voltage;
    d->output_voltage  = q.output_voltage;
    d->ups_load        = q.load;
    d->input_frequency = q.input_frequency;
    d->battery_voltage = q.battery_voltage;
    /* Q1 has no charge: estimated from battery voltage, as NUT does. */
    float c = mq_charge_estimate(q.battery_voltage, s_q1_nom_batt, &s_q1_pack);
    d->battery_charge  = c == MQ_ABSENT ? UPS_VALUE_ABSENT : c;
    d->beeper = (q.bits & MQ_BEEPER_ON) ? UPS_BEEPER_ENABLED : UPS_BEEPER_DISABLED;
    return true;
}

/* Try Q1 on a UPS whose USB ID is a known Q1 transport and whose HID
 * descriptor gave no status. True, with s_q1 set, only once a reply parses as
 * a Q1 line; otherwise nothing is left changed. */
static bool q1_enumerate(ups_data_t *local)
{
    mq_xport_t x = mq_transport_for(local->vid, local->pid);
    if (x == MQ_XPORT_NONE) return false;
    if (x == MQ_XPORT_CYPRESS) {
        if (!s_intr_ep) return false;
    }
    static const mq_dialect_t string_order[] = { MQ_DIALECT_HUNNOX, MQ_DIALECT_FABULA,
                                                 MQ_DIALECT_KRAULER };
    const mq_dialect_t *dl = string_order;
    size_t nd = sizeof(string_order) / sizeof(string_order[0]);
    static const mq_dialect_t krauler_only[] = { MQ_DIALECT_KRAULER };
    if (x == MQ_XPORT_STRING && local->vid == 0x1cb0) { dl = krauler_only; nd = 1; }
    if (x == MQ_XPORT_CYPRESS) nd = 1;          /* the dialect is not used */

    char r[128];
    mq_q1_t q;
    s_q1_xport = x;
    for (size_t i = 0; i < nd; i++) {
        s_q1_dialect = dl[i];
        s_q1_hunnox_step = 0;
        int n = q1_cmd("Q1", r, sizeof(r));
        if (n > 0 && mq_parse_q1(r, (size_t)n, &q)) {
            s_q1 = true;
            break;
        }
    }
    if (!s_q1) {
        s_q1_xport = MQ_XPORT_NONE;
        ESP_LOGW(TAG, "%04x:%04x is a Q1 transport but did not answer Q1",
                 local->vid, local->pid);
        return false;
    }

    mq_rating_t rt;
    int n = q1_cmd("F", r, sizeof(r));
    s_q1_nom_batt = (n > 0 && mq_parse_rating(r, (size_t)n, &rt)) ? rt.battery_voltage : MQ_ABSENT;
    s_q1_pack = 0.0f;                       /* a new UPS: choose again */
    char mfr[16], model[12];
    n = q1_cmd("I", r, sizeof(r));
    if (n > 0 && mq_parse_info(r, (size_t)n, mfr, sizeof(mfr), model, sizeof(model))) {
        if (mfr[0]) strlcpy(local->mfr, mfr, sizeof(local->mfr));
        if (model[0]) strlcpy(local->model, model, sizeof(local->model));
    }
    ESP_LOGI(TAG, "Megatec Q1 over %s%s: %.1f V in, %.1f V battery (nominal %.1f)",
             x == MQ_XPORT_STRING ? "string requests" : "Cypress HID",
             x != MQ_XPORT_STRING ? "" : s_q1_dialect == MQ_DIALECT_HUNNOX ? " (hunnox)"
                 : s_q1_dialect == MQ_DIALECT_FABULA ? " (fabula)" : " (krauler)",
             q.input_voltage, q.battery_voltage, s_q1_nom_batt);
    /* Read-only for now: tests, beeper and shutdown are not sent until they
     * have been tried on a real unit. */
    local->caps = 0;
    return true;
}

/* ---- A UPS's RS-232 port, through a USB adapter (experimental) ---------- */

#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
#define SER_ASK_EVERY   5           /* polls, so every 10 s */
#define SER_REPLY_MS    1500
static sa_t         s_ser_a;
static sa_eps_t     s_ser_ep;
static uint8_t      s_ser_tick;
static bool         s_ser_apc;      /* the UPS speaks apc_smart.h, else powerpanel.h */
static int          s_ser_said;     /* last outcome logged, so silence is said once */

/* One bulk transfer. For IN, the bytes received (0 is silence); OUT, n. -1 on
 * an error. The slots are the interrupt transfers': neither the interrupt
 * pipe nor Modbus runs on an adapter. */
static int ser_xfer(uint8_t ep, uint8_t *buf, size_t n, int timeout_ms)
{
    bool in = ep & 0x80;
    intr_slot_t *sl = in ? &s_intr_slot_in : &s_intr_slot_out;
    usb_transfer_t *x = NULL;
    if (s_dev_gone || usb_host_transfer_alloc(n, 0, &x) != ESP_OK) return -1;
    if (!in) memcpy(x->data_buffer, buf, n);
    x->device_handle    = s_dev;
    x->bEndpointAddress = ep;
    x->num_bytes        = n;
    if (!intr_run(sl, x, ep, timeout_ms)) return in && !s_dev_gone ? 0 : -1;
    int got = -1;
    if (x->status == USB_TRANSFER_STATUS_COMPLETED) {
        got = x->actual_num_bytes;
        if (in) memcpy(buf, x->data_buffer, (size_t)got);
    } else if (xfer_halted(x) && s_dev && !s_dev_gone) {
        usb_host_endpoint_flush(s_dev, ep);
        usb_host_endpoint_clear(s_dev, ep);
    }
    intr_slot_free(sl);
    return got;
}

/* What the UPS sent, waiting up to timeout_ms: the bytes, 0 for none yet, -1
 * for a USB error. buf holds a packet (64). */
static int ser_read(uint8_t *buf, int timeout_ms)
{
    int n = ser_xfer(s_ser_ep.in, buf, s_ser_ep.in_mps, timeout_ms);
    if (n <= 0 || !s_ser_a.skip) return n;
    if (n <= s_ser_a.skip) return 0;        /* an FTDI's status, and nothing else */
    n -= s_ser_a.skip;
    memmove(buf, buf + s_ser_a.skip, (size_t)n);
    return n;
}

/* Send a request, one of pp_request()'s or apcs_request()'s and nothing else,
 * and collect the reply up to its last character, `end`.
 * Bytes go 50 ms apart, as NUT sends them. Returns the length, 0 for silence,
 * -1 for a USB error. */
static int ser_ask(const char *q, char end, char *out, size_t cap, int reply_ms)
{
    uint8_t buf[64];
    /* What is already waiting belongs to an earlier question. */
    for (int i = 0; i < 4; i++) {
        int n = ser_read(buf, 20);
        if (n < 0) return -1;
        if (!n) break;
    }
    for (; *q; q++) {
        buf[0] = (uint8_t)*q;
        if (ser_xfer(s_ser_ep.out, buf, 1, 500) != 1) return -1;
        if (q[1]) vTaskDelay(pdMS_TO_TICKS(50));
    }
    int64_t until = esp_timer_get_time() + (int64_t)reply_ms * 1000;
    size_t o = 0;
    while (o < cap && esp_timer_get_time() < until) {
        int n = ser_read(buf, 200);
        if (n < 0) return -1;
        for (int i = 0; i < n && o < cap; i++) out[o++] = (char)buf[i];
        if (o && out[o - 1] == end) break;
    }
    return (int)o;
}
static int ser_pp(pp_request_t r, char *out, size_t cap, int ms) { return ser_ask(pp_request(r), '\r', out, cap, ms); }
static int ser_apc(apcs_request_t r, char *out, size_t cap) { return ser_ask(apcs_request(r), '\n', out, cap, SER_REPLY_MS); }

static void ser_log(const char *what, const char *r, int n)
{
    char hex[3 * 48 + 1] = "", txt[49] = "";
    for (int i = 0; i < n && i < 48; i++) {
        snprintf(hex + 3 * i, 4, "%02x ", (uint8_t)r[i]);
        txt[i] = r[i] >= 0x20 && r[i] < 0x7f ? r[i] : '.';
        txt[i + 1] = '\0';
    }
    ESP_LOGI(TAG, "serial: %s: %d bytes  %s  %s", what, n, txt, hex);
}

/* The adapter's own set-up (serial_adapter.h). */
static bool ser_setup(void)
{
    sa_step_t st;
    for (unsigned i = 0; sa_step(&s_ser_a, i, &st); i++) {
        if (!sa_step_applies(&s_ser_a, &st)) continue;
        bool ok;
        if (st.type & 0x80) {
            uint8_t r[sizeof(st.data)] = { 0 };
            ok = ctrl_in(st.type, st.req, st.val, st.idx, st.n, r) == st.n &&
                 (!(st.flags & SA_EQ) || !memcmp(r, st.data, st.n));
            if (ok && (st.flags & SA_VER)) s_ser_a.ver = r[0];
            if (ok && (st.flags & SA_OR)) {
                ok = ctrl_out(st.data[1], st.data[2], st.val, r[0] | st.data[0], NULL, 0);
            }
        } else {
            ok = ctrl_out(st.type, st.req, st.val, st.idx, st.n ? st.data : NULL, st.n);
        }
        if (!ok) {
            ESP_LOGW(TAG, "serial: set-up step %u (%02x %02x %04x %04x) %s", i, st.type, st.req,
                     st.val, st.idx, st.flags & SA_OPT ? "refused, carrying on" : "failed");
            if (!(st.flags & SA_OPT) || s_dev_gone) return false;
        }
    }
    return true;
}

/* Open the adapter. False with nothing claimed when it is not one of ours, or
 * the switch is off: then nothing at all is sent to it. */
static bool ser_open(const usb_device_desc_t *dd, const usb_config_desc_t *cfg)
{
    s_ser_state = UPS_SER_NONE;
    if (s_guard_level != USB_GUARD_NORMAL ||
        !sa_match(dd->idVendor, dd->idProduct, dd->bcdDevice, dd->bDeviceClass,
                  dd->bMaxPacketSize0, &s_ser_a) ||
        !sa_find((const uint8_t *)cfg, cfg->wTotalLength, &s_ser_ep)) return false;
    s_ser_maker = sa_maker(dd->idVendor);
    if (!s_ser_on) {
        ESP_LOGI(TAG, "serial: %s adapter %04x:%04x found; serial support is off",
                 s_ser_maker, dd->idVendor, dd->idProduct);
        s_ser_state = UPS_SER_OFF;
        return false;
    }
    s_ser_state = UPS_SER_FAILED;           /* until it is open */
    if (s_ser_a.chip == SA_CP210X) s_ser_a.port = s_ser_ep.iface;
    if (usb_host_interface_claim(s_client, s_dev, s_ser_ep.iface, 0) != ESP_OK) {
        ESP_LOGE(TAG, "serial: interface_claim(%u) failed", s_ser_ep.iface);
        return false;
    }
    s_hid_iface = s_ser_ep.iface;           /* what dev_close_safely() releases */
    s_intr_ep = s_intr_out_ep = 0;
    if (!ser_setup()) {
        ESP_LOGE(TAG, "serial: %04x:%04x did not take its settings", dd->idVendor, dd->idProduct);
        return false;
    }
    ESP_LOGI(TAG, "serial: %s adapter %04x:%04x open at %d 8N1, DTR %d RTS %d", s_ser_maker,
             dd->idVendor, dd->idProduct, SA_BAUD, SA_DTR, SA_RTS);
    s_ser_state = UPS_SER_SILENT;
    s_ser = true;
    s_ser_ups = false;
    s_ser_tick = 0;
    s_ser_said = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ups_data_reset(&s_data);
    s_data.vid = dd->idVendor;
    s_data.pid = dd->idProduct;
    xSemaphoreGive(s_lock);
    return true;
}

/* Not a UPS and not an adapter we open: is it another serial adapter? */
static void ser_unsupported(uint16_t vid)
{
    if (s_ser_state != UPS_SER_NONE || !sa_maker(vid)) return;
    s_ser_maker = sa_maker(vid);
    s_ser_state = UPS_SER_UNSUPPORTED;
}

/* An adapter this task did not keep open leaves with no event to say so. */
static void ser_check_left(void)
{
    uint8_t addr;
    int n = 0;
    if (s_ser_state != UPS_SER_NONE && !s_dev && !s_dev_pending && !s_enum_retry &&
        usb_host_device_addr_list_fill(1, &addr, &n) == ESP_OK && !n) s_ser_state = UPS_SER_NONE;
}

static uint8_t s_apc_miss[APCS_REQUESTS];       /* silences in a row, per reading */

/* A UPS on the other end has said who it is: it is attached from now on. */
static void ser_found(const ups_data_t *d, bool apc)
{
    ESP_LOGI(TAG, "serial: a UPS answered: %s %s", d->mfr, d->model);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_data = *d;
    s_data.attached = true;
    s_data.last_update_us = esp_timer_get_time();
    xSemaphoreGive(s_lock);
    s_ser_apc = apc;
    memset(s_apc_miss, 0, sizeof(s_apc_miss));
    s_ser_ups = true;
    s_ser_state = UPS_SER_UPS;
    s_ser_said = -1;
}

/* APC Smart signaling: "Y" is answered "SM", and only then are the readings.
 * 1 an APC, 0 silence, -1 an answer that is not an APC's. */
static int ser_look_apc(ups_data_t *d)
{
    char r[96];
    int n = ser_apc(APCS_HELLO, r, sizeof(r));
    if (n <= 0) return 0;
    if (!apcs_is_hello(r, (size_t)n)) {
        if (s_ser_said != 3 && s_ser_said != 5) ser_log("the answer to APC's hello", r, n);
        return -1;
    }
    strlcpy(d->mfr, "APC", sizeof(d->mfr));
    static const apcs_request_t ask[] = { APCS_MODEL, APCS_SERIAL, APCS_FIRMWARE };
    char *const into[] = { d->model, d->serial, d->firmware };
    const size_t room[] = { sizeof(d->model), sizeof(d->serial), sizeof(d->firmware) };
    for (int i = 0; i < 3; i++) {
        n = ser_apc(ask[i], r, sizeof(r));
        if (n <= 0 || !apcs_text(r, (size_t)n, into[i], room[i])) into[i][0] = '\0';
    }
    if (!d->model[0]) strlcpy(d->model, "Smart signaling UPS", sizeof(d->model));
    return 1;
}

/* Is there a UPS on the other end yet? Until one answers, only each language's
 * "who are you" is sent (powerpanel.h and apc_smart.h say why). CyberPower's
 * goes first: an APC not yet spoken to ignores it. */
static void ser_look(void)
{
    if (s_ser_tick++ % SER_ASK_EVERY) return;
    char r[160];
    pp_ident_t id;
    ups_data_t d;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    d = s_data;
    xSemaphoreGive(s_lock);
    int n = ser_pp(PP_WAKE, r, sizeof(r), 200);
    if (n >= 0) n = ser_pp(PP_IDENT, r, sizeof(r), SER_REPLY_MS);
    int said = n < 0 ? 1 : !n ? 2 : 3;
    if (n > 0 && pp_parse_ident(r, (size_t)n, &id)) {
        strlcpy(d.mfr, id.mfr, sizeof(d.mfr));
        strlcpy(d.model, id.model, sizeof(d.model));
        strlcpy(d.serial, id.serial, sizeof(d.serial));
        strlcpy(d.firmware, id.firmware, sizeof(d.firmware));
        pp_rating_t ra;
        n = ser_pp(PP_RATING, r, sizeof(r), SER_REPLY_MS);
        if (n > 0) ser_log("rating", r, n);
        if (n > 0 && pp_parse_rating(r, (size_t)n, &ra)) d.ups_realpower_nom = ra.watts;
        ser_found(&d, false);
        return;
    }
    /* Our own bytes back: the adapter's two data pins are joined. */
    bool echo = n > 0 && n <= 6 && memchr(r, 'P', (size_t)n) && memchr(r, '4', (size_t)n);
    int apc = n >= 0 ? ser_look_apc(&d) : 0;
    if (apc > 0) {
        ser_found(&d, true);
        return;
    }
    if (said == 2 && apc < 0) said = 5;
    s_ser_state = said == 1 ? UPS_SER_FAILED : said == 2 ? UPS_SER_SILENT
                : echo ? UPS_SER_ECHO : UPS_SER_UNKNOWN;
    if (said == s_ser_said) return;
    s_ser_said = said;
    if (said == 1) ESP_LOGW(TAG, "serial: the adapter did not take the question");
    else if (said == 2) ESP_LOGI(TAG, "serial: no answer yet; asking every %d s",
                                 SER_ASK_EVERY * POLL_INTERVAL_MS / 1000);
    else if (said == 3) ser_log(echo ? "our own question came back (a loopback, or a UPS that echoes)"
                                     : "an answer this board does not know", r, n);
}

/* A reading this model does not have is absent. Most models say "NA" to one;
 * some say nothing, so after APC_MISS_MAX silences in a row it is no longer
 * asked for, or each would cost every poll SER_REPLY_MS. */
#define APC_MISS_MAX    3

/* False when nothing came back. */
static bool ser_apc_number(apcs_request_t q, float max, float scale, float *out)
{
    char r[32];
    float v;
    *out = UPS_VALUE_ABSENT;
    if (s_apc_miss[q] >= APC_MISS_MAX) return true;
    int n = ser_apc(q, r, sizeof(r));
    if (n <= 0) { s_apc_miss[q]++; return false; }
    s_apc_miss[q] = 0;
    if (apcs_number(r, (size_t)n, max, &v)) *out = v * scale;
    return true;
}

static bool ser_poll_apc(ups_data_t *d)
{
    char r[32];
    uint8_t f;
    int n = ser_apc(APCS_STATUS, r, sizeof(r));
    if (n <= 0) return false;
    if (!apcs_status(r, (size_t)n, &f)) {
        ser_log("unreadable status", r, n);
        return false;
    }
    if (s_ser_said != 4) { ser_log("first status", r, n); s_ser_said = 4; }
    uint32_t bits = 0;
    if (f & APCS_ON_BATTERY)  bits |= UPS_STATUS_ONBATT | UPS_STATUS_DISCHARGE;
    else if (f & APCS_ONLINE) bits |= UPS_STATUS_ONLINE;
    if (f & APCS_BATTERY_LOW) bits |= UPS_STATUS_LOWBATT;
    if (f & APCS_REPLACE)     bits |= UPS_STATUS_REPLACEBATT;
    if (f & APCS_OVERLOAD)    bits |= UPS_STATUS_OVERLOAD;
    d->status = bits;
    const struct { apcs_request_t q; float max, scale; float *out; } ask[] = {
        { APCS_INPUT_V,   500,  1,  &d->input_voltage   },
        { APCS_OUTPUT_V,  500,  1,  &d->output_voltage  },
        { APCS_LOAD,      300,  1,  &d->ups_load        },
        { APCS_CHARGE,    100,  1,  &d->battery_charge  },
        { APCS_BATTERY_V, 500,  1,  &d->battery_voltage },
        { APCS_RUNTIME,   9999, 60, &d->battery_runtime },
        { APCS_FREQUENCY, 100,  1,  &d->input_frequency },
    };
    /* It gave its status, so it is there: silence on a reading loses that
     * reading, not the UPS. If it has just left, the next status says so. */
    for (size_t i = 0; i < sizeof(ask) / sizeof(ask[0]); i++) {
        if (!ser_apc_number(ask[i].q, ask[i].max, ask[i].scale, ask[i].out) && s_dev_gone) return false;
    }
    return true;
}

static bool ser_poll(ups_data_t *d)
{
    if (s_ser_apc) return ser_poll_apc(d);
    char r[160];
    pp_status_t st;
    int n = ser_pp(PP_STATUS, r, sizeof(r), SER_REPLY_MS);
    if (n <= 0) return false;
    if (!pp_parse_status(r, (size_t)n, &st)) {
        ser_log("unreadable status", r, n);
        return false;
    }
    if (s_ser_said != 4) { ser_log("first status", r, n); s_ser_said = 4; }
    uint32_t bits = (st.flags & PP_ON_BATTERY) ? (UPS_STATUS_ONBATT | UPS_STATUS_DISCHARGE)
                                               : UPS_STATUS_ONLINE;
    if (st.flags & PP_BATTERY_LOW) bits |= UPS_STATUS_LOWBATT;
    d->status          = bits;
    d->input_voltage   = st.input_voltage;
    d->output_voltage  = st.output_voltage;
    d->ups_load        = st.load;
    d->battery_charge  = st.charge;
#define OPT(v) ((v) == PP_ABSENT ? UPS_VALUE_ABSENT : (v))
    d->input_frequency = OPT(st.input_frequency);
    d->battery_voltage = OPT(st.battery_voltage);
    d->battery_runtime = OPT(st.runtime_s);
#undef OPT
    return true;
}
#else
static inline bool ser_open(const usb_device_desc_t *dd, const usb_config_desc_t *cfg) { return false; }
static inline void ser_look(void) { }
static inline void ser_unsupported(uint16_t vid) { }
static inline void ser_check_left(void) { }
static inline bool ser_poll(ups_data_t *d) { return false; }
#endif

static void read_string(uint8_t index, char *out, size_t cap)
{
    out[0] = '\0';
    if (!index) return;
    uint8_t buf[128];
    /* 0x0409 = US English. A second try when the first gets nothing: a UPS
     * just back from a port cycle can miss one, and an empty serial or model
     * changes what NUT clients key the UPS on (GitHub #5, identity_keep()). */
    int n = -1;
    for (int t = 0; t < 2 && n < 2; t++) {
        if (t) vTaskDelay(pdMS_TO_TICKS(50));
        n = ctrl_in(0x80, REQ_GET_DESCRIPTOR, (uint16_t)(0x0300 | index), 0x0409,
                    sizeof(buf), buf);
    }
    if (n < 2) return;

    /* bLength is authoritative, NOT the transfer length. We asked for 128
     * bytes; what comes back past the descriptor's own length is padding or
     * whatever was in the buffer, and decoding it produced "EC850LCD???" from
     * a CyberPower EC850LCD -- three characters of junk that then travelled
     * out through NUT's ups.model to every client. */
    size_t len = buf[0];
    if (len > (size_t)n) len = (size_t)n;

    size_t o = 0;
    for (size_t i = 2; i + 1 < len && o + 1 < cap; i += 2) {
        uint16_t ch = buf[i] | (buf[i + 1] << 8);
        /* Anything outside printable ASCII is DROPPED rather than replaced
         * with '?'. These strings end up in ups.model and on the status page,
         * where a client shows them verbatim, so a shorter honest string beats
         * a padded one. Non-Latin names are the cost, and no UPS ships one. */
        if (ch >= 0x20 && ch < 0x7F) out[o++] = (char)ch;
    }
    out[o] = '\0';
    while (o && out[o - 1] == ' ') out[--o] = '\0';   /* APC pads with spaces */
}

/* The UPS's identity, kept across re-attachments: ups_identity.h (GitHub
 * #5). The table's string variables (device.serial and the like) are kept the
 * same way, in s_str_cache, until the static pass reads them again. */
static ups_identity_t s_last_id;
static bool s_id_same;          /* this attachment is the last one's UPS */

#define STR_CACHE_N 8
typedef struct { const ups_vartab_row_t *row; char value[32]; } str_cache_t;
static EXT_RAM_BSS_ATTR str_cache_t s_str_cache[STR_CACHE_N];
static size_t s_str_cache_n;

static void identity_keep(ups_data_t *d)
{
    ups_identity_t now = { .vid = d->vid, .pid = d->pid };
    strlcpy(now.mfr, d->mfr, sizeof(now.mfr));
    strlcpy(now.model, d->model, sizeof(now.model));
    strlcpy(now.serial, d->serial, sizeof(now.serial));
    bool filled = false;
    s_id_same = ups_identity_keep(&s_last_id, &now, &filled);
    if (!s_id_same) s_str_cache_n = 0;      /* another UPS: its strings are not these */
    if (!filled) return;
    strlcpy(d->mfr, now.mfr, sizeof(d->mfr));
    strlcpy(d->model, now.model, sizeof(d->model));
    strlcpy(d->serial, now.serial, sizeof(d->serial));
    ESP_LOGW(TAG, "a USB string read failed: kept \"%s %s\" serial %s from the last attachment",
             d->mfr, d->model, d->serial);
}

/* The table's string variables: remembered as they are read, and given back
 * to the same UPS's slots when it attaches again. ups_task only. */
static void str_cache_put(const ups_vartab_row_t *row, const char *v)
{
    size_t i;
    for (i = 0; i < s_str_cache_n && s_str_cache[i].row != row; i++) { }
    if (i == s_str_cache_n) {
        if (s_str_cache_n >= STR_CACHE_N) return;
        s_str_cache_n++;
        s_str_cache[i].row = row;
    }
    strlcpy(s_str_cache[i].value, v, sizeof(s_str_cache[i].value));
}

/* Open the attached device, claim its HID interface, fetch and parse the
 * report descriptor. Returns true when the device is ready to poll. */
/* Drop the parsed map. Everything derived from it (the poll plan,
 * s_date_field, the variable slots) points into it: callers clear those too. */
static void map_free(void)
{
    /* These point into the map: none may outlive it. */
    memset(s_ctrl_field, 0, sizeof(s_ctrl_field));
    s_date_field = NULL;
    free(s_map);
    s_map = NULL;
}

/* Parse into a full-size map (11 KB), then shrink it in place to the fields
 * this UPS has: about 5.6 KB for an APC Back-UPS (86 fields), 8.9 KB for the
 * largest seen (189). The full size is needed only while parsing. PSRAM
 * where there is some, as the static map was. False if there is no memory
 * for the parse: enumerate() then fails and is retried with backoff, rather
 * than leaving the UPS attached with no fields. */
static bool map_parse(const uint8_t *desc, size_t len, uint16_t vid, uint16_t pid)
{
    map_free();
    hid_report_map_t *m = heap_caps_malloc_prefer(sizeof(*m), 2,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                  MALLOC_CAP_8BIT);
    if (!m) {
        ESP_LOGE(TAG, "no memory to read the report descriptor (%u bytes)",
                 (unsigned)sizeof(*m));
        return false;
    }
    hid_parse_report_descriptor(desc, len, m);
    hid_apply_quirks(m, vid, pid);
    size_t used = hid_map_compact(m);
    /* Shrinking keeps the block where it is; if it ever cannot, the
     * full-size one is kept and works the same. */
    hid_report_map_t *small = heap_caps_realloc(m, used, MALLOC_CAP_8BIT);
    s_map = small ? small : m;
    ESP_LOGI(TAG, "report map: %u fields, %u bytes kept of %u",
             (unsigned)s_map->count, (unsigned)(small ? used : sizeof(*m)),
             (unsigned)sizeof(*m));
    return true;
}

static bool enumerate(void)
{
    s_enum_final = false;
    s_light = LIGHT_POLL_NO;                /* the HID path below may choose it */
    s_answering_since_us = 0;
    /* The stuck-request log counts per attachment, and an in-place
     * re-enumeration (a self-powered UPS after a VBUS cycle) is one too:
     * reset here, not only on NEW_DEV, or "answered" and the gaps ran on
     * from the last attachment. */
    s_ctrl_answered = 0;
    s_ctrl_prev_us = 0;
    s_ctrl_end_us = 0;
    s_ctrl_gap_us = 0;                      /* set below, once the ID is known */
    s_ipipe_gap_us = 0;                     /* and this once the model is */
    s_ipipe_last_us = 0;
    esp_err_t oerr = usb_host_device_open(s_client, s_dev_addr, &s_dev);
    if (oerr != ESP_OK) {
        ESP_LOGE(TAG, "device_open failed: %s", esp_err_to_name(oerr));
        s_dev = NULL;
        s_enum_final = (oerr == ESP_ERR_NOT_FOUND);     /* it has gone */
        return false;
    }

    const usb_device_desc_t *dd = NULL;
    if (usb_host_get_device_descriptor(s_dev, &dd) != ESP_OK) {
        ESP_LOGE(TAG, "get_device_desc failed");
        return false;
    }
    s_ep0_mps = dd->bMaxPacketSize0 ? dd->bMaxPacketSize0 : 64;

    const usb_config_desc_t *cfg = NULL;
    if (usb_host_get_active_config_descriptor(s_dev, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "get_config_desc failed");
        return false;
    }

    ser_clear();
    if (ser_open(dd, cfg)) return true;

    if (!find_hid_interface(cfg)) {
        ESP_LOGE(TAG, "no HID interface on %04x:%04x -- not a HID Power Device?",
                 dd->idVendor, dd->idProduct);
        ser_unsupported(dd->idVendor);
        s_enum_final = true;
        return false;
    }

    choose_hid_interface();
    if (usb_host_interface_claim(s_client, s_dev, s_hid_iface, 0) != ESP_OK) {
        ESP_LOGE(TAG, "interface_claim(%u) failed", s_hid_iface);
        return false;
    }

    ups_data_t local;
    ups_data_reset(&local);
    local.vid = dd->idVendor;
    local.pid = dd->idProduct;
    /* Before the string reads, which are control requests too (NUT applies
     * it as soon as a subdriver claims the device). */
    s_ctrl_gap_us = (local.vid == 0x0764 && local.pid == 0x0501) ? 100 : 0;
    read_string(dd->iManufacturer, local.mfr, sizeof(local.mfr));
    {
        /* Read whole, then split: an APC's string runs past model[] with its
         * firmware on the end ("Back-UPS BX1600MI FW:378600G -302202G"). */
        char product[64];
        read_string(dd->iProduct, product, sizeof(product));
        ups_vars_split_model(local.vid, product, local.model, sizeof(local.model),
                             local.firmware, sizeof(local.firmware));
    }
    /* Needs the model, so it is set after the product string. Nothing
     * before it can follow an interrupt report: s_ipipe_last_us was zeroed
     * for this attachment above. */
    s_ipipe_gap_us = interrupt_gap_us(local.vid, local.pid, local.model);
    if (s_ipipe_gap_us) {
        ESP_LOGI(TAG, "%u us between the UPS's interrupt reports and the next request",
                 (unsigned)s_ipipe_gap_us);
    }
    read_string(dd->iSerialNumber, local.serial, sizeof(local.serial));
    identity_keep(&local);

    ESP_LOGI(TAG, "%04x:%04x  %s %s  serial %s",
             local.vid, local.pid, local.mfr, local.model, local.serial);
    ESP_LOGI(TAG, "heap %u free, %u low-water",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size());
    ESP_LOGI(TAG, "HID interface %u, report descriptor %u bytes",
             s_hid_iface, s_report_desc_len);

    s_legacy = false;
    s_q1 = false;
    if (local.vid == TL_VID && local.pid == TL_LEGACY_PID) {
        /* The USB guard's NO_POLL is "its name and descriptor only": the
         * legacy exchange, with its interrupt reads, is more than that, and
         * could be what crashed the board. */
        if (s_guard_level == USB_GUARD_NORMAL && !tl_enumerate(&local)) return false;
        local.attached = true;
        local.last_update_us = esp_timer_get_time();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_data = local;
        xSemaphoreGive(s_lock);
        return true;
    }

    uint16_t want = s_report_desc_len;
    if (want > REPORT_DESC_MAX) {
        ESP_LOGE(TAG, "report descriptor %u bytes exceeds buffer %d",
                 want, REPORT_DESC_MAX);
        return false;
    }

    if (!report_desc_room(want)) return false;      /* tried again, as a failed read */

    /* GET_DESCRIPTOR(Report) on the interface. */
    int n = report_desc_in(s_hid_iface, want, s_report_desc);
    /* Shorter than the HID descriptor promised is a UPS's own mistake, and
     * NUT warns and parses what came. Refusing it lost the UPS outright. */
    if (n <= 0) {
        ESP_LOGE(TAG, "report descriptor read returned %d, wanted %u", n, want);
        return false;
    }
    if (n < (int)want) {
        ESP_LOGW(TAG, "report descriptor is %d bytes, not the %u promised; using it",
                 n, want);
        s_report_desc_len = (uint16_t)n;
    }

    /* Its fingerprint, for the fleet's table of UPS models seen. */
    uint8_t sum[32];
    if (mbedtls_sha256(s_report_desc, n, sum, 0) == 0) {
        for (int i = 0; i < 8; i++) snprintf(local.desc_hash + 2 * i, 3, "%02x", sum[i]);
    }
    local.desc_len = (uint16_t)n;

    /* Dump it so it can be diffed byte-for-byte against a host capture. */
    ESP_LOGI(TAG, "---- BEGIN REPORT DESCRIPTOR (%d bytes) ----", n);
    for (int i = 0; i < n; i += 16) {
        char line[64];
        int o = 0;
        for (int j = i; j < i + 16 && j < n; j++) {
            o += snprintf(line + o, sizeof(line) - o, "%02x", s_report_desc[j]);
        }
        ESP_LOGI(TAG, "%s", line);
    }
    ESP_LOGI(TAG, "---- END REPORT DESCRIPTOR ----");

    if (!map_parse(s_report_desc, (size_t)n, local.vid, local.pid)) return false;
    /* Caps first: build_poll_plan() adds the control reports to the polling
     * set, and it can only do that once discover_caps() has resolved them.
     * The other way round the controls are found but never read back, so the
     * page shows a beeper state of zero for a UPS that answers perfectly. */
    local.caps = discover_caps();
    build_poll_plan();
    /* NUT's table and light polling are chosen by the USB strings as the UPS
     * sent them; an Eaton/MGE's model is then renamed as NUT names it, which
     * also gives the series the table's battery-voltage rows depend on. */
    char usb_model[sizeof(local.model)];
    strlcpy(usb_model, local.model, sizeof(usb_model));
    s_mge_type = ups_mge_type_default;
    {
        int sub = ups_vars_sub_for(local.vid, local.pid, local.mfr, usb_model);
        if (sub >= 0 && !strcmp(ups_vartab_subs[sub].name, "mge")) mge_name(&local);
    }
    bind_vars(local.vid, local.pid, local.mfr, usb_model);
    /* No status from HID and a USB ID that is known to carry Megatec Q1: try
     * that. Never on a UPS whose descriptor does give status, so the real HID
     * units that share these IDs stay on the HID path. */
    s_q1 = false;
    if (s_guard_level == USB_GUARD_NORMAL &&      /* not under the guard: A-B14 */
        mq_should_try(local.vid, local.pid, s_map) &&
        q1_enumerate(&local)) {
        vars_clear();               /* the HID table's rows are never read here */
        local.attached = true;
        local.last_update_us = esp_timer_get_time();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_data = local;
        xSemaphoreGive(s_lock);
        return true;
    }
    s_mb = apcmb_find_reports(s_report_desc, n, &s_mb_to, &s_mb_from);
    if (s_mb && !mb_store_get()) {
        ESP_LOGW(TAG, "APC Modbus reports found, but no memory for them: HID only");
        s_mb = false;
    }
    if (s_mb) {
        ESP_LOGI(TAG, "APC Modbus reports 0x%02x/0x%02x; requests by %s", s_mb_to, s_mb_from,
                 s_intr_out_ep ? "interrupt OUT" : "SET_REPORT");
    }

    s_light = light_poll_choose(local.vid, local.pid, usb_model,
                                s_learned, s_learned_vid, s_learned_pid);
    s_light_tick = 0;
    if (s_light != LIGHT_POLL_NO) {
        ESP_LOGI(TAG, "reading this UPS lightly (%s): %u status report(s) every poll, "
                      "the rest every %d polls",
                 s_light == LIGHT_POLL_MODEL ? "a model known to need it"
                                             : "it went quiet earlier",
                 (unsigned)s_poll_status_n, LIGHT_POLL_FULL_EVERY);
    }
    local.attached = true;
    local.last_update_us = esp_timer_get_time();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_data = local;
    s_link.light = s_light;
    xSemaphoreGive(s_lock);
    return true;
}

/* ---- M1: reading actual values ---------------------------------------- */

/* Which parsed usage feeds which member of ups_data_t.
 *
 * Collection-qualified entries must come first: Voltage means input, output or
 * battery voltage depending on the collection it sits in, and a real APC
 * reports it in all three. The lookup below takes the first entry that matches,
 * so order is behaviour, not taste. */
#define PWR HID_PAGE_POWER_DEVICE
#define BAT HID_PAGE_BATTERY_SYSTEM

typedef struct {
    uint16_t page, usage, collection;
    size_t   offset;            /* offsetof() into ups_data_t */
} value_bind_t;

static const value_bind_t s_values[] = {
    { PWR, 0x30, HID_COLL_INPUT,   offsetof(ups_data_t, input_voltage)      },
    { PWR, 0x30, HID_COLL_OUTPUT,  offsetof(ups_data_t, output_voltage)     },
    { PWR, 0x30, HID_COLL_BATTERY, offsetof(ups_data_t, battery_voltage)    },
    { PWR, 0x32, HID_COLL_INPUT,   offsetof(ups_data_t, input_frequency)    },
    { BAT, 0x66, HID_COLL_NONE,    offsetof(ups_data_t, battery_charge)     },
    { BAT, 0x68, HID_COLL_NONE,    offsetof(ups_data_t, battery_runtime)    },
    { PWR, 0x35, HID_COLL_NONE,    offsetof(ups_data_t, ups_load)           },
    { PWR, 0x34, HID_COLL_NONE,    offsetof(ups_data_t, ups_realpower)      },
    { PWR, 0x44, HID_COLL_NONE,    offsetof(ups_data_t, ups_realpower_nom)  },
    { PWR, 0x33, HID_COLL_NONE,    offsetof(ups_data_t, ups_apparentpower)  },
};
#define VALUE_COUNT (sizeof(s_values) / sizeof(s_values[0]))

/* Status flags. `invert` covers ACPresent, which is TRUE when the UPS is on
 * line power -- the opposite sense to every other flag here. Getting that
 * backwards reports OB to Home Assistant while the mains is perfectly fine,
 * which is worse than reporting nothing. */
typedef struct {
    uint16_t page, usage;
    uint32_t bit;
    bool     invert;
} status_bind_t;

static const status_bind_t s_flags[] = {
    { BAT, 0xD0, UPS_STATUS_ONLINE,       false },  /* ACPresent            */
    { BAT, 0xD0, UPS_STATUS_ONBATT,       true  },  /* ...and its negation  */
    { BAT, 0x44, UPS_STATUS_CHARGING,     false },
    { BAT, 0x45, UPS_STATUS_DISCHARGE,    false },
    { BAT, 0x42, UPS_STATUS_LOWBATT,      false },  /* BelowRemainingCapLimit */
    { BAT, 0x4B, UPS_STATUS_REPLACEBATT,  false },
    { PWR, 0x65, UPS_STATUS_OVERLOAD,     false },
};
#define FLAG_COUNT (sizeof(s_flags) / sizeof(s_flags[0]))

/* The set of Feature reports worth fetching, worked out once at enumeration so
 * the poll loop does no searching. A UPS puts its values across many reports --
 * the captured APC spreads them over 44 IDs -- and fetching all of them every
 * two seconds would be pointless traffic. */
/* Nine reports carry the readings on the captured APC, and the four controls
 * add up to four more. */
#define MAX_POLL_REPORTS 16
/* Payload bytes one feature read carries: a 64-byte packet less the ID. */
#define REPORT_BYTES_MAX 63
static uint8_t s_poll_rid[MAX_POLL_REPORTS];
static uint8_t s_poll_bytes[MAX_POLL_REPORTS];      /* <= REPORT_BYTES_MAX */
static size_t  s_poll_count;
/* Per planned report: misses in a row, answered yet (ups_task_link.h). */
static poll_health_t s_poll_health[MAX_POLL_REPORTS];
/* Which planned reports carry a status flag: the ones a light poll still
 * reads every time (link_recovery.h). */
static bool    s_poll_is_status[MAX_POLL_REPORTS];   /* s_poll_status_n: at the top */

static void note_report(const hid_field_t *f)
{
    if (!f || f->item_type != HID_ITEM_FEATURE) return;
    uint32_t need = ((uint32_t)f->bit_offset + f->bit_size + 7) / 8;
    /* A field past the end of what one read carries is not read at all,
     * rather than wrapping this byte count and reading the wrong bytes. */
    if (need > REPORT_BYTES_MAX) {
        ESP_LOGW(TAG, "report %u: a field ends at byte %u, past the %d read; skipped",
                 f->report_id, (unsigned)need, REPORT_BYTES_MAX);
        return;
    }
    for (size_t i = 0; i < s_poll_count; i++) {
        if (s_poll_rid[i] == f->report_id) {
            if (need > s_poll_bytes[i]) s_poll_bytes[i] = (uint8_t)need;
            return;
        }
    }
    if (s_poll_count >= MAX_POLL_REPORTS) return;
    s_poll_rid[s_poll_count]   = f->report_id;
    s_poll_bytes[s_poll_count] = (uint8_t)need;
    s_poll_count++;
}

/* Did a reply of `len` payload bytes carry all of this field? hid_extract()
 * reads missing bits as zero, and a zero ACPresent is "on battery": a UPS
 * answering short would have been reported as on battery with the mains up. */
static bool field_fits(const hid_field_t *f, int len)
{
    return len > 0 && ((uint32_t)f->bit_offset + f->bit_size + 7) / 8 <= (uint32_t)len;
}

/* Prefer a Feature report: that is where a UPS keeps the authoritative value.
 * An Input report of the same usage is the same datum but only arrives when the
 * device feels like sending it. */
static const hid_field_t *pick(uint16_t page, uint16_t usage, uint16_t coll)
{
    if (!s_map) return NULL;                /* a Q1 or legacy UPS has none */
    const hid_field_t *f = (coll == HID_COLL_NONE)
                         ? hid_find_typed(s_map, page, usage, HID_ITEM_FEATURE)
                         : hid_find_in(s_map, page, usage, coll);
    if (f && f->item_type != HID_ITEM_FEATURE) return NULL;
    return f;
}

static void build_poll_plan(void)
{
    s_poll_count = 0;
    memset(&s_drop, 0, sizeof(s_drop));     /* a new attachment: ask for everything */
    memset(s_poll_health, 0, sizeof(s_poll_health));
    for (size_t i = 0; i < VALUE_COUNT; i++) {
        note_report(pick(s_values[i].page, s_values[i].usage,
                         s_values[i].collection));
    }
    for (size_t i = 0; i < FLAG_COUNT; i++) {
        note_report(pick(s_flags[i].page, s_flags[i].usage, HID_COLL_NONE));
    }
    /* Controls are polled too, so the page shows what the UPS believes rather
     * than what we last asked it for. A beeper muted from the front panel
     * should show as muted here. */
    for (size_t i = 0; i < CTRL_COUNT; i++) {
        note_report(s_ctrl_field[i]);
    }
    note_report(s_date_field);

    memset(s_poll_is_status, 0, sizeof(s_poll_is_status));
    s_poll_status_n = 0;
    for (size_t k = 0; k < FLAG_COUNT; k++) {
        const hid_field_t *f = pick(s_flags[k].page, s_flags[k].usage, HID_COLL_NONE);
        if (!f) continue;
        for (size_t i = 0; i < s_poll_count; i++) {
            if (s_poll_rid[i] != f->report_id || s_poll_is_status[i]) continue;
            s_poll_is_status[i] = true;
            s_poll_status_n++;
        }
    }

    char list[96];
    int o = 0;
    for (size_t i = 0; i < s_poll_count && o < (int)sizeof(list) - 8; i++) {
        o += snprintf(list + o, sizeof(list) - o, "%s%u",
                      i ? "," : "", s_poll_rid[i]);
    }
    ESP_LOGI(TAG, "polling %u feature report(s): %s",
             (unsigned)s_poll_count, s_poll_count ? list : "(none)");
}

/* GET_REPORT(Feature, id). Returns payload bytes with the report ID stripped,
 * which is the form hid_extract expects. */
static int get_feature(uint8_t report_id, uint8_t *out, uint8_t want)
{
    /* Given up on twice in a row: not asked again. */
    if (report_is_dropped(&s_drop, report_id)) return -1;
    uint8_t buf[REPORT_BYTES_MAX + 1];
    int len = report_wire_len(report_id, want);
    if (len > (int)sizeof(buf)) len = sizeof(buf);

    int n = ctrl_in(0xA1, REQ_GET_REPORT,
                    (uint16_t)((REPORT_TYPE_FEATURE << 8) | report_id),
                    s_hid_iface, (uint16_t)len, buf);
    if (n <= 0) return -1;
    report_drop_note_answer(&s_drop, report_id);   /* cancels count only in a row */
    /* With Report IDs the device echoes the ID as byte 0 and bit offsets
     * start after it; without them there is no prefix. See report_io.h. */
    return report_payload(buf, n, report_id, out, want);
}

/* An Eaton/MGE's model, as NUT's mge-hid.c names it (GitHub #34): the USB
 * product string names the range ("Ellipse PRO"), a second string the UPS
 * points to from UPS.PowerSummary.iModel names the unit ("1600"), and NUT's
 * table turns some pairs into the name on the box ("Eaton 5S1600"). Where
 * the unit has no iModel string, NUT uses its nominal VA. The same lookup
 * gives the series, which decides whether PowerSummary's voltage is the
 * battery's (ups_vars.c).
 *
 * The model is what NUT clients key the UPS on, so it must not flip between
 * two names when one read is missed on a later attachment: the last iModel
 * read is kept for the same UPS, as identity_keep() does for the USB strings.
 * ups_task, at attach. */
static char s_mge_imodel[16];

/* The feature at a whole path: `depth` nodes, the last the field's usage. */
static const hid_field_t *mge_feature(const uint32_t *node, uint8_t depth)
{
    for (size_t k = 0; k < s_map->count; k++) {
        const hid_field_t *c = &s_map->fields[k];
        if (c->item_type == HID_ITEM_FEATURE && 
            ups_vars_path_matches(s_map, c, node, depth - 1u, node[depth - 1])) return c;
    }
    return NULL;
}

static int mge_read(const hid_field_t *f, uint8_t *pl)
{
    uint32_t need = ((uint32_t)f->bit_offset + f->bit_size + 7) / 8;
    if (need > REPORT_BYTES_MAX) return -1;
    int got = get_feature(f->report_id, pl, (uint8_t)need);
    return field_fits(f, got) ? got : -1;
}

static void mge_name(ups_data_t *d)
{
    static const uint32_t imodel_path[] = { 0x00840004, 0x00840024, 0xffff00f0 };
    /* UPS.Flow.[4].ConfigApparentPower, the ups.power.nominal row's path. */
    static const uint32_t va_path[] = { 0x00840004, 0x0084001e, 0x00ff0004, 0x00840043 };
    char im[sizeof(s_mge_imodel)] = "";
    uint8_t pl[REPORT_BYTES_MAX];
    const hid_field_t *f;
    int got;
    /* s_id_same: the same VID:PID with no USB string that disagrees. */
    bool same = s_id_same && s_mge_imodel[0];
    bool ask = s_map && s_guard_level == USB_GUARD_NORMAL;

    /* No iModel is "this unit has none" (NUT then uses the VA) only when the
     * UPS said so: no such field, or a string index of 0. A read that failed
     * is not that, or one missed read would name the unit by its VA now and
     * by its string at the next attachment. */
    bool none = ask;
    if (ask && (f = mge_feature(imodel_path, 3))) {
        none = false;
        if ((got = mge_read(f, pl)) > 0) {
            long ix = (long)hid_extract_raw(f, pl, (size_t)got);
            if (ix > 0 && ix <= 255) read_string((uint8_t)ix, im, sizeof(im));
            none = (ix == 0);
        }
    }
    if (!im[0] && same) {
        strlcpy(im, s_mge_imodel, sizeof(im));          /* as last read from this UPS */
    } else if (!im[0] && none && (f = mge_feature(va_path, 4)) && (got = mge_read(f, pl)) > 0) {
        double va = hid_extract(f, pl, (size_t)got);
        if (va >= 1 && va < 1e6) snprintf(im, sizeof(im), "%d", (int)va);
    }
    strlcpy(s_mge_imodel, im, sizeof(s_mge_imodel));

    char raw[sizeof(d->model)];
    strlcpy(raw, d->model, sizeof(raw));
    s_mge_type = ups_vars_mge_model(raw, im, d->model, sizeof(d->model));
    if (im[0]) {
        ESP_LOGI(TAG, "Eaton/MGE \"%s\" + \"%s\": model %s, series 0x%04x",
                 raw, im, d->model, (unsigned)s_mge_type);
    }
}

/* The every-poll reads' bytes (poll_values), kept so NUT's table variables
 * and status rows on the same reports use them rather than lag behind on the
 * slower rotation. A BE600M1's input.voltage stayed at 122 V through a whole
 * outage before this: the table's copy was minutes stale, the fixed one not. */
static EXT_RAM_BSS_ATTR uint8_t s_qpay[MAX_POLL_REPORTS][REPORT_BYTES_MAX];
static int     s_qgot[MAX_POLL_REPORTS];

/* This poll's bytes for report `rid`, if the every-poll set read at least
 * `need` of them; NULL otherwise. */
static const uint8_t *quick_payload(uint8_t rid, uint32_t need, int *len)
{
    for (size_t i = 0; i < s_poll_count; i++) {
        if (s_poll_rid[i] != rid) continue;
        if (s_qgot[i] <= 0 || (uint32_t)s_qgot[i] < need) return NULL;
        *len = s_qgot[i];
        return s_qpay[i];
    }
    return NULL;
}

/* ---- NUT's variable tables (ups_vartab.h) ------------------------------
 *
 * Everything beyond the handful of values above: a UPS gets the rows of the
 * NUT subdriver that claims its USB ID, each matched against its own
 * descriptor by exact path, and every one it actually has is published. They
 * are read a few reports per poll, round-robin, not all every two seconds:
 * an APC spreads its values over 40-odd report IDs. Static ones (ratings,
 * dates, names) are read once. */

#define MAX_VARS            64
#define MAX_VAR_REPORTS     48
#define VAR_READS_PER_POLL  4

typedef struct {
    const ups_vartab_row_t *row;
    const hid_field_t      *f;
    bool                    valid;
    char                    value[32];
    const hid_field_t      *fin;   /* its Input twin (same path), for events */
} var_slot_t;

static EXT_RAM_BSS_ATTR var_slot_t s_vars[MAX_VARS];
static size_t      s_var_count;             /* readers take s_lock */
static uint8_t     s_var_rid[MAX_VAR_REPORTS];
static uint8_t     s_var_bytes[MAX_VAR_REPORTS];
static bool        s_var_static_done[MAX_VAR_REPORTS];
static size_t      s_var_rcount, s_var_next;
static const char *s_var_table = "none";
static ups_vars_state_t s_var_state;       /* ups_task only */

/* APC Modbus over USB (apc_modbus.h): the readings a Smart-UPS keeps out of
 * HID, published after NUT's table so a name the table has stays the table's.
 * Cleared with the table. Only ups_task writes; readers take s_lock. */
static apcmb_sched_t   s_mbs;               /* when to ask: apc_modbus.h */
static int64_t         s_mb_sent_us;
static apcmb_reading_t s_mb_r;
static size_t          s_mb_nvars;

/* What went over the wire, for /api/modbus: no Smart-UPS with Modbus has been
 * tested here, so a tester's capture is how its replies get checked against
 * NUT's. The last MB_TRACE exchanges with their raw reply frames, the last
 * raw registers, and counters since attach. Written by ups_task under s_lock. */
#define MB_TRACE 16
enum { MBT_OK, MBT_TIMEOUT, MBT_SEND_FAILED, MBT_EXCEPTION, MBT_GONE };
typedef struct {
    uint32_t t_ms;                  /* since boot */
    uint16_t addr, count;
    uint16_t ms;                    /* request to reply, or to giving up */
    uint8_t  attempt, result, exception, foreign, other;
    uint8_t  len;                   /* bytes of frame below */
    uint8_t  frame[3 + 2 * APCMB_DYN_COUNT];
} mb_trace_t;
/* The trace and the Modbus variables (~2 KB) exist only on a board that has
 * met a Modbus UPS: allocated when one is first found (mb_store_get), kept
 * for the rest of the boot so no reader can hold a freed pointer. Readers
 * take s_lock and are bounded by s_mbt_n and s_mb_nvars, both 0 until then. */
typedef struct {
    mb_trace_t  t[MB_TRACE];
    apcmb_var_t vars[APCMB_MAX_VARS];
} mb_store_t;
static mb_store_t *s_mbx;

static bool mb_store_get(void)
{
    if (s_mbx) return true;
    mb_store_t *m = heap_caps_calloc_prefer(1, sizeof(*m), 2,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!m) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_mbx = m;
    xSemaphoreGive(s_lock);
    return true;
}
static size_t     s_mbt_next, s_mbt_n;
static struct { uint32_t req, ok, timeout, send_failed, exception, foreign; } s_mbc;
static uint16_t   s_mb_nom_raw[APCMB_NOM_COUNT], s_mb_dyn_raw[APCMB_DYN_COUNT];
static bool       s_mb_nom_have, s_mb_dyn_have;
static uint32_t   s_mb_dyn_ms;

/* NUT's ups.status (ups_nutstatus.h), from NUT's status rows for this UPS.
 * Used only when a bound row reports the power state (online/offline): a
 * partial table must never make ups.status worse than the fixed flags. */
#define MAX_ST_SLOTS    32
#define MAX_ST_REPORTS  8
static struct { const ups_st_row_t *row; const hid_field_t *f, *fin; } s_st[MAX_ST_SLOTS];
static size_t   s_st_count;
static uint8_t  s_st_rid[MAX_ST_REPORTS], s_st_bytes[MAX_ST_REPORTS];
static size_t   s_st_rcount;
static poll_health_t s_st_health[MAX_ST_REPORTS];   /* per s_st_rid */
static bool     s_st_power;                 /* a row gives online/offline */
static uint32_t s_st_bits;                  /* NUT's ups_status: persists */
static bool     s_nst_valid;                /* readers take s_lock */
static char     s_nst_status[64], s_nst_alarm[200];
static const char *s_nst_reason;
static uint32_t s_nst_bits;                 /* the tokens behind them, for SNMP's alarms */

/* Another table variable's current value, for the corrections that depend on
 * one (a CyberPower's battery.voltage on its battery.voltage.nominal). Runs in
 * ups_task, the only writer of s_vars, so it reads them without the lock. */
static bool var_lookup(void *ctx, const char *name, double *v)
{
    (void)ctx;
    for (size_t i = 0; i < s_var_count; i++) {
        if (s_vars[i].valid && !strcmp(s_vars[i].row->name, name)) {
            char *end;
            double d = strtod(s_vars[i].value, &end);
            if (end == s_vars[i].value) return false;
            *v = d;
            return true;
        }
    }
    return false;
}

static void vars_clear(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_var_count = 0;
    s_nst_valid = false;
    xSemaphoreGive(s_lock);
    s_st_count = s_st_rcount = 0;
    memset(s_st_health, 0, sizeof(s_st_health));
    s_st_power = false;
    s_st_bits = 0;
    s_var_rcount = s_var_next = 0;
    memset(s_var_static_done, 0, sizeof(s_var_static_done));
    s_var_table = "none";
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_mb_nvars = 0;
    xSemaphoreGive(s_lock);
    s_mb = false;
    apcmb_sched_init(&s_mbs);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_mbt_next = s_mbt_n = 0;
    memset(&s_mbc, 0, sizeof(s_mbc));
    s_mb_nom_have = s_mb_dyn_have = false;
    xSemaphoreGive(s_lock);
}

static void bind_vars(uint16_t vid, uint16_t pid, const char *mfr, const char *model)
{
    vars_clear();
    if (!s_map) return;
    int sub = ups_vars_sub_for(vid, pid, mfr, model);   /* NUT claims by USB strings too */
    size_t n;
    const uint16_t *list = ups_vartab_list(sub, &n);
    size_t count = 0;
    for (size_t i = 0; i < n && count < MAX_VARS; i++) {
        const ups_vartab_row_t *r = &ups_vartab_rows[list[i]];
        if (!ups_vars_row_live(s_mge_type, r)) continue;
        bool have = false;                  /* the first row a UPS has wins */
        for (size_t k = 0; k < count && !have; k++) have = !strcmp(s_vars[k].row->name, r->name);
        if (have) continue;
        const hid_field_t *f = NULL;
        for (size_t k = 0; k < s_map->count && !f; k++) {
            const hid_field_t *c = &s_map->fields[k];
            if (c->item_type == HID_ITEM_FEATURE && ups_vars_row_matches(s_map, c, r)) f = c;
        }
        if (!f) continue;
        uint32_t need = ((uint32_t)f->bit_offset + f->bit_size + 7) / 8;
        if (need > REPORT_BYTES_MAX) continue;
        size_t j;
        for (j = 0; j < s_var_rcount && s_var_rid[j] != f->report_id; j++) { }
        if (j == s_var_rcount) {
            if (s_var_rcount >= MAX_VAR_REPORTS) continue;
            s_var_rid[j] = f->report_id;
            s_var_bytes[j] = 0;
            s_var_rcount++;
        }
        if (need > s_var_bytes[j]) s_var_bytes[j] = (uint8_t)need;
        s_vars[count].row = r;
        s_vars[count].f = f;
        s_vars[count].fin = NULL;
        for (size_t k = 0; k < s_map->count; k++) {
            const hid_field_t *c = &s_map->fields[k];
            if (c->item_type == HID_ITEM_INPUT && ups_vars_row_matches(s_map, c, r)) { s_vars[count].fin = c; break; }
        }
        s_vars[count].valid = false;
        s_vars[count].value[0] = '\0';
        /* The same UPS again: its strings as last read (identity_keep). */
        for (size_t k = 0; s_id_same && r->conv == VCONV_STRINGID && k < s_str_cache_n; k++) {
            if (s_str_cache[k].row != r) continue;
            strlcpy(s_vars[count].value, s_str_cache[k].value, sizeof(s_vars[count].value));
            s_vars[count].valid = true;
        }
        count++;
    }
    /* NUT's status rows: the first path this UPS has, per row, in order. */
    size_t sn;
    const uint16_t *sl = ups_st_list(sub, &sn);
    for (size_t i = 0; i < sn && s_st_count < MAX_ST_SLOTS; i++) {
        const ups_st_row_t *r = &ups_st_rows[sl[i]];
        const hid_field_t *f = NULL;
        for (size_t k = 0; k < s_map->count && !f; k++) {
            const hid_field_t *c = &s_map->fields[k];
            if (c->item_type == HID_ITEM_FEATURE && ups_vars_st_matches(s_map, c, r)) f = c;
        }
        if (!f) continue;
        uint32_t need = ((uint32_t)f->bit_offset + f->bit_size + 7) / 8;
        if (need > REPORT_BYTES_MAX) continue;
        size_t j;
        for (j = 0; j < s_st_rcount && s_st_rid[j] != f->report_id; j++) { }
        if (j == s_st_rcount) {
            if (s_st_rcount >= MAX_ST_REPORTS) continue;
            s_st_rid[j] = f->report_id; s_st_bytes[j] = 0; s_st_rcount++;
        }
        if (need > s_st_bytes[j]) s_st_bytes[j] = (uint8_t)need;
        s_st[s_st_count].row = r;
        s_st[s_st_count].f = f;
        s_st[s_st_count].fin = NULL;
        for (size_t k = 0; k < s_map->count; k++) {
            const hid_field_t *c = &s_map->fields[k];
            if (c->item_type == HID_ITEM_INPUT && ups_vars_st_matches(s_map, c, r)) { s_st[s_st_count].fin = c; break; }
        }
        s_st_count++;
        for (size_t k = 0; k < r->nlk; k++) {
            if (r->lk[k].token == NST_ONLINE || r->lk[k].token == NST_OFFLINE) s_st_power = true;
        }
    }
    ESP_LOGI(TAG, "%u NUT status rows over %u reports%s", (unsigned)s_st_count,
             (unsigned)s_st_rcount, s_st_power ? "" : " (no power state: fixed flags kept)");
    s_var_table = sub >= 0 ? ups_vartab_subs[sub].name : "common";
    ups_vars_state_init(&s_var_state, vid, pid, var_lookup, NULL);
    s_var_state.mge_type = s_mge_type;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_var_count = count;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "%u NUT variables from NUT's %s table, over %u reports",
             (unsigned)count, s_var_table, (unsigned)s_var_rcount);
}

static void st_apply(const ups_st_row_t *r, long v);
static void nst_publish(float charge);

/* NUT subdriver corrections the fixed flags and values (page, MQTT, the
 * fallback ups.status) need too, where a bound row carries them: UGREEN's
 * 65535 "unknown" runtime, and its Discharging bit that counts only off
 * mains (ugreen-hid.c). Looked up from the bound rows, not kept. ups_task. */
static bool fix_runtime_unknown(void)
{
    for (size_t i = 0; i < s_var_count; i++)
        if (s_vars[i].row->conv == VCONV_RUNTIME_UNKNOWN) return true;
    return false;
}

static bool fix_dischrg_offline(void)
{
    for (size_t i = 0; i < s_st_count; i++) {
        const ups_st_row_t *r = s_st[i].row;
        if (r->nlk == 1 && r->lk[0].value == UPS_ST_NONZERO_OFFLINE && r->lk[0].token == NST_DISCHRG)
            return true;
    }
    return false;
}

/* Whether a report that keeps getting stuck may be dropped.
 * Never one that carries a status flag (the fixed flags or NUT's status
 * rows) or a control (shutdown, test, beeper, low-battery limit): a power
 * cut and a shutdown depend on those, and a UPS deaf to them stays on the
 * recovery ladder as before. Report ID 0 (no IDs) is the UPS's only report. */
static bool report_droppable(uint8_t rid)
{
    if (rid == 0) return false;
    for (size_t i = 0; i < s_poll_count; i++) {
        if (s_poll_rid[i] == rid && s_poll_is_status[i]) return false;
    }
    for (size_t j = 0; j < s_st_rcount; j++) {
        if (s_st_rid[j] == rid) return false;
    }
    for (size_t c = 0; c < CTRL_COUNT; c++) {
        if (s_ctrl_field[c] && s_ctrl_field[c]->report_id == rid) return false;
    }
    return true;
}

/* NUT's status rows, every poll: each value through its lookup to a token,
 * then usbhid-ups's own ups_status_set(). Not while ups_task is holding the
 * status through a post-self-test glitch (status_hold.h): the words NUT would
 * build from an all-zero read are exactly what that hold exists to stop. */
static void poll_status(float charge)
{
    if (!s_st_count || !s_st_power) return;
    /* A status report that answered before and not now leaves NUT's bits
     * from it as they were: last poll's, not this one's. Through a short gap
     * nothing new is published; past POLL_HEALTH_STALE_MISSES the status is
     * withdrawn (NUT falls back to the fixed flags, or goes stale with them),
     * rather than served as current with a fresh timestamp. */
    bool lost = false, gone = false;
    for (size_t j = 0; j < s_st_rcount; j++) {
        static uint8_t buf[REPORT_BYTES_MAX];
        int got = 0;
        const uint8_t *pl = quick_payload(s_st_rid[j], s_st_bytes[j], &got);
        if (!pl) { got = get_feature(s_st_rid[j], buf, s_st_bytes[j]); pl = buf; }
        poll_health_note(&s_st_health[j], got > 0);
        if (got <= 0) {
            lost |= poll_health_lost(&s_st_health[j]);
            gone |= poll_health_lost(&s_st_health[j]) && poll_health_stale(&s_st_health[j]);
            continue;
        }
        for (size_t k = 0; k < s_st_count; k++) {
            if (s_st[k].f->report_id != s_st_rid[j] || !field_fits(s_st[k].f, got)) continue;
            st_apply(s_st[k].row, hid_status_value(s_st[k].f, hid_extract(s_st[k].f, pl, (size_t)got)));
        }
    }
    if (gone) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_nst_valid = false;
        xSemaphoreGive(s_lock);
        return;
    }
    if (lost) return;
    nst_publish(charge);
}

/* One status row's value through its lookup, as NUT's process_boolean_info. */
static void st_apply(const ups_st_row_t *r, long v)
{
    ups_vars_st_apply(&s_st_bits, r, v);
}

/* ups_status_set() and ups_alarm_set() on the current tokens, published
 * unless the post-self-test glitch hold is on. */
static void nst_publish(float charge)
{
    char st[sizeof(s_nst_status)], al[sizeof(s_nst_alarm)];
    ups_nutstatus_string(s_st_bits, ups_valid(charge) ? (int)lroundf(charge) : -1, st, sizeof(st));
    ups_nutstatus_alarm(s_st_bits, al, sizeof(al));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_data.status_hold_since_us) {
        strlcpy(s_nst_status, st, sizeof(s_nst_status));
        strlcpy(s_nst_alarm, al, sizeof(s_nst_alarm));
        s_nst_reason = ups_nutstatus_transfer_reason(s_st_bits);
        s_nst_bits = s_st_bits;
        s_nst_valid = true;
    }
    xSemaphoreGive(s_lock);
}

/* An Input report from the interrupt pipe: every status row and table
 * variable whose Input twin is in it, updated now rather than at the next
 * poll. With Report IDs in use, byte 0 is the ID. */
static void ipipe_process(const uint8_t *d, int n)
{
    if (n <= 0 || !s_map) return;
    bool ids = false;
    for (size_t i = 0; i < s_map->count && !ids; i++) ids = s_map->fields[i].report_id != 0;
    uint8_t rid = ids ? d[0] : 0;
    const uint8_t *pl = ids ? d + 1 : d;
    int pll = ids ? n - 1 : n;
    if (pll <= 0) return;
    static uint32_t events;
    if (events++ == 0) ESP_LOGI(TAG, "interrupt pipe: first report (ID %u, %d bytes)", rid, n);
    bool st = false;
    for (size_t k = 0; k < s_st_count; k++) {
        const hid_field_t *fi = s_st[k].fin;
        if (!fi || fi->report_id != rid || !field_fits(fi, pll)) continue;
        st_apply(s_st[k].row, hid_status_value(fi, hid_extract(fi, pl, (size_t)pll)));
        st = true;
    }
    for (size_t k = 0; k < s_var_count; k++) {
        var_slot_t *sl = &s_vars[k];
        if (!sl->fin || sl->fin->report_id != rid || sl->row->conv == VCONV_STRINGID ||
            !field_fits(sl->fin, pll)) continue;
        char buf[sizeof(sl->value)];
        bool ok = ups_vars_format(&s_var_state, sl->row, sl->fin, pl, pll, buf, sizeof(buf));
        /* An "unknown" runtime withdraws the last estimate, as NUT does,
         * rather than leaving it to read as current. */
        if (!ok && sl->row->conv != VCONV_RUNTIME_UNKNOWN) continue;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        sl->valid = ok;
        if (ok) strlcpy(sl->value, buf, sizeof(sl->value));
        xSemaphoreGive(s_lock);
    }
    if (st && s_st_power) nst_publish(s_data.battery_charge);
}

/* Legacy Tripp Lite (tl_poll): output off, charge-only (bypass) and
 * calibrating have no status bit in ups_data_t, and a SMART with its output
 * off reads neither OL nor OB: status 0, which NUT served as DATA-STALE while
 * the board polled fine, and upsmon takes for a lost UPS.
 * While one is reported, NUT's own ups.status is built from all the bits, as
 * NUT's tripplite_usb says it; otherwise the usual path, as before. */
static void tl_nst_publish(uint32_t tl_status, bool stale)
{
    uint32_t nb = 0;
    if (!stale && (tl_status & (TL_ST_OFF | TL_ST_BYPASS | TL_ST_CAL))) {
        if (tl_status & TL_ST_OL)     nb |= NST(NST_ONLINE) | NST_POWER_SEEN;
        if (tl_status & TL_ST_OB)     nb |= NST(NST_OFFLINE) | NST(NST_DISCHRG) | NST_POWER_SEEN;
        if (tl_status & TL_ST_LB)     nb |= NST(NST_LOWBATT);
        if (tl_status & TL_ST_RB)     nb |= NST(NST_REPLACEBATT);
        if (tl_status & TL_ST_OVER)   nb |= NST(NST_OVERLOAD);
        if (tl_status & TL_ST_OFF)    nb |= NST(NST_OFF);
        if (tl_status & TL_ST_BYPASS) nb |= NST(NST_BYPASSAUTO);
        if (tl_status & TL_ST_CAL)    nb |= NST(NST_CAL);
    }
    char st[sizeof(s_nst_status)] = "", al[sizeof(s_nst_alarm)] = "";
    if (nb) {
        ups_nutstatus_string(nb, -1, st, sizeof(st));
        ups_nutstatus_alarm(nb, al, sizeof(al));
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_nst_valid = nb != 0;
    if (nb) {
        strlcpy(s_nst_status, st, sizeof(s_nst_status));
        strlcpy(s_nst_alarm, al, sizeof(s_nst_alarm));
        s_nst_reason = NULL;
        s_nst_bits = nb;
    }
    xSemaphoreGive(s_lock);
}

bool ups_hid_nut_status(char *status, size_t scap, char *alarm, size_t acap, const char **reason)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_nst_valid;
    if (ok) {
        strlcpy(status, s_nst_status, scap);
        strlcpy(alarm, s_nst_alarm, acap);
        *reason = s_nst_reason;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool ups_hid_nut_bits(uint32_t *bits)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_nst_valid;
    if (ok) *bits = s_nst_bits;
    xSemaphoreGive(s_lock);
    return ok;
}

/* A few more reports each poll, round-robin. Runs only in ups_task. */
static void update_slots(uint8_t rid, const uint8_t *pl, int got, bool *all_static);

static void poll_vars(void)
{
    /* Reports the every-poll set already read this time: as fresh as the
     * fixed values, and no extra USB traffic. */
    for (size_t i = 0; i < s_var_rcount; i++) {
        int got = 0;
        const uint8_t *pl = quick_payload(s_var_rid[i], s_var_bytes[i], &got);
        if (pl) update_slots(s_var_rid[i], pl, got, NULL);
    }
    int reads = 0;
    for (size_t tries = 0; reads < VAR_READS_PER_POLL && tries < s_var_rcount; tries++) {
        size_t i = s_var_next;
        s_var_next = (s_var_next + 1) % s_var_rcount;
        if (s_var_static_done[i]) continue;
        int qlen;
        if (quick_payload(s_var_rid[i], s_var_bytes[i], &qlen)) continue;   /* done above */
        static uint8_t pl[REPORT_BYTES_MAX];
        int got = get_feature(s_var_rid[i], pl, s_var_bytes[i]);
        reads++;
        bool all_static = true;
        update_slots(s_var_rid[i], pl, got, &all_static);
        if (got > 0 && all_static) s_var_static_done[i] = true;
    }
}

/* Every table variable on report `rid`, from its bytes (`got` <= 0: a failed
 * read, so they go invalid). `all_static` is cleared if any is not static, or
 * if a static one could not be read this time (a reply too short for it, or
 * its string lookup failed): the report is then read again, rather than
 * marked done with ups.mfr or battery.type missing for the whole attachment.
 * NULL means this is the every-poll path, where a string that already has a
 * value is not fetched again: strings do not change, USB reads cost. */
static void update_slots(uint8_t rid, const uint8_t *pl, int got, bool *all_static)
{
    for (size_t k = 0; k < s_var_count; k++) {
        var_slot_t *sl = &s_vars[k];
        if (sl->f->report_id != rid) continue;
        if (all_static && sl->row->poll != VPOLL_STATIC) *all_static = false;
        if (!all_static && sl->row->conv == VCONV_STRINGID && sl->valid) continue;
        char buf[sizeof(sl->value)];
        bool ok = false;
        bool fits = field_fits(sl->f, got);
        if (all_static && !fits) *all_static = false;      /* read it again */
        if (fits && sl->row->conv == VCONV_STRINGID) {
            /* A string descriptor index: fetched here, where USB is. */
            long ix = (long)hid_extract_raw(sl->f, pl, (size_t)got);
            if (ix > 0 && ix <= 255) {
                read_string((uint8_t)ix, buf, sizeof(buf));
                ok = buf[0];
                if (all_static && !ok) *all_static = false;    /* fetch it again */
            }
        } else if (fits) {
            ok = ups_vars_format(&s_var_state, sl->row, sl->f, pl, got, buf, sizeof(buf));
        }
        bool str = sl->row->conv == VCONV_STRINGID;
        if (ok && str) str_cache_put(sl->row, buf);
        /* A string the UPS has does not change: a failed read of it (a
         * report or string request it missed) keeps the last value, as
         * identity_keep() does for the USB strings (GitHub #5). */
        if (!ok && str && sl->valid) continue;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        sl->valid = ok;
        if (ok) strlcpy(sl->value, buf, sizeof(sl->value));
        xSemaphoreGive(s_lock);
    }
}

/* ---- APC Modbus over USB ----------------------------------------------
 *
 * See apc_modbus.h. A request goes out as an Output report, on the interrupt
 * OUT endpoint as libmodbus sends it, or by SET_REPORT where the interface has
 * none. The reply comes back as Input reports on the interrupt pipe, which is
 * already listening: while waiting, this takes the Modbus ones and hands every
 * other report to ipipe_process() as the main loop would.
 *
 * Bounded like tl_xfer(): NUT's 500 ms response timeout and 3 tries; when to
 * try at all is apcmb_sched_t's. A command from the page or NUT waits for
 * ups_task behind this, with a 5 s timeout, so a waiting command ends the
 * read at once (APCMB_R_YIELD) rather than queue behind three timeouts: a
 * self-test reported "timed out" and then run anyway is worse than a Modbus
 * reading two seconds late. */
static bool mb_cmd_waiting(void)
{
    return s_cmd_q && uxQueueMessagesWaiting(s_cmd_q) > 0;
}

#define MB_TIMEOUT_MS       500
#define MB_TRIES            3
#define MB_GAP_US           35000                   /* NUT's inter-frame delay */

static bool intr_out(const uint8_t *data, size_t len)
{
    usb_transfer_t *xfer = NULL;
    if (usb_host_transfer_alloc(len, 0, &xfer) != ESP_OK) return false;
    memcpy(xfer->data_buffer, data, len);
    xfer->device_handle    = s_dev;
    xfer->bEndpointAddress = s_intr_out_ep;
    xfer->num_bytes        = len;
    if (!intr_run(&s_intr_slot_out, xfer, s_intr_out_ep, MB_TIMEOUT_MS)) return false;
    bool ok = xfer->status == USB_TRANSFER_STATUS_COMPLETED;
    if (!ok && xfer_halted(xfer) && s_dev && !s_dev_gone) {
        usb_host_endpoint_flush(s_dev, s_intr_out_ep);
        usb_host_endpoint_clear(s_dev, s_intr_out_ep);
    }
    intr_slot_free(&s_intr_slot_out);
    return ok;
}

static bool mb_send(const uint8_t rep[APCMB_REPORT])
{
    if (s_intr_out_ep) return intr_out(rep, APCMB_REPORT);
    return ctrl_out(0x21, REQ_SET_REPORT, (uint16_t)((REPORT_TYPE_OUTPUT << 8) | rep[0]),
                    s_hid_iface, rep, APCMB_REPORT);
}

/* The next report off the interrupt pipe, if one has arrived; the pipe is
 * listening again before this returns. */
static int mb_take(uint8_t *buf)
{
    int n = 0;
    if (s_ipipe_ready) {
        n = s_ipipe_len;
        memcpy(buf, s_ipipe_buf, (size_t)n);
        s_ipipe_ready = false;
    }
    ipipe_kick();
    return n;
}

static void mb_record(const mb_trace_t *e)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_mbx->t[s_mbt_next] = *e;
    s_mbt_next = (s_mbt_next + 1) % MB_TRACE;
    if (s_mbt_n < MB_TRACE) s_mbt_n++;
    s_mbc.req++;
    switch (e->result) {
    case MBT_OK:          s_mbc.ok++; break;
    case MBT_TIMEOUT:     s_mbc.timeout++; break;
    case MBT_SEND_FAILED: s_mbc.send_failed++; break;
    case MBT_EXCEPTION:   s_mbc.exception++; break;
    default: break;
    }
    s_mbc.foreign += e->foreign;
    if (e->result == MBT_OK && e->addr == APCMB_NOM_ADDR) {
        for (int k = 0; k < APCMB_NOM_COUNT; k++)
            s_mb_nom_raw[k] = (uint16_t)(e->frame[3 + 2 * k] << 8 | e->frame[4 + 2 * k]);
        s_mb_nom_have = true;
    } else if (e->result == MBT_OK && e->addr == APCMB_DYN_ADDR) {
        for (int k = 0; k < APCMB_DYN_COUNT; k++)
            s_mb_dyn_raw[k] = (uint16_t)(e->frame[3 + 2 * k] << 8 | e->frame[4 + 2 * k]);
        s_mb_dyn_have = true;
        s_mb_dyn_ms = e->t_ms;
    }
    xSemaphoreGive(s_lock);
}

static apcmb_result_t mb_read(uint16_t addr, uint16_t count, uint16_t *regs, int tries)
{
    uint8_t req[APCMB_REPORT], buf[sizeof(s_ipipe_buf)];
    for (int t = 0; t < tries; t++) {
        if (!s_ipipe_on || s_dev_gone || !s_dev) return APCMB_R_FAIL;
        if (mb_cmd_waiting()) return APCMB_R_YIELD;
        int64_t gap = s_mb_sent_us + MB_GAP_US - esp_timer_get_time();
        if (gap > 0) vTaskDelay(pdMS_TO_TICKS(gap / 1000 + 1));
        mb_trace_t e = { .addr = addr, .count = count, .attempt = (uint8_t)(t + 1) };
        /* Whatever is already waiting predates this request. */
        int n;
        while ((n = mb_take(buf)) > 0) {
            if (buf[0] != s_mb_from) ipipe_process(buf, n);
            else if (e.foreign < 255) e.foreign++;
        }
        apcmb_build_read(s_mb_to, APCMB_SLAVE, addr, count, req);
        s_mb_sent_us = esp_timer_get_time();
        e.t_ms = (uint32_t)(s_mb_sent_us / 1000);
        if (!mb_send(req)) {
            e.result = MBT_SEND_FAILED;
            e.ms = (uint16_t)((esp_timer_get_time() - s_mb_sent_us) / 1000);
            mb_record(&e);
            continue;
        }

        apcmb_rx_t rx;
        apcmb_rx_init(&rx, APCMB_SLAVE, count);
        e.result = MBT_TIMEOUT;
        for (int waited = 0; waited < MB_TIMEOUT_MS && e.result == MBT_TIMEOUT; waited += 10) {
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
            if (s_dev_gone) { e.result = MBT_GONE; break; }
            if (mb_cmd_waiting()) break;    /* recorded as a timeout, then yields */
            n = mb_take(buf);
            if (n <= 0) continue;
            if (buf[0] != s_mb_from) {
                ipipe_process(buf, n);
                if (e.other < 255) e.other++;
                continue;
            }
            apcmb_rx_status_t st = apcmb_rx_feed(&rx, buf + 1, (size_t)(n - 1), regs);
            if (st == APCMB_DONE) e.result = MBT_OK;
            else if (st == APCMB_EXCEPTION) e.result = MBT_EXCEPTION;
            else if (st == APCMB_FOREIGN && e.foreign < 255) e.foreign++;
        }
        e.ms = (uint16_t)((esp_timer_get_time() - s_mb_sent_us) / 1000);
        e.exception = rx.exception;
        if (e.result == MBT_EXCEPTION) { e.frame[0] = APCMB_SLAVE; e.frame[1] = 0x83; e.frame[2] = rx.exception; e.len = 3; }
        else {
            e.len = (uint8_t)(rx.len < sizeof(e.frame) ? rx.len : sizeof(e.frame));
            memcpy(e.frame, rx.frame, e.len);
        }
        mb_record(&e);
        if (e.result == MBT_OK) return APCMB_R_OK;
        if (e.result == MBT_GONE) return APCMB_R_FAIL;
        if (e.result == MBT_EXCEPTION) {
            ESP_LOGW(TAG, "APC Modbus: read of %u+%u refused, exception %u",
                     addr, count, rx.exception);
            return APCMB_R_FAIL;            /* a retry gets the same answer */
        }
        if (mb_cmd_waiting()) return APCMB_R_YIELD;
    }
    return APCMB_R_FAIL;
}

/* Does the descriptor give this ups_data_t member a HID field? Decided by
 * the binding, not by whether a value happens to be there: one failed HID
 * read left a member empty for a poll, and Modbus then claimed it and the two
 * took turns writing it. */
static bool hid_has_value(size_t offset)
{
    for (size_t v = 0; v < VALUE_COUNT; v++) {
        if (s_values[v].offset == offset &&
            pick(s_values[v].page, s_values[v].usage, s_values[v].collection)) return true;
    }
    return false;
}

/* Fill a ups_data_t reading from Modbus, unless HID has it. */
/* The page's readings that NUT's per-vendor table can also supply. A UPS that
 * keeps a value somewhere s_values does not look (the Smart-UPS X puts its
 * battery voltage at UPS.PowerSummary.Voltage, not in a Battery collection)
 * still has it in the table, with NUT's corrections for that vendor already
 * applied: the page shows that rather than nothing. */
static const struct { size_t offset; const char *name; } s_table_members[] = {
    { offsetof(ups_data_t, battery_voltage),   "battery.voltage"       },
    { offsetof(ups_data_t, input_voltage),     "input.voltage"         },
    { offsetof(ups_data_t, input_frequency),   "input.frequency"       },
    { offsetof(ups_data_t, output_voltage),    "output.voltage"        },
    { offsetof(ups_data_t, ups_load),          "ups.load"              },
    { offsetof(ups_data_t, ups_realpower),     "ups.realpower"         },
    { offsetof(ups_data_t, ups_realpower_nom), "ups.realpower.nominal" },
    { offsetof(ups_data_t, ups_apparentpower), "ups.power"             },
};
#define TABLE_MEMBER_COUNT (sizeof(s_table_members) / sizeof(s_table_members[0]))

/* The table slot that supplies this member, if the table binds one. */
static const var_slot_t *table_slot(size_t offset)
{
    for (size_t m = 0; m < TABLE_MEMBER_COUNT; m++) {
        if (s_table_members[m].offset != offset) continue;
        for (size_t k = 0; k < s_var_count; k++) {
            if (!strcmp(s_vars[k].row->name, s_table_members[m].name)) return &s_vars[k];
        }
    }
    return NULL;
}

/* After poll_vars(): each member HID does not bind takes the table's value,
 * or none while the table's read is failing. Runs only in ups_task. */
static void table_fill(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t m = 0; m < TABLE_MEMBER_COUNT; m++) {
        size_t off = s_table_members[m].offset;
        const var_slot_t *sl = table_slot(off);
        if (!sl || hid_has_value(off)) continue;
        float *member = (float *)((char *)&s_data + off);
        char *end = NULL;
        float v = sl->valid ? strtof(sl->value, &end) : 0.0f;
        *member = (sl->valid && end != sl->value && *end == '\0') ? v : UPS_VALUE_ABSENT;
    }
    xSemaphoreGive(s_lock);
}

static void mb_field(size_t offset, double v)
{
    /* HID first, then NUT's table (as mb_publish() does for the variables),
     * then Modbus. */
    if (hid_has_value(offset) || table_slot(offset)) return;
    *(float *)((char *)&s_data + offset) = v == APCMB_ABSENT ? UPS_VALUE_ABSENT : (float)v;
}

/* The current reading, or none (`live` false), to the variable list and to
 * the ups_data_t fields HID does not fill. */
static void mb_publish(bool live)
{
    apcmb_var_t v[APCMB_MAX_VARS];
    size_t n = live ? apcmb_vars(&s_mb_r, v) : 0, keep = 0;
    for (size_t i = 0; i < n; i++) {
        bool table = false;                 /* NUT's table binds it: the table's */
        for (size_t k = 0; k < s_var_count && !table; k++) table = !strcmp(s_vars[k].row->name, v[i].name);
        if (!table) v[keep++] = v[i];
    }
    apcmb_reading_t none;
    apcmb_reading_init(&none);
    const apcmb_reading_t *r = live ? &s_mb_r : &none;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_mbx) keep = 0;
    if (keep) memcpy(s_mbx->vars, v, keep * sizeof(v[0]));
    s_mb_nvars = keep;
    mb_field(offsetof(ups_data_t, input_voltage),     r->input_voltage);
    mb_field(offsetof(ups_data_t, output_voltage),    r->output_voltage);
    mb_field(offsetof(ups_data_t, ups_load),          r->load);
    mb_field(offsetof(ups_data_t, ups_realpower),     r->realpower);
    mb_field(offsetof(ups_data_t, ups_realpower_nom), r->realpower_nominal);
    mb_field(offsetof(ups_data_t, ups_apparentpower), r->power);
    mb_field(offsetof(ups_data_t, battery_voltage),   r->battery_voltage);
    xSemaphoreGive(s_lock);
}

/* After a good HID poll: the nameplate once, then the dynamic block, as
 * apcmb_sched_t says. */
static void mb_poll(void)
{
    if (!s_mb || s_legacy || s_q1) return;
    if (!s_ipipe_on) {
        /* Modbus rides on the interrupt pipe. With the pipe given up (not
         * merely paused for a quiet spell) nothing here can be read again,
         * so what was read is withdrawn: left in place it was copied forward
         * under a fresh timestamp on every good HID poll. */
        if (s_mbs.live && !s_quiet) {
            ESP_LOGW(TAG, "APC Modbus: the interrupt endpoint is not listening; dropping its readings");
            mb_publish(false);
            s_mbs.live = false;             /* read the nameplate again if it returns */
        }
        return;
    }
    int64_t now = esp_timer_get_time();
    apcmb_step_t step = apcmb_sched_step(&s_mbs, now);
    if (step == APCMB_IDLE) return;
    uint16_t regs[APCMB_MAX_REGS];

    if (step == APCMB_PROBE) {
        apcmb_result_t r = mb_read(APCMB_NOM_ADDR, APCMB_NOM_COUNT, regs, 2);
        unsigned ev = apcmb_sched_done(&s_mbs, step, r, now);
        if (ev & APCMB_EV_HINT) {
            ESP_LOGW(TAG, "APC Modbus: no answer. For voltages, turn Modbus on in the "
                          "UPS's menu (Configuration, Modbus, Enable); trying again "
                          "every %lld min", (long long)(APCMB_RETRY_US / 60000000));
        }
        if (!(ev & APCMB_EV_UP)) return;
        apcmb_reading_init(&s_mb_r);
        apcmb_decode_nominal(regs, &s_mb_r);
        ESP_LOGI(TAG, "APC Modbus: answering, %.0f VA / %.0f W",
                 s_mb_r.power_nominal, s_mb_r.realpower_nominal);
    }

    apcmb_result_t r = mb_read(APCMB_DYN_ADDR, APCMB_DYN_COUNT, regs, MB_TRIES);
    unsigned ev = apcmb_sched_done(&s_mbs, APCMB_READ, r, now);
    if (ev & APCMB_EV_DROP) {
        ESP_LOGW(TAG, "APC Modbus: stopped answering; dropping its readings");
        mb_publish(false);
    }
    if (r != APCMB_R_OK) return;
    apcmb_decode_dynamic(regs, &s_mb_r);
    mb_publish(true);
}

/* NUT's table variables, then the APC Modbus ones after them. */
size_t ups_hid_var_count(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_var_count + s_mb_nvars;
    xSemaphoreGive(s_lock);
    return n;
}

bool ups_hid_var_get(size_t i, const char **name, char *value, size_t cap)
{
    if (!s_lock) return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (i < s_var_count && s_vars[i].valid) {
        *name = s_vars[i].row->name;        /* flash: valid for ever */
        strlcpy(value, s_vars[i].value, cap);
        ok = true;
    } else if (i >= s_var_count && i - s_var_count < s_mb_nvars) {
        *name = s_mbx->vars[i - s_var_count].name;    /* string literals */
        strlcpy(value, s_mbx->vars[i - s_var_count].value, cap);
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool ups_hid_var_find(const char *name, char *value, size_t cap)
{
    if (!s_lock) return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_var_count && !ok; i++) {
        if (s_vars[i].valid && !strcmp(s_vars[i].row->name, name)) {
            strlcpy(value, s_vars[i].value, cap);
            ok = true;
        }
    }
    for (size_t i = 0; i < s_mb_nvars && !ok; i++) {
        if (!strcmp(s_mbx->vars[i].name, name)) {
            strlcpy(value, s_mbx->vars[i].value, cap);
            ok = true;
        }
    }
    xSemaphoreGive(s_lock);
    return ok;
}

const char *ups_hid_var_table(void) { return s_var_table; }

#define J(...) do { if (n < cap) n += (size_t)snprintf(buf + n, cap - n, __VA_ARGS__); } while (0)

size_t ups_hid_modbus_json(char *buf, size_t cap)
{
    static const char *const res[] = { "ok", "timeout", "send_failed", "exception", "gone" };
    size_t n = 0;
    if (!s_lock || !cap) return 0;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    J("{\"transport\":{\"present\":%s", s_mb ? "true" : "false");
    if (s_mb) {
        J(",\"to_ups\":%u,\"from_ups\":%u,\"send\":\"%s\",\"out_ep\":%u,\"in_ep\":%u,"
          "\"in_mps\":%u,\"pipe\":%s",
          s_mb_to, s_mb_from, s_intr_out_ep ? "interrupt_out" : "set_report",
          s_intr_out_ep, s_intr_ep, s_intr_mps, s_ipipe_on ? "true" : "false");
    }
    J("},\"vid\":%u,\"pid\":%u,\"live\":%s,\"fails\":%d,\"next_try_s\":%lld,\"uptime_ms\":%lu,",
      s_data.vid, s_data.pid, s_mbs.live ? "true" : "false", s_mbs.fails,
      (long long)(s_mbs.next_us > now ? (s_mbs.next_us - now) / 1000000 : 0),
      (unsigned long)(now / 1000));
    J("\"counts\":{\"requests\":%lu,\"ok\":%lu,\"timeout\":%lu,\"send_failed\":%lu,"
      "\"exception\":%lu,\"foreign\":%lu},",
      (unsigned long)s_mbc.req, (unsigned long)s_mbc.ok, (unsigned long)s_mbc.timeout,
      (unsigned long)s_mbc.send_failed, (unsigned long)s_mbc.exception, (unsigned long)s_mbc.foreign);
    J("\"nominal_regs\":");
    if (s_mb_nom_have) J("{\"addr\":%d,\"regs\":[%u,%u]},", APCMB_NOM_ADDR, s_mb_nom_raw[0], s_mb_nom_raw[1]);
    else J("null,");
    J("\"dynamic_regs\":");
    if (s_mb_dyn_have) {
        J("{\"addr\":%d,\"t_ms\":%lu,\"regs\":[", APCMB_DYN_ADDR, (unsigned long)s_mb_dyn_ms);
        for (int k = 0; k < APCMB_DYN_COUNT; k++) J("%s%u", k ? "," : "", s_mb_dyn_raw[k]);
        J("]},");
    } else J("null,");
    J("\"vars\":{");
    for (size_t i = 0; i < s_mb_nvars; i++) J("%s\"%s\":\"%s\"", i ? "," : "", s_mbx->vars[i].name, s_mbx->vars[i].value);
    J("},\"trace\":[");
    for (size_t i = 0; i < s_mbt_n; i++) {      /* oldest first */
        const mb_trace_t *e = &s_mbx->t[(s_mbt_next + MB_TRACE - s_mbt_n + i) % MB_TRACE];
        J("%s{\"t_ms\":%lu,\"addr\":%u,\"count\":%u,\"attempt\":%u,\"result\":\"%s\","
          "\"ms\":%u,\"foreign\":%u,\"other_reports\":%u,\"reply\":\"",
          i ? "," : "", (unsigned long)e->t_ms, e->addr, e->count, e->attempt,
          e->result < 5 ? res[e->result] : "?", e->ms, e->foreign, e->other);
        for (size_t k = 0; k < e->len; k++) J("%02x", e->frame[k]);
        J("\"}");
    }
    J("]}");
    xSemaphoreGive(s_lock);
    return n < cap ? n : 0;                 /* cut short is not JSON: nothing */
}

#undef J

int ups_hid_modbus_state(void)
{
    if (!s_lock || !s_mb) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* A minute of good reads, or a UPS that is not answering: either is
     * worth a look. Not a probe still under way. */
    bool worth = s_mbc.ok >= 30 || (!s_mbs.live && s_mbc.req >= 2) || !s_ipipe_on;
    xSemaphoreGive(s_lock);
    return worth ? 2 : 1;
}

/* The writable side of the descriptor.
 *
 * Everything here is discovered, never assumed. A UPS with no Test usage gets
 * no test button, and the web UI is driven from these bits rather than from a
 * model name -- the rule the whole HID path follows (the parsing
 * must stay generic rather than hardcoding this model).
 */
typedef struct {
    uint16_t page, usage;
    uint32_t cap;
    const char *what;
} ctrl_bind_t;

static const ctrl_bind_t s_ctrls[] = {
    { HID_PAGE_POWER_DEVICE,   0x58, UPS_CAP_TEST,     "self-test" },
    { HID_PAGE_POWER_DEVICE,   0x5A, UPS_CAP_BEEPER,   "beeper" },
    { HID_PAGE_BATTERY_SYSTEM, 0x29, UPS_CAP_LOWBATT,  "low-battery limit" },
    { HID_PAGE_POWER_DEVICE,   0x57, UPS_CAP_SHUTDOWN, "delayed load shutdown" },
};
_Static_assert(sizeof(s_ctrls) / sizeof(s_ctrls[0]) == CTRL_COUNT,
               "CTRL_COUNT is declared at the top of this file and must match "
               "the table here");

/* s_ctrl_field is resolved once per attach, so a command never re-walks the
 * descriptor. */
/* The HID packed date: bits 0-4 day, 5-8 month, 9-15 year since 1980. A zero
 * field means the UPS has the usage but no value in it, which is common. */
static void decode_mfr_date(uint32_t raw, char *out, size_t cap)
{
    raw &= 0xFFFF;                       /* the field is 16 bits; bound it so
                                          * the year below cannot run away */
    unsigned day = raw & 0x1F, month = (raw >> 5) & 0x0F, year = 1980 + (raw >> 9);
    if (!raw || !day || !month || month > 12 || day > 31 || year > 2107) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%04u-%02u-%02u", year, month, day);
}

static uint32_t discover_caps(void)
{
    uint32_t caps = 0;
    /* The BATTERY's date: ManufacturerDate inside the Battery collection,
     * which is where NUT's apc-hid.c reads battery.mfr.date. Taking the first
     * one anywhere picked an APC's PowerSummary date, the UPS's own: an
     * RS 1000G reported its 2013 build date as the battery's (2014),
     * and "set battery date" wrote over the UPS's date. A UPS with no Battery
     * collection keeps the one it has, as NUT does for CyberPower. */
    s_date_field = pick(HID_PAGE_BATTERY_SYSTEM, 0x85, HID_COLL_BATTERY);
    if (!s_date_field) s_date_field = pick(HID_PAGE_BATTERY_SYSTEM, 0x85, HID_COLL_NONE);
    if (s_date_field) caps |= UPS_CAP_BATTDATE;
    char list[128];
    int o = 0;
    for (size_t i = 0; i < CTRL_COUNT; i++) {
        s_ctrl_field[i] = pick(s_ctrls[i].page, s_ctrls[i].usage, HID_COLL_NONE);
        if (!s_ctrl_field[i]) continue;
        caps |= s_ctrls[i].cap;
        o += snprintf(list + o, sizeof(list) - o, "%s%s",
                      o ? ", " : "", s_ctrls[i].what);
    }
    ESP_LOGI(TAG, "controls this UPS supports: %s", o ? list : "(none)");
    return caps;
}

static const hid_field_t *ctrl_for(uint32_t cap)
{
    for (size_t i = 0; i < CTRL_COUNT; i++) {
        if (s_ctrls[i].cap == cap) return s_ctrl_field[i];
    }
    return NULL;
}

/* SET_REPORT(Feature, id), read-modify-write.
 *
 * A report can carry several fields -- on this APC report 21 holds
 * DelayBeforeShutdown alongside its neighbours -- so writing a freshly zeroed
 * buffer would clobber them. Reading first costs one extra control transfer
 * and means a beeper command cannot set a shutdown timer by accident. */
static bool set_field(const hid_field_t *f, uint32_t value)
{
    if (!f || f->item_type != HID_ITEM_FEATURE) return false;

    size_t bytes = (size_t)((f->bit_offset + f->bit_size + 7) / 8);
    if (bytes == 0 || bytes > REPORT_BYTES_MAX) return false;

    uint8_t buf[REPORT_BYTES_MAX] = {0};
    int got = get_feature(f->report_id, buf, (uint8_t)bytes);
    if (got < (int)bytes) {
        ESP_LOGW(TAG, "report %u did not read back, refusing to write it",
                 f->report_id);
        return false;
    }

    for (uint16_t b = 0; b < f->bit_size; b++) {
        uint16_t bit = f->bit_offset + b;
        uint8_t  mask = (uint8_t)(1u << (bit % 8));
        if (value & (1u << b)) buf[bit / 8] |= mask;
        else                   buf[bit / 8] &= (uint8_t)~mask;
    }

    /* Prefixed with the ID exactly as GET_REPORT returned it, or not at all. */
    uint8_t wire[REPORT_BYTES_MAX + 1];
    int wlen = report_wire(f->report_id, buf, (int)bytes, wire);
    return ctrl_out(0x21, REQ_SET_REPORT,
                    (uint16_t)((REPORT_TYPE_FEATURE << 8) | f->report_id),
                    s_hid_iface, wire, (uint16_t)wlen);
}

/* Fetch every planned report and fill `d`. Returns true if at least one report
 * came back -- a UPS that answers nothing at all is the wedged case the VBUS
 * recovery exists for -- and the status did: a report carrying a status flag
 * that answered before and not this time makes the poll a failed one.
 *
 * `d` is the last poll's snapshot, so a member is only as fresh as its
 * report. One that stopped answering used to keep its last value forever
 * under a timestamp other reports kept fresh, and a status report gone deaf
 * kept "OL" through an outage. Now its values are dropped once it has missed
 * POLL_HEALTH_STALE_MISSES in a row, and a lost status read fails the poll,
 * so the usual FAILURES_BEFORE_RESET path invalidates and recovers.
 *
 * `full` false is a light poll (link_recovery.h): only the reports carrying a
 * status flag are read. The others are not asked, so they count neither as
 * answered nor as missed, and their members keep the last full poll's
 * values. */
static bool poll_values(ups_data_t *d, bool full)
{
    /* Static, not on the stack: 16 x 63 bytes is a fifth of ups_task's. Only
     * ups_task calls this. */
    uint8_t (*payload)[REPORT_BYTES_MAX] = s_qpay;
    int     *got = s_qgot;
    bool    any = false;

    for (size_t i = 0; i < s_poll_count; i++) {
        if (!full && !s_poll_is_status[i]) {
            got[i] = 0;                     /* not read: quick_payload() says so */
            continue;
        }
        uint8_t want = s_poll_bytes[i];
        if (want > sizeof(payload[0])) want = sizeof(payload[0]);
        got[i] = get_feature(s_poll_rid[i], payload[i], want);
        poll_health_note(&s_poll_health[i], got[i] > 0);
        if (got[i] > 0) any = true;
    }
    if (!any) return false;

    for (size_t v = 0; v < VALUE_COUNT; v++) {
        const hid_field_t *f = pick(s_values[v].page, s_values[v].usage,
                                    s_values[v].collection);
        if (!f) continue;
        for (size_t i = 0; i < s_poll_count; i++) {
            if (s_poll_rid[i] != f->report_id) continue;
            float *m = (float *)((char *)d + s_values[v].offset);
            if (field_fits(f, got[i])) {
                *m = hid_extract(f, payload[i], (size_t)got[i]);
            } else if (poll_health_stale(&s_poll_health[i])) {
                *m = UPS_VALUE_ABSENT;
            }
            break;
        }
    }
    if (lroundf(d->battery_runtime) == UPS_RUNTIME_UNKNOWN && fix_runtime_unknown()) {
        d->battery_runtime = UPS_VALUE_ABSENT;
    }

    uint32_t status = 0;
    bool saw_flag = false;
    for (size_t k = 0; k < FLAG_COUNT; k++) {
        const hid_field_t *f = pick(s_flags[k].page, s_flags[k].usage,
                                    HID_COLL_NONE);
        if (!f) continue;
        for (size_t i = 0; i < s_poll_count; i++) {
            if (s_poll_rid[i] != f->report_id) continue;
            if (poll_health_lost(&s_poll_health[i])) return false;
            if (!field_fits(f, got[i])) break;
            bool on = hid_extract(f, payload[i], (size_t)got[i]) != 0.0f;
            if (s_flags[k].invert) on = !on;
            if (on) status |= s_flags[k].bit;
            saw_flag = true;
            break;
        }
    }
    if ((status & UPS_STATUS_DISCHARGE) && (status & UPS_STATUS_ONLINE) && fix_dischrg_offline()) {
        status &= ~(uint32_t)UPS_STATUS_DISCHARGE;
    }
    /* status_hold() itself never gives up: ups_task forces a stuck hold
     * through, with a VBUS recovery, once STATUS_HOLD_US has passed (see
     * the check after this poll's result is applied). */
    if (saw_flag) {
        d->status = status_hold(status, d->status, &d->status_hold_since_us,
                                esp_timer_get_time());
    }

    if (s_date_field) {
        for (size_t i = 0; i < s_poll_count; i++) {
            if (s_poll_rid[i] != s_date_field->report_id ||
                !field_fits(s_date_field, got[i])) continue;
            decode_mfr_date(ups_f2u32(hid_extract(s_date_field, payload[i], (size_t)got[i])),
                            d->battery_mfr_date, sizeof(d->battery_mfr_date));
            break;
        }
    }

    for (size_t c = 0; c < CTRL_COUNT; c++) {
        const hid_field_t *f = s_ctrl_field[c];
        if (!f) continue;
        for (size_t i = 0; i < s_poll_count; i++) {
            if (s_poll_rid[i] != f->report_id || !field_fits(f, got[i])) continue;
            float v = hid_extract(f, payload[i], (size_t)got[i]);
            switch (s_ctrls[c].cap) {
            case UPS_CAP_TEST:    d->test_result   = ups_f2u8(v); break;
            case UPS_CAP_BEEPER:  d->beeper        = ups_f2u8(v); break;
            case UPS_CAP_LOWBATT: d->lowbatt_limit = v;          break;
            default: break;   /* the shutdown timer is not worth showing */
            }
            break;
        }
    }

    return true;
}

/* One line describing what the UPS is actually saying.
 *
 * Logged when a reading changes and as a heartbeat otherwise, rather than on
 * every poll: at a 2s interval a per-poll line is 43,000 lines a day of mostly
 * nothing, and the one line that mattered is the one nobody scrolled back far
 * enough to find. Absent values print as "-" -- a UPS not reporting a usage is
 * normal, and printing 0 for it would be a lie. */
static void log_readings(const ups_data_t *d)
{
    /* As last logged. */
    static struct { uint32_t status; float charge, runtime, in_v, batt_v, load; } prev;
    static int64_t    last_us;
    static bool       first = true;

    bool changed = first ||
        d->status != prev.status ||
        fabsf(d->battery_charge  - prev.charge)  >= 1.0f ||
        fabsf(d->battery_runtime - prev.runtime) >= 60.0f ||
        /* 3V: measured mains wanders 120<->121 all day and at 1V that logged
         * on nearly every poll. A transfer to battery shows up in the status
         * bits, which always log, so nothing important is lost by being deaf
         * to normal supply wander. */
        fabsf(d->input_voltage   - prev.in_v)   >= 3.0f ||
        /* 0.5V, not 0.1: a float charger ripples ~0.3V and at 0.1 this logged
         * on every single poll -- the exact spam this function exists to
         * avoid. A discharging battery moves far more than 0.5V. */
        fabsf(d->battery_voltage - prev.batt_v) >= 0.5f ||
        fabsf(d->ups_load        - prev.load)        >= 1.0f;

    int64_t now = esp_timer_get_time();
    if (!changed && now - last_us < 30 * 1000000LL) return;
    first = false;
    prev.status = d->status;
    prev.charge = d->battery_charge;
    prev.runtime = d->battery_runtime;
    prev.in_v = d->input_voltage;
    prev.batt_v = d->battery_voltage;
    prev.load = d->ups_load;
    last_us = now;

    char st[48];
    int o = 0;
    #define FLAG(bit, name) \
        if (d->status & (bit)) o += snprintf(st + o, sizeof(st) - o, \
                                             "%s" name, o ? "," : "")
    FLAG(UPS_STATUS_ONLINE,       "OL");
    FLAG(UPS_STATUS_ONBATT,       "OB");
    FLAG(UPS_STATUS_LOWBATT,      "LB");
    FLAG(UPS_STATUS_CHARGING,     "CHRG");
    FLAG(UPS_STATUS_DISCHARGE,    "DISCHRG");
    FLAG(UPS_STATUS_REPLACEBATT,  "RB");
    FLAG(UPS_STATUS_OVERLOAD,     "OVER");
    #undef FLAG
    if (!o) snprintf(st, sizeof(st), "(none)");

    bool est = false;
    float w = ups_power_watts(d, &est);

    char chg[12], rt[12], iv[12], bv[12], ld[12], pw[16];
    #define FMT(buf, val, spec) \
        do { if (ups_valid(val)) snprintf(buf, sizeof(buf), spec, (double)(val)); \
             else snprintf(buf, sizeof(buf), "-"); } while (0)
    FMT(chg, d->battery_charge,  "%.0f%%");
    FMT(rt,  d->battery_runtime, "%.0fs");
    FMT(iv,  d->input_voltage,   "%.1fV");
    FMT(bv,  d->battery_voltage, "%.2fV");
    FMT(ld,  d->ups_load,        "%.0f%%");
    #undef FMT
    if (ups_valid(w)) snprintf(pw, sizeof(pw), "%.0fW%s", (double)w, est ? "~" : "");
    else              snprintf(pw, sizeof(pw), "-");

    ESP_LOGI(TAG, "batt %s %s %s | in %s | load %s %s | %s",
             chg, rt, bv, iv, ld, pw, st);
}

/* A UPS that left, whose interrupt or control transfer has not come back so
 * it can be closed: since when, and how long before restarting. */
#define DEV_CLOSE_GIVE_UP_US (60LL * 1000 * 1000)
static int64_t s_close_failing_since_us;

/* ups_task's heartbeat, read by ups_hid_task_hung(). See ups_task_link.h. */
static volatile uint32_t s_task_beat_ms;

/* Set by ups_task as it starts; false when ups_hid_start() failed part way. */
static volatile bool s_task_started;

/* Is the re-read a test command owes due now?
 *
 * WHEN, and why not simply fifteen seconds after the command, which is what
 * the first fix for GitHub #26 did. A recovery drops the UPS's readings for
 * several seconds and forgets its last status. Fifteen seconds in, a UPS is
 * often still on battery for the test: NUT clients then see "on battery" go
 * stale, which upsmon reads as a UPS dying on battery. And a CyberPower
 * EC850LCD reads all-zero status for about two minutes after a test, which
 * status_hold.h rides out by holding the last good status: a recovery inside
 * that window throws the held status away and the zeros are reported as real.
 *
 * So it waits until the UPS says it is on mains with no status being held.
 * That costs nothing for the case the recovery exists for: the APC whose
 * readings froze reported "on mains, 100%" throughout, so it is re-read at
 * fifteen seconds as before. A UPS that reports its test honestly is re-read
 * once the test is over.
 *
 * Not during a quiet spell (it would start USB traffic), and it is postponed,
 * not dropped, so the outage log's flash write at the moment a test goes on
 * battery cannot cancel it. Not for a UPS that is leaving or not answering:
 * the teardown and the automatic recovery own those. */
static bool test_recover_due(int64_t now)
{
    if (!s_test_recover_at_us) return false;
    if (now >= s_test_recover_until_us) {
        s_test_recover_at_us = 0;
        return false;
    }
    if (now < s_test_recover_at_us || s_quiet) return false;
    if (!s_dev || s_dev_gone || !s_data.attached) return false;
    if (s_data.status & (UPS_STATUS_ONBATT | UPS_STATUS_DISCHARGE)) return false;
    if (s_data.status_hold_since_us) return false;
    return true;
}

static void task_beat(void)
{
    s_task_beat_ms = task_beat_stamp((uint32_t)(esp_timer_get_time() / 1000));
}

/* USB setup failures (firmware/patches/usb-enum-report.patch). ESP-IDF drops
 * a device that fails enumeration without telling this client, so a UPS that
 * does looks like one not plugged in (GitHub #24). Into the link log, and on
 * release-candidate boards a log upload (diaglog; weak, so this builds
 * without it) -- but only if the failure sticks: enum_fail_upload.h holds it
 * back 30 s and drops it if the UPS attached and didn't fail again.
 * ups_task only. */
void diaglog_request_upload(const char *reason) __attribute__((weak));

/* A finished transfer whose pointer changed under the USB driver and was put
 * back (firmware/patches/usb-urb-once.patch). The driver holds its event
 * trace from that moment; print it (crashlog; weak, so this builds without
 * it), let the trace run again, and on release-candidate boards upload the
 * log. Also, at most hourly, how many interrupt reports took more than one
 * packet, the case the snapshot watches. ups_task only. */
void crashlog_usb_trace_dump(void) __attribute__((weak));
static void usb_fault_check(void)
{
    static uint32_t seen_restored, seen_multi, seen_odd;
    static int64_t multi_logged_us;
    uint32_t restored = usb_host_urb_restored_events();
    uint32_t multi = usb_host_intr_multi_pkt_events();
    if (restored != seen_restored) {
        seen_restored = restored;
        ESP_LOGW(TAG, "USB: a finished transfer's pointer changed under the driver and was put "
                      "back (%lu since boot; %lu interrupt reports took more than one packet)",
                 (unsigned long)restored, (unsigned long)multi);
        if (crashlog_usb_trace_dump) crashlog_usb_trace_dump();
        usb_host_trace_resume();
        if (diaglog_request_upload) diaglog_request_upload("usb_fail");
    }
    /* A finished transfer whose descriptors did not read as the driver
     * expects (firmware/patches/usb-parse-soft.patch): that one transfer was
     * dropped. Same handling: print the held trace, which names the check and
     * what was read, and let it run again. */
    uint32_t odd = usb_host_parse_odd_events();
    if (odd != seen_odd) {
        seen_odd = odd;
        ESP_LOGW(TAG, "USB: a finished transfer did not read as expected and was dropped "
                      "(%lu since boot; %lu interrupt reports took more than one packet)",
                 (unsigned long)odd, (unsigned long)multi);
        if (crashlog_usb_trace_dump) crashlog_usb_trace_dump();
        usb_host_trace_resume();
        if (diaglog_request_upload) diaglog_request_upload("usb_fail");
    }
    int64_t now = esp_timer_get_time();
    if (multi != seen_multi && (multi_logged_us == 0 || now - multi_logged_us >= 3600LL * 1000000)) {
        seen_multi = multi;
        multi_logged_us = now;
        ESP_LOGI(TAG, "USB: %lu interrupt reports took more than one packet since boot",
                 (unsigned long)multi);
    }
}

static void enum_report_check(void)
{
    static uint32_t seen_conn, seen_fail;
    static efu_t upload;                    /* zeroed = efu_init() */
    usb_host_enum_report_t r;
    usb_host_enum_report(&r);
    int64_t now_us = esp_timer_get_time();
    if (r.connects != seen_conn) {
        seen_conn = r.connects;
        linklog(UPS_LL_PORT_CONN, (int32_t)(r.connects & 0x7FFF), 0);
    }
    if (r.fails != seen_fail) {
        seen_fail = r.fails;
        int32_t b = (int32_t)(((uint32_t)(uint8_t)r.status) | ((uint32_t)(r.got & 0xFFF) << 8) |
                              ((uint32_t)(r.want & 0xFFF) << 20));
        linklog(UPS_LL_ENUM_STAGE, r.stage, b);
        if (r.stage == USB_HOST_ENUM_FAIL_CANCELLED) {
            /* want holds the stage it was at when the device left */
            ESP_LOGW(TAG, "USB setup cancelled at %s: the device left; %lu failure(s) since boot",
                     usb_host_enum_stage_name((uint8_t)r.want), (unsigned long)r.fails);
        } else {
            ESP_LOGW(TAG, "USB setup failed at %s (status %d, got %u of %u bytes); %lu failure(s) since boot",
                     usb_host_enum_stage_name(r.stage), r.status, r.got, r.want, (unsigned long)r.fails);
        }
        efu_fail(&upload, r.fails, now_us);
    }
    if (efu_poll(&upload, r.fails, s_dev != NULL, now_us) && diaglog_request_upload)
        diaglog_request_upload("usb_fail");
}

static void ups_task(void *arg)
{
    s_task_started = true;
    task_beat();
    /* Enumeration is deferred until here so the UPS gets a cold start with a
     * driver already listening. On boards without a load switch this is a
     * no-op and the UPS is powered however the board wires VBUS. */
    board_vbus_set(true);
    vTaskDelay(pdMS_TO_TICKS(500));   /* let VBUS settle before enumerating */

    int64_t next_poll_us = 0;

    for (;;) {
        task_beat();
        s_ctrl_failfast = false;            /* each loop waits for a parked transfer once */
        s_loop_start_us = esp_timer_get_time();     /* and has CTRL_LOOP_BUDGET_US */

        /* Drives client_event_cb; must be called continuously. */
        usb_host_client_handle_events(s_client,
                                      pdMS_TO_TICKS(USB_CLIENT_EVENT_TIMEOUT_MS));
        enum_report_check();
        usb_fault_check();

        cmd_req_t req;
        while (s_cmd_q && xQueueReceive(s_cmd_q, &req, 0) == pdTRUE) {
            /* With a second to spare: a command takes a read and a write,
             * so one picked up at the last moment would still finish after
             * the caller had been told it timed out. */
            bool expired = !req.quiet && !req.recover &&
                           esp_timer_get_time() >= req.deadline_us - CMD_SEND_MARGIN_US;
            if (expired) {
                ESP_LOGW(TAG, "command %d: its caller stopped waiting before it could be "
                              "sent; not sending it", (int)req.cmd);
            }
            esp_err_t res = req.quiet   ? set_quiet(req.quiet_on)
                          : s_quiet     ? ESP_ERR_INVALID_STATE
                          : req.recover ? do_recover()
                          : expired     ? ESP_ERR_TIMEOUT
                          : s_dev       ? execute_cmd(&req)
                                        : ESP_ERR_INVALID_STATE;
            /* A UPS's report cache has been seen to wedge during a test (an
             * APC RS 1000G reported "on mains, 100%" for 15 minutes of a real
             * outage mid-deep-test). VBUS only powers the UPS's
             * USB interface chip, not the test itself, which its own
             * controller runs regardless -- cycling it does not interrupt
             * the test, only the USB link, forcing a fresh read after the
             * one command already known to correlate with a stale one. The
             * caller still gets the test-start result in res; do_recover()'s
             * own outcome is a bonus, not something it asked about.
             *
             * NOT AT ONCE (GitHub #26). This used to cycle VBUS the moment
             * the SET_REPORT was acknowledged. A Tripp Lite SMART1500LCDT then
             * never ran its test, and the page said "passed": its USB chip,
             * powered from VBUS, has to pass the command on to the UPS's own
             * controller, and losing power milliseconds after acknowledging
             * it plausibly loses it. So it is owed, not done: see
             * test_recover_due() for when. */
            /* Only a real command: a quiet or recover request leaves .cmd
             * at 0, which is UPS_CMD_TEST_QUICK, and every quiet spell used
             * to power-cycle the UPS link here, twice per update. */
            if (res == ESP_OK && !req.recover && !req.quiet &&
                (req.cmd == UPS_CMD_TEST_QUICK || req.cmd == UPS_CMD_TEST_DEEP)) {
                int64_t t = esp_timer_get_time();
                s_test_recover_at_us = t + TEST_RECOVER_DELAY_US;
                s_test_recover_until_us = t + TEST_RECOVER_GIVE_UP_US;
                s_test_n++;
                s_test_seen = false;
            } else if (s_test_recover_at_us && !req.recover && !req.quiet) {
                /* Any other command, accepted or not: keep the power cycle
                 * clear of it, for the reason above. */
                int64_t t = esp_timer_get_time() + TEST_RECOVER_CMD_GAP_US;
                if (t > s_test_recover_at_us) s_test_recover_at_us = t;
            }
            cmd_answer_t ans = { .seq = req.seq, .res = res };
            xQueueSend(s_cmd_done, &ans, 0);
        }
        if (!s_test_seen && s_test_n && s_data.attached &&
            ((s_data.status & (UPS_STATUS_ONBATT | UPS_STATUS_DISCHARGE)) ||
             s_data.test_result == 5)) {
            s_test_seen = true;
        }
        if (test_recover_due(esp_timer_get_time())) do_recover();

        /* Teardown for a device that vanished, done here rather than in the
         * event callback so nothing is freed underneath an in-flight transfer.
         * Ordered before the attach check so an unplug/replug faster than one
         * loop iteration still tears down before it builds up. */
        if (s_dev_gone) {
            /* A device that left completes whatever it had in flight; if a
             * parked transfer has not come back yet, try again next loop.
             *
             * Not forever. Each retry skipped polling, failure counting and
             * recovery, and the loop still answered the queue, so a teardown
             * that never completed left the page showing an attached UPS
             * with frozen readings and nothing to notice. Its readings go at
             * once; if the USB stack has not let go after
             * DEV_CLOSE_GIVE_UP_US, nothing here can make it, so restart. */
            if (s_dev && !dev_close_safely()) {
                int64_t t = esp_timer_get_time();
                if (!s_close_failing_since_us) {
                    s_close_failing_since_us = t;
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_data.attached = false;
                    invalidate_readings(&s_data);
                    s_nst_valid = false;
                    for (size_t k = 0; k < s_var_count; k++) s_vars[k].valid = false;
                    s_mb_nvars = 0;
                    xSemaphoreGive(s_lock);
                } else if (t - s_close_failing_since_us > DEV_CLOSE_GIVE_UP_US) {
                    ESP_LOGE(TAG, "the UPS left but its transfers have not come back in "
                                  "%llds: restarting", (long long)(DEV_CLOSE_GIVE_UP_US / 1000000));
                    esp_restart();
                }
                continue;
            }
            s_close_failing_since_us = 0;
            s_dev_gone = false;
            s_test_recover_at_us = 0;       /* whatever comes next is read fresh */
            if (s_dev) {
                s_dev = NULL;
                s_hid_iface = 0xFF;
            }
            if (s_port_off) {
                /* Our own port power cycle: the UPS is closed, so
                 * usb_lib_task may power the port on again. */
                if (!s_port_on_ready) {
                    s_port_on_at_us = esp_timer_get_time() + (int64_t)PORT_OFF_MS * 1000;
                    s_port_on_ready = true;
                    usb_host_lib_unblock();
                }
                s_port_cycle_wait_us = esp_timer_get_time();
            } else if (!s_gone_by_vbus) {
                s_recover_attempt = 0;      /* unplugged by hand */
            }
            /* Else our own VBUS cycle took a bus-powered UPS off. Clearing
             * the attempt count here also reset the backoff in the poll
             * section below (nothing pollable, no attempt), so a UPS that
             * enumerates but never answers was VBUS-cycled every 13-15 s for
             * ever, never backing off and never reaching attempt 2 (review
             * A-B7). Now only a good poll, or an unplug we did not cause,
             * starts it afresh. */
            s_gone_by_vbus = false;
            s_enum_retry = false;           /* nothing left to retry */
            s_enum_stuck = false;
            s_legacy = false;
            s_q1 = false;
            ser_clear();
            ser_left();
            xSemaphoreTake(s_lock, portMAX_DELAY);
            ups_data_reset(&s_data);
            xSemaphoreGive(s_lock);
            /* The map and everything derived from it, for the same reason as
             * do_recover(): the next device may have a different descriptor. */
            map_free();
            s_poll_count = 0;
            s_date_field = NULL;
            vars_clear();                   /* slots point into the map */
        }

        if (!s_dev && !s_quiet && (s_dev_pending ||
                       (s_enum_retry && esp_timer_get_time() >= s_enum_retry_at_us))) {
            s_dev_pending = false;
            s_enum_retry = false;
            if (!enumerate()) {
                linklog(UPS_LL_ENUM_FAIL, 0, 0);
                /* Enumeration talks on the control pipe too: close only once
                 * nothing is in flight. If something is, the device stays
                 * open and counts as failing polls (s_enum_stuck), so the
                 * recovery cycle takes it from there. */
                if (s_dev && dev_close_safely()) {
                    s_dev = NULL;
                    s_hid_iface = 0xFF;
                }
                s_legacy = false;
                s_q1 = false;
                ser_clear();
                if (s_dev) {
                    s_enum_stuck = true;
                } else if (!s_enum_final) {
                    ESP_LOGW(TAG, "enumeration failed; trying again in %llds",
                             (long long)(s_enum_backoff_us / 1000000));
                    s_enum_retry = true;
                    s_enum_retry_at_us = esp_timer_get_time() + s_enum_backoff_us;
                    s_enum_backoff_us *= 2;
                    if (s_enum_backoff_us > ENUM_RETRY_MAX_US) s_enum_backoff_us = ENUM_RETRY_MAX_US;
                }
            } else {
                s_enum_backoff_us = ENUM_RETRY_MIN_US;
                s_port_cycle_wait_us = 0;       /* back from our port cycle, if any */
                if (s_guard_level == USB_GUARD_NORMAL) ipipe_start();
            }
        }

        /* Our own port power cycle took the UPS off and it has not
         * enumerated again (link_recovery.h). Nothing below notices: an
         * empty port is at rest, not failing. Time spent quiet does not
         * count, since nothing is enumerated then. */
        if (s_port_cycle_wait_us) {
            int64_t t = esp_timer_get_time();
            if (s_quiet) {
                s_port_cycle_wait_us = t;
            } else if (port_cycle_lost(s_port_cycle_wait_us, t, s_dev != NULL)) {
                ESP_LOGE(TAG, "the UPS has not come back %llds after the USB port power "
                              "cycle: restarting",
                         (long long)((t - s_port_cycle_wait_us) / 1000000));
                /* Soon after boot it counts against this UPS like a hang
                 * (usb_guard.h): the guard then stops the restarts. */
                usb_guard_note_hung(&s_guard, t);
                esp_restart();
            }
        }

        /* The interrupt pipe: what arrived, then listen again. */
        if (s_ipipe_ready) {
            s_ipipe_ready = false;
            ipipe_process(s_ipipe_buf, s_ipipe_len);
        }
        ipipe_kick();

        int64_t now = esp_timer_get_time();
        if (now < next_poll_us) continue;
        next_poll_us = now + (int64_t)POLL_INTERVAL_MS * 1000;

        bool ok = false;
        bool do_vars = false;       /* a good poll: read some table variables too */
        /* An EMPTY PORT is not a failing UPS, and the difference decides
         * whether the recovery machinery below runs at all.
         *
         * Without this the counter climbed on every poll with nothing plugged
         * in, crossed FAILURES_BEFORE_RESET within seconds, and left the
         * device permanently "recovering": on a board without a load switch an
         * error logged forever, and on Rev A a load switch cycling VBUS on an empty
         * connector every few minutes for as long as it is powered. A board
         * with no UPS attached should sit quietly and wait for one. */
        const bool have_dev = (s_dev != NULL);
        /* A UPS survived its first USB_GUARD_LIVE_US: stop charging crashes
         * to it. */
        if (s_guard.live && s_live_until_us && esp_timer_get_time() > s_live_until_us) {
            s_guard.live = 0;
            s_live_until_us = 0;
        }
        /* Nothing planned to read, or the guard says hands off: idle, not
         * failing. Counting it as a failure power-cycled VBUS on a UPS that
         * had simply answered nothing we map, on a backoff, forever. */
        const bool pollable = have_dev && (s_poll_count || s_legacy || s_q1 || s_ser_ups || s_enum_stuck) &&
                              s_guard_level == USB_GUARD_NORMAL && !s_quiet;

        if (have_dev && s_ser && !s_ser_ups && !s_enum_stuck && !s_quiet &&
            s_guard_level == USB_GUARD_NORMAL) ser_look();
        ser_check_left();

        /* A light poll reads only the status reports (link_recovery.h). With
         * no status report planned there is nothing to read in between, so
         * the poll is skipped, not counted as one that failed. */
        bool full = true;
        if (pollable && s_light != LIGHT_POLL_NO && !s_legacy && !s_q1 && !s_ser && !s_enum_stuck) {
            full = light_poll_full(s_light_tick++);
            if (!full && !s_poll_status_n) continue;
        }

        ups_data_t fresh;
        float prev_runtime = UPS_VALUE_ABSENT;
        if (pollable) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            fresh = s_data;                 /* keep identity and link state */
            xSemaphoreGive(s_lock);
            prev_runtime = fresh.battery_runtime;
            ok = s_enum_stuck ? false
               : s_legacy     ? tl_poll(&fresh)
               : s_ser_ups    ? ser_poll(&fresh)
               : s_q1         ? q1_poll(&fresh) : poll_values(&fresh, full);
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!have_dev) {
            /* Nothing to talk to. Hold the counters at rest so an empty port
             * accumulates no fault and the recovery below stays idle; the
             * disconnect teardown has already invalidated the readings. */
            s_data.poll_failures = 0;
        } else if (!pollable) {
            s_data.poll_failures = 0;       /* attached, identity kept */
        } else if (ok) {
            /* Copy readings back; identity and counters stay authoritative
             * here, not in the snapshot the poll worked on. */
            fresh.attached       = true;
            fresh.poll_failures  = 0;
            fresh.last_update_us = esp_timer_get_time();
            if (fresh.battery_runtime != UPS_VALUE_ABSENT &&
                (fresh.runtime_changed_us == 0 ||
                 fabsf(fresh.battery_runtime - prev_runtime) >= 1.0f)) {
                fresh.runtime_changed_us = fresh.last_update_us;
            }
            s_data = fresh;
            do_vars = true;
            if (!s_answering_since_us) s_answering_since_us = fresh.last_update_us;
            if (s_recover_attempt) {
                s_link.came_back++;
                linklog(UPS_LL_BACK, (int32_t)s_recover_attempt, 0);
                ESP_LOGI(TAG, "UPS answering again after %u recovery attempt(s)",
                         (unsigned)s_recover_attempt);
                s_recover_attempt = 0;
            }
        } else {
            s_data.poll_failures++;
            if (s_data.poll_failures == FAILURES_BEFORE_RESET && s_answering_since_us) {
                /* It answered, then stopped: the case light polling is for.
                 * From the next enumeration (the recovery below makes one)
                 * this USB ID is read lightly until restart. */
                int64_t ran = esp_timer_get_time() - s_answering_since_us;
                s_answering_since_us = 0;
                s_link.went_quiet++;
                linklog(UPS_LL_QUIET, (int32_t)(ran / 1000000), secs_since(s_ipipe_last_us));
                s_link.last_answered_s = (uint32_t)(ran / 1000000);
                s_link.last_quiet_s = (uint32_t)(esp_timer_get_time() / 1000000);
                ESP_LOGW(TAG, "UPS stopped answering after answering for %llds%s",
                         (long long)(ran / 1000000),
                         s_light == LIGHT_POLL_NO ? "; it will be read lightly from now on" : "");
                if (s_light == LIGHT_POLL_NO) {
                    s_learned = true;
                    s_learned_vid = s_data.vid;
                    s_learned_pid = s_data.pid;
                }
            }
            if (s_data.poll_failures >= FAILURES_BEFORE_RESET) {
                if (s_data.attached) {
                    ESP_LOGW(TAG, "%u consecutive poll failures, dropping the "
                                  "readings rather than serving stale ones",
                             (unsigned)s_data.poll_failures);
                }
                s_data.attached = false;
                invalidate_readings(&s_data);
                /* NUT's status and table values too. They are rebuilt by the
                 * next good poll; left alone they kept NUT answering "OL"
                 * for a UPS that had stopped talking, through a power cut. */
                s_nst_valid = false;
                for (size_t k = 0; k < s_var_count; k++) s_vars[k].valid = false;
                s_mb_nvars = 0;
                s_mbs.live = false;         /* read the nameplate again */
            }
        }
        uint32_t failures = s_data.poll_failures;
        xSemaphoreGive(s_lock);
        if (do_vars) {                      /* each takes s_lock itself */
            log_readings(&fresh);           /* the console is slow: never under s_lock */
            poll_status(s_data.battery_charge);
            if (full) poll_vars();          /* a light poll: status only */
            table_fill();
            if (full) mb_poll();
        }

        if (ok || (!pollable && !s_recover_attempt)) {
            /* A good poll, or nothing to poll: either way the next UPS to
             * misbehave starts from a fresh backoff rather than inheriting
             * one from a device that is no longer there. Not while the port
             * is empty only because a recovery took the UPS off it: a UPS
             * that comes back still deaf would be port-cycled every 20 s
             * for good, never backing off. A real unplug clears
             * s_recover_attempt (the DEV_GONE teardown). */
            s_recovery_backoff_us = RECOVERY_BACKOFF_MIN_US;
            s_next_recovery_us = 0;
        } else if (failures >= FAILURES_BEFORE_RESET) {
            int64_t t = esp_timer_get_time();
            if (t >= s_next_recovery_us) {
                ESP_LOGW(TAG, "UPS unresponsive, attempting recovery "
                              "(next attempt in %llds)",
                         (long long)(s_recovery_backoff_us / 1000000));
                /* Directly, not ups_hid_recover(): this IS ups_task, and the
                 * public entry point queues work for this task to do. Calling
                 * it here would block waiting for a queue only this task
                 * drains. From the second attempt in a row, a UPS that
                 * stays connected through the VBUS cycle gets the host port
                 * power-cycled (link_recovery.h). */
                s_recover_attempt++;
                linklog(UPS_LL_RECOVER, (int32_t)s_recover_attempt, secs_since(s_ipipe_last_us));
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_link.recoveries++;
                xSemaphoreGive(s_lock);
                do_recover_ex(recover_use_port_cycle(s_recover_attempt));
                s_next_recovery_us = t + s_recovery_backoff_us;
                s_recovery_backoff_us *= 2;
                if (s_recovery_backoff_us > RECOVERY_BACKOFF_MAX_US) {
                    s_recovery_backoff_us = RECOVERY_BACKOFF_MAX_US;
                }
            }
        }

        /* The poll itself succeeded -- this is not the unresponsive case
         * above -- but the status has read all-zero, held rather than
         * reported, for longer than a post-test glitch should ever run.
         * Force it through with the same VBUS recovery used for a wedged
         * link, on the chance a fresh enumeration clears whatever cached the
         * stale report. */
        if (ok && fresh.status_hold_since_us != 0 &&
            now - fresh.status_hold_since_us >= STATUS_HOLD_US) {
            ESP_LOGW(TAG, "UPS status has read all-zero for over %llds "
                          "despite good polls, forcing a VBUS recovery",
                     (long long)(STATUS_HOLD_US / 1000000));
            do_recover();
        }
    }
}

esp_err_t ups_hid_start(void)
{
    /* Data first, lock second: ups_hid_get() treats a NULL lock as "not
     * started", so once the lock exists the data behind it must be valid. */
    ups_data_reset(&s_data);
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    map_free();
    /* Vendor-page usages NUT's tables read: kept by the parser, the rest of
     * a vendor page dropped. */
    hid_parser_keep_vendor(ups_vartab_vendor_usages, ups_vartab_vendor_usage_count);

    s_ctrl_done = xSemaphoreCreateBinary();
    if (!s_ctrl_done) return ESP_ERR_NO_MEM;

    s_quiet_lock = xSemaphoreCreateMutex();
    s_call_lock  = xSemaphoreCreateMutex();
    if (!s_quiet_lock || !s_call_lock) return ESP_ERR_NO_MEM;
    s_cmd_q    = xQueueCreate(CMD_Q_DEPTH, sizeof(cmd_req_t));
    s_cmd_done = xQueueCreate(CMD_DONE_DEPTH, sizeof(cmd_answer_t));
    if (!s_cmd_q || !s_cmd_done) return ESP_ERR_NO_MEM;

    esp_reset_reason_t rr = esp_reset_reason();
    bool crashed = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT ||
                   rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT;
    s_guard_level = usb_guard_boot(&s_guard, crashed);
    if (s_guard_level == USB_GUARD_USB_OFF) {
        board_vbus_set(false);
        ESP_LOGE(TAG, "the UPS crashed this board %u times in a row: USB is OFF "
                      "until a clean restart", s_guard.crashes);
        return ESP_OK;              /* no USB host; the rest of the board runs */
    }
    if (s_guard_level == USB_GUARD_NO_POLL) {
        ESP_LOGE(TAG, "the UPS crashed this board %u times in a row: reading its "
                      "name and descriptor only, not polling it", s_guard.crashes);
    }

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 3 KB. 2 KB held for a UPS plugged in directly (~1 KB deepest, v0.08
     * memdiag), but overflowed on every boot of the hub build: enumerating a
     * hub and low-speed devices behind it runs deeper on this task
     * ("stack overflow in task usb_lib"). Rev B
     * supports a UPS behind a hub too, so every board keeps 3 KB. */
    if (xTaskCreate(usb_lib_task, "usb_lib", 3072, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    const usb_host_client_config_t client_cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    err = usb_host_client_register(&client_cfg, &s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "client_register failed: %s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreate(ups_task, "ups_hid", 5120, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB host started, waiting for a UPS");
    return ESP_OK;
}

void ups_hid_test_seen(uint16_t *n, bool *seen)
{
    *n = s_test_n;
    *seen = s_test_seen;
}

void ups_hid_get(ups_data_t *out)
{
    /* Callers start before this component does -- the web UI and the display
     * both come up ahead of ups_hid_start() in app_main, and the display's
     * first refresh used to take a lock that did not exist yet and abort.
     * Before start there is no UPS and nothing measured, so say exactly that. */
    if (!s_lock) {
        ups_data_reset(out);
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out, &s_data, sizeof(*out));
    xSemaphoreGive(s_lock);
}

/* Commands run on the polling task, never on the caller's.
 *
 * ctrl_in and ctrl_out both pump usb_host_client_handle_events, and that pump
 * belongs to one task. A command arriving from the web server's task would be
 * a second pumper on the same client -- so requests are queued, the poll loop
 * executes them between polls, and the caller waits for the result. */
static uint32_t cap_for_cmd(ups_cmd_t c)
{
    switch (c) {
    case UPS_CMD_TEST_QUICK:
    case UPS_CMD_TEST_DEEP:
    case UPS_CMD_TEST_ABORT:      return UPS_CAP_TEST;
    case UPS_CMD_BEEPER_DISABLE:
    case UPS_CMD_BEEPER_ENABLE:
    case UPS_CMD_BEEPER_MUTE:     return UPS_CAP_BEEPER;
    case UPS_CMD_LOWBATT_LIMIT:   return UPS_CAP_LOWBATT;
    case UPS_CMD_LOAD_OFF:        return UPS_CAP_SHUTDOWN;
    case UPS_CMD_BATTERY_DATE:    return UPS_CAP_BATTDATE;
    }
    return 0;
}

static esp_err_t execute_cmd(const cmd_req_t *r)
{
    uint32_t cap = cap_for_cmd(r->cmd);
    const hid_field_t *f = (cap == UPS_CAP_BATTDATE) ? s_date_field : ctrl_for(cap);
    if (!f) return ESP_ERR_NOT_SUPPORTED;

    uint32_t v;
    switch (r->cmd) {
    case UPS_CMD_TEST_QUICK:      v = UPS_TEST_CMD_QUICK;      break;
    case UPS_CMD_TEST_DEEP:       v = UPS_TEST_CMD_DEEP;       break;
    case UPS_CMD_TEST_ABORT:      v = UPS_TEST_CMD_ABORT;      break;
    case UPS_CMD_BEEPER_DISABLE:  v = UPS_BEEPER_DISABLED; break;
    case UPS_CMD_BEEPER_ENABLE:   v = UPS_BEEPER_ENABLED;  break;
    case UPS_CMD_BEEPER_MUTE:     v = UPS_BEEPER_MUTED;    break;
    case UPS_CMD_BATTERY_DATE: {
        /* A packed date, not a quantity: no physical range applies. */
        int32_t hi = (f->bit_size >= 32) ? INT32_MAX : (int32_t)((1u << f->bit_size) - 1);
        if (r->arg < 0)  return ESP_ERR_INVALID_ARG;
        v = (uint32_t)(r->arg > hi ? hi : r->arg);
        break;
    }
    case UPS_CMD_LOWBATT_LIMIT:
    case UPS_CMD_LOAD_OFF: {
        /* The argument is physical (percent, seconds); the UPS may count in
         * something else. Every CyberPower captured declares its shutdown
         * delay in minutes logically and seconds physically, and this used to
         * write the seconds raw: the page's "60 seconds first" meant an HOUR.
         * A delay rounds UP, never sooner than asked. Too big for the field
         * clamps to the field's maximum: later, the safe direction for a
         * shutdown timer, rather than wrapping into something sooner. */
        if (r->arg < 0) return ESP_ERR_INVALID_ARG;
        bool up = (r->cmd == UPS_CMD_LOAD_OFF);
        if (!hid_to_raw(f, (double)r->arg, up, &v)) {
            v = (f->bit_size >= 32) ? UINT32_MAX : (uint32_t)((1ull << f->bit_size) - 1);
            if (f->is_signed) v >>= 1;          /* largest positive value */
        }
        if (f->has_phys) {
            ESP_LOGI(TAG, "command %d: %ld physical -> %lu raw (x%.3g%+.3g)",
                     (int)r->cmd, (long)r->arg, (unsigned long)v,
                     (double)f->phys_scale, (double)f->phys_offset);
        }
        break;
    }
    default: return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "command %d -> report %u = %lu",
             (int)r->cmd, f->report_id, (unsigned long)v);
    return set_field(f, v) ? ESP_OK : ESP_FAIL;
}

/* Is this argument meaningful, as opposed to merely representable?
 *
 * execute_cmd() already clamps to the width of the descriptor's field, which
 * stops a value wrapping into a different meaning. That is not the same check:
 * a field being wide enough to hold 255 does not make 255 a battery
 * percentage. Both commands that take a human-meaningful argument are
 * reachable from the network -- the NUT server accepts
 * SET VAR battery.charge.low from a client on 3493 that has the board's login --
 * and that variable is
 * what decides when the UPS tells the machines it protects to shut down.
 * Setting it to 0 means it may never warn them; clamping 9999 to 255 means it
 * warns immediately and forever.
 *
 * The date rules deliberately mirror decode_mfr_date(), so a value this
 * accepts is one the firmware can read back. */
static bool arg_is_sane(ups_cmd_t cmd, int32_t arg)
{
    switch (cmd) {
    case UPS_CMD_LOWBATT_LIMIT:
        return arg >= 0 && arg <= 100;              /* a percentage */
    case UPS_CMD_LOAD_OFF:
        return arg >= 0;                            /* seconds of delay */
    case UPS_CMD_BATTERY_DATE: {
        if (arg <= 0 || arg > 0xFFFF) return false; /* the field is 16 bits */
        unsigned day = (unsigned)arg & 0x1F;
        unsigned mon = ((unsigned)arg >> 5) & 0x0F;
        unsigned yr  = 1980 + ((unsigned)arg >> 9);
        return day >= 1 && day <= 31 && mon >= 1 && mon <= 12 && yr <= 2107;
    }
    default:
        return true;                                /* takes no argument */
    }
}

/* cmd_await()'s receive step: the next answer, until the caller's deadline. */
typedef struct { TickType_t start, wait; } answer_wait_t;

static bool answer_recv(void *ctx, cmd_answer_t *a)
{
    answer_wait_t *w = ctx;
    TickType_t spent = xTaskGetTickCount() - w->start;
    if (spent > w->wait) return false;
    return xQueueReceive(s_cmd_done, a, w->wait - spent) == pdTRUE;
}

/* Hand a request to ups_task and wait for its answer. One caller at a time,
 * and every request numbered: a web command, a NUT INSTCMD and a quiet spell
 * for a flash write share s_cmd_done, and a request that timed out is still
 * answered later. Resetting the queue first was not enough: the late answer
 * could arrive after the reset and be taken as the next caller's (see
 * ups_task_link.h). True if our own answer came; *res is then ups_task's. */
static bool send_and_await(cmd_req_t *r, TickType_t send_wait, TickType_t answer_wait,
                           esp_err_t *res)
{
    bool answered = false;
    int got = ESP_ERR_TIMEOUT;
    xSemaphoreTake(s_call_lock, portMAX_DELAY);
    r->seq = cmd_seq_next(&s_cmd_seq);
    xQueueReset(s_cmd_done);                /* only late answers can be there */
    /* No later than the caller's own: the answer wait starts after the send. */
    r->deadline_us = esp_timer_get_time() + (int64_t)answer_wait * portTICK_PERIOD_MS * 1000;
    if (xQueueSend(s_cmd_q, r, send_wait) == pdTRUE) {
        answer_wait_t w = { .start = xTaskGetTickCount(), .wait = answer_wait };
        answered = cmd_await(r->seq, answer_recv, &w, &got);
    }
    xSemaphoreGive(s_call_lock);
    *res = answered ? (esp_err_t)got : ESP_ERR_TIMEOUT;
    return answered;
}

static esp_err_t call_task(cmd_req_t *r, TickType_t send_wait, TickType_t answer_wait)
{
    esp_err_t res;
    send_and_await(r, send_wait, answer_wait, &res);
    return res;
}

esp_err_t ups_hid_command(ups_cmd_t cmd, int32_t arg)
{
    if (!s_cmd_q) return ESP_ERR_INVALID_STATE;
    if (!arg_is_sane(cmd, arg)) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool attached = s_data.attached;
    uint32_t caps = s_data.caps;
    float charge = s_data.battery_charge;
    xSemaphoreGive(s_lock);

    if (!attached) return ESP_ERR_INVALID_STATE;
    if (!(caps & cap_for_cmd(cmd))) return ESP_ERR_NOT_SUPPORTED;
    /* ESP_ERR_NOT_ALLOWED: the UPS could do it, but not now. */
    if (cmd == UPS_CMD_TEST_DEEP && !deep_test_allowed(ups_valid(charge), charge))
        return ESP_ERR_NOT_ALLOWED;

    cmd_req_t r = { .cmd = cmd, .arg = arg };
    return call_task(&r, pdMS_TO_TICKS(100), pdMS_TO_TICKS(5000));
}

/* The length is s_data.desc_len, under s_lock: set only once enumerate() has
 * the whole descriptor, cleared by every teardown (ups_data_reset) before the
 * buffer can be refilled. It used to read s_dev and s_report_desc_len with no
 * lock, and s_dev is set on enumerate()'s first line while the buffer still
 * holds the last UPS's bytes and s_report_desc_len survives a detach, so a
 * capture taken during a re-enumeration mixed two descriptors. The caller
 * gets a copy, made under the lock, so a replug cannot change it. */
size_t ups_hid_report_descriptor(uint8_t **out)
{
    if (out) *out = NULL;
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t len = s_data.desc_len;
    if (len && out) {
        *out = malloc(len);
        if (*out) memcpy(*out, s_report_desc, len);
        else len = 0;
    }
    xSemaphoreGive(s_lock);
    return len;
}

/* Power the host port off, as if the cable were pulled (link_recovery.h).
 * ups_task only, from do_recover_ex(). The UPS disconnects; its DEV_GONE
 * teardown in ups_task closes it as for any unplug, then marks the port
 * ready and usb_lib_task powers it on PORT_OFF_MS later. ESP-IDF's own
 * sudden-disconnect test (test_usb_host_plugging.c) does the same, in that
 * order. False if the port could not be powered off, or the UPS did not
 * leave: the caller then re-enumerates in place as before. */
static bool port_cycle_start(void)
{
    /* NOTHING OF OURS MAY BE ON THE WIRE WHEN THE PORT GOES OFF.
     *
     * v0.20.1 crashed a customer's APC Back-UPS BX1600MI board about five
     * minutes after boot, exactly when this UPS goes quiet and the second
     * recovery powers the port off: assert(buffer_to_parse->urb != NULL) in
     * ESP-IDF's hcd_dwc.c _buffer_parse, from the channel interrupt. Turning
     * the port off masks the channel interrupts (usb_dwc_hal_port_deinit), the
     * disconnect then flushes every pipe without halting its channel, and a
     * channel that was still running reports late, against a buffer already
     * flushed. A deaf UPS leaves exactly that behind: a control transfer
     * parked (see s_ctrl_parked), retried by the hardware for as long as the
     * UPS keeps NAKing. ESP-IDF's own power-off tests never do this at low
     * speed. A healthy UPS finishes its transfers in milliseconds, which is
     * why 31 forced cycles in testing never crashed.
     *
     * So the standing interrupt transfer is cancelled first, while the port
     * can still halt its channel properly, and a parked control transfer must
     * have come back. If one has not, the port stays on and the caller
     * re-enumerates in place, as before v0.20. */
    bool ipipe_ok = ipipe_stop();
    bool ctrl_ok = ipipe_ok && ctrl_reclaim(PORT_CYCLE_RECLAIM_MS);
    bool intr_ok = ctrl_ok && intr_reclaim(PORT_CYCLE_RECLAIM_MS);
    if (!intr_ok) {
        linklog(UPS_LL_PORT_HELD, !ipipe_ok ? 1 : !ctrl_ok ? 2 : 3,
                secs_since(!ipipe_ok || !ctrl_ok ? s_ctrl_parked_us : s_intr_parked_since()));
        if (ipipe_ok) ipipe_resume();
        ESP_LOGW(TAG, "UPS is still not answering, but a USB transfer to it is still "
                      "outstanding: not powering the port off");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_link.port_cycles_held++;
        xSemaphoreGive(s_lock);
        return false;
    }
    ESP_LOGW(TAG, "UPS stayed connected through the VBUS cycle and is still not "
                  "answering: powering the USB port off and on, as if unplugged");
    s_port_on_ready = false;
    s_port_off_since_us = esp_timer_get_time();
    s_port_off = true;
    /* usb_lib_task does it: see there. */
    s_port_off_err = ESP_ERR_TIMEOUT;
    s_port_off_req = true;
    usb_host_lib_unblock();
    for (int waited = 0; s_port_off_req && waited < 2000; waited += 10) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
    /* Not taken up in 2 s (usb_lib_task wakes every 100 ms while s_port_off):
     * the request stands and will be carried out, so go on as if it had
     * been. The power-on that follows is done by the same task, after it. */
    esp_err_t e = s_port_off_req ? ESP_OK : s_port_off_err;
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "could not power the USB port off: %s", esp_err_to_name(e));
        s_port_off = false;
        return false;
    }
    int64_t until = esp_timer_get_time() + (int64_t)PORT_GONE_WAIT_MS * 1000;
    while (!s_dev_gone && esp_timer_get_time() < until) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(100));
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_link.port_cycles++;
    linklog(UPS_LL_PORT_CYCLE, 0, 0);
    xSemaphoreGive(s_lock);
    if (!s_dev_gone) {
        /* Not seen in ESP-IDF's tests. Power straight back on and fall back
         * to the in-place re-enumeration. */
        ESP_LOGE(TAG, "the UPS did not disconnect with the port off; powering it on again");
        s_port_on_at_us = esp_timer_get_time();
        s_port_on_ready = true;
        usb_host_lib_unblock();
        until = esp_timer_get_time() + (int64_t)PORT_GONE_WAIT_MS * 1000;
        while (s_port_off && !s_dev_gone && esp_timer_get_time() < until) {
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(100));
        }
        /* Gone after all: the teardown owns it, as on the normal path. */
        return s_dev_gone;
    }
    return true;
}

/* The recovery itself. ONLY ever runs in ups_task, which is what makes the
 * unlocked writes below safe: s_map, the poll plan and s_date_field are owned
 * by that task and touched nowhere else.
 *
 * It did not used to be. ups_hid_recover() ran this in the CALLER's task --
 * the web server, for the "reset UPS link" button -- and on Rev A that is a
 * two-second blocking VBUS cycle (CONFIG_UPSA_VBUS_CYCLE_MS) during which
 * ups_task keeps running: the UPS disconnects, VBUS returns, and the device
 * can re-enumerate and repopulate s_map before the web server task reaches the
 * memset. Clearing it then wipes a map the poll plan is already pointing into,
 * and the UPS sits there attached and permanently unreadable until someone
 * unplugs it by hand -- a recovery that causes the fault it exists to clear.
 *
 * A board with no load switch never sees this: board_vbus_cycle() returns
 * ESP_ERR_NOT_SUPPORTED immediately, so there is no window and no
 * re-enumeration. */
static esp_err_t do_recover_body(bool port_cycle);

/* A crash in here is charged to the recovery, not left as "unrelated":
 * usb_guard.h. */
static esp_err_t do_recover_ex(bool port_cycle)
{
    if (port_cycle && !usb_guard_port_cycle_ok(&s_guard)) {
        ESP_LOGW(TAG, "the board crashed %u times recovering this UPS: not power-cycling "
                      "the USB port until a clean restart", s_guard.recover_crashes);
        port_cycle = false;
    }
    usb_guard_recovering(&s_guard, true);
    esp_err_t err = do_recover_body(port_cycle);
    usb_guard_recovering(&s_guard, false);
    return err;
}

static esp_err_t do_recover_body(bool port_cycle)
{
    s_test_recover_at_us = 0;       /* any recovery is the re-read a test owes */
    esp_err_t err = board_vbus_cycle();

    /* Pump events briefly so a disconnect caused by the cycle lands now, and
     * the loop's DEV_GONE teardown -- not the code below -- owns that case. */
    int64_t until = esp_timer_get_time() + (int64_t)VBUS_GONE_WAIT_MS * 1000;
    while (!s_dev_gone && esp_timer_get_time() < until) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(100));
    }
    linklog(UPS_LL_VBUS, s_dev_gone ? 1 : 0, 0);
    /* A UPS whose USB interface runs from VBUS left because of us: its
     * DEV_GONE teardown must not take that for an unplug and reset the
     * recovery count and backoff. */
    s_gone_by_vbus = s_dev_gone;

    /* A SELF-POWERED UPS DOES NOT LEAVE. Its USB interface runs from its own
     * supply, so dropping VBUS does not disconnect it: no DEV_GONE, no
     * NEW_DEV. The map was then wiped below and nothing ever rebuilt it,
     * because only enumeration does -- the UPS stayed attached and was never
     * polled again, until someone replugged it by hand. An APC Back-UPS RS 1000G does
     * this, from both the page's button and the automatic recovery.
     *
     * So if it is still here, close it and enumerate it again at the same
     * address: a fresh descriptor read, the map rebuilt, and whatever state
     * the interface was wedged in is at least re-requested from scratch. */
    if (s_dev && !s_dev_gone && port_cycle && port_cycle_start()) {
        return err;     /* ups_task's DEV_GONE teardown takes it from here */
    }
    if (s_dev && !s_dev_gone) {
        ESP_LOGW(TAG, "UPS stayed connected through the VBUS cycle "
                      "(self-powered), re-enumerating it in place");
        if (!dev_close_safely()) {
            /* Next recovery retries. Until then nothing read from this UPS
             * may be served as current: NUT kept answering its last "OL"
             * through this, so a power cut meanwhile was never reported. */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_data.attached = false;
            invalidate_readings(&s_data);
            s_nst_valid = false;
            for (size_t k = 0; k < s_var_count; k++) s_vars[k].valid = false;
            s_mb_nvars = 0;
            xSemaphoreGive(s_lock);
            s_mbs.live = false;
            return ESP_ERR_INVALID_STATE;
        }
        s_dev = NULL;
        s_hid_iface = 0xFF;
        s_legacy = false;
        s_q1 = false;
        ser_clear();
        s_enum_stuck = false;
        s_enum_retry = false;
        s_dev_pending = true;          /* s_dev_addr is unchanged */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    ups_data_reset(&s_data);          /* descriptor may differ after re-enum */
    xSemaphoreGive(s_lock);

    /* The map and everything derived from it go together. s_poll_rid/_bytes
     * and s_date_field are indexes and pointers INTO s_map, so clearing the
     * map alone leaves the poll loop reading a zeroed descriptor through a
     * plan that still looks valid. */
    map_free();
    s_poll_count = 0;
    s_date_field = NULL;
    vars_clear();                           /* slots point into the map */

    return err;
}

esp_err_t ups_hid_recover(void)
{
    if (!s_cmd_q) return ESP_ERR_INVALID_STATE;
    /* No ups_task to hand it to: USB was never started this boot. */
    if (s_guard_level == USB_GUARD_USB_OFF) return ESP_ERR_INVALID_STATE;

    /* Hand it to ups_task and wait for the answer, so the map is only ever
     * written by its owner. The timeout allows for the VBUS off-time plus
     * whatever transfer the task has to finish before it picks this up. */
    cmd_req_t r = { .recover = true };
    return call_task(&r, pdMS_TO_TICKS(100), pdMS_TO_TICKS(CONFIG_UPSA_VBUS_CYCLE_MS + 8000));
}

/* Quiet spells nest. An update holds one for minutes, and something else
 * that writes flash meanwhile (the Rev B outage log) asks for its own: its
 * "quiet over" must not turn USB back on in the middle of the update. Only
 * the first request starts a spell and only the last one ends it. */
static int s_quiet_depth;            /* under s_quiet_lock */

/* How long ups_task may take to pick up and answer a quiet request before it
 * is taken to be hung. Generous: a poll in progress can legitimately run 16
 * reports at CTRL_TIMEOUT_MS each, per UPS, before the queue is read.
 *
 * Hung is not hypothetical: ups_task has logged "quiet:
 * UPS USB traffic paused" and never ran again: ipipe_stop()'s
 * usb_host_endpoint_halt() waits in ESP-IDF's hcd_dwc.c with portMAX_DELAY
 * for a channel-halted interrupt, and that one never came. Every UPS went
 * stale for good, the command queue filled, and nothing noticed. Nothing in
 * this firmware can unblock that task, so restart: history and the outage
 * log ask for quiet every few minutes, so a hang anywhere in ups_task is
 * caught within minutes rather than never. */
#define QUIET_HUNG_MS 60000

void ups_hid_link_get(ups_hid_link_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_link;
    xSemaphoreGive(s_lock);
    out->ipipe_errs = s_ipipe_err_n;
    out->ipipe_off = s_ipipe_off_n;
    out->usb_stray = usb_host_stray_chan_events();
    out->usb_restored = usb_host_urb_restored_events();
    out->usb_multi_pkt = usb_host_intr_multi_pkt_events();
}

/* The same hang, caught without anyone asking for quiet. Only history and the
 * outage log ask every few minutes, and both are Rev B only: on Rev A only an
 * update did, so a hung ups_task stayed hung (NUT stale, "reset link" timing
 * out through the same queue) until someone power-cycled the board. main.c's
 * supervisor polls this on every board. One loop of ups_task stays well under
 * this (a parked control transfer fails the rest of its loop fast: see
 * s_ctrl_failfast), so only a task that has stopped trips it. */
bool ups_hid_task_hung(void)
{
    uint32_t last = s_task_beat_ms;                 /* before the clock: see */
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000); /* task_beat_hung() */
    bool hung = task_beat_hung(last, now, QUIET_HUNG_MS);
    /* The caller restarts the board. That is a software reset: tell the USB
     * guard, or a UPS that hangs the task soon after every boot is a restart
     * a minute for ever. */
    if (hung) usb_guard_note_hung(&s_guard, esp_timer_get_time());
    return hung;
}

static esp_err_t quiet_send(bool quiet)
{
    cmd_req_t r = { .quiet = true, .quiet_on = quiet };
    /* Not call_task(): its ESP_ERR_TIMEOUT cannot tell "never answered" from
     * set_quiet()'s own ESP_ERR_TIMEOUT (a cancelled transfer slow to come
     * back), and only the first means ups_task is gone. */
    esp_err_t res;
    bool answered = send_and_await(&r, pdMS_TO_TICKS(QUIET_HUNG_MS),
                                   pdMS_TO_TICKS(QUIET_HUNG_MS), &res);
    if (!answered) {
        ESP_LOGE(TAG, "USB task did not answer a quiet request in %d s: hung, restarting",
                 QUIET_HUNG_MS / 1000);
        usb_guard_note_hung(&s_guard, esp_timer_get_time());
        esp_restart();
    }
    return res;
}

esp_err_t ups_hid_quiet(bool quiet)
{
    if (!s_cmd_q) return ESP_ERR_INVALID_STATE;
    if (s_guard_level == USB_GUARD_USB_OFF) return ESP_OK;   /* already silent */
    /* ups_hid_start() can fail after it made the queue (the USB host would
     * not install, a task would not start), and main.c carries on so the
     * board can still be updated. With no ups_task nothing reads the queue:
     * the request waited QUIET_HUNG_MS and restarted the board, on every
     * update attempt and every history flush. No task, no traffic to quiet. */
    if (!s_task_started) return ESP_OK;

    xSemaphoreTake(s_quiet_lock, portMAX_DELAY);
    esp_err_t res = ESP_OK;
    if (quiet) {
        if (s_quiet_depth++ == 0) res = quiet_send(true);
    } else if (s_quiet_depth > 0 && --s_quiet_depth == 0) {
        res = quiet_send(false);
    }
    xSemaphoreGive(s_quiet_lock);
    return res;
}

#if CONFIG_UPSA_SERIAL_EXPERIMENTAL
void ups_hid_serial_set(bool on) { s_ser_on = on; }
void ups_hid_serial_get(ups_hid_serial_t *out)
{
    *out = (ups_hid_serial_t){ .on = s_ser_on, .state = s_ser_state, .maker = s_ser_maker };
}
#endif

int ups_hid_guard_level(void)
{
    return (int)s_guard_level;
}
