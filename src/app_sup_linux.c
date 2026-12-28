/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the supervisor on Linux (per-vhost apps F6; app_sup.c says what it
 * is for and has what Windows does the same way). Apache side, no Ruby.
 *
 * A generation is what one read of the config starts. Each app of it has a
 * socket, a token, a state word and a pipe whose write end only httpd's parent
 * and that generation's children hold. At a restart the parent closes its own,
 * so the watcher sees the end of the pipe once the last of those children has
 * gone, and stops its app. What must outlive the config, and the module, which
 * httpd unloads at a restart, is plain malloc'd data (modrb_sup_t): no pointer
 * into the module or a pool that is cleared.
 *
 * Everything here runs on the main thread of httpd's parent, but for
 * modrb_sup_child_init and modrb_sup_exec. It has to: the kernel ties a
 * watcher's PR_SET_PDEATHSIG to the thread that started it.
 *
 * The calls and their documentation:
 *   ap_retained_data_get, ap_run_drop_privileges, ap_state_query
 *     https://ci.apache.org/projects/httpd/trunk/doxygen/
 *   apr_proc_other_child_register
 *     https://apr.apache.org/docs/apr/1.7/group__apr__thread__proc.html
 *   memfd_create  https://man7.org/linux/man-pages/man2/memfd_create.2.html
 *   execve        https://man7.org/linux/man-pages/man2/execve.2.html
 *   unix sockets  https://man7.org/linux/man-pages/man7/unix.7.html
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* memfd_create, pipe2 */
#endif

#include "app_sup.h"

#include "ap_listen.h"
#include "apr_portable.h" /* apr_os_file_get */
#include "mpm_common.h"
#include "unixd.h" /* ap_unixd_config */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

APLOG_USE_MODULE(rb);

/* As modrb_watch does with modrb_host (watch.c): the delays before each start
 * after a failure, and the time in which one more is one too many. */
static const int modrb_sup_delays[] = {0, 15, 45, 120, 240};
#define MODRB_SUP_NDELAYS                                                      \
    ((int)(sizeof(modrb_sup_delays) / sizeof(modrb_sup_delays[0])))
#define MODRB_SUP_WINDOW_S 600

#define MODRB_SUP_START_S 5 /* for all watchers started together */
#define MODRB_SUP_REAP_MS 1000
/* A watcher needs up to 10 s to stop its app and 10 more if something of it
 * can't be ended. */
#define MODRB_SUP_STOP_MS 21000

/* "app-", the parent's pid, the generation, the app's number. */
#define MODRB_SUP_SOCK "app-%06x-%08x-%04x"

typedef struct modrb_sup_app_t modrb_sup_app_t;

struct modrb_sup_app_t {
    modrb_sup_app_t *next;
    apr_proc_t proc; /* the watcher; pid 0: none */
    int registered;  /* httpd tells modrb_sup_ended when it ends */
    int retired;     /* of an older generation */
    int failed;      /* given up */
    int listener;
    int gen_r; /* the generation's pipe: for each new watcher, and what this */
    int gen_w; /* generation's httpd children inherit */
    int state; /* writable; only open for the watcher and modrb_sup_state */
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char name[MODRB_SUP_NAME];

    apr_int64_t failures[MODRB_SUP_NDELAYS + 1]; /* ms */
    int nfailures;
    apr_int64_t due; /* when to start the next watcher; 0: not waiting */
    const char *why; /* it was ended, for this reason */

    /* While it starts: our end of its stdin, or -1. */
    int input;
    int asked;
    apr_size_t given;

    const modrb_app_t *app; /* in pconf; NULL once retired */
};

typedef struct {
    modrb_sup_app_t *apps;
    apr_uint32_t generation;
} modrb_sup_t;

/* Changes with the layout of the two structs above: another build of mod_rb
 * may take over after a restart, and must then not find these. */
#define MODRB_SUP_RETAINED "mod_rb_apps_1"

static modrb_sup_t *modrb_sup; /* set by each post_config */
static pid_t modrb_sup_pid;    /* httpd's parent */

