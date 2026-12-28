/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - AF_UNIX sockets, both platforms (per-vhost apps F4b). Plain C: no
 * APR, no httpd, no Ruby. The calls and where each is documented:
 *
 * Windows (winsock2.h, ws2tcpip.h, afunix.h, windows.h):
 *   socket, bind, listen, connect, closesocket, recv, send, setsockopt,
 *     ioctlsocket, WSAGetLastError, WSAStartup
 *     https://learn.microsoft.com/en-us/windows/win32/api/winsock2/
 *   AF_UNIX, sockaddr_un, UNIX_PATH_MAX            afunix.h (SDK)
 *   GetFileAttributesA, DeleteFileA                windows.h (fileapi.h)
 *     https://learn.microsoft.com/en-us/windows/win32/api/fileapi/
 *   SetHandleInformation                           windows.h (handleapi.h)
 *     https://learn.microsoft.com/en-us/windows/win32/api/handleapi/
 *   WSADuplicateSocketW's data, WSASocketW (WSA_FLAG_NO_HANDLE_INHERIT)
 *                                                  winsock2.h
 *     https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsaduplicatesocketw
 *   WSAPoll                                        ws2tcpip.h
 *     https://learn.microsoft.com/en-us/windows/win32/api/ws2tcpip/
 *
 * POSIX (man pages, section 2 unless given):
 *   socket, bind, listen, accept, connect, send, setsockopt, AF_UNIX,
 *     MSG_NOSIGNAL                                 sys/socket.h
 *   sockaddr_un, sun_path                          sys/un.h, man 7 unix
 *   stat, S_ISSOCK                                 sys/stat.h
 *   read, close, unlink                            unistd.h
 *   fcntl (F_SETFD, FD_CLOEXEC, F_SETFL, O_NONBLOCK) fcntl.h
 *   poll                                           poll.h
 *   strerror                                       string.h, man 3 strerror
 */

#include "wire_sock.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#endif

#include <stdint.h> /* intptr_t */
#include <stdio.h>  /* snprintf */
#include <string.h> /* strlen, memset, memcpy */

#ifndef AF_UNIX
#error "AF_UNIX is not defined by this platform's headers"
#endif

/* The OS handle as an integer, and the last error of a failed call. */
static int host_sock_last_errno(void) {
#ifdef _WIN32
    return (int)WSAGetLastError();
#else
    return errno;
#endif
}

#ifdef _WIN32
/* Winsock must be started before any socket call (winsock2.h,
 * https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsastartup).
 * WSAStartup is reference-counted and thread-safe, so the guard only keeps it
 * from being repeated: in the app process the first socket is made before any
 * other thread exists, and httpd's threads can at most start it twice. */
static int host_sock_win_inited = 0;

static int host_sock_win_init(void) {
    if (!host_sock_win_inited) {
        WSADATA wsa;
        int r = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (r != 0) {
            return r;
        }
        host_sock_win_inited = 1;
    }
    return 0;
}
#endif

/* Not inherited by processes the app starts: FD_CLOEXEC on POSIX (fcntl.h,
 * man 3 fcntl), HANDLE_FLAG_INHERIT cleared on Windows (handleapi.h). */
static void host_sock_no_inherit(host_sock_t *s) {
#ifdef _WIN32
    SetHandleInformation((HANDLE)(intptr_t)s->fd, HANDLE_FLAG_INHERIT, 0);
#else
    fcntl((int)(intptr_t)s->fd, F_SETFD, FD_CLOEXEC);
#endif
}

static void host_sock_os_close(host_sock_t *s) {
    if (s->open) {
#ifdef _WIN32
        closesocket((SOCKET)(intptr_t)s->fd);
#else
        close((int)(intptr_t)s->fd);
#endif
        s->open = 0;
    }
}

