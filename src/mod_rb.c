/* mod_rb - run Rack applications in-process in Apache. */

/*
 * Ruby must be included before APR/httpd. Ruby's win32.h defines struct iovec
 * unguarded; APR's apr_want.h guards its identical definition behind
 * APR_IOVEC_DEFINED, so Ruby goes first and we tell APR to stand down.
 */
#include "ruby/internal/core/rstring.h"
#include "ruby/win32.h"
#include <ruby.h>
#include <ruby/version.h>

#define APR_IOVEC_DEFINED 1

#undef strcasecmp
#undef strncasecmp

#include "httpd.h"
#include "http_config.h"
#include "http_log.h"
#include "http_protocol.h"
#include "http_core.h"
#include "apr_strings.h"
#include "apr_lib.h"
#include "apr_thread_proc.h"
#include "apr_thread_mutex.h"
#include "apr_thread_cond.h"
#include "apr_queue.h"
#include "util_filter.h"
#include "apr_buckets.h"

/* Forward Declarations */
module AP_MODULE_DECLARE_DATA rb_module;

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
    const char *app_path;
} modrb_srv_cfg_t;

typedef struct {
    const char *mount;
    int enabled;
} modrb_dir_cfg_t;

static void *modrb_create_dir_cfg(apr_pool_t *p, char *dir) {
    modrb_dir_cfg_t *cfg = apr_pcalloc(p, sizeof(*cfg));
    cfg->enabled = -1;

    if (dir != NULL && dir[0] == '/' && dir[1] != '\0') {
        char *mount = apr_pstrdup(p, dir);
        apr_size_t n = strlen(mount);

        while (n > 1 && mount[n - 1] == '/') {
            mount[--n] = '\0';
        }

        cfg->mount = mount;
    }

    return cfg;
}

static void *modrb_merge_dir_cfg(apr_pool_t *p, void *basev, void *addv) {
    modrb_dir_cfg_t *base = basev;
    modrb_dir_cfg_t *add = addv;
    modrb_dir_cfg_t *merged = apr_pcalloc(p, sizeof(*merged));

    merged->mount = add->mount != NULL ? add->mount : base->mount;
    merged->enabled = add->enabled != -1 ? add->enabled : base->enabled;

    return merged;
}

static void *modrb_create_srv_cfg(apr_pool_t *p, server_rec *s) {
    return apr_pcalloc(p, sizeof(modrb_srv_cfg_t));
}

static const char *modrb_set_app(cmd_parms *cmd, void *dummy,
                                 const char *path) {
    modrb_srv_cfg_t *cfg;
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);

    if (err != NULL) {
        return err;
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    cfg->app_path = ap_server_root_relative(cmd->pool, path);
    if (cfg->app_path == NULL) {
        return apr_pstrcat(cmd->pool, "RubyApp: invalid path ", path, NULL);
    }

    return NULL;
}

static const char *modrb_set_handler(cmd_parms *cmd, void *dcfg, int flag) {
    modrb_dir_cfg_t *cfg = dcfg;

    cfg->enabled = flag ? 1 : 0;

    return NULL;
}

static const command_rec modrb_cmds[] = {
    AP_INIT_FLAG("RubyHandler", modrb_set_handler, NULL, ACCESS_CONF,
                 "On to serve this location with the Ruby application"),
    AP_INIT_TAKE1("RubyApp", modrb_set_app, NULL, GLOBAL_ONLY,
                  "Path to a Ruby file that evaluates to a Rack application"),
    {NULL}};

typedef struct {
    apr_thread_t *thread;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int ready;
    int shutdown;
    server_rec *s;
    apr_queue_t *queue;
    const char *app_path;
    VALUE app;
} modrb_vm_t;

static modrb_vm_t *modrb_vm = NULL;

typedef struct {
    apr_pool_t *pool;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int done;
    int failed;
    const char *result;
    apr_size_t len;
    int status;
    request_rec *r;
    const char *body;
    apr_size_t body_len;
} modrb_req_t;

static VALUE modrb_full_message(VALUE err) {
    return rb_funcall(err, rb_intern("full_message"), 0);
}

static void modrb_log_exception(server_rec *s, const char *what) {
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
    modrb_req_t *req;
} modrb_call_ctx_t;

static VALUE modrb_body_chunk(RB_BLOCK_CALL_FUNC_ARGLIST(chunk, out)) {
    rb_str_append(out, rb_obj_as_string(chunk));
    return Qnil;
}

static void modrb_env_set(VALUE env, const char *key, const char *val) {
    rb_hash_aset(env, rb_str_new_cstr(key), rb_str_new_cstr(val ? val : ""));
}