static apr_int64_t modrb_sup_now(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (apr_int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static apr_int64_t modrb_sup_delay_ms(int s) {
#ifdef MODRB_SUP_TEST
    /* The test build's clock: a divisor from httpd's environment. */
    const char *v = getenv("MODRB_SUP_TEST_DELAYS");

    if (v != NULL && atoi(v) > 0) {
        return (apr_int64_t)s * 1000 / atoi(v);
    }
#endif
    return (apr_int64_t)s * 1000;
}

static void modrb_sup_close(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

/* Only while no watcher lives, which is the writer otherwise. The mapping is
 * made for the moment: one that stayed would reach httpd's children. */
static void modrb_sup_state(const modrb_sup_app_t *a, apr_uint32_t v) {
    apr_uint32_t *word = mmap(NULL, sizeof(*word), PROT_READ | PROT_WRITE,
                              MAP_SHARED, a->state, 0);

    if (word != MAP_FAILED) {
        __atomic_store_n(word, v, __ATOMIC_RELEASE);
        munmap(word, sizeof(*word));
    }
}

/* Whose log a line about it goes to; NULL: httpd's main one. */
static const server_rec *modrb_sup_server(const modrb_sup_app_t *a) {
    return a->app != NULL ? a->app->s : NULL;
}

/* ---- failures ----------------------------------------------------------- */

static void modrb_sup_give_up(modrb_sup_app_t *a) {
    a->failed = 1;
    a->due = 0;
    modrb_sup_state(a, MODRB_APP_FAILED);
}

/* No watcher lives. what: why the last one doesn't, for the log. */
static void modrb_sup_failed(modrb_sup_app_t *a, const char *what) {
    const server_rec *s =
        modrb_sup_server(a) != NULL ? modrb_sup_server(a) : ap_server_conf;
    apr_int64_t t = modrb_sup_now();
    int kept = 0;
    int delay;
    int i;

    for (i = 0; i < a->nfailures; i++) {
        if (t - a->failures[i] < (apr_int64_t)MODRB_SUP_WINDOW_S * 1000) {
            a->failures[kept++] = a->failures[i];
        }
    }
    a->failures[kept++] = t;
    a->nfailures = kept;

    if (kept > MODRB_SUP_NDELAYS) {
        modrb_sup_give_up(a);
        ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                     "mod_rb: vhost app %s: %s; %d failures in %d s: it is not "
                     "started again until httpd is restarted, and its requests "
                     "get 503",
                     a->name, what, kept, MODRB_SUP_WINDOW_S);
        return;
    }

    delay = modrb_sup_delays[kept - 1];
    modrb_sup_state(a, delay == 0 ? MODRB_APP_STARTING : MODRB_APP_WAITING);
    a->due = t + modrb_sup_delay_ms(delay);
    if (delay == 0) {
        ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                     "mod_rb: vhost app %s: %s; starting it again now (failure "
                     "%d in %d s)",
                     a->name, what, kept, MODRB_SUP_WINDOW_S);
    } else {
        ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                     "mod_rb: vhost app %s: %s; starting it again in %d s "
                     "(failure %d in %d s)",
                     a->name, what, delay, kept, MODRB_SUP_WINDOW_S);
    }
}

/* ---- a watcher's start -------------------------------------------------- */

/* What the new process says on the socket if it doesn't get as far as
 * modrb_watch, whose first byte is MODRB_WATCH_ASK. */
typedef struct {
    char stage;
    int error;
} modrb_sup_report_t;

#define MODRB_SUP_USER 'u'  /* the account can't be changed (httpd logs why) */
#define MODRB_SUP_ROOT 'r'  /* it is still root */
#define MODRB_SUP_FILES 'f' /* the descriptors */
#define MODRB_SUP_EXEC 'x'

static void modrb_sup_report(int fd, char stage, int error) {
    modrb_sup_report_t rep;

    memset(&rep, 0, sizeof(rep));
    rep.stage = stage;
    rep.error = error;
    send(fd, &rep, sizeof(rep), MSG_NOSIGNAL);
    _exit(1);
}

/*
 * The log for the watcher, its virtual host's; -1: none. A pipe is opened again
 * for it: O_NONBLOCK belongs to the open file description, and httpd's own must
 * stay as it is. Only the account that made the pipe may do that, so before
 * this process changes to User's. If it can't be done, the watcher says so
 * (watch_linux.c).
 *   https://man7.org/linux/man-pages/man5/proc_pid_fd.5.html
 */
