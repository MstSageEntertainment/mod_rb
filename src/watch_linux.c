/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * modrb_watch on Linux (per-vhost apps F6; watch.c says what it is for): one
 * thread, one poll loop, asleep while the app runs.
 *
 * The calls and their documentation:
 *   PR_SET_PDEATHSIG, PR_SET_DUMPABLE, PR_SET_CHILD_SUBREAPER
 *     https://man7.org/linux/man-pages/man2/prctl.2.html
 *   signalfd  https://man7.org/linux/man-pages/man2/signalfd.2.html
 *   /proc/PID/stat  https://man7.org/linux/man-pages/man5/proc_pid_stat.5.html
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* pipe2, __WALL */
#endif

#include "watch_os.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static uint32_t *watch_word; /* the state */
static int watch_sig = -1;
static int watch_gen = -1;
static int watch_in = -1;   /* modrb_host's stdin */
static int watch_ctrl = -1; /* its control channel */
static size_t watch_sent;   /* of the startup input */
static char **watch_argv;   /* its arguments */

int64_t watch_os_now(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

long watch_os_pid(void) { return (long)getpid(); }

void watch_os_time(char *when, size_t n, char *rest, size_t m) {
    struct timeval tv;
    struct tm tm;

    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &tm);
    strftime(when, n, "%a %b %d %H:%M:%S", &tm);
    snprintf(rest, m, ".%06ld %d", (long)tv.tv_usec, tm.tm_year + 1900);
}

