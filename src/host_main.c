/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the app process's entry point (per-vhost apps F4b): one Ruby
 * process per vhost app. Before anything else it gives fd 0 a private,
 * non-inheritable duplicate and points fd 0 at NUL, so Ruby and the app can
 * never read the supervisor's pipe and a read pending on it cannot block
 * startup. It reads the HELLO token and RubyPassEnv's variables from that
 * private duplicate (host_input.c) before it starts a thread, takes its control
 * channel (--control, from modrb_watch; without it a duplicate of fd 1, which
 * then points at stderr), blocks the signal
 * set and handles INT/TERM in a sigwait thread, starts the VM with
 * modrb_vm_start, and accepts connections - one detached thread each, up to
 * --max-conns, each freeing its own pool as its last act - until the stop flag
 * is set. The listener is given to it, bound and listening (fd 3; on Windows
 * through the startup input), and outlives it: this process never makes, binds
 * or removes the socket file. Plain C with the core; no Ruby headers, no httpd.
 */

#include "host.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#ifdef __linux__
#include <errno.h>
#include <sys/prctl.h>
#endif
#else
#include <io.h>
#include <process.h>
#include <windows.h>
#endif

/* The HELLO token and the spool directory (host.h). */
unsigned char modrb_host_token[MODRB_WIRE_TOKEN];
const char *modrb_host_spool_dir = NULL;

/* Live connection threads, against --max-conns. */
static volatile apr_uint32_t host_active = 0;

/* Guards host_active's slot changes. A finishing connection thread lowers
 * host_active and broadcasts host_slot_cond under this mutex as its last act
 * on shared state; main reads host_active under it - in the accept loop and in
 * the stop loop - so main cannot see the count reach 0 while a finishing
 * thread still holds the mutex or the cond. Both live in thread_pool, which is
 * destroyed last, after every connection thread has let go. */
static apr_thread_mutex_t *host_slot_mutex = NULL;
static apr_thread_cond_t *host_slot_cond = NULL;

/* The private, non-inheritable duplicate of fd 0: the token is read from it and
 * its EOF watched, never from fd 0 (which points at NUL by then). */
static int host_stdin_fd = -1;

/* How long the stop path waits for connection threads before giving up on a
 * clean VM shutdown. */
#define HOST_DRAIN_MS 20000

/* How long after a stop was asked for the watchdog ends the process. */
#ifndef HOST_STOP_MS
#define HOST_STOP_MS 30000
#endif
/* How long its line may take to be written. */
#define HOST_LAST_LINE_MS 1000

/* Where the listener is on POSIX. */
#define HOST_LISTENER_FD 3

static void host_ctrl_printf(const char *fmt, ...) {
    char buf[128];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        modrb_host_ctrl_write(
            buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
    }
}

/* --control: before anything has something to say. Whatever the app starts must
 * not have it. Returns 0, or -1. */
static int host_control(int argc, char **argv) {
    int i;

    for (i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--control")) {
            unsigned long long v = strtoull(argv[i + 1], NULL, 10);
#ifdef _WIN32
            HANDLE h = (HANDLE)(uintptr_t)v;

            if (!SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0)) {
                return -1;
            }
            modrb_host_ctrl_fd =
                _open_osfhandle((intptr_t)h, _O_BINARY | _O_NOINHERIT);
            /* The app's output as it writes it, as in the main config's app
             * (output.c). */
            _setmode(1, _O_BINARY);
            _setmode(2, _O_BINARY);
#else
            modrb_host_ctrl_fd = (int)v;
            if (fcntl(modrb_host_ctrl_fd, F_SETFD, FD_CLOEXEC) != 0) {
                return -1;
            }
#endif
            modrb_host_control = 1;
            return modrb_host_ctrl_fd >= 0 ? 0 : -1;
        }
    }

    return 0;
}

/* The signal set, as rb_vm.c's (finding 17/25): blocked in main before any
 * thread exists, so no thread - and no app trap - takes one. */
#ifndef _WIN32
static const int host_sigs[] = {SIGINT,  SIGHUP,  SIGQUIT, SIGTERM,
                                SIGALRM, SIGUSR1, SIGUSR2, SIGWINCH};
#define HOST_NSIGS ((int)(sizeof(host_sigs) / sizeof(host_sigs[0])))

