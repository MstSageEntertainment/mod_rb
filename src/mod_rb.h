/*
 * mod_rb - the Apache side's header: config, request records, the queue and
 * the supervisor's state. No Ruby headers here. Everything that touches the
 * Ruby C API lives in rb_vm.c and rb_rack.c, which include rb_internal.h
 * (Ruby's headers first, then this one).
 */

#ifndef MOD_RB_H
#define MOD_RB_H

#include "httpd.h"
#include "http_config.h"
#include "http_log.h"
#include "http_protocol.h"
#include "http_core.h"
#include "ap_mpm.h"
#include "apr_strings.h"
#include "apr_lib.h"
#include "apr_thread_proc.h"
#include "apr_thread_mutex.h"
#include "apr_thread_cond.h"
#include "apr_queue.h"
#include "apr_atomic.h"
#include "util_filter.h"
#include "apr_buckets.h"

extern module AP_MODULE_DECLARE_DATA rb_module;

#define MODRB_THREADS_DEFAULT 4
#define MODRB_THREADS_MAX 256
#define MODRB_QUEUE_FALLBACK 256
#define MODRB_TIMEOUT_DEFAULT 30
#define MODRB_WAIT_TICK apr_time_from_sec(1)

/* Dead workers are replaced at most this often; past it, replacement waits. */
#define MODRB_RESPAWN_MAX 10
#define MODRB_RESPAWN_WINDOW_SEC 60

struct modrb_worker;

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
} modrb_env_t;

/*
 * How RubyApp is loaded, decided at config time by the path's suffix with
 * the same rule as Rack::Builder.parse_file: ending in exactly ".ru"
 * (case-sensitive) is a rackup file, anything else a Ruby file that
 * evaluates to the app.
 */
enum {
    MODRB_APP_RUBY = 0, /* a Ruby file whose value is the app */
    MODRB_APP_RACKUP    /* a config.ru, through Rack::Builder.parse_file */
};

typedef struct {
    const char *app_path;
    int app_kind; /* MODRB_APP_RUBY or MODRB_APP_RACKUP */
    int threads;
    apr_array_header_t *env; /* of modrb_env_t, in config order */
    const char *app_dir;     /* RubyAppDir, absolute; NULL: leave it alone */
    const char *app_dir_file; /* where RubyAppDir was set, for errors */
    int app_dir_line;
} modrb_srv_cfg_t;

typedef struct {
    const char *mount;
    int enabled;
    int timeout;
} modrb_dir_cfg_t;

typedef struct {
    apr_thread_t *thread;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int ready;
    int shutdown;
    server_rec *s;
    apr_pool_t *pool;
    int threads;
    apr_queue_t *queue;
    const char *app_path;
    int app_kind;
    int app_loaded;
    volatile apr_uint32_t stopping;
    /* Set while no worker is alive (replacement deferred); clears when one
     * starts again. Requests are refused at once while it is set. */
    volatile apr_uint32_t no_workers;
    /* Worker exits reach the supervisor (the VM thread) through these.
     * sup_mutex guards exited, n_exited and sup_kick, and is never held
     * together with a request's mutex or across Ruby. */
    apr_thread_mutex_t *sup_mutex;
    apr_thread_cond_t *sup_cond;
    struct modrb_worker **exited;
    int n_exited;
    int sup_kick;
} modrb_vm_t;

/*
 * The rendezvous record for one request. It lives in its own pool, not
 * r->pool, because a handler may give up and return while its entry is
 * still queued. refs (handler + queue) is atomic, not under mutex; the last
 * release destroys own. claimed and abandoned are set under mutex: a worker
 * claims only if not abandoned, a handler abandons only if not claimed.
 * The body and result stay in r->pool (pool), which only a worker that has
 * claimed the request touches.
 */
typedef struct {
    apr_pool_t *own;
    volatile apr_uint32_t refs;
    apr_pool_t *pool;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int claimed;
    int abandoned;
    int done;
    int failed;
    const char *result;
    apr_size_t len;
    request_rec *r;
    const char *body;
    apr_size_t body_len;
    int status;
    apr_time_t queued;
} modrb_req_t;

/*
 * Why a request was answered 503 without reaching the app. Refusals are
 * logged at most once per MODRB_RESPAWN_WINDOW_SEC per reason, with a count
 * (finding 16); the rest are counted and flushed later.
 */
typedef enum {
    MODRB_REFUSE_NONE = 0,
    MODRB_REFUSE_NO_APP,     /* no app loaded */
    MODRB_REFUSE_NO_WORKERS, /* no live worker (replacement deferred) */
    MODRB_REFUSE_STOPPING,   /* the VM is stopping */
    MODRB_REFUSE_COUNT
} modrb_refusal_t;

/* req_queue.c: request records and the queue (Apache side) */
void modrb_vm_set(modrb_vm_t *vm);
apr_status_t modrb_vm_submit(modrb_req_t *req, modrb_refusal_t *why);
modrb_refusal_t modrb_vm_unavailable(void);
void modrb_refusal_note(server_rec *s, modrb_refusal_t why);
void modrb_refusals_flush(server_rec *s, modrb_refusal_t why, const char *when);
void modrb_refusals_flush_all(server_rec *s);
void modrb_vm_drain(modrb_vm_t *vm, int status);
modrb_req_t *modrb_req_create(request_rec *r);
void modrb_req_release(modrb_req_t *req);

/* rb_vm.c: the Ruby VM thread, as the Apache side calls it */
void modrb_vm_start(apr_pool_t *p, server_rec *s, const char *app_path,
                    int app_kind, int threads);
void modrb_log_versions(server_rec *s);

#endif
