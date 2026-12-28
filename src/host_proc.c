/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - what the core (rb_vm.c, rb_rack.c, req_queue.c) asks of its host
 * when the host is not httpd: log lines, the queue's depth, the abort counter
 * and restart, the crash guard, finding 51's thread handle, and (Windows) the
 * console stop. Plain C, no Ruby headers, no httpd. This file links with the
 * core unmodified.
 */

#include "host.h"

#include "apr_portable.h" /* apr_os_thread_current (finding 51) */
#include <stdarg.h>       /* va_list */
#include <stdio.h>        /* fprintf, vfprintf */

#ifdef _WIN32
#include <windows.h> /* FlsAlloc, FlsSetValue, CloseHandle */
#include <io.h>      /* _write */
#include "apr_version.h"
#else
#include <errno.h>
#include <pthread.h>
#include <unistd.h> /* write */
#endif

/* The stop flag and the exit code it answers with: one per process, set from
 * five places (host.h). */
volatile apr_uint32_t modrb_host_stop = 0;
int modrb_host_exit_code = 0;

/* --max-conns and the worker count, set from argv before the VM starts. */
int modrb_host_max_conns = 8;
int modrb_host_threads = 4;

int modrb_host_control = 0;
int modrb_host_ctrl_fd = -1;

/* --log-level: default notice, as the module's default is. */
int modrb_host_log_level = MODRB_LOG_NOTICE;

/* The level's name for --log-level and the log lines (host.h). */
static const char *const host_log_names[] = {
    "emerg", "alert", "crit", "err", "warning", "notice", "info", "debug"};

