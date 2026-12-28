/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the supervisor (per-vhost apps F6): what is the same on Linux
 * (app_sup_linux.c) and Windows (app_sup_win.c). httpd's parent starts one
 * modrb_watch (watch.c) for each vhost's app, which runs the app's modrb_host:
 * here are its name, its arguments, its startup input and the log lines. Apache
 * side, no Ruby.
 */

#include "app_sup.h"

#include <string.h>
#ifndef _WIN32
#include <strings.h> /* strncasecmp */
#include <syslog.h>  /* LOG_* */
#include <unistd.h>  /* getpid */
#endif

APLOG_USE_MODULE(rb);

/* host_input.c's layout. */
#define MODRB_SUP_HEAD 12
#define MODRB_SUP_INPUT_MAX (1024 * 1024)
static unsigned char *modrb_sup_be32(unsigned char *p, apr_size_t v) {
    *p++ = (unsigned char)(v >> 24);
    *p++ = (unsigned char)(v >> 16);
    *p++ = (unsigned char)(v >> 8);
    *p++ = (unsigned char)v;

    return p;
}

static unsigned char *modrb_sup_str(unsigned char *p, const char *s) {
    apr_size_t n = strlen(s);

    p = modrb_sup_be32(p, n);
    memcpy(p, s, n);

    return p + n;
}

/*
 * The startup input (host_input.c): the token and RubyPassEnv's variables, and
 * room for listener bytes of the listener's data at MODRB_SUP_INPUT_LISTENER.
 * Returns whether they fit.
 */
int modrb_sup_input(apr_pool_t *p, modrb_app_t *app, const modrb_srv_cfg_t *cfg,
                    apr_size_t listener) {
    apr_size_t len = sizeof(app->token) + 4 + listener + 4;
    apr_size_t count = 0;
    unsigned char *w;
    int i;

    for (i = 0; cfg->env != NULL && i < cfg->env->nelts; i++) {
        const modrb_env_t *e = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);

        if (e->passed) {
            len += 4 + strlen(e->name) + 4 + strlen(e->value);
            count++;
        }
    }
    if (len > MODRB_SUP_INPUT_MAX) {
        return 0;
    }

    app->input_len = MODRB_SUP_HEAD + len;
    app->input = w = apr_palloc(p, app->input_len);
    memcpy(w, "modrbs\0\2", 8);
    w = modrb_sup_be32(w + 8, len);
    memcpy(w, app->token, sizeof(app->token));
    w = modrb_sup_be32(w + sizeof(app->token), listener);
    memset(w, 0, listener);
    w = modrb_sup_be32(w + listener, count);
    for (i = 0; cfg->env != NULL && i < cfg->env->nelts; i++) {
        const modrb_env_t *e = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);

        if (e->passed) {
            w = modrb_sup_str(modrb_sup_str(w, e->name), e->value);
        }
    }

    return 1;
}
/* Where a body over RubyInputMemory goes without a RubyTempDir: the app's own
 * TMPDIR, else httpd's temporary directory. */
static const char *modrb_sup_spool(apr_pool_t *p, const modrb_srv_cfg_t *cfg) {
    const char *dir = cfg->temp_dir;
    int i;

    for (i = 0; dir == NULL && cfg->env != NULL && i < cfg->env->nelts; i++) {
        const modrb_env_t *e = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);

        if (!e->passed && strcmp(e->name, "TMPDIR") == 0) {
            dir = e->value;
        }
    }
    if (dir == NULL && apr_temp_dir_get(&dir, p) != APR_SUCCESS) {
        dir = NULL;
    }

    return dir;
}

#ifndef _WIN32
/*
 * The facility and tag that a virtual host's ErrorLog names, its own or the
 * main one, read as httpd's open_error_log does (server/log.c):
 * syslog[:FACILITY[:TAG]], either of them may be missing. httpd has one
 * connection to syslog, so for its own lines the last one in the config counts;
 * an app has its own. Returns -1 if the log isn't syslog.
 */
