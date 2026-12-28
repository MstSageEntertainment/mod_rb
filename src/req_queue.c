/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - request records and the queue: the Apache side of the hand-off
 * to the Ruby workers. No Ruby headers. No httpd function either (per-vhost
 * apps F4a): its log lines go through modrb_log_error, so the app process can
 * link it too; and no httpd header (F4s): it includes modrb_core.h only.
 */

#include "modrb_core.h"

#include "apr_portable.h" /* apr_os_file_put */
#ifdef _WIN32
#include <windows.h> /* CreateFileW, MultiByteToWideChar */
#endif
#include <stdlib.h> /* malloc, free */
#include <string.h> /* memcpy */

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
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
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

void modrb_refusal_note(modrb_srv_t *s, modrb_refusal_t why) {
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
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_DEBUG, 0, s,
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
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, s,
                        "mod_rb: refused %u request(s) with 503: %s (at most "
                        "one such line per %d s; the rest are counted)",
                        n, modrb_refusal_text[why], MODRB_RESPAWN_WINDOW_SEC);
    }
}

/* Log the count still pending for one reason, and let the next refusal
 * log at once. */
void modrb_refusals_flush(modrb_srv_t *s, modrb_refusal_t why,
                          const char *when) {
    apr_uint32_t n;

    if (why <= MODRB_REFUSE_NONE || why >= MODRB_REFUSE_COUNT) {
        return;
    }

    n = apr_atomic_xchg32(&modrb_refused[why], 0);
    apr_atomic_set64(&modrb_refused_logged[why], 0);

    if (n > 0) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, s,
                        "mod_rb: refused %u more request(s) with 503 (%s) %s",
                        n, modrb_refusal_text[why], when);
    }
}

/* When the child stops: every reason's pending count. */
void modrb_refusals_flush_all(modrb_srv_t *s) {
    int why;

    for (why = MODRB_REFUSE_NONE + 1; why < MODRB_REFUSE_COUNT; why++) {
        modrb_refusals_flush(s, (modrb_refusal_t)why,
                             "before the child stopped");
    }
}

modrb_req_t *modrb_req_create(apr_pool_t *pool, modrb_srv_t *s,
                              const char *what) {
    apr_pool_t *own;
    modrb_req_t *req;

    if (apr_pool_create_unmanaged_ex(&own, NULL, NULL) != APR_SUCCESS) {
        return NULL;
    }

    req = apr_pcalloc(own, sizeof(*req));
    req->own = own;
    req->pool = pool;
    req->s = s;
    /* In own: it goes into error-log lines after the commit, when pool may
     * be gone. */
    req->what = apr_pstrdup(own, what);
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

#ifdef _WIN32
/* apr_os_file_put registers no cleanup on Windows (apr 1.7 file_io/win32/
 * open.c:628-668): close the handle with the pool. A second close after an
 * explicit apr_file_close is a no-op (the handle is INVALID by then). */
static apr_status_t modrb_spool_cleanup(void *data) {
    return apr_file_close(data);
}
#endif

/*
 * A new spool file in dir, open for reading and writing, that no other
 * process can open and that goes away with its last handle.
 *
 * Windows (finding 43): CreateFileW with share mode 0, so every other open
 * fails with a sharing violation while mod_rb holds it, an administrator's
 * included (APR's open always shares read, write and delete). CREATE_NEW
 * under a random name (retried if it exists), FILE_FLAG_DELETE_ON_CLOSE (the
 * OS deletes it also when the process dies), FILE_ATTRIBUTE_TEMPORARY. Who
 * may create names in dir is still dir's ACL; the file inherits it.
 *
 * Elsewhere mkstemp creates it 0600 and it is unlinked at once, as Puma does
 * (client.rb:609-614).
 */
apr_status_t modrb_spool_create(apr_pool_t *p, const char *dir,
                                apr_file_t **f) {
#ifdef _WIN32
    unsigned char rnd[8];
    apr_status_t rv = APR_SUCCESS;
    HANDLE h = INVALID_HANDLE_VALUE;
    int tries;

    for (tries = 0; tries < 16 && h == INVALID_HANDLE_VALUE; tries++) {
        const char *name;
        int wlen;
        wchar_t *w;

        rv = apr_generate_random_bytes(rnd, sizeof(rnd));
        if (rv != APR_SUCCESS) {
            return rv;
        }
        name = apr_psprintf(p, "%s/mod_rb-%02x%02x%02x%02x%02x%02x%02x%02x",
                            dir, rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5],
                            rnd[6], rnd[7]);
        wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1,
                                   NULL, 0);
        if (wlen == 0) {
            return APR_FROM_OS_ERROR(ERROR_NO_UNICODE_TRANSLATION);
        }
        w = apr_palloc(p, wlen * sizeof(wchar_t));
        MultiByteToWideChar(CP_UTF8, 0, name, -1, w, wlen);

        h = CreateFileW(w, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW,
                        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                        NULL);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();

            rv = APR_FROM_OS_ERROR(e);
            if (e != ERROR_FILE_EXISTS && e != ERROR_ALREADY_EXISTS) {
                return rv;
            }
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        return rv;
    }

    rv = apr_os_file_put(
        f, &h, APR_FOPEN_READ | APR_FOPEN_WRITE | APR_FOPEN_BINARY, p);
    if (rv != APR_SUCCESS) {
        CloseHandle(h);
        return rv;
    }
    apr_pool_cleanup_register(p, *f, modrb_spool_cleanup,
                              apr_pool_cleanup_null);

    return APR_SUCCESS;
