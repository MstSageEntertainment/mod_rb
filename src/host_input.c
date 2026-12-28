/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - what the app process is given on its stdin before it starts
 * (per-vhost apps F6): the HELLO token and the variables that must stay out
 * of the environment block it is started with, RubyPassEnv's. Other processes
 * of the same user can read that block, and the command line.
 *
 *   6 bytes   "modrbs"
 *   2 bytes   version, 2
 *   4 bytes   length of the rest, at most HOST_INPUT_MAX
 *   32 bytes  the token
 *   4 bytes   length of the listener's data, and the data: on Windows the
 *             WSAPROTOCOL_INFOW of WSADuplicateSocketW, on POSIX nothing
 *   4 bytes   number of variables, then for each of them
 *   4 bytes   length of the name, and the name
 *   4 bytes   length of the value, and the value
 *
 * Numbers are big-endian, as on the wire. A value may hold any byte but NUL
 * (on Windows it must be UTF-8). Every length is checked against what is there
 * before it is used. A reason for refusing the input never holds a name or a
 * value: all of them are constants. Plain C; no Ruby headers, no httpd.
 */

#include "host.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#define HOST_INPUT_VERSION 2
#define HOST_INPUT_HEAD 12             /* the magic, version and length */
#define HOST_INPUT_MAX (1024u * 1024u) /* what may follow it */
#define HOST_INPUT_MIN (MODRB_WIRE_TOKEN + 4 + 4) /* nothing but the token */

static const unsigned char host_input_magic[6] = {'m', 'o', 'd', 'r', 'b', 's'};

/* What is left to decode. */
typedef struct {
    const unsigned char *p;
    size_t left;
} host_input_t;

long host_fd_read(int fd, void *buf, size_t n) {
#ifndef _WIN32
    ssize_t r;
    do {
        r = read(fd, buf, n);
    } while (r < 0 && errno == EINTR);
    return (long)r;
#else
    return _read(fd, (char *)buf, (int)n);
#endif
}

/* Read exactly n bytes; returns NULL, or why not. */
static const char *host_input_full(int fd, unsigned char *buf, size_t n) {
    while (n > 0) {
        long r = host_fd_read(fd, buf, n);

        if (r < 0) {
            return "it cannot be read";
        }
        if (r == 0) {
            return "it ends early";
        }
        buf += r;
        n -= (size_t)r;
    }

    return NULL;
}

/* Overwrite memory that held a value before it is freed. volatile: a plain
 * memset just before free may be left out. */
static void host_input_wipe(void *p, size_t n) {
    volatile unsigned char *c = p;

    while (n-- > 0) {
        *c++ = 0;
    }
}

static uint32_t host_input_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* The next number, or -1 if there are not 4 bytes left. */
static int host_input_num(host_input_t *in, uint32_t *v) {
    if (in->left < 4) {
        return -1;
    }

    *v = host_input_be32(in->p);
    in->p += 4;
    in->left -= 4;

    return 0;
}

/* The next string: a length that fits what is left, not empty, no NUL. */
static int host_input_str(host_input_t *in, modrb_wire_str_t *s) {
    uint32_t n;

    if (host_input_num(in, &n) != 0 || n == 0 || n > in->left ||
        memchr(in->p, 0, n) != NULL) {
        return -1;
    }

    s->p = in->p;
    s->n = n;
    in->p += n;
    in->left -= n;

    return 0;
}

/*
 * Set one variable; returns NULL, or why not. On Windows through the CRT's
 * _wputenv_s, as the module does (mod_rb.c modrb_env_set): it updates the
 * CRT's copy and the Win32 block, which Ruby reads. A name or value of
 * _MAX_ENV characters or more would end the process there (ucrt putenv.cpp),
 * so the length is checked first.
 */