static int modrb_sup_syslog(apr_pool_t *p, const server_rec *s,
                            const char **tag) {
    static const struct {
        const char *name;
        int value;
    } names[] = {{"auth", LOG_AUTH},     {"authpriv", LOG_AUTHPRIV},
                 {"cron", LOG_CRON},     {"daemon", LOG_DAEMON},
                 {"ftp", LOG_FTP},       {"kern", LOG_KERN},
                 {"lpr", LOG_LPR},       {"mail", LOG_MAIL},
                 {"news", LOG_NEWS},     {"syslog", LOG_SYSLOG},
                 {"user", LOG_USER},     {"uucp", LOG_UUCP},
                 {"local0", LOG_LOCAL0}, {"local1", LOG_LOCAL1},
                 {"local2", LOG_LOCAL2}, {"local3", LOG_LOCAL3},
                 {"local4", LOG_LOCAL4}, {"local5", LOG_LOCAL5},
                 {"local6", LOG_LOCAL6}, {"local7", LOG_LOCAL7}};
    const char *log =
        s->error_fname != NULL ? s->error_fname : ap_server_conf->error_fname;
    const char *end;
    apr_size_t n;
    apr_size_t i;

    if (s->error_log != NULL || log == NULL || strncmp(log, "syslog", 6) != 0) {
        return -1;
    }
    *tag = ap_server_argv0;
    log += 6;
    if (*log != ':') {
        return LOG_LOCAL7;
    }
    end = strchr(++log, ':');
    if (end != NULL && end[1] != '\0') {
        *tag = apr_pstrdup(p, end + 1);
    }
    n = end != NULL ? (apr_size_t)(end - log) : strlen(log);
    for (i = 0; n > 0 && i < sizeof(names) / sizeof(names[0]); i++) {
        if (strncasecmp(log, names[i].name, n) == 0) {
            return names[i].value;
        }
    }

    return LOG_LOCAL7; /* none named; httpd refuses an unknown one */
}
#endif

/* modrb_watch's command line (watch.h), then modrb_host's (host_main.c). */
char **modrb_sup_argv(apr_pool_t *p, const char *name, server_rec *s,
                      const modrb_srv_cfg_t *cfg, int max_conns) {
    static const char *const levels[] = {"emerg",   "alert",  "crit", "err",
                                         "warning", "notice", "info", "debug"};
    apr_array_header_t *v = apr_array_make(p, 32, sizeof(char *));
    const char *spool = modrb_sup_spool(p, cfg);
    int level = ap_get_server_module_loglevel(s, rb_module.module_index);
#ifndef _WIN32
    const char *tag;
    int facility = modrb_sup_syslog(p, s, &tag);
#endif

#define MODRB_ARG(s) (APR_ARRAY_PUSH(v, char *) = apr_pstrdup(p, s))
    MODRB_ARG(cfg->watch);
    MODRB_ARG("--name");
    MODRB_ARG(name);
#ifndef _WIN32
    MODRB_ARG("--parent");
    MODRB_ARG(apr_itoa(p, (int)getpid()));
#endif
    MODRB_ARG("--version");
    MODRB_ARG(MODRB_VERSION);
    MODRB_ARG("--revision");
    MODRB_ARG(MODRB_REVISION);
    MODRB_ARG("--log-level");
    MODRB_ARG(apr_itoa(p, level));
    MODRB_ARG("--output-level");
    MODRB_ARG(
        apr_itoa(p, cfg->output_level_set ? cfg->output_level : APLOG_NOTICE));
#ifndef _WIN32
    if (facility >= 0) {
        MODRB_ARG("--syslog");
        MODRB_ARG(apr_itoa(p, facility));
        MODRB_ARG("--syslog-tag");
        MODRB_ARG(tag);
    }
#endif
    MODRB_ARG("--dir");
    MODRB_ARG(cfg->app_dir);
    MODRB_ARG("--");
    MODRB_ARG(cfg->program);
    MODRB_ARG(cfg->app_path);
    MODRB_ARG("--app-kind");
    MODRB_ARG(cfg->app_kind == MODRB_APP_RACKUP ? "rackup" : "ruby");
    MODRB_ARG("--max-conns");
    MODRB_ARG(apr_itoa(p, max_conns));
    MODRB_ARG("--threads");
    MODRB_ARG(
        apr_itoa(p, cfg->threads > 0 ? cfg->threads : MODRB_THREADS_DEFAULT));
    MODRB_ARG("--abort");
    MODRB_ARG(cfg->app_abort == MODRB_APP_ABORT_IGNORE ? "ignore" : "restart");
    MODRB_ARG("--log-level");
    MODRB_ARG(levels[level < 0 ? 0 : level > 7 ? 7 : level]);
    if (spool != NULL) {
        MODRB_ARG("--spool-dir");
        MODRB_ARG(spool);
    }
#undef MODRB_ARG
    APR_ARRAY_PUSH(v, char *) = NULL;

    return (char **)v->elts;
}

