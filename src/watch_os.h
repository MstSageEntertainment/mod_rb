/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * modrb_watch's own header (per-vhost apps F6). watch.c has the rules, the same
 * on every platform: when an app counts as failed, when it is started again,
 * what is logged, how long anything may take. watch_linux.c and watch_win.c
 * have main and what the system does differently, watch_out.c the way to the
 * log. No Ruby, no httpd, no APR.
 */

#ifndef MODRB_WATCH_OS_H
#define MODRB_WATCH_OS_H

#include "log_entry.h"
#include "watch.h"

#include <stddef.h>
#include <stdint.h>

/* The delays before each start after a failure are watch.c's; this many. */
#define WATCH_NDELAYS 5

#define WATCH_INPUT_S 10  /* for the parent to write the startup input */
#define WATCH_GIVE_S 30   /* for modrb_host to ask for it and read it */
#define WATCH_STOP_S 10   /* for modrb_host to stop once its stdin is closed */
#define WATCH_CLEAR_S 10  /* for processes to be gone once killed */
#define WATCH_SCAN_MS 20  /* between two looks for what is left */
#define WATCH_LOG_MS 1000 /* for the last lines, as the watcher ends */

/* host.h's MODRB_HOST_ASK, on Linux. */
#define WATCH_HOST_ASK '>'

/* host_input.c's layout and limits. */
#define WATCH_HEAD 12
#define WATCH_TOKEN 32
#define WATCH_INPUT_MAX (1024u * 1024u)
#define WATCH_INPUT_MIN (WATCH_TOKEN + 4 + 4)

#define WATCH_NOTICE MODRB_ENTRY_NOTICE
#define WATCH_ERR MODRB_ENTRY_ERR
#define WATCH_CRIT MODRB_ENTRY_CRIT

/* The outputs that may be open at once: two of the modrb_host that runs and two
 * of the one before. */
#define WATCH_OUTS 4
/* An entry of the log: as httpd has it, and what a pipe takes in one piece also
 * if others write to it (PIPE_BUF). */
#define WATCH_ENTRY_MAX 8192
#define WATCH_ENTRY_PIPE 4096

enum {
    WATCH_ASKING,  /* started, its question hasn't come (Linux) */
    WATCH_GIVING,  /* being given the startup input */
    WATCH_LOADING, /* until READY, however long that takes */
    WATCH_RUNNING,
    WATCH_ENDING, /* killed, not reaped yet */
    WATCH_NONE    /* no modrb_host: a delay, or never again */
};

typedef struct {
    const char *dir;
    char build[128]; /* " VERSION REVISION" */
    long parent;     /* httpd's parent (Linux) */
    char **program;

    unsigned char *input; /* the startup input, kept for each start */
    size_t input_len;

    int phase;
    long host;  /* its pid; 0: none */
    int reaped; /* it has ended: its pid may be another process's */
    char line[WATCH_ENTRY_MAX + 8]; /* from the control channel */
    size_t line_len;
    int line_lost; /* the line is too long: skip to its end */
    int was_ready;
    const char *why; /* why it was killed, for the line about its end */
    int silent;      /* that line has been written already */
    int64_t limit;   /* of ASKING, GIVING, ENDING and a stop; ms, 0: none */

    int64_t failures[WATCH_NDELAYS + 1];
    int nfailures;
    int given_up;
    int64_t due; /* when to start the next one */

    int leftovers;       /* what it started may still be there */
    int64_t clear_since; /* since when that is being killed */
    int stuck;           /* something can't be ended, and that was logged */
    int stopping;
} watch_t;

/* ---- watch.c ------------------------------------------------------------ */

/* The arguments (watch.h). Returns 0, or -1 with the usage on stderr. */
int watch_options(watch_t *w, int argc, char **argv);

/* The time a limit of s seconds takes, in ms. */
int64_t watch_wait_ms(int s);

uint32_t watch_be32(const unsigned char *p);

/* The startup input's header: NULL and the length of the rest, or why not. A
 * reason never holds a name or a value. */
