/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - request records and the queue: the Apache side of the hand-off
 * to the Ruby workers. No Ruby headers: this file includes mod_rb.h only.
 */

#include "mod_rb.h"

#include <stdlib.h> /* malloc, free */
#include <string.h> /* memcpy */

APLOG_USE_MODULE(rb);

/* The child's VM, set once by modrb_vm_start (rb_vm.c) after the workers
 * exist; read only here. */
static modrb_vm_t *modrb_vm = NULL;

void modrb_vm_set(modrb_vm_t *vm) { modrb_vm = vm; }

/*
 * Answer every still-queued request with status and drop the queue's
 * reference to each. Writes only status and done (plus a broadcast) under
 * that request's mutex, and its refs atomically; never touches r. An entry
 * a handler already abandoned is just released.
 */
void modrb_vm_drain(modrb_vm_t *vm, int status) {
    void *item;
    int n = 0;

    while (apr_queue_trypop(vm->queue, &item) == APR_SUCCESS) {
        modrb_req_t *req = item;

        apr_thread_mutex_lock(req->mutex);

        if (!req->abandoned && !req->claimed && !req->done) {
            req->status = status;
            req->done = 1;
            apr_thread_cond_broadcast(req->cond);
        }

        apr_thread_mutex_unlock(req->mutex);
        modrb_req_release(req);
        n++;
    }

    if (n > 0) {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                     "mod_rb: drained %d queued request(s)", n);
    }
}

/*
 * Never blocks: once handlers can abandon queued requests, the queue can
 * hold more entries than there are Apache threads, so it can fill.
 * APR_EAGAIN means full. APR_EINVAL means refused, and *why says which
 * check refused it, decided here rather than asked again by the caller
 * (a worker could start, or the VM begin stopping, in between). A queue
 * already terminated (APR_EOF) is the VM stopping.
 */
apr_status_t modrb_vm_submit(modrb_req_t *req, modrb_refusal_t *why) {
    apr_status_t rv;

    *why = modrb_vm_refusal();
    if (*why != MODRB_REFUSE_NONE) {
        return APR_EINVAL;
    }

    rv = apr_queue_trypush(modrb_vm->queue, req);
    if (rv == APR_EOF) {
        *why = MODRB_REFUSE_STOPPING;
        return APR_EINVAL;
    }

    return rv;
}

/* Every refusal known before a request is queued: the app failed, no app
 * loaded, or modrb_vm_unavailable. MODRB_REFUSE_NONE if it may be queued
 * (a full queue shows only at the push). The handler asks this before it
 * reads the body too (finding 44), and modrb_vm_submit asks again. */
modrb_refusal_t modrb_vm_refusal(void) {
    /* First: a failed app's child may have no VM at all (finding 33). */
    if (modrb_abort_failed()) {
        return MODRB_REFUSE_FAILED;
    }

    if (modrb_vm == NULL || !modrb_vm->app_loaded) {
        return MODRB_REFUSE_NO_APP;
    }

    return modrb_vm_unavailable();
}

/* Stopping, or no worker alive right now: queued requests can't be served.
 * MODRB_REFUSE_NONE if they can. */
modrb_refusal_t modrb_vm_unavailable(void) {
    /* Unix: also set by a sibling child, through the shared counter. */
    if (modrb_abort_failed()) {
        return MODRB_REFUSE_FAILED;
    }

    if (modrb_vm == NULL) {
        return MODRB_REFUSE_NONE;
    }

    if (apr_atomic_read32(&modrb_vm->stopping) != 0) {
        return MODRB_REFUSE_STOPPING;
    }

    if (apr_atomic_read32(&modrb_vm->no_workers) != 0) {
        return MODRB_REFUSE_NO_WORKERS;
    }

    return MODRB_REFUSE_NONE;
}

