/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * The wire codec's tests (per-vhost apps, finding 3): round trips, every
 * truncation, the limits, the order and the token. Plain C, wire.c only.
 * Prints one line per group and exits 1 on any failure.
 *
 *   build\modrb_wire_test.exe     (Windows)
 *   ~/build/mod_rb-linux/modrb_wire_test
 */

#include "wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
static int checks;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                      \
    } while (0)

static unsigned char frame[MODRB_WIRE_FRAME];

static void group(const char *name, int before_fails, int before_checks) {
    printf("%s %s (%d checks)\n", fails == before_fails ? "PASS" : "FAIL", name,
           checks - before_checks);
}

static modrb_wire_str_t sv(const char *s) {
    modrb_wire_str_t v;

    v.p = (const unsigned char *)s;
    v.n = (uint32_t)strlen(s);

    return v;
}

static int str_is(modrb_wire_str_t s, const void *p, size_t n) {
    return s.n == n && (n == 0 || memcmp(s.p, p, n) == 0);
}

/* The one frame in frame[0..len): its header must say type and the length. */
static const unsigned char *payload_of(size_t len, int want, uint32_t *n) {
    int type;

    if (len < MODRB_WIRE_HEADER ||
        modrb_wire_header_get(frame, &type, n) != MODRB_WIRE_OK ||
        type != want || *n != len - MODRB_WIRE_HEADER) {
        return NULL;
    }

    return frame + MODRB_WIRE_HEADER;
}

/* Every shorter payload, and one trailing byte, must not decode. */
typedef int (*dec_fn)(const unsigned char *p, uint32_t n, void *out);

static int dec_hello(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_hello_dec(p, n, o);
}
static int dec_request(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_request_dec(p, n, o);
}
static int dec_file_rc(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_file_rc_dec(p, n, o);
}
static int dec_head(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_head_dec(p, n, o);
}
static int dec_file_open(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_file_open_dec(p, n, o);
}
static int dec_end(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_end_dec(p, n, o);
}
static int dec_fail(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_fail_dec(p, n, o);
}
static int dec_log(const unsigned char *p, uint32_t n, void *o) {
    return modrb_wire_log_dec(p, n, o);
}

static void truncations(dec_fn dec, const unsigned char *p, uint32_t n) {
    uint64_t out[64]; /* any decoder's output, aligned */
    unsigned char *copy = malloc((size_t)n + 1);
    uint32_t i;
    int all = 1;

    for (i = 0; i < n; i++) {
        /* A copy of exactly i bytes, so a read past it is a real overrun. */
        unsigned char *t = malloc(i > 0 ? i : 1);

        memcpy(t, p, i);
        if (dec(t, i, out) == MODRB_WIRE_OK) {
            printf("  truncated to %u of %u bytes decoded\n", (unsigned)i,
                   (unsigned)n);
            all = 0;
        }
        free(t);
    }
    CHECK(all);

    memcpy(copy, p, n);
    copy[n] = 0;
    CHECK(dec(copy, n + 1, out) == MODRB_WIRE_BAD); /* one trailing byte */
    free(copy);
}

static void test_header(void) {
    int f = fails, c = checks;
    unsigned char h[MODRB_WIRE_HEADER];
    int type;
    uint32_t n;
    int t;

    modrb_wire_header_put(h, MODRB_WIRE_HEAD, 123456);
    CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_OK);
    CHECK(type == MODRB_WIRE_HEAD && n == 123456);

    modrb_wire_header_put(h, MODRB_WIRE_BODY_OUT, MODRB_WIRE_MAX);
    CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_OK);
    modrb_wire_header_put(h, MODRB_WIRE_BODY_OUT, MODRB_WIRE_MAX + 1);
    CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_BAD);
    modrb_wire_header_put(h, MODRB_WIRE_BODY_OUT, 0xFFFFFFFFu);
    CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_BAD);

    modrb_wire_header_put(h, MODRB_WIRE_END, 1);
    h[1] = 1; /* flags */
    CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_BAD);
    h[1] = 0;
    h[2] = 1; /* reserved */
    CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_BAD);
    h[2] = 0;
    h[3] = 0x80;
    CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_BAD);

    for (t = 0; t < 256; t++) {
        int known = (t >= 1 && t <= 5) || (t >= 16 && t <= 22);

        modrb_wire_header_put(h, t, 0);
        CHECK((modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_OK) == known);
    }

    group("header: types, flags, reserved, length limit", f, c);
}

