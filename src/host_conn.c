/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - one connection of the app process (per-vhost apps F4b): read the
 * frames httpd sends (HELLO, REQUEST, BODY_IN, BODY_END, FILE_RC), feed the
 * request queue and chunk channel in req_queue.c unchanged, and send the
 * response frames back (HEAD, FILE_OPEN, BODY_OUT, END, FAIL, LOG, WORKING).
 * One request per connection; after END or FAIL this thread closes. This thread
 * is the only one that writes to its socket. Plain C with the core; no Ruby, no
 * httpd.
 */

#include "host.h"

#include <stdio.h>  /* snprintf */
#include <stdlib.h> /* malloc, free */
#include <string.h> /* memcpy, strlen, memchr */

/* Every frame read on this connection is bounded, and every write but the
 * response body's, so a peer that goes silent cannot hold this thread forever.
 * The body writes are deliberately unbounded - a slow client is httpd's
 * Timeout's business - and the app's run time is waited for on req->cond. */
#define HOST_SOCK_TIMEOUT_MS 60000

/* How long after RubyTimeout a request that a worker still has is reported to
 * httpd (WORKING). By then an ordinary timeout has been answered; httpd gives
 * up 5 s after RubyTimeout if it has heard nothing. */
#define HOST_WORKING_AFTER apr_time_from_sec(1)

/* Read exactly want bytes into buf. 0 on success, else HOST_SOCK_*. */
static int conn_read(host_conn_t *c, void *buf, size_t want, size_t *got) {
    return host_sock_read(&c->sock, buf, want, got);
}

static int conn_write(host_conn_t *c, const void *buf, size_t want) {
    return host_sock_write(&c->sock, buf, want);
}

/* A frame buffer: one for the frames read, one for those sent. From malloc,
 * so that one that can't be had fails the request and not the process. */
typedef struct {
    unsigned char *p;
    size_t cap;
} conn_buf_t;

/* Make b hold need bytes, which the caller has checked against the limit. The
 * frame header in it is kept, nothing else. Returns 0, or -1 with b as it was
 * when there is no memory. */
static int conn_buf_room(conn_buf_t *b, size_t need) {
    unsigned char *p;

    if (need <= b->cap) {
        return 0;
    }
    p = malloc(need);
    if (p == NULL) {
        return -1;
    }
    if (b->p != NULL) {
        memcpy(p, b->p, MODRB_WIRE_HEADER);
        free(b->p);
    }
    b->p = p;
    b->cap = need;
    return 0;
}

/* conn_read_frame: no memory for the payload, which is still unread; *type and
 * *len are set. Apart from HOST_SOCK_*. */
#define CONN_NO_MEMORY (-100)

/*
 * Read one frame into buf: the 8-byte header, then the payload, for which buf
 * grows if it must. A payload over max is refused from its header, before
 * anything is allocated or read for it (the header check has the limit for
 * every frame, MODRB_WIRE_MAX). Returns the frame type, or a negative
 * HOST_SOCK_* on a read error or a closed peer, -1 for a bad header, or
 * CONN_NO_MEMORY. *payload points at buf+8.
 */
static int conn_read_frame(host_conn_t *c, conn_buf_t *b, uint32_t max,
                           int *type, const unsigned char **payload,
                           uint32_t *len) {
    unsigned char *buf = b->p;
    size_t got;
    int rc;

    /* Initialize the outputs: every return below the final success returns
     * without setting them, so a caller that misreads the return can never
     * decode an unset payload. */
    *type = 0;
    *payload = NULL;
    *len = 0;
    rc = conn_read(c, buf, MODRB_WIRE_HEADER, &got);

    if (rc != HOST_SOCK_OK || got != MODRB_WIRE_HEADER) {
        return rc == HOST_SOCK_OK ? -1 : rc;
    }
    if (modrb_wire_header_get(buf, type, len) != MODRB_WIRE_OK || *len > max) {
        return -1;
    }
    if (conn_buf_room(b, MODRB_WIRE_HEADER + (size_t)*len) != 0) {
        return CONN_NO_MEMORY;
    }
    buf = b->p;
    if (*len > 0) {
        rc = conn_read(c, buf + MODRB_WIRE_HEADER, *len, &got);
        if (rc != HOST_SOCK_OK || got != *len) {
            return rc == HOST_SOCK_OK ? -1 : rc;
        }
    }
    *payload = buf + MODRB_WIRE_HEADER;
    return *type;
}

/* Read a payload of len bytes and drop it. Returns 0, or a HOST_SOCK_*. */
static int conn_skip(host_conn_t *c, conn_buf_t *b, uint32_t len) {
    while (len > 0) {
        size_t n = len < b->cap ? len : b->cap;
        size_t got;
        int rc = conn_read(c, b->p, n, &got);

        if (rc != HOST_SOCK_OK) {
            return rc;
        }
        len -= (uint32_t)n;
    }
    return 0;
}

