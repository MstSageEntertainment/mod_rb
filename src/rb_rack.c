/* mod_rb - the Rack protocol: request environment, response, body. */

#include "rb_internal.h"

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

/*
 * The raw, still percent-encoded request path after its first nsegs
 * '/'-separated segments, or NULL if there is no origin-form path to align
 * (OPTIONS *, or fewer segments than the mount has).
 *
 * r->uri can't be used: it is the same pointer as r->parsed_uri.path, which
 * ap_process_request_internal normalizes and unescapes in place. Only
 * r->unparsed_uri keeps the request target as the client sent it.
 */
static const char *modrb_raw_rest(request_rec *r, int nsegs) {
    apr_uri_t u;
    const char *p;
    int i;

    if (r->unparsed_uri == NULL ||
        apr_uri_parse(r->pool, r->unparsed_uri, &u) != APR_SUCCESS ||
        u.path == NULL || u.path[0] != '/') {
        return NULL;
    }

    p = u.path;

    for (i = 0; i < nsegs; i++) {
        const char *next;

        if (*p != '/') {
            return NULL;
        }

        next = strchr(p + 1, '/');
        p = next != NULL ? next : p + strlen(p);
    }

    return p;
}

/*
 * The mount's canonical percent-encoding: ap_escape_uri escapes every byte
 * outside ASCII letters, digits and $-_.+!*'(),:;@&=/~ (gen_test_char.c:120,
 * util.c:2090), so the result is always ASCII, but writes lowercase hex
 * (util.c:2020). RFC 3986 2.1 says producers should use uppercase, and Rails'
 * normalize_path uppercases PATH_INFO, so lowercase here would give apps URLs
 * of mixed case; uppercase the two characters after each '%'. Every '%' in
 * ap_escape_uri's output is one it produced (a literal '%' in the mount is
 * already %25).
 */
static const char *modrb_escape_mount(apr_pool_t *p, const char *mount) {
    char *esc = ap_escape_uri(p, mount);
    char *s;

    for (s = esc; *s != '\0'; s++) {
        if (*s == '%' && s[1] != '\0' && s[2] != '\0') {
            s[1] = (char)apr_toupper(s[1]);
            s[2] = (char)apr_toupper(s[2]);
            s += 2;
        }
    }

    return esc;
}

/*
 * The mount is matched against the decoded r->uri exactly as <Location>
 * matched it, and SCRIPT_NAME is the mount's canonical percent-encoding
 * (modrb_escape_mount: ap_escape_uri, uppercase hex), whatever spelling the
 * client used (finding 10): like Rack::URLMap, which sets SCRIPT_NAME to its
 * configured location (urlmap.rb:73), so URLs an app builds from it are
 * valid and SCRIPT_NAME is always ASCII.
 * PATH_INFO is the raw remainder the client sent, but only when decoding it
 * gives back the decoded remainder; otherwise (dot segments, merged
 * slashes, rewrites) it is the decoded remainder re-encoded. Either way
 * decode(SCRIPT_NAME) + decode(PATH_INFO) == r->uri, both are
 * percent-encoded ASCII, and the app decodes each exactly once.
 */
