/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * Per-vhost apps, findings 5a, 5b and 6: a test build of the module
 * (mod_rb_test.so), for test/config/pass_env.rb, vhost_app.rb and
 * app_process.rb, and test/supervisor/rows.rb. Not installed. It holds two
 * modules:
 *
 *   rb_module       mod_rb itself, unchanged;
 *   rb_test_module  under httpd -t and at every start, a line for each
 *                   server with its settings, and one for each of its
 *                   variables with the SHA-1 of its value, never the value;
 *                   for a vhost's app its program, and with
 *                   MODRB_TEST_ENVIRON (a directory) set the environment
 *                   built for its process, in the file <vhost>.env there, each
 *                   entry ended by a NUL (app_process.rb; fake values);
 *                   and after each request, whether the record of who set a
 *                   source (modrb_origins) was touched. With MODRB_TEST_PIN
 *                   (this file's path) set it keeps itself loaded: httpd
 *                   unloads a module between two reads of the config, which
 *                   alone would empty the record.
 *                   Also the handler modrb-test-app: what this httpd
 *                   child has of its virtual host's app, the token included
 *                   (rows.rb; mod_rb itself never shows it). A number as the
 *                   query string is a wait, in seconds, before it looks.
 */

#include "../../src/mod_rb.c"

#include "http_connection.h"
#include "apr_env.h"
#include "apr_sha1.h"
#ifndef _WIN32
#include <dlfcn.h>
#endif
#ifdef __linux__
#include <dirent.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif
#ifdef _WIN32
#include "../../src/watch.h"
#endif

/* path: this file. One reference more than httpd gives back. */
static void modrb_test_pin(const char *path) {
#ifdef _WIN32
    LoadLibraryA(path);
#else
    dlopen(path, RTLD_NOW);
#endif
}

/* The environment built for a vhost's app, into dir. */
static void modrb_test_environ(apr_pool_t *p, const modrb_srv_cfg_t *cfg,
                               const char *dir, const char *host) {
    const char *const *env = modrb_app_environ(p, cfg);
    apr_file_t *f;

    if (env == NULL ||
        apr_file_open(&f, apr_pstrcat(p, dir, "/", host, ".env", NULL),
                      APR_FOPEN_WRITE | APR_FOPEN_CREATE | APR_FOPEN_TRUNCATE |
                          APR_FOPEN_BINARY,
                      APR_FPROT_OS_DEFAULT, p) != APR_SUCCESS) {
        return;
    }
    for (; *env != NULL; env++) {
        apr_file_write_full(f, *env, strlen(*env) + 1, NULL);
    }
    apr_file_close(f);
}

static int modrb_test_check_config(apr_pool_t *pconf, apr_pool_t *plog,
                                   apr_pool_t *ptemp, server_rec *s) {
    const modrb_srv_cfg_t *base =
        ap_get_module_config(s->module_config, &rb_module);

    for (; s != NULL; s = s->next) {
        const modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);
        const char *host = s->is_virtual ? s->server_hostname : "main";
        int i;

        if (s->is_virtual && cfg == base) {
            ap_log_error(APLOG_MARK, APLOG_STARTUP | APLOG_NOTICE, 0, NULL,
                         "mod_rb test cfg: %s main", host);
            continue;
        }

        ap_log_error(
            APLOG_MARK, APLOG_STARTUP | APLOG_NOTICE, 0, NULL,
            "mod_rb test cfg: %s %s app=%s kind=%d threads=%d dir=%s temp=%s "
            "abort=%d level=%s streams=%d,%d",
            host, cfg->vhost_app ? "own" : "server",
            cfg->app_path != NULL ? cfg->app_path : "-", cfg->app_kind,
            cfg->threads, cfg->app_dir != NULL ? cfg->app_dir : "-",
            cfg->temp_dir != NULL ? cfg->temp_dir : "-", cfg->app_abort,
            cfg->output_level_set ? apr_itoa(ptemp, cfg->output_level) : "-",
            cfg->stdout_mode, cfg->stderr_mode);

        if (cfg->vhost_app) {
            char *dir;

            ap_log_error(APLOG_MARK, APLOG_STARTUP | APLOG_NOTICE, 0, NULL,
                         "mod_rb test program: %s %s", host, cfg->program);
            if (apr_env_get(&dir, "MODRB_TEST_ENVIRON", ptemp) == APR_SUCCESS) {
                modrb_test_environ(ptemp, cfg, dir, host);
            }
        }

        for (i = 0; cfg->env != NULL && i < cfg->env->nelts; i++) {
            const modrb_env_t *e = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);
            char hash[APR_SHA1PW_IDLEN + 2 * APR_SHA1_DIGESTSIZE];

            apr_sha1_base64(e->value, (int)strlen(e->value), hash);
            ap_log_error(APLOG_MARK, APLOG_STARTUP | APLOG_NOTICE, 0, NULL,
                         "mod_rb test: %s %s %s", host, e->name, hash);
        }
    }

    return OK;
}

/* Still in the request's lifetime, so a record made on its pool shows. */
static int modrb_test_log(request_rec *r) {
    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, r->server,
                 "mod_rb test: request %s record %s", r->uri,
                 modrb_origins == NULL ? "untouched" : "TOUCHED");

    return DECLINED;
}

#ifdef __linux__
/* Does this process have the descriptor of a state word, or a socket that
 * listens at an app's path? */
