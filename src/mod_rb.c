/* mod_rb - run Rack applications in-process in Apache. */

#include "mod_rb.h"

#ifdef _WIN32
#include <windows.h> /* MultiByteToWideChar, SecureZeroMemory */
#endif
#include <errno.h>  /* EILSEQ, errno */
#include <stdlib.h> /* _wputenv_s, setenv */
#include <string.h> /* strstr, strpbrk */

/*
 * The mount is set by RubyHandler On (modrb_set_handler), not here: every
 * section that uses any mod_rb directive gets a config, and taking its path
 * as the mount let a nested <Location> with only RubyTimeout move
 * SCRIPT_NAME.
 */
static void *modrb_create_dir_cfg(apr_pool_t *p, char *dir) {
    modrb_dir_cfg_t *cfg = apr_pcalloc(p, sizeof(*cfg));
    cfg->enabled = -1;
    cfg->timeout = -1;

    return cfg;
}

static void *modrb_merge_dir_cfg(apr_pool_t *p, void *basev, void *addv) {
    modrb_dir_cfg_t *base = basev;
    modrb_dir_cfg_t *add = addv;
    modrb_dir_cfg_t *merged = apr_pcalloc(p, sizeof(*merged));

    merged->mount = add->mount != NULL ? add->mount : base->mount;
    merged->enabled = add->enabled != -1 ? add->enabled : base->enabled;
    merged->timeout = add->timeout >= 0 ? add->timeout : base->timeout;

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

    /* Rack's own rule (Rack::Builder.parse_file): exactly ".ru". */
    {
        apr_size_t n = strlen(cfg->app_path);

        cfg->app_kind = n >= 3 && strcmp(cfg->app_path + n - 3, ".ru") == 0
                            ? MODRB_APP_RACKUP
                            : MODRB_APP_RUBY;
    }

    return NULL;
}

/*
 * The Rack mount for a RubyHandler On: the path of the nearest enclosing
 * <Location>, walking up through containers that aren't path sections
 * (<If>, <Limit>, <IfModule>...). The path is read from the <Location>
 * node's own arguments, as urlsection reads them, because inside <If>
 * cmd->path is the dummy "*If". A regex <Location ~>, <LocationMatch>, a
 * filesystem section, <Proxy> or <VirtualHost> found first gives no mount.
 */
static const char *modrb_location_mount(cmd_parms *cmd) {
    static const char *const stops[] = {
        "<LocationMatch", "<Directory", "<DirectoryMatch",
        "<Files",         "<FilesMatch", "<Proxy",
        "<ProxyMatch",    "<VirtualHost", NULL};
    const ap_directive_t *d;

    for (d = cmd->directive->parent; d != NULL; d = d->parent) {
        const char *const *stop;

        if (strcasecmp(d->directive, "<Location") == 0) {
            const char *endp = ap_strrchr_c(d->args, '>');
            const char *args;
            char *path;
            apr_size_t n;

            if (endp == NULL) {
                return NULL;
            }

            args = apr_pstrmemdup(cmd->temp_pool, d->args, endp - d->args);
            path = ap_getword_conf(cmd->pool, &args);

            /* "~" (a regex Location) or anything that isn't a URL path */
            if (path[0] != '/') {
                return NULL;
            }

            n = strlen(path);

            while (n > 1 && path[n - 1] == '/') {
                path[--n] = '\0';
            }

            return n > 1 ? path : NULL;
        }

        for (stop = stops; *stop != NULL; stop++) {
            if (strcasecmp(d->directive, *stop) == 0) {
                return NULL;
            }
        }
    }

    return NULL;
}

static const char *modrb_set_handler(cmd_parms *cmd, void *dcfg, int flag) {
    modrb_dir_cfg_t *cfg = dcfg;

    cfg->enabled = flag ? 1 : 0;

    if (flag) {
        cfg->mount = modrb_location_mount(cmd);
    }

    return NULL;
}

static const char *modrb_set_timeout(cmd_parms *cmd, void *dcfg,
                                     const char *arg) {
    modrb_dir_cfg_t *cfg = dcfg;
    char *end;
    long n = strtol(arg, &end, 10);

    if (*end != '\0' || n < 0 || n > 86400) {
        return "RubyTimeout: expected a whole number of seconds, 0 to disable";
    }

    cfg->timeout = (int)n;

    return NULL;
}

