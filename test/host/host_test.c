/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * The httpd side of the modrb_host tests (per-vhost apps, finding 4b): it
 * speaks the wire protocol (wire.c) over an AF_UNIX socket (wire_sock.c) -
 * HELLO, REQUEST, the body, FILE_OPEN/FILE_RC - reads the response frames and
 * checks one scenario per run. Plain C; it prints one PASS/FAIL line and
 * exits 0 or 1. The Ruby driver (rows.rb) starts the host, runs this against
 * it and checks the host's own state.
 *
 *   modrb_host_test SOCKET TOKEN_HEX SCENARIO
 *
 * SCENARIO: get | echo | large | slowclient | midupload | oversized | logspam
 *           | sendfile | raise | disconnect | repeat | topath
 *           | sendfile-noroot | stream-errors | stderr-spam | timeout
 *           | out-of-order | truncated-frame | stop-inflight | stop-noread
 *           | connect-close | silent-body | budget-exhausted | nul-request
 *           | logescape | held | idle-gap | idle-steps | spool | flush-first
 *           | raise-late | rack-errors | abort | kill | kill-late | load
 *           | spool-fail | close-seen | poll-error | file-open-gone
 *           | frame-body | frame-request | frame-head | frame-file
 *           | raw-first | raw-after-hello | connect | working
 *
 * Three more need no host:
 *
 *   modrb_host_test - - version        prints this build's version and revision
 *   modrb_host_test PATH BACKLOG listener                          (Windows)
 *     makes the listener, prints LISTENING and keeps it until stdin ends. For
 *     each line "KIND PID" it prints, in hex, the data from which the process
 *     PID can open its own copy of a socket: listener, or one that must be
 *     refused: bound (not listening) or tcp.
 *   modrb_host_test PATH BACKLOG exec PROGRAM ARGS...              (POSIX)
 *     makes the listener, puts it at fd 3 and becomes PROGRAM.
 *
 * Environment: MODRB_HOST_TIMEOUT_MS raises the per-read/write limit (the
 * memory-tool runs are slow); MODRB_HOST_SLOW_PAUSE sets the slow-client
 * stall in seconds (default 75; the Linux run uses 150). MODRB_HOST_REQ_TIMEOUT
 * and MODRB_HOST_IDLE_TIMEOUT (seconds) and MODRB_HOST_HELD_MS go into the
 * REQUEST, as does MODRB_HOST_INPUT_MEMORY (bytes, default 112 KiB).
 * working asks for the route MODRB_HOST_PATH and prints when WORKING and the
 * answer came. The load scenario reads MODRB_HOST_LOAD_SECS and
 * MODRB_HOST_SEED. file-open-gone reads MODRB_HOST_FILE_PATH, the route to ask
 * for, and get MODRB_HOST_PATH (default /get; the answer must be "hi" too).
 * spool-fail and budget-exhausted read MODRB_HOST_WANT_LOG, the text their LOG
 * line must hold, and MODRB_HOST_WANT_LEVEL, its level (default 3, err).
 * The frame-* scenarios make one frame of exactly MODRB_HOST_FRAME bytes, its
 * header included; with MODRB_HOST_WANT_LOG they expect it to fail. raw-first
 * and raw-after-hello send only a header, of the type MODRB_HOST_FRAME_TYPE,
 * that claims MODRB_HOST_FRAME payload bytes.
 */

#include "host.h" /* modrb_core.h's constants, wire.h, wire_sock.h */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h> /* WSADuplicateSocketW */
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>  /* Sleep, for the slow-client stall */
#include <shellapi.h> /* CommandLineToArgvW */
#define HOST_SLEEP_SEC(s) Sleep((DWORD)((s) * 1000))
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
static long long now_ms(void) { return (long long)GetTickCount64(); }
#else
#include <fcntl.h>
#include <time.h>   /* clock_gettime, nanosleep */
#include <unistd.h> /* sleep, for the slow-client stall */
#define HOST_SLEEP_SEC(s) sleep((unsigned)(s))
static void sleep_ms(int ms) {
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}
static long long now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
#endif

/* REQUEST's input_memory. */
static uint64_t s_input_memory = 112 * 1024;

static int fails;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                      \
    } while (0)

/* The frame buffer, off the stack: MODRB_WIRE_FRAME is about 1 MiB, which
 * would overflow a Windows thread's default 1 MiB stack. The client is
 * single-threaded, and a FILE_OPEN answer finishes with the buffer before the
 * next frame is read into it, so one buffer serves every frame. */
static unsigned char s_frame_buf[MODRB_WIRE_FRAME];

/* The connection and what we have seen of the response. */
typedef struct {
    host_sock_t sock;
    unsigned char *body;
    size_t body_len, body_cap;
    int body_all_L;
    int got_head, got_end, got_fail, got_file_open;
    uint32_t status, fail_status;
    int whole, end_how, file_origin, nheaders;
    char file_path[1024];
    int sent_file_rc;
    int log_count;
    int saw_drop;  /* a WARNING LOG line: the dropped-lines report */
    int saw_debug; /* a DEBUG LOG line (the level is checked at call time) */
    int saw_err;   /* an ERR LOG line */
    uint32_t req_timeout;       /* REQUEST's RubyTimeout, set per scenario */
    uint32_t idle_timeout;      /* REQUEST's RubyIdleTimeout */
    uint64_t held_us;           /* REQUEST's held_us */
    long long head_at, body_at; /* when HEAD and the first body bytes came */
    int saw_line, saw_long;     /* rack-errors: each expected line, intact */
    const char *want_log;       /* the text the LOG line must hold, or NULL */
    int want_level;             /* and its level */
    int saw_want;               /* that line came, before any answer */
    uint32_t want_status;       /* the apr_status it carried */
    int quiet;                  /* load: do not print the LOG lines */
    int leave_at_file_open;     /* file-open-gone: close instead of answering */
    int working;                /* WORKING frames */
    long long working_at;       /* when the last one came */
    int first_type;
    long pause_after_head; /* seconds to stall after the head, 0 = none */
    size_t request_size;   /* fill REQUEST's query up to this frame size */
    size_t head_size;      /* HEAD's frame size, header included */
    size_t file_open_size; /* FILE_OPEN's */
} conn_t;

/* The LOG line the driver asks for (MODRB_HOST_WANT_LOG and _LEVEL), if any. */
static void want_log(conn_t *c) {
    const char *level = getenv("MODRB_HOST_WANT_LEVEL");

    c->want_log = getenv("MODRB_HOST_WANT_LOG");
    c->want_level = level != NULL ? atoi(level) : MODRB_LOG_ERR;
}

static int send_frame(conn_t *c, int type, const void *payload, size_t len) {
    unsigned char hdr[MODRB_WIRE_HEADER];

    modrb_wire_header_put(hdr, type, (uint32_t)len);
    if (host_sock_write(&c->sock, hdr, MODRB_WIRE_HEADER) != HOST_SOCK_OK) {
        return -1;
    }
    if (len > 0 && host_sock_write(&c->sock, payload, len) != HOST_SOCK_OK) {
        return -1;
    }
    return 0;
}

static void body_add(conn_t *c, const unsigned char *p, size_t n) {
    size_t i;

    if (c->body_len + n > c->body_cap) {
        c->body_cap = (c->body_len + n) * 2 + 1024;
        c->body = realloc(c->body, c->body_cap);
    }
    memcpy(c->body + c->body_len, p, n);
    c->body_len += n;
    for (i = 0; i < n; i++) {
        if (p[i] != 'L') {
            c->body_all_L = 0;
        }
    }
}

/* The line /rack-errors writes (test/host/app.rb), and its long one's size. */
static const char rack_errors_line[] =
    "tab\t\"quoted\" back\\slash 100% %s %n caf\xc3\xa9";
