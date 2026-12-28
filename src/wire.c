/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the wire between httpd and an app process (per-vhost apps,
 * finding 3): frame header, encoders, decoders and the order check. Plain
 * C99, no allocation: see wire.h. Numbers are big-endian; a string is a
 * 4-byte length and that many bytes.
 */

#include "wire.h"

#include <string.h> /* memcmp, memcpy */

static const unsigned char modrb_wire_magic[6] = {'m', 'o', 'd', 'r', 'b', 'w'};

static int modrb_wire_known(int type) {
    switch (type) {
    case MODRB_WIRE_HELLO:
    case MODRB_WIRE_REQUEST:
    case MODRB_WIRE_BODY_IN:
    case MODRB_WIRE_BODY_END:
    case MODRB_WIRE_FILE_RC:
    case MODRB_WIRE_HEAD:
    case MODRB_WIRE_FILE_OPEN:
    case MODRB_WIRE_BODY_OUT:
    case MODRB_WIRE_END:
    case MODRB_WIRE_FAIL:
    case MODRB_WIRE_LOG:
    case MODRB_WIRE_WORKING:
        return 1;
    default:
        return 0;
    }
}

static void modrb_wire_be32(unsigned char *o, uint32_t v) {
    o[0] = (unsigned char)(v >> 24);
    o[1] = (unsigned char)(v >> 16);
    o[2] = (unsigned char)(v >> 8);
    o[3] = (unsigned char)v;
}

static uint32_t modrb_wire_get32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

void modrb_wire_header_put(unsigned char out[MODRB_WIRE_HEADER], int type,
                           uint32_t len) {
    out[0] = (unsigned char)type;
    out[1] = 0; /* flags */
    out[2] = 0; /* reserved */
    out[3] = 0;
    modrb_wire_be32(out + 4, len);
}

int modrb_wire_header_get(const unsigned char in[MODRB_WIRE_HEADER], int *type,
                          uint32_t *len) {
    uint32_t n = modrb_wire_get32(in + 4);

    if (!modrb_wire_known(in[0]) || in[1] != 0 || in[2] != 0 || in[3] != 0 ||
        n > MODRB_WIRE_MAX) {
        return MODRB_WIRE_BAD;
    }

    *type = in[0];
    *len = n;

    return MODRB_WIRE_OK;
}

int modrb_wire_body_header(unsigned char out[MODRB_WIRE_HEADER], int type,
                           size_t n) {
    if ((type != MODRB_WIRE_BODY_IN && type != MODRB_WIRE_BODY_OUT) || n == 0 ||
        n > MODRB_WIRE_MAX) {
        return MODRB_WIRE_BAD;
    }

    modrb_wire_header_put(out, type, (uint32_t)n);

    return MODRB_WIRE_OK;
}

size_t modrb_wire_piece(size_t left) {
    return left > MODRB_WIRE_MAX ? MODRB_WIRE_MAX : left;
}

/* --- encoders ------------------------------------------------------------ */

void modrb_wire_buf_init(modrb_wire_buf_t *b, unsigned char *p, size_t cap) {
    b->p = p;
    b->cap = cap;
    b->len = 0;
    b->start = 0;
    b->count_at = 0;
    b->count = 0;
    b->err = MODRB_WIRE_OK;
}

static void modrb_wire_begin(modrb_wire_buf_t *b, int type) {
    b->start = b->len;
    b->count_at = 0;
    b->count = 0;
    b->err = MODRB_WIRE_OK;

    if (b->cap - b->len < MODRB_WIRE_HEADER) {
        b->err = MODRB_WIRE_NOROOM;
        return;
    }

    modrb_wire_header_put(b->p + b->len, type, 0);
    b->len += MODRB_WIRE_HEADER;
}

/* Room for n more payload bytes, in the buffer and under MODRB_WIRE_MAX. */
static int modrb_wire_room(modrb_wire_buf_t *b, size_t n) {
    size_t payload = b->len - b->start - MODRB_WIRE_HEADER;

    if (b->err != MODRB_WIRE_OK) {
        return 0;
    }

    if (n > b->cap - b->len || n > MODRB_WIRE_MAX - payload) {
        b->err = MODRB_WIRE_NOROOM;
        return 0;
    }

    return 1;
}

