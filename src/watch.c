/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * modrb_watch: the small program between httpd's parent and one vhost app's
 * modrb_host (per-vhost apps F6). It starts modrb_host, gives it the startup
 * input, starts it again when it ends, and leaves nothing of it behind. httpd's
 * parent takes some exit codes of a child as a reason to stop, so no code of an
 * app reaches it: this one exits with 0 or 1 only. No Ruby, no httpd, no APR;
 * asleep while the app runs.
 *
 * This file has the rules, watch_out.c the way to the log; watch_linux.c and
 * watch_win.c have the rest (watch_os.h).
 */

#include "watch_os.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The delays before each start after a failure, and the time in which one more
 * failure than there are delays is one too many. */
static const int watch_delays[WATCH_NDELAYS] = {0, 15, 45, 120, 240};
#define WATCH_WINDOW_S 600

/* At its end, that many reads of each output: more than a pipe holds, and not
 * for ever if something else still writes. */
#define WATCH_END_READS 64

/* host.h's exit codes that the log explains. */
#define WATCH_EXIT_ABORT 42
#define WATCH_EXIT_STUCK 43

#ifdef MODRB_WATCH_TEST
/* The test build's clock: divisors from the environment. */
static int watch_div(const char *name) {
    const char *v = getenv(name);

    return v != NULL && atoi(v) > 0 ? atoi(v) : 1;
}
#define WATCH_DELAY_MS(s) ((s) * 1000L / watch_div("MODRB_WATCH_TEST_DELAYS"))
#define WATCH_WAIT_MS(s) ((s) * 1000L / watch_div("MODRB_WATCH_TEST_WAITS"))
#else
#define WATCH_DELAY_MS(s) ((s) * 1000L)
#define WATCH_WAIT_MS(s) ((s) * 1000L)
#endif

int64_t watch_wait_ms(int s) { return WATCH_WAIT_MS(s); }

/* A level, 0 to 15, or -1. */
static int watch_level_arg(const char *s) {
    char *end;
    long n = strtol(s, &end, 10);

    return end != s && *end == '\0' && n >= 0 && n < MODRB_ENTRY_LEVELS ? (int)n
                                                                        : -1;
}

int watch_options(watch_t *w, int argc, char **argv) {
    int level = MODRB_ENTRY_DEBUG;
    int app_level = MODRB_ENTRY_NOTICE;
#ifndef _WIN32
    int facility = -1;
    const char *tag = NULL;
#endif
    const char *version = NULL;
    const char *revision = NULL;
    char *name = NULL;
    int i;

    for (i = 1; i + 1 < argc && strcmp(argv[i], "--") != 0; i += 2) {
        if (!strcmp(argv[i], "--name")) {
            name = argv[i + 1];
#ifndef _WIN32
        } else if (!strcmp(argv[i], "--parent")) {
            w->parent = atol(argv[i + 1]);
#endif
        } else if (!strcmp(argv[i], "--version")) {
            version = argv[i + 1];
        } else if (!strcmp(argv[i], "--revision")) {
            revision = argv[i + 1];
        } else if (!strcmp(argv[i], "--dir")) {
            w->dir = argv[i + 1];
        } else if (!strcmp(argv[i], "--log-level")) {
            level = watch_level_arg(argv[i + 1]);
        } else if (!strcmp(argv[i], "--output-level")) {
            app_level = watch_level_arg(argv[i + 1]);
#ifndef _WIN32
        } else if (!strcmp(argv[i], "--syslog")) {
            facility = atoi(argv[i + 1]);
        } else if (!strcmp(argv[i], "--syslog-tag")) {
            tag = argv[i + 1];
#endif
        } else {
            break;
        }
    }
    if (i + 1 >= argc || strcmp(argv[i], "--") != 0 || name == NULL ||
#ifndef _WIN32
        w->parent <= 0 || (facility >= 0) != (tag != NULL) ||
        facility > (127 << 3) || (facility > 0 && facility % 8 != 0) ||
#endif
        version == NULL || revision == NULL || level < 0 || app_level < 0) {
        fprintf(stderr, "usage: modrb_watch --name NAME "
#ifndef _WIN32
                        "--parent PID "
#endif
                        "--version V "
                        "--revision R [--dir DIR] [--log-level N] "
                        "[--output-level N] "
#ifndef _WIN32
                        "[--syslog FACILITY --syslog-tag TAG] "
#endif
                        "-- PROGRAM ARGUMENT... "
                        "(httpd starts it, for an app in a <VirtualHost>)\n");
        return -1;
    }
    w->program = argv + i + 1;
    snprintf(w->build, sizeof(w->build), " %s %s", version, revision);
    watch_out_options(name, level, app_level);
#ifndef _WIN32
    if (tag != NULL) {
        watch_out_syslog(facility, tag);
    }
#endif
    for (; *name != '\0'; name++) {
        if (iscntrl((unsigned char)*name)) {
            *name = '?'; /* a newline would start a line of its own */
        }
    }

    return 0;
}

