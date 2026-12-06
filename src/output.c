/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - finding 29: the app's stdout and stderr, captured into httpd's
 * error log. Apache side: no Ruby headers (mod_rb.h only).
 *
 * Without it, stdout goes nowhere in a service child (mpm_winnt hands the
 * child NUL as stdout, mpm_winnt.c:1070-1080, which Ruby keeps; a detached
 * Unix httpd has /dev/null there), so Rails' production logger (STDOUT) is
 * lost, and stderr reaches the error log raw (no timestamp, pid or level).
 *
 * RubyStdout / RubyStderr errorlog (the default) replace the child's fd 1 /
 * fd 2 with the write end of a pipe before the VM thread exists (so before
 * ruby_sysinit: on Windows Ruby's init_stdhandle keeps a valid fd 1 instead
 * of opening NUL, win32.c:2698-2700). A reader thread per stream (plain C)
 * splits what arrives into lines and logs each one through ap_log_error at
 * RubyOutputLevel (default notice, which httpd always logs, log.c:1216) as
 * "mod_rb stdout: ..." or "mod_rb stderr: ..." (httpd escapes control
 * characters in it). inherit leaves the fd alone.
 *
 * The capture is process-wide: anything in the child that writes to fd 1 or
 * 2 (a C extension's printf, another module, a process the app spawns, which
 * inherits the pipe) lands there too.
 *
 * The loop guard: the main error log *is* fd 2 (log.c:511-533 dups it onto
 * stderr and sets s_main->error_log to that stderr file). Before fd 2 is
 * replaced, the error log's handle is duplicated and every server_rec that
 * shared it is pointed at the copy, so httpd's own lines (and the reader's)
 * never go through the pipe. Only ap_log_error calls with no server (rare in
 * a running child) still write to fd 2 and come back as "mod_rb stderr:".
 *
 * The drain: closing the write ends ends the readers. It runs in a pchild
 * cleanup (after the VM's pre-cleanup has stopped Ruby), and explicitly
 * before worker/event's exit(0) for the app's restart (finding 33), which
 * skips pchild's cleanups. fd 1 then goes to the null device and fd 2 back to
 * the error log (raw, as before the capture); the readers get up to
 * MODRB_OUT_DRAIN_SEC to log what is left (a process the app spawned may
 * still hold a write end).
 */

#include "mod_rb.h"
#include "apr_portable.h"
#include "apr_thread_cond.h"
#include "apr_thread_mutex.h"

#include <errno.h>  /* errno */
#include <stdio.h>  /* fflush */
#include <string.h> /* memchr, memmove */

#ifdef _WIN32
#include <windows.h>
#include <fcntl.h> /* _O_WRONLY, _O_BINARY */
#include <io.h>    /* _open, _open_osfhandle, _dup2, _close, _get_osfhandle */
#else
#include <fcntl.h>  /* open, fcntl */
#include <unistd.h> /* dup2, close */
#endif

APLOG_USE_MODULE(rb);

/* One log line carries at most this many bytes of output; a longer line is
 * logged in pieces. Below httpd's MAX_STRING_LEN (8192) for the whole
 * error log entry. */
#define MODRB_OUT_LINE_MAX 7680
#define MODRB_OUT_DRAIN_SEC 2

typedef struct {
    const char *name; /* "stdout" or "stderr" */
    int fd;           /* 1 or 2 */
    apr_file_t *rd;   /* the pipe's read end */
    apr_thread_t *thread;
    int done; /* the reader has logged everything; under modrb_out.mutex */
    char buf[MODRB_OUT_LINE_MAX];
    char line[MODRB_OUT_LINE_MAX + 1]; /* buf's line, NUL-terminated */
} modrb_out_stream_t;

static struct {
    apr_pool_t *pool; /* unmanaged: outlives pchild, never destroyed */
    server_rec *s;
    int level;
    apr_file_t *errlog; /* the error log's own handle (the loop guard) */
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int n;
    modrb_out_stream_t *st[2];
    volatile apr_uint32_t drained;
} modrb_out;

/* ---------------------------------------------------------- the fds */

#ifdef _WIN32
static void modrb_out_set_std(int fd) {
    SetStdHandle(fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE,
                 (HANDLE)_get_osfhandle(fd));
}

/* fd 1 / 2 must be open, so that nothing opened later lands on it. */
static void modrb_out_ensure_open(int fd) {
    intptr_t h = _get_osfhandle(fd);

    if (h == -1 || h == -2) {
        int n = _open("NUL", _O_WRONLY | _O_BINARY);

        if (n >= 0 && n != fd) {
            _dup2(n, fd);
            _close(n);
        }
        modrb_out_set_std(fd);
    }
}

/* Point the CRT's fd (which Ruby and C extensions use) and the Win32 std
 * handle at a copy of f's handle. f stays the caller's. */
static apr_status_t modrb_out_point(int fd, apr_file_t *f) {
    apr_os_file_t h;
    HANDLE dup;
    int tmp;
    apr_status_t rv = apr_os_file_get(&h, f);

    if (rv != APR_SUCCESS) {
        return rv;
    }

    /* Inheritable, as the CRT's own handles: a process the app spawns
     * writes into the same pipe. */
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0,
                         TRUE, DUPLICATE_SAME_ACCESS)) {
        return apr_get_os_error();
    }

    tmp = _open_osfhandle((intptr_t)dup, _O_WRONLY | _O_BINARY);
    if (tmp < 0) {
        CloseHandle(dup);
        return APR_EGENERAL;
    }

    if (tmp != fd) {
        if (_dup2(tmp, fd) != 0) {
            _close(tmp);
            return APR_EGENERAL;
        }
        _close(tmp);
    }

    modrb_out_set_std(fd);
    return APR_SUCCESS;
}