static void modrb_wire_put(modrb_wire_buf_t *b, const void *p, size_t n) {
    if (modrb_wire_room(b, n) && n > 0) {
        memcpy(b->p + b->len, p, n);
        b->len += n;
    }
}

static void modrb_wire_put8(modrb_wire_buf_t *b, unsigned v) {
    unsigned char c = (unsigned char)v;

    modrb_wire_put(b, &c, 1);
}

static void modrb_wire_put16(modrb_wire_buf_t *b, unsigned v) {
    unsigned char c[2];

    c[0] = (unsigned char)(v >> 8);
    c[1] = (unsigned char)v;
    modrb_wire_put(b, c, 2);
}

static void modrb_wire_put32(modrb_wire_buf_t *b, uint32_t v) {
    unsigned char c[4];

    modrb_wire_be32(c, v);
    modrb_wire_put(b, c, 4);
}

static void modrb_wire_put64(modrb_wire_buf_t *b, uint64_t v) {
    modrb_wire_put32(b, (uint32_t)(v >> 32));
    modrb_wire_put32(b, (uint32_t)v);
}

static void modrb_wire_putstr(modrb_wire_buf_t *b, const void *p, size_t n) {
    if (n > UINT32_MAX) {
        if (b->err == MODRB_WIRE_OK) {
            b->err = MODRB_WIRE_NOROOM;
        }
        return;
    }

    modrb_wire_put32(b, (uint32_t)n);
    modrb_wire_put(b, p, n);
}

static void modrb_wire_putview(modrb_wire_buf_t *b, modrb_wire_str_t s) {
    modrb_wire_putstr(b, s.p, s.n);
}

static void modrb_wire_bad(modrb_wire_buf_t *b) {
    if (b->err == MODRB_WIRE_OK) {
        b->err = MODRB_WIRE_BAD;
    }
}

/* The frame's length, and its pair count if it has one. A frame that failed
 * is taken back out of the buffer, so the caller can put another (FAIL, for
 * headers too big for one HEAD) in its place. */
int modrb_wire_frame_end(modrb_wire_buf_t *b) {
    int err = b->err;

    if (err != MODRB_WIRE_OK) {
        b->len = b->start;
    } else {
        modrb_wire_be32(b->p + b->start + 4,
                        (uint32_t)(b->len - b->start - MODRB_WIRE_HEADER));

        if (b->count_at != 0) {
            modrb_wire_be32(b->p + b->count_at, b->count);
        }
    }

    b->count_at = 0;
    b->count = 0;
    b->err = MODRB_WIRE_OK;

    return err;
}

void modrb_wire_hello_enc(modrb_wire_buf_t *b,
                          const unsigned char token[MODRB_WIRE_TOKEN]) {
    modrb_wire_begin(b, MODRB_WIRE_HELLO);
    modrb_wire_put(b, modrb_wire_magic, sizeof(modrb_wire_magic));
    modrb_wire_put16(b, MODRB_WIRE_VERSION);
    modrb_wire_put(b, token, MODRB_WIRE_TOKEN);
}

/* The pair count's place, filled in by modrb_wire_frame_end. */
static void modrb_wire_count_here(modrb_wire_buf_t *b) {
    if (modrb_wire_room(b, 4)) {
        b->count_at = b->len;
    }

    modrb_wire_put32(b, 0);
}

void modrb_wire_request_begin(modrb_wire_buf_t *b,
                              const modrb_wire_request_t *r) {
    modrb_wire_begin(b, MODRB_WIRE_REQUEST);

    if (r->has_sendfile_roots > 1 ||
        r->input_memory > MODRB_WIRE_INPUT_MEMORY_MAX) {
        modrb_wire_bad(b);
    }

    modrb_wire_put32(b, r->timeout);
    modrb_wire_put32(b, r->idle_timeout);
    modrb_wire_put8(b, r->has_sendfile_roots);
    modrb_wire_put64(b, r->body_len);
    modrb_wire_put64(b, r->held_us);
    modrb_wire_put64(b, r->input_memory);
    modrb_wire_putview(b, r->what);
    modrb_wire_putview(b, r->method);
    modrb_wire_putview(b, r->script_name);
    modrb_wire_putview(b, r->path_info);
    modrb_wire_putview(b, r->query);
    modrb_wire_putview(b, r->server_name);
    modrb_wire_putview(b, r->server_port);
    modrb_wire_putview(b, r->protocol);
    modrb_wire_putview(b, r->remote_addr);
    modrb_wire_putview(b, r->url_scheme);
    modrb_wire_count_here(b);
}