static const char *host_input_set(modrb_wire_str_t name,
                                  modrb_wire_str_t value) {
    const char *why = NULL;
#ifdef _WIN32
    /* UTF-16 never has more units than UTF-8 has bytes. */
    size_t size = ((size_t)name.n + value.n + 2) * sizeof(wchar_t);
    wchar_t *wname = malloc(size);
    wchar_t *wvalue;
    int nlen, vlen;

    if (wname == NULL) {
        return "no memory";
    }

    wvalue = wname + name.n + 1;
    nlen =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)name.p,
                            (int)name.n, wname, (int)name.n);
    vlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                               (const char *)value.p, (int)value.n, wvalue,
                               (int)value.n);

    if (nlen <= 0 || vlen <= 0) {
        why = "a variable is not valid UTF-8";
    } else if (nlen >= _MAX_ENV || vlen >= _MAX_ENV) {
        why = "a variable is longer than Windows allows";
    } else {
        wname[nlen] = 0;
        wvalue[vlen] = 0;
        if (_wputenv_s(wname, wvalue) != 0) {
            why = "a variable cannot be set";
        }
    }

    host_input_wipe(wname, size);
    free(wname);
#else
    size_t size = (size_t)name.n + value.n + 2;
    char *cname = malloc(size);
    char *cvalue;

    if (cname == NULL) {
        return "no memory";
    }

    cvalue = cname + name.n + 1;
    memcpy(cname, name.p, name.n);
    cname[name.n] = 0;
    memcpy(cvalue, value.p, value.n);
    cvalue[value.n] = 0;

    if (setenv(cname, cvalue, 1) != 0) {
        why = "a variable cannot be set";
    }

    host_input_wipe(cname, size);
    free(cname);
#endif

    return why;
}

/* Everything after the header: the token, the listener's data, then the
 * variables, each set as it comes. After a failure the process exits, so none
 * is taken back. */
static const char *host_input_apply(host_input_t *in,
                                    host_listener_t *listener) {
    static const char malformed[] = "it is malformed";
    modrb_wire_str_t name, value;
    uint32_t count, n;

    memcpy(modrb_host_token, in->p, MODRB_WIRE_TOKEN);
    in->p += MODRB_WIRE_TOKEN;
    in->left -= MODRB_WIRE_TOKEN;

    if (host_input_num(in, &n) != 0 || n > in->left ||
        n > sizeof(listener->p)) {
        return malformed;
    }
#ifndef _WIN32
    if (n != 0) {
        return malformed;
    }
#endif
    memcpy(listener->p, in->p, n);
    listener->n = n;
    in->p += n;
    in->left -= n;

    if (host_input_num(in, &count) != 0) {
        return malformed;
    }

    while (count > 0) {
        const char *why;

        if (host_input_str(in, &name) != 0 || host_input_str(in, &value) != 0 ||
            memchr(name.p, '=', name.n) != NULL) {
            return malformed;
        }

        why = host_input_set(name, value);
        if (why != NULL) {
            return why;
        }
        count--;
    }

    return in->left == 0 ? NULL : malformed;
}

const char *host_input_read(int fd, host_listener_t *listener) {
    unsigned char head[HOST_INPUT_HEAD];
    unsigned char *buf;
    host_input_t in;
    const char *why = host_input_full(fd, head, sizeof(head));
    uint32_t len;

    if (why != NULL) {
        return why;
    }
    if (memcmp(head, host_input_magic, sizeof(host_input_magic)) != 0) {
        return "it is not startup input";
    }
    if (((head[6] << 8) | head[7]) != HOST_INPUT_VERSION) {
        return "it has another version";
    }

    len = host_input_be32(head + 8);
    if (len > HOST_INPUT_MAX) {
        return "it is too large";
    }
    if (len < HOST_INPUT_MIN) {
        return "it is malformed";
    }

    buf = malloc(len);
    if (buf == NULL) {
        return "no memory";
    }

    why = host_input_full(fd, buf, len);
    if (why == NULL) {
        in.p = buf;
        in.left = len;
        why = host_input_apply(&in, listener);
    }

    host_input_wipe(buf, len);
    free(buf);

    return why;
}