static int modrb_sup_log(const server_rec *s) {
    apr_os_file_t fd;
    struct stat st;
    char path[64];
    int own = -1;

    if (s->error_log == NULL ||
        apr_os_file_get(&fd, s->error_log) != APR_SUCCESS) {
        return -1;
    }
    if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) {
        apr_snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
        own = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    }

    return own >= 0 ? own : fd;
}

/* In the new process, with every signal blocked: they stay so until modrb_watch
 * reads them, so none can end it before. */
static void modrb_sup_exec(const modrb_sup_app_t *a, int input, apr_pool_t *p) {
    int from[MODRB_WATCH_FD_STATE + 1];
    int log = modrb_sup_log(a->app->s);
    int nul;
    int i;
    DIR *d;
    struct dirent *e;

    for (i = 1; i < NSIG; i++) {
        signal(i, SIG_DFL); /* an ignored one would stay ignored */
    }

    /* As httpd's children do, and before anything but the log is opened. */
#ifdef MODRB_SUP_TEST
    if (getenv("MODRB_SUP_TEST_ROOT") == NULL)
#endif
        if (ap_run_drop_privileges(p, ap_server_conf) != 0) {
            modrb_sup_report(input, MODRB_SUP_USER, 0);
        }
    if (getuid() == 0 || geteuid() == 0) {
        modrb_sup_report(input, MODRB_SUP_ROOT, 0);
    }

    /* The descriptors watch.h documents, in order. First out of the way: a
     * dup2 of a number to itself would leave its close-on-exec flag set. */
    nul = open("/dev/null", O_RDWR | O_CLOEXEC);
    from[MODRB_WATCH_FD_INPUT] = input;
    from[1] = nul;
    from[2] = fcntl(log, F_GETFD) < 0 ? nul : log;
    from[MODRB_WATCH_FD_LISTENER] = a->listener;
    from[MODRB_WATCH_FD_GENERATION] = a->gen_r;
    from[MODRB_WATCH_FD_STATE] = a->state;
    for (i = 0; i <= MODRB_WATCH_FD_STATE; i++) {
        from[i] = fcntl(from[i], F_DUPFD_CLOEXEC, MODRB_WATCH_FD_STATE + 1);
        if (from[i] < 0) {
            modrb_sup_report(input, MODRB_SUP_FILES, errno);
        }
    }
    input = from[MODRB_WATCH_FD_INPUT];
    for (i = 0; i <= MODRB_WATCH_FD_STATE; i++) {
        if (dup2(from[i], i) < 0) {
            modrb_sup_report(input, MODRB_SUP_FILES, errno);
        }
    }
    d = opendir("/proc/self/fd");
    if (d == NULL) {
        modrb_sup_report(input, MODRB_SUP_FILES, errno);
    }
    while ((e = readdir(d)) != NULL) {
        int fd = atoi(e->d_name);

        if (fd > MODRB_WATCH_FD_STATE && fd != dirfd(d)) {
            close(fd);
        }
    }
    closedir(d);

    execve(a->app->argv[0], a->app->argv, (char *const *)a->app->env);
    modrb_sup_report(MODRB_WATCH_FD_INPUT, MODRB_SUP_EXEC, errno);
}

static void modrb_sup_fork(modrb_sup_app_t *a, apr_pool_t *p) {
    sigset_t all;
    sigset_t was;
    int sv[2];
    int error;
    pid_t pid;

    a->due = 0;
    a->why = NULL;
    a->asked = 0;
    a->given = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        modrb_sup_failed(
            a, apr_psprintf(p, "can't start its watcher: %s", strerror(errno)));
        return;
    }

    modrb_sup_state(a, MODRB_APP_STARTING);
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, &was);
    pid = fork();
    if (pid == 0) {
        modrb_sup_exec(a, sv[1], p);
    }
    error = errno;
    sigprocmask(SIG_SETMASK, &was, NULL);
    close(sv[1]);
    if (pid < 0) {
        close(sv[0]);
        modrb_sup_failed(
            a, apr_psprintf(p, "can't start its watcher: %s", strerror(error)));
        return;
    }
    memset(&a->proc, 0, sizeof(a->proc));
    a->proc.pid = pid;
    a->input = sv[0];
}

static void modrb_sup_ended(int reason, void *data, int status);

