/* mod_rb - the  Rack protocol: request environment, resposne, body. */

#include "mod_rb.h"

APLOG_USE_MODULE(rb);

static VALUE modrb_body_chunk(RB_BLOCK_CALL_FUNC_ARGLIST(chunk, out)) {
    rb_str_append(out, rb_obj_as_string(chunk));
    return Qnil;
}

static void modrb_env_set(VALUE env, const char *key, const char *val) {
    rb_hash_aset(env, rb_str_new_cstr(key), rb_str_new_cstr(val ? val : ""));
}

/*
 * Duplicate request headers need no folding here: httpd already ran
 * apr_table_compress(r->headers_in, APR_OVERLAP_TABLES_MERGE) per RFC 2616
 * 4.2, so each name appears once with its values joined by ", ".
 *
 * Cookie is the exception that proves the rule -- it wants "; " -- but that
 * belongs where the split is still visible. mod_http2 joins split cookie
 * fields correctly before headers_in, and RFC 6265 5.4 forbids an HTTP/1.1
 * client from sending more than on Cookie header. From here a merged value
 * and a single one are the same bytes, so rewriting ", " would corrupt cookie
 * values containing a comma-space on every request.
 */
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

/*
 * One response header value: a String, or anything else via #to_s. Rack 2
 * joined multiple values with "\n", so each line becomes its own header;
 * an empty value yields no lines and so no header.
 */
static void modrb_add_header_value(request_rec *r, const char *name,
                                   VALUE val) {
    VALUE sval = rb_obj_as_string(val);
    char *copy;
    char *last = NULL;
    char *line;

    copy = apr_pstrmemdup(r->pool, RSTRING_PTR(sval), RSTRING_LEN(sval));
    RB_GC_GUARD(sval);

    for (line = apr_strtok(copy, "\n", &last); line != NULL;
         line = apr_strtok(NULL, "\n", &last)) {
        if (strcasecmp(name, "content-type") == 0) {
            ap_set_content_type(r, apr_pstrdup(r->pool, line));
        } else {
            apr_table_add(r->headers_out, name, line);
        }
    }
}

/*
 * rb_hash_foreach callback over the Rack response headers. Rack 3 allows an
 * Array of values (Rails sends multiple set-cookie that way); each element
 * is added separately, so apr_table_add keeps every one.
 */
static int modrb_set_header(VALUE key, VALUE val, VALUE arg) {
    request_rec *r = (request_rec *)arg;
    VALUE skey = rb_obj_as_string(key);
    const char *name;

    name = apr_pstrmemdup(r->pool, RSTRING_PTR(skey), RSTRING_LEN(skey));
    RB_GC_GUARD(skey);

    if (strcasecmp(name, "content-length") == 0) {
        return ST_CONTINUE;
    }

    if (RB_TYPE_P(val, T_ARRAY)) {
        long i;

        for (i = 0; i < RARRAY_LEN(val); i++) {
            modrb_add_header_value(r, name, rb_ary_entry(val, i));
        }
    } else {
        modrb_add_header_value(r, name, val);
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

static VALUE modrb_errors_class;

static const rb_data_type_t modrb_errors_type = {
    "mod_rb/errors",
    {NULL, NULL, NULL},
    NULL,
    NULL,
    RUBY_TYPED_FREE_IMMEDIATELY,
};

static request_rec *modrb_errors_req(VALUE self) {
    request_rec *r;

    TypedData_Get_Struct(self, request_rec, &modrb_errors_type, r);

    return r;
}

static void modrb_errors_log(request_rec *r, VALUE str) {
    VALUE s = rb_obj_as_string(str);
    char *msg = apr_pstrmemdup(r->pool, RSTRING_PTR(s), RSTRING_LEN(s));
    apr_size_t n = strlen(msg);

    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == 'r')) {
        msg[--n] = '\0';
    }

    if (n > 0) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "%s", msg);
    }
}

static VALUE modrb_errors_write(VALUE self, VALUE str) {
    VALUE s = rb_obj_as_string(str);

    modrb_errors_log(modrb_errors_req(self), s);

    return LONG2NUM(RSTRING_LEN(s));
}

static VALUE modrb_errors_puts(int argc, VALUE *argv, VALUE self) {
    request_rec *r = modrb_errors_req(self);
    int i;

    for (i = 0; i < argc; i++) {
        modrb_errors_log(r, argv[i]);
    }

    return Qnil;
}

static VALUE modrb_errors_flush(VALUE self) { return self; }

void modrb_rack_init(void) {
    VALUE mod = rb_define_module("ModRb");

    modrb_errors_class = rb_define_class_under(mod, "Errors", rb_cObject);

    rb_undef_alloc_func(modrb_errors_class);
    rb_define_method(modrb_errors_class, "write", modrb_errors_write, 1);
    rb_define_method(modrb_errors_class, "puts", modrb_errors_puts, -1);
    rb_define_method(modrb_errors_class, "flush", modrb_errors_flush, 0);
    rb_gc_register_address(&modrb_errors_class);
}

#define MODRB_TIMEOUT_DEFAULT 30

static VALUE modrb_call_block(RB_BLOCK_CALL_FUNC_ARGLIST(y, ctxv)) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)ctxv;

    return rb_funcall(ctx->vm->app, rb_intern("call"), 1, ctx->env);
}

VALUE modrb_call_app(VALUE arg) {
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

    rb_hash_aset(
        env, rb_str_new_cstr("rack.errors"),
        TypedData_Wrap_Struct(modrb_errors_class, &modrb_errors_type, r));
    rb_hash_aset(env, rb_str_new_cstr("rack.input"),
                 rb_funcall(rb_const_get(rb_cObject, rb_intern("StringIO")),
                            rb_intern("new"), 1,
                            rb_str_new(ctx->req->body ? ctx->req->body : "",
                                       ctx->req->body_len)));

    {
        modrb_dir_cfg_t *dcfg =
            ap_get_module_config(r->per_dir_config, &rb_module);

        int secs = (dcfg != NULL && dcfg->timeout >= 0) ? dcfg->timeout
                                                        : MODRB_TIMEOUT_DEFAULT;

        double spent = (double)(apr_time_now() - ctx->req->queued) /
                       (double)APR_USEC_PER_SEC;
        double left = (double)secs - spent;

        if (secs > 0 && left < -0.0) {
            ctx->req->status = HTTP_SERVICE_UNAVAILABLE;
            rb_raise(rb_eRuntimeError,
                     "request budget of %ds exhausted after %.1fs queued", secs,
                     spent);
        }

        if (secs > 0) {
            VALUE args[1];

            ctx->env = env;
            args[0] = DBL2NUM(left);

            triple = rb_block_call(
                rb_const_get(rb_cObject, rb_intern("Timeout")),
                rb_intern("timeout"), 1, args, modrb_call_block, (VALUE)ctx);
        } else {
            triple = rb_funcall(ctx->vm->app, rb_intern("call"), 1, env);
        }
    }

    if (!RB_TYPE_P(triple, T_ARRAY) || RARRAY_LEN(triple) != 3) {
        rb_raise(rb_eTypeError, "Rack pp must return a 3-element array");
    }

    ctx->req->status =
        NUM2INT(rb_funcall(rb_ary_entry(triple, 0), rb_intern("to_i"), 0));

    {
        VALUE headers = rb_ary_entry(triple, 1);

        if (!RB_TYPE_P(headers, T_HASH)) {
            rb_raise(rb_eTypeError, "Rack headers  must be a Hash");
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
