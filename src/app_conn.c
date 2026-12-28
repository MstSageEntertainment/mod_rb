/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - a request for a virtual host's own app (per-vhost apps F7): httpd's
 * end of the connection to its modrb_host (host_conn.c is the other one). One
 * connection per request, on the httpd thread that has the request. Apache
 * side, no Ruby. The frames are in wire.h.
 *
 * The socket never blocks: each wait is a poll of at most a second, and then
 * the app's state is looked at again (app_judge). What has arrived is always
 * read before that counts, so an answer isn't thrown away because its process
 * has ended since.
 *
 * What the client gets when there is no answer:
 *   503  nothing of the request was sent, so it may safely be tried again
 *   502  part of it was sent, and the process ended, or won't answer any more
 *   504  part of it was sent, and nothing came within the limit
 * It is never sent a second time: the app may have acted on it. A 503 of the
 * app process (FAIL) is passed on; it means that the app was not called.
 */

#include "mod_rb.h"
#include "watch.h"
#include "wire.h"
#include "wire_sock.h"

#include <stdlib.h> /* atoi, getenv */
#include <string.h>

APLOG_USE_MODULE(rb);

/* How long a request waits for an app that is loading, without a RubyTimeout.
 */
#define APP_LOAD_WAIT apr_time_from_sec(30)
/* How long after RubyTimeout an app process that says nothing is given up. It
 * answers an ordinary timeout itself, and otherwise says WORKING after 1 s. */
#define APP_SILENCE apr_time_from_sec(5)

#define APP_POLL_MS 1000
#define APP_LOOK_MS 50 /* between two looks at an app that is loading */
#define APP_BUF (64 * 1024)
#define APP_BATCH (256 * 1024) /* body bytes passed on together, at most */

typedef struct {
    request_rec *r;
    const modrb_app_t *app;
    modrb_req_t rec; /* only what req_view.c needs: host, and it sets view */
    modrb_input_t *input;
    const apr_array_header_t *roots; /* see app_roots; NULL: none */
    apr_time_t limit;                /* no answer until then: 504; 0: none */

    host_sock_t sock;
    modrb_wire_order_t order;
    int sent;        /* the app process may have got some of the request */
    const char *why; /* there is no answer: the reason, for the log */

    /* What has been read, and not used yet from at on. */
    unsigned char *buf;
    apr_size_t cap;
    apr_size_t at;
    apr_size_t len;
    apr_size_t need;      /* the size of the frame that is still arriving */
    apr_size_t body_left; /* of the BODY_OUT that is being passed on */
    apr_off_t body;       /* the response body's bytes so far */
    apr_file_t *file;     /* opened for the app: the response's body */
    apr_off_t file_len;
} app_conn_t;

/* A frame: its type, and its payload until the next read. */
typedef struct {
    int type;
    const unsigned char *p;
    uint32_t n;
} app_frame_t;

/* ---- the app's state ---------------------------------------------------- */

static const char *const app_refusals[MODRB_APP_REFUSALS] = {
    "it has failed and is not started again until httpd is restarted",
    "it ended and is started again after a delay", "its watcher has ended",
    "it did not finish loading in time", "it takes no connection"};

/* 503, and at most one line per app and reason in MODRB_RESPAWN_WINDOW_SEC, as
 * modrb_refusal_note does for the main app: one thread per window wins the
 * time and takes the count. */
