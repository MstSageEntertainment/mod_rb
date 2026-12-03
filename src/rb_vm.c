/* mod_rb - Ruby VM thread: startup, request dispatch, shutdown */

#include "mod_rb.h"
#include "ruby/internal/memory.h"

APLOG_USE_MODULE(rb);

#ifdef WIN32
/*
 * ruby_init installs a console control handler that claims Ctrl+C before
 * Apache's sees t. Windows calls handlers in reverse reistration order,
 * so registering ours after  ruby_init uts it in front.
 *
 * ap_signal_parent is exported by libhttpd but declared only in the winnt
 * MPM's private header, so it is decclared here. The enum ordere matches
 * httpd's and has been stable since 2.0
 */
typedef enum {
    MODRB_SIGNAL_PARENT_SHUTDOWN,
    MODRB_SIGNAL_PARENT_RESTART,
    MODRB_SIGNAL_PARENT_RESTART_GRACEFUL
} modrb_signal_parent_e;

AP_DECLARE(void) ap_signal_parent(modrb_signal_parent_e type);

static BOOL WINAPI modrb_console_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        ap_signal_parent(MODRB_SIGNAL_PARENT_SHUTDOWN);
        return true;
    default:
        return false;
    }
}
#endif /* ifdef WIN32 */

static modrb_vm_t *modrb_vm = NULL;

static VALUE modrb_full_message(VALUE err) {
    return rb_funcall(err, rb_intern("full_message"), 0);
}

void modrb_log_exception(server_rec *s, const char *what) {
    int state = 0;
    VALUE err = rb_errinfo();
    VALUE msg = rb_protect(modrb_full_message, err, &state);

    ap_log_error(APLOG_MARK, APLOG_ERR, 0, s, "mod_rb: %s: %s", what,
                 (state || !RB_TYPE_P(msg, T_STRING))
                     ? "(could not format exception)"
                     : RSTRING_PTR(msg));
    rb_set_errinfo(Qnil);
}

static VALUE modrb_load_app(VALUE arg) {
    const char *path = (const char *)arg;
    VALUE src =
        rb_funcall(rb_cFile, rb_intern("read"), 1, rb_str_new_cstr(path));

    return rb_funcall(Qnil, rb_intern("eval"), 4, src,
                      rb_const_get(rb_cObject, rb_intern("TOPLEVEL_BINDING")),
                      rb_str_new_cstr(path), INT2FIX(1));
}

/* What a worker's queue wait ended with (modrb_worker_t.pop_rc). */
enum {
    MODRB_POP_INTERRUPTED, /* APR_EINTR, or the wait never ran: wait again */
    MODRB_POP_ITEM,        /* a request was popped */
    MODRB_POP_STOP         /* the queue was terminated, or a hard error */
};

/*
 * One worker slot. Only the worker's own thread touches it while that thread
 * lives; its exit handler hands it to the supervisor last, and from then on
 * only the supervisor touches it, until it starts a replacement in it.
 */
typedef struct modrb_worker {
    modrb_vm_t *vm;
    int index;
    int pop_rc;
    modrb_req_t *current;    /* popped and not yet released */
    const char *exit_reason; /* set before a normal return from the loop */
} modrb_worker_t;

/*
 * Runs without the GVL. apr_queue_pop waits with a single condition wait
 * and returns APR_EINTR whenever it wakes to an empty queue (an interrupt or
 * a spurious wake-up), so APR_EINTR means "wait again", not "stop". Only
 * APR_EOF (terminated) ends the worker. pop_rc is preset by the caller, so a
 * wait that never runs also reads as interrupted.
 */
