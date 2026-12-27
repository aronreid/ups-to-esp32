/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "crashlog.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_private/panic_internal.h"
#include "esp_system.h"
#include "nvs.h"
#if CONFIG_IDF_TARGET_ARCH_XTENSA
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "xtensa_context.h"
#else
#include "riscv/rvruntime-frames.h"
#endif

static const char *TAG = "crashlog";

#define MAGIC       0x43524153u     /* "CRAS" */
#define DEPTH       8
#define NVS_NS      "upsa"
#define NVS_KEY     "lastcrash"

/* RTC_NOINIT: untouched by a software reset, garbage after power-on, hence
 * the magic. Written only by the panic handler below. */
typedef struct {
    uint32_t magic;
    uint8_t  core;
    uint8_t  depth;
    char     reason[56];
    uint32_t pc[DEPTH];
} crash_rec_t;

/* The version of the image that is running, written at every boot. It
 * survives the panic's reset, so the next boot knows which build the
 * addresses belong to even when a rollback has put an older image in its
 * place: a v0.20.1 crash during its trial was reported as v0.19.1, the image
 * it rolled back to, and the backtrace looked like nonsense against it. */
typedef struct {
    uint32_t magic;
    char     ver[32];
} boot_ver_t;

/* A component's own detail about the crash, set just before it panics
 * (crashlog_note_words(); today only the USB stack). */
typedef struct {
    uint32_t magic;
    uint32_t w[4];
} crash_note_t;

/* The USB stack's last events before a crash (hcd_dwc.c _trace()): a
 * ring in RTC memory, so the next boot can log it. Slot numbers come
 * from a counter in ordinary RAM (atomic instructions do not work on RTC
 * memory); the RTC copy of the counter is only for reading back. 768 bytes of
 * RTC slow memory; nothing in DRAM unless a crash left a trace to print. */
#define USBT_N 48
typedef struct {
    uint32_t magic;
    uint32_t next;                  /* entries written; the newest is next - 1 */
    uint32_t e[USBT_N][4];
} usb_trace_t;

/* All of the above in one block, in a fixed order. This layout is an
 * interface between firmware versions, not a private detail: an update that
 * panics during its trial is rolled back, and the OLDER image then reads
 * these records to report the crash. Moving any of them makes that report
 * vanish: the older image finds no record where it looks. So the offsets
 * and the size are pinned below, and the ring can never grow. The other
 * components' RTC variables come after this block; the firmware build checks
 * every RTC address (.github/check_rtc_layout.py). New crash data needs a
 * new design, such as a second block with its own magic placed after all of
 * the existing ones. */
typedef struct {
    usb_trace_t  usbt;      /* 0x000 */
    crash_note_t note;      /* 0x308 */
    boot_ver_t   boot_ver;  /* 0x31c */
    crash_rec_t  rec;       /* 0x340 */
} crash_rtc_t;
_Static_assert(offsetof(crash_rtc_t, usbt) == 0x000, "RTC crash layout is pinned across versions");
_Static_assert(offsetof(crash_rtc_t, note) == 0x308, "RTC crash layout is pinned across versions");
_Static_assert(offsetof(crash_rtc_t, boot_ver) == 0x31c, "RTC crash layout is pinned across versions");
_Static_assert(offsetof(crash_rtc_t, rec) == 0x340, "RTC crash layout is pinned across versions");
_Static_assert(sizeof(crash_rtc_t) == 0x3a0, "RTC crash layout is pinned across versions");
static RTC_NOINIT_ATTR crash_rtc_t s_crash_rtc;
#define s_usbt     (s_crash_rtc.usbt)
#define s_note     (s_crash_rtc.note)
#define s_boot_ver (s_crash_rtc.boot_ver)
#define s_rec      (s_crash_rtc.rec)
static uint32_t s_usbt_next;
static usb_trace_t *s_usbt_saved;   /* from the crashed boot, until printed */

void IRAM_ATTR crashlog_usb_trace(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    uint32_t i = __atomic_fetch_add(&s_usbt_next, 1, __ATOMIC_RELAXED);
    uint32_t *e = s_usbt.e[i % USBT_N];
    e[0] = w0;
    e[1] = w1;
    e[2] = w2;
    e[3] = w3;
    s_usbt.next = i + 1;
    s_usbt.magic = MAGIC;
}

/* 240 is the server's limit on the crash string (supabase-v6.sql). */
static char s_last[240];

void IRAM_ATTR crashlog_note_words(const uint32_t w[4])
{
    for (int i = 0; i < 4; i++) s_note.w[i] = w[i];
    s_note.magic = MAGIC;
}

void __real_esp_panic_handler(panic_info_t *info);