static void watch_close(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

/* ---- the log ------------------------------------------------------------ */

static int watch_log_pipe;  /* it is one */
static int watch_log_polls; /* a write to it may wait: ask first */
static int watch_syslog;    /* it is syslog, not descriptor 2 */
static int watch_syslog_fd = -1;
static int64_t watch_syslog_due; /* when to try to connect again */

/*
 * The log's pipe is httpd's too, whose children write to it at any time: it can
 * be full although poll has just said that it isn't, and a write then waits.
 * O_NONBLOCK belongs to the open file description, which is httpd's as well,
 * so this process needs one of its own. The parent makes it where it can, as
 * the account that made the pipe (app_sup_linux.c). Returns 0, or why there is
 * none.
 */
static int watch_log_open(void) {
    struct stat st;
    int flags = fcntl(2, F_GETFL);
    int fd;
    int error;

    if (fstat(2, &st) != 0 || S_ISREG(st.st_mode)) {
        return 0;
    }
    watch_log_pipe = S_ISFIFO(st.st_mode);
    if (flags < 0 || (flags & O_NONBLOCK)) {
        return 0;
    }
    watch_log_polls = 1;
    if (!watch_log_pipe) {
        return 0;
    }
    fd = open("/proc/self/fd/2", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return errno;
    }
    error = dup2(fd, 2) < 0 ? errno : 0;
    close(fd);
    watch_log_polls = error != 0;

    return error;
}

/*
 * A connection of its own: syslog() waits while the daemon's queue is full, and
 * it has one facility and tag for the process, not one for each app. Without a
 * daemon the lines are lost, as httpd's own are; once a second it is looked for
 * again, when there is a line.
 */
static int watch_syslog_open(void) {
    struct sockaddr_un a;
    const char *path = "/dev/log"; /* glibc's _PATH_LOG */

    if (watch_syslog_fd >= 0) {
        return 1;
    }
    if (watch_os_now() < watch_syslog_due) {
        return 0;
    }
    watch_syslog_due = watch_os_now() + 1000;
#ifdef MODRB_WATCH_TEST
    if (getenv("MODRB_WATCH_TEST_SYSLOG") != NULL) {
        path = getenv("MODRB_WATCH_TEST_SYSLOG");
    }
#endif
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    watch_syslog_fd =
        socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (watch_syslog_fd >= 0 &&
        connect(watch_syslog_fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        watch_close(&watch_syslog_fd);
    }

    return watch_syslog_fd >= 0;
}

static int watch_syslog_send(const char *p, size_t n) {
    int again;

    for (again = 0; again < 2 && watch_syslog_open(); again++) {
        if (send(watch_syslog_fd, p, n, MSG_NOSIGNAL) >= 0) {
            return 1;
        }
        if (errno == EAGAIN || errno == EINTR) {
            return 0;
        }
        if (errno == EMSGSIZE || errno == ENOBUFS || errno == ENOMEM) {
            break;
        }
        watch_close(&watch_syslog_fd); /* another daemon may be there */
    }

    return WATCH_LOG_LOST;
}

void watch_os_syslog(void) { watch_syslog = 1; }

size_t watch_os_log_max(void) {
    return watch_log_pipe ? WATCH_ENTRY_PIPE : WATCH_ENTRY_MAX;
}

/* What to wait for if it takes nothing. */
static int watch_log_fd(void) { return watch_syslog ? watch_syslog_fd : 2; }

void watch_os_log_wait(int ms) {
    struct pollfd p;

    p.fd = watch_log_fd();
    p.events = POLLOUT;
    p.revents = 0;
    poll(&p, ms > 0, ms > 0 ? ms : 5); /* without a limit: a short sleep */
}

void watch_os_log_end(int ms) { (void)ms; }

int watch_os_log(const char *p, size_t n) {
    if (watch_syslog) {
        return watch_syslog_send(p, n);
    }
    if (watch_log_polls) {
        struct pollfd out;

        out.fd = 2;
        out.events = POLLOUT;
        out.revents = 0;
        if (poll(&out, 1, 0) != 1) {
            return 0;
        }
    }
    if (write(2, p, n) >= 0) {
        return 1;
    }

    return errno == EAGAIN || errno == EINTR ? 0 : errno == EPIPE ? -1 : 1;
}

/* ---- the app's output --------------------------------------------------- */

static int watch_outs[WATCH_OUTS] = {-1, -1, -1, -1};

void watch_os_out_close(int i) {
    if (watch_outs[i] >= 0) {
        close(watch_outs[i]);
        watch_outs[i] = -1;
    }
}

void watch_os_out_move(int from, int to) {
    watch_os_out_close(to);
    watch_outs[to] = watch_outs[from];
    watch_outs[from] = -1;
}

long watch_os_out_read(int i, char *buf, size_t n) {
    ssize_t r = watch_outs[i] >= 0 ? read(watch_outs[i], buf, n) : 0;

    if (r > 0) {
        return (long)r;
    }
    if (r < 0 && (errno == EAGAIN || errno == EINTR)) {
        return 0;
    }
    watch_os_out_close(i);

    return -1;
}

void watch_os_state(uint32_t v) {
    __atomic_store_n(watch_word, v, __ATOMIC_RELEASE);
}

/* ---- the startup input -------------------------------------------------- */

/* Read exactly n bytes before the limit. Returns NULL, or why not; "" if a
 * signal says that the parent has died or wants a stop. */
static const char *watch_full(unsigned char *buf, size_t n, int64_t limit) {
    while (n > 0) {
        struct pollfd p[2];
        int64_t left = limit - watch_os_now();
        ssize_t r;

        p[0].fd = MODRB_WATCH_FD_INPUT;
        p[1].fd = watch_sig;
        p[0].events = p[1].events = POLLIN;
        p[0].revents = p[1].revents = 0;
        if (left <= 0 || poll(p, 2, (int)left) == 0) {
            return "it did not come in time";
        }
        if (p[1].revents != 0) {
            return "";
        }
        r = recv(MODRB_WATCH_FD_INPUT, buf, n, MSG_DONTWAIT);
        if (r == 0) {
            return "it ends early";
        }
        if (r < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                continue;
            }
            return "it cannot be read";
        }
        buf += r;
        n -= (size_t)r;
    }

    return NULL;
}

/* Ask for the startup input and keep it as it comes: modrb_host reads the same
 * layout. */
static const char *watch_input(watch_t *w) {
    int64_t limit = watch_os_now() + watch_wait_ms(WATCH_INPUT_S);
    unsigned char head[WATCH_HEAD];
    const char *why;
    uint32_t len;

    if (send(MODRB_WATCH_FD_INPUT, MODRB_WATCH_ASK, 1, MSG_NOSIGNAL) != 1) {
        return "it cannot be asked for";
    }
    why = watch_full(head, sizeof(head), limit);
    if (why != NULL) {
        return why;
    }
    why = watch_input_head(head, &len);
    if (why != NULL) {
        return why;
    }

    w->input_len = WATCH_HEAD + (size_t)len;
    w->input = malloc(w->input_len);
    if (w->input == NULL) {
        return "no memory";
    }
    memcpy(w->input, head, WATCH_HEAD);
    why = watch_full(w->input + WATCH_HEAD, len, limit);
    if (why != NULL) {
        return why;
    }

    return watch_input_ok(w->input + WATCH_HEAD, len, 0) ? NULL
                                                         : "it is malformed";
}

/* ---- modrb_host's life -------------------------------------------------- */

/* In the new process. The copy of the secrets goes at the exec; until then it
 * is as closed to others as the watcher's. What goes wrong it says on the
 * control channel: the log, and what waits for it, is the watcher's. */
static void watch_exec(const watch_t *w, pid_t watcher, const int fds[4]) {
    static const int to[4] = {0, 1, 2, MODRB_WATCH_HOST_CONTROL};
    sigset_t none;
    int s;

    /* The app dies with its watcher, however that ends. */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != watcher) {
        _exit(1);
    }
    setsid();
    for (s = 1; s < NSIG; s++) {
        signal(s, SIG_DFL);
    }
    for (s = 0; s < 4; s++) {
        if (dup2(fds[s], to[s]) < 0) {
            _exit(1);
        }
    }
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    if (w->dir != NULL && chdir(w->dir) != 0) {
        dprintf(MODRB_WATCH_HOST_CONTROL,
                "E can't change to the directory %s: %s\n", w->dir,
                strerror(errno));
        _exit(1);
    }
    execve(w->program[0], watch_argv, environ);
    dprintf(MODRB_WATCH_HOST_CONTROL, "E can't run %s: %s\n", w->program[0],
            strerror(errno));
    _exit(1);
}