void modrb_wire_head_begin(modrb_wire_buf_t *b, uint32_t status, int whole) {
    modrb_wire_begin(b, MODRB_WIRE_HEAD);

    if (status < 100 || status > 999 || (whole != 0 && whole != 1)) {
        modrb_wire_bad(b);
    }

    modrb_wire_put32(b, status);
    modrb_wire_put8(b, (unsigned)whole);
    modrb_wire_count_here(b);
}

void modrb_wire_pair_add(modrb_wire_buf_t *b, const void *name, size_t nlen,
                         const void *value, size_t vlen) {
    if (b->count_at == 0 && b->err == MODRB_WIRE_OK) {
        modrb_wire_bad(b); /* not a frame with pairs */
    }

    modrb_wire_putstr(b, name, nlen);
    modrb_wire_putstr(b, value, vlen);

    if (b->err == MODRB_WIRE_OK) {
        b->count++;
    }
}

void modrb_wire_body_end_enc(modrb_wire_buf_t *b) {
    modrb_wire_begin(b, MODRB_WIRE_BODY_END);
}

void modrb_wire_file_rc_enc(modrb_wire_buf_t *b,
                            const modrb_wire_file_rc_t *f) {
    modrb_wire_begin(b, MODRB_WIRE_FILE_RC);
    modrb_wire_put32(b, f->rc);
    modrb_wire_put32(b, f->status);
    modrb_wire_put64(b, f->len);
}

void modrb_wire_file_open_enc(modrb_wire_buf_t *b, int origin, const void *path,
                              size_t n) {
    modrb_wire_begin(b, MODRB_WIRE_FILE_OPEN);

    if ((origin != MODRB_WIRE_FILE_SENDFILE &&
         origin != MODRB_WIRE_FILE_TO_PATH) ||
        n == 0) {
        modrb_wire_bad(b);
    }

    modrb_wire_put8(b, (unsigned)origin);
    modrb_wire_putstr(b, path, n);
}

void modrb_wire_end_enc(modrb_wire_buf_t *b, int how) {
    modrb_wire_begin(b, MODRB_WIRE_END);

    if (how < MODRB_WIRE_END_DONE || how > MODRB_WIRE_END_FILE) {
        modrb_wire_bad(b);
    }

    modrb_wire_put8(b, (unsigned)how);
}

void modrb_wire_fail_enc(modrb_wire_buf_t *b, uint32_t status) {
    modrb_wire_begin(b, MODRB_WIRE_FAIL);

    if (status < 400 || status > 599) {
        modrb_wire_bad(b);
    }

    modrb_wire_put32(b, status);
}

void modrb_wire_log_enc(modrb_wire_buf_t *b, int level, uint32_t status,
                        const void *text, size_t n) {
    modrb_wire_begin(b, MODRB_WIRE_LOG);

    if (level < 0 || level > 15) {
        modrb_wire_bad(b);
    }

    modrb_wire_put8(b, (unsigned)level);
    modrb_wire_put32(b, status);
    modrb_wire_putstr(b, text, n);
}

void modrb_wire_working_enc(modrb_wire_buf_t *b) {
    modrb_wire_begin(b, MODRB_WIRE_WORKING);
}

/* --- decoders ------------------------------------------------------------ */

typedef struct {
    const unsigned char *p;
    const unsigned char *end;
    int bad;
} modrb_wire_rd_t;

static void modrb_wire_rd_init(modrb_wire_rd_t *r, const unsigned char *p,
                               uint32_t n) {
    r->p = p;
    r->end = p + n;
    r->bad = 0;
}

static const unsigned char *modrb_wire_take(modrb_wire_rd_t *r, uint32_t n) {
    const unsigned char *at = r->p;

    if (r->bad || n > (size_t)(r->end - r->p)) {
        r->bad = 1;
        return NULL;
    }

    r->p += n;

    return at;
}

static unsigned modrb_wire_get8(modrb_wire_rd_t *r) {
    const unsigned char *p = modrb_wire_take(r, 1);

    return p != NULL ? p[0] : 0;
}