static const char *modrb_set_threads(cmd_parms *cmd, void *dummy,
                                     const char *arg) {
    modrb_srv_cfg_t *cfg;
    char *end;
    long n;
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);

    if (err != NULL) {
        return err;
    }

    n = strtol(arg, &end, 10);

    if (*end != '\0' || n < 1 || n > MODRB_THREADS_MAX) {
        return apr_psprintf(cmd->pool,
                            "RubyThreads: expected a whole number from 1 to %d",
                            MODRB_THREADS_MAX);
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);
    cfg->threads = (int)n;

    return NULL;
}

/*
 * RubyEnv and RubyPassEnv: environment variables set in the child before
 * the Ruby VM starts (modrb_env_apply). Server config only: ENV belongs to
 * the whole process, so a per-vhost value could not be honoured.
 *
 * Values may be secrets. They are never logged and never put into an error
 * message; names and file:line are.
 */
static int modrb_env_name_eq(const char *a, const char *b) {
#ifdef _WIN32
    return strcasecmp(a, b) == 0; /* Path and PATH are one variable */
#else
    return strcmp(a, b) == 0;
#endif
}

static const char *modrb_env_add(cmd_parms *cmd, const char *name,
                                 const char *value) {
    modrb_srv_cfg_t *cfg =
        ap_get_module_config(cmd->server->module_config, &rb_module);
    const char *what = cmd->cmd->name;
    modrb_env_t *e;
    int i;

    if (*name == '\0' || ap_strchr_c(name, '=') != NULL) {
        return apr_psprintf(cmd->pool,
                            "%s: the name must be non-empty and contain no '='",
                            what);
    }

    if (*value == '\0') {
        return apr_psprintf(cmd->pool,
                            "%s %s: empty value (an environment variable "
                            "cannot be empty on Windows)",
                            what, name);
    }

    if (cfg->env == NULL) {
        cfg->env = apr_array_make(cmd->pool, 8, sizeof(modrb_env_t));
    }

    for (i = 0; i < cfg->env->nelts; i++) {
        const modrb_env_t *prev = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);

        if (modrb_env_name_eq(prev->name, name)) {
            return apr_psprintf(cmd->pool,
                                "%s %s: already set by %s %s at %s:%d", what,
                                name, prev->directive, prev->name, prev->file,
                                prev->line);
        }
    }

    e = apr_array_push(cfg->env);
    e->name = apr_pstrdup(cmd->pool, name);
    e->value = apr_pstrdup(cmd->pool, value);
    e->directive = what;
    e->file = cmd->directive != NULL ? cmd->directive->filename : "?";
    e->line = cmd->directive != NULL ? cmd->directive->line_num : 0;

    return NULL;
}

/*
 * RubyEnv NAME VALUE. httpd expands ${...} over the whole config line
 * before splitting it into arguments (config.c, ap_resolve_env), and leaves
 * an undefined ${X} in place (after logging AH00111 with its name). So a
 * value still holding "${...}" was not resolved; it is refused rather than
 * passed on literally. The message says nothing about the value.
 */
static const char *modrb_set_env(cmd_parms *cmd, void *dummy,
                                 const char *name, const char *value) {
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);
    const char *open;

    if (err != NULL) {
        return err;
    }

    open = strstr(value, "${");
    if (open != NULL && ap_strchr_c(open + 2, '}') != NULL) {
        return apr_psprintf(cmd->pool,
                            "RubyEnv %s: the value still contains ${...} "
                            "after expansion (an undefined Define or "
                            "environment variable? httpd names it in AH00111)",
                            name);
    }

    return modrb_env_add(cmd, name, value);
}

/*
 * RubyPassEnv NAME [SOURCE]: NAME gets the value of ${SOURCE} (SOURCE
 * defaults to NAME), looked up by httpd itself: a Define (including those
 * mod_dotenv makes), else httpd's own environment. The value never passes
 * through the config line, so spaces, quotes and backslashes survive and no
 * config dump shows it.
 */