/*
 * Refusal logging (finding 16): at most one error line per reason per
 * MODRB_RESPAWN_WINDOW_SEC, carrying how many requests were refused since
 * the last one; the deferral's crit line is limited the same way. Handler
 * threads race here, so the count and the time of the last line are only
 * ever touched through APR atomics, and a compare-and-swap on the time
 * picks one thread per window to write the line. A refusal that lands
 * after the winner took the count is counted towards the next line or a
 * flush, so none is lost while the child lives; modrb_refusals_flush_all
 * runs when the child stops. Every refused request still gets its 503 and
 * its access-log line.
 */
static const char *const modrb_refusal_text[MODRB_REFUSE_COUNT] = {
    "", "no Ruby app loaded", "no live Ruby worker (replacement deferred)",
    "the Ruby VM is stopping", "the app aborted too often"};
static volatile apr_uint32_t modrb_refused[MODRB_REFUSE_COUNT];
static volatile apr_uint64_t modrb_refused_logged[MODRB_REFUSE_COUNT];

void modrb_refusal_note(server_rec *s, modrb_refusal_t why) {
    apr_uint64_t window =
        (apr_uint64_t)apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC);
    apr_uint64_t now;
    apr_uint64_t last;
    apr_uint32_t n;

    if (why <= MODRB_REFUSE_NONE || why >= MODRB_REFUSE_COUNT) {
        return;
    }

    /* The VM's server, as the supervisor and the flushes log, so the
     * refusal lines stay in one log even if a vhost gets its own ErrorLog;
     * the request's server only when there is no VM (no app loaded). */
    if (modrb_vm != NULL) {
        s = modrb_vm->s;
    }

    /* Finding 33: the one error line was logged when the app failed; each
     * refused request only at debug. */
    if (why == MODRB_REFUSE_FAILED) {
        ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, s,
                     "mod_rb: refused a request with 503: %s; serving 503 "
                     "until httpd is restarted",
                     modrb_refusal_text[why]);
        return;
    }

    apr_atomic_inc32(&modrb_refused[why]);

    now = (apr_uint64_t)apr_time_now();
    last = apr_atomic_read64(&modrb_refused_logged[why]);
    if (last != 0 && now - last < window) {
        return;
    }

    if (apr_atomic_cas64(&modrb_refused_logged[why], now, last) != last) {
        return; /* another thread took this window */
    }

    n = apr_atomic_xchg32(&modrb_refused[why], 0);
    if (n > 0) {
        ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                     "mod_rb: refused %u request(s) with 503: %s (at most "
                     "one such line per %d s; the rest are counted)",
                     n, modrb_refusal_text[why], MODRB_RESPAWN_WINDOW_SEC);
    }
}

/* Log the count still pending for one reason, and let the next refusal
 * log at once. */
void modrb_refusals_flush(server_rec *s, modrb_refusal_t why,
                          const char *when) {
    apr_uint32_t n;

    if (why <= MODRB_REFUSE_NONE || why >= MODRB_REFUSE_COUNT) {
        return;
    }

    n = apr_atomic_xchg32(&modrb_refused[why], 0);
    apr_atomic_set64(&modrb_refused_logged[why], 0);

    if (n > 0) {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb: refused %u more request(s) with 503 (%s) %s", n,
                     modrb_refusal_text[why], when);
    }
}

/* When the child stops: every reason's pending count. */
void modrb_refusals_flush_all(server_rec *s) {
    int why;

    for (why = MODRB_REFUSE_NONE + 1; why < MODRB_REFUSE_COUNT; why++) {
        modrb_refusals_flush(s, (modrb_refusal_t)why,
                             "before the child stopped");
    }
}