/* From here on httpd says when it has ended. */
static void modrb_sup_register(modrb_sup_app_t *a, apr_pool_t *pconf) {
    apr_proc_other_child_register(&a->proc, modrb_sup_ended, a, NULL, pconf);
    a->registered = 1;
}

/* Wait at most ms for it to end. Returns whether it has. */
static int modrb_sup_reap(modrb_sup_app_t *a, int ms) {
    apr_int64_t limit = modrb_sup_now() + ms;

    for (;;) {
        pid_t r = waitpid(a->proc.pid, NULL, WNOHANG);

        if (r == a->proc.pid || (r < 0 && errno == ECHILD)) {
            a->proc.pid = 0;
            return 1;
        }
        if (modrb_sup_now() >= limit) {
            return 0;
        }
        apr_sleep(apr_time_from_msec(5));
    }
}

/* A start that came to nothing. */
static void modrb_sup_abandon(modrb_sup_app_t *a, const char *why,
                              apr_pool_t *pconf) {
    modrb_sup_close(&a->input);
    kill(a->proc.pid, SIGKILL);
    if (modrb_sup_reap(a, MODRB_SUP_REAP_MS)) {
        modrb_sup_failed(a, why);
    } else {
        a->why = why; /* it counts once it has ended */
        modrb_sup_register(a, pconf);
    }
}

/* The new process said why it didn't become modrb_watch. */
static void modrb_sup_refused(modrb_sup_app_t *a, const modrb_sup_report_t *rep,
                              apr_pool_t *pconf) {
    const char *crit = NULL;

    if (rep->stage == MODRB_SUP_ROOT) {
        crit = "its process would run as root; set User";
    } else if (rep->stage == MODRB_SUP_EXEC && rep->error == E2BIG) {
        crit = "its RubyEnv variables together are too large for the system "
               "to start a process with";
    }
    if (crit != NULL) {
        modrb_sup_close(&a->input);
        modrb_sup_reap(a, MODRB_SUP_REAP_MS); /* it is in its _exit */
        modrb_sup_give_up(a);
        modrb_sup_log_given_up(modrb_sup_server(a), a->name, crit);
        return;
    }

    modrb_sup_abandon(a,
                      rep->stage == MODRB_SUP_USER
                          ? "can't change to the account of User and Group"
                      : rep->stage == MODRB_SUP_EXEC
                          ? apr_psprintf(pconf, "can't run %s: %s",
                                         a->app->argv[0], strerror(rep->error))
                          : apr_psprintf(pconf, "can't set up its watcher: %s",
                                         strerror(rep->error)),
                      pconf);
}

/* Something has come from it, or it can take more. */
static void modrb_sup_talk(modrb_sup_app_t *a, apr_pool_t *pconf) {
    ssize_t n;

    if (!a->asked) {
        modrb_sup_report_t rep;

        memset(&rep, 0, sizeof(rep));
        n = recv(a->input, &rep, sizeof(rep), MSG_DONTWAIT);
        if (n == 1 && rep.stage == MODRB_WATCH_ASK[0]) {
            a->asked = 1;
        } else if (n == (ssize_t)sizeof(rep)) {
            modrb_sup_refused(a, &rep, pconf);
            return;
        } else if (n >= 0 || (errno != EAGAIN && errno != EINTR)) {
            modrb_sup_abandon(a, "its watcher ended as it started", pconf);
            return;
        }
    }
    if (a->asked) {
        n = send(a->input, a->app->input + a->given,
                 a->app->input_len - a->given, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            a->given += (apr_size_t)n;
        } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
            modrb_sup_abandon(a, "its watcher ended as it started", pconf);
            return;
        }
        if (a->given == a->app->input_len) {
            modrb_sup_close(&a->input);
            modrb_sup_register(a, pconf);
        }
    }
}

/*
 * Start a watcher for every app that is due one, then wait for all of them
 * together: for the byte that says that its memory is closed to others, and
 * until it has taken the startup input. httpd does nothing else meanwhile, so
 * there is one limit for them all.
 */