/* Send one already-encoded, already-stepped frame (b.len bytes from b.p). */
static int conn_send_buf(host_conn_t *c, modrb_wire_buf_t *b) {
    return conn_write(c, b->p, b->len) == HOST_SOCK_OK ? 0 : -1;
}

/*
 * Step the connection's order checker with a frame this side sends or receives.
 * A frame out of order is a protocol error; the caller closes.
 */
static int conn_step(modrb_wire_order_t *order, int type,
                     const unsigned char *payload, uint32_t len) {
    return modrb_wire_order_step(order, type, payload, len) == MODRB_WIRE_OK
               ? 0
               : -1;
}

/*
 * The client is gone: do what mod_rb.c:1861-1868 does, so a worker waiting for
 * room wakes. Drop the queued chunks and broadcast space_cond under
 * req->mutex; the chunks are freed after the unlock, as there.
 */
static void conn_client_gone(modrb_req_t *req) {
    modrb_chunk_t *list;

    apr_thread_mutex_lock(req->mutex);
    req->client_gone = 1;
    list = req->head;
    req->head = NULL;
    req->tail = NULL;
    req->queued_bytes = 0;
    apr_thread_cond_broadcast(req->space_cond);
    apr_thread_cond_broadcast(req->cond);
    apr_thread_mutex_unlock(req->mutex);
    modrb_chan_free(list);
}

/* Copy a decoded string into the connection's pool. */
static const char *conn_dup(host_conn_t *c, modrb_wire_str_t s) {
    return apr_pstrmemdup(c->pool, (const char *)s.p, s.n);
}

/* A REQUEST string with an embedded NUL is refused - the wire allows any byte,
 * but every consumer here treats these as C strings, and a NUL would truncate
 * one or let a request forge a log line. */
static int conn_str_has_nul(modrb_wire_str_t s) {
    return memchr(s.p, 0, s.n) != NULL;
}

static int conn_request_has_nul(const modrb_wire_request_t *rq) {
    modrb_wire_str_t const *strs[] = {
        &rq->what,        &rq->method,      &rq->script_name, &rq->path_info,
        &rq->query,       &rq->server_name, &rq->server_port, &rq->protocol,
        &rq->remote_addr, &rq->url_scheme};
    modrb_wire_pairs_t it;
    modrb_wire_str_t name, value;
    size_t i;

    for (i = 0; i < sizeof(strs) / sizeof(strs[0]); i++) {
        if (conn_str_has_nul(*strs[i])) {
            return 1;
        }
    }
    it = rq->vars;
    while (modrb_wire_pair_next(&it, &name, &value)) {
        if (conn_str_has_nul(name) || conn_str_has_nul(value)) {
            return 1;
        }
    }
    return 0;
}

/* FAIL status: no response goes out, httpd answers the client with it. The
 * frame is finalized, stepped and sent. */
static int conn_send_fail(host_conn_t *c, modrb_wire_order_t *order,
                          uint32_t status, conn_buf_t *sbuf) {
    modrb_wire_buf_t b;

    modrb_wire_buf_init(&b, sbuf->p, sbuf->cap);
    modrb_wire_fail_enc(&b, status);
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK) {
        return -1;
    }
    if (conn_step(order, MODRB_WIRE_FAIL, b.p + MODRB_WIRE_HEADER,
                  (uint32_t)(b.len - MODRB_WIRE_HEADER)) != 0) {
        return -1;
    }
    return conn_send_buf(c, &b);
}

/* END: finalized before it goes out, and stepped. */
static int conn_send_end(host_conn_t *c, modrb_wire_order_t *order, int how,
                         conn_buf_t *sbuf) {
    modrb_wire_buf_t b;

    modrb_wire_buf_init(&b, sbuf->p, sbuf->cap);
    modrb_wire_end_enc(&b, how);
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK) {
        return -1;
    }
    if (conn_step(order, MODRB_WIRE_END, b.p + MODRB_WIRE_HEADER,
                  (uint32_t)(b.len - MODRB_WIRE_HEADER)) != 0) {
        return -1;
    }
    return conn_send_buf(c, &b);
}

/* WORKING: a worker still has the request after its RubyTimeout. */
static int conn_send_working(host_conn_t *c, modrb_wire_order_t *order,
                             conn_buf_t *sbuf) {
    modrb_wire_buf_t b;

    modrb_wire_buf_init(&b, sbuf->p, sbuf->cap);
    modrb_wire_working_enc(&b);
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK ||
        conn_step(order, MODRB_WIRE_WORKING, b.p + MODRB_WIRE_HEADER, 0) != 0) {
        return -1;
    }
    return conn_send_buf(c, &b);
}

