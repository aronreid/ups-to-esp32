/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * USB-to-serial adapters, for a UPS on its RS-232 port. EXPERIMENTAL:
 * CONFIG_UPSA_SERIAL_EXPERIMENTAL, and the owner's switch, off by default. Each chip is a table of the
 * control requests that open it at 2400 8N1, no flow control, DTR and RTS low.
 * Our own implementation; the request numbers and registers are from Linux's
 * drivers/usb/serial (pl2303.c, ftdi_sio.c, cp210x.c, ch341.c).
 *
 * No I/O here, so tools/test/test_serial_adapter.py runs it on the host.
 *
 * Only the Prolific G has been opened on a board; the others have not. */
#ifndef UPSA_SERIAL_ADAPTER_H
#define UPSA_SERIAL_ADAPTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    SA_NONE,
    SA_PROLIFIC_G,      /* PL2303 GC, GB, GT, GL, GE, GS */
    SA_PROLIFIC_HX,     /* PL2303 HX, HXD, TA, TB */
    SA_PROLIFIC_H,      /* the first PL2303 */
    SA_FTDI,            /* FT232, FT-X, FT2232 (first port), FT232H */
    SA_CP210X,          /* Silicon Labs CP2101-CP2104 */
    SA_CH34X,           /* WCH CH340, CH341 */
} sa_chip_t;

typedef struct {
    sa_chip_t chip;
    uint8_t   port;     /* what "this port" is in wIndex: CP210x's interface,
                         * FTDI's channel (0 on a chip with only one) */
    uint8_t   skip;     /* status bytes in front of every packet received */
    uint8_t   ver;      /* CH34x's version, once read */
} sa_t;

/* Both low: on some older UPSes one of those pins is "shut down". */
#define SA_DTR      0
#define SA_RTS      0
#define SA_LINES    (SA_DTR | SA_RTS << 1)
#define SA_BAUD     2400

/* Who makes the adapter, from its USB vendor ID; NULL if it is not one of
 * these. Says nothing about whether the chip is supported. */
static inline const char *sa_maker(uint16_t vid)
{
    switch (vid) {
    case 0x067b: return "Prolific";
    case 0x0403: return "FTDI";
    case 0x10c4: return "Silicon Labs";
    case 0x1a86: return "WCH";
    default:     return NULL;
    }
}

/* Exact product IDs: the same makers sell chips that are not serial ports. */
static inline bool sa_match(uint16_t vid, uint16_t pid, uint16_t bcd, uint8_t dev_class,
                            uint8_t ep0_mps, sa_t *a)
{
    memset(a, 0, sizeof(*a));
    switch ((uint32_t)vid << 16 | pid) {
    case 0x067b23a3: case 0x067b23b3: case 0x067b23c3:
    case 0x067b23d3: case 0x067b23e3: case 0x067b23f3:
        a->chip = SA_PROLIFIC_G;
        break;
    case 0x067b2303:
        a->chip = dev_class == 2 || ep0_mps != 64 ? SA_PROLIFIC_H : SA_PROLIFIC_HX;
        break;
    case 0x04036001: case 0x04036010: case 0x04036014: case 0x04036015:
        if (bcd < 0x200) break;             /* the FT8U100AX: another baud rate scheme */
        a->chip = SA_FTDI;
        a->port = bcd == 0x200 || bcd == 0x400 || bcd == 0x600 ? 0 : 1;
        a->skip = 2;
        break;
    case 0x10c4ea60: case 0x10c4ea61: case 0x10c4ea63:
        a->chip = SA_CP210X;
        break;
    case 0x1a867523: case 0x1a867522: case 0x1a865523:
        a->chip = SA_CH34X;
        break;
    }
    return a->chip != SA_NONE;
}

/* The first interface with a bulk endpoint each way. Bounds-checked: the
 * descriptor is whatever the device sent. */
typedef struct { uint8_t iface, in, out; uint16_t in_mps; } sa_eps_t;
static inline bool sa_find(const uint8_t *cfg, size_t len, sa_eps_t *e)
{
    bool in_iface = false;
    memset(e, 0, sizeof(*e));
    for (size_t i = 0; i + 2 <= len; i += cfg[i]) {
        uint8_t n = cfg[i], type = cfg[i + 1];
        if (n < 2 || i + n > len) return false;
        if (type == 4 && n >= 9) {
            in_iface = cfg[i + 3] == 0;             /* alternate setting 0 */
            memset(e, 0, sizeof(*e));
            e->iface = cfg[i + 2];
        } else if (type == 5 && n >= 7 && in_iface && (cfg[i + 3] & 3) == 2) {
            uint16_t mps = (uint16_t)((cfg[i + 4] | (cfg[i + 5] << 8)) & 0x7FF);
            if (!mps || mps > 64) return false;     /* full speed */
            if (cfg[i + 2] & 0x80) { if (!e->in) { e->in = cfg[i + 2]; e->in_mps = mps; } }
            else if (!e->out) e->out = cfg[i + 2];
            if (e->in && e->out) return true;
        }
    }
    return false;
}