static unsigned modrb_wire_get16(modrb_wire_rd_t *r) {
    const unsigned char *p = modrb_wire_take(r, 2);

    return p != NULL ? ((unsigned)p[0] << 8) | p[1] : 0;
}

static uint32_t modrb_wire_get32r(modrb_wire_rd_t *r) {
    const unsigned char *p = modrb_wire_take(r, 4);

    return p != NULL ? modrb_wire_get32(p) : 0;
}

static uint64_t modrb_wire_get64(modrb_wire_rd_t *r) {
    uint64_t hi = modrb_wire_get32r(r);

    return (hi << 32) | modrb_wire_get32r(r);
}

static modrb_wire_str_t modrb_wire_getstr(modrb_wire_rd_t *r) {
    modrb_wire_str_t s;

    s.n = modrb_wire_get32r(r);
    s.p = modrb_wire_take(r, s.n);

    if (s.p == NULL) {
        s.n = 0;
    }

    return s;
}

/* A pair count, then that many pairs, all checked now. */
static void modrb_wire_getpairs(modrb_wire_rd_t *r, uint32_t *count,
                                modrb_wire_pairs_t *pairs) {
    uint32_t i;

    *count = modrb_wire_get32r(r);
    pairs->p = r->p;
    pairs->left = *count;

    for (i = 0; i < *count && !r->bad; i++) {
        (void)modrb_wire_getstr(r);
        (void)modrb_wire_getstr(r);
    }
}

/* The whole payload read, nothing left over. */
static int modrb_wire_done(const modrb_wire_rd_t *r) {
    return !r->bad && r->p == r->end ? MODRB_WIRE_OK : MODRB_WIRE_BAD;
}

int modrb_wire_hello_dec(const unsigned char *p, uint32_t n,
                         modrb_wire_hello_t *out) {
    modrb_wire_rd_t r;
    const unsigned char *magic;

    modrb_wire_rd_init(&r, p, n);
    magic = modrb_wire_take(&r, sizeof(modrb_wire_magic));
    out->version = (uint16_t)modrb_wire_get16(&r);
    out->token = modrb_wire_take(&r, MODRB_WIRE_TOKEN);

    if (magic == NULL ||
        memcmp(magic, modrb_wire_magic, sizeof(modrb_wire_magic)) != 0 ||
        out->version != MODRB_WIRE_VERSION) {
        return MODRB_WIRE_BAD;
    }

    return modrb_wire_done(&r);
}

int modrb_wire_request_dec(const unsigned char *p, uint32_t n,
                           modrb_wire_request_t *out) {
    modrb_wire_rd_t r;

    modrb_wire_rd_init(&r, p, n);
    out->timeout = modrb_wire_get32r(&r);
    out->idle_timeout = modrb_wire_get32r(&r);
    out->has_sendfile_roots = (uint8_t)modrb_wire_get8(&r);
    out->body_len = modrb_wire_get64(&r);
    out->held_us = modrb_wire_get64(&r);
    out->input_memory = modrb_wire_get64(&r);
    out->what = modrb_wire_getstr(&r);
    out->method = modrb_wire_getstr(&r);
    out->script_name = modrb_wire_getstr(&r);
    out->path_info = modrb_wire_getstr(&r);
    out->query = modrb_wire_getstr(&r);
    out->server_name = modrb_wire_getstr(&r);
    out->server_port = modrb_wire_getstr(&r);
    out->protocol = modrb_wire_getstr(&r);
    out->remote_addr = modrb_wire_getstr(&r);
    out->url_scheme = modrb_wire_getstr(&r);
    modrb_wire_getpairs(&r, &out->nvars, &out->vars);

    if (out->has_sendfile_roots > 1 ||
        out->input_memory > MODRB_WIRE_INPUT_MEMORY_MAX) {
        return MODRB_WIRE_BAD;
    }

    return modrb_wire_done(&r);
}

int modrb_wire_file_rc_dec(const unsigned char *p, uint32_t n,
                           modrb_wire_file_rc_t *out) {
    modrb_wire_rd_t r;

    modrb_wire_rd_init(&r, p, n);
    out->rc = modrb_wire_get32r(&r);
    out->status = modrb_wire_get32r(&r);
    out->len = modrb_wire_get64(&r);

    return modrb_wire_done(&r);
}