static void test_body(void) {
    int f = fails, c = checks;
    unsigned char h[MODRB_WIRE_HEADER];
    size_t total = 2 * (size_t)MODRB_WIRE_MAX + 1;
    size_t left = total;
    size_t got = 0;
    int frames = 0;
    int type;
    uint32_t n;

    CHECK(modrb_wire_body_header(h, MODRB_WIRE_BODY_OUT, 0) == MODRB_WIRE_BAD);
    CHECK(modrb_wire_body_header(h, MODRB_WIRE_BODY_OUT, MODRB_WIRE_MAX + 1) ==
          MODRB_WIRE_BAD);
    CHECK(modrb_wire_body_header(h, MODRB_WIRE_HEAD, 10) == MODRB_WIRE_BAD);
    CHECK(modrb_wire_body_header(h, MODRB_WIRE_BODY_IN, 10) == MODRB_WIRE_OK);

    /* A response chunk over the limit goes in pieces of at most the limit. */
    while (left > 0) {
        size_t piece = modrb_wire_piece(left);

        CHECK(piece > 0 && piece <= MODRB_WIRE_MAX);
        CHECK(modrb_wire_body_header(h, MODRB_WIRE_BODY_OUT, piece) ==
              MODRB_WIRE_OK);
        CHECK(modrb_wire_header_get(h, &type, &n) == MODRB_WIRE_OK &&
              type == MODRB_WIRE_BODY_OUT && n == piece);
        got += n;
        left -= piece;
        frames++;
    }
    CHECK(frames == 3 && got == total);
    CHECK(modrb_wire_piece(5) == 5 && modrb_wire_piece(0) == 0);

    group("body frames: limit, split of a chunk over MODRB_WIRE_MAX", f, c);
}

static void test_hello(void) {
    int f = fails, c = checks;
    modrb_wire_buf_t b;
    modrb_wire_hello_t h;
    unsigned char token[MODRB_WIRE_TOKEN];
    const unsigned char *p;
    uint32_t n;
    int i;

    for (i = 0; i < MODRB_WIRE_TOKEN; i++) {
        token[i] = (unsigned char)(i * 7 + 1);
    }

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_hello_enc(&b, token);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_HELLO, &n);
    CHECK(p != NULL);
    if (p != NULL) {
        CHECK(modrb_wire_hello_dec(p, n, &h) == MODRB_WIRE_OK);
        CHECK(h.version == MODRB_WIRE_VERSION);
        CHECK(memcmp(h.token, token, MODRB_WIRE_TOKEN) == 0);
        truncations(dec_hello, p, n);

        frame[MODRB_WIRE_HEADER] ^= 1; /* magic */
        CHECK(modrb_wire_hello_dec(p, n, &h) == MODRB_WIRE_BAD);
        frame[MODRB_WIRE_HEADER] ^= 1;
        frame[MODRB_WIRE_HEADER + 7] = MODRB_WIRE_VERSION - 1;
        CHECK(modrb_wire_hello_dec(p, n, &h) == MODRB_WIRE_BAD);
        frame[MODRB_WIRE_HEADER + 7] = MODRB_WIRE_VERSION + 1;
        CHECK(modrb_wire_hello_dec(p, n, &h) == MODRB_WIRE_BAD);
    }

    group("HELLO: round trip, magic, version, truncations", f, c);
}