/* Runs inside the panic handler: from IRAM, possibly with the flash cache
 * off, on a stack that may be the one that just broke. So no library calls,
 * no allocation, no logging -- copy what is there and hand over. */
void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    s_rec.magic = 0;
    s_rec.core = (uint8_t)info->core;
    const char *r = info->reason ? info->reason : "?";
    size_t i = 0;
    for (; r[i] && i < sizeof(s_rec.reason) - 1; i++) s_rec.reason[i] = r[i];
    s_rec.reason[i] = '\0';

    s_rec.depth = 0;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    const XtExcFrame *f = (const XtExcFrame *)info->frame;
    if (f) {
        esp_backtrace_frame_t fr = {
            .pc = f->pc, .sp = f->a1, .next_pc = f->a0, .exc_frame = (void *)f,
        };
        s_rec.pc[s_rec.depth++] = esp_cpu_process_stack_pc(fr.pc);
        while (s_rec.depth < DEPTH && fr.next_pc && esp_backtrace_get_next_frame(&fr)) {
            s_rec.pc[s_rec.depth++] = esp_cpu_process_stack_pc(fr.pc);
        }
    } else if (info->addr) {
        s_rec.pc[s_rec.depth++] = (uint32_t)info->addr;
    }
#else
    /* RISC-V: no windowed-register backtrace to walk, so the
     * faulting PC and the return address, which is where the caller is. */
    const RvExcFrame *f = (const RvExcFrame *)info->frame;
    if (f) {
        s_rec.pc[s_rec.depth++] = (uint32_t)f->mepc;
        if (f->ra) s_rec.pc[s_rec.depth++] = (uint32_t)f->ra;
    } else if (info->addr) {
        s_rec.pc[s_rec.depth++] = (uint32_t)info->addr;
    }
#endif
    s_rec.magic = MAGIC;
    __real_esp_panic_handler(info);
}

void crashlog_init(void)
{
    esp_reset_reason_t rr = esp_reset_reason();
    bool panicked = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT ||
                    rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT;
    nvs_handle_t h;
    /* Counted here, once per boot, so a crash nobody opened the page after
     * still counts. Only what means something went wrong, not a power-on or
     * a restart after an update. */
    if ((panicked || rr == ESP_RST_BROWNOUT) && nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        uint32_t crashes = 0;
        nvs_get_u32(h, "crashes", &crashes);
        nvs_set_u32(h, "crashes", crashes + 1);
        nvs_commit(h);
        nvs_close(h);
    }
    if (panicked && s_rec.magic == MAGIC) {
        /* IDF's reasons for the watchdogs already name the CPU. */
        int n = strstr(s_rec.reason, "CPU")
              ? snprintf(s_last, sizeof(s_last), "%.55s, bt", s_rec.reason)
              : snprintf(s_last, sizeof(s_last), "%.55s on CPU%u, bt", s_rec.reason, s_rec.core);
        bool noted = s_note.magic == MAGIC;
        int room = noted ? 80 + 64 : 80;
        for (int i = 0; i < s_rec.depth && i < DEPTH && n < (int)sizeof(s_last) - room; i++) {
            n += snprintf(s_last + n, sizeof(s_last) - n, " 0x%08lx",
                          (unsigned long)s_rec.pc[i]);
        }
        if (noted) {
            /* The USB stack's state at the assert (hcd_dwc.c _crash_note()):
             * site, endpoint, type, pipe state; buffer control word; last
             * event, halt requested/active/waiting/notify waiter; URBs
             * pending/done; then both buffers' urb/executing/canceled/event/
             * stop index. */
            const uint32_t *w = s_note.w;
            n += snprintf(s_last + n, sizeof(s_last) - n,
                          " usb[s%lu ep%02lx t%lu st%lu m%05lx e%lu f%lx p%lu d%lu b%08lx]",
                          (unsigned long)(w[0] >> 24), (unsigned long)((w[0] >> 16) & 0xFF),
                          (unsigned long)((w[0] >> 8) & 0xFF), (unsigned long)(w[0] & 0xFF),
                          (unsigned long)(w[1] & 0xFFFFF), (unsigned long)(w[2] & 0xFF),
                          (unsigned long)((w[2] >> 8) & 0xF), (unsigned long)((w[2] >> 16) & 0xFF),
                          (unsigned long)(w[2] >> 24), (unsigned long)w[3]);
        }
        /* Which build the addresses belong to: the one that was running when
         * it crashed, as that boot recorded it, else the one running now
         * (the same build unless a rollback happened in between). */
        const char *now = esp_app_get_description()->version;
        bool known = s_boot_ver.magic == MAGIC && memchr(s_boot_ver.ver, '\0', sizeof(s_boot_ver.ver));
        if (known && strcmp(s_boot_ver.ver, now) != 0) {
            snprintf(s_last + n, sizeof(s_last) - n, " (%s, now on %s)", s_boot_ver.ver, now);
        } else {
            snprintf(s_last + n, sizeof(s_last) - n, " (%s)", known ? s_boot_ver.ver : now);
        }
        ESP_LOGE(TAG, "last boot crashed: %s", s_last);
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, NVS_KEY, s_last);
            nvs_commit(h);
            nvs_close(h);
        }
    } else if (panicked) {
        /* The last boot crashed but left no record this image can read:
         * usually a different version crashed (an update on trial, then
         * rolled back) with its records somewhere else. Say so, rather than
         * keep reporting an older crash as the last one. */
        const char *why = rr == ESP_RST_PANIC    ? "Panic"
                        : rr == ESP_RST_INT_WDT  ? "Interrupt watchdog"
                        : rr == ESP_RST_TASK_WDT ? "Task watchdog"
                        :                          "Watchdog";
        snprintf(s_last, sizeof(s_last), "%s, no crash record (written by another version?) (now on %s)",
                 why, esp_app_get_description()->version);
        ESP_LOGE(TAG, "last boot crashed: %s", s_last);
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, NVS_KEY, s_last);
            nvs_commit(h);
            nvs_close(h);
        }
    } else if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_last);
        if (nvs_get_str(h, NVS_KEY, s_last, &len) != ESP_OK) s_last[0] = '\0';
        nvs_close(h);
    }
    if (panicked && s_rec.magic == MAGIC && s_usbt.magic == MAGIC && s_usbt.next > 0) {
        s_usbt_saved = malloc(sizeof(s_usbt));
        if (s_usbt_saved) memcpy(s_usbt_saved, &s_usbt, sizeof(s_usbt));
    }
    s_rec.magic = 0;
    s_note.magic = 0;
    s_usbt.magic = 0;
    s_usbt.next = 0;
    /* This boot's version, for the next boot to read if this one crashes. */
    strlcpy(s_boot_ver.ver, esp_app_get_description()->version, sizeof(s_boot_ver.ver));
    s_boot_ver.magic = MAGIC;
}