static void host_block_signals(void) {
    sigset_t set;
    int i;

    sigemptyset(&set);
    for (i = 0; i < HOST_NSIGS; i++) {
        sigaddset(&set, host_sigs[i]);
    }
    sigprocmask(SIG_BLOCK, &set, NULL);
}

/* INT and TERM end the process: nothing is signalled from a handler, this
 * thread waits for them and sets the stop flag. */
static void *APR_THREAD_FUNC host_sigwait_thread(apr_thread_t *th, void *data) {
    sigset_t wait_set;
    int sig;

    (void)th;
    (void)data;
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGINT);
    sigaddset(&wait_set, SIGTERM);
    if (sigwait(&wait_set, &sig) == 0) {
        modrb_host_stop_request(0);
    }
    return NULL;
}
#else
static void host_block_signals(void) {}
#endif

/*
 * Watch the private stdin duplicate for EOF: when the supervisor closes it, the
 * process stops (host.h, modrb_host_stop). The token was already read by main,
 * from this same fd, before we listened; this only drains what follows
 * and reacts to the close.
 */
static void *APR_THREAD_FUNC host_stdin_thread(apr_thread_t *th, void *data) {
    char buf[256];

    (void)th;
    (void)data;
    for (;;) {
        long r = host_fd_read(host_stdin_fd, buf, sizeof(buf));
        if (r <= 0) {
            break; /* EOF or a broken pipe: the supervisor is done */
        }
        /* drain whatever else it sent; only the close matters */
    }
    modrb_host_stop_request(0);
    return NULL;
}

/*
 * Write a line to the control channel, or without --control to fd 2, without
 * being held up by it: the reader may have stopped, or a thread may be stuck in
 * a write and hold the lock of stderr, of the channel or, on Windows, of the
 * descriptor.
 */
static int host_last_fd(void) {
    return modrb_host_control ? modrb_host_ctrl_fd : 2;
}

#ifdef _WIN32
static DWORD WINAPI host_last_line_thread(LPVOID line) {
    _write(host_last_fd(), line, (unsigned)strlen(line));
    return 0;
}

static void host_last_line(char *line) {
    HANDLE th = CreateThread(NULL, 0, host_last_line_thread, line, 0, NULL);

    if (th != NULL) {
        WaitForSingleObject(th, HOST_LAST_LINE_MS);
    }
}
#else
static void host_last_line(char *line) {
    struct pollfd p;

    p.fd = host_last_fd();
    p.events = POLLOUT; /* a pipe then takes a line of this size at once */
    p.revents = 0;
    if (poll(&p, 1, HOST_LAST_LINE_MS) == 1 && (p.revents & POLLOUT)) {
        write(p.fd, line, strlen(line));
    }
}
#endif

/*
 * The watchdog: a stop that takes too long (an at_exit that never returns, an
 * app that never finishes loading) ends the process here, with nothing run on
 * the way out. It looks at the stop flag once a second, so the limit can be
 * passed by up to one. Main returning ends it.
 */
static void *APR_THREAD_FUNC host_watchdog_thread(apr_thread_t *th,
                                                  void *data) {
    char line[256];
    int ms = HOST_STOP_MS;
#ifndef _WIN32
    sigset_t all;

    /* A signal the app handles (CHLD) would cut the sleep short, and PIPE could
     * end the process before the line's exit code does. */
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
#endif

    (void)th;
    (void)data;
    while (!apr_atomic_read32(&modrb_host_stop)) {
        apr_sleep(apr_time_from_sec(1));
    }
    apr_sleep(apr_time_from_msec(ms));
    snprintf(line, sizeof(line),
             "%smod_rb: not stopped %d s after it was asked to; ending the "
             "process with exit code %d\n",
             modrb_host_control ? "L2 " : "mod_rb: crit: ", ms / 1000,
             MODRB_HOST_EXIT_STUCK);
    host_last_line(line);
#ifdef _WIN32
    /* Not _exit: it runs the DLLs' detach code, which can wait for a lock that
     * a stuck thread holds. */
    TerminateProcess(GetCurrentProcess(), MODRB_HOST_EXIT_STUCK);
#else
    _exit(MODRB_HOST_EXIT_STUCK);
#endif
    return NULL;
}

/* Finding 52: did a thread start that the process can't do without? If not,
 * the reason is logged. */
