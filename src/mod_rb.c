/* mod_rb - run Rack applications in-process in Apache. */

#include "mod_rb.h"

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

static const command_rec modrb_cmds[] = {
    AP_INIT_FLAG("RubyHandler", modrb_set_handler, NULL, ACCESS_CONF,
                 "On to serve this location with the Ruby application"),
    AP_INIT_TAKE1("RubyTimeout", modrb_set_timeout, NULL, ACCESS_CONF,
                  "Seconds to allow the application per request, 0 to disable"),
    AP_INIT_TAKE1("RubyApp", modrb_set_app, NULL, RSRC_CONF,
                  "Path to a Ruby file that evaluates to a Rack application"),
    AP_INIT_TAKE1("RubyThreads", modrb_set_threads, NULL, RSRC_CONF,
                  "Number of Ruby worker threads per child, 1 to 256"),
    {NULL}};

static void modrb_child_init(apr_pool_t *p, server_rec *s) {
    modrb_srv_cfg_t *cfg = ap_get_module_config(s->module_config, &rb_module);

    modrb_vm_start(p, s, cfg->app_path, cfg->threads);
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

    rv = modrb_vm_submit(req);
    if (rv != APR_SUCCESS) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, rv, r,
                      rv == APR_EAGAIN
                          ? "mod_rb: request queue full"
                          : "mod_rb: no Ruby app loaded, no live Ruby "
                            "worker, or shutting down");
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

            if (modrb_vm_unavailable() ||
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
        ap_log_rerror(APLOG_MARK, APLOG_WARNING, 0, r,
                      "mod_rb: no Ruby worker took the request within its "
                      "budget, no live Ruby worker, or shutting down");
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