/* Answer the worker's FILE_OPEN wait: the result under the host struct's own
 * lock, then wake it. The worker is in no unblocking function, so this must
 * always run once the worker is waiting. */
static void conn_file_answer(host_conn_t *c, modrb_req_t *req,
                             modrb_file_rc_t rc, apr_off_t len,
                             apr_status_t status) {
    host_req_t *hr = req->host;

    (void)c;
    apr_thread_mutex_lock(hr->file_lock);
    hr->file_rc = rc;
    hr->file_len = len;
    hr->file_status = status;
    hr->file_done = 1;
    apr_thread_cond_broadcast(hr->file_cond);
    apr_thread_mutex_unlock(hr->file_lock);
}

/*
 * Send the LOG frames the worker queued, if any, so lines go out during a long
 * request and the queue does not grow. The frames are copied out under
 * req->mutex (never sent under it - a slow socket must not block the worker),
 * the queue reset, then written and stepped. The copies are freed once, after
 * the loop. Returns 0, or -1 if the socket failed.
 */
static int conn_drain_log(host_conn_t *c, modrb_wire_order_t *order,
                          modrb_req_t *req) {
    host_req_t *hr = req->host;
    int n = 0, i;
    unsigned char *out = NULL;
    size_t *outlen = NULL;

    apr_thread_mutex_lock(req->mutex);
    n = hr->logq_next;
    if (n > 0) {
        out = malloc((size_t)n * MODRB_HOST_LOG_FRAME);
        outlen = malloc((size_t)n * sizeof(*outlen));
        if (out == NULL || outlen == NULL) {
            free(out);
            free(outlen);
            apr_thread_mutex_unlock(req->mutex);
            return -1;
        }
        for (i = 0; i < n; i++) {
            memcpy(out + (size_t)i * MODRB_HOST_LOG_FRAME, hr->logq[i],
                   hr->logq_len[i]);
            outlen[i] = hr->logq_len[i];
        }
        hr->logq_next = 0;
    }
    apr_thread_mutex_unlock(req->mutex);

    for (i = 0; i < n; i++) {
        unsigned char *f = out + (size_t)i * MODRB_HOST_LOG_FRAME;

        if (conn_step(order, MODRB_WIRE_LOG, f + MODRB_WIRE_HEADER,
                      (uint32_t)(outlen[i] - MODRB_WIRE_HEADER)) != 0 ||
            conn_write(c, f, outlen[i]) != HOST_SOCK_OK) {
            free(out);
            free(outlen);
            return -1;
        }
    }
    free(out);
    free(outlen);
    return 0;
}

/* Report the lines the LOG queue dropped, so none is lost silently. */
static int conn_report_dropped(host_conn_t *c, modrb_wire_order_t *order,
                               modrb_req_t *req, conn_buf_t *sbuf) {
    host_req_t *hr = req->host;
    apr_uint32_t dropped;
    char msg[128];
    int n;

    apr_thread_mutex_lock(req->mutex);
    dropped = hr->log_dropped;
    hr->log_dropped = 0;
    apr_thread_mutex_unlock(req->mutex);
    if (dropped == 0) {
        return 0;
    }

    n = snprintf(msg, sizeof(msg),
                 "mod_rb: %u log line(s) dropped for this request (the LOG "
                 "queue was full)",
                 dropped);
    {
        modrb_wire_buf_t b;

        modrb_wire_buf_init(&b, sbuf->p, sbuf->cap);
        modrb_wire_log_enc(&b, MODRB_LOG_WARNING, 0, msg, (size_t)n);
        if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK) {
            return -1;
        }
        if (conn_step(order, MODRB_WIRE_LOG, b.p + MODRB_WIRE_HEADER,
                      (uint32_t)(b.len - MODRB_WIRE_HEADER)) != 0) {
            return -1;
        }
        return conn_send_buf(c, &b);
    }
}

/* The body cannot be kept: why, in the module's words (modrb_spool_answer,
 * mod_rb.c), as a LOG line. It waits in the request's queue, since no frame
 * may go out before BODY_END. */
static void conn_log_spool(modrb_req_t *req, modrb_spool_rc_t rc,
                           apr_status_t rv) {
    if (rc == MODRB_SPOOL_NONE) {
        modrb_req_log(MODRB_LOG_MARK, req, MODRB_LOG_ERR, 0,
                      "mod_rb: the request body is larger than "
                      "RubyInputMemory and no spool directory is usable "
                      "(see the startup lines)");
    } else {
        modrb_req_log(MODRB_LOG_MARK, req, MODRB_LOG_ERR, rv,
                      "mod_rb: could not spool the request body to %s",
                      modrb_host_spool_dir);
    }
}

/* One HEAD pair: the callback apr_table_do runs per header. */
struct head_rec {
    modrb_wire_buf_t *b;
};