const char *crashlog_last(void)
{
    return s_last;
}

void crashlog_clear(void)
{
    s_last[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void print_ring(const usb_trace_t *t, const char *why)
{
    uint32_t n = t->next < USBT_N ? t->next : USBT_N;
    ESP_LOGE(TAG, "usbtrace: the USB stack's last %lu events %s, oldest first",
             (unsigned long)n, why);
    uint32_t prev_t = 0;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t *e = t->e[(t->next - n + k) % USBT_N];
        if ((e[0] >> 24) == 14) {
            /* Raw words the USB stack saved just before an assert
             * (usb-urb-snap.patch): a slot number, then three words. */
            ESP_LOGE(TAG, "usbtrace %02lu: s14 c%lu raw%02lx %08lx %08lx %08lx",
                     (unsigned long)k, (unsigned long)((e[0] >> 15) & 1), (unsigned long)(e[0] & 0xFF),
                     (unsigned long)e[1], (unsigned long)e[2], (unsigned long)e[3]);
            continue;
        }
        /* site, endpoint, core, pipe state, event; buffer control word; per
         * buffer (low half buffer 0): bit0 urb, bit1 executing, bit2 canceled,
         * bits 8-15 stop index; us since the previous line. Each line has its
         * own "usbtrace" tag so diaglog keeps them all (dl_keep_line). */
        ESP_LOGE(TAG, "usbtrace %02lu: s%lu ep%02lx c%lu st%lu ev%lu m%05lx b%08lx +%luus",
                 (unsigned long)k, (unsigned long)(e[0] >> 24), (unsigned long)((e[0] >> 16) & 0xFF),
                 (unsigned long)((e[0] >> 15) & 1), (unsigned long)((e[0] >> 12) & 7),
                 (unsigned long)(e[0] & 0xFF), (unsigned long)(e[1] & 0xFFFFF),
                 (unsigned long)e[2], (unsigned long)(k ? e[3] - prev_t : 0));
        prev_t = e[3];
    }
}

void crashlog_usb_trace_print(void)
{
    usb_trace_t *t = s_usbt_saved;
    if (!t) return;
    s_usbt_saved = NULL;
    print_ring(t, "before the crash");
    free(t);
}

/* The live ring, for a USB fault the stack recovered from. The stack holds
 * the ring (records nothing more) until the caller resumes it, so it is read
 * in place, with no copy. Task context. */
void crashlog_usb_trace_dump(void)
{
    if (s_usbt.magic != MAGIC) return;
    print_ring(&s_usbt, "before a USB fault it recovered from");
}
