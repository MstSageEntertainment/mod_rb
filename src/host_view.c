/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the request's view for the worker, as the app process supplies it
 * (per-vhost apps F4b): the response head, log lines and file requests the
 * worker asks of its host. Plain C, no Ruby headers, no httpd. The connection
 * struct and the LOG queue and FILE_OPEN round trip live in the struct behind
 * req->host (host.h); after the commit the worker touches neither it nor
 * req->pool, so what is stored here outlives nothing the worker reads.
 */

#include "host.h"

#include <stdarg.h> /* va_list */
#include <string.h> /* strlen */

/*
 * The response header's name, copied into the request's pool. The host does
 * not drop or rewrite a header: Content-Length and the
 * hop-by-hop headers go through as the app gave them, and httpd filters them.
 * So unlike the module's, this never returns NULL. The worker, before the
 * commit.
 */
const char *modrb_head_name(modrb_req_t *req, const char *name,
                            apr_size_t len) {
    return apr_pstrmemdup(req->pool, name, len);
}

/* One response header value (len bytes), stored as the app gave it. Rack 2
 * joined multiple values with "\n", so each line becomes its own header; the
 * connection thread sends them all in HEAD. The worker, before the commit. */
void modrb_head_add(modrb_req_t *req, const char *name, const char *val,
                    apr_size_t len) {
    host_req_t *hr = req->host;
    char *copy = apr_pstrmemdup(req->pool, val, len);
    char *last = NULL;
    char *line;

    if (hr->headers == NULL) {
        hr->headers = apr_table_make(req->pool, 8);
    }
    for (line = apr_strtok(copy, "\n", &last); line != NULL;
         line = apr_strtok(NULL, "\n", &last)) {
        apr_table_add(hr->headers, name, line);
    }
}

/* A response header's value, removed from the response (X-Sendfile); NULL if
 * the app didn't set it. The copy is in the request's pool. */
const char *modrb_head_take(modrb_req_t *req, const char *name) {
    host_req_t *hr = req->host;
    const char *val;

    if (hr->headers == NULL) {
        return NULL;
    }
    val = apr_table_get(hr->headers, name);
    if (val == NULL) {
        return NULL;
    }
    val = apr_pstrdup(req->pool, val);
    apr_table_unset(hr->headers, name);
    return val;
}

int modrb_head_has(modrb_req_t *req, const char *name) {
    host_req_t *hr = req->host;
    return hr->headers != NULL && apr_table_get(hr->headers, name) != NULL;
}

/* A copy of len bytes in the request's pool, for the worker before the
 * commit. */
const char *modrb_req_strdup(modrb_req_t *req, const char *s, apr_size_t len) {
    return apr_pstrmemdup(req->pool, s, len);
}

/*
 * The file request (step 5c's to_path and X-Sendfile alike). The app process
 * never opens the file: this posts the path and origin into the host struct
 * under req->mutex, wakes the connection thread on req->cond, then waits on
 * the host struct's own condition (file_cond, under file_lock) for the
 * answer. rb_rack.c calls it with no unblocking function, so a kill or a
 * timeout cannot end the wait: the connection thread always answers, with
 * MODRB_FILE_ERROR if the socket died.
 */
modrb_file_rc_t modrb_req_file_open(modrb_req_t *req, int origin,
                                    const char *path, apr_file_t **fp,
                                    apr_off_t *len, apr_status_t *rv) {
    host_req_t *hr = req->host;

    apr_thread_mutex_lock(req->mutex);
    hr->file_requested = 1;
    hr->file_origin = origin;
    hr->file_path = path; /* in the request's pool; lives to the commit */
    apr_thread_cond_broadcast(req->cond);
    apr_thread_mutex_unlock(req->mutex);

    apr_thread_mutex_lock(hr->file_lock);
    while (!hr->file_done) {
        apr_thread_cond_wait(hr->file_cond, hr->file_lock);
    }
    apr_thread_mutex_unlock(hr->file_lock);

    *len = hr->file_len;
    *rv = hr->file_status;
    if (hr->file_rc == MODRB_FILE_OK) {
        /* A non-NULL placeholder. The app process never opens the file - httpd
         * sends it - so req->file only has to be non-NULL for
         * conn_send_response to take the END_FILE path; nothing here or in the
         * core dereferences it. */
        static const char host_file_placeholder = 0;
        *fp = (apr_file_t *)&host_file_placeholder;
    }
    return hr->file_rc;
}