static int host_thread_started(apr_status_t rv, const char *what) {
    char e[160];

    if (rv != APR_SUCCESS) {
        modrb_host_say(MODRB_LOG_ERR,
                       "mod_rb host: could not start the thread %s: %s", what,
                       apr_strerror(rv, e, sizeof(e)));
    }
    return rv == APR_SUCCESS;
}

/*
 * A connection thread: serve the one request, then free this connection's pool
 * and give up the --max-conns slot. The thread was created detached,
 * so its handle is already closed and there is nothing to join; destroying the
 * pool here is safe because APR's thread wrapper does not touch the thread
 * record after this function returns. host_active drops last, so the stop path
 * sees 0 only once every connection has finished and freed its pool.
 */
static void *APR_THREAD_FUNC host_conn_entry(apr_thread_t *th, void *data) {
    host_conn_t *c = data;
    apr_pool_t *pool;

    (void)th;
    host_conn_main(c);
    pool = c->pool;
    apr_pool_destroy(pool);
    /* Give up the slot and wake the accept loop at once. This is the thread's
     * last use of any shared state, all under the mutex: main reads host_active
     * under it (accept loop and stop loop), so it cannot see the slot free and
     * tear down thread_pool - which owns the mutex and cond - while this thread
     * is still signalling. */
    apr_thread_mutex_lock(host_slot_mutex);
    apr_atomic_dec32(&host_active);
    apr_thread_cond_broadcast(host_slot_cond);
    apr_thread_mutex_unlock(host_slot_mutex);
    return NULL;
}

/*
 * Whether bodies over RubyInputMemory can be spooled, tried and logged once at
 * startup, as the module does. A directory that cannot be used is dropped, and
 * such a body then gets 500 with a line that points here.
 */
static void host_spool_check(void) {
    apr_pool_t *p;
    apr_file_t *f;
    apr_status_t rv;

    if (modrb_host_spool_dir == NULL) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_WARNING, 0, NULL,
                        "mod_rb: no spool directory (--spool-dir); request "
                        "bodies over RubyInputMemory will get 500");
        return;
    }

    apr_pool_create(&p, NULL);
    rv = modrb_spool_create(p, modrb_host_spool_dir, &f);
    if (rv == APR_SUCCESS) {
        apr_file_close(f);
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, NULL,
                        "mod_rb: large request bodies are spooled to %s",
                        modrb_host_spool_dir);
    } else {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, rv, NULL,
                        "mod_rb: cannot create files in the spool directory "
                        "%s; request bodies over RubyInputMemory will get 500",
                        modrb_host_spool_dir);
        modrb_host_spool_dir = NULL;
    }
    apr_pool_destroy(p);
}

int main(int argc, char **argv) {
    apr_pool_t *vm_pool = NULL;
    apr_pool_t *thread_pool = NULL;
    apr_threadattr_t *conn_attr = NULL;
    apr_thread_t *th;
    host_sock_t listener;
    static host_listener_t given;
    const char *app_path = NULL;
    int app_kind = MODRB_APP_RUBY;
    int app_abort = MODRB_APP_ABORT_RESTART;
    int accept_failing = 0; /* logged, and no accept has succeeded since */
    int thread_failing = 0; /* the same for a connection's thread */
    const char *why;
    int i;

    if (host_control(argc, argv) != 0) {
        fprintf(stderr, "mod_rb host: --control is not a pipe of this "
                        "process\n");
        return 1;
    }

#ifdef __linux__
    /* First of all: from here on no other process of this user can read this
     * one's memory or its files in /proc, or attach to it (root still can),
     * and it leaves no core file. Nothing secret has come yet; it is asked for
     * further down. */
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
        modrb_host_say(MODRB_LOG_ERR,
                       "mod_rb host: cannot protect its memory: %s",
                       strerror(errno));
        return 1;
    }
#endif

#ifndef _WIN32
    /* Before anything opens a descriptor: a missing listener's number would be
     * the next one given out. */
    why = host_sock_adopt(HOST_LISTENER_FD, NULL, 0, &listener);
    if (why != NULL) {
        modrb_host_say(MODRB_LOG_ERR,
                       "mod_rb host: the listener (fd %d) is refused: %s",
                       HOST_LISTENER_FD, why);
        return 1;
    }