int host_log_level_parse(const char *s) {
    int i;
    for (i = 0; i <= 7; i++) {
        if (strcasecmp(s, host_log_names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

void modrb_host_stop_request(int code) {
    /* MODRB_HOST_EXIT_ABORT wins over a plain stop: it is an answer, not just
     * a request to end. */
    if (modrb_host_exit_code != MODRB_HOST_EXIT_ABORT && code != 0) {
        modrb_host_exit_code = code;
    }
    apr_atomic_set32(&modrb_host_stop, 1);
}

/* One line at a time: of two long ones a pipe may mix the parts, and a READY in
 * the middle of another line would be lost. */
void modrb_host_ctrl_write(const char *p, size_t n) {
#ifdef _WIN32
    /* The runtime has a lock for each descriptor. */
    if (modrb_host_ctrl_fd >= 0) {
        _write(modrb_host_ctrl_fd, p, (unsigned)n);
    }
#else
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

    pthread_mutex_lock(&lock);
    while (modrb_host_ctrl_fd >= 0 && n > 0) {
        ssize_t r = write(modrb_host_ctrl_fd, p, n);

        if (r > 0) {
            p += r;
            n -= (size_t)r;
        } else if (r == 0 || errno != EINTR) {
            break;
        }
    }
    pthread_mutex_unlock(&lock);
#endif
}

/* A line for the log, as httpd would escape it. */
static void host_ctrl_line(int level, const char *text) {
    char line[MODRB_LOG_LINE_MAX];
    size_t n = strlen(text);
    size_t len = (size_t)snprintf(line, sizeof(line), "L%d ", level);

    len += modrb_entry_escape(line + len, sizeof(line) - len - 1, text, &n);
    line[len++] = '\n';
    modrb_host_ctrl_write(line, len);
}

void modrb_host_say(int level, const char *fmt, ...) {
    char text[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (modrb_host_control) {
        host_ctrl_line(level, text);
    } else {
        fprintf(stderr, "%s\n", text);
    }
}

/*
 * A server-level log line. The host has no httpd error log. With --control it
 * goes to modrb_watch, which writes it to the log as httpd would: the error, if
 * there is one, then the text. Otherwise to stderr (fd 1 is pointed at stderr
 * too, so app output and these share it), with the level's name and the
 * caller's MODRB_LOG_MARK. --log-level filters it: a line above the level is
 * not printed. With --control a notice always goes on (finding 57): whether the
 * log takes it whatever LogLevel says, as a file does and syslog doesn't, is
 * for modrb_watch to know (modrb_entry_wanted).
 */
void modrb_log_error(const char *file, int line, int level, apr_status_t rv,
                     modrb_srv_t *s, const char *fmt, ...) {
    const char *name = (level >= 0 && level <= 7) ? host_log_names[level] : "?";
    char buf[MODRB_LOG_LINE_MAX + 256];
    va_list ap;
    int limit = modrb_host_log_level;
    int n, m, len;

    if (modrb_host_control && limit < MODRB_LOG_NOTICE) {
        limit = MODRB_LOG_NOTICE;
    }
    if (level > limit) {
        return;
    }

    (void)s; /* one process, one log: no per-server routing */

    if (modrb_host_control) {
        n = 0;
        if (rv != APR_SUCCESS) {
            char st[128];

            n = snprintf(buf, sizeof(buf), "(%d)%s: ", (int)rv,
                         apr_strerror(rv, st, sizeof(st)));
        }
        va_start(ap, fmt);
        vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
        va_end(ap);
        host_ctrl_line(level, buf);
        return;
    }

    /* Build the whole line - prefix, message, the status text when rv is set,
     * the newline - then write it in one call. fd 2 has other writers (the
     * app's own $stderr, whose write releases the GVL) and the workers log at
     * once, so a line written in pieces can interleave with theirs; one call
     * cannot. The status text rides along when there is one: the only call
     * passing a non-zero rv is rb_vm.c's worker-exit line, not a request's. */
    n = snprintf(buf, sizeof(buf), "mod_rb: %s: %s:%d: ", name, file, line);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return;
    }
    va_start(ap, fmt);
    m = vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    va_end(ap);
    if (m < 0) {
        return;
    }
    len = n + m;
    if (len > (int)sizeof(buf) - 160) {
        len = (int)sizeof(buf) - 160; /* leave room for the status + newline */
    }
    if (rv != APR_SUCCESS) {
        char st[128];
        apr_strerror(rv, st, sizeof(st));
        m = snprintf(buf + len, sizeof(buf) - (size_t)len, " [%s]", st);
        if (m > 0) {
            len += m;
            if (len > (int)sizeof(buf) - 2) {
                len = (int)sizeof(buf) - 2;
            }
        }
    }
    buf[len] = '\n';
    fwrite(buf, 1, (size_t)len + 1, stderr);
}

/* The queue's depth: this process serves at most --max-conns at once. */
int modrb_host_max_threads(void) { return modrb_host_max_conns; }

/* No counter directory (counting is finding 6): the abort never trips a
 * window, so modrb_abort_failed reports 0 and modrb_abort_record never fails.
 */
int modrb_abort_failed(void) { return 0; }

int modrb_abort_record(modrb_srv_t *s, int *n) {
    (void)s;
    *n = 0;
    return 0;
}

/* Finding 55: set the stop flag with the abort's exit code. From here on new
 * connections wait for the next process, the running ones have HOST_DRAIN_MS,
 * and the watchdog ends an at_exit that never returns. */
void modrb_abort_begun(modrb_srv_t *s) {
    (void)s;
    modrb_host_stop_request(MODRB_HOST_EXIT_ABORT);
}

/* The stop was asked for as the abort began; main joins the VM thread. */
void modrb_abort_recycle(modrb_srv_t *s, apr_pool_t *pchild) {
    (void)s;
    (void)pchild;
}

/* host_main.c's watchdog ends the process. */
void modrb_vm_stuck(modrb_srv_t *s) { (void)s; }

/* A no-op: a crash ends the process with its own code, and finding 6 counts
 * it. */
void modrb_crash_guard_thread(void) {}

#ifdef WIN32
/*
 * Finding 51: a worker thread that ends must not leave a handle to itself. On
 * a thread APR did not create, APR 1.7.6 duplicates a real handle and caches
 * it in a TLS slot nothing closes (mod_rb.c's comment, checked 2026-12-16).
 * The module closes it in DllMain at DLL_THREAD_DETACH; the host is an EXE,
 * so it uses an FLS callback, which Microsoft documents as running on thread
 * exit (winnt.h, PFLS_CALLBACK_FUNCTION;
 * https://learn.microsoft.com/en-us/windows/win32/api/fibersapi/nf-fibersapi-flsalloc).
 * modrb_worker_thread_mark takes the handle into the FLS slot; the callback
 * closes it as the thread's last code. Only marked threads (workers) have a
 * value in the slot, so the main thread - whose handle must outlive it - is
 * untouched.
 */
static DWORD host_fls_index = FLS_OUT_OF_INDEXES;

static void CALLBACK host_fls_callback(PVOID data) {
    if (data != NULL) {
        CloseHandle((HANDLE)data);
    }
}

void host_proc_init(void) { host_fls_index = FlsAlloc(host_fls_callback); }

void modrb_worker_thread_mark(void) {
#if APR_MAJOR_VERSION == 1 && APR_MINOR_VERSION == 7
    if (host_fls_index != FLS_OUT_OF_INDEXES) {
        HANDLE h = (HANDLE)apr_os_thread_current();
        if (h != NULL) {
            FlsSetValue(host_fls_index, (PVOID)h);
        }
    }
#endif
}

/* rb_vm.c's Windows console handler calls this on Ctrl+C, close or shutdown:
 * set the stop flag (exit 0), never join (the accept loop polls). */
void modrb_host_stop_server(void) { modrb_host_stop_request(0); }

#else /* not WIN32 */
void host_proc_init(void) {}
void modrb_worker_thread_mark(void) {}
#endif