static host_sock_t host_sock_os_new(void) {
    host_sock_t s;
    s.open = 0;
    s.err = 0;
    s.fd = NULL;
    s.ms = 0;
#ifdef _WIN32
    int init = host_sock_win_init();
    SOCKET fd;
    if (init != 0) {
        s.err = init;
        return s;
    }
    /* Never inheritable, not even for a moment: other threads may be starting
     * processes. */
    fd = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0,
                    WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (fd == INVALID_SOCKET) {
        s.err = host_sock_last_errno();
        return s;
    }
    s.fd = (void *)(intptr_t)fd;
#else
#ifdef SOCK_CLOEXEC
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (fd < 0) {
        s.err = host_sock_last_errno();
        return s;
    }
    s.fd = (void *)(intptr_t)fd;
#endif
    s.open = 1;
    host_sock_no_inherit(&s);
    return s;
}

/* The path was checked to fit sun_path with its NUL, so copying len+1 bytes
 * (the string and its terminator) is in bounds; no strcpy, which MSVC warns
 * on and the project does not silence. */
static void host_sock_fill(struct sockaddr_un *sa, const char *path) {
    size_t len = strlen(path);
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    memcpy(sa->sun_path, path, len + 1);
}

/* A path that does not fit sun_path (UNIX_PATH_MAX, 108 on both platforms)
 * with its NUL is refused before any syscall. */
static int host_sock_path_too_long(const char *path) {
    return strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path);
}

/* Is something listening at path right now? connect succeeds only for a live
 * listener; a stale socket, an ordinary file or nothing all refuse. */
static int host_sock_is_live(const char *path) {
    struct sockaddr_un sa;
    host_sock_t probe = host_sock_os_new();
    int live;

    if (!probe.open) {
        return 0;
    }
    host_sock_fill(&sa, path);
#ifdef _WIN32
    live = connect((SOCKET)(intptr_t)probe.fd, (struct sockaddr *)&sa,
                   sizeof(sa)) == 0;
#else
    live = connect((int)(intptr_t)probe.fd, (struct sockaddr *)&sa,
                   sizeof(sa)) == 0;
#endif
    host_sock_os_close(&probe);
    return live;
}

int host_sock_listen(const char *path, int backlog, host_sock_t *out) {
    struct sockaddr_un sa;

    out->open = 0;
    out->fd = NULL;
    out->ms = 0;
    out->err = 0;

    if (host_sock_path_too_long(path)) {
#ifdef _WIN32
        out->err = ERROR_BAD_PATHNAME;
#else
        out->err = ENAMETOOLONG;
#endif
        return HOST_SOCK_ERROR;
    }

#ifdef _WIN32
    {
        /* windows.h (fileapi.h): a stale socket leaves a reparse point, an
         * ordinary file is left alone. */
        DWORD attr = GetFileAttributesA(path);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if (!(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
                out->err = ERROR_ALREADY_EXISTS; /* an ordinary file: refuse */
                return HOST_SOCK_ERROR;
            }
            if (host_sock_is_live(path)) {
                out->err = ERROR_ALREADY_EXISTS; /* a live host: refuse */
                return HOST_SOCK_ERROR;
            }
            DeleteFileA(path); /* stale: replace it */
        }
    }
#else
    {
        struct stat st;
        if (stat(path, &st) == 0) {
            if (!S_ISSOCK(st.st_mode)) {
                out->err = EEXIST; /* an ordinary file or dir: refuse */
                return HOST_SOCK_ERROR;
            }
            if (host_sock_is_live(path)) {
                out->err = EADDRINUSE; /* a live host: refuse */
                return HOST_SOCK_ERROR;
            }
            unlink(path); /* stale: replace it */
        }
    }
#endif

    *out = host_sock_os_new();
    if (!out->open) {
        return HOST_SOCK_ERROR;
    }

    host_sock_fill(&sa, path);
#ifdef _WIN32
    {
        int rc =
            bind((SOCKET)(intptr_t)out->fd, (struct sockaddr *)&sa, sizeof(sa));
        if (rc == SOCKET_ERROR) {
            out->err = host_sock_last_errno();
            host_sock_os_close(out);
            return HOST_SOCK_ERROR;
        }
        rc = listen((SOCKET)(intptr_t)out->fd, backlog);
        if (rc == SOCKET_ERROR) {
            out->err = host_sock_last_errno();
            host_sock_os_close(out);
            return HOST_SOCK_ERROR;
        }
    }
#else
    if (bind((int)(intptr_t)out->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        out->err = host_sock_last_errno();
        host_sock_os_close(out);
        return HOST_SOCK_ERROR;
    }
    if (listen((int)(intptr_t)out->fd, backlog) < 0) {
        out->err = host_sock_last_errno();
        host_sock_os_close(out);
        return HOST_SOCK_ERROR;
    }
#endif
    return HOST_SOCK_OK;
}

const char *host_sock_adopt(int fd, const void *data, size_t n,
                            host_sock_t *out) {
    struct sockaddr_storage sa;
    int on = 0;
#ifdef _WIN32
    WSAPROTOCOL_INFOW info;
    SOCKET s;
    int len = sizeof(on);
    int salen = sizeof(sa);

    (void)fd;
    memset(out, 0, sizeof(*out));
    if (n == 0) {
        return "it is missing";
    }
    if (n != sizeof(info) || host_sock_win_init() != 0) {
        return "its data is not valid";
    }
    memcpy(&info, data, sizeof(info));
    s = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                   &info, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET) {
        return "its data is not valid";
    }
    /* Data made for another process opens too, but not as a socket; the number
     * may then be another handle of this process, so nothing here closes it. */
    if (getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, (char *)&on, &len) != 0) {
        return "it is not a socket";
    }