static void modrb_test_fds(request_rec *r) {
    DIR *d = opendir("/proc/self/fd");
    struct dirent *e;

    while (d != NULL && (e = readdir(d)) != NULL) {
        int fd = atoi(e->d_name);
        struct sockaddr_un a;
        socklen_t n = sizeof(a);
        char to[256];
        ssize_t len = readlinkat(dirfd(d), e->d_name, to, sizeof(to) - 1);
        int on = 0;
        socklen_t on_len = sizeof(on);

        if (len <= 0) {
            continue;
        }
        to[len] = '\0';
        if (strstr(to, "modrb_state") != NULL) {
            ap_rprintf(r, "fd state %d\n", fd);
        }
        memset(&a, 0, sizeof(a));
        if (getsockname(fd, (struct sockaddr *)&a, &n) == 0 &&
            a.sun_family == AF_UNIX && strstr(a.sun_path, "/mod_rb/") != NULL &&
            getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &on, &on_len) == 0 &&
            on) {
            ap_rprintf(r, "fd listener %d\n", fd);
        }
    }
    if (d != NULL) {
        closedir(d);
    }
}

#endif
#ifdef MODRB_SUPERVISOR
static int modrb_test_app(request_rec *r) {
    const modrb_srv_cfg_t *cfg =
        ap_get_module_config(r->server->module_config, &rb_module);
    const modrb_app_t *app = cfg->app;
#ifdef __linux__
    char line[512];
    void *page;
    FILE *maps;
#else
    MEMORY_BASIC_INFORMATION m;
    DWORD old;
#endif
    int i;

    if (strcmp(r->handler, "modrb-test-app") != 0) {
        return DECLINED;
    }
    ap_set_content_type(r, "text/plain");
    if (app == NULL) {
        ap_rputs("none\n", r);
        return OK;
    }

    if (r->args != NULL) {
        apr_time_t until = apr_time_now() + apr_time_from_sec(atoi(r->args));

        /* A graceful restart's signal ends a sleep early under prefork. */
        while (apr_time_now() < until) {
            apr_sleep(apr_time_from_msec(100));
        }
    }
#ifdef __linux__
    ap_rprintf(r, "pid %d\nparent %d\n", (int)getpid(), (int)getppid());
#else
    ap_rprintf(r, "pid %lu\nparent %s\n", GetCurrentProcessId(),
               getenv("AP_PARENT_PID"));
#endif
    ap_rprintf(r, "path %s\ntoken ", app->path);
    for (i = 0; i < (int)sizeof(app->token); i++) {
        ap_rprintf(r, "%02x", app->token[i]);
    }
#ifdef _WIN32
    ap_rprintf(r, "\nstate %u\n", (unsigned)*(const volatile LONG *)app->state);
    memset(&m, 0, sizeof(m));
    VirtualQuery(app->state, &m, sizeof(m));
    ap_rprintf(r, "map %s\nprotect %s\n",
               m.AllocationProtect == PAGE_READONLY ? "read-only" : "WRITABLE",
               VirtualProtect((void *)app->state, 4, PAGE_READWRITE, &old)
                   ? "WRITABLE"
                   : "refused");
#else
    ap_rprintf(r, "\nstate %u\n",
               (unsigned)__atomic_load_n(app->state, __ATOMIC_ACQUIRE));

    page = (void *)((apr_uintptr_t)app->state &
                    ~((apr_uintptr_t)sysconf(_SC_PAGESIZE) - 1));
    ap_rprintf(r, "mprotect %s\n",
               mprotect(page, sizeof(apr_uint32_t), PROT_READ | PROT_WRITE) == 0
                   ? "WRITABLE"
                   : strerror(errno));
    modrb_test_fds(r);
    maps = fopen("/proc/self/maps", "r");
    while (maps != NULL && fgets(line, sizeof(line), maps) != NULL) {
        if (strstr(line, "modrb_state") != NULL) {
            char *mode = strchr(line, ' ');

            ap_rprintf(r, "map %.4s\n", mode != NULL ? mode + 1 : "?");
        }
    }
    if (maps != NULL) {
        fclose(maps);
    }
#endif

    return OK;
}
#endif

/* After mod_rb's own hook: refuse a connection while this file is there. */
static int modrb_test_refuse(conn_rec *c, void *csd) {
    const char *file = getenv("MODRB_TEST_REFUSE");
    apr_finfo_t fi;

    (void)csd;
    return file != NULL &&
                   apr_stat(&fi, file, APR_FINFO_TYPE, c->pool) == APR_SUCCESS
               ? HTTP_FORBIDDEN
               : DECLINED;
}

static void modrb_test_register_hooks(apr_pool_t *p) {
    if (getenv("MODRB_TEST_PIN") != NULL) {
        modrb_test_pin(getenv("MODRB_TEST_PIN"));
    }

    ap_hook_check_config(modrb_test_check_config, NULL, NULL, APR_HOOK_LAST);
    ap_hook_log_transaction(modrb_test_log, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_pre_connection(modrb_test_refuse, NULL, NULL, APR_HOOK_LAST);
#ifdef MODRB_SUPERVISOR
    ap_hook_handler(modrb_test_app, NULL, NULL, APR_HOOK_MIDDLE);
#endif
}

module AP_MODULE_DECLARE_DATA rb_test_module = {
    STANDARD20_MODULE_STUFF,  NULL, NULL, NULL, NULL, NULL,
    modrb_test_register_hooks};