/* One control request. A read (type & 0x80) has to answer n bytes. */
enum {
    SA_EQ   = 0x01,     /* ...and they have to be data[] */
    SA_VER  = 0x02,     /* ...and the first is the chip's version */
    SA_OR   = 0x04,     /* ...then write the byte back with data[0] set in it,
                         * by request data[1], data[2] */
    SA_OPT  = 0x08,     /* some versions refuse it: carry on */
    SA_PORT = 0x10,     /* the port goes into idx */
    SA_V28  = 0x20,     /* CH34x from 0x28: bit 7 of idx, "do not hold back
                         * what was received until 32 bytes are in" */
    SA_V30  = 0x40,     /* CH34x from 0x30 only */
};
typedef struct {
    uint8_t  type, req;
    uint16_t val, idx;
    uint8_t  n, flags;
    uint8_t  data[16];
} sa_step_t;

/* 2400 baud, 8 data bits, no parity, 1 stop bit, as CDC-ACM puts it. */
#define SA_CDC_LINE     { SA_BAUD & 0xFF, SA_BAUD >> 8, 0, 0, 0, 0, 8 }

/* Step i of opening the chip, or false when there are no more. The lines go
 * low as early as each chip allows, and again at the end, since a reset may
 * have raised them. */
static inline bool sa_step(const sa_t *a, unsigned i, sa_step_t *out)
{
    static const sa_step_t G[] = {
        { 0x21, 0x22, SA_LINES, 0, 0, 0, { 0 } },
        { 0x40, 0x80, 0x07, 0x03, 0, 0, { 0 } },            /* reset both pipes */
        { 0x21, 0x20, 0, 0, 7, 0, SA_CDC_LINE },
        { 0xC0, 0x81, 0x0A, 0, 1, SA_OR, { 0x1C, 0x40, 0x80 } },    /* no flow control */
        { 0xA1, 0x21, 0, 0, 7, SA_EQ, SA_CDC_LINE },
        { 0x21, 0x22, SA_LINES, 0, 0, 0, { 0 } },
    };
    /* The start-up sequence is Linux's, which has it from Prolific's driver. */
#define SA_OLD_PROLIFIC(last)                                           \
        { 0x21, 0x22, SA_LINES, 0, 0, 0, { 0 } },                       \
        { 0xC0, 0x01, 0x8484, 0, 1, SA_OPT, { 0 } },                    \
        { 0x40, 0x01, 0x0404, 0, 0, SA_OPT, { 0 } },                    \
        { 0xC0, 0x01, 0x8484, 0, 1, SA_OPT, { 0 } },                    \
        { 0xC0, 0x01, 0x8383, 0, 1, SA_OPT, { 0 } },                    \
        { 0xC0, 0x01, 0x8484, 0, 1, SA_OPT, { 0 } },                    \
        { 0x40, 0x01, 0x0404, 1, 0, SA_OPT, { 0 } },                    \
        { 0xC0, 0x01, 0x8484, 0, 1, SA_OPT, { 0 } },                    \
        { 0xC0, 0x01, 0x8383, 0, 1, SA_OPT, { 0 } },                    \
        { 0x40, 0x01, 0, 1, 0, 0, { 0 } },      /* also: no flow control */ \
        { 0x40, 0x01, 1, 0, 0, 0, { 0 } },                              \
        { 0x40, 0x01, 2, last, 0, 0, { 0 } }
    static const sa_step_t HX[] = {
        SA_OLD_PROLIFIC(0x44),
        { 0x40, 0x01, 8, 0, 0, 0, { 0 } },                  /* reset both pipes */
        { 0x40, 0x01, 9, 0, 0, 0, { 0 } },
        { 0x21, 0x20, 0, 0, 7, 0, SA_CDC_LINE },
        { 0xA1, 0x21, 0, 0, 7, SA_EQ | SA_OPT, SA_CDC_LINE },   /* copies refuse it */
        { 0x21, 0x22, SA_LINES, 0, 0, 0, { 0 } },
    };
    static const sa_step_t H[] = {
        SA_OLD_PROLIFIC(0x24),
        { 0x21, 0x20, 0, 0, 7, 0, SA_CDC_LINE },
        { 0xA1, 0x21, 0, 0, 7, SA_EQ | SA_OPT, SA_CDC_LINE },
        { 0x21, 0x22, SA_LINES, 0, 0, 0, { 0 } },
    };
#undef SA_OLD_PROLIFIC
    /* There is no reading the rate back; the last step shows it is alive. */
    static const sa_step_t FT[] = {
        { 0x40, 0x01, 0x0300 | SA_LINES, 0, 0, SA_PORT, { 0 } },
        { 0x40, 0x00, 0, 0, 0, SA_PORT, { 0 } },            /* reset */
        { 0x40, 0x01, 0x0300 | SA_LINES, 0, 0, SA_PORT, { 0 } },
        { 0x40, 0x04, 8, 0, 0, SA_PORT, { 0 } },            /* 8N1 */
        { 0x40, 0x03, 3000000 / SA_BAUD, 0, 0, SA_PORT, { 0 } },
        { 0x40, 0x02, 0, 0, 0, SA_PORT, { 0 } },            /* no flow control */
        { 0x40, 0x01, 0x0300 | SA_LINES, 0, 0, SA_PORT, { 0 } },
        { 0xC0, 0x05, 0, 0, 2, SA_PORT, { 0 } },
    };
    static const sa_step_t CP[] = {
        { 0x41, 0x00, 1, 0, 0, SA_PORT, { 0 } },            /* enable: it takes nothing before this */
        { 0x41, 0x07, 0x0300 | SA_LINES, 0, 0, SA_PORT, { 0 } },
        { 0x41, 0x13, 0, 0, 16, SA_PORT | SA_OPT, { SA_DTR, 0, 0, 0, SA_RTS << 6 } },  /* no flow control */
        { 0x41, 0x03, 0x0800, 0, 0, SA_PORT, { 0 } },       /* 8N1 */
        { 0x41, 0x1E, 0, 0, 4, SA_PORT, { SA_BAUD & 0xFF, SA_BAUD >> 8 } },
        { 0xC1, 0x04, 0, 0, 2, SA_PORT | SA_EQ, { 0x00, 0x08 } },
        { 0x41, 0x07, 0x0300 | SA_LINES, 0, 0, SA_PORT, { 0 } },
    };
    /* 0xD901: 48 MHz / 512 / 39 = 2404 baud. The lines are active low here. */
#define SA_CH_LINES     (0xFFFF & ~(SA_DTR << 5 | SA_RTS << 6))
    static const sa_step_t CH[] = {
        { 0xC0, 0x5F, 0, 0, 2, SA_VER, { 0 } },
        { 0x40, 0xA4, SA_CH_LINES, 0, 0, 0, { 0 } },
        { 0x40, 0xA1, 0, 0, 0, 0, { 0 } },                  /* start */
        { 0x40, 0x9A, 0x1312, 0xD901, 0, SA_V28, { 0 } },
        { 0x40, 0x9A, 0x2518, 0x00C3, 0, SA_V30, { 0 } },   /* receive, send, 8N1 */
        { 0x40, 0xA4, SA_CH_LINES, 0, 0, 0, { 0 } },
        { 0xC0, 0x95, 0x0706, 0, 2, 0, { 0 } },
    };
#undef SA_CH_LINES
    static const struct { const sa_step_t *s; unsigned n; } ALL[] = {
        [SA_PROLIFIC_G]  = { G,  sizeof(G)  / sizeof(G[0])  },
        [SA_PROLIFIC_HX] = { HX, sizeof(HX) / sizeof(HX[0]) },
        [SA_PROLIFIC_H]  = { H,  sizeof(H)  / sizeof(H[0])  },
        [SA_FTDI]        = { FT, sizeof(FT) / sizeof(FT[0]) },
        [SA_CP210X]      = { CP, sizeof(CP) / sizeof(CP[0]) },
        [SA_CH34X]       = { CH, sizeof(CH) / sizeof(CH[0]) },
    };
    if ((unsigned)a->chip >= sizeof(ALL) / sizeof(ALL[0]) || i >= ALL[a->chip].n) return false;
    *out = ALL[a->chip].s[i];
    if (out->flags & SA_PORT) out->idx |= a->port;
    if ((out->flags & SA_V28) && a->ver >= 0x28) out->idx |= 0x80;
    return true;
}
static inline bool sa_step_applies(const sa_t *a, const sa_step_t *s)
{
    return !(s->flags & SA_V30) || a->ver >= 0x30;
}

#endif