static void *modrb_queue_pop(void *data) {
    modrb_worker_t *w = data;
    void *item = NULL;
    apr_status_t rv = apr_queue_pop(w->vm->queue, &item);

    if (rv == APR_SUCCESS) {
        /* Recorded before the GVL is retaken: if the worker dies at Ruby's
         * interrupt check right after this call, its exit handler sees it. */
        w->current = item;
        w->pop_rc = MODRB_POP_ITEM;
        return item;
    }

    if (rv != APR_EINTR) {
        if (rv != APR_EOF) {
            ap_log_error(APLOG_MARK, APLOG_ERR, rv, w->vm->s,
                         "mod_rb: worker %d: waiting for requests failed",
                         w->index);
        }
        w->pop_rc = MODRB_POP_STOP;
    }

    return NULL;
}

/*
 * Unblocking function for a worker's queue wait (rb_thread_call_without_gvl).
 * Ruby calls it when another thread interrupts this worker (Thread#kill,
 * Thread#raise; ruby/thread.h). Ruby does not document which thread calls it
 * or whether the GVL is held; on 4.0.9 it ran on the interrupting thread with
 * the GVL held, once per interrupt. This function assumes none of that:
 *   - no Ruby calls: C and APR only;
 *   - safe from any thread, with or without the GVL;
 *   - safe to call any number of times (each call is one more broadcast).
 * apr_queue_interrupt_all locks the queue mutex, broadcasts not_empty and
 * not_full, and unlocks; it sets no flag (apr-util 1.6 misc/apr_queue.c).
 * Every worker blocked in apr_queue_pop wakes and, finding the queue still
 * empty, returns APR_EINTR and loops; only the target dies, at Ruby's
 * interrupt check after the call returns. A worker not yet waiting misses
 * the broadcast; if it then pops a request and dies, its exit handler
 * requeues it.
 */
static void modrb_queue_unblock(void *data) {
    modrb_vm_t *vm = data;

    apr_queue_interrupt_all(vm->queue);
}

/*
 * The worker's exit handler (the ensure half of modrb_worker_main). Runs on
 * the worker's thread on any exit: a normal return, Thread#kill, or an
 * exception outside a request; possibly while the thread is being unwound.
 * It makes no Ruby call (one could be interrupted again), and takes
 * req->mutex and then vm->sup_mutex, never both at once.
 *
 * A request the worker popped but never claimed has had no Ruby run for it,
 * so it goes back on the queue (at the back; req->queued is untouched, so its
 * budget keeps counting from arrival). Only if that fails does it get a 503.
 * A claimed one gets a 500. Whoever clears w->current owns its reference.
 */
static VALUE modrb_worker_exit(VALUE arg) {
    modrb_worker_t *w = (modrb_worker_t *)arg;
    modrb_vm_t *vm = w->vm;
    modrb_req_t *req = w->current;

    w->current = NULL;

    if (req != NULL) {
        int requeue = 0;

        apr_thread_mutex_lock(req->mutex);

        if (!req->done && !req->abandoned) {
            if (req->claimed) {
                req->failed = 1;
                req->status = HTTP_INTERNAL_SERVER_ERROR;
                req->done = 1;
                apr_thread_cond_broadcast(req->cond);
            } else {
                requeue = 1;
            }
        }

        apr_thread_mutex_unlock(req->mutex);

        if (requeue && !apr_atomic_read32(&vm->stopping) &&
            apr_queue_trypush(vm->queue, req) == APR_SUCCESS) {
            /* The queue keeps the reference this worker held. */
            ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, vm->s,
                         "mod_rb: requeued a request popped by worker %d",
                         w->index);
        } else {
            if (requeue) {
                apr_thread_mutex_lock(req->mutex);

                if (!req->done && !req->abandoned) {
                    req->failed = 1;
                    req->status = HTTP_SERVICE_UNAVAILABLE;
                    req->done = 1;
                    apr_thread_cond_broadcast(req->cond);
                }

                apr_thread_mutex_unlock(req->mutex);
            }

            modrb_req_release(req);
        }
    }

    if (w->exit_reason != NULL) {
        ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, vm->s,
                     "mod_rb: worker %d exited: %s", w->index,
                     w->exit_reason);
    } else {
        ap_log_error(APLOG_MARK, APLOG_ERR, 0, vm->s,
                     "mod_rb: worker %d exited: ended by Thread#kill or an "
                     "exception outside a request",
                     w->index);
    }

    /* Last access to w: the supervisor may reuse the slot right away. */
    apr_thread_mutex_lock(vm->sup_mutex);
    vm->exited[vm->n_exited++] = w;
    apr_thread_cond_signal(vm->sup_cond);
    apr_thread_mutex_unlock(vm->sup_mutex);

    return Qnil;
}