static void modrb_out_point_null(int fd) {
    int n = _open("NUL", _O_WRONLY | _O_BINARY);

    if (n >= 0 && n != fd) {
        _dup2(n, fd);
        _close(n);
    }
    modrb_out_set_std(fd);
}
#else
static void modrb_out_ensure_open(int fd) {
    if (fcntl(fd, F_GETFD) == -1) {
        int n = open("/dev/null", O_WRONLY);

        if (n >= 0 && n != fd) {
            dup2(n, fd);
            close(n);
        }
    }
}

static apr_status_t modrb_out_point(int fd, apr_file_t *f) {
    apr_os_file_t h;
    apr_status_t rv = apr_os_file_get(&h, f);

    if (rv != APR_SUCCESS) {
        return rv;
    }

    /* dup2's copy has no FD_CLOEXEC, so a process the app spawns writes
     * into the same pipe. */
    if (h != fd && dup2(h, fd) < 0) {
        return errno;
    }

    return APR_SUCCESS;
}

static void modrb_out_point_null(int fd) {
    int n = open("/dev/null", O_WRONLY);

    if (n >= 0 && n != fd) {
        dup2(n, fd);
        close(n);
    }
}
#endif

/* ---------------------------------------------------------- the readers */

/* One line (or piece of one) to the error log. httpd escapes the message
 * itself (ap_escape_errorlog_item, log.c:1050 and :1100): control
 * characters become \xHH, \r, \t..., backslashes are doubled, so app output
 * that echoes request data can't break a log line or put terminal escapes
 * in it. Only a NUL is left out (the message is a C string), and a \r
 * before the line's \n is dropped. */
static void modrb_out_emit(modrb_out_stream_t *st, const char *p,
                           apr_size_t len) {
    char *e = st->line;
    apr_size_t i;

    if (len > 0 && p[len - 1] == '\r') {
        len--;
    }

    for (i = 0; i < len; i++) {
        if (p[i] != '\0') {
            *e++ = p[i];
        }
    }
    *e = '\0';

    ap_log_error(APLOG_MARK, modrb_out.level, 0, modrb_out.s, "mod_rb %s: %s",
                 st->name, st->line);
}

