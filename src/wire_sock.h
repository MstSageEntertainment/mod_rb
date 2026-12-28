/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - AF_UNIX sockets, both platforms (per-vhost apps F4b). Plain C: no
 * APR, no httpd, no Ruby, so this builds into the app process and into the
 * test program alike. One OS handle per socket; the reads and writes are
 * exact, and closed, partial, timeout and error stay distinct (host_sock_*
 * below). Windows uses Winsock's AF_UNIX (afunix.h, since build 1709); APR
 * 1.7.6 has APR_HAVE_SOCKADDR_UN 0 there, so APR's socket layer is not used.
 */

#ifndef MODRB_WIRE_SOCK_H
#define MODRB_WIRE_SOCK_H

#include <stddef.h>

/* What a read or write ended as. */
enum {
    HOST_SOCK_OK = 0, /* all of it moved */
    /* The errors are negative so a read can never mistake one for a wire
     * frame type - every frame type is positive (wire.h). -1 is deliberately
     * skipped: conn_read_frame returns -1 for a malformed frame header, and a
     * socket error must stay distinguishable from that. */
    HOST_SOCK_CLOSED = -2,  /* the peer closed before any of it (read) */
    HOST_SOCK_PARTIAL = -3, /* some of it moved, then the peer closed (read) */
    HOST_SOCK_TIMEOUT = -4, /* the socket's send/receive timeout expired */
    HOST_SOCK_ERROR = -5    /* anything else; host_sock_err says what */
};

typedef struct {
    void *fd; /* SOCKET on Windows, int on POSIX (stored as a pointer) */
    int open; /* 1 while the handle is usable */
    int err;  /* the platform error of the last failure on this socket */
    int ms;   /* host_sock_timeout's limit, 0 for none (the Windows read) */
} host_sock_t;

/*
 * A listening socket at path: bind, then listen with this backlog. Its maker
 * keeps it for as long as the path is used and hands copies to modrb_host. A
 * path too long for the platform is refused; an ordinary file (or directory)
 * there is refused and left alone; a stale socket there is replaced (a live one
 * is refused, so two hosts never share a path). The socket is not inherited by
 * processes the app starts. Returns HOST_SOCK_OK, or HOST_SOCK_ERROR with
 * host_sock_err.
 */
int host_sock_listen(const char *path, int backlog, host_sock_t *out);

/*
 * A listening AF_UNIX socket made by another process. POSIX: the descriptor fd,
 * inherited; data and n aren't used. Windows: opened from the n bytes at data,
 * the WSAPROTOCOL_INFOW that WSADuplicateSocketW gave for this process; fd
 * isn't used. It is not inherited by processes the app starts. Returns NULL, or
 * the reason it is refused (a constant), and then leaves it as it is.
 */
const char *host_sock_adopt(int fd, const void *data, size_t n,
                            host_sock_t *out);

/* A socket connected to path. A path too long is refused. Not inherited. */
int host_sock_connect(const char *path, host_sock_t *out);

/* The next pending connection on a listening socket (the accept loop). EINTR
 * is retried; a set timeout shows up as HOST_SOCK_TIMEOUT. Not inherited. */
int host_sock_accept(host_sock_t *ls, host_sock_t *out);

/* Exactly want bytes into buf, or HOST_SOCK_CLOSED / _PARTIAL / _TIMEOUT /
 * _ERROR. EINTR is retried inside. */
int host_sock_read(host_sock_t *s, void *buf, size_t want, size_t *got);

/* All of want bytes out, or HOST_SOCK_CLOSED / _TIMEOUT / _ERROR. EINTR is
 * retried inside. POSIX sends with MSG_NOSIGNAL, so a gone peer never raises
 * SIGPIPE in this thread. */
int host_sock_write(host_sock_t *s, const void *buf, size_t want);

/* Wait up to ms for the socket to be readable (the accept loop's tick and the
 * FILE_RC wait). 1: readable, 0: timed out, negative: an error
 * (host_sock_err), a socket no longer usable included. */
int host_sock_wait_readable(host_sock_t *s, int ms);

/* Send/receive timeout in milliseconds, 0 to clear (the default). */
void host_sock_timeout(host_sock_t *s, int ms);

/*
 * httpd's end of a connection (app_conn.c), which never blocks. A socket made
 * with host_sock_connect_now is only for the calls here: each does at once what
 * it can. HOST_SOCK_TIMEOUT means "not now"; for the connect, that the backlog
 * is full (on Windows a full one is an error like a refusal).
 */
int host_sock_connect_now(const char *path, host_sock_t *out);
/* Up to n bytes. HOST_SOCK_OK: *moved of them, at least one. */
int host_sock_recv_now(host_sock_t *s, void *buf, size_t n, size_t *moved);
int host_sock_send_now(host_sock_t *s, const void *buf, size_t n,
                       size_t *moved);
/* Wait up to ms until one of them can do something, or a signal comes. */
void host_sock_poll(host_sock_t *s, int to_write, int ms);

void host_sock_close(host_sock_t *s);

/* The last error's text (a platform code with strerror, or on Windows the
 * Winsock code), written into buf. Thread-safe: the caller owns buf. */
const char *host_sock_err(const host_sock_t *s, char *buf, size_t n);

#endif /* MODRB_WIRE_SOCK_H */