static void test_request(void) {
    int f = fails, c = checks;
    modrb_wire_buf_t b;
    modrb_wire_request_t r, d;
    modrb_wire_str_t name, value;
    unsigned char bin[256];
    const unsigned char *p;
    uint32_t n;
    int i;

    for (i = 0; i < 256; i++) {
        bin[i] = (unsigned char)i;
    }

    memset(&r, 0, sizeof(r));
    r.timeout = 30;
    r.idle_timeout = 0xFFFFFFFFu;
    r.has_sendfile_roots = 1;
    r.body_len = 0x0123456789ABCDEFull;
    r.held_us = 1500;
    r.input_memory = MODRB_WIRE_INPUT_MEMORY_MAX;
    r.what = sv("GET /ruby/x");
    r.method = sv("GET");
    r.script_name = sv("/ruby");
    r.path_info = sv("/x%20y");
    r.query = sv(""); /* empty strings round-trip */
    r.server_name = sv("localhost");
    r.server_port = sv("8099");
    r.protocol = sv("HTTP/1.1");
    r.remote_addr = sv("127.0.0.1");
    r.url_scheme = sv("http");

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_request_begin(&b, &r);
    modrb_wire_pair_add(&b, "HTTP_HOST", 9, "localhost", 9);
    modrb_wire_pair_add(&b, "HTTP_X_BIN", 10, bin, sizeof(bin)); /* 0x00-0xFF */
    modrb_wire_pair_add(&b, "", 0, "", 0);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_REQUEST, &n);
    CHECK(p != NULL);
    if (p != NULL) {
        CHECK(modrb_wire_request_dec(p, n, &d) == MODRB_WIRE_OK);
        CHECK(d.timeout == 30 && d.idle_timeout == 0xFFFFFFFFu &&
              d.has_sendfile_roots == 1 && d.body_len == r.body_len &&
              d.held_us == 1500 &&
              d.input_memory == MODRB_WIRE_INPUT_MEMORY_MAX);
        CHECK(str_is(d.what, "GET /ruby/x", 11) && str_is(d.method, "GET", 3) &&
              str_is(d.path_info, "/x%20y", 6) && d.query.n == 0 &&
              str_is(d.url_scheme, "http", 4));
        CHECK(d.nvars == 3);
        CHECK(modrb_wire_pair_next(&d.vars, &name, &value) &&
              str_is(name, "HTTP_HOST", 9) && str_is(value, "localhost", 9));
        CHECK(modrb_wire_pair_next(&d.vars, &name, &value) &&
              str_is(value, bin, sizeof(bin)));
        CHECK(modrb_wire_pair_next(&d.vars, &name, &value) && name.n == 0 &&
              value.n == 0);
        CHECK(!modrb_wire_pair_next(&d.vars, &name, &value));
        truncations(dec_request, p, n);

        /* has_sendfile_roots is 0 or 1. */
        frame[MODRB_WIRE_HEADER + 8] = 2;
        CHECK(modrb_wire_request_dec(p, n, &d) == MODRB_WIRE_BAD);
        frame[MODRB_WIRE_HEADER + 8] = 1;

        /* input_memory, after held_us: one more than its limit. */
        frame[MODRB_WIRE_HEADER + 32] = 1;
        CHECK(modrb_wire_request_dec(p, n, &d) == MODRB_WIRE_BAD);
        frame[MODRB_WIRE_HEADER + 32] = 0;
    }

    /* A pair count bigger than the pairs present, and a string length of
     * 0xFFFFFFFF. */
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_request_begin(&b, &r);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_REQUEST, &n);
    if (p != NULL) {
        unsigned char *cnt = frame + b.len - 4;

        cnt[3] = 1;
        CHECK(modrb_wire_request_dec(p, n, &d) == MODRB_WIRE_BAD);
        cnt[0] = cnt[1] = cnt[2] = cnt[3] = 0xFF;
        CHECK(modrb_wire_request_dec(p, n, &d) == MODRB_WIRE_BAD);
        cnt[0] = cnt[1] = cnt[2] = cnt[3] = 0;
        frame[MODRB_WIRE_HEADER + 33] = 0xFF; /* what's length */
        frame[MODRB_WIRE_HEADER + 34] = 0xFF;
        frame[MODRB_WIRE_HEADER + 35] = 0xFF;
        frame[MODRB_WIRE_HEADER + 36] = 0xFF;
        CHECK(modrb_wire_request_dec(p, n, &d) == MODRB_WIRE_BAD);
    }

    /* The encoder refuses them too. */
    r.input_memory++;
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_request_begin(&b, &r);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD && b.len == 0);
    r.input_memory = 0;
    r.has_sendfile_roots = 2;
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_request_begin(&b, &r);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD && b.len == 0);

    group("REQUEST: round trip, binary and empty strings, pairs, truncations, "
          "counts",
          f, c);
}