#else
    char *tmpl = apr_pstrcat(p, dir, "/mod_rb-XXXXXX", NULL);
    apr_status_t rv =
        apr_file_mktemp(f, tmpl,
                        APR_FOPEN_CREATE | APR_FOPEN_READ | APR_FOPEN_WRITE |
                            APR_FOPEN_EXCL | APR_FOPEN_BINARY,
                        p);

    if (rv == APR_SUCCESS) {
        rv = apr_file_remove(tmpl, p);
        if (rv != APR_SUCCESS) {
            apr_file_close(*f);
        }
    }

    return rv;
#endif
}

/* From memory to a spool file in dir, once the body outgrows the memory
 * limit (or from the start, when its length says it will). */
modrb_spool_rc_t modrb_input_spool(modrb_input_t *in, const char *dir,
                                   apr_status_t *rv) {
    *rv = APR_SUCCESS;

    if (dir == NULL) {
        return MODRB_SPOOL_NONE;
    }

    *rv = modrb_spool_create(in->own, dir, &in->file);
    if (*rv == APR_SUCCESS && in->len > 0) {
        *rv = apr_file_write_full(in->file, in->mem, (apr_size_t)in->len, NULL);
    }

    if (*rv != APR_SUCCESS) {
        return MODRB_SPOOL_FAILED;
    }

    in->mem = NULL; /* its bytes stay in in->own: at most the limit */
    return MODRB_SPOOL_OK;
}

/* Append n bytes of body: to memory while it fits in limit, else to a spool
 * file in dir. Memory grows by doubling, so a body of unknown length costs
 * at most twice the limit before it is spooled. */
modrb_spool_rc_t modrb_input_append(modrb_input_t *in, apr_off_t limit,
                                    const char *dir, const char *data,
                                    apr_size_t n, apr_status_t *rv) {
    *rv = APR_SUCCESS;

    if (in->file == NULL && in->len + (apr_off_t)n > limit) {
        modrb_spool_rc_t rc = modrb_input_spool(in, dir, rv);

        if (rc != MODRB_SPOOL_OK) {
            return rc;
        }
    }

    if (in->file != NULL) {
        *rv = apr_file_write_full(in->file, data, n, NULL);
        if (*rv != APR_SUCCESS) {
            return MODRB_SPOOL_FAILED;
        }
    } else {
        apr_size_t need = (apr_size_t)in->len + n;

        if (need > in->mem_cap) {
            apr_size_t cap = in->mem_cap * 2;
            char *mem;

            if (cap < need) {
                cap = need < 8192 ? 8192 : need;
            }
            if ((apr_off_t)cap > limit) {
                cap = (apr_size_t)limit;
            }

            mem = apr_palloc(in->own, cap);
            if (in->len > 0) {
                memcpy(mem, in->mem, (apr_size_t)in->len);
            }
            in->mem = mem;
            in->mem_cap = cap;
        }

        memcpy(in->mem + in->len, data, n);
    }

    in->len += (apr_off_t)n;

    return MODRB_SPOOL_OK;
}

const char *modrb_file_rc_text(modrb_file_rc_t rc) {
    switch (rc) {
    case MODRB_FILE_OK:
        return "ok";
    case MODRB_FILE_RELATIVE:
        return "not an absolute path";
    case MODRB_FILE_NOT_FOUND:
        return "no such file";
    case MODRB_FILE_NOT_REGULAR:
        return "not a regular file";
    case MODRB_FILE_OUTSIDE:
        return "outside every RubySendfileRoot";
    default:
        return "could not be opened";
    }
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