static void modrb_env_headers(VALUE env, request_rec *r) {
    const apr_array_header_t *arr = apr_table_elts(r->headers_in);
    const apr_table_entry_t *e = (const apr_table_entry_t *)arr->elts;
    int i;

    for (i = 0; i < arr->nelts; i++) {
        char *key;
        char *p;

        if (strcasecmp(e[i].key, "Content-Type") == 0) {
            modrb_env_set(env, "CONTENT_TYPE", e[i].val);
            continue;
        }

        if (strcasecmp(e[i].key, "Content-Length") == 0) {
            modrb_env_set(env, "CONTENT_LENGTH", e[i].val);
            continue;
        }

        key = apr_pstrcat(r->pool, "HTTP_", e[i].key, NULL);

        for (p = key + 5; *p != '\0'; p++) {
            *p = (*p == '-') ? '_' : (char)apr_toupper(*p);
        }

        modrb_env_set(env, key, e[i].val);
    }
}

static int modrb_set_header(VALUE key, VALUE val, VALUE arg) {
    request_rec *r = (request_rec *)arg;
    VALUE skey = rb_obj_as_string(key);
    VALUE sval = rb_obj_as_string(val);
    const char *name;
    char *copy;
    char *last = NULL;
    char *line;

    name = apr_pstrmemdup(r->pool, RSTRING_PTR(skey), RSTRING_LEN(skey));
    copy = apr_pstrmemdup(r->pool, RSTRING_PTR(sval), RSTRING_LEN(sval));

    if (strcasecmp(name, "content-length") == 0) {
        return ST_CONTINUE;
    }

    for (line = apr_strtok(copy, "\n", &last); line != NULL;
         line = apr_strtok(NULL, "\n", &last)) {
        if (strcasecmp(name, "content-type") == 0) {
            ap_set_content_type(r, apr_pstrdup(r->pool, line));
        } else {
            apr_table_add(r->headers_out, name, line);
        }
    }

    return ST_CONTINUE;
}

static void modrb_env_path(VALUE env, request_rec *r) {
    modrb_dir_cfg_t *cfg;
    const char *mount = NULL;
    apr_size_t n;

    cfg = ap_get_module_config(r->per_dir_config, &rb_module);

    if (cfg != NULL) {
        mount = cfg->mount;
    }

    if (mount == NULL) {
        modrb_env_set(env, "SCRIPT_NAME", "");
        modrb_env_set(env, "PATH_INFO", r->uri);
        return;
    }

    n = strlen(mount);

    if (strncmp(r->uri, mount, n) != 0) {
        modrb_env_set(env, "SCRIPT_NAME", "");
        modrb_env_set(env, "PATH_INFO", r->uri);
        return;
    }

    modrb_env_set(env, "SCRIPT_NAME", mount);
    modrb_env_set(env, "PATH_INFO", r->uri + n);
}