static void modrb_sup_start(apr_pool_t *pconf) {
    apr_int64_t limit;
    modrb_sup_app_t *a;
    struct pollfd *p;
    int n = 0;

    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        if (a->due != 0 && a->due <= modrb_sup_now()) {
            modrb_sup_fork(a, pconf);
        }
        n++;
    }
    p = malloc((size_t)n * sizeof(*p));
    limit = modrb_sup_now() + MODRB_SUP_START_S * 1000;

    while (p != NULL) {
        apr_int64_t left = limit - modrb_sup_now();

        n = 0;
        for (a = modrb_sup->apps; a != NULL; a = a->next) {
            if (a->input >= 0) {
                p[n].fd = a->input;
                p[n].events = a->asked ? POLLOUT : POLLIN;
                p[n++].revents = 0;
            }
        }
        if (n == 0 || left <= 0) {
            break;
        }
        poll(p, (nfds_t)n, (int)left);
        n = 0;
        for (a = modrb_sup->apps; a != NULL; a = a->next) {
            if (a->input >= 0 && p[n++].revents != 0) {
                modrb_sup_talk(a, pconf);
            }
        }
    }
    free(p);

    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        if (a->input >= 0) {
            modrb_sup_abandon(a,
                              a->asked ? "its watcher didn't take its startup "
                                         "input within 5 s and was ended"
                                       : "its watcher didn't ask for its "
                                         "startup input within 5 s and was "
                                         "ended",
                              pconf);
        }
    }
}

/* ---- a watcher's end ---------------------------------------------------- */

/* An older generation's app, and no watcher of it lives. */
static void modrb_sup_remove(modrb_sup_app_t *a) {
    modrb_sup_app_t **link = &modrb_sup->apps;

    while (*link != a) {
        link = &(*link)->next;
    }
    *link = a->next;
    unlink(a->path);
    modrb_sup_close(&a->state);
    free(a);
}

/* httpd's parent has reaped it (APR_OC_REASON_DEATH, _LOST); or is itself
 * restarting or stopping (the others), which isn't its end. */
static void modrb_sup_ended(int reason, void *data, int status) {
    modrb_sup_app_t *a = data;
    int state = AP_MPMQ_STOPPING;
    const char *why = a->why;
    char what[64];

    (void)status; /* httpd has logged a signal (AH00052) */
    if (reason == APR_OC_REASON_UNREGISTER) {
        a->registered = 0;
        return;
    }
    if (reason != APR_OC_REASON_DEATH && reason != APR_OC_REASON_LOST) {
        return;
    }

    /* First of all: APR looks into its record of this pid at the next death. */
    apr_proc_other_child_unregister(a);
    apr_snprintf(what, sizeof(what), "its watcher, pid %d, has ended",
                 (int)a->proc.pid);
    a->proc.pid = 0;
    a->why = NULL;

    if (a->retired) {
        modrb_sup_state(a, MODRB_APP_FAILED); /* unless it was the last act */
        modrb_sup_remove(a);
        return;
    }
    ap_mpm_query(AP_MPMQ_MPM_STATE, &state);
    if (state == AP_MPMQ_STOPPING) {
        return;
    }

    modrb_sup_failed(a, why != NULL ? why : what);
    modrb_sup_start(a->app->pconf);
}

/* Every ten seconds or so, in the parent's loop. */
int modrb_sup_monitor(apr_pool_t *p, server_rec *s) {
    const modrb_sup_app_t *a;
    int state = AP_MPMQ_STOPPING;

    (void)p;
    (void)s;
    ap_mpm_query(AP_MPMQ_MPM_STATE, &state);
    if (modrb_sup == NULL || state == AP_MPMQ_STOPPING) {
        return OK;
    }
    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        if (a->due != 0 && a->due <= modrb_sup_now()) {
            modrb_sup_start(a->app->pconf);
            break;
        }
    }

    return OK;
}

/* httpd is ending. Its children have gone, or were given up on: so TERM, which
 * a watcher takes like the end of its generation, and not the pipe alone. */
static void modrb_sup_stop(void) {
    apr_int64_t limit = modrb_sup_now() + MODRB_SUP_STOP_MS;
    modrb_sup_app_t *a;
    modrb_sup_app_t *next;

    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        if (a->proc.pid > 0) {
            kill(a->proc.pid, SIGTERM);
        }
    }
    for (a = modrb_sup->apps; a != NULL; a = next) {
        apr_int64_t left = limit - modrb_sup_now();

        next = a->next;
        if (a->proc.pid > 0 && !modrb_sup_reap(a, left > 0 ? (int)left : 0)) {
            modrb_sup_log_killed(modrb_sup_server(a), a->name,
                                 (int)a->proc.pid);
            kill(a->proc.pid, SIGKILL);
            modrb_sup_reap(a, MODRB_SUP_REAP_MS);
        }
        modrb_sup_remove(a);
    }
}