static void test_head(void) {
    int f = fails, c = checks;
    modrb_wire_buf_t b;
    modrb_wire_head_t h;
    modrb_wire_str_t name, value;
    const unsigned char *p;
    unsigned char *big;
    uint32_t n;
    size_t half = MODRB_WIRE_MAX / 2;

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_head_begin(&b, 200, 1);
    modrb_wire_pair_add(&b, "set-cookie", 10, "a=1", 3);
    modrb_wire_pair_add(&b, "set-cookie", 10, "b=2", 3);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_HEAD, &n);
    CHECK(p != NULL);
    if (p != NULL) {
        CHECK(modrb_wire_head_dec(p, n, &h) == MODRB_WIRE_OK);
        CHECK(h.status == 200 && h.whole == 1 && h.nheaders == 2);
        CHECK(modrb_wire_pair_next(&h.headers, &name, &value) &&
              str_is(value, "a=1", 3));
        CHECK(modrb_wire_pair_next(&h.headers, &name, &value) &&
              str_is(value, "b=2", 3));
        truncations(dec_head, p, n);
    }

    /* No headers at all. */
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_head_begin(&b, 204, 0);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_HEAD, &n);
    CHECK(p != NULL && modrb_wire_head_dec(p, n, &h) == MODRB_WIRE_OK &&
          h.nheaders == 0 && h.whole == 0);

    /* Status 100-999 and whole 0/1, on both sides. */
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_head_begin(&b, 99, 0);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);
    modrb_wire_head_begin(&b, 1000, 0);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);
    modrb_wire_head_begin(&b, 200, 2);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);
    modrb_wire_head_begin(&b, 999, 0);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_HEAD, &n);
    if (p != NULL) {
        frame[MODRB_WIRE_HEADER + 3] = 0x63; /* 999 -> 867 still fine */
        CHECK(modrb_wire_head_dec(p, n, &h) == MODRB_WIRE_OK);
        frame[MODRB_WIRE_HEADER + 2] = 0;
        frame[MODRB_WIRE_HEADER + 3] = 99; /* status 99 */
        CHECK(modrb_wire_head_dec(p, n, &h) == MODRB_WIRE_BAD);
        frame[MODRB_WIRE_HEADER + 3] = 200;
        frame[MODRB_WIRE_HEADER + 4] = 2; /* whole 2 */
        CHECK(modrb_wire_head_dec(p, n, &h) == MODRB_WIRE_BAD);
    }

    /* Headers that don't fit one HEAD frame: NOROOM, the frame is taken back
     * and a FAIL 500 goes in its place (the app logs why). */
    big = calloc(1, half);
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_head_begin(&b, 200, 0);
    modrb_wire_pair_add(&b, "x-a", 3, big, half);
    modrb_wire_pair_add(&b, "x-b", 3, big, half); /* over MODRB_WIRE_MAX */
    CHECK(b.count == 1);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_NOROOM && b.len == 0);
    modrb_wire_fail_enc(&b, 500);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_FAIL, &n);
    CHECK(p != NULL);
    free(big);

    /* Exactly MODRB_WIRE_MAX of payload fits; a small buffer is NOROOM. */
    big = calloc(1, MODRB_WIRE_MAX);
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_head_begin(&b, 200, 0); /* 9 bytes of payload so far */
    modrb_wire_pair_add(&b, "", 0, big, MODRB_WIRE_MAX - 9 - 8);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK &&
          b.len == MODRB_WIRE_FRAME);
    modrb_wire_buf_init(&b, frame, 20);
    modrb_wire_head_begin(&b, 200, 0);
    modrb_wire_pair_add(&b, "x", 1, "y", 1);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_NOROOM && b.len == 0);
    free(big);

    /* Pairs only go into frames that have them. */
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_end_enc(&b, MODRB_WIRE_END_DONE);
    modrb_wire_pair_add(&b, "x", 1, "y", 1);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);

    group("HEAD: round trip, status and whole, headers over the limit -> FAIL "
          "500, buffer room",
          f, c);
}