static void modrb_env_path(VALUE env, request_rec *r) {
    modrb_dir_cfg_t *cfg;
    const char *mount = NULL;
    const char *script_name = "";
    const char *decoded_rest = r->uri;
    const char *raw_rest;
    const char *path_info = NULL;
    int nsegs = 0;

    cfg = ap_get_module_config(r->per_dir_config, &rb_module);

    if (cfg != NULL) {
        mount = cfg->mount;
    }

    if (mount != NULL && strncmp(r->uri, mount, strlen(mount)) == 0) {
        const char *s;

        script_name = modrb_escape_mount(r->pool, mount);
        decoded_rest = r->uri + strlen(mount);

        for (s = mount; *s != '\0'; s++) {
            if (*s == '/') {
                nsegs++;
            }
        }
    }

    raw_rest = modrb_raw_rest(r, nsegs);

    if (raw_rest != NULL) {
        char *check = apr_pstrdup(r->pool, raw_rest);

        if (ap_unescape_url_keep2f(check, 0) == OK &&
            strcmp(check, decoded_rest) == 0) {
            path_info = raw_rest;
        }
    }

    if (path_info == NULL) {
        path_info = ap_escape_uri(r->pool, decoded_rest);
        ap_log_rerror(APLOG_MARK, APLOG_DEBUG, 0, r,
                      "mod_rb: PATH_INFO re-encoded from the decoded path "
                      "(raw path does not align): %s",
                      path_info);
    }

    modrb_env_set(env, "SCRIPT_NAME", script_name);
    modrb_env_set(env, "PATH_INFO", path_info);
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

    RB_GC_GUARD(s);

    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) {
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

/*
 * The app's call and the whole buffered response: status, headers, each.
 * From the moment the app has returned a body, ctx->body holds it, so
 * modrb_close_body closes it whatever happens next (finding 26). Nothing
 * here touches req->status: a failure must not leave the app's status
 * behind for the handler to send (a 302 with the app's Location, a 204).
 */
static VALUE modrb_run_app(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    request_rec *r = ctx->req->r;
    VALUE triple, headers, out;
    int status;

    triple = rb_funcall(ctx->app, rb_intern("call"), 1, ctx->env);

    if (!RB_TYPE_P(triple, T_ARRAY) || RARRAY_LEN(triple) != 3) {
        rb_raise(rb_eTypeError, "Rack app must return a 3-element array");
    }

    ctx->body = rb_ary_entry(triple, 2);

    status = NUM2INT(rb_funcall(rb_ary_entry(triple, 0), rb_intern("to_i"), 0));

    if (status < 100 || status > 599) {
        rb_raise(rb_eRangeError, "Rack status %d is outside 100..599", status);
    }

    headers = rb_ary_entry(triple, 1);

    if (!RB_TYPE_P(headers, T_HASH)) {
        rb_raise(rb_eTypeError, "Rack headers must be a Hash");
    }

    rb_hash_foreach(headers, modrb_set_header, (VALUE)r);

    out = rb_str_new_cstr("");
    rb_block_call(ctx->body, rb_intern("each"), 0, NULL, modrb_body_chunk, out);

    ctx->status = status;
    ctx->out = out;

    RB_GC_GUARD(triple);

    return out;
}

static VALUE modrb_call_block(RB_BLOCK_CALL_FUNC_ARGLIST(y, ctxv)) {
    return modrb_run_app(ctxv);
}

/* The body's close, with no time limit (outside the Timeout, as Puma). */
static VALUE modrb_close_call(VALUE body) {
    return rb_funcall(body, rb_intern("close"), 0);
}

/*
 * rb_ensure's ensure function: Rack requires close on every path (SPEC.rdoc
 * "close must always be called"), so it runs after a raise in the app, the
 * status, the headers or each, after a Timeout, and while a kill unwinds.
 * rb_ec_ensure (eval.c:1160-1167) saves errinfo and the tag state before
 * calling this and restores both after, so the exception in flight survives.
 *
 * An error raised by close is logged and the response kept: with streaming,
 * close runs after the response is on the wire, so log-only is the one
 * behaviour that stays the same for buffered and streamed bodies. While an
 * exception is in flight, the close error is kept in ctx->close_err and the
 * worker logs it after that exception, so the log reads in order; otherwise
 * (success, or a kill unwinding) it is logged here.
 */
static VALUE modrb_close_body(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    VALUE in_flight = rb_errinfo();
    int state = 0;

    if (ctx->body == Qundef || !rb_respond_to(ctx->body, rb_intern("close"))) {
        return Qnil;
    }

    modrb_protect(modrb_close_call, ctx->body, &state);

    if (state != 0) {
        if (rb_obj_is_kind_of(in_flight, rb_eException)) {
            ctx->close_err = rb_errinfo();
            rb_set_errinfo(Qnil);
        } else {
            modrb_log_exception(ctx->vm->s, "closing body");
        }
    }

    RB_GC_GUARD(in_flight);

    return Qnil;
}

/* The app's call and its response under the request's budget. */
static VALUE modrb_run_timed(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    VALUE args[1];

    if (ctx->budget <= 0) {
        return modrb_run_app(arg);
    }

    args[0] = DBL2NUM(ctx->left);

    return rb_block_call(rb_const_get(rb_cObject, rb_intern("Timeout")),
                         rb_intern("timeout"), 1, args, modrb_call_block, arg);
}

VALUE modrb_call_app(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    request_rec *r = ctx->req->r;
    VALUE env = rb_hash_new();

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

        ctx->budget = secs;
        ctx->left = left;
    }

    /* ctx lives in modrb_worker_loop's frame on this worker's machine stack,
     * which the GC scans conservatively (vm.c:3724-3729 for other threads,
     * gc.c mark_current_machine_context for this one), so env, body and out
     * stay alive through close. */
    ctx->env = env;
    ctx->body = Qundef;
    ctx->out = Qnil;
    ctx->status = 0;

    rb_ensure(modrb_run_timed, (VALUE)ctx, modrb_close_body, (VALUE)ctx);

    /* Only now, with call, status, headers, each and close done: on any
     * failure the handler answers 500 and the app's status is never used. */
    ctx->req->status = ctx->status;

    return ctx->out;
}