static VALUE modrb_worker_loop(VALUE arg) {
    modrb_worker_t *w = (modrb_worker_t *)arg;
    modrb_vm_t *vm = w->vm;

    for (;;) {
        modrb_req_t *req;
        modrb_call_ctx_t ctx;
        int state = 0;
        int failed;
        VALUE v;

        w->pop_rc = MODRB_POP_INTERRUPTED;
        req = rb_thread_call_without_gvl(modrb_queue_pop, w,
                                         modrb_queue_unblock, vm);

        if (w->pop_rc == MODRB_POP_STOP) {
            w->exit_reason = "the request queue was terminated";
            return Qnil;
        }

        if (w->pop_rc != MODRB_POP_ITEM) {
            continue;
        }

        /* Claim it, unless its handler already gave up and returned. */
        apr_thread_mutex_lock(req->mutex);

        if (req->abandoned) {
            apr_thread_mutex_unlock(req->mutex);
            ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, vm->s,
                         "mod_rb: skipped an abandoned request");
            w->current = NULL;
            modrb_req_release(req);
            continue;
        }

        req->claimed = 1;
        apr_thread_mutex_unlock(req->mutex);

        ctx.vm = vm;
        ctx.req = req;

        v = rb_protect(modrb_call_app, (VALUE)&ctx, &state);

        /* Logged before locking: req->mutex is never held across Ruby. */
        failed = state != 0 || !RB_TYPE_P(v, T_STRING);

        if (failed) {
            modrb_log_exception(vm->s, "handling request");
        }

        apr_thread_mutex_lock(req->mutex);

        if (failed) {
            req->failed = 1;
        } else {
            req->len = RSTRING_LEN(v);
            req->result = apr_pstrmemdup(req->pool, RSTRING_PTR(v), req->len);
        }

        req->done = 1;
        apr_thread_cond_broadcast(req->cond);
        apr_thread_mutex_unlock(req->mutex);

        w->current = NULL;
        modrb_req_release(req);
    }
}

/* A worker thread: the request loop, with modrb_worker_exit on any exit. */
static VALUE modrb_worker_main(void *data) {
    return rb_ensure(modrb_worker_loop, (VALUE)data, modrb_worker_exit,
                     (VALUE)data);
}

static void modrb_vm_drain(modrb_vm_t *vm, int status);

typedef struct {
    modrb_vm_t *vm;
    apr_time_t deadline; /* 0: wait for an exit only */
    modrb_worker_t **batch;
    int n;
} modrb_sup_wait_t;

/*
 * The supervisor's wait, without the GVL; holds vm->sup_mutex only. Returns
 * when a worker has exited, when kicked (modrb_sup_unblock), or at the
 * deadline, with the exited workers moved into sw->batch.
 */
static void *modrb_sup_wait(void *data) {
    modrb_sup_wait_t *sw = data;
    modrb_vm_t *vm = sw->vm;
    int i;

    apr_thread_mutex_lock(vm->sup_mutex);

    while (vm->n_exited == 0 && !vm->sup_kick) {
        if (sw->deadline != 0) {
            apr_time_t now = apr_time_now();

            if (now >= sw->deadline) {
                break;
            }

            apr_thread_cond_timedwait(vm->sup_cond, vm->sup_mutex,
                                      sw->deadline - now);
        } else {
            apr_thread_cond_wait(vm->sup_cond, vm->sup_mutex);
        }
    }

    for (i = 0; i < vm->n_exited; i++) {
        sw->batch[i] = vm->exited[i];
    }

    sw->n = vm->n_exited;
    vm->n_exited = 0;
    vm->sup_kick = 0;

    apr_thread_mutex_unlock(vm->sup_mutex);

    return NULL;
}