/* modrb_host's arguments and the two that watch.h adds. */
static int watch_arguments(const watch_t *w) {
    static char control[] = "--control";
    static char fd[12];
    size_t n = 0;

    while (w->program[n] != NULL) {
        n++;
    }
    watch_argv = malloc((n + 3) * sizeof(*watch_argv));
    if (watch_argv == NULL) {
        return -1;
    }
    memcpy(watch_argv, w->program, n * sizeof(*watch_argv));
    snprintf(fd, sizeof(fd), "%d", MODRB_WATCH_HOST_CONTROL);
    watch_argv[n] = control;
    watch_argv[n + 1] = fd;
    watch_argv[n + 2] = NULL;

    return 0;
}

/* Its stdin, stdout, stderr and control channel. */
int watch_os_start(watch_t *w, char *why, size_t n) {
    pid_t me = getpid();
    pid_t pid = -1;
    int ours[4] = {-1, -1, -1, -1};
    int theirs[4] = {-1, -1, -1, -1};
    int error;
    int i;

    for (i = 0; i < 4; i++) {
        int fd[2];

        if (pipe2(fd, O_CLOEXEC) != 0) {
            break;
        }
        ours[i] = fd[i == 0];
        theirs[i] = fd[i != 0];
    }
    if (i == 4) {
        pid = fork();
        if (pid == 0) {
            watch_exec(w, me, theirs);
        }
    }
    error = errno;
    for (i = 0; i < 4; i++) {
        watch_close(&theirs[i]);
        if (pid < 0) {
            watch_close(&ours[i]);
        } else {
            fcntl(ours[i], F_SETFL, O_NONBLOCK);
        }
    }
    if (pid < 0) {
        snprintf(why, n, "%s", strerror(error));
        return -1;
    }

    w->host = pid;
    watch_in = ours[0];
    watch_outs[0] = ours[1];
    watch_outs[1] = ours[2];
    watch_ctrl = ours[3];
    watch_sent = 0;

    return 0;
}

void watch_os_kill(watch_t *w) { kill((pid_t)w->host, SIGKILL); }

void watch_os_hang_up(watch_t *w) {
    (void)w;
    watch_close(&watch_in);
}

void watch_os_forget(watch_t *w) {
    (void)w;
    watch_close(&watch_in);
    watch_close(&watch_ctrl);
}

static void watch_listen(watch_t *w) {
    char buf[512];

    while (watch_ctrl >= 0) {
        ssize_t r = read(watch_ctrl, buf, sizeof(buf));

        if (r < 0) {
            return; /* nothing more now */
        }
        if (r == 0) {
            watch_close(&watch_ctrl);
            return;
        }
        watch_said(w, buf, (size_t)r);
    }
}

