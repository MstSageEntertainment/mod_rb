/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/* mod_rb - the Rack protocol: request environment, response, body. */

#include "rb_internal.h"

#include <errno.h>

APLOG_USE_MODULE(rb);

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

        /* Finding 34: only letters, digits and '-', as httpd's CGI
         * environment (http2env, util_script.c:68-81). Otherwise
         * X_Forwarded_For would land on HTTP_X_FORWARDED_FOR and override
         * the header a front proxy set. */
        for (p = e[i].key; *p != '\0'; p++) {
            if (!apr_isalnum(*p) && *p != '-') {
                break;
            }
        }

        if (*p != '\0') {
            ap_log_rerror(APLOG_MARK, APLOG_DEBUG, 0, r,
                          "mod_rb: request header %s not passed to the app: "
                          "invalid name (as httpd's CGI environment)",
                          ap_escape_logitem(r->pool, e[i].key));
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
 * Finding 36: the hop-by-hop headers of RFC 9110 7.6.1 (and the obsolete
 * Proxy-Connection). They describe the connection, which httpd frames and
 * manages: an app's Transfer-Encoding made httpd send the raw body under it
 * (a streamed body could fake a second response), and its Connection: close
 * ended keep-alive. Dropped as nginx and mod_proxy drop a backend's.
 */
static const char *const modrb_hop_headers[] = {
    "connection", "proxy-connection", "keep-alive", "transfer-encoding",
    "te",         "upgrade",          NULL};

static int modrb_is_hop_header(const char *name) {
    int i;

    for (i = 0; modrb_hop_headers[i] != NULL; i++) {
        if (strcasecmp(name, modrb_hop_headers[i]) == 0) {
            return 1;
        }
    }

    return 0;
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

    if (modrb_is_hop_header(name)) {
        int level = strcasecmp(name, "transfer-encoding") == 0 ? APLOG_WARNING
                                                               : APLOG_DEBUG;

        /* The name is one of the list's, so it needs no escaping. */
        ap_log_rerror(APLOG_MARK, level, 0, r,
                      "mod_rb: the app's %s header was dropped (httpd frames "
                      "the response and manages the connection)",
                      name);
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

/*
 * rack.errors (finding 35). req is the request record only while the call
 * runs: modrb_call_end sets it to NULL before the worker releases the
 * record, so an app that keeps the object (a Logger in a global, a thread)
 * never reaches freed memory. Afterwards its lines go to the server's log,
 * the request named from what (a malloc'd copy of req->what), as Puma's
 * rack.errors ($stderr) keeps working.
 */
typedef struct {
    modrb_req_t *req;
    server_rec *s;
    char *what;
} modrb_errors_t;

static void modrb_errors_free(void *p) {
    modrb_errors_t *e = p;

    free(e->what);
    ruby_xfree(e);
}

static size_t modrb_errors_size(const void *p) {
    const modrb_errors_t *e = p;

    return sizeof(*e) + (e->what != NULL ? strlen(e->what) + 1 : 0);
}

static const rb_data_type_t modrb_errors_type = {
    "mod_rb/errors",
    {NULL, modrb_errors_free, modrb_errors_size},
    NULL,
    NULL,
    RUBY_TYPED_FREE_IMMEDIATELY,
};

static modrb_errors_t *modrb_errors_get(VALUE self) {
    modrb_errors_t *e;

    TypedData_Get_Struct(self, modrb_errors_t, &modrb_errors_type, e);

    return e;
}

/* The request's rack.errors; on the worker, before anything can raise. */
static VALUE modrb_errors_new(modrb_req_t *req) {
    modrb_errors_t *e;
    VALUE self = TypedData_Make_Struct(modrb_errors_class, modrb_errors_t,
                                       &modrb_errors_type, e);

    e->req = req;
    e->s = req->s;

    return self;
}

/* The call has ended: cut rack.errors off from the record. C only (an
 * ensure function); without memory the late lines just name no request. */
static void modrb_errors_detach(VALUE self) {
    modrb_errors_t *e = RTYPEDDATA_DATA(self);

    if (e->req != NULL && e->req->what != NULL) {
        size_t n = strlen(e->req->what) + 1;

        e->what = malloc(n);
        if (e->what != NULL) {
            memcpy(e->what, e->req->what, n);
        }
    }

    e->req = NULL;
}

/*
 * One rack.errors line, trailing newlines dropped, bounded by RSTRING_LEN
 * (%.*s, which also stops at an embedded NUL, as the old copy's strlen did;
 * clamped to INT_MAX for %.*s). No copy into r->pool: once the response has
 * started the handler owns r and its pool (step 5a), so the line then goes
 * to the server's log with the request named from the record, and after the
 * call (finding 35) from the object's own copy.
 */
static void modrb_errors_log(modrb_errors_t *e, VALUE str) {
    VALUE s = rb_obj_as_string(str);
    const char *msg = RSTRING_PTR(s);
    long n = RSTRING_LEN(s);
    modrb_req_t *req = e->req;

    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) {
        n--;
    }

    if (n > INT_MAX) {
        n = INT_MAX;
    }

    if (n > 0) {
        if (req == NULL) {
            ap_log_error(APLOG_MARK, APLOG_ERR, 0, e->s,
                         "mod_rb: rack.errors (%s, after its request ended): "
                         "%.*s",
                         e->what != NULL ? e->what : "a request", (int)n, msg);
        } else if (req->committed) {
            ap_log_error(APLOG_MARK, APLOG_ERR, 0, req->s,
                         "mod_rb: rack.errors (%s, response started): %.*s",
                         req->what, (int)n, msg);
        } else {
            ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, req->r, "%.*s", (int)n,
                          msg);
        }
    }

    RB_GC_GUARD(s);
}

static VALUE modrb_errors_write(VALUE self, VALUE str) {
    VALUE s = rb_obj_as_string(str);

    modrb_errors_log(modrb_errors_get(self), s);

    return LONG2NUM(RSTRING_LEN(s));
}

static VALUE modrb_errors_puts(int argc, VALUE *argv, VALUE self) {
    modrb_errors_t *e = modrb_errors_get(self);
    int i;

    for (i = 0; i < argc; i++) {
        modrb_errors_log(e, argv[i]);
    }

    return Qnil;
}

static VALUE modrb_errors_flush(VALUE self) { return self; }

/*
 * rack.input (finding 30): ModRb::Input reads the body the handler stored
 * (modrb_input_t), from memory or from the spool file, without ever making a
 * whole copy of its own: each read returns only what was asked for. The
 * rules are rack 3.2.9's (SPEC.rdoc:145-156): binary, ASCII-8BIT strings;
 * gets, each and read (IO#read's rules for length and buffer); close says
 * the rest is not needed. rewind is not required by Rack 3 but kept, because
 * Rails 8.1 calls it when present (actionpack request.rb:527-532).
 *
 * The object holds a reference on the body. close drops it (modrb_call_app
 * closes the input when the call ends, on every path), and so does the GC
 * if close never ran; later calls raise IOError, as on a closed IO.
 */
#define MODRB_INPUT_PIECE (1024 * 1024) /* the most read without the GVL */
#define MODRB_INPUT_LINE (8 * 1024)     /* what gets looks at, at a time */

typedef struct {
    modrb_input_t *in; /* NULL once closed */
    apr_off_t pos;
    char *scratch; /* MODRB_INPUT_PIECE for spool reads, malloc'd on use */
} modrb_input_obj_t;

static VALUE modrb_input_class;

/* C only (the GC may call it anywhere): drops the reference if still held. */
static void modrb_input_obj_free(void *p) {
    modrb_input_obj_t *o = p;

    if (o->in != NULL) {
        modrb_input_release(o->in);
    }

    free(o->scratch);
    ruby_xfree(o);
}

static size_t modrb_input_obj_memsize(const void *p) {
    const modrb_input_obj_t *o = p;

    return sizeof(*o) + (o->scratch != NULL ? MODRB_INPUT_PIECE : 0);
}

static const rb_data_type_t modrb_input_type = {
    "mod_rb/input",
    {NULL, modrb_input_obj_free, modrb_input_obj_memsize},
    NULL,
    NULL,
    RUBY_TYPED_FREE_IMMEDIATELY,
};

static modrb_input_obj_t *modrb_input_get(VALUE self) {
    modrb_input_obj_t *o;

    TypedData_Get_Struct(self, modrb_input_obj_t, &modrb_input_type, o);

    return o;
}

static modrb_input_obj_t *modrb_input_open(VALUE self) {
    modrb_input_obj_t *o = modrb_input_get(self);

    if (o->in == NULL) {
        rb_raise(rb_eIOError, "closed stream");
    }

    return o;
}

typedef struct {
    modrb_input_t *in;
    apr_off_t pos;
    char *dst;
    apr_size_t n;
    apr_size_t got;
    apr_status_t rv;
} modrb_input_read_t;

static void *modrb_input_read_nogvl(void *p) {
    modrb_input_read_t *a = p;

    a->rv = modrb_input_read(a->in, a->pos, a->dst, a->n, &a->got);

    return NULL;
}

/*
 * Up to n bytes (at most MODRB_INPUT_PIECE) from the current position,
 * appended to str; with line set, only up to and including the first "\n",
 * and *found says whether there was one. Returns how many bytes were taken
 * (0 at the end). A spool file is read without the GVL, holding a reference
 * of its own, so a close on another thread meanwhile can't free it; the
 * next piece then raises IOError.
 */
static apr_size_t modrb_input_piece(modrb_input_obj_t *o, VALUE str,
                                    apr_size_t n, int line, int *found) {
    modrb_input_t *in = o->in;
    const char *src;
    apr_size_t avail;
    apr_size_t take;

    if (in == NULL) {
        rb_raise(rb_eIOError, "closed stream");
    }

    if (o->pos >= in->len) {
        return 0;
    }

    if ((apr_off_t)n > in->len - o->pos) {
        n = (apr_size_t)(in->len - o->pos);
    }

    if (in->file == NULL) {
        src = in->mem + o->pos;
        avail = n;
    } else {
        modrb_input_read_t a;

        if (o->scratch == NULL) {
            o->scratch = malloc(MODRB_INPUT_PIECE);
            if (o->scratch == NULL) {
                rb_memerror();
            }
        }

        a.in = in;
        a.pos = o->pos;
        a.dst = o->scratch;
        a.n = n;
        a.got = 0;
        a.rv = APR_SUCCESS;

        modrb_input_retain(in);
        rb_thread_call_without_gvl(modrb_input_read_nogvl, &a, NULL, NULL);
        modrb_input_release(in);

        if (a.rv != APR_SUCCESS || a.got == 0) {
            char err[120];

            rb_raise(rb_eIOError, "reading the spooled request body: %s",
                     apr_strerror(a.rv != APR_SUCCESS ? a.rv : APR_EOF, err,
                                  sizeof(err)));
        }

        src = o->scratch;
        avail = a.got;
    }

    take = avail;

    if (line) {
        const char *nl = memchr(src, '\n', avail);

        *found = nl != NULL;
        if (nl != NULL) {
            take = (apr_size_t)(nl - src) + 1;
        }
    }

    rb_str_cat(str, src, (long)take);
    o->pos += (apr_off_t)take;

    return take;
}

/* want bytes (or fewer at the end) appended to str. */
static void modrb_input_fill(modrb_input_obj_t *o, VALUE str, apr_off_t want) {
    while (want > 0) {
        apr_size_t n =
            want > MODRB_INPUT_PIECE ? MODRB_INPUT_PIECE : (apr_size_t)want;
        apr_size_t got = modrb_input_piece(o, str, n, 0, NULL);

        if (got == 0) {
            break;
        }

        want -= (apr_off_t)got;
    }
}

/* read([length, [buffer]]), as IO#read (SPEC.rdoc:149-154). */
static VALUE modrb_input_read_m(int argc, VALUE *argv, VALUE self) {
    modrb_input_obj_t *o = modrb_input_open(self);
    VALUE vlen;
    VALUE buf;
    VALUE str;
    apr_off_t left = o->in->len - o->pos;
    apr_off_t want;

    rb_scan_args(argc, argv, "02", &vlen, &buf);

    if (left < 0) {
        left = 0;
    }

    if (NIL_P(vlen)) {
        want = left;
    } else {
        long len = NUM2LONG(vlen);

        if (len < 0) {
            rb_raise(rb_eArgError, "negative length %ld given", len);
        }

        want = (apr_off_t)len < left ? (apr_off_t)len : left;
    }

    if (want > LONG_MAX) {
        rb_raise(rb_eRangeError,
                 "request body too large to read at once (%lld bytes); read "
                 "it in pieces",
                 (long long)want);
    }

    if (!NIL_P(buf)) {
        StringValue(buf);
        rb_str_modify(buf);
        rb_str_set_len(buf, 0);
        rb_enc_associate_index(buf, rb_ascii8bit_encindex());
        str = buf;
    } else {
        str = rb_str_buf_new((long)want);
    }

    /* A length at the end: nil (the buffer emptied); read(0): "". */
    if (!NIL_P(vlen) && want == 0 && NUM2LONG(vlen) > 0) {
        return Qnil;
    }

    modrb_input_fill(o, str, want);

    return str;
}

/* gets: the next line, "\n" included, or the rest; nil at the end. */
static VALUE modrb_input_gets(VALUE self) {
    modrb_input_obj_t *o = modrb_input_open(self);
    VALUE str;

    if (o->pos >= o->in->len) {
        return Qnil;
    }

    str = rb_str_buf_new(0);

    for (;;) {
        int found = 0;

        if (modrb_input_piece(o, str, MODRB_INPUT_LINE, 1, &found) == 0 ||
            found) {
            break;
        }
    }

    return str;
}

static VALUE modrb_input_each(VALUE self) {
    VALUE line;

    while (!NIL_P(line = modrb_input_gets(self))) {
        rb_yield(line);
    }

    return self;
}

/* close: idempotent, never raises (SPEC.rdoc:156). */
static VALUE modrb_input_close(VALUE self) {
    modrb_input_obj_t *o = modrb_input_get(self);
    modrb_input_t *in = o->in;

    if (in != NULL) {
        o->in = NULL;
        modrb_input_release(in);
    }

    return Qnil;
}

static VALUE modrb_input_rewind(VALUE self) {
    modrb_input_open(self)->pos = 0;

    return INT2FIX(0);
}

static VALUE modrb_input_binmode_p(VALUE self) { return Qtrue; }

static VALUE modrb_input_external_encoding(VALUE self) {
    return rb_enc_from_encoding(rb_ascii8bit_encoding());
}

/* A new rack.input holding a reference on in. Nothing between taking the
 * reference and storing it can raise. */
static VALUE modrb_input_new(modrb_input_t *in) {
    modrb_input_obj_t *o;
    VALUE obj = TypedData_Make_Struct(modrb_input_class, modrb_input_obj_t,
                                      &modrb_input_type, o);

    o->in = in;
    modrb_input_retain(in);

    return obj;
}

static void modrb_stream_define(VALUE mod);

void modrb_rack_init(void) {
    VALUE mod = rb_define_module("ModRb");

    /* Item 12: before the app loads, so config.ru can read them too. */
    rb_define_const(mod, "VERSION",
                    rb_obj_freeze(rb_usascii_str_new_cstr(MODRB_VERSION)));
    rb_define_const(mod, "REVISION",
                    rb_obj_freeze(rb_usascii_str_new_cstr(MODRB_REVISION)));

    modrb_errors_class = rb_define_class_under(mod, "Errors", rb_cObject);

    rb_undef_alloc_func(modrb_errors_class);
    rb_define_method(modrb_errors_class, "write", modrb_errors_write, 1);
    rb_define_method(modrb_errors_class, "puts", modrb_errors_puts, -1);
    rb_define_method(modrb_errors_class, "flush", modrb_errors_flush, 0);
    rb_gc_register_address(&modrb_errors_class);

    modrb_input_class = rb_define_class_under(mod, "Input", rb_cObject);

    rb_undef_alloc_func(modrb_input_class);
    rb_define_method(modrb_input_class, "read", modrb_input_read_m, -1);
    rb_define_method(modrb_input_class, "gets", modrb_input_gets, 0);
    rb_define_method(modrb_input_class, "each", modrb_input_each, 0);
    rb_define_method(modrb_input_class, "close", modrb_input_close, 0);
    rb_define_method(modrb_input_class, "rewind", modrb_input_rewind, 0);
    rb_define_method(modrb_input_class, "binmode?", modrb_input_binmode_p, 0);
    rb_define_method(modrb_input_class, "external_encoding",
                     modrb_input_external_encoding, 0);
    rb_gc_register_address(&modrb_input_class);

    modrb_stream_define(mod);
}

/*
 * The response starts (step 5a): status and headers are already in r and
 * final, and from here this thread never touches r or r->pool again; the
 * handler sends what is queued. eof: the whole body is queued (an ordinary
 * page, which so keeps all or nothing). Otherwise RubyIdleTimeout takes
 * over from RubyTimeout.
 */
static void modrb_commit(modrb_call_ctx_t *ctx, int eof) {
    modrb_chan_commit(ctx->req, ctx->status, eof);
    ctx->committed = 1;

    if (!eof) {
        modrb_deadline_set(ctx->vm, ctx->dl,
                           ctx->idle_secs > 0
                               ? apr_time_now() +
                                     apr_time_from_sec(ctx->idle_secs)
                               : 0,
                           1, ctx->idle_secs);
    }
}

/* After the commit: RubyIdleTimeout counts again from now. */
static void modrb_idle_restart(modrb_call_ctx_t *ctx) {
    if (ctx->idle_secs > 0) {
        apr_atomic_set64(
            &ctx->dl->at,
            (apr_uint64_t)(apr_time_now() + apr_time_from_sec(ctx->idle_secs)));
    }
}

/* The supervisor raised ModRb::Timeout and the app rescued it (Rails' error
 * pages rescue Exception): the request fails all the same. */
static void modrb_raise_if_timed_out(modrb_call_ctx_t *ctx) {
    if (ctx->dl->timed_out) {
        rb_raise(modrb_eTimeout,
                 "%s of %ds exceeded (the app rescued ModRb::Timeout)",
                 ctx->dl->idle ? "RubyIdleTimeout" : "RubyTimeout",
                 ctx->dl->secs);
    }
}

/*
 * One piece of the body into the channel (step 5a): each's chunks and a
 * stream's writes (step 5b). The bytes are copied into a malloc'd chunk, so
 * the app may reuse its String. Before the commit the chunk is only queued,
 * and the response starts with the first chunk after MODRB_COMMIT_BYTES are
 * queued (the one-chunk lookahead, so the window is 64 KB plus one chunk), or
 * with the first chunk of a body that isn't finite (modrb_run_app; a stream
 * never is). After it, the worker first waits for room (without the GVL, the
 * deadline stopped: a slow client is httpd's Timeout's business), and each
 * chunk moves the idle deadline on. If the client is gone, the chunk raises
 * into the app (IOError for each, which ends its each; Errno::EPIPE for a
 * stream, as a socket would); close still runs.
 */
static void modrb_put(modrb_call_ctx_t *ctx, VALUE s, int stream) {
    modrb_req_t *req = ctx->req;
    long len = RSTRING_LEN(s);
    modrb_chunk_t *c;

    modrb_raise_if_timed_out(ctx);

    if (len == 0) {
        return;
    }

    /* The one-chunk lookahead: a finite body that already holds
     * MODRB_COMMIT_BYTES commits at its next chunk, before queueing it, so a
     * body that is one big chunk always ends before the commit and gets
     * Content-Length. */
    if (!ctx->committed && ctx->finite && ctx->sent >= MODRB_COMMIT_BYTES) {
        modrb_commit(ctx, 0);
    }

    if (ctx->committed) {
        while (!modrb_chan_has_room(req, (apr_size_t)len)) {
            apr_atomic_set64(&ctx->dl->at, 0);
            rb_thread_call_without_gvl(modrb_chan_wait_room, req,
                                       modrb_chan_unblock, req);
        }
    }

    c = modrb_chunk_new(RSTRING_PTR(s), (apr_size_t)len);
    RB_GC_GUARD(s);

    if (c == NULL) {
        rb_memerror();
    }

    if (modrb_chan_put(req, c) == MODRB_PUT_GONE) {
        char msg[96];

        ctx->client_gone = 1;
        apr_snprintf(msg, sizeof(msg), "client went away after %lld body bytes",
                     (long long)ctx->sent);
        if (stream) {
            rb_syserr_fail(EPIPE, msg);
        }
        rb_raise(rb_eIOError, "%s", msg);
    }

    ctx->sent += len;

    if (ctx->committed) {
        modrb_idle_restart(ctx);
    } else if (!ctx->finite) {
        modrb_commit(ctx, 0);
    }
}

/* each's block. */
static VALUE modrb_body_chunk(RB_BLOCK_CALL_FUNC_ARGLIST(chunk, ctxv)) {
    modrb_put((modrb_call_ctx_t *)ctxv, rb_obj_as_string(chunk), 0);

    return Qnil;
}

/*
 * Step 5b: the stream a Streaming Body's call gets (Rack 3, SPEC.rdoc:248-252:
 * a body that responds to call and not to each). It writes into the same
 * channel as each (modrb_put), so the commit, backpressure, RubyIdleTimeout
 * and a failure after the commit are the same as for an each-only body.
 *
 * - write/<<: the first non-empty write commits; the client sees each write
 *   as it is made. flush before any write commits with no data, so the
 *   headers go out (modrb_chan_flush); after that it does nothing, because
 *   every chunk already goes out with a FLUSH.
 * - close_write ends the body: the client has the whole response while call
 *   goes on. The idle deadline keeps running from there, so an app can't
 *   hold the worker forever afterwards; a failure then is only logged. A
 *   close while an exception is on its way out doesn't end the body (see
 *   modrb_stream_close_write). If call returns with the write side open,
 *   the body ends then; if it wrote nothing, that is the app's status with
 *   Content-Length 0.
 * - read is rack.input's read (the same object, so they share the position):
 *   the request body was read whole before the app was called (finding 30),
 *   so there is nothing to read from the client.
 * - The stream works only during call, and only on the worker's thread (and
 *   its fibers): another thread gets ThreadError, and any use after call has
 *   returned IOError, so nothing can reach the request once it is finished.
 *   (Cross-thread writes are a later item.)
 */
typedef struct {
    modrb_call_ctx_t *ctx; /* NULL once call has returned */
    VALUE thread;          /* the worker's Thread */
    int rd_closed;
    int wr_closed;
} modrb_stream_t;

static VALUE modrb_stream_class;

static void modrb_stream_mark(void *p) {
    modrb_stream_t *s = p;

    rb_gc_mark(s->thread);
}

static size_t modrb_stream_memsize(const void *p) {
    return sizeof(modrb_stream_t);
}

static const rb_data_type_t modrb_stream_type = {
    "ModRb::Stream",
    {modrb_stream_mark, RUBY_TYPED_DEFAULT_FREE, modrb_stream_memsize},
    NULL,
    NULL,
    RUBY_TYPED_FREE_IMMEDIATELY};

static modrb_stream_t *modrb_stream_raw(VALUE self) {
    return rb_check_typeddata(self, &modrb_stream_type);
}

/* The stream while call runs, on the worker's thread; raises otherwise. */
static modrb_stream_t *modrb_stream_live(VALUE self) {
    modrb_stream_t *s = modrb_stream_raw(self);

    if (s->ctx == NULL) {
        rb_raise(rb_eIOError, "closed stream (the body's call has returned)");
    }

    if (rb_thread_current() != s->thread) {
        rb_raise(rb_eThreadError,
                 "a ModRb::Stream can only be used from the thread that "
                 "called the body (or its fibers)");
    }

    return s;
}

/* The body ends here (close_write, or call returned with it open). */
static void modrb_stream_end_body(modrb_call_ctx_t *ctx) {
    modrb_raise_if_timed_out(ctx);

    if (ctx->committed) {
        modrb_chan_end(ctx->req);
        modrb_idle_restart(ctx);
    } else {
        /* Nothing written: the app's status with Content-Length 0. */
        modrb_commit(ctx, 1);
    }

    ctx->body_ended = 1;
}

static VALUE modrb_stream_write(int argc, VALUE *argv, VALUE self) {
    modrb_stream_t *s = modrb_stream_live(self);
    long total = 0;
    int i;

    if (s->wr_closed) {
        rb_raise(rb_eIOError, "not opened for writing");
    }

    for (i = 0; i < argc; i++) {
        VALUE str = rb_obj_as_string(argv[i]);

        modrb_put(s->ctx, str, 1);
        total += RSTRING_LEN(str);
        RB_GC_GUARD(str);
    }

    return LONG2NUM(total);
}

static VALUE modrb_stream_append(VALUE self, VALUE str) {
    modrb_stream_write(1, &str, self);

    return self;
}

static VALUE modrb_stream_flush(VALUE self) {
    modrb_stream_t *s = modrb_stream_live(self);
    modrb_call_ctx_t *ctx = s->ctx;

    if (s->wr_closed) {
        rb_raise(rb_eIOError, "not opened for writing");
    }

    modrb_raise_if_timed_out(ctx);

    if (!ctx->committed) {
        modrb_commit(ctx, 0);
        modrb_chan_flush(ctx->req);
    }

    return self;
}

static VALUE modrb_stream_read(int argc, VALUE *argv, VALUE self) {
    modrb_stream_t *s = modrb_stream_live(self);

    if (s->rd_closed) {
        rb_raise(rb_eIOError, "not opened for reading");
    }

    return rb_funcallv(s->ctx->input, rb_intern("read"), argc, argv);
}

static VALUE modrb_stream_close_read(VALUE self) {
    modrb_stream_t *s = modrb_stream_raw(self);

    if (s->ctx != NULL) {
        modrb_stream_live(self);
        s->rd_closed = 1;
    }

    return Qnil;
}

/*
 * Apps close the stream in an ensure (Rack's own examples do), so a close
 * while an exception is on its way out ($! set) only closes the write side:
 * the body doesn't end, and the failure cuts the response off as it would
 * for each. Otherwise close_write ends the body now.
 */
static VALUE modrb_stream_close_write(VALUE self) {
    modrb_stream_t *s = modrb_stream_raw(self);

    if (s->ctx != NULL) {
        modrb_stream_live(self);

        if (!s->wr_closed) {
            s->wr_closed = 1;

            /* $!, not rb_errinfo(): inside a Ruby ensure the exception on
             * its way out is in the frame (what $! reads), not in the
             * thread's errinfo (measured). */
            if (NIL_P(rb_gv_get("$!"))) {
                modrb_stream_end_body(s->ctx);
            }
        }
    }

    return Qnil;
}

static VALUE modrb_stream_close(VALUE self) {
    modrb_stream_close_read(self);
    modrb_stream_close_write(self);

    return Qnil;
}

static VALUE modrb_stream_closed_p(VALUE self) {
    modrb_stream_t *s = modrb_stream_raw(self);

    return (s->ctx == NULL || (s->rd_closed && s->wr_closed)) ? Qtrue : Qfalse;
}

static void modrb_stream_define(VALUE mod) {
    modrb_stream_class = rb_define_class_under(mod, "Stream", rb_cObject);

    rb_undef_alloc_func(modrb_stream_class);
    rb_define_method(modrb_stream_class, "read", modrb_stream_read, -1);
    rb_define_method(modrb_stream_class, "write", modrb_stream_write, -1);
    rb_define_method(modrb_stream_class, "<<", modrb_stream_append, 1);
    rb_define_method(modrb_stream_class, "flush", modrb_stream_flush, 0);
    rb_define_method(modrb_stream_class, "close", modrb_stream_close, 0);
    rb_define_method(modrb_stream_class, "close_read", modrb_stream_close_read,
                     0);
    rb_define_method(modrb_stream_class, "close_write",
                     modrb_stream_close_write, 0);
    rb_define_method(modrb_stream_class, "closed?", modrb_stream_closed_p, 0);
    rb_gc_register_address(&modrb_stream_class);
}

static VALUE modrb_stream_call(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;

    return rb_funcall(ctx->body, rb_intern("call"), 1, ctx->stream);
}

/* rb_ensure's ensure function, C only: once call has returned (or raised,
 * or a kill unwinds it) the stream no longer reaches the request. */
static VALUE modrb_stream_invalidate(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    modrb_stream_t *s = RTYPEDDATA_DATA(ctx->stream);

    s->ctx = NULL;
    s->rd_closed = 1;
    s->wr_closed = 1;

    return Qnil;
}

/* A Streaming Body: call(stream) under the deadline; the caller ends the
 * body if the app left it open. */
static void modrb_run_stream(modrb_call_ctx_t *ctx) {
    modrb_stream_t *s;

    ctx->stream = TypedData_Make_Struct(modrb_stream_class, modrb_stream_t,
                                        &modrb_stream_type, s);
    s->ctx = ctx;
    s->thread = rb_thread_current();

    rb_ensure(modrb_stream_call, (VALUE)ctx, modrb_stream_invalidate,
              (VALUE)ctx);
}

/* Step 5c: modrb_file_open without the GVL (opening a file may block). */
typedef struct {
    request_rec *r;
    const apr_array_header_t *roots;
    const char *path;
    apr_file_t *f;
    apr_off_t len;
    apr_status_t rv;
    modrb_file_rc_t rc;
} modrb_file_args_t;

static void *modrb_file_open_nogvl(void *p) {
    modrb_file_args_t *a = p;

    a->rc = modrb_file_open(a->r, a->roots, a->path, &a->f, &a->len, &a->rv);

    return NULL;
}

/*
 * mod_rb answers the request itself (status 404 or 500) instead of sending
 * the app's response: logged here with the reason, then a raise that unwinds
 * through the body's close like any failure before the commit; the worker
 * doesn't log it again (ctx->refused).
 */
static void modrb_refuse(modrb_call_ctx_t *ctx, int status, int level,
                         apr_status_t rv, const char *fmt, ...) {
    request_rec *r = ctx->req->r;
    const char *msg;
    va_list ap;

    va_start(ap, fmt);
    msg = apr_pvsprintf(r->pool, fmt, ap);
    va_end(ap);

    ap_log_rerror(APLOG_MARK, level, rv, r, "mod_rb: %s", msg);
    ctx->req->status = status;
    ctx->refused = 1;
    rb_raise(rb_eRuntimeError, "%s", msg);
}

/*
 * Step 5c: is the response body a file httpd should send? Two ways in, both
 * only under RubySendfileRoot:
 *
 * - An X-Sendfile response header (the app's own, Rack::Sendfile's, or a
 *   proxied upstream's). It is always removed, so a server path never
 *   reaches the client. The app meant a file, so a file that can't be sent
 *   is mod_rb's answer: 404 if it doesn't exist, 500 otherwise (no roots,
 *   relative, outside every root, not a regular file, or a 206 /
 *   Content-Range, which a whole file can't be).
 * - A body that responds to to_path (Rails' send_file, Rack::Files), only
 *   for a 200 without Content-Range: Rack::Files answers a Range itself with
 *   a 206 whose body yields only the requested bytes (rack files.rb:104-106,
 *   a BaseIterator without to_path), and a whole file must never go out under
 *   a part's status or Content-Range. to_path is only an option (SPEC.rdoc
 *   :238), so any refusal falls back to each, logged at debug.
 *
 * Returns 1 with req->file set (the body is then never iterated; its close
 * still runs), 0 to send the body through each.
 */
static int modrb_file_response(modrb_call_ctx_t *ctx, int status) {
    request_rec *r = ctx->req->r;
    modrb_dir_cfg_t *dcfg = ap_get_module_config(r->per_dir_config, &rb_module);
    const apr_array_header_t *roots =
        dcfg != NULL ? dcfg->sendfile_roots : NULL;
    const char *header = apr_table_get(r->headers_out, "X-Sendfile");
    int bodyless = status < 200 || status == 204 || status == 304;
    int partial = status == HTTP_PARTIAL_CONTENT ||
                  apr_table_get(r->headers_out, "Content-Range") != NULL;
    modrb_file_args_t a;

    a.r = r;
    a.roots = roots;
    a.f = NULL;
    a.len = 0;

    if (header != NULL) {
        a.path = apr_pstrdup(r->pool, header);
        apr_table_unset(r->headers_out, "X-Sendfile");

        if (bodyless) {
            return 0;
        }

        if (roots == NULL) {
            modrb_refuse(ctx, HTTP_INTERNAL_SERVER_ERROR, APLOG_ERR, 0,
                         "X-Sendfile %s: no RubySendfileRoot for this location",
                         ap_escape_logitem(r->pool, a.path));
        }

        if (partial) {
            modrb_refuse(ctx, HTTP_INTERNAL_SERVER_ERROR, APLOG_ERR, 0,
                         "X-Sendfile %s with status %d%s: a whole file can't "
                         "be sent as a part",
                         ap_escape_logitem(r->pool, a.path), status,
                         status == HTTP_PARTIAL_CONTENT ? ""
                                                        : " and Content-Range");
        }
    } else {
        VALUE p;

        /* to_path is each's alternative (SPEC.rdoc:238), so a Streaming
         * Body (no each, step 5b) is always called. */
        if (roots == NULL || status != HTTP_OK || partial ||
            !rb_respond_to(ctx->body, rb_intern("to_path")) ||
            !rb_respond_to(ctx->body, rb_intern("each"))) {
            return 0;
        }

        p = rb_funcall(ctx->body, rb_intern("to_path"), 0);
        if (NIL_P(p)) {
            return 0;
        }

        if (!RB_TYPE_P(p, T_STRING)) {
            rb_raise(rb_eTypeError, "body's to_path returned %s, not a String",
                     rb_obj_classname(p));
        }

#ifdef _WIN32
        /* APR takes UTF-8 paths on Windows. */
        p = rb_str_export_to_enc(p, rb_utf8_encoding());
#endif

        if (memchr(RSTRING_PTR(p), '\0', (size_t)RSTRING_LEN(p)) != NULL) {
            RB_GC_GUARD(p);
            return 0;
        }

        a.path =
            apr_pstrmemdup(r->pool, RSTRING_PTR(p), (apr_size_t)RSTRING_LEN(p));
        RB_GC_GUARD(p);
    }

    rb_thread_call_without_gvl(modrb_file_open_nogvl, &a, NULL, NULL);

    if (a.rc == MODRB_FILE_OK) {
        ctx->req->file = a.f;
        ctx->req->file_len = a.len;
        return 1;
    }

    if (header == NULL) {
        ap_log_rerror(APLOG_MARK, APLOG_DEBUG, a.rv, r,
                      "mod_rb: to_path %s not used (%s); sending the body "
                      "through each",
                      ap_escape_logitem(r->pool, a.path),
                      modrb_file_rc_text(a.rc));
        return 0;
    }

    if (a.rc == MODRB_FILE_NOT_FOUND) {
        modrb_refuse(ctx, HTTP_NOT_FOUND, APLOG_INFO, a.rv, "X-Sendfile %s: %s",
                     ap_escape_logitem(r->pool, a.path),
                     modrb_file_rc_text(a.rc));
    }

    modrb_refuse(ctx, HTTP_INTERNAL_SERVER_ERROR, APLOG_ERR, a.rv,
                 "X-Sendfile %s: %s", ap_escape_logitem(r->pool, a.path),
                 modrb_file_rc_text(a.rc));

    return 0; /* not reached */
}

/*
 * The app's call and its response: status, headers, each. From the moment
 * the app has returned a body, ctx->body holds it, so modrb_close_body
 * closes it whatever happens next (finding 26). The status reaches the
 * handler only through the commit: a failure before it must not leave the
 * app's status behind (a 302 with the app's Location, a 204).
 */
static VALUE modrb_run_app(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    request_rec *r = ctx->req->r;
    VALUE triple, headers;
    int status;

    triple = rb_funcall(ctx->app, rb_intern("call"), 1, ctx->env);

    if (!RB_TYPE_P(triple, T_ARRAY) || RARRAY_LEN(triple) != 3) {
        rb_raise(rb_eTypeError, "Rack app must return a 3-element array");
    }

    ctx->body = rb_ary_entry(triple, 2);

    status = NUM2INT(rb_funcall(rb_ary_entry(triple, 0), rb_intern("to_i"), 0));

    /* -1 is a full hijack's answer (Action Cable's client_socket.rb:69-72,
     * stream.rb:98-99): the app expected rack.hijack, which mod_rb doesn't
     * provide (Stage D row C11). */
    if (status == -1) {
        rb_raise(rb_eRangeError,
                 "Rack status -1: the app used rack.hijack (WebSocket), which "
                 "mod_rb doesn't provide; run Action Cable on its own server");
    }

    if (status < 100 || status > 599) {
        rb_raise(rb_eRangeError, "Rack status %d is outside 100..599", status);
    }

    /* Finding 37: a 1xx is never a final response. Sent as one (with the
     * body) a client takes it as interim and reads the body as the next
     * response. Early hints go through rack.early_hints, which mod_rb doesn't
     * provide, so nothing legitimate ends here. */
    if (status < 200) {
        rb_raise(rb_eRangeError,
                 "Rack status %d is not a final response (200..599)", status);
    }

    headers = rb_ary_entry(triple, 1);

    if (!RB_TYPE_P(headers, T_HASH)) {
        rb_raise(rb_eTypeError, "Rack headers must be a Hash");
    }

    /* Before the commit: the handler is waiting and doesn't touch r. */
    rb_hash_foreach(headers, modrb_set_header, (VALUE)r);

    ctx->status = status;

    /* Step 5c: a file body goes to httpd whole, with Content-Length; the
     * worker is free as soon as the body's close has run. */
    if (modrb_file_response(ctx, status)) {
        modrb_raise_if_timed_out(ctx);
        modrb_commit(ctx, 1);
        RB_GC_GUARD(triple);
        return Qtrue;
    }

    /*
     * Rack 3's own signal (SPEC.rdoc:230, :246): a body that responds to
     * to_ary is finite, and so is one that responds to to_path (a file:
     * Rails' send_file, Rack::Files). Those keep all or nothing up to
     * MODRB_COMMIT_BYTES. Any other body may be a stream (Rails' Live and
     * Enumerator bodies, SSE): its first chunk commits, so small events
     * reach the client as they are produced instead of waiting for 64 KB.
     * Only respond_to?: to_ary itself would close the body (:246).
     */
    /* Step 5b: a body with each is an Enumerable Body even if it also has
     * call (SPEC.rdoc:232); only one without each is a Streaming Body. */
    if (rb_respond_to(ctx->body, rb_intern("each"))) {
        ctx->finite = rb_respond_to(ctx->body, rb_intern("to_ary")) ||
                      rb_respond_to(ctx->body, rb_intern("to_path"));

        rb_block_call(ctx->body, rb_intern("each"), 0, NULL, modrb_body_chunk,
                      (VALUE)ctx);
    } else if (rb_respond_to(ctx->body, rb_intern("call"))) {
        modrb_run_stream(ctx);

        if (ctx->body_ended) {
            /* close_write: the response is complete; a timeout the app
             * swallowed afterwards is still logged. */
            modrb_raise_if_timed_out(ctx);
            RB_GC_GUARD(triple);
            return Qtrue;
        }
    } else {
        rb_raise(rb_eTypeError, "Rack body must respond to each or call (%s)",
                 rb_obj_classname(ctx->body));
    }

    modrb_raise_if_timed_out(ctx);

    if (ctx->committed) {
        modrb_chan_end(ctx->req);
    } else {
        modrb_commit(ctx, 1);
    }

    RB_GC_GUARD(triple);

    return Qtrue;
}

/* The body's close, with no time limit (outside the deadline, as Puma). */
static VALUE modrb_close_call(VALUE body) {
    return rb_funcall(body, rb_intern("close"), 0);
}

/*
 * rb_ensure's ensure function: Rack requires close on every path (SPEC.rdoc
 * "close must always be called"), so it runs after a raise in the app, the
 * status, the headers or each, after a timeout, and while a kill unwinds.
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

/* rb_ensure's ensure function: the deadline ends before close, on every
 * path (see modrb_deadline_disarm). */
static VALUE modrb_disarm(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;

    modrb_deadline_disarm(ctx->vm, ctx->dl);

    return Qnil;
}

/* call, status, headers and each under the deadline. */
static VALUE modrb_run_armed(VALUE arg) {
    return rb_ensure(modrb_run_app, arg, modrb_disarm, arg);
}

/* The env, the budget check and the call; inside modrb_call_app's ensure. */
static VALUE modrb_call_app_body(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;
    request_rec *r = ctx->req->r;
    VALUE env = rb_hash_new();
    int secs;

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

    rb_hash_aset(env, rb_str_new_cstr("rack.errors"), ctx->errors);
    rb_hash_aset(env, rb_str_new_cstr("rack.input"), ctx->input);

    {
        modrb_dir_cfg_t *dcfg =
            ap_get_module_config(r->per_dir_config, &rb_module);

        double spent = (double)(apr_time_now() - ctx->req->queued) /
                       (double)APR_USEC_PER_SEC;

        secs = (dcfg != NULL && dcfg->timeout >= 0) ? dcfg->timeout
                                                    : MODRB_TIMEOUT_DEFAULT;

        if (secs > 0 && (double)secs - spent < -0.0) {
            ctx->req->status = HTTP_SERVICE_UNAVAILABLE;
            rb_raise(rb_eRuntimeError,
                     "request budget of %ds exhausted after %.1fs queued", secs,
                     spent);
        }

        /* RubyIdleTimeout, or RubyTimeout's value when unset. */
        ctx->idle_secs = (dcfg != NULL && dcfg->idle_timeout >= 0)
                             ? dcfg->idle_timeout
                             : secs;
    }

    /* ctx lives in modrb_worker_loop's frame on this worker's machine stack,
     * which the GC scans conservatively (vm.c:3724-3729 for other threads,
     * gc.c mark_current_machine_context for this one), so env and body stay
     * alive through close. */
    ctx->env = env;
    ctx->body = Qundef;
    ctx->status = 0;
    ctx->finite = 0;
    ctx->committed = 0;
    ctx->client_gone = 0;
    ctx->body_ended = 0;
    ctx->stream = Qnil;
    ctx->sent = 0;

    /* RubyTimeout counts from the end of the request body to the commit. */
    modrb_deadline_set(
        ctx->vm, ctx->dl,
        secs > 0 ? ctx->req->queued + apr_time_from_sec(secs) : 0, 0, secs);

    rb_ensure(modrb_run_armed, (VALUE)ctx, modrb_close_body, (VALUE)ctx);

    return Qtrue;
}

/* rb_ensure's ensure function, when the call ends, on every path (a kill
 * unwinding included), after the body's close: rack.input is closed (the
 * spool file goes with the last reference, finding 30) and rack.errors is
 * cut off from the record before the worker releases it (finding 35). C
 * only. */
static VALUE modrb_call_end(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;

    modrb_input_close(ctx->input);
    modrb_errors_detach(ctx->errors);

    return Qnil;
}

/*
 * One request. Returns Qtrue once the body has ended (the response may
 * still be on its way to the client); raises on any failure. Whether a
 * failure is a clean 500 or a truncated response depends on ctx->committed,
 * which the worker reads afterwards. rack.input exists before anything can
 * raise, and its ensure covers the rest (the budget check included).
 */
VALUE modrb_call_app(VALUE arg) {
    modrb_call_ctx_t *ctx = (modrb_call_ctx_t *)arg;

    /* Like env, held by ctx on this worker's machine stack (see below). If
     * the second allocation raises, the first object needs nothing: an
     * unclosed Input releases its reference when the GC frees it. */
    ctx->input = modrb_input_new(ctx->req->input);
    ctx->errors = modrb_errors_new(ctx->req);

    return rb_ensure(modrb_call_app_body, arg, modrb_call_end, arg);
}