static void test_small_frames(void) {
    int f = fails, c = checks;
    modrb_wire_buf_t b;
    const unsigned char *p;
    uint32_t n;
    modrb_wire_file_rc_t rc, rcd;
    modrb_wire_file_open_t fo;
    modrb_wire_log_t lg;
    uint32_t status;
    int how;

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_body_end_enc(&b);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK && b.len == 8);
    CHECK(payload_of(b.len, MODRB_WIRE_BODY_END, &n) != NULL && n == 0);

    rc.rc = 2;
    rc.status = 720002;
    rc.len = 0xFFFFFFFFFFull;
    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_file_rc_enc(&b, &rc);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_FILE_RC, &n);
    CHECK(p != NULL && modrb_wire_file_rc_dec(p, n, &rcd) == MODRB_WIRE_OK &&
          rcd.rc == 2 && rcd.status == 720002 && rcd.len == rc.len);
    if (p != NULL) {
        truncations(dec_file_rc, p, n);
    }

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_file_open_enc(&b, MODRB_WIRE_FILE_TO_PATH, "C:/x/a b.txt", 12);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_FILE_OPEN, &n);
    CHECK(p != NULL && modrb_wire_file_open_dec(p, n, &fo) == MODRB_WIRE_OK &&
          fo.origin == MODRB_WIRE_FILE_TO_PATH &&
          str_is(fo.path, "C:/x/a b.txt", 12));
    if (p != NULL) {
        truncations(dec_file_open, p, n);
        frame[MODRB_WIRE_HEADER] = 2; /* origin 2 */
        CHECK(modrb_wire_file_open_dec(p, n, &fo) == MODRB_WIRE_BAD);
    }
    modrb_wire_file_open_enc(&b, MODRB_WIRE_FILE_SENDFILE, "", 0); /* empty */
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);

    for (how = MODRB_WIRE_END_DONE; how <= MODRB_WIRE_END_FILE; how++) {
        int d;

        modrb_wire_buf_init(&b, frame, sizeof(frame));
        modrb_wire_end_enc(&b, how);
        CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
        p = payload_of(b.len, MODRB_WIRE_END, &n);
        CHECK(p != NULL && modrb_wire_end_dec(p, n, &d) == MODRB_WIRE_OK &&
              d == how);
        if (p != NULL && how == MODRB_WIRE_END_DONE) {
            truncations(dec_end, p, n);
        }
    }
    modrb_wire_end_enc(&b, 3);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_fail_enc(&b, 503);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_FAIL, &n);
    CHECK(p != NULL && modrb_wire_fail_dec(p, n, &status) == MODRB_WIRE_OK &&
          status == 503);
    if (p != NULL) {
        truncations(dec_fail, p, n);
    }
    modrb_wire_fail_enc(&b, 200);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);
    modrb_wire_fail_enc(&b, 600);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_log_enc(&b, 3, 0, "line\0with nul", 13);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK);
    p = payload_of(b.len, MODRB_WIRE_LOG, &n);
    CHECK(p != NULL && modrb_wire_log_dec(p, n, &lg) == MODRB_WIRE_OK &&
          lg.level == 3 && str_is(lg.text, "line\0with nul", 13));
    if (p != NULL) {
        truncations(dec_log, p, n);
    }
    modrb_wire_log_enc(&b, 16, 0, "x", 1);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_BAD);

    modrb_wire_buf_init(&b, frame, sizeof(frame));
    modrb_wire_working_enc(&b);
    CHECK(modrb_wire_frame_end(&b) == MODRB_WIRE_OK && b.len == 8);
    CHECK(payload_of(b.len, MODRB_WIRE_WORKING, &n) != NULL && n == 0);

    group("BODY_END, FILE_RC, FILE_OPEN, END, FAIL, LOG, WORKING: round trips, "
          "ranges, "
          "truncations",
          f, c);
}