static const char *modrb_pass_env(cmd_parms *cmd, void *dummy,
                                  const char *name, const char *source) {
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);
    const char *ref;
    const char *value;

    if (err != NULL) {
        return err;
    }

    if (source == NULL) {
        source = name;
    }

    if (*source == '\0' || strpbrk(source, ":{}$") != NULL) {
        return apr_psprintf(cmd->pool,
                            "RubyPassEnv %s: the source name must be "
                            "non-empty and contain no ':', '{', '}' or '$'",
                            name);
    }

    ref = apr_pstrcat(cmd->temp_pool, "${", source, "}", NULL);
    value = ap_resolve_env(cmd->temp_pool, ref);

    if (value == NULL || strcmp(value, ref) == 0) {
        return apr_psprintf(cmd->pool,
                            "RubyPassEnv %s: %s is not defined (no Define "
                            "and no variable in httpd's environment)",
                            name, source);
    }

    return modrb_env_add(cmd, name, value);
}

/*
 * RubyAppDir <dir>: the working directory for the child, set in child_init
 * before the Ruby VM starts (modrb_app_dir_apply). Without it mod_rb leaves
 * the working directory alone: the service's child runs in httpd's install
 * directory (mpm_winnt.c sets it), a console child in its launch directory.
 * The working directory belongs to the whole process, so this reaches every
 * module in the child; server config only, as with RubyEnv. A relative path
 * resolves against ServerRoot, like every httpd path.
 */
static const char *modrb_set_app_dir(cmd_parms *cmd, void *dummy,
                                     const char *arg) {
    modrb_srv_cfg_t *cfg;
    apr_finfo_t finfo;
    apr_status_t rv;
    const char *dir;
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);

    if (err != NULL) {
        return err;
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    if (cfg->app_dir != NULL) {
        return apr_psprintf(cmd->pool, "RubyAppDir: already set at %s:%d",
                            cfg->app_dir_file, cfg->app_dir_line);
    }

    dir = ap_server_root_relative(cmd->pool, arg);
    if (dir == NULL) {
        return apr_pstrcat(cmd->pool, "RubyAppDir: invalid path ", arg, NULL);
    }

    rv = apr_stat(&finfo, dir, APR_FINFO_TYPE, cmd->temp_pool);
    if (rv != APR_SUCCESS) {
        return apr_psprintf(cmd->pool, "RubyAppDir: %s does not exist (%pm)",
                            dir, &rv);
    }

    if (finfo.filetype != APR_DIR) {
        return apr_psprintf(cmd->pool, "RubyAppDir: %s is not a directory",
                            dir);
    }

    cfg->app_dir = dir;
    cfg->app_dir_file = cmd->directive != NULL ? cmd->directive->filename : "?";
    cfg->app_dir_line = cmd->directive != NULL ? cmd->directive->line_num : 0;

    return NULL;
}

static const command_rec modrb_cmds[] = {
    AP_INIT_FLAG("RubyHandler", modrb_set_handler, NULL, ACCESS_CONF,
                 "On to serve this location with the Ruby application"),
    AP_INIT_TAKE1("RubyTimeout", modrb_set_timeout, NULL, ACCESS_CONF,
                  "Seconds to allow the application per request, 0 to disable"),
    AP_INIT_TAKE1("RubyApp", modrb_set_app, NULL, RSRC_CONF,
                  "Path to a Ruby file that evaluates to a Rack application"),
    AP_INIT_TAKE1("RubyThreads", modrb_set_threads, NULL, RSRC_CONF,
                  "Number of Ruby worker threads per child, 1 to 256"),
    AP_INIT_TAKE2("RubyEnv", modrb_set_env, NULL, RSRC_CONF,
                  "Environment variable NAME VALUE for the Ruby VM's process"),
    AP_INIT_TAKE12("RubyPassEnv", modrb_pass_env, NULL, RSRC_CONF,
                   "Environment variable NAME for the Ruby VM's process, from "
                   "the Define or httpd environment variable SOURCE "
                   "(default NAME)"),
    AP_INIT_TAKE1("RubyAppDir", modrb_set_app_dir, NULL, RSRC_CONF,
                  "Working directory for the child process running the Ruby "
                  "app (absolute, or relative to ServerRoot)"),
    {NULL}};