/*
 * A log line about the request: queued as a LOG frame under req->mutex (the
 * queue lives behind req->host, protected by that lock), with
 * req->cond signalled so lines go out during a long request. The connection
 * thread drains them when it next writes; this never touches the socket or
 * waits for it. The level is checked at call time: a line above the host's log
 * level is filtered here - not queued, and not counted as dropped, since it
 * was never going to be sent - exactly as modrb_log_error filters at stderr.
 * A line is never dropped because a lock is busy (the lock is taken, not
 * tried); only a full queue drops, and it counts those.
 */
void modrb_req_log(const char *file, int line, modrb_req_t *req, int level,
                   apr_status_t rv, const char *fmt, ...) {
    host_req_t *hr = req->host;
    char buf[MODRB_LOG_LINE_MAX];
    va_list ap;

    (void)file;
    (void)line;

    if (level > modrb_host_log_level) {
        return;
    }

    va_start(ap, fmt);
    apr_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    apr_thread_mutex_lock(req->mutex);
    if (hr->logq_next < MODRB_HOST_LOG_QUEUE) {
        modrb_wire_buf_t b;
        modrb_wire_buf_init(&b, hr->logq[hr->logq_next], MODRB_HOST_LOG_FRAME);
        modrb_wire_log_enc(&b, level, (uint32_t)rv, buf, strlen(buf));
        if (modrb_wire_frame_end(&b) == MODRB_WIRE_OK) {
            hr->logq_len[hr->logq_next] = b.len;
            hr->logq_next++;
        } else {
            hr->log_dropped++;
        }
    } else {
        hr->log_dropped++;
    }
    apr_thread_cond_broadcast(req->cond);
    apr_thread_mutex_unlock(req->mutex);
}

/*
 * Escape a string for a log line, exactly as ap_escape_logitem does (httpd
 * server/util.c, checked against trunk): the characters it escapes are the
 * control characters, DEL, the high-bit characters, the double quote (which
 * delimits the request in the log) and the backslash (used for escaping) -
 * \b \n \r \t \v with their letter, the quote and backslash with a backslash,
 * and every other escaped character as \x with two lower-case hex digits
 * (c2x_table "0123456789abcdef"). A request value can then never end or fake
 * a log line. The module calls ap_escape_logitem itself; the host has no
 * httpd, so this matches it byte for byte. The escaped set is the C-locale
 * reading of httpd's generated T_ESCAPE_LOGITEM table (gen_test_char.c:
 * "c && (!apr_isprint(c) || c == '\"' || c == '\\' || apr_iscntrl(c))").
 */
const char *modrb_req_escape(modrb_req_t *req, const char *s) {
    static const char conv[] = "0123456789abcdef";
    const unsigned char *p;
    apr_size_t length, escapes = 0;
    char *ret, *d;

    if (s == NULL) {
        return NULL;
    }

    /* How many characters need escaping, and the input's length with its NUL.
     */
    for (p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x20 || *p >= 0x7f || *p == '"' || *p == '\\') {
            escapes++;
        }
    }
    length = (apr_size_t)(p - (const unsigned char *)s) + 1;

    /* Fast path: nothing to escape. */
    if (escapes == 0) {
        return apr_pmemdup(req->pool, s, length);
    }

    /* Each escaped character takes up to 3 extra bytes (\xHH for one). */
    ret = apr_palloc(req->pool, length + 3 * escapes);
    d = ret;
    for (p = (const unsigned char *)s; *p; ++p) {
        unsigned char c = *p;

        if (c < 0x20 || c >= 0x7f || c == '"' || c == '\\') {
            *d++ = '\\';
            switch (c) {
            case '\b':
                *d++ = 'b';
                break;
            case '\n':
                *d++ = 'n';
                break;
            case '\r':
                *d++ = 'r';
                break;
            case '\t':
                *d++ = 't';
                break;
            case '\v':
                *d++ = 'v';
                break;
            case '\\':
            case '"':
                *d++ = (char)c;
                break;
            default:
                *d++ = 'x';
                *d++ = conv[c >> 4];
                *d++ = conv[c & 0xf];
            }
        } else {
            *d++ = (char)c;
        }
    }
    *d = '\0';

    return ret;
}