/* pconf goes: a restart, or httpd's end. This generation is over; its watchers
 * live as long as its httpd children, and the next post_config takes them
 * over. */
static apr_status_t modrb_sup_cleanup(void *data) {
    modrb_sup_app_t *a;
    modrb_sup_app_t *next;

    (void)data;
    if (getpid() != modrb_sup_pid) {
        return APR_SUCCESS;
    }
    for (a = modrb_sup->apps; a != NULL; a = next) {
        next = a->next;
        if (a->registered) {
            apr_proc_other_child_unregister(a);
        }
        if (!a->retired) {
            a->retired = 1;
            a->due = 0;
            a->why = NULL;
            munmap((void *)a->app->state, sizeof(*a->app->state));
            a->app = NULL;
            modrb_sup_close(&a->listener);
            modrb_sup_close(&a->gen_r);
            modrb_sup_close(&a->gen_w);
        }
        if (a->proc.pid == 0) {
            modrb_sup_remove(a);
        }
    }
    if (ap_state_query(AP_SQ_MAIN_STATE) == AP_SQ_MS_EXITING) {
        modrb_sup_stop();
    }

    return APR_SUCCESS;
}

/* Is it a modrb_watch, and this process's child? If mod_rb was out of the
 * config for a time, httpd has reaped the older ones, and a pid may be another
 * process's by now. */
static int modrb_sup_is_watcher(pid_t pid) {
    char buf[256];
    char *end;
    int ppid = 0;
    int fd;
    ssize_t n;

    apr_snprintf(buf, sizeof(buf), "/proc/%d/stat", (int)pid);
    fd = open(buf, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = '\0';
    end = strrchr(buf, ')'); /* pid (name) state ppid ... */

    return end != NULL && strstr(buf, " (modrb_watch)") != NULL &&
           sscanf(end + 1, " %*c %d", &ppid) == 1 && ppid == (int)getpid();
}

/* The older generations' watchers: from now on this one hears of their end. */
static void modrb_sup_take_over(apr_pool_t *pconf) {
    modrb_sup_app_t *a;
    modrb_sup_app_t *next;

    for (a = modrb_sup->apps; a != NULL; a = next) {
        next = a->next;
        if (modrb_sup_is_watcher(a->proc.pid)) {
            modrb_sup_register(a, pconf);
        } else {
            a->proc.pid = 0;
            modrb_sup_state(a, MODRB_APP_FAILED);
            modrb_sup_remove(a);
        }
    }
}

/* ---- a generation ------------------------------------------------------- */

/* The sockets' directory: only its owner, httpd's parent, may change or list
 * it; the others may pass through to a socket they know. */
static const char *modrb_sup_dir(apr_pool_t *p, const char *dir) {
    struct stat st;
    const char *why = NULL;
    int fd;

    if (mkdir(dir, 0711) != 0 && errno != EEXIST) {
        return apr_psprintf(p, "can't make %s: %s", dir, strerror(errno));
    }
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) != 0) {
        why = apr_psprintf(p, "can't use %s: %s", dir, strerror(errno));
    } else if (st.st_uid != geteuid()) {
        why = apr_psprintf(p, "%s belongs to another account (uid %ld)", dir,
                           (long)st.st_uid);
    } else if (fchmod(fd, 0711) != 0) {
        why = apr_psprintf(p, "can't set the mode of %s: %s", dir,
                           strerror(errno));
    }
    if (fd >= 0) {
        close(fd);
    }

    return why;
}

/*
 * Remove the socket files that a killed parent left. Another httpd may share
 * the directory, so only one that no socket is bound to any more: the kernel
 * then answers ECONNREFUSED. The question is asked with a socket of another
 * type, which a living one refuses with EPROTOTYPE, so its app sees nothing.
 */