static int app_refuse(request_rec *r, const modrb_app_t *app,
                      modrb_app_refusal_t why) {
    modrb_app_notes_t *notes = app->notes;
    apr_uint64_t now = (apr_uint64_t)apr_time_now();
    apr_uint64_t last;

    apr_atomic_inc32(&notes->refused[why]);
    last = apr_atomic_read64(&notes->logged[why]);
    if ((last == 0 || now - last >= (apr_uint64_t)apr_time_from_sec(
                                        MODRB_RESPAWN_WINDOW_SEC)) &&
        apr_atomic_cas64(&notes->logged[why], now, last) == last) {
        ap_log_error(APLOG_MARK, APLOG_ERR, 0, r->server,
                     "mod_rb: vhost app %s: refused %u request(s) with 503: %s "
                     "(at most one such line per %d s; the rest are counted)",
                     app->name, apr_atomic_xchg32(&notes->refused[why], 0),
                     app_refusals[why], MODRB_RESPAWN_WINDOW_SEC);
    }

    return HTTP_SERVICE_UNAVAILABLE;
}

/* Whether the app can answer: -1 if it is ready or loading (*ready says which),
 * else why not. A watcher that has ended can't change the state any more. On
 * Linux httpd's parent does it then; on Windows its handle tells. */
static int app_look(request_rec *r, const modrb_app_t *app, int *ready) {
    apr_uint32_t state =
        apr_atomic_read32((volatile apr_uint32_t *)(void *)app->state);

    *ready = state == MODRB_APP_READY;
#ifdef _WIN32
    if (state != MODRB_APP_FAILED && app->watcher != NULL &&
        WaitForSingleObject(app->watcher, 0) == WAIT_OBJECT_0) {
        if (apr_atomic_cas32(&app->notes->watcher_told, 1, 0) == 0) {
            ap_log_error(APLOG_MARK, APLOG_CRIT, 0, r->server,
                         "mod_rb: vhost app %s: its watcher has ended, and its "
                         "app with it; it is not started until httpd reads its "
                         "config again, and its requests get 503",
                         app->name);
        }
        return MODRB_APP_REFUSE_WATCHER;
    }
#else
    (void)r;
#endif

    return *ready || state == MODRB_APP_STARTING ? -1
           : state == MODRB_APP_WAITING          ? MODRB_APP_REFUSE_WAITING
                                                 : MODRB_APP_REFUSE_FAILED;
}

/* ---- the connection ----------------------------------------------------- */

/* There will be no answer. */
static int app_lost(app_conn_t *c, int status, const char *why) {
    c->why = why;

    return status;
}

/* Is it still worth waiting for the response to start? 0, or the answer. To be
 * asked before the socket is read, and to count only if nothing was there. */
static int app_judge(app_conn_t *c) {
    int ready;
    int why = app_look(c->r, c->app, &ready);

    if (why >= 0) {
        return app_lost(c, HTTP_BAD_GATEWAY, app_refusals[why]);
    }
    if (c->limit != 0 && apr_time_now() >= c->limit) {
        return app_lost(c, HTTP_GATEWAY_TIME_OUT,
                        "the app process said nothing for 5 s after "
                        "RubyTimeout");
    }

    return 0;
}

/* Until the socket can be read or written, a second at most. */
static void app_poll(app_conn_t *c, int to_write) {
    apr_time_t left = apr_time_from_msec(APP_POLL_MS);

    if (c->limit != 0) {
        apr_time_t t = c->limit - apr_time_now();

        left = t < 0 ? 0 : t < left ? t : left;
    }
    /* Rounded up, or the last millisecond would be spent polling with 0. */
    host_sock_poll(&c->sock, to_write, (int)((left + 999) / 1000));
}

/* Wait for the app to be ready, then connect; until this is over, the request
 * is only httpd's. Returns 0, or 503. */
static int app_connect(app_conn_t *c, apr_time_t until) {
    for (;;) {
        int ready;
        int why = app_look(c->r, c->app, &ready);

        if (why >= 0) {
            return app_refuse(c->r, c->app, why);
        }
        if (ready) {
            int rc = host_sock_connect_now(c->app->path, &c->sock);

            if (rc == HOST_SOCK_OK) {
                return 0;
            }
            if (rc != HOST_SOCK_TIMEOUT) {
                char text[128];

                ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, c->r,
                              "mod_rb: vhost app %s: can't connect to it: %s",
                              c->app->name,
                              host_sock_err(&c->sock, text, sizeof(text)));
                return app_refuse(c->r, c->app, MODRB_APP_REFUSE_CONNECT);
            }
        }
        if (apr_time_now() >= until) {
            return app_refuse(c->r, c->app,
                              ready ? MODRB_APP_REFUSE_CONNECT
                                    : MODRB_APP_REFUSE_LOADING);
        }
        apr_sleep(apr_time_from_msec(APP_LOOK_MS));
    }
}

