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

typedef struct {
    modrb_vm_t *vm;
    int index;
} modrb_worker_t;

static void *modrb_queue_pop(void *data) {
    modrb_worker_t *w = data;
    void *item = NULL;

    if (apr_queue_pop(w->vm->queue, &item) != APR_SUCCESS) {
        return NULL;
    }

    return item;
}

static VALUE modrb_worker_main(void *data) {
    modrb_worker_t *w = data;
    modrb_vm_t *vm = w->vm;

    for (;;) {
        modrb_req_t *req =
            rb_thread_call_without_gvl(modrb_queue_pop, w, NULL, NULL);
        modrb_call_ctx_t ctx;
        int state = 0;
        VALUE v;

        if (req == NULL) {
            break;
        }

        ctx.vm = vm;
        ctx.req = req;

        v = rb_protect(modrb_call_app, (VALUE)&ctx, &state);

        apr_thread_mutex_lock(req->mutex);

        if (state || !RB_TYPE_P(v, T_STRING)) {
            modrb_log_exception(vm->s, "handling request");
            req->failed = 1;
        } else {
            req->len = RSTRING_LEN(v);
            req->result = apr_pstrmemdup(req->pool, RSTRING_PTR(v), req->len);
        }

        req->done = 1;
        apr_thread_cond_broadcast(req->cond);
        apr_thread_mutex_unlock(req->mutex);
    }

    return Qnil;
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

            for (i = 0; i < n; i++) {
                rb_funcall(rb_ary_entry(list, i), rb_intern("join"), 0);
            }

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

static apr_status_t modrb_vm_stop(void *data) {
    modrb_vm_t *vm = data;
    apr_status_t rv;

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

apr_status_t modrb_vm_submit(modrb_req_t *req) {
    if (modrb_vm == NULL || !modrb_vm->app_loaded) {
        return APR_EINVAL;
    }

    return apr_queue_push(modrb_vm->queue, req);
}