#define RACK_ERRORS_LONG 8000

static void check_rack_errors(conn_t *c, const modrb_wire_log_t *lg) {
    size_t i;

    if (lg->level != MODRB_LOG_ERR) {
        return;
    }
    if (lg->text.n == sizeof(rack_errors_line) - 1 &&
        memcmp(lg->text.p, rack_errors_line, lg->text.n) == 0) {
        c->saw_line++;
    }
    if (lg->text.n == RACK_ERRORS_LONG) {
        for (i = 0; i < lg->text.n && lg->text.p[i] == 'R'; i++) {
        }
        c->saw_long += i == lg->text.n;
    }
}

/* Read one frame's payload into buf (caller's, MODRB_WIRE_FRAME). Returns the
 * type, or a negative on a read error / closed peer. */
static int read_frame(conn_t *c, unsigned char *buf, int *type,
                      const unsigned char **payload, uint32_t *len) {
    size_t got;
    int rc = host_sock_read(&c->sock, buf, MODRB_WIRE_HEADER, &got);

    if (rc != HOST_SOCK_OK || got != MODRB_WIRE_HEADER) {
        return -1;
    }
    if (modrb_wire_header_get(buf, type, len) != MODRB_WIRE_OK) {
        return -1;
    }
    if (*len > 0) {
        rc = host_sock_read(&c->sock, buf + MODRB_WIRE_HEADER, *len, &got);
        if (rc != HOST_SOCK_OK || got != *len) {
            return -1;
        }
    }
    *payload = buf + MODRB_WIRE_HEADER;
    return *type;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int send_hello(conn_t *c, const char *token_hex) {
    unsigned char token[MODRB_WIRE_TOKEN];
    unsigned char *buf = s_frame_buf;
    modrb_wire_buf_t b;
    size_t i;

    for (i = 0; i < MODRB_WIRE_TOKEN; i++) {
        int hi = hex_val(token_hex[i * 2]), lo = hex_val(token_hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        token[i] = (unsigned char)((hi << 4) | lo);
    }
    modrb_wire_buf_init(&b, buf, MODRB_WIRE_FRAME);
    modrb_wire_hello_enc(&b, token);
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK) {
        return -1;
    }
    return host_sock_write(&c->sock, b.p, b.len) == HOST_SOCK_OK ? 0 : -1;
}

static modrb_wire_str_t sv(const char *s) {
    modrb_wire_str_t v;

    v.p = (const unsigned char *)s;
    v.n = (uint32_t)strlen(s);
    return v;
}

/* Send REQUEST for the scenario: method, path, declared body length and the
 * sendfile-roots flag. A zero body is ended here; a non-zero body's BODY_IN
 * and BODY_END belong to the caller. */
static int send_request(conn_t *c, const char *method, const char *path,
                        uint64_t body_len, int roots) {
    unsigned char *buf = s_frame_buf;
    modrb_wire_buf_t b;
    modrb_wire_request_t rq;
    char what[128];

    snprintf(what, sizeof(what), "%s %s", method, path);
    memset(&rq, 0, sizeof(rq));
    rq.timeout = c->req_timeout;
    rq.idle_timeout = c->idle_timeout;
    rq.has_sendfile_roots = (uint8_t)roots;
    rq.body_len = body_len;
    rq.held_us = c->held_us;
    rq.input_memory = s_input_memory;
    rq.what = sv(what);
    rq.method = sv(method);
    rq.script_name = sv("");
    rq.path_info = sv(path);
    rq.query = sv("");
    rq.server_name = sv("localhost");
    rq.server_port = sv("80");
    rq.protocol = sv("HTTP/1.1");
    rq.remote_addr = sv("127.0.0.1");
    rq.url_scheme = sv("http");
    rq.nvars = 0;

    modrb_wire_buf_init(&b, buf, MODRB_WIRE_FRAME);
    modrb_wire_request_begin(&b, &rq);
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK) {
        return -1;
    }
    if (c->request_size > b.len) {
        static unsigned char query[MODRB_WIRE_FRAME];

        memset(query, 'q', sizeof(query));
        rq.query.p = query;
        rq.query.n = (uint32_t)(c->request_size - b.len);
        modrb_wire_buf_init(&b, buf, MODRB_WIRE_FRAME);
        modrb_wire_request_begin(&b, &rq);
        if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK ||
            b.len != c->request_size) {
            return -1;
        }
    }
    if (host_sock_write(&c->sock, b.p, b.len) != HOST_SOCK_OK) {
        return -1;
    }
    if (body_len == 0) {
        return send_frame(c, MODRB_WIRE_BODY_END, NULL, 0);
    }
    return 0;
}

/* Answer a FILE_OPEN: open the path, send FILE_RC(opened, len) or
 * FILE_RC(not found). */
static void answer_file_open(conn_t *c, const char *path) {
    unsigned char *buf = s_frame_buf;
    modrb_wire_buf_t b;
    modrb_wire_file_rc_t frc;
    FILE *f = fopen(path, "rb");
    long len = 0;

    if (f != NULL) {
        fseek(f, 0, SEEK_END);
        len = ftell(f);
        fclose(f);
    }
    memset(&frc, 0, sizeof(frc));
    frc.rc = len > 0 ? MODRB_WIRE_FILE_OPENED : (uint32_t)MODRB_FILE_NOT_FOUND;
    frc.status = 0;
    frc.len = len > 0 ? (uint64_t)len : 0;

    modrb_wire_buf_init(&b, buf, MODRB_WIRE_FRAME);
    modrb_wire_file_rc_enc(&b, &frc);
    if (modrb_wire_frame_end(&b) == MODRB_WIRE_OK) {
        c->sent_file_rc =
            host_sock_write(&c->sock, b.p, b.len) == HOST_SOCK_OK ? 1 : 0;
    }
}

/* Read and handle frames until END, FAIL, or the read ends. Returns 0 on a
 * clean END/FAIL, -1 on a read error. */