static void modrb_sup_clear(const char *dir) {
    DIR *d = opendir(dir);
    struct dirent *e;

    while (d != NULL && (e = readdir(d)) != NULL) {
        struct sockaddr_un to;
        unsigned pid, generation, n;
        int fd;

        if (strlen(e->d_name) != MODRB_SUP_SOCK_LEN ||
            sscanf(e->d_name, MODRB_SUP_SOCK, &pid, &generation, &n) != 3) {
            continue;
        }
        memset(&to, 0, sizeof(to));
        to.sun_family = AF_UNIX;
        apr_snprintf(to.sun_path, sizeof(to.sun_path), "%s/%s", dir, e->d_name);
        fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            break;
        }
        if (connect(fd, (struct sockaddr *)&to, sizeof(to)) != 0 &&
            errno == ECONNREFUSED) {
            unlink(to.sun_path);
        }
        close(fd);
    }
    if (d != NULL) {
        closedir(d);
    }
}

/* The app's socket, listening; the file is its User's only. */
static int modrb_sup_listen(const char *path, int backlog) {
    struct sockaddr_un at;
    mode_t was;
    int error;
    int rc;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        return -1;
    }
    memset(&at, 0, sizeof(at));
    at.sun_family = AF_UNIX;
    apr_cpystrn(at.sun_path, path, sizeof(at.sun_path));
    was = umask(0177);
    rc = bind(fd, (struct sockaddr *)&at, sizeof(at));
    error = errno;
    umask(was);
    if (rc == 0) {
        rc = geteuid() == 0 ? lchown(path, ap_unixd_config.user_id, (gid_t)-1)
                            : 0;
        if (rc == 0) {
            rc = listen(fd, backlog);
        }
        error = errno;
        if (rc != 0) {
            unlink(path);
        }
    }
    if (rc != 0) {
        close(fd);
        errno = error;
        return -1;
    }

    return fd;
}

/* The state word: a memfd, which has no name in the file system. httpd's
 * children inherit the mapping of a second, read-only descriptor, which the
 * kernel never makes writable. */
static const apr_uint32_t *modrb_sup_word(int *fd) {
    char path[64];
    void *word = MAP_FAILED;
    int ro = -1;

    *fd = memfd_create("modrb_state", MFD_CLOEXEC);
    if (*fd >= 0 && ftruncate(*fd, sizeof(apr_uint32_t)) == 0) {
        apr_snprintf(path, sizeof(path), "/proc/self/fd/%d", *fd);
        ro = open(path, O_RDONLY | O_CLOEXEC);
    }
    if (ro >= 0) {
        int error;

        word = mmap(NULL, sizeof(apr_uint32_t), PROT_READ, MAP_SHARED, ro, 0);
        error = errno;
        close(ro);
        errno = error;
    }

    return word != MAP_FAILED ? word : NULL;
}

/* One app of this generation, ready to be started. Returns NULL, or why httpd
 * can't start. */
static const char *modrb_sup_add(apr_pool_t *pconf, server_rec *s,
                                 modrb_srv_cfg_t *cfg, const char *path,
                                 int max_conns) {
    modrb_sup_app_t *a = calloc(1, sizeof(*a));
    modrb_app_t *app = apr_pcalloc(pconf, sizeof(*app));
    apr_status_t rv;
    int gen[2];

    if (a == NULL) {
        return "no memory";
    }
    a->listener = a->gen_r = a->gen_w = a->state = a->input = -1;
    apr_cpystrn(a->path, path, sizeof(a->path));
    modrb_sup_name(a->name, sizeof(a->name), s);

    app->state = modrb_sup_word(&a->state);
    if (app->state == NULL) {
        const char *why =
            apr_psprintf(pconf, "no memory to share: %s", strerror(errno));

        modrb_sup_close(&a->state);
        free(a);
        return why;
    }
    app->pconf = pconf;
    app->s = s;
    app->path = path;
    app->name = apr_pstrdup(pconf, a->name);
    app->notes = apr_pcalloc(pconf, sizeof(*app->notes));
    a->app = app;
    /* From here on modrb_sup_cleanup takes it back. */
    a->next = modrb_sup->apps;
    modrb_sup->apps = a;

    rv = apr_generate_random_bytes(app->token, sizeof(app->token));
    if (rv != APR_SUCCESS) {
        return apr_psprintf(pconf, "no random bytes: %pm", &rv);
    }
    a->listener = modrb_sup_listen(path, max_conns);
    if (a->listener < 0) {
        a->path[0] = '\0'; /* not ours to remove */
        return apr_psprintf(pconf, "can't listen at %s: %s", path,
                            strerror(errno));
    }
    if (pipe2(gen, O_CLOEXEC) != 0) {
        return apr_psprintf(pconf, "no pipe: %s", strerror(errno));
    }
    a->gen_r = gen[0];
    a->gen_w = gen[1];

    app->argv = modrb_sup_argv(pconf, a->name, s, cfg, max_conns);
    app->env = modrb_app_environ(pconf, cfg);
    if (app->env == NULL) {
        return "its environment can't be built";
    }
    cfg->app = app;
    if (modrb_sup_input(pconf, app, cfg, 0)) {
        a->due = modrb_sup_now();
    } else {
        modrb_sup_give_up(a);
        modrb_sup_log_too_large(a->name, s);
    }

    return NULL;
}

