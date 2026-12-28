/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the request as the Ruby side sees it (the view: the values that
 * become the Rack env) and the response head the Ruby side writes. The
 * Apache side of the Rack protocol, so rb_rack.c never reads or writes the
 * request_rec for them. No Ruby headers: this file includes mod_rb.h only.
 */

#include "mod_rb.h"

#include <stdarg.h> /* va_list */
#include <string.h> /* strcmp, strncmp, strchr, strlen */

APLOG_USE_MODULE(rb);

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
static void modrb_view_headers(request_rec *r, modrb_reqview_t *v) {
    const apr_array_header_t *arr = apr_table_elts(r->headers_in);
    const apr_table_entry_t *e = (const apr_table_entry_t *)arr->elts;
    modrb_pair_t *vars = apr_palloc(r->pool, sizeof(*vars) * (arr->nelts + 1));
    int n = 0;
    int i;

    for (i = 0; i < arr->nelts; i++) {
        char *key;
        char *p;

        if (strcasecmp(e[i].key, "Content-Type") == 0) {
            vars[n].name = "CONTENT_TYPE";
            vars[n++].value = e[i].val;
            continue;
        }

        if (strcasecmp(e[i].key, "Content-Length") == 0) {
            vars[n].name = "CONTENT_LENGTH";
            vars[n++].value = e[i].val;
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

        vars[n].name = key;
        vars[n++].value = e[i].val;
    }

    v->vars = vars;
    v->nvars = n;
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
static void modrb_view_path(request_rec *r, const modrb_dir_cfg_t *cfg,
                            modrb_reqview_t *v) {
    const char *mount = NULL;
    const char *script_name = "";
    const char *decoded_rest = r->uri;
    const char *raw_rest;
    const char *path_info = NULL;
    int nsegs = 0;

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

    v->script_name = script_name;
    v->path_info = path_info;
}

/*
 * The handler, once the body has been read and before the request is
 * queued: the worker reads the view, never r, to build the Rack env.
 */
void modrb_reqview_build(request_rec *r, modrb_req_t *req) {
    modrb_dir_cfg_t *dcfg = ap_get_module_config(r->per_dir_config, &rb_module);
    modrb_reqview_t *v = apr_pcalloc(r->pool, sizeof(*v));

    v->method = r->method;
    modrb_view_path(r, dcfg, v);
    v->query = r->args;
    v->server_name = ap_get_server_name(r);
    v->server_port = apr_psprintf(r->pool, "%u", ap_get_server_port(r));
    v->protocol = r->protocol;
    v->remote_addr = r->useragent_ip;
    v->url_scheme = ap_http_scheme(r);

    modrb_view_headers(r, v);

    v->timeout = (dcfg != NULL && dcfg->timeout >= 0) ? dcfg->timeout
                                                      : MODRB_TIMEOUT_DEFAULT;
    /* RubyIdleTimeout, or RubyTimeout's value when unset. */
    v->idle_timeout = (dcfg != NULL && dcfg->idle_timeout >= 0)
                          ? dcfg->idle_timeout
                          : v->timeout;
    v->has_sendfile_roots = dcfg != NULL && dcfg->sendfile_roots != NULL;

    req->view = v;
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
 * A response header's name, copied into r->pool (the bytes up to len, or
 * to an embedded NUL), or NULL if the header is not sent: Content-Length
 * (httpd sets its own) and the hop-by-hop headers (logged). The worker,
 * before the commit.
 */
const char *modrb_head_name(modrb_req_t *req, const char *name,
                            apr_size_t len) {
    request_rec *r = modrb_req_r(req);
    const char *copy = apr_pstrmemdup(r->pool, name, len);

    if (strcasecmp(copy, "content-length") == 0) {
        return NULL;
    }

    if (modrb_is_hop_header(copy)) {
        int level = strcasecmp(copy, "transfer-encoding") == 0 ? APLOG_WARNING
                                                               : APLOG_DEBUG;

        /* The name is one of the list's, so it needs no escaping. */
        ap_log_rerror(APLOG_MARK, level, 0, r,
                      "mod_rb: the app's %s header was dropped (httpd frames "
                      "the response and manages the connection)",
                      copy);
        return NULL;
    }

    return copy;
}

/*
 * One response header value (len bytes). Rack 2 joined multiple values with
 * "\n", so each line becomes its own header; an empty value yields no lines
 * and so no header.
 */
void modrb_head_add(modrb_req_t *req, const char *name, const char *val,
                    apr_size_t len) {
    request_rec *r = modrb_req_r(req);
    char *copy = apr_pstrmemdup(r->pool, val, len);
    char *last = NULL;
    char *line;

    for (line = apr_strtok(copy, "\n", &last); line != NULL;
         line = apr_strtok(NULL, "\n", &last)) {
        if (strcasecmp(name, "content-type") == 0) {
            ap_set_content_type(r, apr_pstrdup(r->pool, line));
        } else {
            apr_table_add(r->headers_out, name, line);
        }
    }
}

/* A response header's value, removed from the response (X-Sendfile); NULL if
 * the app didn't set it. */
const char *modrb_head_take(modrb_req_t *req, const char *name) {
    request_rec *r = modrb_req_r(req);
    const char *val = apr_table_get(r->headers_out, name);

    if (val == NULL) {
        return NULL;
    }

    val = apr_pstrdup(r->pool, val);
    apr_table_unset(r->headers_out, name);

    return val;
}

int modrb_head_has(modrb_req_t *req, const char *name) {
    return apr_table_get(modrb_req_r(req)->headers_out, name) != NULL;
}

/* A copy of len bytes in r->pool, for the worker before the commit. */
const char *modrb_req_strdup(modrb_req_t *req, const char *s, apr_size_t len) {
    return apr_pstrmemdup(modrb_req_r(req)->pool, s, len);
}

/* Step 5c: modrb_file_open with this location's RubySendfileRoot list. Plain
 * C: the worker calls it without the GVL. origin says where the path came
 * from (per-vhost apps F4b, part 1); the containment check is the same for
 * both, so the module doesn't use it. */
modrb_file_rc_t modrb_req_file_open(modrb_req_t *req, int origin,
                                    const char *path, apr_file_t **fp,
                                    apr_off_t *len, apr_status_t *rv) {
    (void)origin;

    request_rec *r = modrb_req_r(req);
    modrb_dir_cfg_t *dcfg = ap_get_module_config(r->per_dir_config, &rb_module);

    return modrb_file_open(r, dcfg != NULL ? dcfg->sendfile_roots : NULL, path,
                           fp, len, rv);
}

/*
 * A log line about the request, under the caller's file and line
 * (MODRB_LOG_MARK in the call, so the line is where the call starts, as with
 * ap_log_rerror) and this file's module (rb_module, so the line is tagged rb
 * as before; per-vhost apps F4s); the worker, before the commit. The level is
 * checked first, as
 * ap_log_rerror does, so a line that isn't logged isn't formatted. The text
 * goes through a buffer on the stack, not r->pool, so an app that writes a lot
 * to rack.errors doesn't grow the pool; httpd builds each error log line in a
 * MAX_STRING_LEN buffer too (log.c:1169), so nothing it would have kept is
 * cut.
 */
void modrb_req_log(const char *file, int line, modrb_req_t *req, int level,
                   apr_status_t rv, const char *fmt, ...) {
    request_rec *r = modrb_req_r(req);
    char buf[MAX_STRING_LEN];
    va_list ap;

    if (!APLOG_R_MODULE_IS_LEVEL(r, APLOG_MODULE_INDEX, level)) {
        return;
    }

    va_start(ap, fmt);
    apr_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    ap_log_rerror_(file, line, APLOG_MODULE_INDEX, level, rv, r, "%s", buf);
}

/* A string escaped for a log line (ap_escape_logitem), in r->pool; the
 * worker, before the commit. */
const char *modrb_req_escape(modrb_req_t *req, const char *s) {
    return ap_escape_logitem(modrb_req_r(req)->pool, s);
}