static void *APR_THREAD_FUNC modrb_out_reader(apr_thread_t *thread,
                                              void *data) {
    modrb_out_stream_t *st = data;
    apr_size_t have = 0;

    for (;;) {
        apr_size_t n = MODRB_OUT_LINE_MAX - have;
        apr_size_t start = 0;
        apr_size_t i;
        apr_status_t rv = apr_file_read(st->rd, st->buf + have, &n);

        if (n == 0) {
            if (rv == APR_SUCCESS || APR_STATUS_IS_EINTR(rv)) {
                continue;
            }
            break; /* APR_EOF: every write end is closed */
        }

        /* Only the new bytes can hold a newline: what was kept had none. */
        for (i = have; i < have + n; i++) {
            if (st->buf[i] == '\n') {
                modrb_out_emit(st, st->buf + start, i - start);
                start = i + 1;
            }
        }
        have += n;

        if (start > 0) {
            memmove(st->buf, st->buf + start, have - start);
            have -= start;
        }

        if (have == MODRB_OUT_LINE_MAX) {
            modrb_out_emit(st, st->buf, have);
            have = 0;
        }
    }

    if (have > 0) {
        modrb_out_emit(st, st->buf, have);
    }

    apr_file_close(st->rd);

    apr_thread_mutex_lock(modrb_out.mutex);
    st->done = 1;
    apr_thread_cond_broadcast(modrb_out.cond);
    apr_thread_mutex_unlock(modrb_out.mutex);

    apr_thread_exit(thread, APR_SUCCESS);
    return NULL;
}

/* ---------------------------------------------------------- the drain */

void modrb_output_drain(void) {
    apr_time_t until;
    int i;
    int left = 0;

    if (modrb_out.n == 0 || apr_atomic_cas32(&modrb_out.drained, 1, 0) != 0) {
        return;
    }

    /* Whatever the CRT's own streams still buffer (a C extension's printf;
     * Ruby flushes its own at ruby_cleanup). */
    fflush(stdout);
    fflush(stderr);

    /* Closing the last write end ends each reader. stderr goes back to the
     * error log, raw, as before the capture. */
    for (i = 0; i < modrb_out.n; i++) {
        modrb_out_stream_t *st = modrb_out.st[i];

        if (st->fd == 2 && modrb_out.errlog != NULL &&
            modrb_out_point(2, modrb_out.errlog) == APR_SUCCESS) {
            continue;
        }
        modrb_out_point_null(st->fd);
    }

    until = apr_time_now() + apr_time_from_sec(MODRB_OUT_DRAIN_SEC);

    apr_thread_mutex_lock(modrb_out.mutex);
    for (;;) {
        apr_time_t now = apr_time_now();

        left = 0;
        for (i = 0; i < modrb_out.n; i++) {
            left += !modrb_out.st[i]->done;
        }
        if (left == 0 || now >= until) {
            break;
        }
        apr_thread_cond_timedwait(modrb_out.cond, modrb_out.mutex, until - now);
    }
    apr_thread_mutex_unlock(modrb_out.mutex);

    if (left > 0) {
        /* A process the app spawned still holds a write end. The reader is
         * left running; its memory is never freed (the pool is unmanaged
         * and the process is ending). */
        ap_log_error(APLOG_MARK, APLOG_WARNING, 0, modrb_out.s,
                     "mod_rb: %d output stream(s) still open after %d s "
                     "(a process the app started may hold them); later "
                     "output from it is not logged",
                     left, MODRB_OUT_DRAIN_SEC);
        return;
    }

    for (i = 0; i < modrb_out.n; i++) {
        apr_status_t trv;

        apr_thread_join(&trv, modrb_out.st[i]->thread);
    }
}

static apr_status_t modrb_out_cleanup(void *unused) {
    modrb_output_drain();
    return APR_SUCCESS;
}

/* ---------------------------------------------------------- the setup */

/* The loop guard: give every server_rec that logs through fd 2 its own
 * handle to the same file before fd 2 is replaced. */