static int read_response(conn_t *c) {
    unsigned char *buf = s_frame_buf;

    for (;;) {
        int type;
        const unsigned char *payload;
        uint32_t len;

        type = read_frame(c, buf, &type, &payload, &len);
        if (type < 0) {
            return -1;
        }
        if (c->first_type == 0) {
            c->first_type = type;
        }

        switch (type) {
        case MODRB_WIRE_HEAD: {
            modrb_wire_head_t h;
            modrb_wire_pairs_t it;
            modrb_wire_str_t name, value;

            if (modrb_wire_head_dec(payload, len, &h) != MODRB_WIRE_OK) {
                printf("  bad HEAD\n");
                return -1;
            }
            c->got_head = 1;
            c->head_size = MODRB_WIRE_HEADER + len;
            c->head_at = now_ms();
            c->status = h.status;
            c->whole = h.whole;
            it = h.headers;
            while (modrb_wire_pair_next(&it, &name, &value)) {
                c->nheaders++;
            }
            /* Stall here, once, so the host's body writes face a peer that is
             * not reading; they must block, not time out. */
            if (c->pause_after_head > 0) {
                HOST_SLEEP_SEC(c->pause_after_head);
                c->pause_after_head = 0;
            }
            break;
        }
        case MODRB_WIRE_BODY_OUT:
            if (c->body_len == 0) {
                c->body_at = now_ms();
            }
            body_add(c, payload, len);
            break;
        case MODRB_WIRE_END: {
            int how;
            if (modrb_wire_end_dec(payload, len, &how) != MODRB_WIRE_OK) {
                return -1;
            }
            c->got_end = 1;
            c->end_how = how;
            return 0;
        }
        case MODRB_WIRE_FAIL: {
            uint32_t status;
            if (modrb_wire_fail_dec(payload, len, &status) != MODRB_WIRE_OK) {
                return -1;
            }
            c->got_fail = 1;
            c->fail_status = status;
            return 0;
        }
        case MODRB_WIRE_LOG: {
            modrb_wire_log_t lg;
            if (modrb_wire_log_dec(payload, len, &lg) == MODRB_WIRE_OK) {
                int tn = (int)lg.text.n;
                c->log_count++;
                /* The dropped-lines report is the only WARNING the host sends
                 * for a request. */
                if (lg.level == MODRB_LOG_WARNING) {
                    c->saw_drop = 1;
                }
                if (lg.level == MODRB_LOG_DEBUG) {
                    c->saw_debug = 1;
                }
                if (lg.level == MODRB_LOG_ERR) {
                    c->saw_err = 1;
                }
                if (tn > 100) {
                    tn =
                        100; /* the logspam lines are ~8 KB; keep it readable */
                }
                check_rack_errors(c, &lg);
                if (c->want_log != NULL && (int)lg.level == c->want_level) {
                    char text[1024];

                    snprintf(text, sizeof(text), "%.*s", (int)lg.text.n,
                             (const char *)lg.text.p);
                    if (strstr(text, c->want_log) != NULL) {
                        c->saw_want++;
                        c->want_status = lg.status;
                    }
                }
                if (!c->quiet) {
                    printf("  LOG[%u]: %.*s\n", lg.level, tn, lg.text.p);
                }
            }
            break;
        }
        case MODRB_WIRE_FILE_OPEN: {
            modrb_wire_file_open_t fo;
            if (modrb_wire_file_open_dec(payload, len, &fo) == MODRB_WIRE_OK) {
                c->got_file_open = 1;
                c->file_open_size = MODRB_WIRE_HEADER + len;
                c->file_origin = fo.origin;
                if (fo.path.n < sizeof(c->file_path)) {
                    memcpy(c->file_path, fo.path.p, fo.path.n);
                    c->file_path[fo.path.n] = 0;
                }
                if (c->leave_at_file_open) {
                    host_sock_close(&c->sock);
                    return -1;
                }
                answer_file_open(c, c->file_path);
            }
            break;
        }
        case MODRB_WIRE_WORKING:
            if (len != 0 || c->got_head || c->working > 0) {
                printf("  WORKING where none may come\n");
                return -1;
            }
            c->working++;
            c->working_at = now_ms();
            break;
        default:
            printf("  unexpected frame type %d\n", type);
            return -1;
        }
    }
}

/* A byte pattern that differs at every offset a chunk could be moved by. */
static void fill_pattern(unsigned char *p, size_t n, uint64_t seed) {
    uint64_t x = seed * 2654435769u + 1;
    size_t i;

    for (i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        p[i] = (unsigned char)x;
    }
}

/* Send n body bytes as BODY_IN frames of at most piece bytes. */
static int send_body(conn_t *c, const unsigned char *p, size_t n,
                     size_t piece) {
    while (n > 0) {
        size_t k = n < piece ? n : piece;

        if (send_frame(c, MODRB_WIRE_BODY_IN, p, k) != 0) {
            return -1;
        }
        p += k;
        n -= k;
    }
    return 0;
}

/* A number from the environment, 0 if it isn't set. */
static uint32_t env_u32(const char *name) {
    const char *v = getenv(name);

    return v != NULL ? (uint32_t)strtoul(v, NULL, 10) : 0;
}

/* Send a frame header alone; the host must close at once, without waiting for
 * the payload it claims. */
static int raw_header_refused(conn_t *c) {
    unsigned char hdr[MODRB_WIRE_HEADER];
    unsigned char byte;
    size_t got;
    long long t0 = now_ms();
    int rc;

    modrb_wire_header_put(hdr, (int)env_u32("MODRB_HOST_FRAME_TYPE"),
                          env_u32("MODRB_HOST_FRAME"));
    host_sock_timeout(&c->sock, 5000);
    if (host_sock_write(&c->sock, hdr, sizeof(hdr)) != HOST_SOCK_OK) {
        return 0;
    }
    rc = host_sock_read(&c->sock, &byte, 1, &got);
    printf("  the read ended %d after %lld ms\n", rc, now_ms() - t0);
    return rc == HOST_SOCK_CLOSED;
}

/*
 * One frame of exactly size bytes: into the host (a body frame, a REQUEST) or
 * out of it (a HEAD, a FILE_OPEN). Returns whether it went as it should: the
 * right answer, or with want_log set, that LOG line and FAIL 500. A REQUEST
 * that fails can't be answered: the host only closes.
 */
static int one_frame(conn_t *c, const char *kind, size_t size) {
    static unsigned char data[MODRB_WIRE_FRAME];
    size_t n = size - MODRB_WIRE_HEADER;
    char path[64];
    int fail;

    want_log(c);
    fail = c->want_log != NULL;

    if (!strcmp(kind, "body")) {
        fill_pattern(data, n, size);
        if (send_request(c, "POST", "/echo", n, 0) != 0 ||
            send_frame(c, MODRB_WIRE_BODY_IN, data, n) != 0 ||
            send_frame(c, MODRB_WIRE_BODY_END, NULL, 0) != 0 ||
            read_response(c) != 0) {
            return 0;
        }
        if (!fail) {
            return c->got_head && c->status == 200 && c->body_len == n &&
                   memcmp(c->body, data, n) == 0 && c->got_end &&
                   c->end_how == MODRB_WIRE_END_DONE;
        }
    } else if (!strcmp(kind, "request")) {
        int sent;

        c->request_size = size;
        sent = send_request(c, "GET", "/get", 0, 0);
        if (fail) {
            return read_response(c) != 0 && c->first_type == 0;
        }
        return sent == 0 && read_response(c) == 0 && c->got_head &&
               c->status == 200 && c->body_len == 2 && c->got_end;
    } else if (!strcmp(kind, "head")) {
        /* The rest of the frame: status, whole, count and the header's name
         * "x-fill", each string behind its length. */
        snprintf(path, sizeof(path), "/head/%u", (unsigned)(n - 23));
        if (send_request(c, "GET", path, 0, 0) != 0 || read_response(c) != 0) {
            return 0;
        }
        if (!fail) {
            return c->got_head && c->status == 200 && c->head_size == size &&
                   c->nheaders == 1 && c->got_end;
        }
    } else {
        /* The rest: the origin and the path's length. */
        snprintf(path, sizeof(path), "/file/%u", (unsigned)(n - 5));
        if (send_request(c, "GET", path, 0, 1) != 0 || read_response(c) != 0) {
            return 0;
        }
        if (!fail) {
            return c->got_file_open && c->file_open_size == size &&
                   c->sent_file_rc && c->got_fail && c->fail_status == 404;
        }
    }

    return c->saw_want == 1 && c->got_fail && !c->got_head &&
           !c->got_file_open &&
           c->fail_status == MODRB_HTTP_INTERNAL_SERVER_ERROR;
}

/* --- the load client ----------------------------------------------------- */

static uint64_t load_rng;

static uint32_t load_rand(uint32_t n) {
    load_rng ^= load_rng << 13;
    load_rng ^= load_rng >> 7;
    load_rng ^= load_rng << 17;
    return (uint32_t)((load_rng >> 16) % n);
}

/* Forget the last response; the body buffer is kept. */
static void load_reset(conn_t *c) {
    unsigned char *body = c->body;
    size_t cap = c->body_cap;

    memset(c, 0, sizeof(*c));
    c->body = body;
    c->body_cap = cap;
    c->body_all_L = 1;
    c->req_timeout = 30;
    c->idle_timeout = 30;
    c->quiet = 1;
}

/* After END or FAIL the host closes: nothing else may arrive. */
static int load_closed(conn_t *c) {
    unsigned char byte;
    size_t got;

    return host_sock_read(&c->sock, &byte, 1, &got) == HOST_SOCK_CLOSED;
}