static int app_send(app_conn_t *c, const unsigned char *p, apr_size_t n) {
    while (n > 0) {
        int status = app_judge(c);
        size_t moved;
        int rc = host_sock_send_now(&c->sock, p, n, &moved);

        if (rc == HOST_SOCK_OK) {
            c->sent = 1;
            c->why = NULL;
            p += moved;
            n -= moved;
        } else if (rc != HOST_SOCK_TIMEOUT) {
            return app_lost(c, HTTP_BAD_GATEWAY,
                            "its process ended or closed the connection "
                            "before it had the whole request");
        } else if (status != 0) {
            return status;
        } else {
            app_poll(c, 1);
        }
    }

    return 0;
}

/* Read what is there now, after what isn't used yet. HOST_SOCK_*. */
static int app_recv(app_conn_t *c) {
    apr_size_t rest = c->len - c->at;
    size_t got;
    int rc;

    if (c->need > c->cap) {
        unsigned char *p = apr_palloc(c->r->pool, c->need);

        memcpy(p, c->buf + c->at, rest);
        c->buf = p;
        c->cap = c->need;
    } else if (c->at > 0 && rest > 0) {
        memmove(c->buf, c->buf + c->at, rest);
    }
    c->at = 0;
    c->len = rest;

    rc = host_sock_recv_now(&c->sock, c->buf + rest, c->cap - rest, &got);
    if (rc == HOST_SOCK_OK) {
        c->len += got;
        c->why = NULL; /* whatever app_judge thought */
    }

    return rc;
}

/* The next whole frame, stepped: 1, 0 if more must be read first, or -1 if it
 * isn't a proper one. Of a BODY_OUT only the header is taken: body_left bytes
 * follow. */
static int app_frame(app_conn_t *c, app_frame_t *f) {
    apr_size_t rest = c->len - c->at;
    const unsigned char *h = c->buf + c->at;

    c->need = MODRB_WIRE_HEADER;
    if (rest < MODRB_WIRE_HEADER) {
        return 0;
    }
    if (modrb_wire_header_get(h, &f->type, &f->n) != MODRB_WIRE_OK) {
        return -1;
    }
    f->p = h + MODRB_WIRE_HEADER;
    if (f->type == MODRB_WIRE_BODY_OUT) {
        f->p = NULL;
        c->body_left = f->n;
        c->at += MODRB_WIRE_HEADER;
    } else {
        c->need = MODRB_WIRE_HEADER + (apr_size_t)f->n;
        if (rest < c->need) {
            return 0;
        }
        c->at += c->need;
    }

    return modrb_wire_order_step(&c->order, f->type, f->p, f->n) ==
                   MODRB_WIRE_OK
               ? 1
               : -1;
}

/* A line the app process has about this request: it goes where httpd's own
 * lines about it go. Returns 0, or -1 for a bad frame. */
static int app_log(app_conn_t *c, const app_frame_t *f) {
    modrb_wire_log_t l;

    if (modrb_wire_log_dec(f->p, f->n, &l) != MODRB_WIRE_OK) {
        return -1;
    }
    ap_log_rerror(APLOG_MARK, l.level, (apr_status_t)l.status, c->r, "%.*s",
                  (int)l.text.n, (const char *)l.text.p);

    return 0;
}

/* ---- files -------------------------------------------------------------- */

