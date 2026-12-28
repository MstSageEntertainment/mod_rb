/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the Apache side's header: the core's header (modrb_core.h), then
 * httpd's, config, and what only the Apache side calls. No Ruby headers here.
 * Everything that touches the Ruby C API lives in rb_vm.c and rb_rack.c,
 * which include rb_internal.h (Ruby's headers first, then modrb_core.h).
 */

#ifndef MOD_RB_H
#define MOD_RB_H

#include "modrb_core.h"

#include "httpd.h"
#include "http_config.h"
#include "http_log.h"
#include "http_protocol.h"
#include "http_core.h"
#include "ap_mpm.h"
#include "util_filter.h"
#include "apr_buckets.h"

extern module AP_MODULE_DECLARE_DATA rb_module;

/* The core's log levels and statuses are httpd's (per-vhost apps F4s); a
 * mismatch is an array of size -1. */
#define MODRB_SAME(name, a, b)                                                 \
    typedef char modrb_same_##name[(a) == (b) ? 1 : -1]
MODRB_SAME(emerg, MODRB_LOG_EMERG, APLOG_EMERG);
MODRB_SAME(alert, MODRB_LOG_ALERT, APLOG_ALERT);
MODRB_SAME(crit, MODRB_LOG_CRIT, APLOG_CRIT);
MODRB_SAME(err, MODRB_LOG_ERR, APLOG_ERR);
MODRB_SAME(warning, MODRB_LOG_WARNING, APLOG_WARNING);
MODRB_SAME(notice, MODRB_LOG_NOTICE, APLOG_NOTICE);
MODRB_SAME(info, MODRB_LOG_INFO, APLOG_INFO);
MODRB_SAME(debug, MODRB_LOG_DEBUG, APLOG_DEBUG);
MODRB_SAME(line_max, MODRB_LOG_LINE_MAX, MAX_STRING_LEN);
MODRB_SAME(ok, MODRB_HTTP_OK, HTTP_OK);
MODRB_SAME(partial, MODRB_HTTP_PARTIAL_CONTENT, HTTP_PARTIAL_CONTENT);
MODRB_SAME(not_found, MODRB_HTTP_NOT_FOUND, HTTP_NOT_FOUND);
MODRB_SAME(ise, MODRB_HTTP_INTERNAL_SERVER_ERROR, HTTP_INTERNAL_SERVER_ERROR);
MODRB_SAME(unavailable, MODRB_HTTP_SERVICE_UNAVAILABLE,
           HTTP_SERVICE_UNAVAILABLE);
#undef MODRB_SAME

/* The core's server is httpd's server_rec, and its request's host is the
 * request_rec: the only conversions between them. */
static APR_INLINE modrb_srv_t *modrb_srv(server_rec *s) {
    return (modrb_srv_t *)s;
}

static APR_INLINE server_rec *modrb_server(modrb_srv_t *s) {
    return (server_rec *)s;
}

static APR_INLINE request_rec *modrb_req_r(const modrb_req_t *req) {
    return req->host;
}

#define MODRB_THREADS_MAX 256
#define MODRB_TIMEOUT_DEFAULT 30

/* worker/event: how long a child ending for the app's restart waits for
 * its other connections before it cuts them. */
#define MODRB_RECYCLE_WAIT_SEC 30

/* Finding 29: RubyStdout / RubyStderr. errorlog (the default) captures the
 * stream into httpd's error log; inherit leaves the child's fd as it is. */
enum { MODRB_OUTPUT_ERRORLOG = 0, MODRB_OUTPUT_INHERIT };

#ifdef _WIN32
/*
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
#endif

/*
 * One RubyEnv or RubyPassEnv entry. value may be a secret: it is never
 * logged or put into an error message; name, directive and file:line may be.
 * The one deliberate exception is BUNDLE_GEMFILE: the config.ru startup
 * notice logs the Gemfile path even when it came from RubyEnv or
 * RubyPassEnv, because it is a path and Bundler prints it anyway.
 */
typedef struct {
    const char *name;
    const char *value;
    const char *directive;
    const char *file;
    int line;
    int passed; /* RubyPassEnv's: never in a process's environment block */
} modrb_env_t;

/* Why a request for a vhost's app got 503 before anything of it was sent
 * (app_conn.c), and how often, for the log. One of these per app and httpd
 * child, all of it through APR's atomics. */
typedef enum {
    MODRB_APP_REFUSE_FAILED = 0,
    MODRB_APP_REFUSE_WAITING,
    MODRB_APP_REFUSE_WATCHER,
    MODRB_APP_REFUSE_LOADING,
    MODRB_APP_REFUSE_CONNECT,
    MODRB_APP_REFUSALS
} modrb_app_refusal_t;

typedef struct {
    volatile apr_uint32_t refused[MODRB_APP_REFUSALS];
    volatile apr_uint64_t logged[MODRB_APP_REFUSALS];
    volatile apr_uint32_t watcher_told; /* its end is in the log */
} modrb_app_notes_t;

/*
 * A vhost app's process as this generation of httpd knows it (app_sup.c, per
 * vhost apps F6). httpd's children inherit it, or on Windows find it in shared
 * memory: where the app listens, the token its HELLO wants, and the state,
 * MODRB_APP_* in watch.h, mapped read-only. The token is a secret: never
 * logged, never in an argument.
 */
typedef struct {
    const char *path;
    unsigned char token[32];
    const apr_uint32_t *state;
    const char *name;    /* in log lines */
    const server_rec *s; /* its virtual host, whose log they are in */
    modrb_app_notes_t *notes;
#ifdef _WIN32
    HANDLE watcher; /* in httpd's child, only to wait for; NULL: none */
#endif

    /* For the parent's next start of it. */
    apr_pool_t *pconf;
    char **argv;
    const char *const *env;
    unsigned char *input; /* host_input.c's layout; holds secrets */
    apr_size_t input_len;
} modrb_app_t;

typedef struct {
    const char *app_path;
    int app_kind;         /* MODRB_APP_RUBY or MODRB_APP_RACKUP */
    const char *app_file; /* where RubyApp was set */
    int app_line;
    int vhost_app; /* a <VirtualHost>'s own RubyApp (per-vhost apps F5b) */
    const char *program;      /* and modrb_host's path, to run it (F6) */
    const char *watch;        /* modrb_watch's, which starts that */
    const modrb_app_t *app;   /* its process, set by post_config */
    int threads;              /* 0: MODRB_THREADS_DEFAULT */
    apr_array_header_t *env;  /* of modrb_env_t, in config order */
    const char *app_dir;      /* RubyAppDir, absolute; NULL: leave it alone */
    const char *app_dir_file; /* where RubyAppDir was set, for errors */
    int app_dir_line;
    const char *temp_dir; /* RubyTempDir, absolute; NULL: APR's temp dir */
    int app_abort;        /* RubyAppAbort: MODRB_APP_ABORT_* */
    int app_abort_set;
    int stdout_mode;      /* RubyStdout: MODRB_OUTPUT_* */
    int stderr_mode;      /* RubyStderr: MODRB_OUTPUT_* */
    int output_level;     /* RubyOutputLevel, if output_level_set */
    int output_level_set; /* 0: APLOG_NOTICE */
} modrb_srv_cfg_t;

/* Request bodies up to this many bytes stay in memory; larger ones are
 * spooled to a file in RubyTempDir. Puma's MAX_BODY (const.rb:145-148). */
#define MODRB_INPUT_MEMORY_DEFAULT (112 * 1024)
#define MODRB_INPUT_MEMORY_MAX (1024 * 1024 * 1024)

typedef struct {
    const char *mount;
    int enabled;
    int timeout;      /* RubyTimeout: the whole body here to the response's
                         start */
    int idle_timeout; /* RubyIdleTimeout: longest gap once it started; -1:
                         unset (RubyTimeout's value) */
    apr_off_t input_memory; /* RubyInputMemory; -1: unset (the default) */
    /* RubySendfileRoot (step 5c): the directories (modrb_root_t *, private
     * to mod_rb.c: the configured and the final spelling, resolved at
     * config time). NULL: none set here (the parent's list applies); a
     * section that sets any replaces it. */
    apr_array_header_t *sendfile_roots;
    /* The server that list was set in: a vhost's app takes only its own
     * (per-vhost apps F7). */
    const server_rec *sendfile_server;
} modrb_dir_cfg_t;

/* This location's RubyInputMemory, resolved. */
static APR_INLINE apr_off_t modrb_input_limit(const modrb_dir_cfg_t *cfg) {
    return cfg->input_memory >= 0 ? cfg->input_memory
                                  : MODRB_INPUT_MEMORY_DEFAULT;
}

/* mod_rb.c: what both ways to an app share: reading a request's body, the end
 * of a response that broke after its start, and a file as the response */
int modrb_read_body(request_rec *r, apr_off_t limit, modrb_input_t *in);
void modrb_pass_broken(request_rec *r, apr_bucket_brigade *bb);
int modrb_send_file(request_rec *r, apr_file_t *file, apr_off_t len);

/* app_conn.c: a request for a vhost's own app (per-vhost apps F7; plain C, no
 * Ruby). app: NULL if it has no process. */
int modrb_app_handler(request_rec *r, const modrb_dir_cfg_t *dcfg,
                      const modrb_app_t *app);

/* mod_rb.c: a file response under RubySendfileRoot (step 5c; plain C, no
 * Ruby, so the worker calls it without the GVL; it uses r->pool, which the
 * worker owns until the commit) */
modrb_file_rc_t modrb_file_open(request_rec *r, const apr_array_header_t *roots,
                                const char *path, apr_file_t **fp,
                                apr_off_t *len, apr_status_t *rv);

/* req_view.c: the request view, built by the handler */
void modrb_reqview_build(request_rec *r, modrb_req_t *req);

/* mod_rb.c: are these one variable (on Windows Path and PATH are)? */
int modrb_env_name_eq(const char *a, const char *b);

/* app_proc.c: the programs and the environment of a vhost app's process
 * (per-vhost apps F6; plain C, no Ruby) */
#ifdef _WIN32
#define MODRB_HOST_PROGRAM "modrb_host.exe"
#define MODRB_WATCH_PROGRAM "modrb_watch.exe"
#else
#define MODRB_HOST_PROGRAM "modrb_host"
#define MODRB_WATCH_PROGRAM "modrb_watch"
#endif
const char *modrb_app_program(apr_pool_t *p, const char *name,
                              const char **program);
const char *const *modrb_app_environ(apr_pool_t *p, const modrb_srv_cfg_t *cfg);

/* app_sup.c, app_sup_linux.c, app_sup_win.c: httpd's parent starts and watches
 * those processes (per-vhost apps F6; plain C, no Ruby) */
#if defined(__linux__) || defined(_WIN32)
#define MODRB_SUPERVISOR 1
int modrb_sup_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                          apr_pool_t *ptemp, server_rec *main);
#endif
#ifdef __linux__
int modrb_sup_monitor(apr_pool_t *p, server_rec *s);
void modrb_sup_child_init(void);
#endif
#ifdef _WIN32
void modrb_sup_child_status(server_rec *s, pid_t pid, ap_generation_t gen,
                            int slot, mpm_child_status state);