static void watch_give(watch_t *w) {
    ssize_t r =
        write(watch_in, w->input + watch_sent, w->input_len - watch_sent);

    if (r > 0) {
        watch_sent += (size_t)r;
        if (watch_sent == w->input_len) {
            watch_given(w);
        }
    } else if (r < 0 && errno != EAGAIN && errno != EINTR) {
        /* It has ended or closed its stdin. The limit ends it if it lives. */
        watch_close(&watch_in);
    }
}

/* modrb_host has ended with this status. */
static void watch_status(watch_t *w, int status) {
    char how[160];

    if (WIFSIGNALED(status)) {
        snprintf(how, sizeof(how), "by signal %d (%s)", WTERMSIG(status),
                 strsignal(WTERMSIG(status)));
    } else {
        snprintf(how, sizeof(how), "with exit code %d%s", WEXITSTATUS(status),
                 watch_code(WEXITSTATUS(status)));
    }
    watch_ended(w, how);
}

/* Reap all that has ended. This process is the subreaper of everything the app
 * started, so when it has no child, nothing of that is left. */
static void watch_reap(watch_t *w) {
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG | __WALL)) > 0) {
        if (pid == w->host) {
            w->reaped = 1;
            watch_listen(w); /* what it said before it ended */
            watch_status(w, status);
        }
    }
    if (pid < 0 && errno == ECHILD) {
        w->leftovers = 0;
    }
}

/* Kill the children there are; theirs become this process's in turn. A child's
 * pid can't be another process's before it has been reaped here. */