/*
 * This location's RubySendfileRoot list, if it was set in the app's own virtual
 * host. One that a location has from the main config was given to the main
 * config's app; another app's process could otherwise have httpd send files it
 * was never given.
 */
static const apr_array_header_t *app_roots(request_rec *r,
                                           const modrb_dir_cfg_t *dcfg) {
    return dcfg->sendfile_server == r->server ? dcfg->sendfile_roots : NULL;
}

/*
 * The app's X-Sendfile or to_path: httpd opens the file, under the roots, and
 * says how that went; what comes of it is decided in the app process
 * (rb_rack.c), as for the main config's app. Returns 0, or -1 for a bad frame.
 */
static int app_file(app_conn_t *c, const app_frame_t *f) {
    unsigned char out[MODRB_WIRE_HEADER + 32];
    modrb_wire_file_open_t q;
    modrb_wire_file_rc_t a;
    modrb_wire_buf_t b;
    modrb_file_rc_t rc = MODRB_FILE_OUTSIDE;
    apr_status_t rv = APR_SUCCESS;

    if (modrb_wire_file_open_dec(f->p, f->n, &q) != MODRB_WIRE_OK) {
        return -1;
    }
    /* No file has a NUL in its name; the rest must not count as one. */
    if (memchr(q.path.p, '\0', q.path.n) == NULL) {
        rc = modrb_file_open(
            c->r, c->roots,
            apr_pstrmemdup(c->r->pool, (const char *)q.path.p, q.path.n),
            &c->file, &c->file_len, &rv);
    }

    a.rc = (uint32_t)rc;
    a.status = (uint32_t)rv;
    a.len = rc == MODRB_FILE_OK ? (uint64_t)c->file_len : 0;
    modrb_wire_buf_init(&b, out, sizeof(out));
    modrb_wire_file_rc_enc(&b, &a);
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK ||
        modrb_wire_order_step(
            &c->order, MODRB_WIRE_FILE_RC, out + MODRB_WIRE_HEADER,
            (uint32_t)(b.len - MODRB_WIRE_HEADER)) != MODRB_WIRE_OK) {
        return -1;
    }
    /* The open may have taken long, and the app process waited for it: it gets
     * its time to say so. */
    if (c->limit != 0 && c->limit < apr_time_now() + APP_SILENCE) {
        c->limit = apr_time_now() + APP_SILENCE;
    }
    /* If it can't be sent, the next read says why. */
    app_send(c, out, b.len);

    return 0;
}

/* ---- the request -------------------------------------------------------- */

static modrb_wire_str_t app_str(const char *s) {
    modrb_wire_str_t w;

    w.p = (const unsigned char *)(s != NULL ? s : "");
    w.n = (uint32_t)strlen((const char *)w.p);

    return w;
}

static void app_request(app_conn_t *c, const modrb_dir_cfg_t *dcfg,
                        modrb_wire_request_t *q) {
    const modrb_reqview_t *v = c->rec.view;

    memset(q, 0, sizeof(*q));
    q->timeout = (uint32_t)v->timeout;
    q->idle_timeout = (uint32_t)v->idle_timeout;
    q->has_sendfile_roots = c->roots != NULL;
    q->body_len = (uint64_t)c->input->len;
    q->input_memory = (uint64_t)modrb_input_limit(dcfg);
    q->what = app_str(
        ap_escape_logitem(c->r->pool, apr_pstrcat(c->r->pool, c->r->method, " ",
                                                  c->r->uri, NULL)));
    q->method = app_str(v->method);
    q->script_name = app_str(v->script_name);
    q->path_info = app_str(v->path_info);
    q->query = app_str(v->query);
    q->server_name = app_str(v->server_name);
    q->server_port = app_str(v->server_port);
    q->protocol = app_str(v->protocol);
    q->remote_addr = app_str(v->remote_addr);
    q->url_scheme = app_str(v->url_scheme);
}