#else
    int s = fd;
    socklen_t len = sizeof(on);
    socklen_t salen = sizeof(sa);

    (void)data;
    (void)n;
    memset(out, 0, sizeof(*out));
    if (fcntl(s, F_GETFD) < 0) {
        return "it is missing";
    }
    if (getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, &on, &len) != 0) {
        return "it is not a socket";
    }
#endif

    memset(&sa, 0, sizeof(sa));
    if (getsockname(s, (struct sockaddr *)&sa, &salen) != 0 ||
        sa.ss_family != AF_UNIX) {
        return "it is not an AF_UNIX socket";
    }
    if (!on) {
        return "it is not listening";
    }

    out->fd = (void *)(intptr_t)s;
    out->open = 1;
    /* On Windows WSA_FLAG_NO_HANDLE_INHERIT would not do: a socket opened from
     * such data is inheritable with it too (measured, build 26300). */
    host_sock_no_inherit(out);

    return NULL;
}

/* From now on no call on it blocks. */
static int host_sock_nonblock(host_sock_t *s) {
#ifdef _WIN32
    u_long on = 1;

    return ioctlsocket((SOCKET)(intptr_t)s->fd, FIONBIO, &on);
#else
    int fd = (int)(intptr_t)s->fd;

    return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#endif
}

static int host_sock_connect_to(const char *path, int block, host_sock_t *out) {
    struct sockaddr_un sa;

    out->open = 0;
    out->fd = NULL;
    out->ms = 0;
    out->err = 0;

    if (host_sock_path_too_long(path)) {
#ifdef _WIN32
        out->err = ERROR_BAD_PATHNAME;
#else
        out->err = ENAMETOOLONG;
#endif
        return HOST_SOCK_ERROR;
    }

    *out = host_sock_os_new();
    if (!out->open) {
        return HOST_SOCK_ERROR;
    }

    host_sock_fill(&sa, path);
#ifdef _WIN32
    /* It connects first: a connect that doesn't block would not tell when it is
     * done, and this one always answers at once (measured, build 26300). */
    if (connect((SOCKET)(intptr_t)out->fd, (struct sockaddr *)&sa,
                sizeof(sa)) == SOCKET_ERROR ||
        (!block && host_sock_nonblock(out) != 0)) {
        out->err = host_sock_last_errno();
        host_sock_os_close(out);
        return HOST_SOCK_ERROR;
    }
#else
    /* It is there at once or not at all; a full backlog is EAGAIN (man 2
     * connect). */
    if ((!block && host_sock_nonblock(out) < 0) ||
        connect((int)(intptr_t)out->fd, (struct sockaddr *)&sa, sizeof(sa)) <
            0) {
        out->err = host_sock_last_errno();
        host_sock_os_close(out);
        return !block && out->err == EAGAIN ? HOST_SOCK_TIMEOUT
                                            : HOST_SOCK_ERROR;
    }
#endif
    return HOST_SOCK_OK;
}