/* Say once at each start where the app's requests go. */
static void modrb_sup_note(server_rec *main) {
    const modrb_sup_app_t *a;
    server_rec *s;

    for (s = main; s != NULL; s = s->next) {
        const modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        for (a = modrb_sup->apps; a != NULL; a = a->next) {
            if (cfg->app != NULL && a->app == cfg->app && a->registered &&
                a->why == NULL) {
                modrb_sup_log_running(s, cfg, (int)a->proc.pid);
            }
        }
    }
}

/*
 * The last of all post_config hooks, so nothing starts for a config that
 * another module refuses. httpd -t doesn't come here, and the first of the two
 * reads at httpd's start is left out. A failure here is a startup error, as it
 * is for the app abort counter.
 */
int modrb_sup_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                          apr_pool_t *ptemp, server_rec *main) {
    const char *dir = ap_runtime_dir_relative(pconf, "mod_rb");
    const char *why;
    server_rec *s;
    unsigned n;
    int max_conns = 1;

    (void)plog;
    if (ap_state_query(AP_SQ_MAIN_STATE) == AP_SQ_MS_CREATE_PRE_CONFIG) {
        return OK;
    }

    n = modrb_sup_count(main);
    modrb_sup = ap_retained_data_get(MODRB_SUP_RETAINED);
    if (modrb_sup == NULL) {
        if (n == 0) {
            return OK;
        }
        modrb_sup =
            ap_retained_data_create(MODRB_SUP_RETAINED, sizeof(*modrb_sup));
    }
    modrb_sup_pid = getpid();
    apr_pool_cleanup_register(pconf, NULL, modrb_sup_cleanup,
                              apr_pool_cleanup_null);
    modrb_sup_take_over(pconf);
    if (n == 0) {
        return OK;
    }

    why = dir != NULL ? modrb_sup_dir(ptemp, dir)
                      : "DefaultRuntimeDir is not a usable path";
    if (why == NULL) {
        why = modrb_sup_dir_fits(ptemp, dir);
    }
    if (why == NULL) {
        modrb_sup_clear(dir);
        max_conns = modrb_sup_max_conns();
        modrb_sup->generation++;
    }

    n = 0;
    for (s = main; s != NULL && why == NULL; s = s->next) {
        modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        if (cfg->vhost_app) {
            why = modrb_sup_add(pconf, s, cfg,
                                apr_psprintf(pconf, "%s/" MODRB_SUP_SOCK, dir,
                                             (unsigned)getpid(),
                                             (unsigned)modrb_sup->generation,
                                             n++),
                                max_conns);
        }
    }
    if (why != NULL) {
        return modrb_sup_cant(main, why);
    }

    modrb_sup_start(pconf);
    modrb_sup_note(main);

    return OK;
}

/*
 * In a new httpd child, before anything of an app runs. It keeps the token, the
 * socket's path and the read-only mapping, and the write end of the pipe, which
 * says that this child still lives.
 */
void modrb_sup_child_init(void) {
    modrb_sup_app_t *a;

    for (a = modrb_sup != NULL ? modrb_sup->apps : NULL; a != NULL;
         a = a->next) {
        modrb_sup_close(&a->listener);
        modrb_sup_close(&a->gen_r);
        modrb_sup_close(&a->state);
    }
}
