/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * modrb_watch's way to the log, the ErrorLog of the app's virtual host
 * (per-vhost apps F8): its own lines, modrb_host's, and what the app writes to
 * stdout and stderr, each as httpd would write it.
 *
 * The log may be a pipe that takes nothing for a time. The watcher never waits
 * for it: an entry that can't be written stays in a queue. The app's output is
 * read only while that is empty, so the app then waits in its own write, as the
 * main config's app does; the lines of the two programs are kept as far as
 * there is room, then counted. A log whose reader has gone takes everything,
 * and nothing is kept: httpd ends a log program at each graceful restart, and
 * an older generation's app must be able to finish its requests. Syslog may
 * come back: as long as it is away, entries are lost and counted.
 */

#include "watch_os.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* An app's line up to this long is one entry, as output.c has it for the main
 * config's app. */
#define WATCH_LINE_MAX 7680
#define WATCH_QUEUE (64 * 1024)
/* What an app wrote before it ended may take this long once the next one runs.
 */
#define WATCH_OLD_MS 2000

typedef struct {
    int open;
    long pid; /* modrb_host's */
    char buf[WATCH_LINE_MAX];
    size_t have;
} watch_stream_t;

/* stdout and stderr of the modrb_host that runs, then of the one before. */
static watch_stream_t watch_streams[WATCH_OUTS];
static int64_t watch_old_until; /* 0: nothing is left of that */

/* The entries that wait, each after its length. */
static char watch_queue[WATCH_QUEUE];
static size_t watch_queued;
static unsigned long watch_lost;
static int watch_gone; /* nobody reads the log any more */

static const char *watch_name = "";
static int watch_level = MODRB_ENTRY_DEBUG;
static int watch_app_level = MODRB_ENTRY_NOTICE;
/* Syslog's, if that is the log. */
static int watch_facility = -1;
static char watch_tag[MODRB_ENTRY_TAG + 1];

void watch_out_options(const char *name, int level, int app_level) {
    watch_name = name;
    watch_level = level;
    watch_app_level = app_level;
}

void watch_out_syslog(int facility, const char *tag) {
    size_t i;

    watch_facility = facility;
    snprintf(watch_tag, sizeof(watch_tag), "%s", tag);
    for (i = 0; watch_tag[i] != '\0'; i++) {
        unsigned char c = (unsigned char)watch_tag[i];

        if (c < 0x20 || c == 0x7f) {
            watch_tag[i] = '?';
        }
    }
    watch_os_syslog();
}

/* ---- entries ------------------------------------------------------------ */

static void watch_put(const char *p, size_t n) {
    if (watch_gone) {
        return;
    }
    if (n + sizeof(n) > sizeof(watch_queue) - watch_queued) {
        watch_lost++;
        return;
    }
    memcpy(watch_queue + watch_queued, &n, sizeof(n));
    memcpy(watch_queue + watch_queued + sizeof(n), p, n);
    watch_queued += sizeof(n) + n;
}

/* Write what the log takes now. */
static void watch_flush(void) {
    while (watch_queued > 0) {
        size_t n;
        int rc;

        memcpy(&n, watch_queue, sizeof(n));
        rc = watch_os_log(watch_queue + sizeof(n), n);
        if (rc == 0) {
            return;
        }
        if (rc < 0) {
            watch_gone = 1;
            watch_queued = 0;
            return;
        }
        watch_lost += rc == WATCH_LOG_LOST;
        n += sizeof(n);
        watch_queued -= n;
        memmove(watch_queue, watch_queue + n, watch_queued);
        if (watch_queued == 0 && watch_lost > 0 && rc != WATCH_LOG_LOST) {
            unsigned long lost = watch_lost;

            watch_lost = 0;
            watch_log(MODRB_ENTRY_WARNING,
                      "%lu lines are lost: the log took nothing for a time",
                      lost);
        }
    }
}

/*
 * What stands before the text, as httpd's default format has it
 * (do_errorlog_default): in a file or pipe with the time; for syslog that is in
 * its own head, as glibc's syslog() writes it, with the app's pid where that
 * has its caller's, and trace1 to trace8 as debug.
 *   https://www.rfc-editor.org/rfc/rfc3164#section-4.1
 */
static size_t watch_entry_head(char *buf, size_t n, int level, long pid) {
    char when[64];
    char rest[32];
    int len;

    watch_os_time(when, sizeof(when), rest, sizeof(rest));
    if (watch_facility < 0) {
        len = snprintf(buf, n, "[%s%s]", when, rest);
    } else {
        if (when[8] == '0') { /* "Sun Dec 07": there it is a blank */
            when[8] = ' ';
        }
        len = snprintf(
            buf, n, "<%d>%s %s[%ld]:",
            watch_facility |
                (level < MODRB_ENTRY_DEBUG ? level : MODRB_ENTRY_DEBUG),
            when + 4, watch_tag, pid);
    }
    len += snprintf(buf + len, n - (size_t)len, " [rb:%s] [pid %ld] ",
                    modrb_entry_level(level), pid);

    return (size_t)len;
}