/* Room for HELLO and REQUEST: at least what they take. */
static apr_size_t app_request_size(const app_conn_t *c,
                                   const modrb_wire_request_t *q) {
    const modrb_wire_str_t *const s[] = {
        &q->what,        &q->method,      &q->script_name, &q->path_info,
        &q->query,       &q->server_name, &q->server_port, &q->protocol,
        &q->remote_addr, &q->url_scheme};
    apr_size_t n = 256; /* the headers and the numbers */
    apr_size_t i;

    for (i = 0; i < sizeof(s) / sizeof(s[0]); i++) {
        n += MODRB_WIRE_STRLEN + s[i]->n;
    }
    for (i = 0; i < (apr_size_t)c->rec.view->nvars; i++) {
        n += 2 * MODRB_WIRE_STRLEN + strlen(c->rec.view->vars[i].name) +
             strlen(c->rec.view->vars[i].value);
    }

    return n;
}

/* Encode them. The token goes nowhere but here. */
static int app_request_put(app_conn_t *c, const modrb_wire_request_t *q,
                           unsigned char *p, apr_size_t cap, apr_size_t *len) {
    modrb_wire_buf_t b;
    apr_size_t at;
    int i;

    modrb_wire_order_init(&c->order);
    modrb_wire_buf_init(&b, p, cap);
    modrb_wire_hello_enc(&b, c->app->token);
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK ||
        modrb_wire_order_step(&c->order, MODRB_WIRE_HELLO,
                              p + MODRB_WIRE_HEADER,
                              MODRB_WIRE_HELLO_LEN) != MODRB_WIRE_OK) {
        return -1;
    }
    at = b.len;
    modrb_wire_request_begin(&b, q);
    for (i = 0; i < c->rec.view->nvars; i++) {
        const modrb_pair_t *v = &c->rec.view->vars[i];

        modrb_wire_pair_add(&b, v->name, strlen(v->name), v->value,
                            strlen(v->value));
    }
    if (modrb_wire_frame_end(&b) != MODRB_WIRE_OK ||
        modrb_wire_order_step(
            &c->order, MODRB_WIRE_REQUEST, p + at + MODRB_WIRE_HEADER,
            (uint32_t)(b.len - at - MODRB_WIRE_HEADER)) != MODRB_WIRE_OK) {
        return -1;
    }
    *len = b.len;

    return 0;
}

/* Send the frames in p, then the body, a buffer at a time, and BODY_END. p has
 * room for one BODY_IN of APP_BUF bytes, or the whole body if it is shorter,
 * after the len bytes that are in it. Returns 0, or the answer. */
static int app_send_request(app_conn_t *c, unsigned char *p, apr_size_t len) {
    apr_off_t at = 0;

    for (;;) {
        apr_off_t left = c->input->len - at;
        uint32_t n = left > APP_BUF ? APP_BUF : (uint32_t)left;
        int status;

        if (n > 0) {
            apr_size_t got;
            apr_status_t rv = modrb_input_read(
                c->input, at, (char *)p + len + MODRB_WIRE_HEADER, n, &got);

            if (rv != APR_SUCCESS || got != n) {
                ap_log_rerror(APLOG_MARK, APLOG_ERR, rv, c->r,
                              "mod_rb: could not read the spooled request "
                              "body");
                return HTTP_INTERNAL_SERVER_ERROR;
            }
            modrb_wire_body_header(p + len, MODRB_WIRE_BODY_IN, n);
            modrb_wire_order_step(&c->order, MODRB_WIRE_BODY_IN, NULL, n);
            len += MODRB_WIRE_HEADER + n;
            at += n;
        }
        if (at == c->input->len) {
            modrb_wire_header_put(p + len, MODRB_WIRE_BODY_END, 0);
            modrb_wire_order_step(&c->order, MODRB_WIRE_BODY_END, NULL, 0);
            len += MODRB_WIRE_HEADER;
        }
        status = app_send(c, p, len);
        if (status != 0 || at == c->input->len) {
            return status;
        }
        len = 0;
#ifdef MODRB_SUP_TEST
        /* The test build: time to do something to the app process meanwhile. */
        if (getenv("MODRB_SUP_TEST_BODY_MS") != NULL) {
            apr_sleep(
                apr_time_from_msec(atoi(getenv("MODRB_SUP_TEST_BODY_MS"))));
        }
#endif
    }
}