modrb_req_t *modrb_req_create(request_rec *r) {
    apr_pool_t *own;
    modrb_req_t *req;

    if (apr_pool_create_unmanaged_ex(&own, NULL, NULL) != APR_SUCCESS) {
        return NULL;
    }

    req = apr_pcalloc(own, sizeof(*req));
    req->own = own;
    req->pool = r->pool;
    req->r = r;
    req->s = r->server;
    /* Escaped: it goes into error-log lines after the commit. */
    req->what =
        ap_escape_logitem(own, apr_pstrcat(own, r->method, " ", r->uri, NULL));
    /* queued is set by the handler once the body has been read: RubyTimeout
     * measures the app, not the upload (finding 30). */
    apr_atomic_set32(&req->refs, 2);

    if (apr_thread_mutex_create(&req->mutex, APR_THREAD_MUTEX_DEFAULT, own) !=
            APR_SUCCESS ||
        apr_thread_cond_create(&req->cond, own) != APR_SUCCESS ||
        apr_thread_cond_create(&req->space_cond, own) != APR_SUCCESS) {
        apr_pool_destroy(own);
        return NULL;
    }

    return req;
}

/*
 * Drop one reference. Callers have already unlocked req->mutex and touch
 * nothing in req afterwards; whoever drops the last one frees the chunks
 * still queued and the pool, and with it the mutex and conds.
 */
void modrb_req_release(modrb_req_t *req) {
    if (apr_atomic_dec32(&req->refs) == 0) {
        if (req->input != NULL) {
            modrb_input_release(req->input);
        }
        modrb_chan_free(req->head);
        apr_pool_destroy(req->own);
    }
}

/*
 * Request bodies (finding 30). An unmanaged pool, like the record's, because
 * the last reference may be dropped on any thread: the handler's, a worker's,
 * or wherever Ruby's GC frees rack.input's object.
 */
modrb_input_t *modrb_input_create(void) {
    apr_pool_t *own;
    modrb_input_t *in;

    if (apr_pool_create_unmanaged_ex(&own, NULL, NULL) != APR_SUCCESS) {
        return NULL;
    }

    in = apr_pcalloc(own, sizeof(*in));
    in->own = own;
    apr_atomic_set32(&in->refs, 1);

    return in;
}

void modrb_input_retain(modrb_input_t *in) { apr_atomic_inc32(&in->refs); }

/* The last release destroys the pool, and with it closes the spool file,
 * which then disappears (see modrb_input_t). */
void modrb_input_release(modrb_input_t *in) {
    if (apr_atomic_dec32(&in->refs) == 0) {
        apr_pool_destroy(in->own);
    }
}

/*
 * Up to n bytes of the body from pos into dst; *got says how many (0 at the
 * end). Plain C, no Ruby: the worker calls it without the GVL for a spooled
 * body. Seeks before every read, so callers need not track the file's
 * position. A spool file shorter than len is an error (APR_EOF).
 */
apr_status_t modrb_input_read(modrb_input_t *in, apr_off_t pos, char *dst,
                              apr_size_t n, apr_size_t *got) {
    apr_status_t rv;
    apr_off_t at = pos;

    *got = 0;

    if (pos >= in->len) {
        return APR_SUCCESS;
    }

    if ((apr_off_t)n > in->len - pos) {
        n = (apr_size_t)(in->len - pos);
    }

    if (in->file == NULL) {
        memcpy(dst, in->mem + pos, n);
        *got = n;
        return APR_SUCCESS;
    }

    rv = apr_file_seek(in->file, APR_SET, &at);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    rv = apr_file_read_full(in->file, dst, n, got);

    return rv == APR_SUCCESS || *got == n ? APR_SUCCESS : rv;
}

/*
 * The chunk channel (step 5a). Plain C, so the worker calls it with or
 * without the GVL; each function takes req->mutex for itself and never
 * blocks while holding it, except modrb_chan_wait_room, which the worker
 * calls without the GVL (rb_thread_call_without_gvl, modrb_chan_unblock).
 * Chunks are malloc'd so that the handler can hand them to heap buckets
 * without a copy, and so that nothing after the commit allocates from
 * r->pool on the worker's thread.
 */
modrb_chunk_t *modrb_chunk_new(const char *data, apr_size_t len) {
    modrb_chunk_t *c = malloc(sizeof(*c) + len);

    if (c != NULL) {
        c->next = NULL;
        c->len = len;
        memcpy(c->data, data, len);
    }

    return c;
}