static apr_status_t modrb_out_guard(server_rec *s) {
    apr_file_t *old = s->error_log;
    server_rec *v;
    apr_status_t rv;

    if (old == NULL) {
        return APR_SUCCESS; /* syslog: nothing logs through fd 2 */
    }

    rv = apr_file_dup(&modrb_out.errlog, old, modrb_out.pool);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    for (v = s; v != NULL; v = v->next) {
        if (v->error_log == old) {
            v->error_log = modrb_out.errlog;
        }
    }

    return APR_SUCCESS;
}

static apr_status_t modrb_out_capture(int fd, const char *name) {
    modrb_out_stream_t *st;
    apr_file_t *wr;
    apr_status_t rv;

    st = apr_pcalloc(modrb_out.pool, sizeof(*st));
    st->name = name;
    st->fd = fd;

    rv = apr_file_pipe_create_ex(&st->rd, &wr, APR_FULL_BLOCK, modrb_out.pool);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    /* Only the write end goes to processes the app spawns. */
    apr_file_inherit_unset(st->rd);

    fflush(fd == 1 ? stdout : stderr);

    rv = modrb_out_point(fd, wr);
    apr_file_close(wr); /* fd keeps its own copy */
    if (rv != APR_SUCCESS) {
        apr_file_close(st->rd);
        return rv;
    }

    rv = apr_thread_create(&st->thread, NULL, modrb_out_reader, st,
                           modrb_out.pool);
    if (rv != APR_SUCCESS) {
        /* Nobody reads: give the fd back to a harmless target. */
        if (fd == 2 && modrb_out.errlog != NULL) {
            modrb_out_point(2, modrb_out.errlog);
        } else {
            modrb_out_point_null(fd);
        }
        apr_file_close(st->rd);
        return rv;
    }

    modrb_out.st[modrb_out.n++] = st;
    return APR_SUCCESS;
}

void modrb_output_child_init(apr_pool_t *pchild, server_rec *s,
                             const modrb_srv_cfg_t *cfg) {
    static const char *const names[3] = {NULL, "stdout", "stderr"};
    int modes[3];
    int fd;
    apr_status_t rv;

    modes[1] = cfg->stdout_mode;
    modes[2] = cfg->stderr_mode;

    if (modes[1] == MODRB_OUTPUT_INHERIT && modes[2] == MODRB_OUTPUT_INHERIT) {
        return;
    }

    if (apr_pool_create_unmanaged_ex(&modrb_out.pool, NULL, NULL) !=
            APR_SUCCESS ||
        apr_thread_mutex_create(&modrb_out.mutex, APR_THREAD_MUTEX_DEFAULT,
                                modrb_out.pool) != APR_SUCCESS ||
        apr_thread_cond_create(&modrb_out.cond, modrb_out.pool) !=
            APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                     "mod_rb: could not set up the capture of the app's "
                     "output; stdout and stderr are left as they are");
        return;
    }

    modrb_out.s = s;
    modrb_out.level = cfg->output_level_set ? cfg->output_level : APLOG_NOTICE;

    modrb_out_ensure_open(1);
    modrb_out_ensure_open(2);

    if (modes[2] == MODRB_OUTPUT_ERRORLOG) {
        rv = modrb_out_guard(s);
        if (rv != APR_SUCCESS) {
            ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                         "mod_rb: not capturing stderr: could not duplicate "
                         "the error log's handle");
            modes[2] = MODRB_OUTPUT_INHERIT;
        }
    }

    for (fd = 1; fd <= 2; fd++) {
        if (modes[fd] != MODRB_OUTPUT_ERRORLOG) {
            continue;
        }

        rv = modrb_out_capture(fd, names[fd]);
        if (rv != APR_SUCCESS) {
            ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                         "mod_rb: could not capture %s; left as it is",
                         names[fd]);
        }
    }

    if (modrb_out.n > 0) {
        apr_pool_cleanup_register(pchild, NULL, modrb_out_cleanup,
                                  apr_pool_cleanup_null);
        ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, s,
                     "mod_rb: the app's %s go%s to the error log",
                     modrb_out.n == 2 ? "stdout and stderr"
                                      : modrb_out.st[0]->name,
                     modrb_out.n == 2 ? "" : "es");
    }
}