int modrb_wire_head_dec(const unsigned char *p, uint32_t n,
                        modrb_wire_head_t *out) {
    modrb_wire_rd_t r;

    modrb_wire_rd_init(&r, p, n);
    out->status = modrb_wire_get32r(&r);
    out->whole = (uint8_t)modrb_wire_get8(&r);
    modrb_wire_getpairs(&r, &out->nheaders, &out->headers);

    if (out->status < 100 || out->status > 999 || out->whole > 1) {
        return MODRB_WIRE_BAD;
    }

    return modrb_wire_done(&r);
}

int modrb_wire_file_open_dec(const unsigned char *p, uint32_t n,
                             modrb_wire_file_open_t *out) {
    modrb_wire_rd_t r;

    modrb_wire_rd_init(&r, p, n);
    out->origin = (uint8_t)modrb_wire_get8(&r);
    out->path = modrb_wire_getstr(&r);

    if (out->origin > MODRB_WIRE_FILE_TO_PATH || out->path.n == 0) {
        return MODRB_WIRE_BAD;
    }

    return modrb_wire_done(&r);
}

int modrb_wire_end_dec(const unsigned char *p, uint32_t n, int *how) {
    modrb_wire_rd_t r;

    modrb_wire_rd_init(&r, p, n);
    *how = (int)modrb_wire_get8(&r);

    if (*how > MODRB_WIRE_END_FILE) {
        return MODRB_WIRE_BAD;
    }

    return modrb_wire_done(&r);
}

int modrb_wire_fail_dec(const unsigned char *p, uint32_t n, uint32_t *status) {
    modrb_wire_rd_t r;

    modrb_wire_rd_init(&r, p, n);
    *status = modrb_wire_get32r(&r);

    if (*status < 400 || *status > 599) {
        return MODRB_WIRE_BAD;
    }

    return modrb_wire_done(&r);
}

int modrb_wire_log_dec(const unsigned char *p, uint32_t n,
                       modrb_wire_log_t *out) {
    modrb_wire_rd_t r;

    modrb_wire_rd_init(&r, p, n);
    out->level = (uint8_t)modrb_wire_get8(&r);
    out->status = modrb_wire_get32r(&r);
    out->text = modrb_wire_getstr(&r);

    if (out->level > 15) {
        return MODRB_WIRE_BAD;
    }

    return modrb_wire_done(&r);
}

int modrb_wire_pair_next(modrb_wire_pairs_t *it, modrb_wire_str_t *name,
                         modrb_wire_str_t *value) {
    if (it->left == 0) {
        return 0;
    }

    /* The decoder checked every pair, so these reads stay in the frame. */
    name->n = modrb_wire_get32(it->p);
    name->p = it->p + 4;
    it->p = name->p + name->n;
    value->n = modrb_wire_get32(it->p);
    value->p = it->p + 4;
    it->p = value->p + value->n;
    it->left--;

    return 1;
}

int modrb_wire_token_eq(const unsigned char a[MODRB_WIRE_TOKEN],
                        const unsigned char b[MODRB_WIRE_TOKEN]) {
    volatile unsigned char d = 0;
    int i;

    for (i = 0; i < MODRB_WIRE_TOKEN; i++) {
        d = (unsigned char)(d | (a[i] ^ b[i]));
    }

    return d == 0;
}

/* --- order --------------------------------------------------------------- */

enum {
    MODRB_WIRE_P_HELLO = 0, /* expecting HELLO */
    MODRB_WIRE_P_REQUEST,   /* expecting REQUEST */
    MODRB_WIRE_P_BODY,      /* BODY_IN until the body length, then BODY_END */
    MODRB_WIRE_P_APP,       /* the app's turn, before HEAD */
    MODRB_WIRE_P_HEAD,      /* after HEAD */
    MODRB_WIRE_P_DONE       /* after FAIL or END: nothing more */
};

void modrb_wire_order_init(modrb_wire_order_t *o) {
    memset(o, 0, sizeof(*o));
    o->phase = MODRB_WIRE_P_HELLO;
}

