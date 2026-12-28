/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the wire between httpd and an app process (per-vhost apps,
 * finding 3): the frames, their codec and the order they come in. Plain
 * C99: no APR, no httpd, no Ruby, no allocation, so the same file builds
 * into the module and into the app process. Decoders return views into the
 * frame they were given (pointer and length, not NUL-terminated). The
 * format and its rules are in the vault's "mod_rb wire protocol" page.
 */

#ifndef MODRB_WIRE_H
#define MODRB_WIRE_H

#include <stddef.h>
#include <stdint.h>

#define MODRB_WIRE_VERSION 2
#define MODRB_WIRE_HEADER 8            /* bytes before every payload */
#define MODRB_WIRE_MAX (1024u * 1024u) /* the largest payload */
#define MODRB_WIRE_TOKEN 32            /* HELLO's token, in bytes */
#define MODRB_WIRE_FRAME (MODRB_WIRE_HEADER + MODRB_WIRE_MAX)
#define MODRB_WIRE_STRLEN 4 /* bytes of a string's length, before it */
/* REQUEST's input_memory, at most: RubyInputMemory's own limit. */
#define MODRB_WIRE_INPUT_MEMORY_MAX (1024u * 1024u * 1024u)
/* HELLO's payload: the magic, the version and the token. */
#define MODRB_WIRE_HELLO_LEN (6 + 2 + MODRB_WIRE_TOKEN)

/* Results. */
enum { MODRB_WIRE_OK = 0, MODRB_WIRE_BAD = -1, MODRB_WIRE_NOROOM = -2 };

/* Frame types: httpd to the app process, then the app process to httpd. */
enum {
    MODRB_WIRE_HELLO = 1,
    MODRB_WIRE_REQUEST = 2,
    MODRB_WIRE_BODY_IN = 3,
    MODRB_WIRE_BODY_END = 4,
    MODRB_WIRE_FILE_RC = 5,
    MODRB_WIRE_HEAD = 16,
    MODRB_WIRE_FILE_OPEN = 17,
    MODRB_WIRE_BODY_OUT = 18,
    MODRB_WIRE_END = 19,
    MODRB_WIRE_FAIL = 20,
    MODRB_WIRE_LOG = 21,
    /* RubyTimeout is over and a worker still has the request: httpd, which
     * would give up soon, goes on waiting. Empty; at most once, before HEAD. */
    MODRB_WIRE_WORKING = 22
};

/* END's how. */
enum {
    MODRB_WIRE_END_DONE = 0,   /* the body is complete */
    MODRB_WIRE_END_BROKEN = 1, /* the app failed after the commit */
    MODRB_WIRE_END_FILE = 2    /* the body is the file httpd opened */
};

/* FILE_OPEN's origin. */
enum { MODRB_WIRE_FILE_SENDFILE = 0, MODRB_WIRE_FILE_TO_PATH = 1 };

/* FILE_RC's rc for an opened file (modrb_file_rc_t's MODRB_FILE_OK). */
#define MODRB_WIRE_FILE_OPENED 0

typedef struct {
    const unsigned char *p;
    uint32_t n;
} modrb_wire_str_t;

/* name/value pairs, walked with modrb_wire_pair_next; the decoder has
 * checked every pair already. */
typedef struct {
    const unsigned char *p;
    uint32_t left;
} modrb_wire_pairs_t;

/* An encoder's output: the caller's buffer (cap bytes, MODRB_WIRE_FRAME is
 * enough for any frame). A failed put leaves err set and is reported by
 * modrb_wire_frame_end. */
typedef struct {
    unsigned char *p;
    size_t cap;
    size_t len;
    size_t start;    /* where the open frame begins */
    size_t count_at; /* where its pair count is, 0 if none */
    uint32_t count;
    int err;
} modrb_wire_buf_t;

typedef struct {
    uint16_t version;
    const unsigned char *token; /* MODRB_WIRE_TOKEN bytes */
} modrb_wire_hello_t;

typedef struct {
    uint32_t timeout;      /* RubyTimeout, s (0: no limit) */
    uint32_t idle_timeout; /* RubyIdleTimeout, s, resolved */
    uint8_t has_sendfile_roots;
    uint64_t body_len;     /* BODY_IN bytes to come */
    uint64_t held_us;      /* from httpd having the whole body to this frame */
    uint64_t input_memory; /* RubyInputMemory: a longer body is spooled */
    modrb_wire_str_t what, method, script_name, path_info, query, server_name,
        server_port, protocol, remote_addr, url_scheme;
    uint32_t nvars;
    modrb_wire_pairs_t vars;
} modrb_wire_request_t;

typedef struct {
    uint32_t rc;     /* MODRB_WIRE_FILE_OPENED or modrb_file_rc_t's reason */
    uint32_t status; /* the apr_status_t of the open */
    uint64_t len;    /* the file's length when opened */
} modrb_wire_file_rc_t;

typedef struct {
    uint32_t status; /* 100-999 */
    uint8_t whole;   /* 1: the whole body follows, then END (Content-Length) */
    uint32_t nheaders;
    modrb_wire_pairs_t headers;
} modrb_wire_head_t;

