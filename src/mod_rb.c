/* mod_rb - run Rack applications in-process in Apache. */

/*
 * Ruby must be included before APR/httpd. Ruby's win32.h defines struct iovec
 * unguarded; APR's apr_want.h guards its identical definition behind
 * APR_IOVEC_DEFINED, so Ruby goes first and we tell APR to stand down.
 */
#include "ruby/internal/core/rstring.h"
#include "ruby/internal/error.h"
#include "ruby/internal/eval.h"
#include "ruby/internal/interpreter.h"
#include "ruby/internal/value_type.h"
#include <ruby.h>
#include <ruby/version.h>

#define APR_IOVEC_DEFINED 1

#include "httpd.h"
#include "http_config.h"
#include "http_log.h"
#include "http_protocol.h"
#include "apr_strings.h"
#include "apr_thread_proc.h"
#include "apr_thread_mutex.h"
#include "apr_thread_cond.h"
#include "apr_queue.h"

#ifdef WIN32
/*
 * ruby_init installs a console control handler that claimes Ctrl+C before
 * Apache's sees it. Windows calls handlers in reverse registration order,
 * so registering ours after ruby_init puts it in front.
 *
 * ap_signal_parent is exported by libhttpd but declared only in the winnt
 * MPM's private header, so it is declared here. The enum order matches
 * httpd's and has been stable since 2.0.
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
        return TRUE;
    default:
        return FALSE;
    }
}
#endif

typedef struct {
    apr_thread_t *thread;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int ready;
    int shutdown;
    server_rec *s;
    apr_queue_t *queue;
} modrb_vm_t;

static modrb_vm_t *modrb_vm = NULL;

typedef struct {
    apr_pool_t *pool;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int done;
    int failed;
    const char *result;
} modrb_req_t;

static void *APR_THREAD_FUNC modrb_vm_main(apr_thread_t *thread, void *data) {
    modrb_vm_t *vm = data;

    static char *argv_storage[] = {"mod_rb", NULL};
    int argc = 1;
    char **argv = argv_storage;

    ruby_sysinit(&argc, &argv);
    {
        RUBY_INIT_STACK;

        ruby_init();
        ruby_init_loadpath();

        {
            int state = 0;

            rb_eval_string_protect("Signal.trap('INT', 'DEFAULT')\n"
                                   "Signal.trap('TERM', 'DEFAULT')\n",
                                   &state);

            if (state) {
                ap_log_error(
                    APLOG_MARK, APLOG_WARNING, 0, vm->s,
                    "mod_rb: could not restore default signal handlers");
                rb_set_errinfo(Qnil);
            }
        }

#ifdef WIN32
        SetConsoleCtrlHandler(modrb_console_handler, TRUE);
#endif

        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s, "mod_rb: %s",
                     ruby_description);

        apr_thread_mutex_lock(vm->mutex);
        vm->ready = 1;
        apr_thread_cond_broadcast(vm->cond);
        apr_thread_mutex_unlock(vm->mutex);

        for (;;) {
            void *item = NULL;
            apr_status_t rv = apr_queue_pop(vm->queue, &item);

            if (rv == APR_EOF) {
                break;
            }
            if (rv != APR_SUCCESS) {
                continue;
            }
            {
                modrb_req_t *req = item;
                int state = 0;
                VALUE v;

                v = rb_eval_string_protect(
                    "\"hello from Ruby #{RUBY_VERSION}, pid #{Process.pid}\"",
                    &state);

                apr_thread_mutex_lock(req->mutex);

                if (state || !RB_TYPE_P(v, T_STRING)) {
                    int estate = 0;
                    VALUE err = rb_errinfo();
                    VALUE msg = rb_protect(rb_obj_as_string, err, &estate);

                    ap_log_error(APLOG_MARK, APLOG_ERR, 0, vm->s,
                                 "mod_rb: Ruby error: %s",
                                 (estate || !RB_TYPE_P(msg, T_STRING))
                                     ? "(could not format exception)"
                                     : RSTRING_PTR(msg));
                    req->failed = 1;
                    rb_set_errinfo(Qnil);
                } else {
                    req->result = apr_pstrmemdup(req->pool, RSTRING_PTR(v),
                                                 RSTRING_LEN(v));
                }

                req->done = 1;
                apr_thread_cond_broadcast(req->cond);
                apr_thread_mutex_unlock(req->mutex);
            }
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

static void modrb_child_init(apr_pool_t *p, server_rec *s) {
    modrb_vm_t *vm = apr_pcalloc(p, sizeof(*vm));

    vm->s = s;

    apr_thread_mutex_create(&vm->mutex, APR_THREAD_MUTEX_DEFAULT, p);
    apr_thread_cond_create(&vm->cond, p);
    apr_queue_create(&vm->queue, 256, p);
    apr_thread_create(&vm->thread, NULL, modrb_vm_main, vm, p);

    apr_thread_mutex_lock(vm->mutex);
    while (!vm->ready) {
        apr_thread_cond_wait(vm->cond, vm->mutex);
    }
    apr_thread_mutex_unlock(vm->mutex);

    modrb_vm = vm;

    apr_pool_cleanup_register(p, vm, modrb_vm_stop, apr_pool_cleanup_null);
}

static int modrb_handler(request_rec *r) {
    modrb_req_t *req;
    apr_status_t rv;

    if (r->handler == NULL || strcmp(r->handler, "ruby-test") != 0) {
        return DECLINED;
    }

    if (modrb_vm == NULL) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "mod_rb: no VM");
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    req = apr_pcalloc(r->pool, sizeof(*req));
    req->pool = r->pool;

    apr_thread_mutex_create(&req->mutex, APR_THREAD_MUTEX_DEFAULT, r->pool);
    apr_thread_cond_create(&req->cond, r->pool);

    rv = apr_queue_push(modrb_vm->queue, req);
    if (rv != APR_SUCCESS) {
        return HTTP_SERVICE_UNAVAILABLE;
    }

    apr_thread_mutex_lock(req->mutex);
    while (!req->done) {
        apr_thread_cond_wait(req->cond, req->mutex);
    }
    apr_thread_mutex_unlock(req->mutex);

    if (req->failed) {
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    ap_set_content_type(r, "text/plain");
    ap_rputs(req->result, r);

    return OK;
}

static int modrb_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                             apr_pool_t *ptemp, server_rec *s) {
    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                 "mod_rb: Ruby API %d.%d.%d, runtime %s",
                 RUBY_API_VERSION_MAJOR, RUBY_API_VERSION_MINOR,
                 RUBY_API_VERSION_TEENY, ruby_version);
    return OK;
}

static void modrb_register_hooks(apr_pool_t *p) {
    ap_hook_post_config(modrb_post_config, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_child_init(modrb_child_init, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_handler(modrb_handler, NULL, NULL, APR_HOOK_MIDDLE);
}

AP_DECLARE_MODULE(rb) = {STANDARD20_MODULE_STUFF,
                         NULL, /* per-directory config creator */
                         NULL, /* per-directory config merger */
                         NULL, /* per-server config creator  */
                         NULL, /* per-server config merger  */
                         NULL, /* command table            */
                         modrb_register_hooks};