/* One request dropped on purpose, at one of six points. */
static void load_drop(conn_t *c, const char *token, unsigned char *data) {
    unsigned char hdr[MODRB_WIRE_HEADER];
    const unsigned char *payload;
    uint32_t len;
    int type, frames;

    switch (load_rand(6)) {
    case 0: /* before HELLO */
        return;
    case 1: /* after HELLO */
        send_hello(c, token);
        return;
    case 2: /* inside the REQUEST frame */
        if (send_hello(c, token) == 0) {
            modrb_wire_header_put(hdr, MODRB_WIRE_REQUEST, 1000);
            host_sock_write(&c->sock, hdr, sizeof(hdr));
        }
        return;
    case 3: /* inside the body */
        if (send_hello(c, token) == 0 &&
            send_request(c, "POST", "/echo", 256 * 1024, 0) == 0) {
            send_body(c, data, 1 + load_rand(200 * 1024), 32 * 1024);
        }
        return;
    case 4: /* the request sent, nothing read */
        if (send_hello(c, token) == 0) {
            send_request(c, "GET", load_rand(2) ? "/large" : "/get", 0, 0);
        }
        return;
    default: /* after the head and some of the body */
        if (send_hello(c, token) == 0 &&
            send_request(c, "GET", "/large", 0, 0) == 0) {
            for (frames = 1 + (int)load_rand(4); frames > 0; frames--) {
                if (read_frame(c, s_frame_buf, &type, &payload, &len) < 0) {
                    break;
                }
            }
        }
    }
}

/*
 * The load test's client: requests one after another until the time is up, a
 * random mix (MODRB_HOST_SEED) of small, large, upload and file requests, and
 * some dropped on purpose. Every request that was not dropped must get exactly
 * one complete answer: the whole right response, or FAIL 503; then the
 * connection closes. A connect refused because the backlog is full (Windows;
 * Linux waits) never reached the host: it is tried again, and counted.
 */
static int run_load(conn_t *c, const char *path, const char *token) {
    enum { UPLOAD_MAX = 400 * 1024 };
    static const char *const kinds[] = {"get", "large", "upload", "file",
                                        "topath"};
    static unsigned char data[UPLOAD_MAX];
    const char *se = getenv("MODRB_HOST_LOAD_SECS");
    const char *re = getenv("MODRB_HOST_SEED");
    const char *te = getenv("MODRB_HOST_TIMEOUT_MS");
    long long end = now_ms() + (long long)(se ? atoi(se) : 10) * 1000;
    unsigned long total = 0, ok = 0, c503 = 0, dropped = 0, bad = 0, again = 0;
    unsigned long by[5] = {0};

    load_rng = (re ? strtoull(re, NULL, 10) : 1) * 0x9E3779B97F4A7C15u + 1;
    fill_pattern(data, sizeof(data), load_rng);

    while (now_ms() < end && bad < 5) {
        uint32_t dice = load_rand(100);
        int kind = dice < 40   ? 0
                   : dice < 55 ? 1
                   : dice < 72 ? 2
                   : dice < 80 ? 3
                   : dice < 85 ? 4
                               : -1;
        size_t n = 0;
        int sent, answered, good, tries = 0;

        load_reset(c);
        while (host_sock_connect(path, &c->sock) != HOST_SOCK_OK &&
               ++tries < 2000) {
            again++;
            sleep_ms(5);
        }
        if (!c->sock.open) {
            printf("  BAD connect: no connection after %d tries (error %d)\n",
                   tries, c->sock.err);
            bad++;
            break;
        }
        host_sock_timeout(&c->sock, te ? atoi(te) : 60000);

        if (kind < 0) {
            load_drop(c, token, data);
            host_sock_close(&c->sock);
            dropped++;
            continue;
        }

        total++;
        by[kind]++;
        sent = send_hello(c, token);
        if (sent == 0 && kind == 2) {
            n = 1 + load_rand(UPLOAD_MAX);
            sent = send_request(c, "POST", "/echo", n, 0);
            if (sent == 0) {
                sent = send_body(c, data, n, 1 + load_rand(64 * 1024));
            }
            if (sent == 0) {
                sent = send_frame(c, MODRB_WIRE_BODY_END, NULL, 0);
            }
        } else if (sent == 0) {
            sent = send_request(c, "GET",
                                kind == 0   ? "/get"
                                : kind == 1 ? "/large"
                                : kind == 3 ? "/sendfile"
                                            : "/topath",
                                0, kind >= 3);
        }

        answered = read_response(c) == 0;
        good = answered && c->got_head && !c->got_fail && c->status == 200 &&
               c->got_end;
        if (kind == 3) {
            good = good && c->end_how == MODRB_WIRE_END_FILE &&
                   c->body_len == 0 && c->sent_file_rc;
        } else {
            good = good && c->end_how == MODRB_WIRE_END_DONE;
        }
        if (kind == 0) {
            good = good && c->body_len == 2 && memcmp(c->body, "hi", 2) == 0;
        } else if (kind == 1) {
            good = good && c->body_len == 5 * 64 * 1024 && c->body_all_L;
        } else if (kind == 2) {
            good = good && c->body_len == n && memcmp(c->body, data, n) == 0;
        } else if (kind == 4) {
            good = good && c->body_len == 11 &&
                   memcmp(c->body, "topath-body", 11) == 0;
        }
        if (!load_closed(c)) {
            printf("  BAD: something came after the answer\n");
            answered = good = 0;
        }
        if (good) {
            ok++;
        } else if (answered && c->got_fail && !c->got_head &&
                   c->fail_status == MODRB_HTTP_SERVICE_UNAVAILABLE) {
            c503++;
        } else {
            printf("  BAD %s: sent=%d answered=%d head=%d status=%u body=%zu "
                   "of %zu end=%d how=%d fail=%u error=%d\n",
                   kinds[kind], sent, answered, c->got_head, c->status,
                   c->body_len, n, c->got_end, c->end_how, c->fail_status,
                   c->sock.err);
            bad++;
        }
        host_sock_close(&c->sock);
    }

    printf(
        "LOAD total=%lu ok=%lu 503=%lu bad=%lu dropped=%lu again=%lu get=%lu "
        "large=%lu upload=%lu file=%lu topath=%lu\n",
        total, ok, c503, bad, dropped, again, by[0], by[1], by[2], by[3],
        by[4]);
    return bad == 0 && total > 0 ? 0 : 1;
}