/* ---- the startup input -------------------------------------------------- */

uint32_t watch_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* The next string, as modrb_host will want it: not empty, no NUL. */
static int watch_str(const unsigned char **p, size_t *left,
                     const unsigned char **s, uint32_t *n) {
    if (*left < 4) {
        return -1;
    }
    *n = watch_be32(*p);
    *p += 4;
    *left -= 4;
    if (*n == 0 || *n > *left || memchr(*p, 0, *n) != NULL) {
        return -1;
    }
    *s = *p;
    *p += *n;
    *left -= *n;

    return 0;
}

/* The input is checked here, and modrb_host checks it again, so that a wrong
 * one is an error at once and not six failures. */
const char *watch_input_head(const unsigned char *head, uint32_t *len) {
    if (memcmp(head, "modrbs", 6) != 0) {
        return "it is not startup input";
    }
    if (((head[6] << 8) | head[7]) != 2) {
        return "it has another version";
    }
    *len = watch_be32(head + 8);
    if (*len > WATCH_INPUT_MAX) {
        return "it is too large";
    }
    if (*len < WATCH_INPUT_MIN) {
        return "it is malformed";
    }

    return NULL;
}

int watch_input_ok(const unsigned char *p, size_t left, uint32_t listener) {
    const unsigned char *s;
    uint32_t count;
    uint32_t n;

    if (left < WATCH_INPUT_MIN + (size_t)listener ||
        watch_be32(p + WATCH_TOKEN) != listener) {
        return 0;
    }
    p += listener;
    left -= listener;
    count = watch_be32(p + WATCH_TOKEN + 4);
    p += WATCH_INPUT_MIN;
    left -= WATCH_INPUT_MIN;
    for (; count > 0; count--) {
        if (watch_str(&p, &left, &s, &n) != 0 || memchr(s, '=', n) != NULL ||
            watch_str(&p, &left, &s, &n) != 0) {
            return 0;
        }
    }

    return left == 0;
}

/* ---- modrb_host's life -------------------------------------------------- */

/* Count a failure at time t and decide what comes next. */
static void watch_failed(watch_t *w, int64_t t) {
    int kept = 0;
    int i;

    for (i = 0; i < w->nfailures; i++) {
        if (t - w->failures[i] < WATCH_DELAY_MS(WATCH_WINDOW_S)) {
            w->failures[kept++] = w->failures[i];
        }
    }
    w->failures[kept++] = t;
    w->nfailures = kept;

    if (kept > WATCH_NDELAYS) {
        w->given_up = 1;
        watch_os_state(MODRB_APP_FAILED);
        watch_log(WATCH_CRIT,
                  "%d failures in %d s; it is not started again until httpd is "
                  "restarted, and its requests get 503",
                  kept, WATCH_WINDOW_S);
        return;
    }

    watch_os_state(watch_delays[kept - 1] == 0 ? MODRB_APP_STARTING
                                               : MODRB_APP_WAITING);
    w->due = t + WATCH_DELAY_MS(watch_delays[kept - 1]);
    if (watch_delays[kept - 1] == 0) {
        watch_log(WATCH_NOTICE, "starting it again now (failure %d in %d s)",
                  kept, WATCH_WINDOW_S);
    } else {
        watch_log(WATCH_NOTICE,
                  "starting it again in %d s (failure %d in %d s)",
                  watch_delays[kept - 1], kept, WATCH_WINDOW_S);
    }
}