static VALUE modrb_call_app(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    request_rec *r = ctx->req->r;
    VALUE env = rb_hash_new();
    VALUE triple, body, out;

    modrb_env_set(env, "REQUEST_METHOD", r->method);
    modrb_env_path(env, r);
    modrb_env_set(env, "QUERY_STRING", r->args);
    modrb_env_set(env, "SERVER_NAME", ap_get_server_name(r));
    modrb_env_set(env, "SERVER_PORT",
                  apr_psprintf(r->pool, "%u", ap_get_server_port(r)));
    modrb_env_set(env, "SERVER_PROTOCOL", r->protocol);
    modrb_env_set(env, "REMOTE_ADDR", r->useragent_ip);
    modrb_env_set(env, "rack.url_scheme", ap_http_scheme(r));

    modrb_env_headers(env, r);

    rb_hash_aset(env, rb_str_new_cstr("rack.errors"), rb_gv_get("$stderr"));
    rb_hash_aset(env, rb_str_new_cstr("rack.input"),
                 rb_funcall(rb_const_get(rb_cObject, rb_intern("StringIO")),
                            rb_intern("new"), 1,
                            rb_str_new(ctx->req->body ? ctx->req->body : "",
                                       ctx->req->body_len)));

    triple = rb_funcall(ctx->vm->app, rb_intern("call"), 1, env);

    if (!RB_TYPE_P(triple, T_ARRAY) || RARRAY_LEN(triple) != 3) {
        rb_raise(rb_eTypeError, "Rack app must return a 3-element array");
    }

    ctx->req->status =
        NUM2INT(rb_funcall(rb_ary_entry(triple, 0), rb_intern("to_i"), 0));

    {
        VALUE headers = rb_ary_entry(triple, 1);

        if (!RB_TYPE_P(headers, T_HASH)) {
            rb_raise(rb_eTypeError, "Rack headers must be a Hash");
        }

        rb_hash_foreach(headers, modrb_set_header, (VALUE)r);
    }

    body = rb_ary_entry(triple, 2);
    out = rb_str_new_cstr("");

    rb_block_call(body, rb_intern("each"), 0, NULL, modrb_body_chunk, out);

    if (rb_respond_to(body, rb_intern("close"))) {
        rb_funcall(body, rb_intern("close"), 0);
    }

    return out;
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
                                 "mod_rb: ruby startup failed (state %d)",
                                 state);
                }
            }
        }

        {
            int state = 0;

            rb_eval_string_protect("require 'stringio'\n"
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

#ifdef WIN32
        SetConsoleCtrlHandler(modrb_console_handler, TRUE);
#endif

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
                ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, vm->s,
                             "mod_rb: loaded app from %s", vm->app_path);
            }
        }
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
                modrb_call_ctx_t ctx;
                int state = 0;
                VALUE v;

                ctx.vm = vm;
                ctx.req = req;

                v = rb_protect(modrb_call_app, (VALUE)&ctx, &state);

                apr_thread_mutex_lock(req->mutex);

                if (state || !RB_TYPE_P(v, T_STRING)) {
                    modrb_log_exception(vm->s, "handling request");
                    req->failed = 1;
                } else {
                    req->len = RSTRING_LEN(v);
                    req->result =
                        apr_pstrmemdup(req->pool, RSTRING_PTR(v), req->len);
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
    modrb_srv_cfg_t *cfg = ap_get_module_config(s->module_config, &rb_module);
    vm->app_path = cfg->app_path;
    apr_thread_create(&vm->thread, NULL, modrb_vm_main, vm, p);

    apr_thread_mutex_lock(vm->mutex);
    while (!vm->ready) {
        apr_thread_cond_wait(vm->cond, vm->mutex);
    }
    apr_thread_mutex_unlock(vm->mutex);

    modrb_vm = vm;

    apr_pool_cleanup_register(p, vm, modrb_vm_stop, apr_pool_cleanup_null);
}

static int modrb_read_body(request_rec *r, const char **body, apr_size_t *len) {
    apr_bucket_brigade *bb;
    apr_bucket_brigade *all;
    apr_status_t rv;
    char *data;
    int seen_eos = 0;

    bb = apr_brigade_create(r->pool, r->connection->bucket_alloc);
    all = apr_brigade_create(r->pool, r->connection->bucket_alloc);

    while (!seen_eos) {
        apr_bucket *b;

        rv = ap_get_brigade(r->input_filters, bb, AP_MODE_READBYTES,
                            APR_BLOCK_READ, 8192);

        if (rv != APR_SUCCESS) {
            ap_log_rerror(APLOG_MARK, APLOG_ERR, rv, r,
                          "mod_rb: error reading request body");
            return HTTP_BAD_REQUEST;
        }

        for (b = APR_BRIGADE_FIRST(bb); b != APR_BRIGADE_SENTINEL(bb);
             b = APR_BUCKET_NEXT(b)) {
            if (APR_BUCKET_IS_EOS(b)) {
                seen_eos = 1;
                break;
            }
        }

        APR_BRIGADE_CONCAT(all, bb);
    }

    rv = apr_brigade_pflatten(all, &data, len, r->pool);

    if (rv != APR_SUCCESS) {
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    *body = data;
    return OK;
}

static int modrb_handler(request_rec *r) {
    modrb_req_t *req;
    apr_status_t rv;

    modrb_dir_cfg_t *dcfg = ap_get_module_config(r->per_dir_config, &rb_module);
    if (dcfg == NULL || dcfg->enabled != 1) {
        return DECLINED;
    }

    if (modrb_vm == NULL) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "mod_rb: no VM");
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    req = apr_pcalloc(r->pool, sizeof(*req));
    req->pool = r->pool;
    req->r = r;

    {

        int rc = modrb_read_body(r, &req->body, &req->body_len);

        if (rc != OK) {
            return rc;
        }
    }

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

    r->status = req->status;

    ap_rwrite(req->result, (int)req->len, r);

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

AP_DECLARE_MODULE(rb) = {
    STANDARD20_MODULE_STUFF,
    modrb_create_dir_cfg, /* per-directory config creator */
    modrb_merge_dir_cfg,  /* per-directory config merger */
    modrb_create_srv_cfg, /* per-server config creator  */
    NULL,                 /* per-server config merger  */
    modrb_cmds,           /* command table            */
    modrb_register_hooks};