static int head_cb(void *rec, const char *name, const char *value) {
    modrb_wire_pair_add(((struct head_rec *)rec)->b, name, strlen(name), value,
                        strlen(value));
    return 1;
}

/* What the pairs of a HEAD need, for apr_table_do: head_cb's bytes. */
static int head_size_cb(void *rec, const char *name, const char *value) {
    *(size_t *)rec +=
        MODRB_WIRE_STRLEN + strlen(name) + MODRB_WIRE_STRLEN + strlen(value);
    return 1;
}

/*
 * Send the response after the commit, mirroring mod_rb.c's modrb_send_body
 * over frames. A file body (req->file set by the FILE_OPEN round trip) is
 * HEAD whole=1 then END 2: httpd sends the file, this process never does.
 * Otherwise the channel's chunks go out as BODY_OUT frames, with the head's
 * whole flag from the commit; END 0 at the body's end, END 1 if it broke.
 */
static int conn_send_response(host_conn_t *c, modrb_wire_order_t *order,
                              modrb_req_t *req, conn_buf_t *sbuf) {
    host_req_t *hr = req->host;

    /* The queued LOG lines go out before the head, and any dropped
     * are reported. */
    conn_drain_log(c, order, req);
    conn_report_dropped(c, order, req, sbuf);

    /* The head: status and the headers as the app gave them. */
    {
        modrb_wire_buf_t b;
        size_t need;
        int no_memory = 0;
        int whole;

        apr_thread_mutex_lock(req->mutex);
        whole = req->eof; /* committed with the whole body queued */
        apr_thread_mutex_unlock(req->mutex);

        modrb_wire_buf_init(&b, sbuf->p, sbuf->cap);
        modrb_wire_head_begin(&b, (uint32_t)req->status, whole);
        /* What the whole frame needs. Over the limit it isn't tried: the pairs
         * won't fit, and frame_end says so. */
        need = b.len;
        if (hr != NULL && hr->headers != NULL) {
            apr_table_do(head_size_cb, &need, hr->headers, NULL);
        }
        if (need > sbuf->cap && need <= MODRB_WIRE_FRAME) {
            no_memory = conn_buf_room(sbuf, need) != 0;
            modrb_wire_buf_init(&b, sbuf->p, sbuf->cap);
            modrb_wire_head_begin(&b, (uint32_t)req->status, whole);
        }
        {
            struct head_rec rec;

            rec.b = &b;
            if (hr != NULL && hr->headers != NULL) {
                apr_table_do(head_cb, &rec, hr->headers, NULL);
            }
        }
        if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK) {
            /* Headers too big for one HEAD frame, or no memory for them: a LOG
             * with the status and the count (never the values), then FAIL 500.
             * Nothing was committed on the wire, so httpd answers the 500. */
            char msg[160];
            int n;
            modrb_wire_buf_t lb;

            if (no_memory) {
                n = snprintf(msg, sizeof(msg),
                             "mod_rb: no memory for the response headers "
                             "(status %u, %lu bytes)",
                             req->status, (unsigned long)need);
            } else {
                n = snprintf(msg, sizeof(msg),
                             "mod_rb: the response headers exceed 1 MiB "
                             "(status %u, %d headers)",
                             req->status,
                             hr != NULL && hr->headers != NULL
                                 ? apr_table_elts(hr->headers)->nelts
                                 : 0);
            }
            modrb_wire_buf_init(&lb, sbuf->p, sbuf->cap);
            modrb_wire_log_enc(&lb, MODRB_LOG_ERR, 0, msg, (size_t)n);
            if (modrb_wire_frame_end(&lb) == MODRB_WIRE_OK &&
                conn_step(order, MODRB_WIRE_LOG, lb.p + MODRB_WIRE_HEADER,
                          (uint32_t)(lb.len - MODRB_WIRE_HEADER)) == 0) {
                conn_send_buf(c, &lb);
            }
            conn_send_fail(c, order, MODRB_HTTP_INTERNAL_SERVER_ERROR, sbuf);
            /* The worker has committed and may be waiting for channel
             * room; tell it the client is gone so it wakes and unwinds
             * instead of hanging until its timeout. */
            conn_client_gone(req);
            return -1;
        }
        if (conn_step(order, MODRB_WIRE_HEAD, b.p + MODRB_WIRE_HEADER,
                      (uint32_t)(b.len - MODRB_WIRE_HEADER)) != 0 ||
            conn_send_buf(c, &b) != 0) {
            conn_client_gone(req);
            return -1;
        }
    }

    if (req->file != NULL) {
        /* END 2: the body is the file httpd opened. */
        if (conn_send_end(c, order, MODRB_WIRE_END_FILE, sbuf) != 0) {
            conn_client_gone(req);
            return -1;
        }
        return 0;
    }

    /* The body writes are not time-limited. A slow client is httpd's
     * Timeout's business; a dead httpd still
     * ends the write with EPIPE or ECONNRESET. The limit stays on for the head
     * above and for every read on this connection. */
    host_sock_timeout(&c->sock, 0);

    for (;;) {
        modrb_chunk_t *list;
        int eof, broken;

        apr_thread_mutex_lock(req->mutex);
        while (req->head == NULL && !req->eof && !req->broken && !req->done &&
               !req->flush) {
            apr_thread_cond_timedwait(req->cond, req->mutex, MODRB_WAIT_TICK);
        }
        req->flush = 0;
        list = req->head;
        req->head = NULL;
        req->tail = NULL;
        req->queued_bytes = 0;
        eof = req->eof;
        broken = req->broken || (req->done && !req->eof);
        apr_thread_cond_broadcast(req->space_cond);
        apr_thread_mutex_unlock(req->mutex);

        /* Free each chunk as it is sent, one at a time. modrb_chan_free
         * frees the whole list, so calling it per chunk would free the next
         * chunk still to send. */
        {
            modrb_chunk_t *chunk = list;

            while (chunk != NULL) {
                modrb_chunk_t *next = chunk->next;
                size_t left = chunk->len;
                const char *p = chunk->data;
                int failed = 0;

                while (left > 0) {
                    size_t n = modrb_wire_piece(left);
                    unsigned char hdr[MODRB_WIRE_HEADER];

                    if (modrb_wire_body_header(hdr, MODRB_WIRE_BODY_OUT, n) !=
                            MODRB_WIRE_OK ||
                        conn_step(order, MODRB_WIRE_BODY_OUT,
                                  (const unsigned char *)p, (uint32_t)n) != 0 ||
                        conn_write(c, hdr, MODRB_WIRE_HEADER) != HOST_SOCK_OK ||
                        conn_write(c, p, n) != HOST_SOCK_OK) {
                        failed = 1;
                        break;
                    }
                    p += n;
                    left -= n;
                }
                free(chunk);
                if (failed) {
                    modrb_chan_free(next);
                    conn_client_gone(req);
                    return -1;
                }
                chunk = next;
            }
        }

        if (broken) {
            if (conn_send_end(c, order, MODRB_WIRE_END_BROKEN, sbuf) != 0) {
                conn_client_gone(req);
                return -1;
            }
            return 0;
        }
        if (eof) {
            if (conn_send_end(c, order, MODRB_WIRE_END_DONE, sbuf) != 0) {
                conn_client_gone(req);
                return -1;
            }
            return 0;
        }
    }
}