/* The app's name for the log: its virtual host's, with the port, since one
 * name often has an :80 and a :443. */
void modrb_sup_name(char *buf, apr_size_t n, const server_rec *s) {
    const char *host = s->server_hostname != NULL ? s->server_hostname : "?";

    if (s->addrs != NULL && s->addrs->host_port != 0) {
        apr_snprintf(buf, n, "%s:%u", host, (unsigned)s->addrs->host_port);
    } else {
        apr_snprintf(buf, n, "%s", host);
    }
}

/* ---- the log ------------------------------------------------------------ */

/* The app is given up as it starts. */
void modrb_sup_log_given_up(const server_rec *s, const char *name,
                            const char *why) {
    ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s != NULL ? s : ap_server_conf,
                 "mod_rb: vhost app %s: %s; it is not started until httpd "
                 "is restarted, and its requests get 503",
                 name, why);
}

void modrb_sup_log_too_large(const char *name, server_rec *s) {
    ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                 "mod_rb: vhost app %s: its RubyPassEnv variables together "
                 "are over 1 MiB, the most its process takes; it is not "
                 "started, and its requests get 503",
                 name);
}

void modrb_sup_log_killed(const server_rec *s, const char *name, int pid) {
    ap_log_error(APLOG_MARK, APLOG_ERR, 0, s != NULL ? s : ap_server_conf,
                 "mod_rb: vhost app %s: its watcher, pid %d, did not "
                 "stop in time and is killed",
                 name, pid);
}

/* At each start, where the app's requests go. */
void modrb_sup_log_running(server_rec *s, const modrb_srv_cfg_t *cfg, int pid) {
    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                 "mod_rb: the RubyApp in the <VirtualHost> %s (%s:%d) runs "
                 "in a process of its own (watcher pid %d)",
                 s->server_hostname != NULL ? s->server_hostname : "?",
                 cfg->app_file, cfg->app_line, pid);
}

/* ---- a generation ------------------------------------------------------- */

/* How many vhosts have an app of their own. */
unsigned modrb_sup_count(server_rec *main) {
    server_rec *s;
    unsigned n = 0;

    for (s = main; s != NULL; s = s->next) {
        const modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        n += cfg->vhost_app != 0;
    }

    return n;
}

/* As many connections as httpd's children can have at once. */
int modrb_sup_max_conns(void) {
    int daemons = 1;
    int threads = 1;

    ap_mpm_query(AP_MPMQ_MAX_DAEMONS, &daemons);
    ap_mpm_query(AP_MPMQ_MAX_THREADS, &threads);

    return daemons > 0 && threads > 0 ? daemons * threads : 1;
}

/* Does the path of a socket in dir fit? NULL, or why not. */
const char *modrb_sup_dir_fits(apr_pool_t *p, const char *dir) {
    return strlen(dir) + 1 + MODRB_SUP_SOCK_LEN < MODRB_SUP_PATH
               ? NULL
               : apr_psprintf(p,
                              "%s is too long: a socket's path in it would be "
                              "over 107 bytes, the most the system takes (set "
                              "DefaultRuntimeDir)",
                              dir);
}

/* A failure here is a startup error, as it is for the app abort counter. */
int modrb_sup_cant(server_rec *main, const char *why) {
    ap_log_error(APLOG_MARK, APLOG_CRIT, 0, main,
                 "mod_rb: can't start the virtual hosts' apps: %s", why);

    return HTTP_INTERNAL_SERVER_ERROR;
}