void watch_os_clear(void) {
    DIR *d = opendir("/proc");
    struct dirent *e;

    while (d != NULL && (e = readdir(d)) != NULL) {
        char path[300];
        char buf[512];
        const char *p;
        ssize_t n;
        int ppid;
        int fd;

        if (!isdigit((unsigned char)e->d_name[0])) {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        buf[n > 0 ? n : 0] = '\0';
        /* pid (name) state ppid ...; the name may hold anything */
        p = strrchr(buf, ')');
        if (p != NULL && sscanf(p + 1, " %*c %d", &ppid) == 1 &&
            ppid == (int)getpid()) {
            kill((pid_t)atoi(e->d_name), SIGKILL);
        }
    }
    if (d != NULL) {
        closedir(d);
    }
}

int watch_os_wait(watch_t *w, int ms) {
    enum { SIG, GEN, CTRL, IN, LOG, OUT, NFDS = OUT + WATCH_OUTS };
    struct pollfd p[NFDS];
    int i;

    p[SIG].fd = watch_sig;
    p[GEN].fd = w->stopping ? -1 : watch_gen;
    p[CTRL].fd = watch_ctrl;
    p[IN].fd = w->phase == WATCH_GIVING ? watch_in : -1;
    p[LOG].fd = watch_out_waits() ? watch_log_fd() : -1;
    for (i = 0; i < WATCH_OUTS; i++) {
        p[OUT + i].fd = watch_out_reads(i) ? watch_outs[i] : -1;
    }
    for (i = 0; i < NFDS; i++) {
        p[i].events = i == IN || i == LOG ? POLLOUT : POLLIN;
        p[i].revents = 0;
    }
    if (poll(p, NFDS, ms) < 0 && errno != EINTR) {
        watch_log(WATCH_CRIT, "the watcher can't wait: %s", strerror(errno));
        return -1; /* the app ends with it (PR_SET_PDEATHSIG) */
    }

    if (p[SIG].revents != 0) {
        struct signalfd_siginfo si;

        while (read(watch_sig, &si, sizeof(si)) == sizeof(si)) {
            if (si.ssi_signo != SIGCHLD) {
                watch_stop(w);
            }
        }
    }
    if (p[GEN].revents != 0) {
        char c[64];

        if (read(watch_gen, c, sizeof(c)) <= 0) {
            watch_stop(w);
        }
    }
    if (p[CTRL].revents != 0) {
        watch_listen(w);
    }
    if (w->phase == WATCH_GIVING && watch_in >= 0) {
        watch_give(w);
    }
    watch_reap(w);

    return 0;
}

/* ---- the start ---------------------------------------------------------- */

/* Close what httpd's parent left open, and give fd 1 and 2 something. Returns
 * a descriptor of /dev/null, or -1. */
static int watch_descriptors(void) {
    DIR *d = opendir("/proc/self/fd");
    struct dirent *e;
    int nul;

    if (d == NULL) {
        return -1;
    }
    while ((e = readdir(d)) != NULL) {
        int fd = atoi(e->d_name);

        if (fd > MODRB_WATCH_FD_STATE && fd != dirfd(d)) {
            close(fd);
        }
    }
    closedir(d);

    nul = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (nul < 0 || dup2(nul, 1) < 0 ||
        (fcntl(2, F_GETFD) < 0 && dup2(nul, 2) < 0)) {
        return -1;
    }

    return nul;
}

static int watch_main(int argc, char **argv) {
    static watch_t w;
    const char *why;
    struct stat st;
    sigset_t set;
    int nul;
    int rc;

    if (watch_options(&w, argc, argv) != 0) {
        return 1;
    }
    rc = watch_log_open();

    /* Stop when httpd's parent dies. If it did before this call, the signal
     * never comes: this process already has another parent. */
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) {
        watch_log(WATCH_CRIT, "the watcher can't follow httpd's parent: %s",
                  strerror(errno));
        return 1;
    }
    if (getppid() != (pid_t)w.parent) {
        return 1;
    }
    /* From here on no other process of this user can read this one's memory or
     * descriptors. Only then may the secrets come. */
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0 ||
        prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0) {
        watch_log(WATCH_CRIT, "the watcher can't protect itself: %s",
                  strerror(errno));
        return 1;
    }

    nul = watch_descriptors();
    if (nul < 0) {
        watch_log(WATCH_CRIT, "the watcher needs /proc and /dev/null: %s",
                  strerror(errno));
        return 1;
    }
    if (fstat(MODRB_WATCH_FD_LISTENER, &st) != 0 || !S_ISSOCK(st.st_mode) ||
        fcntl(MODRB_WATCH_FD_LISTENER, F_SETFD, 0) != 0 ||
        fcntl(MODRB_WATCH_FD_GENERATION, F_SETFD, FD_CLOEXEC) != 0 ||
        fstat(MODRB_WATCH_FD_STATE, &st) != 0 ||
        st.st_size < (off_t)sizeof(uint32_t)) {
        watch_log(WATCH_CRIT, "the watcher was given wrong descriptors");
        return 1;
    }
    if (rc != 0) {
        watch_log(
            MODRB_ENTRY_WARNING,
            "the watcher can't open the log's pipe for itself: %s; if the "
            "pipe is full, it may have to wait for it",
            strerror(rc));
    }
    if (watch_arguments(&w) != 0) {
        watch_log(WATCH_CRIT, "the watcher can't start: no memory");
        return 1;
    }
    watch_word = mmap(NULL, sizeof(uint32_t), PROT_READ | PROT_WRITE,
                      MAP_SHARED, MODRB_WATCH_FD_STATE, 0);
    if (watch_word == MAP_FAILED) {
        watch_log(WATCH_CRIT, "the watcher can't map the state: %s",
                  strerror(errno));
        return 1;
    }
    close(MODRB_WATCH_FD_STATE); /* the app must not have it */
    watch_gen = MODRB_WATCH_FD_GENERATION;

    /* Every signal is blocked; these three are read in the loop. httpd sends
     * its process group others, which don't concern this program. */
    sigfillset(&set);
    sigprocmask(SIG_BLOCK, &set, NULL);
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    watch_sig = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (watch_sig < 0) {
        watch_log(WATCH_CRIT, "the watcher can't take signals: %s",
                  strerror(errno));
        return 1;
    }

    why = watch_input(&w);
    if (why != NULL) {
        if (why[0] == '\0') {
            return 0;
        }
        watch_log(WATCH_CRIT, "the watcher's startup input is refused: %s",
                  why);
        return 1;
    }
    dup2(nul, MODRB_WATCH_FD_INPUT);
    close(nul);

    rc = watch_run(&w);
    explicit_bzero(w.input, w.input_len);

    return rc;
}

int main(int argc, char **argv) {
    int rc = watch_main(argc, argv);

    watch_out_end(rc == 0);

    return rc;
}