/* ---- the response ------------------------------------------------------- */

#define APP_BAD_FRAME "its process sent something that isn't a proper answer"
#define APP_ENDED "its process ended or closed the connection"

/* Move the body bytes that have been read into bb. Returns 1 at the body's end
 * (*how is END's), 0 if more must be read first, or -1 for a bad frame. */
static int app_take(app_conn_t *c, apr_bucket_brigade *bb, int *how) {
    app_frame_t f;
    int rc;

    for (;;) {
        if (c->body_left > 0) {
            apr_size_t n = c->len - c->at;

            if (n == 0) {
                c->need = 0;
                return 0;
            }
            n = n < c->body_left ? n : c->body_left;
            apr_brigade_write(bb, NULL, NULL, (const char *)c->buf + c->at, n);
            c->at += n;
            c->body_left -= n;
            c->body += (apr_off_t)n;
            continue;
        }
        rc = app_frame(c, &f);
        if (rc <= 0) {
            return rc;
        }
        if (f.type == MODRB_WIRE_END) {
            return modrb_wire_end_dec(f.p, f.n, how) == MODRB_WIRE_OK ? 1 : -1;
        }
        if (f.type == MODRB_WIRE_LOG && app_log(c, &f) != 0) {
            return -1;
        }
    }
}

/* Pass bb on. Returns whether the client still takes it. */
static int app_pass(app_conn_t *c, apr_bucket_brigade *bb) {
    apr_status_t rv = ap_pass_brigade(c->r->output_filters, bb);

    apr_brigade_cleanup(bb);
    if (rv == APR_SUCCESS && !c->r->connection->aborted) {
        return 1;
    }
    ap_log_rerror(APLOG_MARK, APLOG_INFO, rv, c->r,
                  "mod_rb: sending the response failed after %" APR_OFF_T_FMT
                  " body bytes (client gone or too slow)",
                  c->body);

    return 0;
}

/* A body that was complete when it was committed, or a file: until its end is
 * here nothing goes to the client, so that a failure is still a clean 502. A
 * body goes on in one brigade, and httpd computes Content-Length. */
static int app_whole(app_conn_t *c, int status, apr_bucket_brigade *bb) {
    int how;
    int rc;

    while ((rc = app_take(c, bb, &how)) == 0) {
        int got = app_recv(c);

        if (got == HOST_SOCK_TIMEOUT) {
            app_poll(c, 0);
        } else if (got != HOST_SOCK_OK) {
            return app_lost(c, HTTP_BAD_GATEWAY,
                            APP_ENDED " before its answer was complete");
        }
    }
    if (rc < 0 || how == MODRB_WIRE_END_BROKEN) {
        return app_lost(c, HTTP_BAD_GATEWAY, APP_BAD_FRAME);
    }
    c->r->status = status;
    if (how == MODRB_WIRE_END_FILE) { /* the order allows it only with one */
        return modrb_send_file(c->r, c->file, c->file_len);
    }
    APR_BRIGADE_INSERT_TAIL(
        bb, apr_bucket_eos_create(c->r->connection->bucket_alloc));
    app_pass(c, bb);

    return OK;
}

/* Any other body, as it comes, each time with a FLUSH, as modrb_send_body does
 * it; the headers alone too, if nothing has followed them yet. If the client is
 * gone the caller closes the socket, and the app's next write raises. */