/*
 * Set one variable in this process's environment. On Windows through the
 * CRT's _wputenv_s, as Ruby's own ENV[]= does (hash.c ruby_setenv): it
 * updates both the CRT's copy and the Win32 block, which Ruby reads
 * (win32.c w32_getenv) and child processes inherit. httpd, Ruby and the
 * other modules share one CRT, so the variable is visible process-wide.
 */
static int modrb_env_set(apr_pool_t *p, const char *name, const char *value) {
#ifdef _WIN32
    int nlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1,
                                   NULL, 0);
    int vlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                                   NULL, 0);
    wchar_t *wname;
    wchar_t *wvalue;
    int rc;

    if (nlen == 0 || vlen == 0) {
        return EILSEQ; /* not valid UTF-8 */
    }

    wname = apr_palloc(p, nlen * sizeof(wchar_t));
    wvalue = apr_palloc(p, vlen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, nlen);
    MultiByteToWideChar(CP_UTF8, 0, value, -1, wvalue, vlen);

    rc = _wputenv_s(wname, wvalue);
    /* Clears only this temporary UTF-16 copy. The value itself stays in
     * cfg->env and in the process environment (where the app reads it). */
    SecureZeroMemory(wvalue, vlen * sizeof(wchar_t));

    return rc;
#else
    return setenv(name, value, 1) == 0 ? 0 : errno;
#endif
}

/*
 * Apply RubyEnv/RubyPassEnv in the child, before the Ruby VM starts: before
 * ruby_sysinit (Ruby's init_env only fills HOME, USER, TMPDIR when missing),
 * ruby_options (RUBYOPT, RUBYLIB) and the app load (BUNDLE_GEMFILE,
 * RAILS_ENV). The parent process never runs child_init. Logs names only.
 * Returns 0 if any variable could not be set.
 */
static int modrb_env_apply(apr_pool_t *p, server_rec *s,
                           const modrb_srv_cfg_t *cfg) {
    const char *names = NULL;
    int ok = 1;
    int i;

    if (cfg->env == NULL || cfg->env->nelts == 0) {
        return 1;
    }

    for (i = 0; i < cfg->env->nelts; i++) {
        const modrb_env_t *e = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);
        int rc = modrb_env_set(p, e->name, e->value);

        if (rc != 0) {
            ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                         "mod_rb: %s %s (%s:%d) could not be set (error %d%s)",
                         e->directive, e->name, e->file, e->line, rc,
                         rc == EILSEQ ? ", not valid UTF-8" : "");
            ok = 0;
            continue;
        }

        names = names == NULL ? e->name
                              : apr_pstrcat(p, names, ", ", e->name, NULL);
    }

    if (names != NULL) {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb: environment set: %s", names);
    }

    return ok;
}

/*
 * Apply RubyAppDir in the child: after RubyEnv, before the VM thread starts,
 * so every Ruby step (ruby_options, relative RUBYLIB entries, the app load)
 * sees it. child_init runs before mpm_winnt creates the child's worker
 * threads, so no request thread exists yet. Modules whose own startup ran
 * earlier keep what they read then (PHP reads the directory once, in
 * post_config). Returns 0 if the directory could not be set.
 */
static int modrb_app_dir_apply(apr_pool_t *p, server_rec *s,
                               const modrb_srv_cfg_t *cfg) {
    apr_status_t rv;

    if (cfg->app_dir == NULL) {
        return 1;
    }

    rv = apr_filepath_set(cfg->app_dir, p);
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                     "mod_rb: RubyAppDir %s (%s:%d) could not be set",
                     cfg->app_dir, cfg->app_dir_file, cfg->app_dir_line);
        return 0;
    }

    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                 "mod_rb: working directory set to %s (RubyAppDir)",
                 cfg->app_dir);

    return 1;
}