int host_sock_connect(const char *path, host_sock_t *out) {
    return host_sock_connect_to(path, 1, out);
}

int host_sock_connect_now(const char *path, host_sock_t *out) {
    return host_sock_connect_to(path, 0, out);
}

/* Both platforms retry EINTR (man 2 read, man 2 write; Winsock WSAEINTR), and
 * a set send/receive timeout shows up as "would block" or WSAETIMEDOUT. */
static int host_sock_is_timeout(int e) {
#ifdef _WIN32
    return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK;
#else
    return e == EAGAIN || e == EWOULDBLOCK || e == ETIMEDOUT;
#endif
}

static int host_sock_is_intr(int e) {
#ifdef _WIN32
    return e == WSAEINTR;
#else
    return e == EINTR;
#endif
}

int host_sock_accept(host_sock_t *ls, host_sock_t *out) {
    out->open = 0;
    out->fd = NULL;
    out->ms = 0;
    out->err = 0;

    for (;;) {
        int e;
#ifdef _WIN32
        SOCKET fd = accept((SOCKET)(intptr_t)ls->fd, NULL, NULL);
        if (fd == INVALID_SOCKET) {
            e = host_sock_last_errno();
            if (host_sock_is_intr(e)) {
                continue;
            }
            if (host_sock_is_timeout(e)) {
                out->err = e;
                return HOST_SOCK_TIMEOUT;
            }
            out->err = e;
            return HOST_SOCK_ERROR;
        }
        out->fd = (void *)(intptr_t)fd;
#else
        int fd = accept((int)(intptr_t)ls->fd, NULL, NULL);
        if (fd < 0) {
            e = host_sock_last_errno();
            if (host_sock_is_intr(e)) {
                continue;
            }
            if (host_sock_is_timeout(e)) {
                out->err = e;
                return HOST_SOCK_TIMEOUT;
            }
            out->err = e;
            return HOST_SOCK_ERROR;
        }
        out->fd = (void *)(intptr_t)fd;
#endif
        out->open = 1;
        host_sock_no_inherit(out);
        return HOST_SOCK_OK;
    }
}

#ifdef _WIN32
/*
 * Wait until recv has something to return: bytes, the peer's close, or an
 * error. HOST_SOCK_OK, or HOST_SOCK_TIMEOUT after the socket's limit, or
 * HOST_SOCK_ERROR.
 *
 * A recv already waiting on an AF_UNIX socket can miss the peer's close: it
 * sleeps on until SO_RCVTIMEO, or forever without one, while a second recv
 * sees the close at once. Measured on Windows 11 (build 26300) with a peer that
 * writes 8 bytes and closes: 15 missed in 28,413 connections, one in about
 * 1,500 to 2,500. So the wait is WSAPoll's, and recv is called only once it
 * cannot block. No Microsoft source was found for this; other projects report
 * the same, and none lost with WSAPoll:
 *   https://github.com/ChristianPresley/zig-sdk/pull/34
 *   https://github.com/bindreams/ssh-broker/pull/102
 * send was measured too and needs no such wait (host_sock_write).
 */