/* One line, in as many entries as it needs. escape: it is the app's. */
static void watch_entry(int level, long pid, const char *what, const char *p,
                        size_t n, int escape) {
    char buf[WATCH_ENTRY_MAX];
    size_t max = watch_os_log_max();

    if (!modrb_entry_wanted(level, watch_level, watch_facility >= 0)) {
        return;
    }
    do {
        size_t len = watch_entry_head(buf, sizeof(buf), level, pid);
        size_t used = n;

        len += (size_t)snprintf(buf + len, sizeof(buf) - len, "%s", what);
        if (escape) {
            len += modrb_entry_escape(buf + len, max - len - 1, p, &used);
        } else {
            size_t i;

            used = n < max - len - 1 ? n : max - len - 1;
            for (i = 0; i < used; i++) {
                unsigned char c = (unsigned char)p[i];

                buf[len++] = c < 0x20 || c == 0x7f ? '?' : (char)c;
            }
        }
        if (watch_facility < 0) {
            buf[len++] = '\n';
        }
        watch_put(buf, len);
        p += used;
        n -= used;
    } while (n > 0);
}

void watch_log(int level, const char *fmt, ...) {
    char what[320];
    char buf[1024];
    va_list ap;

    snprintf(what, sizeof(what), "mod_rb: vhost app %.255s: ", watch_name);
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    watch_entry(level, watch_os_pid(), what, buf, strlen(buf), 0);
    watch_flush();
}

void watch_out_host(int level, long pid, const char *text) {
    watch_entry(level, pid, "", text, strlen(text), 0);
    watch_flush();
}

/* ---- the app's output --------------------------------------------------- */

static void watch_line_out(int i, const char *p, size_t n) {
    if (n > 0 && p[n - 1] == '\r') {
        n--;
    }
    watch_entry(watch_app_level, watch_streams[i].pid,
                i % 2 == 0 ? "mod_rb stdout: " : "mod_rb stderr: ", p, n, 1);
    watch_flush();
}

/* The whole lines a stream has, until the log takes no more. */
static void watch_lines(int i) {
    watch_stream_t *s = &watch_streams[i];
    size_t start = 0;

    while (watch_queued == 0 && start < s->have) {
        const char *end = memchr(s->buf + start, '\n', s->have - start);
        size_t n =
            end != NULL ? (size_t)(end - s->buf) - start : s->have - start;

        if (end == NULL && s->open && n < sizeof(s->buf)) {
            break; /* the rest is still to come */
        }
        watch_line_out(i, s->buf + start, n);
        start += n + (end != NULL);
    }
    s->have -= start;
    memmove(s->buf, s->buf + start, s->have);
}

static void watch_stream(int i, int reads) {
    watch_stream_t *s = &watch_streams[i];

    for (;;) {
        long n;

        watch_lines(i);
        if (watch_queued > 0 || !s->open || reads-- == 0) {
            return;
        }
        n = watch_os_out_read(i, s->buf + s->have, sizeof(s->buf) - s->have);
        if (n == 0) {
            return; /* nothing more now */
        }
        if (n < 0) {
            s->open = 0;
        } else {
            s->have += (size_t)n;
        }
    }
}

static int watch_busy(int i) {
    return watch_streams[i].open || watch_streams[i].have > 0;
}

/* Give up what is left of the modrb_host before. */
static void watch_old_end(void) {
    int left = 0;
    int i;

    for (i = WATCH_OUTS / 2; i < WATCH_OUTS; i++) {
        left += watch_busy(i);
        watch_os_out_close(i);
        watch_streams[i].open = 0;
        watch_streams[i].have = 0;
    }
    watch_old_until = 0;
    if (left > 0 && !watch_gone) {
        watch_log(MODRB_ENTRY_WARNING,
                  "the last output of the modrb_host that ended is lost: the "
                  "log didn't take it in time");
    }
}

void watch_out_pump(int reads) {
    int i;

    watch_flush();
    for (i = WATCH_OUTS - 1; i >= 0; i--) {
        watch_stream(i, reads);
    }
    if (watch_old_until != 0) {
        for (i = WATCH_OUTS / 2; i < WATCH_OUTS && !watch_busy(i); i++) {
            ;
        }
        if (i == WATCH_OUTS) {
            watch_old_until = 0;
        } else if (watch_os_now() >= watch_old_until) {
            watch_old_end();
        }
    }
}

void watch_out_next(void) {
    int i;

    if (watch_old_until != 0) {
        watch_old_end();
    }
    for (i = 0; i < WATCH_OUTS / 2; i++) {
        if (watch_busy(i)) {
            watch_old_until = watch_os_now() + WATCH_OLD_MS;
        }
        watch_streams[i + WATCH_OUTS / 2] = watch_streams[i];
        watch_os_out_move(i, i + WATCH_OUTS / 2);
        watch_streams[i].open = 0;
        watch_streams[i].have = 0;
    }
}

void watch_out_open(long pid) {
    int i;

    for (i = 0; i < WATCH_OUTS / 2; i++) {
        watch_streams[i].open = 1;
        watch_streams[i].pid = pid;
    }
}

int64_t watch_out_due(void) { return watch_old_until; }

int watch_out_waits(void) { return watch_queued > 0; }

int watch_out_reads(int i) {
    return watch_queued == 0 && watch_streams[i].open;
}

void watch_out_end(int outputs) {
    int64_t until = watch_os_now() + WATCH_LOG_MS;
    int64_t left;

    while ((left = until - watch_os_now()) > 0) {
        int busy = 0;
        int i;

        watch_out_pump(1);
        for (i = 0; outputs && i < WATCH_OUTS; i++) {
            busy |= watch_busy(i);
        }
        if (!busy && watch_queued == 0) {
            break;
        }
        /* An output has its end soon: nothing that could write lives. */
        watch_os_log_wait(watch_queued > 0 ? (int)left : 0);
    }
    watch_os_log_end(left > 0 ? (int)left : 0);
}
