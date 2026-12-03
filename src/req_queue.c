/*
 * mod_rb - request records and the queue: the Apache side of the hand-off
 * to the Ruby workers. No Ruby headers: this file includes mod_rb.h only.
 */

#include "mod_rb.h"

APLOG_USE_MODULE(rb);

/* The child's VM, set once by modrb_vm_start (rb_vm.c) after the workers
 * exist; read only here. */
static modrb_vm_t *modrb_vm = NULL;

void modrb_vm_set(modrb_vm_t *vm) { modrb_vm = vm; }

/*
 * Answer every still-queued request with status and drop the queue's
 * reference to each. Writes only failed, status and done (plus a broadcast)
 * under that request's mutex, and its refs atomically; never touches r. An
 * entry a handler already abandoned is just released.
 */
void modrb_vm_drain(modrb_vm_t *vm, int status) {
    void *item;
    int n = 0;

    while (apr_queue_trypop(vm->queue, &item) == APR_SUCCESS) {
        modrb_req_t *req = item;

        apr_thread_mutex_lock(req->mutex);

        if (!req->abandoned && !req->claimed && !req->done) {
            req->failed = 1;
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
 * APR_EAGAIN means full.
 */
apr_status_t modrb_vm_submit(modrb_req_t *req) {
    if (modrb_vm == NULL || !modrb_vm->app_loaded || modrb_vm_unavailable()) {
        return APR_EINVAL;
    }

    return apr_queue_trypush(modrb_vm->queue, req);
}

/* Stopping, or no worker alive right now: queued requests can't be served. */
int modrb_vm_unavailable(void) {
    return modrb_vm != NULL && (apr_atomic_read32(&modrb_vm->stopping) != 0 ||
                                apr_atomic_read32(&modrb_vm->no_workers) != 0);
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
    req->queued = apr_time_now();
    apr_atomic_set32(&req->refs, 2);

    if (apr_thread_mutex_create(&req->mutex, APR_THREAD_MUTEX_DEFAULT, own) !=
            APR_SUCCESS ||
        apr_thread_cond_create(&req->cond, own) != APR_SUCCESS) {
        apr_pool_destroy(own);
        return NULL;
    }

    return req;
}

/*
 * Drop one reference. Callers have already unlocked req->mutex and touch
 * nothing in req afterwards; whoever drops the last one frees the pool, and
 * with it the mutex and cond.
 */
void modrb_req_release(modrb_req_t *req) {
    if (apr_atomic_dec32(&req->refs) == 0) {
        apr_pool_destroy(req->own);
    }
}