static int host_sock_wait_recv(host_sock_t *s) {
    WSAPOLLFD p;

    for (;;) {
        int r;

        memset(&p, 0, sizeof(p));
        p.fd = (SOCKET)(intptr_t)s->fd;
        p.events = POLLIN;
        /* A negative time waits without a limit; 0 would not wait at all. */
        r = WSAPoll(&p, 1, s->ms > 0 ? s->ms : -1);
        if (r > 0) {
            return HOST_SOCK_OK; /* POLLHUP and POLLERR too: recv says which */
        }
        if (r == 0) {
            s->err = WSAETIMEDOUT;
            return HOST_SOCK_TIMEOUT;
        }
        s->err = host_sock_last_errno();
        if (!host_sock_is_intr(s->err)) {
            return HOST_SOCK_ERROR;
        }
    }
}
#endif

int host_sock_read(host_sock_t *s, void *buf, size_t want, size_t *got) {
    size_t done = 0;
    *got = 0;

    while (done < want) {
        int e;
#ifdef _WIN32
        int r = host_sock_wait_recv(s);

        if (r != HOST_SOCK_OK) {
            return r;
        }
        r = recv((SOCKET)(intptr_t)s->fd, (char *)buf + done,
                 (int)(want - done), 0);
        if (r == SOCKET_ERROR) {
            e = host_sock_last_errno();
            if (host_sock_is_intr(e)) {
                continue;
            }
            if (host_sock_is_timeout(e)) {
                s->err = e;
                return HOST_SOCK_TIMEOUT;
            }
            s->err = e;
            return done == 0 ? HOST_SOCK_CLOSED : HOST_SOCK_PARTIAL;
        }
        if (r == 0) {
            break; /* the peer closed */
        }
        done += (size_t)r;
#else
        ssize_t n = read((int)(intptr_t)s->fd, (char *)buf + done, want - done);
        if (n < 0) {
            e = host_sock_last_errno();
            if (host_sock_is_intr(e)) {
                continue;
            }
            if (host_sock_is_timeout(e)) {
                s->err = e;
                return HOST_SOCK_TIMEOUT;
            }
            s->err = e;
            return done == 0 ? HOST_SOCK_CLOSED : HOST_SOCK_PARTIAL;
        }
        if (n == 0) {
            break; /* the peer closed */
        }
        done += (size_t)n;
#endif
    }

    *got = done;
    if (done == want) {
        return HOST_SOCK_OK;
    }
    /* The peer closed mid-read: nothing yet is CLOSED, some is PARTIAL. */
    return done == 0 ? HOST_SOCK_CLOSED : HOST_SOCK_PARTIAL;
}

/* No wait like the read's here: 120,000 sends blocked on a full socket, with a
 * send timeout and with none, all ended within 56 ms of the peer closing or
 * its process being killed (Windows 11, build 26300). */
int host_sock_write(host_sock_t *s, const void *buf, size_t want) {
    size_t done = 0;

    while (done < want) {
        int e;
#ifdef _WIN32
        int r = send((SOCKET)(intptr_t)s->fd, (const char *)buf + done,
                     (int)(want - done), 0);
        if (r == SOCKET_ERROR) {
            e = host_sock_last_errno();
            if (host_sock_is_intr(e)) {
                continue;
            }
            if (host_sock_is_timeout(e)) {
                s->err = e;
                return HOST_SOCK_TIMEOUT;
            }
            s->err = e;
            return HOST_SOCK_ERROR;
        }
        done += (size_t)r;
#else
        ssize_t n = send((int)(intptr_t)s->fd, (const char *)buf + done,
                         want - done, MSG_NOSIGNAL);
        if (n < 0) {
            e = host_sock_last_errno();
            if (host_sock_is_intr(e)) {
                continue;
            }
            if (host_sock_is_timeout(e)) {
                s->err = e;
                return HOST_SOCK_TIMEOUT;
            }
            s->err = e;
            return HOST_SOCK_ERROR;
        }
        done += (size_t)n;
#endif
    }

    return HOST_SOCK_OK;
}