int modrb_wire_order_step(modrb_wire_order_t *o, int type,
                          const unsigned char *p, uint32_t n) {
    switch (type) {
    case MODRB_WIRE_HELLO:
        if (o->phase != MODRB_WIRE_P_HELLO) {
            return MODRB_WIRE_BAD;
        }
        o->phase = MODRB_WIRE_P_REQUEST;
        return MODRB_WIRE_OK;

    case MODRB_WIRE_REQUEST: {
        modrb_wire_request_t r;

        if (o->phase != MODRB_WIRE_P_REQUEST ||
            modrb_wire_request_dec(p, n, &r) != MODRB_WIRE_OK) {
            return MODRB_WIRE_BAD;
        }
        o->roots = r.has_sendfile_roots;
        o->body_left = r.body_len;
        o->phase = MODRB_WIRE_P_BODY;
        return MODRB_WIRE_OK;
    }

    case MODRB_WIRE_BODY_IN:
        if (o->phase != MODRB_WIRE_P_BODY || n == 0 || n > o->body_left) {
            return MODRB_WIRE_BAD;
        }
        o->body_left -= n;
        return MODRB_WIRE_OK;

    case MODRB_WIRE_BODY_END:
        if (o->phase != MODRB_WIRE_P_BODY || o->body_left != 0 || n != 0) {
            return MODRB_WIRE_BAD;
        }
        o->phase = MODRB_WIRE_P_APP;
        return MODRB_WIRE_OK;

    case MODRB_WIRE_LOG:
        return o->phase == MODRB_WIRE_P_APP || o->phase == MODRB_WIRE_P_HEAD
                   ? MODRB_WIRE_OK
                   : MODRB_WIRE_BAD;

    case MODRB_WIRE_WORKING:
        if (o->phase != MODRB_WIRE_P_APP || o->file_pending || o->working ||
            n != 0) {
            return MODRB_WIRE_BAD;
        }
        o->working = 1;
        return MODRB_WIRE_OK;

    case MODRB_WIRE_FILE_OPEN:
        if (o->phase != MODRB_WIRE_P_APP || !o->roots || o->file_asked) {
            return MODRB_WIRE_BAD;
        }
        o->file_asked = 1;
        o->file_pending = 1;
        return MODRB_WIRE_OK;

    case MODRB_WIRE_FILE_RC: {
        modrb_wire_file_rc_t f;

        if (o->phase != MODRB_WIRE_P_APP || !o->file_pending ||
            modrb_wire_file_rc_dec(p, n, &f) != MODRB_WIRE_OK) {
            return MODRB_WIRE_BAD;
        }
        o->file_pending = 0;
        o->file_opened = f.rc == MODRB_WIRE_FILE_OPENED;
        return MODRB_WIRE_OK;
    }

    case MODRB_WIRE_FAIL:
        if (o->phase != MODRB_WIRE_P_APP || o->file_pending) {
            return MODRB_WIRE_BAD;
        }
        o->phase = MODRB_WIRE_P_DONE;
        return MODRB_WIRE_OK;

    case MODRB_WIRE_HEAD: {
        modrb_wire_head_t h;

        if (o->phase != MODRB_WIRE_P_APP || o->file_pending ||
            modrb_wire_head_dec(p, n, &h) != MODRB_WIRE_OK) {
            return MODRB_WIRE_BAD;
        }
        o->whole = h.whole;
        o->phase = MODRB_WIRE_P_HEAD;
        return MODRB_WIRE_OK;
    }

    case MODRB_WIRE_BODY_OUT:
        if (o->phase != MODRB_WIRE_P_HEAD || n == 0) {
            return MODRB_WIRE_BAD;
        }
        o->body_out = 1;
        return MODRB_WIRE_OK;

    case MODRB_WIRE_END: {
        int how;

        if (o->phase != MODRB_WIRE_P_HEAD ||
            modrb_wire_end_dec(p, n, &how) != MODRB_WIRE_OK) {
            return MODRB_WIRE_BAD;
        }
        /* A body sent whole can't fail after the commit (it fails before,
         * with FAIL); a file is a whole body, from an opened file, with no
         * bytes of the app's own. */
        if ((how == MODRB_WIRE_END_BROKEN && o->whole) ||
            (how == MODRB_WIRE_END_FILE &&
             (!o->whole || !o->file_opened || o->body_out))) {
            return MODRB_WIRE_BAD;
        }
        o->phase = MODRB_WIRE_P_DONE;
        return MODRB_WIRE_OK;
    }

    default:
        return MODRB_WIRE_BAD;
    }
}