static int app_stream(app_conn_t *c, int status, apr_bucket_brigade *bb) {
    apr_bucket_alloc_t *alloc = c->r->connection->bucket_alloc;
    apr_off_t passed = 0;
    int first = 1;

    c->r->status = status;
    for (;;) {
        int how = MODRB_WIRE_END_BROKEN;
        const char *why =
            "the app failed after it started (see the app's line)";
        int rc = app_take(c, bb, &how);

        if (rc == 0) {
            int got =
                c->body - passed < APP_BATCH ? app_recv(c) : HOST_SOCK_TIMEOUT;

            if (got == HOST_SOCK_OK) {
                continue;
            }
            if (got != HOST_SOCK_TIMEOUT) {
                why = APP_ENDED;
                rc = -1;
            }
        } else if (rc < 0) {
            why = APP_BAD_FRAME;
        }

        if (rc < 0 || (rc == 1 && how != MODRB_WIRE_END_DONE)) {
            modrb_pass_broken(c->r, bb);
            ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, c->r,
                          "mod_rb: vhost app %s: response truncated after "
                          "%" APR_OFF_T_FMT " body bytes: %s",
                          c->app->name, c->body, why);
            return OK;
        }
        if (rc == 1) {
            APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_eos_create(alloc));
            app_pass(c, bb);
            return OK;
        }
        if (first || !APR_BRIGADE_EMPTY(bb)) {
            APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_flush_create(alloc));
            if (!app_pass(c, bb)) {
                return OK;
            }
            first = 0;
            passed = c->body;
        }
        app_poll(c, 0);
    }
}

static int app_respond(app_conn_t *c, const app_frame_t *f) {
    apr_bucket_brigade *bb =
        apr_brigade_create(c->r->pool, c->r->connection->bucket_alloc);
    modrb_wire_head_t h;
    modrb_wire_str_t name, value;

    if (modrb_wire_head_dec(f->p, f->n, &h) != MODRB_WIRE_OK) {
        return app_lost(c, HTTP_BAD_GATEWAY, APP_BAD_FRAME);
    }
    while (modrb_wire_pair_next(&h.headers, &name, &value)) {
        const char *key =
            modrb_head_name(&c->rec, (const char *)name.p, name.n);

        if (key != NULL) {
            modrb_head_add(&c->rec, key, (const char *)value.p, value.n);
        }
    }
    c->limit = 0;
    /* As in modrb_handler: Range is for file bodies only (finding 31). */
    if (c->file == NULL) {
        apr_table_unset(c->r->headers_in, "Range");
    }

    return h.whole ? app_whole(c, (int)h.status, bb)
                   : app_stream(c, (int)h.status, bb);
}

/* Read until the response starts, then send it. Returns the answer. */
static int app_answer(app_conn_t *c) {
    for (;;) {
        app_frame_t f;
        int rc = app_frame(c, &f);

        if (rc == 0) {
            int status = app_judge(c);

            rc = app_recv(c);
            if (rc == HOST_SOCK_TIMEOUT) {
                if (status != 0) {
                    return status;
                }
                app_poll(c, 0);
            } else if (rc != HOST_SOCK_OK) {
                return app_lost(c, HTTP_BAD_GATEWAY,
                                APP_ENDED " before it answered");
            }
            continue;
        }
        if (rc > 0 && f.type == MODRB_WIRE_HEAD) {
            return app_respond(c, &f);
        }
        if (rc > 0 && f.type == MODRB_WIRE_FAIL) {
            uint32_t status;

            if (modrb_wire_fail_dec(f.p, f.n, &status) == MODRB_WIRE_OK) {
                return (int)status;
            }
            rc = -1;
        }
        if (rc > 0 && f.type == MODRB_WIRE_WORKING) {
            c->limit = 0;
            continue;
        }
        if (rc > 0 && f.type == MODRB_WIRE_FILE_OPEN && app_file(c, &f) == 0) {
            continue;
        }
        if (rc < 0 || f.type != MODRB_WIRE_LOG || app_log(c, &f) != 0) {
            return app_lost(c, HTTP_BAD_GATEWAY, APP_BAD_FRAME);
        }
    }
}