#endif

    /* Before Ruby and the app: a private, non-inheritable duplicate of
     * fd 0 holds the supervisor's pipe; fd 0 itself points at NUL, so Ruby and
     * the app can never read from it, and a read pending on it (the bug that
     * hung startup) cannot block anything. */
    {
        int nul;
#ifdef _WIN32
        host_stdin_fd = _dup(0);
        if (host_stdin_fd >= 0) {
            SetHandleInformation((HANDLE)_get_osfhandle(host_stdin_fd),
                                 HANDLE_FLAG_INHERIT, 0);
            /* Text mode would drop a CR and end at a byte 0x1a. */
            _setmode(host_stdin_fd, _O_BINARY);
        }
        nul = _open("NUL", _O_RDONLY);
#else
        host_stdin_fd = dup(0);
        if (host_stdin_fd >= 0) {
            fcntl(host_stdin_fd, F_SETFD, FD_CLOEXEC);
        }
        nul = open("/dev/null", O_RDONLY);
#endif
        if (nul >= 0) {
#ifdef _WIN32
            _dup2(nul, 0);
            _close(nul);
#else
            dup2(nul, 0);
            close(nul);
#endif
        }
    }

    /* Without --control: keep the original fd 1 for READY/STOPPED; point fd 1
     * at stderr so app output cannot reach it. */
    if (!modrb_host_control) {
#ifdef _WIN32
        modrb_host_ctrl_fd = _dup(1);
        _dup2(_fileno(stderr), 1);
#else
        modrb_host_ctrl_fd = dup(1);
        dup2(fileno(stderr), 1);
#endif
    }

    if (host_stdin_fd < 0) {
        modrb_host_say(MODRB_LOG_ERR, "mod_rb host: could not duplicate stdin");
        return 1;
    }

    {
        /* apr_app_initialize wants a char const *const *** and normalises argv
         * in place; the options below are parsed from the original argv, so
         * hand it a const view and keep the result local. */
        int init_argc = argc;
        char const *const *init_argv = (char const *const *)argv;

        if (apr_app_initialize(&init_argc, &init_argv, NULL) != APR_SUCCESS) {
            modrb_host_say(MODRB_LOG_ERR,
                           "mod_rb host: APR failed to initialise");
            return 1;
        }
    }
    host_proc_init();
    apr_pool_create(&thread_pool, NULL);
    if (apr_thread_mutex_create(&host_slot_mutex, APR_THREAD_MUTEX_DEFAULT,
                                thread_pool) != APR_SUCCESS ||
        apr_thread_cond_create(&host_slot_cond, thread_pool) != APR_SUCCESS) {
        modrb_host_say(MODRB_LOG_ERR,
                       "mod_rb host: could not set up the accept slot lock");
        return 1;
    }

    for (i = 1; i < argc; i++) {
        if (i + 1 < argc && !strcmp(argv[i], "--max-conns")) {
            modrb_host_max_conns = atoi(argv[++i]);
        } else if (i + 1 < argc && !strcmp(argv[i], "--threads")) {
            modrb_host_threads = atoi(argv[++i]);
        } else if (i + 1 < argc && !strcmp(argv[i], "--spool-dir")) {
            modrb_host_spool_dir = argv[++i];
        } else if (i + 1 < argc && !strcmp(argv[i], "--app-kind")) {
            app_kind = !strcmp(argv[++i], "rackup") ? MODRB_APP_RACKUP
                                                    : MODRB_APP_RUBY;
        } else if (i + 1 < argc && !strcmp(argv[i], "--abort")) {
            app_abort = !strcmp(argv[++i], "ignore") ? MODRB_APP_ABORT_IGNORE
                                                     : MODRB_APP_ABORT_RESTART;
        } else if (i + 1 < argc && !strcmp(argv[i], "--log-level")) {
            int lvl = host_log_level_parse(argv[++i]);
            if (lvl < 0) {
                modrb_host_say(MODRB_LOG_ERR,
                               "mod_rb host: unknown --log-level");
                return 1;
            }
            modrb_host_log_level = lvl;
        } else if (i + 1 < argc && !strcmp(argv[i], "--control")) {
            i++; /* host_control has it */
        } else if (app_path == NULL) {
            app_path = argv[i];
        }
    }
    if (app_path == NULL || modrb_host_max_conns < 1) {
        fprintf(stderr, "usage: modrb_host APP [--max-conns N] [--threads N] "
                        "[--spool-dir DIR] [--app-kind ruby|rackup] "
                        "[--abort restart|ignore] [--log-level LEVEL] "
                        "[--control N]\n");
        return 1;
    }

    /* The token, the listener's data and the variables, before anything reads
     * the environment and before a connection is accepted, so the accept loop
     * can never run against an all-zero token. On Linux they are asked for with
     * one byte, now that no other process can read them here. */