static void watch_start(watch_t *w) {
    char why[WATCH_OS_ERROR];

    w->phase = WATCH_NONE;
    watch_os_state(MODRB_APP_STARTING);
    watch_out_next();
    if (watch_os_start(w, why, sizeof(why)) != 0) {
        int64_t t = watch_os_now();

        w->host = 0;
        w->clear_since = t;
        if (why[0] != '\0') {
            watch_log(WATCH_ERR, "can't start modrb_host: %s", why);
        }
        watch_failed(w, t);
        return;
    }

#ifdef _WIN32
    w->phase = WATCH_GIVING; /* there it doesn't ask */
#else
    w->phase = WATCH_ASKING;
#endif
    w->limit = watch_os_now() + WATCH_WAIT_MS(WATCH_GIVE_S);
    w->reaped = 0;
    w->line_len = 0;
    w->line_lost = 0;
    w->was_ready = 0;
    w->why = NULL;
    w->silent = 0;
    w->leftovers = 1;
    w->stuck = 0;
    watch_out_open(w->host);
    watch_log(WATCH_NOTICE, "started modrb_host, pid %ld", w->host);
}

/* End modrb_host now; the rest follows when it has been reaped. */
static void watch_kill(watch_t *w, const char *why) {
    w->why = why;
    w->phase = WATCH_ENDING;
    w->limit = watch_os_now() + WATCH_WAIT_MS(WATCH_CLEAR_S);
    if (!w->reaped) {
        watch_os_kill(w);
    }
}

/* Not the modrb_host of this httpd: another try would find the same one. */
static void watch_other(watch_t *w) {
    watch_kill(w, NULL);
    w->silent = 1;
    w->given_up = 1;
    watch_os_state(MODRB_APP_FAILED);
    watch_log(
        WATCH_CRIT,
        "modrb_host isn't the one of the running httpd's mod_rb (%s); it "
        "was ended and is not started again until httpd is restarted, and "
        "its requests get 503",
        w->build + 1);
}

/* A whole line from the control channel. */
static void watch_line(watch_t *w) {
    const char *p = w->line;

    if (p[0] == 'L' && p[1] >= '0' && p[1] <= '7' && p[2] == ' ') {
        watch_out_host(p[1] - '0', w->host, p + 3);
        return;
    }
    if (p[0] == 'E' && p[1] == ' ') { /* before it was modrb_host */
        watch_log(WATCH_ERR, "%s", p + 2);
        return;
    }
    if (w->phase != WATCH_LOADING || strncmp(p, "READY ", 6) != 0) {
        return; /* STOPPED, or nothing for us */
    }
    p += 6;
    while (isdigit((unsigned char)*p)) {
        p++;
    }
    if (strcmp(p, w->build) != 0) {
        watch_other(w);
        return;
    }
    w->phase = WATCH_RUNNING;
    w->was_ready = 1;
    if (!w->stopping) {
        watch_os_state(MODRB_APP_READY);
    }
}

void watch_said(watch_t *w, const char *buf, size_t n) {
    size_t i;

    for (i = 0; i < n; i++) {
        if (w->phase == WATCH_ASKING && w->line_len == 0 && buf[i] != 'L' &&
            buf[i] != 'E') {
            if (buf[i] == WATCH_HOST_ASK) {
                w->phase = WATCH_GIVING;
            } else {
                watch_other(w);
            }
        } else if (buf[i] != '\n') {
            if (w->line_len < sizeof(w->line) - 1) {
                w->line[w->line_len++] = buf[i];
            } else {
                w->line_lost = 1;
            }
        } else {
#ifdef _WIN32
            /* modrb_host's descriptor is in text mode there. */
            if (w->line_len > 0 && w->line[w->line_len - 1] == '\r') {
                w->line_len--;
            }
#endif
            w->line[w->line_len] = '\0';
            w->line_len = 0;
            if (!w->line_lost) {
                watch_line(w);
            }
            w->line_lost = 0;
        }
    }
}