/*
 * Wakes the supervisor's wait: its unblocking function, and the kick from
 * modrb_vm_stop. Same contract as modrb_queue_unblock: no Ruby calls, any
 * thread, with or without the GVL, any number of times. The kick is a flag
 * under sup_mutex, so a wake-up before the wait starts is not lost.
 */
static void modrb_sup_unblock(void *data) {
    modrb_vm_t *vm = data;

    apr_thread_mutex_lock(vm->sup_mutex);
    vm->sup_kick = 1;
    apr_thread_cond_broadcast(vm->sup_cond);
    apr_thread_mutex_unlock(vm->sup_mutex);
}

/*
 * Replacement rate: the start times of the last MODRB_RESPAWN_MAX
 * replacements (0 = unused). A start is allowed when one of them is unused
 * or older than the window; the next allowed time is the oldest + window.
 */
static int modrb_start_allowed(const apr_time_t *starts, apr_time_t now) {
    int i;

    for (i = 0; i < MODRB_RESPAWN_MAX; i++) {
        if (starts[i] == 0 ||
            now - starts[i] >= apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC)) {
            return 1;
        }
    }

    return 0;
}

static apr_time_t modrb_next_start(const apr_time_t *starts) {
    apr_time_t oldest = starts[0];
    int i;

    for (i = 1; i < MODRB_RESPAWN_MAX; i++) {
        if (starts[i] < oldest) {
            oldest = starts[i];
        }
    }

    return oldest + apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC);
}

static void modrb_start_record(apr_time_t *starts, apr_time_t now) {
    int oldest = 0;
    int i;

    for (i = 1; i < MODRB_RESPAWN_MAX; i++) {
        if (starts[i] < starts[oldest]) {
            oldest = i;
        }
    }

    starts[oldest] = now;
}

/*
 * The VM thread after startup: replaces dead workers instead of joining
 * them (Thread#join would re-raise a worker's exception here). GVL held
 * except inside modrb_sup_wait. Past MODRB_RESPAWN_MAX replacements in the
 * window, replacement waits until the window allows it; while no worker is
 * alive, no_workers is set and requests get 503 at once. Returns once
 * stopping is set and every worker has exited.
 */