void modrb_chan_free(modrb_chunk_t *c) {
    while (c != NULL) {
        modrb_chunk_t *next = c->next;

        free(c);
        c = next;
    }
}

/* Queue a chunk (taking it over). Never waits: before the commit the
 * channel holds less than MODRB_COMMIT_BYTES plus one chunk, and after it
 * the worker first waits for room (modrb_chan_has_room/wait_room). */
modrb_put_t modrb_chan_put(modrb_req_t *req, modrb_chunk_t *c) {
    apr_thread_mutex_lock(req->mutex);

    if (req->client_gone) {
        apr_thread_mutex_unlock(req->mutex);
        free(c);
        return MODRB_PUT_GONE;
    }

    if (req->tail != NULL) {
        req->tail->next = c;
    } else {
        req->head = c;
    }

    req->tail = c;
    req->queued_bytes += c->len;

    if (req->committed) {
        apr_thread_cond_broadcast(req->cond);
    }

    apr_thread_mutex_unlock(req->mutex);

    return MODRB_PUT_OK;
}

/* Whether a chunk of len bytes may be queued now. A chunk bigger than the
 * limit goes into an empty channel. A gone client counts as room: the put
 * then reports it. */
int modrb_chan_has_room(modrb_req_t *req, apr_size_t len) {
    int room;

    apr_thread_mutex_lock(req->mutex);
    room = req->client_gone || req->queued_bytes == 0 ||
           req->queued_bytes + len <= MODRB_CHAN_LIMIT;
    req->want = len;
    apr_thread_mutex_unlock(req->mutex);

    return room;
}

/* Without the GVL: wait until there is room for req->want bytes, the client
 * is gone, or modrb_chan_unblock wakes it. The caller checks again. */
void *modrb_chan_wait_room(void *data) {
    modrb_req_t *req = data;

    apr_thread_mutex_lock(req->mutex);

    while (!req->client_gone && !req->wake && req->queued_bytes != 0 &&
           req->queued_bytes + req->want > MODRB_CHAN_LIMIT) {
        apr_thread_cond_wait(req->space_cond, req->mutex);
    }

    req->wake = 0;
    apr_thread_mutex_unlock(req->mutex);

    return NULL;
}

/* Unblocking function for modrb_chan_wait_room. Same contract as the other
 * unblocking functions: no Ruby calls, any thread, any number of times. */
void modrb_chan_unblock(void *data) {
    modrb_req_t *req = data;

    apr_thread_mutex_lock(req->mutex);
    req->wake = 1;
    apr_thread_cond_broadcast(req->space_cond);
    apr_thread_mutex_unlock(req->mutex);
}

/* The response starts: status (headers are already in r) is final, and from
 * here the worker no longer touches r. eof: the body has ended too. */
void modrb_chan_commit(modrb_req_t *req, int status, int eof) {
    apr_thread_mutex_lock(req->mutex);
    req->status = status;
    req->committed = 1;
    req->eof = eof;
    apr_thread_cond_broadcast(req->cond);
    apr_thread_mutex_unlock(req->mutex);
}

/* After the commit: the body has ended. (A failure after the commit sets
 * broken when the worker finishes the request.) */
void modrb_chan_end(modrb_req_t *req) {
    apr_thread_mutex_lock(req->mutex);
    req->eof = 1;
    apr_thread_cond_broadcast(req->cond);
    apr_thread_mutex_unlock(req->mutex);
}

/* Step 5b: a streaming body's flush after the commit. Every chunk already
 * goes out with a FLUSH; this makes the handler pass one even when nothing
 * is queued, so a committed response's headers reach the client before its
 * first byte. */
void modrb_chan_flush(modrb_req_t *req) {
    apr_thread_mutex_lock(req->mutex);
    req->flush = 1;
    apr_thread_cond_broadcast(req->cond);
    apr_thread_mutex_unlock(req->mutex);
}