void watch_given(watch_t *w) {
    w->phase = WATCH_LOADING;
    w->limit = w->stopping ? w->limit : 0;
}

const char *watch_code(long code) {
    return code == WATCH_EXIT_ABORT   ? " (the app aborted)"
           : code == WATCH_EXIT_STUCK ? " (its stop took too long)"
                                      : "";
}

void watch_ended(watch_t *w, const char *how) {
    const char *when = w->was_ready ? "" : " before it was ready";
    int level = WATCH_ERR;
    int64_t t = watch_os_now();

    watch_out_pump(WATCH_END_READS); /* what it wrote stands before its end */
    if (w->stopping) {
        level = WATCH_NOTICE;
        when = " after it was asked to stop";
    }
    if (!w->silent) {
        watch_log(level, "modrb_host, pid %ld, ended %s%s%s%s", w->host, how,
                  when, w->why != NULL ? ": " : "",
                  w->why != NULL ? w->why : "");
    }

    w->host = 0;
    w->phase = WATCH_NONE;
    w->limit = 0;
    w->stuck = 0;
    w->clear_since = t;
    watch_os_forget(w);
    if (!w->stopping && !w->given_up) {
        watch_failed(w, t);
    }
}

void watch_stop(watch_t *w) {
    if (w->stopping) {
        return;
    }
    w->stopping = 1;
    if (w->phase == WATCH_ENDING || w->host == 0) {
        w->clear_since = watch_os_now();
        w->stuck = 0;
    }
    if (w->host != 0) {
        watch_os_hang_up(w); /* modrb_host stops at its EOF */
        w->limit = watch_os_now() + WATCH_WAIT_MS(WATCH_STOP_S);
    }
}

/* A limit has passed. Returns whether to give up on an orderly end. */
static int watch_late(watch_t *w) {
    if (w->host != 0 && w->phase != WATCH_ENDING) {
        watch_kill(w, w->stopping
                          ? "it did not stop within 10 s and was killed"
                          : "it did not take its startup input within 30 s and "
                            "was killed");
        return 0;
    }
    if (!w->stuck) {
        w->stuck = 1;
        watch_log(WATCH_ERR, "a process of it can't be ended%s",
                  w->stopping ? "" : "; it is not started again before that");
    }
    w->limit = 0;

    return w->stopping; /* httpd must be able to end */
}

/* How long to sleep, in ms; -1: until something happens. */
static int watch_timeout(const watch_t *w) {
    int64_t old = watch_out_due();
    int64_t until = 0;
    int64_t left;

    if (w->host != 0) {
        until = w->limit;
    } else if (w->leftovers) {
        return WATCH_SCAN_MS;
    } else if (!w->given_up) {
        until = w->due;
    }
    if (until == 0 || (old != 0 && old < until)) {
        until = old;
    }
    if (until == 0) {
        return -1;
    }
    left = until - watch_os_now();

    return left > 0 ? (int)left : 0;
}

int watch_run(watch_t *w) {
    watch_start(w);
    for (;;) {
        if (watch_os_wait(w, watch_timeout(w)) != 0) {
            return 1; /* the app ends with its watcher */
        }
        watch_out_pump(1);

        if (w->host != 0) {
            if (w->limit != 0 && watch_os_now() >= w->limit && watch_late(w)) {
                return 1;
            }
        } else if (w->leftovers) {
            watch_os_clear();
            if (watch_os_now() - w->clear_since >
                    WATCH_WAIT_MS(WATCH_CLEAR_S) &&
                watch_late(w)) {
                return 1;
            }
        } else if (w->stopping) {
            return 0;
        } else if (!w->given_up && watch_os_now() >= w->due) {
            watch_start(w);
        }
    }
}