const char *watch_input_head(const unsigned char *head, uint32_t *len);
/* Is what follows the header well formed? listener: how long the listener's
 * data must be. */
int watch_input_ok(const unsigned char *p, size_t left, uint32_t listener);

/* From the control channel. */
void watch_said(watch_t *w, const char *buf, size_t n);
/* modrb_host has taken all of the startup input. */
void watch_given(watch_t *w);
/* It has ended; how: "with exit code 1", "by signal 9 (Killed)". */
void watch_ended(watch_t *w, const char *how);
/* What an exit code of host.h's means, for how; "" for any other. */
const char *watch_code(long code);
/* The generation is over, or httpd's parent is gone. */
void watch_stop(watch_t *w);

/* Until the app has ended and nothing of it is left. Returns the exit code. */
int watch_run(watch_t *w);

/* ---- watch_out.c -------------------------------------------------------- */

/* The app's name for the log, LogLevel, and RubyOutputLevel. */
void watch_out_options(const char *name, int level, int app_level);
/* The log is syslog, with this facility and tag. */
void watch_out_syslog(int facility, const char *tag);
/* One line of the watcher's in the log. */
void watch_log(int level, const char *fmt, ...);
/* One of modrb_host's, which has escaped it. */
void watch_out_host(int level, long pid, const char *text);
/* Read and write what is possible now; reads: at most, from each output. */
void watch_out_pump(int reads);
/* Another modrb_host is about to be started: what is left of the last one's
 * output has its own time. Then: it runs. */
void watch_out_next(void);
void watch_out_open(long pid);
/* When to pump at the latest (0: whenever), whether the log is waited for, and
 * whether this output is read now. */
int64_t watch_out_due(void);
int watch_out_waits(void);
int watch_out_reads(int i);
/* The watcher ends: write what is left, within WATCH_LOG_MS. outputs: nothing
 * of the app lives, so its output has an end to wait for. */
void watch_out_end(int outputs);

/* ---- the platform's ----------------------------------------------------- */

#define WATCH_OS_ERROR 256

int64_t watch_os_now(void); /* ms, a clock that only goes forward */
long watch_os_pid(void);
/* "Sun Dec 27 14:00:00" and what follows it: ".123456 2026". */
void watch_os_time(char *when, size_t n, char *rest, size_t m);
/* Write an entry of at most watch_os_log_max bytes, if the log takes it now.
 * Returns 1: that is done (also if the log can't take it at all), 0: not now,
 * -1: nobody reads the log any more, WATCH_LOG_LOST: the entry is lost, the
 * next one may not be. */
#define WATCH_LOG_LOST 2
int watch_os_log(const char *p, size_t n);
size_t watch_os_log_max(void);
void watch_os_syslog(void); /* the log is syslog; before the first entry */
/* Wait at most ms until the log may take one (0: just a moment); then, at the
 * end, until the last one is written. */
void watch_os_log_wait(int ms);
void watch_os_log_end(int ms);
/* Read from output i: how much, 0: nothing now, -1: its end; it is closed then.
 */
long watch_os_out_read(int i, char *buf, size_t n);
void watch_os_out_close(int i);
void watch_os_out_move(int from, int to);
void watch_os_state(uint32_t v);

/* Start modrb_host with its outputs, 0 (stdout) and 1, and set w->host. Returns
 * 0; or -1 and why, for the log ("": that was logged). */
int watch_os_start(watch_t *w, char *why, size_t n);
/* End modrb_host, and nothing else. */
void watch_os_kill(watch_t *w);
/* Close its stdin, at whose end it stops. */
void watch_os_hang_up(watch_t *w);
/* After its end: close what is still open for it. */
void watch_os_forget(watch_t *w);
/* End everything it left behind. */
void watch_os_clear(void);
/* Sleep until something happens, ms at most (-1: no limit), and deal with it;
 * leftovers is 0 once nothing is left. Returns 0, or -1, logged. */
int watch_os_wait(watch_t *w, int ms);

#endif /* MODRB_WATCH_OS_H */