int host_sock_wait_readable(host_sock_t *s, int ms) {
#ifdef _WIN32
    WSAPOLLFD p;
#else
    struct pollfd p;
#endif
    int r;

    memset(&p, 0, sizeof(p));
#ifdef _WIN32
    p.events = POLLIN;
    p.fd = (SOCKET)(intptr_t)s->fd;
#else
    p.events = POLLIN;
    p.fd = (int)(intptr_t)s->fd;
#endif

    for (;;) {
#ifdef _WIN32
        r = WSAPoll(&p, 1, ms);
#else
        r = poll(&p, 1, ms);
#endif
        if (r == 0) {
            return 0; /* timed out */
        }
        if (r > 0 && (p.revents & POLLIN)) {
            return 1;
        }
        if (r > 0) {
            /* POLLERR, POLLHUP or POLLNVAL alone: it stays so, and every later
             * call would return at once, so it is an error, not a timeout. */
#ifdef _WIN32
            s->err = (p.revents & POLLNVAL) ? WSAENOTSOCK : WSAECONNABORTED;
#else
            s->err = (p.revents & POLLNVAL) ? EBADF : EIO;
#endif
            return -1;
        }
        {
            int e = host_sock_last_errno();
            if (host_sock_is_intr(e)) {
                continue;
            }
            s->err = e;
            return -1;
        }
    }
}

/* What a call that doesn't block has returned: bytes, 0 or -1. */
static int host_sock_moved(host_sock_t *s, long n, size_t *moved) {
    *moved = n > 0 ? (size_t)n : 0;
    if (n > 0) {
        return HOST_SOCK_OK;
    }
    if (n == 0) {
        return HOST_SOCK_CLOSED;
    }
    s->err = host_sock_last_errno();

    return host_sock_is_timeout(s->err) || host_sock_is_intr(s->err)
               ? HOST_SOCK_TIMEOUT
               : HOST_SOCK_ERROR;
}

int host_sock_recv_now(host_sock_t *s, void *buf, size_t n, size_t *moved) {
#ifdef _WIN32
    return host_sock_moved(
        s, recv((SOCKET)(intptr_t)s->fd, (char *)buf, (int)n, 0), moved);
#else
    return host_sock_moved(s, (long)read((int)(intptr_t)s->fd, buf, n), moved);
#endif
}

int host_sock_send_now(host_sock_t *s, const void *buf, size_t n,
                       size_t *moved) {
#ifdef _WIN32
    return host_sock_moved(
        s, send((SOCKET)(intptr_t)s->fd, (const char *)buf, (int)n, 0), moved);
#else
    return host_sock_moved(
        s, (long)send((int)(intptr_t)s->fd, buf, n, MSG_NOSIGNAL), moved);
#endif
}

void host_sock_poll(host_sock_t *s, int to_write, int ms) {
#ifdef _WIN32
    WSAPOLLFD p;

    memset(&p, 0, sizeof(p));
    p.fd = (SOCKET)(intptr_t)s->fd;
    p.events = to_write ? POLLOUT : POLLIN;
    WSAPoll(&p, 1, ms);
#else
    struct pollfd p;

    memset(&p, 0, sizeof(p));
    p.fd = (int)(intptr_t)s->fd;
    p.events = to_write ? POLLOUT : POLLIN;
    poll(&p, 1, ms);
#endif
}

void host_sock_timeout(host_sock_t *s, int ms) {
    s->ms = ms;
#ifdef _WIN32
    DWORD t = (DWORD)ms;

    setsockopt((SOCKET)(intptr_t)s->fd, SOL_SOCKET, SO_RCVTIMEO, (char *)&t,
               sizeof(t));
    setsockopt((SOCKET)(intptr_t)s->fd, SOL_SOCKET, SO_SNDTIMEO, (char *)&t,
               sizeof(t));
#else
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt((int)(intptr_t)s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt((int)(intptr_t)s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

void host_sock_close(host_sock_t *s) { host_sock_os_close(s); }

const char *host_sock_err(const host_sock_t *s, char *buf, size_t n) {
    int e = s != NULL ? s->err : 0;
#ifdef _WIN32
    snprintf(buf, n, "Winsock error %d", e);
#else
    snprintf(buf, n, "%s (errno %d)", strerror(e), e);
#endif
    return buf;
}
