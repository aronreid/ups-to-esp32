/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * NUT's wire format, the parts that are easy to get subtly wrong: whole
 * command lines out of a TCP byte stream, and values quoted the way upsd
 * quotes them.
 *
 * Lines: TCP delivers bytes, not lines. Each recv() used to be taken as whole
 * lines, so a command split across two segments ("LIST VAR u" then "ps\n")
 * ran as two broken commands, and a client that pipelined more than one
 * buffer's worth of GET VARs was guaranteed a split. Its replies then came
 * back out of step with what it had asked. Here only a complete line is ever
 * handed on, and the rest waits for the next read.
 *
 * Kept free of ESP-IDF so tools/test/test_nut_line.py can run it on the host.
 */
#ifndef UPSA_NUT_LINE_H
#define UPSA_NUT_LINE_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define NUT_LINE_MAX 256

typedef struct {
    char   buf[NUT_LINE_MAX];
    size_t len;
    bool   overlong;        /* discarding up to the next newline */
} nut_linebuf_t;

/* Called once per complete, non-empty line, without its CR/LF. `overlong`:
 * the line did not fit and `line` is empty; answer it with an error so the
 * client's replies stay in step. Return false to stop (LOGOUT). */
typedef bool (*nut_line_cb)(void *ctx, char *line, bool overlong);

/* Feed `n` received bytes. Returns false if the callback asked to stop. */
static inline bool nut_line_feed(nut_linebuf_t *lb, const char *data, size_t n,
                                 nut_line_cb cb, void *ctx)
{
    for (size_t i = 0; i < n; i++) {
        char ch = data[i];
        if (ch == '\r' || ch == '\n') {
            bool go = true;
            if (lb->overlong) {
                lb->buf[0] = '\0';
                go = cb(ctx, lb->buf, true);
            } else if (lb->len) {
                lb->buf[lb->len] = '\0';
                go = cb(ctx, lb->buf, false);
            }
            lb->len = 0;
            lb->overlong = false;
            if (!go) return false;
            continue;
        }
        if (lb->overlong) continue;
        if (lb->len + 1 >= sizeof(lb->buf)) {
            lb->overlong = true;
            lb->len = 0;
            continue;
        }
        lb->buf[lb->len++] = ch;
    }
    return true;
}

/* `src` as the inside of a NUT quoted string: " and \ escaped with a
 * backslash, as upsd does. A UPS's model or serial can carry either, and
 * unescaped they end the value early and break the client's parse of the
 * line, or of the whole list. Truncates rather than splitting an escape. */
static inline void nut_quote(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    if (!cap) return;
    for (; src && *src; src++) {
        bool esc = (*src == '"' || *src == '\\');
        if (o + (esc ? 2 : 1) >= cap) break;
        if (esc) dst[o++] = '\\';
        dst[o++] = *src;
    }
    dst[o] = '\0';
}

/* How long a read may wait on a connection. Until it has completed a command
 * only `first_s`; after that `idle_s`. A client that connects and sends
 * nothing holds a worker for as little as it can. */
static inline int nut_conn_timeout_s(bool seen_cmd, int first_s, int idle_s)
{
    return seen_cmd ? idle_s : first_s;
}

/* The line in `text` (lines end in "\n") that BEGINS with `want`, or NULL.
 * Not strstr(): a USB device chooses its model string, and one named
 * 'VAR ups ups.status ' would otherwise be found inside the line that quotes
 * it, ahead of the real ups.status. */
static inline const char *nut_find_line(const char *text, const char *want)
{
    size_t wl = strlen(want);
    for (const char *p = text; p && *p; ) {
        if (strncmp(p, want, wl) == 0) return p;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return NULL;
}

/* Split a command line into at most `max` words, in place, honouring
 * "quoted strings" (SET VAR carries values with spaces, and clients quote a
 * USERNAME or PASSWORD). A backslash escapes the next character, inside
 * quotes or not, as NUT writes them (nut_quote above): \" is a quote and \\ a
 * backslash. Unescaping in place is safe, the result is never longer. */
static inline int nut_split(char *line, char *argv[], int max)
{
    int argc = 0;
    char *p = line;
    while (*p && argc < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '"') {
            char *w = ++p;
            argv[argc++] = w;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                *w++ = *p++;
            }
            if (*p) p++;            /* past the closing quote */
            *w = '\0';
            continue;
        }
        /* Outside quotes a backslash still takes the next character as it
         * is, as upsd reads a line (parseconf.c). Current NUT clients rely on
         * it: they quote a USERNAME or PASSWORD only for a space or an "=",
         * and otherwise send "p\#ss" for p#ss. */
        char *w = p;
        argv[argc++] = w;
        while (*p && *p != ' ' && *p != '\t') {
            if (*p == '\\' && p[1]) p++;
            *w++ = *p++;
        }
        if (*p) p++;
        *w = '\0';
    }
    return argc;
}

#endif