#ifdef _WIN32
/* Bind a new socket; tcp: to a free port of 127.0.0.1, and listen. */
static SOCKET other_socket(const char *path, int tcp) {
    SOCKET s = socket(tcp ? AF_INET : AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un un;
    struct sockaddr_in in;

    if (tcp) {
        memset(&in, 0, sizeof(in));
        in.sin_family = AF_INET;
        in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return bind(s, (struct sockaddr *)&in, sizeof(in)) == 0 &&
                       listen(s, 1) == 0
                   ? s
                   : INVALID_SOCKET;
    }
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s.bound", path);
    return bind(s, (struct sockaddr *)&un, sizeof(un)) == 0 ? s
                                                            : INVALID_SOCKET;
}

static int run_listener(const char *path, int backlog) {
    host_sock_t ls;
    char line[64];

    if (host_sock_listen(path, backlog, &ls) != HOST_SOCK_OK) {
        printf("FAIL listener: %s\n", host_sock_err(&ls, line, sizeof(line)));
        return 1;
    }
    printf("LISTENING\n");
    fflush(stdout);

    while (fgets(line, sizeof(line), stdin) != NULL) {
        SOCKET s = (SOCKET)(intptr_t)ls.fd;
        const char *pid = strchr(line, ' ');
        WSAPROTOCOL_INFOW info;
        size_t i;

        if (!strncmp(line, "bound ", 6) || !strncmp(line, "tcp ", 4)) {
            s = other_socket(path, line[0] == 't');
        }
        if (pid == NULL ||
            WSADuplicateSocketW(s, strtoul(pid, NULL, 10), &info) != 0) {
            printf("FAIL duplicate %d\n", WSAGetLastError());
            return 1;
        }
        for (i = 0; i < sizeof(info); i++) {
            printf("%02x", ((unsigned char *)&info)[i]);
        }
        printf("\n");
        fflush(stdout);
    }

    host_sock_close(&ls);
    return 0;
}
#else
static int run_exec(const char *path, int backlog, char **program) {
    host_sock_t ls;
    int fd;

    if (host_sock_listen(path, backlog, &ls) != HOST_SOCK_OK) {
        return 1;
    }
    /* dup2 leaves close-on-exec as it is if the number is the same. */
    fd = (int)(intptr_t)ls.fd;
    if (fd == 3 ? fcntl(3, F_SETFD, 0) != 0 : dup2(fd, 3) != 3) {
        return 1;
    }
    execv(program[0], program);
    return 1;
}
#endif

int main(int argc, char **argv) {
    conn_t c;
    const char *scenario;
    int rc = 1;

    if (argc < 4) {
        printf("usage: modrb_host_test SOCKET TOKEN_HEX SCENARIO\n");
        return 2;
    }
    scenario = argv[3];
#ifdef _WIN32
    {
        /* argv is in the ANSI code page; a socket's path is UTF-8. */
        static char path[1024];
        wchar_t **wargv = CommandLineToArgvW(GetCommandLineW(), &argc);

        if (wargv != NULL && WideCharToMultiByte(CP_UTF8, 0, wargv[1], -1, path,
                                                 sizeof(path), NULL, NULL)) {
            argv[1] = path;
        }
    }
#endif
    if (!strcmp(scenario, "version")) {
        printf("%s %s\n", MODRB_VERSION, MODRB_REVISION);
        return 0;
    }
#ifdef _WIN32
    if (!strcmp(scenario, "listener")) {
        return run_listener(argv[1], atoi(argv[2]));
    }
#else
    if (!strcmp(scenario, "exec") && argc > 4) {
        return run_exec(argv[1], atoi(argv[2]), argv + 4);
    }
#endif
    memset(&c, 0, sizeof(c));
    c.body_all_L = 1;
    c.req_timeout = 30;
    c.idle_timeout = 30;
    {
        const char *ie = getenv("MODRB_HOST_IDLE_TIMEOUT");
        const char *he = getenv("MODRB_HOST_HELD_MS");
        const char *me = getenv("MODRB_HOST_INPUT_MEMORY");

        if (me != NULL) {
            s_input_memory = (uint64_t)atoll(me);
        }

        if (ie != NULL && atoi(ie) > 0) {
            c.idle_timeout = atoi(ie);
        }
        if (he != NULL && atoi(he) > 0) {
            c.held_us = (uint64_t)atoi(he) * 1000;
        }
    }
    {
        /* The REQUEST's RubyTimeout, in seconds, for the timeout test (a short
         * one against a slow route; 0: no limit). Default 30. */
        const char *re = getenv("MODRB_HOST_REQ_TIMEOUT");
        if (re != NULL && atoi(re) >= 0) {
            c.req_timeout = atoi(re);
        }
    }

    if (!strcmp(scenario, "load")) {
        rc = run_load(&c, argv[1], argv[2]);
        free(c.body);
        return rc;
    }

    if (host_sock_connect(argv[1], &c.sock) != HOST_SOCK_OK) {
        printf("  FAIL connect\n");
        return 1;
    }
    if (!strcmp(scenario, "connect")) { /* something listens, no more */
        rc = 0;
        goto print;
    }
    {
        const char *te = getenv("MODRB_HOST_TIMEOUT_MS");
        host_sock_timeout(&c.sock, te ? atoi(te) : 30000);
    }

    /* connect-close: connect and hang up at once, sending nothing, fifty
     * times. Each makes the host's HELLO read end with the peer closed,
     * before the token is checked: the host must close that connection
     * without decoding a frame that never came. A host that crashes on one
     * makes the connects after it fail. */
    if (!strcmp(scenario, "connect-close")) {
        int i;
        rc = 0;
        host_sock_close(&c.sock); /* drop the connection made above */
        c.sock.open = 0;
        for (i = 0; i < 50; i++) {
            if (host_sock_connect(argv[1], &c.sock) != HOST_SOCK_OK) {
                printf("  connect %d of 50 failed\n", i);
                rc = 1;
                break;
            }
            host_sock_close(&c.sock);
            c.sock.open = 0;
        }
        goto print;
    }

    /* Before any token: the header of a frame too long for a HELLO. */
    if (!strcmp(scenario, "raw-first")) {
        rc = raw_header_refused(&c) ? 0 : 1;
        goto print;
    }

    if (send_hello(&c, argv[2]) != 0) {
        printf("  FAIL hello\n");
        goto done;
    }

    if (!strcmp(scenario, "raw-after-hello")) {
        rc = raw_header_refused(&c) ? 0 : 1;
    } else if (!strncmp(scenario, "frame-", 6)) {
        rc = one_frame(&c, scenario + 6, env_u32("MODRB_HOST_FRAME")) ? 0 : 1;
    } else if (!strcmp(scenario, "get")) {
        const char *path = getenv("MODRB_HOST_PATH");
        if (send_request(&c, "GET", path != NULL ? path : "/get", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.body_len == 2 && memcmp(c.body, "hi", 2) == 0 &&
                     c.got_end
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "echo")) {
        static const char body[] = "ECHO-ECHO-ECHO-0123456789";
        size_t n = sizeof(body) - 1;
        if (send_request(&c, "POST", "/echo", n, 0) != 0)
            goto done;
        if (send_frame(&c, MODRB_WIRE_BODY_IN, body, n) != 0)
            goto done;
        if (send_frame(&c, MODRB_WIRE_BODY_END, NULL, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.body_len == n && memcmp(c.body, body, n) == 0 &&
                     c.got_end
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "large")) {
        if (send_request(&c, "GET", "/large", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.body_len == 5 * 64 * 1024 && c.body_all_L && c.got_end
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "slowclient")) {
        /* A large response to a client that stops reading after the head and
         * then resumes; the host's body writes must block and deliver every
         * byte. MODRB_HOST_SLOW_PAUSE sets the stall (default 75 s; the Linux
         * run uses 150 s, where the host's effective give-up is ~2x its send
         * timeout). Exempt from the per-read limit. */
        const char *pe = getenv("MODRB_HOST_SLOW_PAUSE");
        if (send_request(&c, "GET", "/large", 0, 0) != 0)
            goto done;
        c.pause_after_head = pe ? atoi(pe) : 75;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.body_len == 5 * 64 * 1024 && c.body_all_L && c.got_end
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "midupload")) {
        /* Declare a body, send part of it, then hang up before BODY_END: the
         * request never reaches the queue, so the host must drop both of its
         * references and the request - and its spool file - goes with them.
         * The driver checks the host's spool dir and open fds; this scenario
         * only sends and hangs up. */
        static const unsigned char uchunk[64 * 1024];
        if (send_request(&c, "POST", "/echo", 128 * 1024, 0) != 0)
            goto done;
        if (send_frame(&c, MODRB_WIRE_BODY_IN, uchunk, sizeof(uchunk)) != 0)
            goto done;
        if (send_frame(&c, MODRB_WIRE_BODY_IN, uchunk, sizeof(uchunk)) != 0)
            goto done;
        host_sock_close(&c.sock);
        c.sock.open = 0;
        rc = 0;
    } else if (!strcmp(scenario, "oversized")) {
        /* The app's response headers exceed one HEAD frame: the host answers
         * LOG + FAIL 500 and closes, and must free the worker it had committed
         * (the driver then sends another request to see that it was). */
        if (send_request(&c, "GET", "/bigheaders", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_fail &&
                     c.fail_status == MODRB_HTTP_INTERNAL_SERVER_ERROR &&
                     !c.got_head
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "logspam")) {
        /* The app writes many large rack.errors lines during the request
         * (MODRB_HOST_LOGSPAM_N, default 100). The client stops reading while
         * the app runs, so the host's LOG drain fills this socket's send
         * buffer and stalls; the worker keeps queueing, the 16-deep queue
         * overflows, and the dropped-lines WARNING is used. PASS needs the
         * 200, the END, and that WARNING. */
        if (send_request(&c, "GET", "/logspam", 0, 0) != 0)
            goto done;
        HOST_SLEEP_SEC(3);
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.got_end && c.saw_drop
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "sendfile")) {
        if (send_request(&c, "GET", "/sendfile", 0, 1) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_file_open &&
                     c.file_origin == MODRB_WIRE_FILE_SENDFILE &&
                     c.sent_file_rc && c.got_head && c.status == 200 &&
                     c.whole == 1 && c.got_end &&
                     c.end_how == MODRB_WIRE_END_FILE && c.body_len == 0
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "raise")) {
        if (send_request(&c, "GET", "/raise", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_fail &&
                     c.fail_status == MODRB_HTTP_INTERNAL_SERVER_ERROR &&
                     !c.got_head
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "disconnect")) {
        /* gone-client: read the head, then hang up mid-response; the host must
         * notice the client is gone and clean up without a hang. The driver
         * checks the host is still healthy afterwards. */
        unsigned char *buf = s_frame_buf;
        int type;
        const unsigned char *payload;
        uint32_t len;

        if (send_request(&c, "GET", "/large", 0, 0) != 0)
            goto done;
        type = read_frame(&c, buf, &type, &payload, &len);
        if (type == MODRB_WIRE_HEAD) {
            host_sock_close(&c.sock);
            c.sock.open = 0;
            rc = 0;
        } else {
            rc = 1;
        }
    } else if (!strcmp(scenario, "repeat")) {
        /* N sequential requests, each on its own connection (the host serves
         * one request per connection). N from MODRB_HOST_REPEAT (default 4).
         * The accept-loop test drives this from many clients at once against a
         * small --max-conns and times the whole run: pre-fix the accept loop
         * sleeps a second at the cap even when a slot frees at once. */
        const char *ne = getenv("MODRB_HOST_REPEAT");
        const char *te = getenv("MODRB_HOST_TIMEOUT_MS");
        int n = ne ? atoi(ne) : 4;
        int tmo = te ? atoi(te) : 30000;
        int i;

        rc = 0;
        host_sock_close(&c.sock); /* the scenario makes its own connections */
        c.sock.open = 0;
        for (i = 0; i < n; i++) {
            c.got_head = c.got_end = c.got_fail = 0;
            c.status = c.fail_status = 0;
            c.body_len = 0;
            if (host_sock_connect(argv[1], &c.sock) != HOST_SOCK_OK) {
                rc = 1;
                break;
            }
            host_sock_timeout(&c.sock, tmo);
            if (send_hello(&c, argv[2]) != 0 ||
                send_request(&c, "GET", "/get", 0, 0) != 0 ||
                read_response(&c) != 0 || !c.got_head || c.status != 200 ||
                !c.got_end) {
                rc = 1;
                break;
            }
            host_sock_close(&c.sock);
            c.sock.open = 0;
        }
    } else if (!strcmp(scenario, "topath")) {
        /* A to_path body whose FILE_OPEN is refused: the body must still
         * arrive through each, and the DEBUG line the host logs for the
         * refusal reaches the client only when the host's log level allows it.
         * MODRB_HOST_EXPECT_DEBUG (0/1) says whether a DEBUG frame should be
         * seen, so the same scenario checks both a default-level host and a
         * --log-level debug host. */
        const char *ee = getenv("MODRB_HOST_EXPECT_DEBUG");
        int want = ee ? atoi(ee) : -1;
        if (send_request(&c, "GET", "/topath", 0, 1) != 0)
            goto done;
        if (read_response(&c) != 0 || !c.got_head || c.status != 200 ||
            !c.got_end || c.body_len != 11 ||
            memcmp(c.body, "topath-body", 11)) {
            rc = 1;
        } else {
            rc = (c.saw_debug == (want == 1)) ? 0 : 1;
        }
        printf("  debug_log=%d want=%d\n", c.saw_debug, want);
    } else if (!strcmp(scenario, "sendfile-noroot")) {
        /* X-Sendfile with no sendfile roots: the host refuses with 500 and
         * logs it at ERR - at or below the default notice level, so the line
         * must reach the client either way. */
        if (send_request(&c, "GET", "/sendfile", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_fail &&
                     c.fail_status == MODRB_HTTP_INTERNAL_SERVER_ERROR &&
                     c.saw_err
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "stream-errors") ||
               !strcmp(scenario, "stderr-spam")) {
        /* Trigger 1c: the app loops for ~55 s writing marked lines - rack
         * .errors (stream-errors, to modrb_log_error) or its own $stderr
         * (stderr-spam, the GVL released for the write) - so fd 2 has two
         * concurrent writers. The driver checks the host's stderr for mixed
         * lines. The request runs long, so raise its timeout. */
        const char *path = strcmp(scenario, "stream-errors") == 0
                               ? "/stream_errors"
                               : "/stderr_spam";
        c.req_timeout = 70;
        if (send_request(&c, "GET", path, 0, 0) != 0)
            goto done;
        rc =
            read_response(&c) == 0 && c.got_head && c.status == 200 && c.got_end
                ? 0
                : 1;
    } else if (!strcmp(scenario, "timeout")) {
        /* The RubyTimeout test: request /slow, whose app sleeps longer than
         * this request's timeout (MODRB_HOST_REQ_TIMEOUT, seconds). The
         * supervisor enforces the deadline mid-request - ModRb::Timeout is
         * raised into the worker - so before the app commits, the answer is a
         * FAIL, not a head/body. */
        if (send_request(&c, "GET", "/slow", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_fail ? 0 : 1;
    } else if (!strcmp(scenario, "out-of-order")) {
        /* The frame-out-of-order test: after HELLO the host expects a REQUEST;
         * send a BODY_END instead. The host refuses the sequence and closes the
         * connection without a response - no crash, no hang. The client's read
         * then ends (a read error), which is what this scenario checks; the
         * driver confirms the host still serves the next request. */
        if (send_frame(&c, MODRB_WIRE_BODY_END, NULL, 0) != 0)
            goto done;
        rc = read_response(&c) == -1 ? 0 : 1;
    } else if (!strcmp(scenario, "truncated-frame")) {
        /* The truncated-frame test: a REQUEST frame header that declares a
         * 1000-byte payload, but only one byte is sent before the client hangs
         * up. The host's frame read ends mid-payload (a read error), so it
         * closes this connection without a response - no crash, no hang. The
         * driver checks the host is still healthy afterwards; this scenario
         * only sends and hangs up, passing if the writes got out. */
        unsigned char hdr[MODRB_WIRE_HEADER];
        modrb_wire_header_put(hdr, MODRB_WIRE_REQUEST, 1000);
        if (host_sock_write(&c.sock, hdr, MODRB_WIRE_HEADER) != HOST_SOCK_OK ||
            host_sock_write(&c.sock, "x", 1) != HOST_SOCK_OK) {
            goto done;
        }
        host_sock_close(&c.sock);
        c.sock.open = 0;
        rc = 0;
    } else if (!strcmp(scenario, "silent-body")) {
        /* The silent-body test: declare a body, send one BODY_IN, then go
         * silent - hold the socket open and send nothing - past the host's
         * 60 s socket timeout. The host must end the connection when its read
         * times out, and append nothing. The driver checks the host is still
         * healthy (a normal request after, a clean stop). */
        static const unsigned char chunk[4096];
        if (send_request(&c, "POST", "/echo", 128 * 1024, 0) != 0)
            goto done;
        if (send_frame(&c, MODRB_WIRE_BODY_IN, chunk, sizeof(chunk)) != 0)
            goto done;
        for (int i = 0; i < 65; i++) {
            HOST_SLEEP_SEC(1);
        }
        rc = 0;
    } else if (!strcmp(scenario, "budget-exhausted")) {
        /* The timeout-while-queued test: a request that waits in the queue
         * past its budget (MODRB_HOST_REQ_TIMEOUT). The driver runs --threads 1
         * with a slow request (/slow) ahead of it, so no worker claims it; its
         * connection thread abandons it when the budget is spent and answers
         * FAIL 503. The driver checks when the answer came, and may name the
         * one LOG line that must come before it. */
        want_log(&c);
        if (send_request(&c, "GET", "/get", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_fail &&
                     c.fail_status == MODRB_HTTP_SERVICE_UNAVAILABLE &&
                     (c.want_log == NULL ||
                      (c.saw_want == 1 && c.log_count == 1))
                 ? 0
                 : 1;
        if (c.want_log != NULL) {
            printf("  LOG lines %d, the wanted one %d\n", c.log_count,
                   c.saw_want);
        }
    } else if (!strcmp(scenario, "nul-request")) {
        /* The nul-in-request test: a REQUEST carrying an embedded NUL - in
         * path_info (MODRB_HOST_NUL_WHERE unset or "path") or in a header
         * value, a var ("var"). The wire allows any byte, but every consumer
         * here treats these as C strings, so the host refuses the request and
         * closes the connection without a response; the client's read ends. */
        const char *where = getenv("MODRB_HOST_NUL_WHERE");
        int is_var = where != NULL && strcmp(where, "var") == 0;
        unsigned char *buf = s_frame_buf;
        modrb_wire_buf_t b;
        modrb_wire_request_t rq;
        static const unsigned char nul_path[] = {'/', 'g', 'i', 0, 't'};
        static const unsigned char nul_val[] = {'v', 'a', 0, 'l'};
        static const char hdr_name[] = "HTTP_X_TEST";

        memset(&rq, 0, sizeof(rq));
        rq.timeout = c.req_timeout;
        rq.idle_timeout = 30;
        rq.body_len = 0;
        rq.what.p = (const unsigned char *)"GET /x";
        rq.what.n = 6;
        rq.method.p = (const unsigned char *)"GET";
        rq.method.n = 3;
        rq.script_name.p = (const unsigned char *)"";
        rq.path_info.p = is_var ? (const unsigned char *)"/x" : nul_path;
        rq.path_info.n = is_var ? 2 : (uint32_t)sizeof(nul_path);
        rq.query.p = (const unsigned char *)"";
        rq.server_name.p = (const unsigned char *)"localhost";
        rq.server_name.n = 9;
        rq.server_port.p = (const unsigned char *)"80";
        rq.server_port.n = 2;
        rq.protocol.p = (const unsigned char *)"HTTP/1.1";
        rq.protocol.n = 8;
        rq.remote_addr.p = (const unsigned char *)"127.0.0.1";
        rq.remote_addr.n = 9;
        rq.url_scheme.p = (const unsigned char *)"http";
        rq.url_scheme.n = 4;

        modrb_wire_buf_init(&b, buf, MODRB_WIRE_FRAME);
        modrb_wire_request_begin(&b, &rq);
        if (is_var) {
            modrb_wire_pair_add(&b, hdr_name, sizeof(hdr_name) - 1, nul_val,
                                sizeof(nul_val));
        }
        if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK)
            goto done;
        if (host_sock_write(&c.sock, b.p, b.len) != HOST_SOCK_OK)
            goto done;
        rc = read_response(&c) == -1 ? 0 : 1;
    } else if (!strcmp(scenario, "logescape")) {
        /* The log-escape test: GET /logescape with sendfile roots set (the
         * to_path branch is gated on them), whose to_path carries the
         * characters a log line must escape. The FILE_OPEN is refused, the
         * body still goes out through each, and the host sends the refusal as
         * a DEBUG LOG frame - which the client prints and the driver checks
         * for the exactly-escaped path. */
        if (send_request(&c, "GET", "/logescape", 0, 1) != 0)
            goto done;
        rc =
            read_response(&c) == 0 && c.got_head && c.status == 200 && c.got_end
                ? 0
                : 1;
    } else if (!strcmp(scenario, "stop-inflight")) {
        /* The stop-in-flight graceful case: a request the app takes a few
         * seconds to answer (/slow). The driver stops the host while this is
         * in flight; the request finishes well inside the host's 20 s grace,
         * so it must be answered in full and the host must exit cleanly. */
        if (send_request(&c, "GET", "/slow", 0, 0) != 0)
            goto done;
        rc =
            read_response(&c) == 0 && c.got_head && c.status == 200 && c.got_end
                ? 0
                : 1;
    } else if (!strcmp(scenario, "stop-noread")) {
        /* The stop-in-flight never-reads case: send a large request and never
         * read the response, keeping the socket open, so the host's body
         * writes block and its connection thread stays active. The host's
         * drain gives up after its 20 s grace and exits STOPPED - which the
         * driver reads from the control channel. Sleep past the grace so the
         * socket stays open, then exit; the driver kills this client once the
         * host has exited, so the sleep bound only matters if the host never
         * does. */
        if (send_request(&c, "GET", "/large", 0, 0) != 0)
            goto done;
        for (int i = 0; i < 28; i++) {
            HOST_SLEEP_SEC(1);
        }
        rc = 0;
    } else if (!strcmp(scenario, "working")) {
        /* A request that may outlast its RubyTimeout: the driver checks the
         * times printed. */
        const char *route = getenv("MODRB_HOST_PATH");
        long long t0 = now_ms();

        if (send_request(&c, "GET", route != NULL ? route : "/stuck", 0, 0) !=
            0)
            goto done;
        rc = read_response(&c) == 0 ? 0 : 1;
        printf("  WORKING %d after %lld ms, FAIL %u, status %u, the end after "
               "%lld ms\n",
               c.working, c.working ? c.working_at - t0 : 0, c.fail_status,
               c.status, now_ms() - t0);
    } else if (!strcmp(scenario, "held")) {
        /* The held_us test: /slow, with a RubyTimeout it fits in and a held_us
         * (MODRB_HOST_HELD_MS) that uses most of it up. The deadline is
         * RubyTimeout less held_us, so the app is stopped before it answers:
         * FAIL 500, and the driver checks when. */
        if (send_request(&c, "GET", "/slow", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_fail && !c.got_head &&
                     c.fail_status == MODRB_HTTP_INTERNAL_SERVER_ERROR
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "idle-gap")) {
        /* A gap between chunks longer than RubyIdleTimeout: the response has
         * started, so it ends broken after the first chunk. */
        if (send_request(&c, "GET", "/idle-gap", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.whole == 0 && c.body_len == 5 &&
                     memcmp(c.body, "first", 5) == 0 && c.got_end &&
                     c.end_how == MODRB_WIRE_END_BROKEN
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "idle-steps")) {
        /* Gaps under RubyIdleTimeout, longer than it in all: complete. */
        if (send_request(&c, "GET", "/idle-steps", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.body_len == 10 &&
                     memcmp(c.body, "s0s1s2s3s4", 10) == 0 && c.got_end &&
                     c.end_how == MODRB_WIRE_END_DONE
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "spool")) {
        /* A body in frames of three sizes (the
         * largest a frame can carry included), echoed and compared. Half way
         * it waits 3 s, so the driver can see the spool file. */
        static unsigned char big[3 * 1024 * 1024 + 123];
        size_t half = 1024 * 1024 + 4096;

        fill_pattern(big, sizeof(big), 7);
        if (send_request(&c, "POST", "/echo", sizeof(big), 0) != 0)
            goto done;
        if (send_body(&c, big, 4096, 1000) != 0)
            goto done;
        if (send_body(&c, big + 4096, half - 4096, MODRB_WIRE_MAX) != 0)
            goto done;
        HOST_SLEEP_SEC(3);
        if (send_body(&c, big + half, sizeof(big) - half, 65537) != 0)
            goto done;
        if (send_frame(&c, MODRB_WIRE_BODY_END, NULL, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.body_len == sizeof(big) &&
                     memcmp(c.body, big, sizeof(big)) == 0 && c.got_end &&
                     c.end_how == MODRB_WIRE_END_DONE
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "spool-fail")) {
        /* A body over input_memory that the host cannot spool: the host
         * takes the whole body, then answers with one LOG line saying why
         * (MODRB_HOST_WANT_LOG) and FAIL 500. A failed send is not the end
         * here: the answer is what counts. */
        static unsigned char big[3 * 1024 * 1024 + 123];
        int sent;

        want_log(&c);
        fill_pattern(big, sizeof(big), 7);
        if (send_request(&c, "POST", "/echo", sizeof(big), 0) != 0)
            goto done;
        sent = send_body(&c, big, sizeof(big), 65537) == 0 &&
               send_frame(&c, MODRB_WIRE_BODY_END, NULL, 0) == 0;
        rc = read_response(&c) == 0 && sent && c.got_fail && !c.got_head &&
                     c.fail_status == MODRB_HTTP_INTERNAL_SERVER_ERROR &&
                     c.saw_want == 1 && c.log_count == 1
                 ? 0
                 : 1;
        printf("  body sent %d, LOG lines %d, the reason %d, status %u\n", sent,
               c.log_count, c.saw_want, c.want_status);
    } else if (!strcmp(scenario, "file-open-gone")) {
        /* The client goes away in the middle of the FILE_OPEN round trip, for
         * an X-Sendfile body and for a to_path one (MODRB_HOST_FILE_PATH says
         * which route). The driver checks that the worker got free again. */
        const char *route = getenv("MODRB_HOST_FILE_PATH");

        c.leave_at_file_open = 1;
        if (send_request(&c, "GET", route != NULL ? route : "/sendfile", 0,
                         1) != 0)
            goto done;
        rc = read_response(&c) != 0 && c.got_file_open && !c.got_head &&
                     !c.got_fail
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "poll-error")) {
        /* host_sock_wait_readable on a socket that is gone: an error, not
         * "timed out" - the host's accept loop would call it again at once,
         * forever. */
        int w;

        host_sock_close(&c.sock);
        w = host_sock_wait_readable(&c.sock, 1000);
        printf("  waiting on a closed socket gave %d, error %d\n", w,
               c.sock.err);
        rc = w < 0 && c.sock.err != 0 ? 0 : 1;
    } else if (!strcmp(scenario, "close-seen")) {
        /* The host closes after its answer, and the read here must see that at
         * once. 5,000 connections, because a missed close is rare (Windows,
         * host_sock_read). It stops at the first one not seen in 3 s. */
        int i;

        rc = 0;
        for (i = 0; i < 5000 && rc == 0; i++) {
            if (i > 0) {
                if (host_sock_connect(argv[1], &c.sock) != HOST_SOCK_OK ||
                    send_hello(&c, argv[2]) != 0) {
                    printf("  connection %d failed\n", i);
                    rc = 1;
                    break;
                }
            }
            host_sock_timeout(&c.sock, 3000);
            c.got_end = 0;
            c.body_len = 0;
            if (send_request(&c, "GET", "/get", 0, 0) != 0 ||
                read_response(&c) != 0 || !c.got_end || !load_closed(&c)) {
                printf("  connection %d: answered %d, its close not seen\n", i,
                       c.got_end);
                rc = 1;
            }
            host_sock_close(&c.sock);
        }
    } else if (!strcmp(scenario, "flush-first")) {
        /* The app flushes, waits 2 s, then writes: HEAD must come at the
         * flush, well before the first body bytes. */
        long long t0 = now_ms();

        if (send_request(&c, "GET", "/flush-first", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.whole == 0 && c.body_len == 4 &&
                     memcmp(c.body, "late", 4) == 0 && c.got_end &&
                     c.end_how == MODRB_WIRE_END_DONE &&
                     c.head_at - t0 < 1000 && c.body_at - c.head_at >= 1500
                 ? 0
                 : 1;
        printf("  HEAD after %lld ms, body %lld ms later\n", c.head_at - t0,
               c.body_at - c.head_at);
    } else if (!strcmp(scenario, "raise-late") ||
               !strcmp(scenario, "kill-late")) {
        /* A failure after the commit: what was sent, then END BROKEN. The load
         * test's kills may also find no worker: FAIL 503. */
        int late = !strcmp(scenario, "kill-late");

        if (send_request(&c, "GET", late ? "/kill-late" : "/raise-late", 0,
                         0) != 0)
            goto done;
        rc = read_response(&c) == 0 &&
                     ((c.got_head && c.status == 200 && c.body_len == 4 &&
                       memcmp(c.body, "part", 4) == 0 && c.got_end &&
                       c.end_how == MODRB_WIRE_END_BROKEN) ||
                      (late && c.got_fail && !c.got_head &&
                       c.fail_status == MODRB_HTTP_SERVICE_UNAVAILABLE))
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "kill")) {
        /* The app kills its own worker before the first byte: FAIL 500, or
         * 503 when no worker was left to take it. */
        if (send_request(&c, "GET", "/kill", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_fail && !c.got_head &&
                     (c.fail_status == MODRB_HTTP_INTERNAL_SERVER_ERROR ||
                      c.fail_status == MODRB_HTTP_SERVICE_UNAVAILABLE)
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "rack-errors")) {
        /* Two rack.errors lines, one with characters a format or an escape
         * would change and one of 8000 bytes: each exactly once, intact. */
        if (send_request(&c, "GET", "/rack-errors", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && c.got_head && c.status == 200 &&
                     c.got_end && c.saw_line == 1 && c.saw_long == 1 &&
                     c.log_count == 2
                 ? 0
                 : 1;
    } else if (!strcmp(scenario, "abort")) {
        /* The app ends the VM from inside a request; the request itself is
         * still answered. The driver checks the exit code. */
        if (send_request(&c, "GET", "/abort", 0, 0) != 0)
            goto done;
        rc = read_response(&c) == 0 && (c.got_end || c.got_fail) ? 0 : 1;
    } else {
        printf("  unknown scenario %s\n", scenario);
        rc = 2;
    }

print:
    if (rc == 0 && !fails) {
        printf("PASS %s (head=%d status=%u body=%zu end=%d how=%d "
               "file_open=%d fail=%u)\n",
               scenario, c.got_head, c.status, c.body_len, c.got_end, c.end_how,
               c.got_file_open, c.fail_status);
    } else {
        printf("FAIL %s (head=%d status=%u body=%zu end=%d how=%d "
               "file_open=%d fail=%u all_L=%d)\n",
               scenario, c.got_head, c.status, c.body_len, c.got_end, c.end_how,
               c.got_file_open, c.fail_status, c.body_all_L);
        rc = 1;
    }

done:
    if (c.sock.open) {
        host_sock_close(&c.sock);
    }
    free(c.body);
    return rc;
}