/* ---- the handler -------------------------------------------------------- */

/* The body is here: the rest of the request's way. */
static int app_serve(app_conn_t *c, const modrb_dir_cfg_t *dcfg) {
    apr_time_t queued = apr_time_now(); /* RubyTimeout starts (finding 30) */
    modrb_wire_request_t q;
    apr_size_t cap;
    apr_size_t len;
    apr_time_t timeout;
    unsigned char *p;
    int status;

    modrb_reqview_build(c->r, &c->rec);
    timeout = apr_time_from_sec(c->rec.view->timeout);
    app_request(c, dcfg, &q);
    cap = app_request_size(c, &q);
    if (cap > MODRB_WIRE_MAX) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, c->r,
                      "mod_rb: vhost app %s: the request's address and headers "
                      "are over 1 MiB, the most its process takes",
                      c->app->name);
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    cap += 2 * MODRB_WIRE_HEADER +
           (c->input->len < APP_BUF ? (apr_size_t)c->input->len : APP_BUF);
    p = apr_palloc(c->r->pool, cap);

    status = app_connect(c, queued + (timeout > 0 ? timeout : APP_LOAD_WAIT));
    if (status != 0) {
        return status;
    }
    c->limit = timeout > 0 ? queued + timeout + APP_SILENCE : 0;
    q.held_us = (uint64_t)(apr_time_now() - queued);
    if (app_request_put(c, &q, p, cap, &len) != 0) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, c->r,
                      "mod_rb: vhost app %s: the request can't be encoded",
                      c->app->name);
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    status = app_send_request(c, p, len);
    if (status == 0) {
        /* The app process has the body now: no need for a second one here. */
        modrb_input_release(c->input);
        c->input = NULL;
        c->cap = APP_BUF;
        c->buf = apr_palloc(c->r->pool, c->cap);
        status = app_answer(c);
    }

    if (c->why != NULL && !c->sent) {
        return app_refuse(c->r, c->app, MODRB_APP_REFUSE_CONNECT);
    }
    if (c->why != NULL) {
        ap_log_rerror(
            APLOG_MARK, APLOG_ERR, 0, c->r,
            "mod_rb: vhost app %s: %s; answered %d, since the app may "
            "have acted on the request",
            c->app->name, c->why, status);
    }

    return status;
}

/* modrb_handler, for a virtual host with an app of its own. */
int modrb_app_handler(request_rec *r, const modrb_dir_cfg_t *dcfg,
                      const modrb_app_t *app) {
    app_conn_t c;
    int ready;
    int why;
    int status;

    if (app == NULL) { /* each start has logged it */
        ap_log_rerror(APLOG_MARK, APLOG_DEBUG, 0, r,
                      "mod_rb: this virtual host's app has no process");
        r->connection->keepalive = AP_CONN_CLOSE;
        return HTTP_SERVICE_UNAVAILABLE;
    }
    /* Finding 44: a refusal already known doesn't wait for the body. */
    why = app_look(r, app, &ready);
    if (why >= 0) {
        r->connection->keepalive = AP_CONN_CLOSE;
        return app_refuse(r, app, why);
    }

    memset(&c, 0, sizeof(c));
    c.r = r;
    c.app = app;
    c.rec.host = r;
    c.roots = app_roots(r, dcfg);
    c.input = modrb_input_create();
    if (c.input == NULL) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                      "mod_rb: no memory for the request body");
        return HTTP_INTERNAL_SERVER_ERROR;
    }
    status = modrb_read_body(r, modrb_input_limit(dcfg), c.input);
    if (status == OK) {
        status = app_serve(&c, dcfg);
    }
    if (c.input != NULL) {
        modrb_input_release(c.input);
    }
    host_sock_close(&c.sock);

    return status;
}