static void modrb_child_init(apr_pool_t *p, server_rec *s) {
    modrb_srv_cfg_t *cfg = ap_get_module_config(s->module_config, &rb_module);
    const char *app_path = cfg->app_path;

    if (!modrb_env_apply(p, s, cfg) && app_path != NULL) {
        ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                     "mod_rb: not loading %s: its environment could not be "
                     "set (see above); requests will get 503",
                     app_path);
        app_path = NULL;
    }

    if (!modrb_app_dir_apply(p, s, cfg) && app_path != NULL) {
        ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                     "mod_rb: not loading %s: its working directory could "
                     "not be set (see above); requests will get 503",
                     app_path);
        app_path = NULL;
    }

    modrb_vm_start(p, s, app_path, cfg->app_kind, cfg->threads);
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
    modrb_refusal_t why = MODRB_REFUSE_NONE;
    apr_time_t deadline = 0;
    int secs;
    int done;
    int failed = 0;
    int status = 0;
    const char *result = NULL;
    apr_size_t len = 0;

    modrb_dir_cfg_t *dcfg = ap_get_module_config(r->per_dir_config, &rb_module);
    if (dcfg == NULL || dcfg->enabled != 1) {
        return DECLINED;
    }

    req = modrb_req_create(r);
    if (req == NULL) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                      "mod_rb: could not create the request record");
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    {
        int rc = modrb_read_body(r, &req->body, &req->body_len);

        if (rc != OK) {
            modrb_req_release(req); /* the queue's reference, never used */
            modrb_req_release(req);
            return rc;
        }
    }

    rv = modrb_vm_submit(req, &why);
    if (rv != APR_SUCCESS) {
        if (why != MODRB_REFUSE_NONE) {
            /* No app, no worker, or stopping: one line per window. */
            modrb_refusal_note(r->server, why);
        } else {
            ap_log_rerror(APLOG_MARK, APLOG_ERR, rv, r,
                          rv == APR_EAGAIN ? "mod_rb: request queue full"
                                           : "mod_rb: could not queue the "
                                             "request");
        }
        modrb_req_release(req); /* the queue never took it */
        modrb_req_release(req);
        return HTTP_SERVICE_UNAVAILABLE;
    }

    /* The same budget modrb_call_app applies, counted from arrival. */
    secs = dcfg->timeout >= 0 ? dcfg->timeout : MODRB_TIMEOUT_DEFAULT;
    if (secs > 0) {
        deadline = req->queued + apr_time_from_sec(secs);
    }

    /*
     * Wait in ticks. While no worker has claimed the request, give up once
     * the budget is spent, no worker is alive, or the VM is stopping. Once
     * claimed, the worker owns r, so wait for done; with no budget left the
     * tick is the full second, never zero.
     */
    apr_thread_mutex_lock(req->mutex);

    while (!req->done) {
        apr_interval_time_t wait = MODRB_WAIT_TICK;

        if (!req->claimed) {
            apr_time_t now = apr_time_now();

            /* What this check saw is what the request is refused for. */
            why = modrb_vm_unavailable();
            if (why != MODRB_REFUSE_NONE ||
                (deadline != 0 && now >= deadline)) {
                req->abandoned = 1;
                break;
            }

            if (deadline != 0 && deadline - now < wait) {
                wait = deadline - now;
            }
        }

        apr_thread_cond_timedwait(req->cond, req->mutex, wait);
    }

    done = req->done;
    if (done) {
        failed = req->failed;
        status = req->status;
        result = req->result;
        len = req->len;
    }

    apr_thread_mutex_unlock(req->mutex);
    modrb_req_release(req);

    if (!done) {
        if (why != MODRB_REFUSE_NONE) {
            modrb_refusal_note(r->server, why);
        } else {
            ap_log_rerror(APLOG_MARK, APLOG_WARNING, 0, r,
                          "mod_rb: no Ruby worker took the request within "
                          "its budget");
        }
        return HTTP_SERVICE_UNAVAILABLE;
    }

    if (failed) {
        return status != 0 ? status : HTTP_INTERNAL_SERVER_ERROR;
    }

    r->status = status;

    ap_rwrite(result, (int)len, r);

    return OK;
}

static int modrb_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                             apr_pool_t *ptemp, server_rec *s) {
    modrb_log_versions(s);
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