static void modrb_supervise(modrb_vm_t *vm, VALUE list) {
    int n = vm->threads;
    int live = n;
    int pending_n = 0;
    modrb_worker_t **pending = apr_pcalloc(vm->pool, sizeof(*pending) * n);
    apr_time_t starts[MODRB_RESPAWN_MAX] = {0};
    apr_time_t deferred_logged = 0;
    modrb_sup_wait_t sw;

    sw.vm = vm;
    sw.batch = apr_pcalloc(vm->pool, sizeof(*sw.batch) * n);

    for (;;) {
        int stopping = apr_atomic_read32(&vm->stopping) != 0;
        apr_time_t now;
        int i;

        if (stopping && live == 0) {
            break;
        }

        sw.deadline =
            (!stopping && pending_n > 0) ? modrb_next_start(starts) : 0;
        sw.n = 0;
        rb_thread_call_without_gvl(modrb_sup_wait, &sw, modrb_sup_unblock,
                                   vm);

        stopping = apr_atomic_read32(&vm->stopping) != 0;

        for (i = 0; i < sw.n; i++) {
            live--;

            if (!stopping) {
                pending[pending_n++] = sw.batch[i];
            }
        }

        if (stopping) {
            pending_n = 0;
            continue;
        }

        now = apr_time_now();

        while (pending_n > 0 && modrb_start_allowed(starts, now)) {
            modrb_worker_t *w = pending[0];

            for (i = 1; i < pending_n; i++) {
                pending[i - 1] = pending[i];
            }
            pending_n--;

            w->pop_rc = MODRB_POP_INTERRUPTED;
            w->current = NULL;
            w->exit_reason = NULL;

            rb_ary_store(list, w->index,
                         rb_thread_create(modrb_worker_main, w));
            live++;
            modrb_start_record(starts, now);

            ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                         "mod_rb: started a replacement for worker %d",
                         w->index);
        }

        if (pending_n > 0 &&
            (deferred_logged == 0 ||
             now - deferred_logged >=
                 apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC))) {
            ap_log_error(APLOG_MARK, APLOG_CRIT, 0, vm->s,
                         "mod_rb: replacing %d Ruby worker(s) deferred: %d "
                         "replacements in %d s; next in %d s",
                         pending_n, MODRB_RESPAWN_MAX,
                         MODRB_RESPAWN_WINDOW_SEC,
                         (int)apr_time_sec(modrb_next_start(starts) - now));
            deferred_logged = now;
        }

        if (live == 0 && !apr_atomic_read32(&vm->no_workers)) {
            apr_atomic_set32(&vm->no_workers, 1);
            ap_log_error(APLOG_MARK, APLOG_CRIT, 0, vm->s,
                         "mod_rb: no live Ruby workers; requests get 503 "
                         "until one is replaced");
            modrb_vm_drain(vm, HTTP_SERVICE_UNAVAILABLE);
        }

        if (live > 0 && apr_atomic_read32(&vm->no_workers)) {
            apr_atomic_set32(&vm->no_workers, 0);
            ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                         "mod_rb: Ruby workers available again");
        }
    }
}

static void *APR_THREAD_FUNC modrb_vm_main(apr_thread_t *thread, void *data) {
    modrb_vm_t *vm = data;

    static char *argv_storage[] = {"mod_rb", NULL};
    int argc = 1;
    char **argv = argv_storage;

    ruby_sysinit(&argc, &argv);
    {
        RUBY_INIT_STACK;

        ruby_init();

        {
            static char *opt_argv[] = {"mod_rb", "-e", "", NULL};
            int opt_argc = 3;
            void *node = ruby_options(opt_argc, opt_argv);
            int state = 0;

            if (!ruby_executable_node(node, &state)) {
                ap_log_error(APLOG_MARK, APLOG_ERR, 0, vm->s,
                             "mod_rb: ruby_options returned no executable node"
                             " (state %d)",
                             state);
            } else {
                state = ruby_exec_node(node);

                if (state) {
                    ap_log_error(APLOG_MARK, APLOG_ERR, 0, vm->s,
                                 "mod_rb: ruby_startup failed (state  %d)",
                                 state);
                }
            }
        }

        {
            int state = 0;

            rb_eval_string_protect("require 'stringio'\n"
                                   "require 'timeout'\n"
                                   "Signal.trap('INT', 'DEFAULT')\n"
                                   "Signal.trap('TERM', 'DEFAULT')\n",
                                   &state);

            if (state) {
                ap_log_error(
                    APLOG_MARK, APLOG_WARNING, 0, vm->s,
                    "mod_rb: could not restore default signal handlers");
                rb_set_errinfo(Qnil);
            }
        }
        modrb_rack_init();
#ifdef WIN32
        SetConsoleCtrlHandler(modrb_console_handler, TRUE);
#endif /* ifdef WIN32 */

        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s, "mod_rb: %s",
                     ruby_description);

        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s, "mod_rb: app path: %s",
                     vm->app_path ? vm->app_path : "(none)");
        if (vm->app_path == NULL) {
            ap_log_error(APLOG_MARK, APLOG_ERR, 0, vm->s,
                         "mod_rb: no RubyApp configured");
        } else {
            int state = 0;
            VALUE app = rb_protect(modrb_load_app, (VALUE)vm->app_path, &state);

            if (state) {
                modrb_log_exception(vm->s, "loading app");
            } else if (!rb_respond_to(app, rb_intern("call"))) {
                ap_log_error(APLOG_MARK, APLOG_ERR, 0, vm->s,
                             "mod_rb: %s did not evaluate to an object "
                             "responding to #call",
                             vm->app_path);
            } else {
                vm->app = app;
                rb_gc_register_address(&vm->app);
                vm->app_loaded = 1;
                ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                             "mod_rb: loaded app from %s", vm->app_path);
            }
        }

        {
            int n = vm->threads;
            modrb_worker_t *workers =
                apr_pcalloc(vm->pool, sizeof(*workers) * n);
            VALUE list = rb_ary_new_capa(n);
            int i;

            for (i = 0; i < n; i++) {
                workers[i].vm = vm;
                workers[i].index = i;
                rb_ary_push(list,
                            rb_thread_create(modrb_worker_main, &workers[i]));
            }

            ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                         "mod_rb: %d worker threads", n);

            apr_thread_mutex_lock(vm->mutex);
            vm->ready = 1;
            apr_thread_cond_broadcast(vm->cond);
            apr_thread_mutex_unlock(vm->mutex);

            modrb_supervise(vm, list);

            RB_GC_GUARD(list);
        }

        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                     "mod_rb: shutting down Ruby VM");

        ruby_cleanup(0);

        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                     "mod_rb: VM thread stopped");
    }

    apr_thread_exit(thread, APR_SUCCESS);
    return NULL;
}