#ifdef __linux__
    host_ctrl_printf(MODRB_HOST_ASK);
#endif
    why = host_input_read(host_stdin_fd, &given);
    if (why != NULL) {
        modrb_host_say(MODRB_LOG_ERR,
                       "mod_rb host: the startup input is refused: %s", why);
        return 1;
    }
#ifdef _WIN32
    why = host_sock_adopt(-1, given.p, given.n, &listener);
    if (why != NULL) {
        modrb_host_say(MODRB_LOG_ERR,
                       "mod_rb host: the listener is refused: %s", why);
        return 1;
    }
#endif

    host_block_signals();
    /* Without the first the process would outlive its supervisor; without the
     * second a stop could take for ever; without the third INT and TERM, just
     * blocked, would do nothing. */
    if (!host_thread_started(
            apr_thread_create(&th, NULL, host_stdin_thread, NULL, thread_pool),
            "that watches stdin") ||
        !host_thread_started(apr_thread_create(&th, NULL, host_watchdog_thread,
                                               NULL, thread_pool),
                             "that limits a stop")) {
        return 1;
    }
#ifndef _WIN32
    if (!host_thread_started(apr_thread_create(&th, NULL, host_sigwait_thread,
                                               NULL, thread_pool),
                             "that takes signals")) {
        return 1;
    }
#endif

    /* Connection threads are detached: APR closes their handle at creation, so
     * there is nothing to join and nothing leaks, and each frees its own pool
     * as its last act. */
    if (apr_threadattr_create(&conn_attr, thread_pool) != APR_SUCCESS ||
        apr_threadattr_detach_set(conn_attr, 1) != APR_SUCCESS) {
        modrb_host_say(MODRB_LOG_ERR,
                       "mod_rb host: could not set up connection threads");
        return 1;
    }

    host_spool_check();

    /* Start the VM. modrb_vm_start blocks until the app has loaded. */
    apr_pool_create(&vm_pool, NULL);
    modrb_vm_start(vm_pool, NULL, app_path, app_kind, modrb_host_threads,
                   app_abort);
    if (modrb_vm_refusal() == MODRB_REFUSE_NO_APP) {
        /* The load failed; the reason is already logged. Stop the VM in
         * order and exit 1, with no READY. The stop is asked for so that the
         * watchdog limits this one too. */
        modrb_host_stop_request(1);
        host_sock_close(&listener);
        apr_pool_destroy(vm_pool);
        return 1;
    }

    /* The version and revision let the supervisor refuse another build. */
#ifdef _WIN32
    host_ctrl_printf("READY %d %s %s\n", (int)_getpid(), MODRB_VERSION,
                     MODRB_REVISION);
#else
    host_ctrl_printf("READY %d %s %s\n", (int)getpid(), MODRB_VERSION,
                     MODRB_REVISION);