/* --- order --------------------------------------------------------------- */

static unsigned char of[MODRB_WIRE_FRAME];

typedef struct {
    int type;
    const unsigned char *p;
    uint32_t n;
} ofr_t;

/* An encoded frame for the order checker, from a small buffer per call. */
static ofr_t mk(int type, uint64_t a, int whole_how) {
    static unsigned char bufs[32][256]; /* one per frame test_order makes */
    static int next;
    unsigned char *buf = bufs[next++ % 32];
    modrb_wire_buf_t b;
    ofr_t o;
    unsigned char token[MODRB_WIRE_TOKEN] = {0};

    modrb_wire_buf_init(&b, buf, 256);
    o.type = type;
    switch (type) {
    case MODRB_WIRE_HELLO:
        modrb_wire_hello_enc(&b, token);
        break;
    case MODRB_WIRE_REQUEST: {
        modrb_wire_request_t r;

        memset(&r, 0, sizeof(r));
        r.body_len = a;
        r.has_sendfile_roots = (uint8_t)whole_how;
        modrb_wire_request_begin(&b, &r);
        break;
    }
    case MODRB_WIRE_BODY_END:
        modrb_wire_body_end_enc(&b);
        break;
    case MODRB_WIRE_FILE_RC: {
        modrb_wire_file_rc_t f;

        f.rc = (uint32_t)a;
        f.status = 0;
        f.len = 10;
        modrb_wire_file_rc_enc(&b, &f);
        break;
    }
    case MODRB_WIRE_HEAD:
        modrb_wire_head_begin(&b, 200, whole_how);
        break;
    case MODRB_WIRE_FILE_OPEN:
        modrb_wire_file_open_enc(&b, MODRB_WIRE_FILE_SENDFILE, "/f", 2);
        break;
    case MODRB_WIRE_END:
        modrb_wire_end_enc(&b, whole_how);
        break;
    case MODRB_WIRE_FAIL:
        modrb_wire_fail_enc(&b, 500);
        break;
    case MODRB_WIRE_LOG:
        modrb_wire_log_enc(&b, 3, 0, "x", 1);
        break;
    case MODRB_WIRE_WORKING:
        modrb_wire_working_enc(&b);
        break;
    case MODRB_WIRE_BODY_IN:
    case MODRB_WIRE_BODY_OUT:
        /* A body frame's payload is the bytes: a bytes of zeros. */
        o.p = of;
        o.n = (uint32_t)a;
        return o;
    }
    modrb_wire_frame_end(&b);
    o.p = buf + MODRB_WIRE_HEADER;
    o.n = (uint32_t)(b.len - MODRB_WIRE_HEADER);
    return o;
}

/* Steps the frames; returns the index of the first refused one, -1 if all
 * pass. */