void *host_conn_main(void *data) {
    host_conn_t *c = data;
    conn_buf_t frame = {NULL, 0}; /* the frames read */
    conn_buf_t sbuf = {NULL, 0};  /* the frames sent */
    modrb_wire_order_t order;
    modrb_req_t *req = NULL;
    host_req_t *hr = NULL;
    apr_time_t request_at = 0;
    apr_time_t deadline = 0;
    apr_time_t working_at = 0; /* when to send WORKING; 0: not (any more) */
    uint64_t held_us = 0;
    apr_off_t input_memory = 0;
    int rc;
    int socket_ok = 1;
    modrb_refusal_t why = MODRB_REFUSE_NONE;
    int submitted = 0; /* set once modrb_vm_submit has taken the request */

    if (conn_buf_room(&frame, MODRB_HOST_BUF_START) != 0 ||
        conn_buf_room(&sbuf, MODRB_HOST_BUF_START) != 0) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, NULL,
                        "mod_rb: no memory for a connection's buffers; "
                        "closing it");
        goto done;
    }
    modrb_wire_order_init(&order);

    /* Bound every frame read and write on this connection. */
    host_sock_timeout(&c->sock, HOST_SOCK_TIMEOUT_MS);

    /* HELLO: the token, compared in constant time. Until it is, the peer is
     * unknown and no frame may be longer than a HELLO. */
    {
        int type;
        const unsigned char *payload;
        uint32_t len;
        modrb_wire_hello_t hello;

        rc = conn_read_frame(c, &frame, MODRB_WIRE_HELLO_LEN, &type, &payload,
                             &len);
        if (rc != MODRB_WIRE_HELLO) {
            goto done;
        }
        if (modrb_wire_hello_dec(payload, len, &hello) != MODRB_WIRE_OK ||
            !modrb_wire_token_eq(hello.token, modrb_host_token)) {
            goto done; /* no token, no service */
        }
        if (conn_step(&order, MODRB_WIRE_HELLO, payload, len) != 0) {
            goto done;
        }
    }

    /* REQUEST: build the view and the record. */
    {
        int type;
        const unsigned char *payload;
        uint32_t len;
        modrb_wire_request_t rq;
        modrb_reqview_t *v;
        apr_size_t i;

        rc = conn_read_frame(c, &frame, MODRB_WIRE_MAX, &type, &payload, &len);
        if (rc == CONN_NO_MEMORY) {
            /* No answer can go out before BODY_END, and what to expect until
             * then is in the frame that can't be read. */
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, NULL,
                            "mod_rb: no memory for a request's frame of %lu "
                            "bytes; closing its connection",
                            (unsigned long)len);
            goto done;
        }
        if (rc != MODRB_WIRE_REQUEST ||
            modrb_wire_request_dec(payload, len, &rq) != MODRB_WIRE_OK) {
            goto done;
        }
        /* The clock starts when REQUEST has arrived, not before. */
        request_at = apr_time_now();
        held_us = rq.held_us;
        input_memory = (apr_off_t)rq.input_memory;

        /* Refuse a REQUEST string with an embedded NUL. */
        if (conn_request_has_nul(&rq)) {
            goto done;
        }
        if (conn_step(&order, MODRB_WIRE_REQUEST, payload, len) != 0) {
            goto done;
        }

        v = apr_pcalloc(c->pool, sizeof(*v));
        v->method = conn_dup(c, rq.method);
        v->script_name = conn_dup(c, rq.script_name);
        v->path_info = conn_dup(c, rq.path_info);
        v->query = conn_dup(c, rq.query);
        v->server_name = conn_dup(c, rq.server_name);
        v->server_port = conn_dup(c, rq.server_port);
        v->protocol = conn_dup(c, rq.protocol);
        v->remote_addr = conn_dup(c, rq.remote_addr);
        v->url_scheme = conn_dup(c, rq.url_scheme);
        v->timeout = (int)rq.timeout;
        v->idle_timeout = (int)rq.idle_timeout;
        v->has_sendfile_roots = rq.has_sendfile_roots;
        if (rq.nvars > 0) {
            modrb_pair_t *pairs =
                apr_palloc(c->pool, rq.nvars * sizeof(*pairs));
            modrb_wire_pairs_t it = rq.vars;
            modrb_wire_str_t name, value;

            for (i = 0;
                 i < rq.nvars && modrb_wire_pair_next(&it, &name, &value);
                 i++) {
                pairs[i].name = conn_dup(c, name);
                pairs[i].value = conn_dup(c, value);
            }
            v->vars = pairs;
            v->nvars = (int)i;
        }

        req = modrb_req_create(c->pool, NULL, conn_dup(c, rq.what));
        if (req == NULL) {
            goto done;
        }
        hr = apr_pcalloc(c->pool, sizeof(*hr));
        hr->conn = c;
        hr->spool_dir = modrb_host_spool_dir;
        req->host = hr;
        req->view = v;

        /* The FILE_OPEN round trip's own lock and condition. */
        if (apr_thread_mutex_create(&hr->file_lock, APR_THREAD_MUTEX_DEFAULT,
                                    c->pool) != APR_SUCCESS ||
            apr_thread_cond_create(&hr->file_cond, c->pool) != APR_SUCCESS) {
            goto done; /* not submitted; done: drops both references */
        }
    }

    /* BODY_IN up to the request's body length, then BODY_END. A body that
     * cannot be kept is still read to its end, each frame checked and dropped:
     * the protocol allows LOG and FAIL only after BODY_END. */
    {
        modrb_input_t *in = modrb_input_create();
        apr_status_t rv;
        int failed = 0;

        if (in == NULL) {
            modrb_req_log(MODRB_LOG_MARK, req, MODRB_LOG_ERR, 0,
                          "mod_rb: out of memory for the request body");
            failed = 1;
        }
        req->input = in;

        for (;;) {
            int type;
            const unsigned char *payload;
            uint32_t len;

            rc = conn_read_frame(c, &frame, MODRB_WIRE_MAX, &type, &payload,
                                 &len);
            if (rc == CONN_NO_MEMORY && type == MODRB_WIRE_BODY_IN) {
                /* The rest of the body is read and dropped too (failed). The
                 * order check looks at a body frame's length only. */
                if (conn_step(&order, type, NULL, len) != 0 ||
                    conn_skip(c, &frame, len) != 0) {
                    goto done;
                }
                if (!failed) {
                    modrb_req_log(MODRB_LOG_MARK, req, MODRB_LOG_ERR, 0,
                                  "mod_rb: no memory for a request body frame "
                                  "of %lu bytes",
                                  (unsigned long)len);
                    failed = 1;
                }
                continue;
            }
            if (rc < 0) {
                goto done;
            }
            if (rc == MODRB_WIRE_BODY_IN) {
                modrb_spool_rc_t s;

                /* Check the order before storing: nothing goes into the body
                 * until this frame has passed the order check. */
                if (conn_step(&order, MODRB_WIRE_BODY_IN, payload, len) != 0) {
                    goto done;
                }
                if (failed) {
                    continue;
                }
                s = modrb_input_append(in, input_memory, modrb_host_spool_dir,
                                       (const char *)payload, len, &rv);
                if (s != MODRB_SPOOL_OK) {
                    conn_log_spool(req, s, rv);
                    failed = 1;
                }
            } else if (rc == MODRB_WIRE_BODY_END) {
                if (conn_step(&order, MODRB_WIRE_BODY_END, payload, len) != 0) {
                    goto done;
                }
                break;
            } else {
                goto done; /* out of order */
            }
        }

        if (failed) {
            conn_drain_log(c, &order, req);
            conn_report_dropped(c, &order, req, &sbuf);
            conn_send_fail(c, &order, MODRB_HTTP_INTERNAL_SERVER_ERROR, &sbuf);
            goto done; /* not submitted; done: drops both references */
        }
    }

    /* apr_time_t is microseconds, so held_us subtracts directly: the deadline
     * measures the app from when httpd had the whole body. */
    req->queued = request_at - (apr_time_t)held_us;
    if (req->view->timeout > 0) {
        deadline = req->queued + apr_time_from_sec(req->view->timeout);
        working_at = deadline + HOST_WORKING_AFTER;
    }

    /* Submit. A refusal is a FAIL 503 to httpd, logged as the module does: one
     * line per window in this process's log when there is a reason, else a line
     * with the request. */
    {
        apr_status_t rv = modrb_vm_submit(req, &why);

        if (rv != APR_SUCCESS) {
            if (why != MODRB_REFUSE_NONE) {
                modrb_refusal_note(NULL, why);
            } else {
                modrb_req_log(MODRB_LOG_MARK, req, MODRB_LOG_ERR, rv, "%s",
                              rv == APR_EAGAIN
                                  ? "mod_rb: request queue full"
                                  : "mod_rb: could not queue the request");
            }
            conn_drain_log(c, &order, req);
            conn_report_dropped(c, &order, req, &sbuf);
            conn_send_fail(c, &order, MODRB_HTTP_SERVICE_UNAVAILABLE, &sbuf);
            goto done; /* not submitted; done: drops both references */
        }
    }
    submitted = 1;

    /*
     * Wait for the worker. One locked block per pass checks the abandon
     * condition and waits, so a wake-up is never lost; an unclaimed request
     * is abandoned once its budget is spent or the VM is unavailable, and
     * answered FAIL 503 (as mod_rb.c:1984-1997); a claimed one is waited for
     * to the commit or done whatever the socket does, and httpd is told so once
     * when RubyTimeout has passed (WORKING). LOG lines are drained
     * each pass so they go out during a long request.
     */
    for (;;) {
        int committed = 0, finished = 0, abandoned = 0, file_requested;
        int file_pending = 0, log_pending = 0, working = 0;
        apr_interval_time_t wait = MODRB_WAIT_TICK;

        /* A pending FILE_OPEN: the round trip is socket I/O, so it happens
         * outside req->mutex. */
        apr_thread_mutex_lock(req->mutex);
        file_requested = hr->file_requested && !hr->file_done;
        apr_thread_mutex_unlock(req->mutex);
        if (file_requested) {
            modrb_wire_buf_t b;
            modrb_wire_file_rc_t frc;
            int type;
            const unsigned char *payload;
            uint32_t len;
            int ok = 1;
            /* The origin is one byte. A path too long for a frame isn't tried:
             * frame_end refuses it. */
            size_t need = MODRB_WIRE_HEADER + 1 + MODRB_WIRE_STRLEN +
                          strlen(hr->file_path);

            if (need <= MODRB_WIRE_FRAME && conn_buf_room(&sbuf, need) != 0) {
                /* The worker answers as for any file it can't have. */
                modrb_req_log(MODRB_LOG_MARK, req, MODRB_LOG_ERR, 0,
                              "mod_rb: no memory for a file's path (%lu bytes)",
                              (unsigned long)need);
                conn_file_answer(c, req, MODRB_FILE_ERROR, 0, APR_ENOMEM);
                continue;
            }
            if (socket_ok) {
                conn_drain_log(c, &order, req);
            }
            modrb_wire_buf_init(&b, sbuf.p, sbuf.cap);
            modrb_wire_file_open_enc(&b, hr->file_origin, hr->file_path,
                                     strlen(hr->file_path));
            if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK ||
                conn_step(&order, MODRB_WIRE_FILE_OPEN, b.p + MODRB_WIRE_HEADER,
                          (uint32_t)(b.len - MODRB_WIRE_HEADER)) != 0 ||
                conn_send_buf(c, &b) != 0) {
                ok = 0;
            }
            if (ok) {
                rc = conn_read_frame(c, &frame, MODRB_WIRE_MAX, &type, &payload,
                                     &len);
                if (rc == MODRB_WIRE_FILE_RC &&
                    modrb_wire_file_rc_dec(payload, len, &frc) ==
                        MODRB_WIRE_OK &&
                    conn_step(&order, MODRB_WIRE_FILE_RC, payload, len) == 0) {
                    conn_file_answer(c, req, (modrb_file_rc_t)frc.rc,
                                     (apr_off_t)frc.len,
                                     (apr_status_t)frc.status);
                } else {
                    conn_file_answer(c, req, MODRB_FILE_ERROR, 0, APR_EPIPE);
                    socket_ok = 0;
                }
            } else {
                conn_file_answer(c, req, MODRB_FILE_ERROR, 0, APR_EPIPE);
                socket_ok = 0;
            }
            continue;
        }

        /* LOG lines go out during a long request. */
        if (socket_ok && conn_drain_log(c, &order, req) != 0) {
            socket_ok = 0;
        }

        apr_thread_mutex_lock(req->mutex);
        /* A pending FILE_OPEN or queued LOG lines are checked here, in the
         * same locked block as the wait, and the wait is skipped while either
         * is pending, so a wake-up posted after the check at the top of the
         * loop is never lost to the 1 s tick. The LOG skip needs a live
         * socket - with socket_ok clear there is nothing to drain and skipping
         * would spin - while a pending FILE_OPEN is always handled at the top,
         * even to answer the worker with an error. */
        file_pending = hr->file_requested && !hr->file_done;
        log_pending = hr->logq_next > 0;
        if (!req->done && !req->committed && !req->claimed) {
            apr_time_t now = apr_time_now();

            /* What this check saw is what the request is refused for. */
            why = modrb_vm_unavailable();
            if (why != MODRB_REFUSE_NONE ||
                (deadline != 0 && now >= deadline)) {
                req->abandoned = 1;
            } else if (deadline != 0 && deadline - now < wait) {
                wait = deadline - now;
            }
        } else if (!req->done && !req->committed && working_at != 0 &&
                   socket_ok && !file_pending) {
            apr_time_t now = apr_time_now();

            if (now >= working_at) {
                working = 1;
            } else if (working_at - now < wait) {
                wait = working_at - now;
            }
        }
        abandoned = req->abandoned;
        if (!abandoned && !req->done && !req->committed && !file_pending &&
            !working && !(log_pending && socket_ok)) {
            apr_thread_cond_timedwait(req->cond, req->mutex, wait);
        }
        committed = req->committed;
        finished = req->done;
        apr_thread_mutex_unlock(req->mutex);

        if (abandoned) {
            if (why != MODRB_REFUSE_NONE) {
                modrb_refusal_note(NULL, why);
            } else {
                modrb_req_log(MODRB_LOG_MARK, req, MODRB_LOG_WARNING, 0,
                              "mod_rb: no Ruby worker took the request within "
                              "its budget");
            }
            if (socket_ok) {
                conn_drain_log(c, &order, req);
                conn_report_dropped(c, &order, req, &sbuf);
            }
            conn_send_fail(c, &order, MODRB_HTTP_SERVICE_UNAVAILABLE, &sbuf);
            goto done;
        }
        if (committed || finished) {
            break;
        }
        if (working) {
            working_at = 0;
            if (conn_send_working(c, &order, &sbuf) != 0) {
                socket_ok = 0;
            }
        }
        /* Otherwise loop: drain LOG again and wait again. */
    }

    {
        int committed;

        apr_thread_mutex_lock(req->mutex);
        committed = req->committed;
        apr_thread_mutex_unlock(req->mutex);

        if (committed) {
            conn_send_response(c, &order, req, &sbuf);
            goto done;
        }
        /* A failure before the commit: the queued LOG lines go out first
         * then FAIL with the worker's status. */
        if (socket_ok) {
            conn_drain_log(c, &order, req);
            conn_report_dropped(c, &order, req, &sbuf);
        }
        conn_send_fail(c, &order,
                       req->status != 0 ? (uint32_t)req->status
                                        : MODRB_HTTP_INTERNAL_SERVER_ERROR,
                       &sbuf);
    }

done:
    if (req != NULL) {
        modrb_req_release(req); /* this thread's reference */
        if (!submitted) {
            /* The request never reached the queue, so the reference the
             * queue would have held is still ours to drop (mod_rb.c drops both
             * after modrb_read_body fails). After a successful submit the
             * worker or the drain drops the queue's reference. */
            modrb_req_release(req);
        }
    }
    host_sock_close(&c->sock);
    free(frame.p);
    free(sbuf.p);
    return NULL;
}
