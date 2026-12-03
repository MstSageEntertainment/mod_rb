/* mod_rb - shared types and the include preamble. */

#ifndef MOD_RB_H
#define MOD_RB_H

/*
 *  Ruby must be included before APR/httpd. Ruby's win32.h defines struct iovec
 *  unguarded; APR's apr_want.h guards its identical definition behind
 *  APR_IOVEC_DEFINED, so Ruby goes first and we tell APR to stand down.
 *
 *  Ruby's win32.h also defines strcasecmp/strncasecmp, which apr_general.h
 *  redefines identically; MSVC warns on any macro redefinition, so Ruby's are
 *  dropped and APR's are allowed to land.
 */
#include <ruby.h>
#include <ruby/version.h>
#include <ruby/thread.h>

#define APR_IOVEC_DEFINED 1

#undef strcasecmp
#undef strncasecmp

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
 */
typedef struct {
    const char *name;
    const char *value;
    const char *directive;
    const char *file;
    int line;
} modrb_env_t;

typedef struct {
    const char *app_path;
    int threads;
    apr_array_header_t *env; /* of modrb_env_t, in config order */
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
    VALUE app;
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

typedef struct {
    modrb_vm_t *vm;
    modrb_req_t *req;
    VALUE env;
} modrb_call_ctx_t;

/* rb_vm.c */
void modrb_vm_start(apr_pool_t *p, server_rec *s, const char *app_path,
                    int threads);
apr_status_t modrb_vm_submit(modrb_req_t *req);
int modrb_vm_unavailable(void);
modrb_req_t *modrb_req_create(request_rec *r);
void modrb_req_release(modrb_req_t *req);
void modrb_log_exception(server_rec *s, const char *what);

/* rb_rack.c */
VALUE modrb_call_app(VALUE arg);
void modrb_rack_init(void);

#endif