#endif

    /* Accept until the stop flag. At the cap, wait for a slot to free (a
     * finishing connection thread broadcasts host_slot_cond) rather than
     * sleeping a second; the wait is bounded by a second so the stop flag is
     * still noticed. host_active is read and raised under the mutex, as the
     * stop loop reads it. */
    while (!apr_atomic_read32(&modrb_host_stop)) {
        int wr;
        int at_cap;

        apr_thread_mutex_lock(host_slot_mutex);
        while ((int)apr_atomic_read32(&host_active) >= modrb_host_max_conns &&
               !apr_atomic_read32(&modrb_host_stop)) {
            apr_thread_cond_timedwait(host_slot_cond, host_slot_mutex,
                                      apr_time_from_sec(1));
        }
        at_cap = (int)apr_atomic_read32(&host_active) >= modrb_host_max_conns;
        apr_thread_mutex_unlock(host_slot_mutex);
        if (at_cap) {
            continue; /* the stop flag is set, or the tick expired: re-loop */
        }
        wr = host_sock_wait_readable(&listener, 1000);
        if (wr < 0) {
            /* No more connections can come: stop in order, with exit 1, so
             * that whoever started this process can tell. */
            char e[160];

            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, NULL,
                            "mod_rb: waiting for connections failed: %s; "
                            "stopping",
                            host_sock_err(&listener, e, sizeof(e)));
            modrb_host_stop_request(1);
            break;
        }
        if (wr != 1 || apr_atomic_read32(&modrb_host_stop)) {
            continue; /* once stopping, it is the next process's */
        }
        {
            host_sock_t cs;
            apr_pool_t *cpool;
            host_conn_t *c;
            apr_status_t rv;
            int ar = host_sock_accept(&listener, &cs);

            if (ar == HOST_SOCK_TIMEOUT) {
                continue; /* a non-blocking listener, and another took it */
            }
            if (ar != HOST_SOCK_OK) {
                /* Out of descriptors, most likely. The connection stays in the
                 * backlog and the listener readable, so wait a little instead
                 * of trying again at once; short enough for the stop flag. */
                if (!accept_failing) {
                    char e[160];

                    accept_failing = 1;
                    modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, NULL,
                                    "mod_rb: cannot accept a connection: %s; "
                                    "trying again until it works",
                                    host_sock_err(&cs, e, sizeof(e)));
                }
                apr_sleep(apr_time_from_msec(100));
                continue;
            }
            accept_failing = 0;
            apr_pool_create(&cpool, NULL);
            c = apr_pcalloc(cpool, sizeof(*c));
            c->pool = cpool;
            c->sock = cs;
            apr_thread_mutex_lock(host_slot_mutex);
            apr_atomic_inc32(&host_active);
            apr_thread_mutex_unlock(host_slot_mutex);
            rv = apr_thread_create(&th, conn_attr, host_conn_entry, c, cpool);
            if (rv != APR_SUCCESS) {
                apr_thread_mutex_lock(host_slot_mutex);
                apr_atomic_dec32(&host_active);
                apr_thread_cond_broadcast(host_slot_cond);
                apr_thread_mutex_unlock(host_slot_mutex);
                apr_pool_destroy(cpool);
                host_sock_close(&cs);
                if (!thread_failing) {
                    thread_failing = 1;
                    modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, rv, NULL,
                                    "mod_rb: cannot start a thread for a "
                                    "connection; closing each one until it "
                                    "works");
                }
                continue;
            }
            thread_failing = 0;
            /* Detached: no apr_thread_detach (the handle is already closed),
             * and th is not touched again - the thread may have finished and
             * freed cpool by now. */
        }
    }

    /* Stop: close this process's copy of the listener (what waits in it is the
     * next process's, and so is the socket file), let the connection threads
     * finish (bounded), then destroy the VM's pool. Destroying vm_pool first
     * would let a connection thread use the VM after it is gone. */
    host_sock_close(&listener);
    {
        int waited_ms = 0;
        int active = 0;

        /* Read host_active under the mutex, as the accept loop does: a
         * finishing connection thread lowers it and broadcasts under that
         * mutex as its last shared act, so seeing 0 here means every such
         * thread has let go - and thread_pool, which owns the mutex and cond,
         * is destroyed only after this point. */
        for (;;) {
            apr_thread_mutex_lock(host_slot_mutex);
            active = (int)apr_atomic_read32(&host_active);
            apr_thread_mutex_unlock(host_slot_mutex);
            if (active == 0 || waited_ms >= HOST_DRAIN_MS) {
                break;
            }
            apr_sleep(apr_time_from_msec(50));
            waited_ms += 50;
        }
        if (active > 0) {
            /* The bounded wait ran out: a connection thread is still using the
             * VM. Do not destroy vm_pool under it; say STOPPED and exit, and
             * let the OS reclaim. */
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_CRIT, 0, NULL,
                            "mod_rb: %d connection(s) still running after "
                            "%d ms; exiting without stopping the VM",
                            active, HOST_DRAIN_MS);
            host_ctrl_printf("STOPPED %d\n", modrb_host_exit_code);
            fflush(stderr);
            _exit(modrb_host_exit_code);
        }
    }
    apr_pool_destroy(vm_pool);
    host_ctrl_printf("STOPPED %d\n", modrb_host_exit_code);
    apr_pool_destroy(thread_pool);
    apr_terminate();
    return modrb_host_exit_code;
}