/*
 * Answer every still-queued request with status and drop the queue's
 * reference to each. Writes only failed, status and done (plus a broadcast)
 * under that request's mutex, and its refs atomically; never touches r. An
 * entry a handler already abandoned is just released.
 */
static void modrb_vm_drain(modrb_vm_t *vm, int status) {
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

static apr_status_t modrb_vm_stop(void *data) {
    modrb_vm_t *vm = data;
    apr_status_t rv;

    apr_atomic_set32(&vm->stopping, 1);
    /* A supervisor sleeping until the replacement window frees must not
     * hold shutdown up: wake it so it sees stopping. */
    modrb_sup_unblock(vm);
    modrb_vm_drain(vm, HTTP_SERVICE_UNAVAILABLE);
    apr_queue_term(vm->queue);

    apr_thread_join(&rv, vm->thread);

    return APR_SUCCESS;
}

void modrb_vm_start(apr_pool_t *p, server_rec *s, const char *app_path,
                    int threads) {
    modrb_vm_t *vm = apr_pcalloc(p, sizeof(*vm));
    int depth = 0;

    vm->s = s;
    vm->pool = p;
    vm->threads = threads > 0 ? threads : MODRB_THREADS_DEFAULT;
    vm->app_path = app_path;

    apr_thread_mutex_create(&vm->mutex, APR_THREAD_MUTEX_DEFAULT, p);
    apr_thread_cond_create(&vm->cond, p);
    apr_thread_mutex_create(&vm->sup_mutex, APR_THREAD_MUTEX_DEFAULT, p);
    apr_thread_cond_create(&vm->sup_cond, p);
    /* Each live worker exits at most once before the supervisor collects
     * it, so RubyThreads entries are enough. */
    vm->exited = apr_pcalloc(p, sizeof(*vm->exited) * vm->threads);
    if (ap_mpm_query(AP_MPMQ_MAX_THREADS, &depth) != APR_SUCCESS || depth < 1) {
        depth = MODRB_QUEUE_FALLBACK;
    }

    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s, "mod_rb: queue depth %d",
                 depth);

    apr_queue_create(&vm->queue, depth, p);
    apr_thread_create(&vm->thread, NULL, modrb_vm_main, vm, p);

    apr_thread_mutex_lock(vm->mutex);
    while (!vm->ready) {
        apr_thread_cond_wait(vm->cond, vm->mutex);
    }
    apr_thread_mutex_unlock(vm->mutex);

    modrb_vm = vm;

    apr_pool_cleanup_register(p, vm, modrb_vm_stop, apr_pool_cleanup_null);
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