static int run(const ofr_t *fr, int count) {
    modrb_wire_order_t o;
    int i;

    modrb_wire_order_init(&o);
    for (i = 0; i < count; i++) {
        if (modrb_wire_order_step(&o, fr[i].type, fr[i].p, fr[i].n) !=
            MODRB_WIRE_OK) {
            return i;
        }
    }
    return -1;
}

#define RUN(...)                                                               \
    run((const ofr_t[]){__VA_ARGS__},                                          \
        (int)(sizeof((const ofr_t[]){__VA_ARGS__}) / sizeof(ofr_t)))

static void test_order(void) {
    int f = fails, c = checks;
    ofr_t hello = mk(MODRB_WIRE_HELLO, 0, 0);
    ofr_t req0 = mk(MODRB_WIRE_REQUEST, 0, 0);   /* no body, no roots */
    ofr_t req0r = mk(MODRB_WIRE_REQUEST, 0, 1);  /* no body, roots */
    ofr_t req10 = mk(MODRB_WIRE_REQUEST, 10, 0); /* 10 body bytes */
    ofr_t in4 = mk(MODRB_WIRE_BODY_IN, 4, 0);
    ofr_t in6 = mk(MODRB_WIRE_BODY_IN, 6, 0);
    ofr_t in0 = mk(MODRB_WIRE_BODY_IN, 0, 0);
    ofr_t bend = mk(MODRB_WIRE_BODY_END, 0, 0);
    ofr_t head0 = mk(MODRB_WIRE_HEAD, 0, 0); /* streamed */
    ofr_t head1 = mk(MODRB_WIRE_HEAD, 0, 1); /* whole */
    ofr_t out5 = mk(MODRB_WIRE_BODY_OUT, 5, 0);
    ofr_t out0 = mk(MODRB_WIRE_BODY_OUT, 0, 0);
    ofr_t done = mk(MODRB_WIRE_END, 0, MODRB_WIRE_END_DONE);
    ofr_t broken = mk(MODRB_WIRE_END, 0, MODRB_WIRE_END_BROKEN);
    ofr_t file = mk(MODRB_WIRE_END, 0, MODRB_WIRE_END_FILE);
    ofr_t fail = mk(MODRB_WIRE_FAIL, 0, 0);
    ofr_t log = mk(MODRB_WIRE_LOG, 0, 0);
    ofr_t fopen_ = mk(MODRB_WIRE_FILE_OPEN, 0, 0);
    ofr_t rc_ok = mk(MODRB_WIRE_FILE_RC, MODRB_WIRE_FILE_OPENED, 0);
    ofr_t rc_nf = mk(MODRB_WIRE_FILE_RC, 2, 0);
    ofr_t work = mk(MODRB_WIRE_WORKING, 0, 0);
    ofr_t work1 = work; /* with a payload */

    work1.p = of;
    work1.n = 1;

    /* Valid conversations. */
    CHECK(RUN(hello, req0, bend, head1, out5, done) == -1);
    CHECK(RUN(hello, req10, in4, in6, bend, log, head0, out5, log, out5,
              done) == -1);
    CHECK(RUN(hello, req0, bend, head0, out5, broken) == -1);
    CHECK(RUN(hello, req0, bend, fail) == -1);
    CHECK(RUN(hello, req0, bend, log, head0, done) == -1); /* flush, no data */
    CHECK(RUN(hello, req0r, bend, fopen_, rc_ok, head1, file) == -1);
    CHECK(RUN(hello, req0r, bend, fopen_, log, rc_nf, fail) == -1);
    CHECK(RUN(hello, req0r, bend, fopen_, rc_nf, head0, out5, done) == -1);
    CHECK(RUN(hello, req0, bend, work, fail) == -1);
    CHECK(RUN(hello, req0r, bend, log, work, log, fopen_, rc_ok, head1, file) ==
          -1);

    /* Refused, at the index given. */
    CHECK(RUN(req0) == 0); /* no HELLO */
    CHECK(RUN(hello, hello) == 1);
    CHECK(RUN(hello, req0, head0) == 2);              /* before BODY_END */
    CHECK(RUN(hello, req10, in4, bend) == 3);         /* body short */
    CHECK(RUN(hello, req10, in4, in6, in4) == 4);     /* body long */
    CHECK(RUN(hello, req10, in0) == 2);               /* empty BODY_IN */
    CHECK(RUN(hello, req0, bend, head0, head0) == 4); /* HEAD twice */
    CHECK(RUN(hello, req0, bend, out5) == 3);         /* BODY before HEAD */
    CHECK(RUN(hello, req0, bend, head0, out0) == 4);  /* empty BODY_OUT */
    CHECK(RUN(hello, req0, bend, rc_ok) == 3);        /* RC, no OPEN */
    CHECK(RUN(hello, req0, bend, fopen_) == 3);       /* OPEN, no roots */
    CHECK(RUN(hello, req0r, bend, fopen_, rc_ok, fopen_) == 5); /* OPEN twice */
    CHECK(RUN(hello, req0r, bend, fopen_, head1) == 4);         /* RC pending */
    CHECK(RUN(hello, req0r, bend, fopen_, fail) == 4);          /* RC pending */
    CHECK(RUN(hello, req0r, bend, fopen_, rc_nf, head1, file) ==
          6); /* not opened */
    CHECK(RUN(hello, req0r, bend, fopen_, rc_ok, head0, file) ==
          6); /* not whole */
    CHECK(RUN(hello, req0r, bend, fopen_, rc_ok, head1, out5, file) == 7);
    CHECK(RUN(hello, req0, bend, head1, broken) == 4); /* whole can't break */
    CHECK(RUN(hello, req0, bend, head0, fopen_) == 4); /* OPEN after HEAD */
    CHECK(RUN(hello, req0, bend, head0, fail) == 4);   /* FAIL after HEAD */
    CHECK(RUN(hello, req0, bend, fail, log) == 4);     /* after FAIL */
    CHECK(RUN(hello, req0, bend, head0, done, out5) == 5); /* after END */
    CHECK(RUN(hello, req0, log) == 2);                     /* LOG too early */
    CHECK(RUN(hello, req0, work) == 2);                    /* too early */
    CHECK(RUN(hello, req0, bend, work, work) == 4);        /* twice */
    CHECK(RUN(hello, req0, bend, work1) == 3);             /* not empty */
    CHECK(RUN(hello, req0r, bend, fopen_, work) == 4);     /* RC pending */
    CHECK(RUN(hello, req0, bend, head0, work) == 4);       /* after HEAD */
    CHECK(RUN(hello, req0, bend, fail, work) == 4);        /* after FAIL */

    group("order: valid conversations, and each misordered frame refused", f,
          c);
}

static void test_token(void) {
    int f = fails, c = checks;
    unsigned char a[MODRB_WIRE_TOKEN], b[MODRB_WIRE_TOKEN];
    int i;

    for (i = 0; i < MODRB_WIRE_TOKEN; i++) {
        a[i] = b[i] = (unsigned char)(0xA5 ^ i);
    }
    CHECK(modrb_wire_token_eq(a, b));
    b[0] ^= 1;
    CHECK(!modrb_wire_token_eq(a, b));
    b[0] ^= 1;
    b[MODRB_WIRE_TOKEN - 1] ^= 0x80;
    CHECK(!modrb_wire_token_eq(a, b));

    group("token: equal, first byte differs, last byte differs", f, c);
}

int main(void) {
    test_header();
    test_body();
    test_hello();
    test_request();
    test_head();
    test_small_frames();
    test_order();
    test_token();

    printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks,
           fails);

    return fails ? 1 : 0;
}