#endif

/* app_abort.c: the app abort counter and the child's restart (finding 33;
 * plain C, no Ruby) */
int modrb_abort_post_config(apr_pool_t *pconf, apr_pool_t *ptemp,
                            server_rec *s);
int modrb_abort_child_init(apr_pool_t *pchild, server_rec *s);
#ifdef _WIN32
/* In httpd's parent, as a restart begins: did mod_rb ask for it? */
int modrb_abort_asked(server_rec *s);
#endif
#ifndef _WIN32
void modrb_abort_child_status(server_rec *s, pid_t pid, ap_generation_t gen,
                              int slot, mpm_child_status state);
/* Its hooks: the one above, and those that count a child's connections. */
void modrb_abort_hooks(void);
#endif
/* Finding 18, mpm_winnt (no-ops elsewhere): a crash ends the child with
 * APEXIT_CHILDSICK, not the CRT's 3, so httpd starts a new one. _process
 * (SIGABRT) once in child_init; _thread (SEGV, ILL, FPE) on the VM thread
 * before ruby_init and on each worker (modrb_core.h). */
void modrb_crash_guard_process(void);

/* output.c: the app's stdout and stderr into the error log (finding 29;
 * plain C, no Ruby). child_init calls it before the VM thread exists; the
 * drain runs in a pchild cleanup, and before worker/event's exit(0). */
void modrb_output_child_init(apr_pool_t *pchild, server_rec *s,
                             const modrb_srv_cfg_t *cfg);
void modrb_output_drain(void);

#endif