typedef struct {
    uint8_t origin;
    modrb_wire_str_t path;
} modrb_wire_file_open_t;

typedef struct {
    uint8_t level;   /* an APLOG_* level, 0-15 */
    uint32_t status; /* an apr_status_t, 0 if none */
    modrb_wire_str_t text;
} modrb_wire_log_t;

/* The frame header. get checks the type, the zero flags and reserved bytes
 * and the length limit. */
void modrb_wire_header_put(unsigned char out[MODRB_WIRE_HEADER], int type,
                           uint32_t len);
int modrb_wire_header_get(const unsigned char in[MODRB_WIRE_HEADER], int *type,
                          uint32_t *len);

/* Body frames carry the caller's bytes as they are: put the header, then
 * write the bytes. A chunk over MODRB_WIRE_MAX goes in several frames, each
 * of modrb_wire_piece(what is left) bytes. */
int modrb_wire_body_header(unsigned char out[MODRB_WIRE_HEADER], int type,
                           size_t n);
size_t modrb_wire_piece(size_t left);

/* Encoders. One frame at a time: begin, the frame's puts, end. end returns
 * MODRB_WIRE_NOROOM if the frame didn't fit the buffer or MODRB_WIRE_MAX
 * (headers too big for one HEAD frame, for example). */
void modrb_wire_buf_init(modrb_wire_buf_t *b, unsigned char *p, size_t cap);
int modrb_wire_frame_end(modrb_wire_buf_t *b);

void modrb_wire_hello_enc(modrb_wire_buf_t *b,
                          const unsigned char token[MODRB_WIRE_TOKEN]);
void modrb_wire_request_begin(modrb_wire_buf_t *b,
                              const modrb_wire_request_t *r);
void modrb_wire_head_begin(modrb_wire_buf_t *b, uint32_t status, int whole);
void modrb_wire_pair_add(modrb_wire_buf_t *b, const void *name, size_t nlen,
                         const void *value, size_t vlen);
void modrb_wire_body_end_enc(modrb_wire_buf_t *b);
void modrb_wire_file_rc_enc(modrb_wire_buf_t *b, const modrb_wire_file_rc_t *f);
void modrb_wire_file_open_enc(modrb_wire_buf_t *b, int origin, const void *path,
                              size_t n);
void modrb_wire_end_enc(modrb_wire_buf_t *b, int how);
void modrb_wire_fail_enc(modrb_wire_buf_t *b, uint32_t status);
void modrb_wire_log_enc(modrb_wire_buf_t *b, int level, uint32_t status,
                        const void *text, size_t n);
void modrb_wire_working_enc(modrb_wire_buf_t *b);

/* Decoders: the payload of a frame whose header said this type. */
int modrb_wire_hello_dec(const unsigned char *p, uint32_t n,
                         modrb_wire_hello_t *out);
int modrb_wire_request_dec(const unsigned char *p, uint32_t n,
                           modrb_wire_request_t *out);
int modrb_wire_file_rc_dec(const unsigned char *p, uint32_t n,
                           modrb_wire_file_rc_t *out);
int modrb_wire_head_dec(const unsigned char *p, uint32_t n,
                        modrb_wire_head_t *out);
int modrb_wire_file_open_dec(const unsigned char *p, uint32_t n,
                             modrb_wire_file_open_t *out);
int modrb_wire_end_dec(const unsigned char *p, uint32_t n, int *how);
int modrb_wire_fail_dec(const unsigned char *p, uint32_t n, uint32_t *status);
int modrb_wire_log_dec(const unsigned char *p, uint32_t n,
                       modrb_wire_log_t *out);

/* The next pair, 0 when there are none left. */
int modrb_wire_pair_next(modrb_wire_pairs_t *it, modrb_wire_str_t *name,
                         modrb_wire_str_t *value);

/* Equal tokens, in time that doesn't depend on where they differ. */
int modrb_wire_token_eq(const unsigned char a[MODRB_WIRE_TOKEN],
                        const unsigned char b[MODRB_WIRE_TOKEN]);

/*
 * The order of one connection's frames, both directions: each side steps
 * every frame it sends and every frame it receives, with the frame's
 * payload (already decoded without error). A frame out of order is
 * MODRB_WIRE_BAD and the connection is closed.
 */
typedef struct {
    int phase;
    int roots;          /* REQUEST's has_sendfile_roots */
    uint64_t body_left; /* BODY_IN bytes still to come */
    int file_pending;   /* FILE_OPEN sent, FILE_RC not yet back */
    int file_asked;     /* the one FILE_OPEN was sent */
    int file_opened;    /* FILE_RC said opened */
    int whole;          /* HEAD's whole */
    int body_out;       /* a BODY_OUT came after HEAD */
    int working;        /* the one WORKING was sent */
} modrb_wire_order_t;

void modrb_wire_order_init(modrb_wire_order_t *o);
int modrb_wire_order_step(modrb_wire_order_t *o, int type,
                          const unsigned char *p, uint32_t n);

#endif /* MODRB_WIRE_H */
