/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the core's header: the VM's and the request record's state, the
 * queue, request bodies, the chunk channel, and what the core asks of its
 * host. APR only: no httpd header and no Ruby header (per-vhost apps F4s), so
 * the app process can compile the core without httpd. rb_vm.c and rb_rack.c
 * get it through rb_internal.h (Ruby's headers first), req_queue.c directly,
 * and the Apache side through mod_rb.h.
 */

#ifndef MODRB_CORE_H
#define MODRB_CORE_H

#include "apr_strings.h"
#include "apr_lib.h"
#include "apr_thread_proc.h"
#include "apr_thread_mutex.h"
#include "apr_thread_cond.h"
#include "apr_queue.h"
#include "apr_atomic.h"
#include "apr_file_io.h"

#include "version.h"
#include "modrb_build.h" /* MODRB_REVISION, written at build time */

/*
 * The host's server, opaque to the core: it is only passed back to the host
 * (log lines, the abort counter). In the module it is httpd's server_rec
 * (mod_rb.h's modrb_srv and modrb_server, the only conversions).
 */
typedef struct modrb_srv modrb_srv_t;

/* Log levels, the values of syslog's and httpd's (mod_rb.h checks that they
 * equal APLOG_*). MODRB_LOG_MARK is the caller's file and line. */
#define MODRB_LOG_EMERG 0
#define MODRB_LOG_ALERT 1
#define MODRB_LOG_CRIT 2
#define MODRB_LOG_ERR 3
#define MODRB_LOG_WARNING 4
#define MODRB_LOG_NOTICE 5
#define MODRB_LOG_INFO 6
#define MODRB_LOG_DEBUG 7
#define MODRB_LOG_MARK __FILE__, __LINE__
/* The longest log line text the host keeps: httpd's MAX_STRING_LEN. */
#define MODRB_LOG_LINE_MAX 8192

/* The HTTP statuses the core sets (mod_rb.h checks that they equal HTTP_*). */
#define MODRB_HTTP_OK 200
#define MODRB_HTTP_PARTIAL_CONTENT 206
#define MODRB_HTTP_NOT_FOUND 404
#define MODRB_HTTP_INTERNAL_SERVER_ERROR 500
#define MODRB_HTTP_SERVICE_UNAVAILABLE 503

#define MODRB_THREADS_DEFAULT 4
#define MODRB_QUEUE_FALLBACK 256
#define MODRB_WAIT_TICK apr_time_from_sec(1)

/* Dead workers are replaced at most this often; past it, replacement waits. */
#define MODRB_RESPAWN_MAX 10
#define MODRB_RESPAWN_WINDOW_SEC 60

/*
 * Finding 33: the app ended the Ruby VM (an abort_on_exception thread, a
 * thread's SystemExit, fatal, Thread.main.raise). RubyAppAbort restart (the
 * default) gets a new child; past MODRB_ABORT_MAX aborts in the window the
 * app is failed: 503 until httpd is restarted. ignore logs and goes on.
 */
#define MODRB_ABORT_MAX 5
#define MODRB_ABORT_WINDOW_SEC 600

enum { MODRB_APP_ABORT_RESTART = 0, MODRB_APP_ABORT_IGNORE };

/* vm->ending */
enum { MODRB_ENDING_NONE = 0, MODRB_ENDING_RESTART, MODRB_ENDING_FAILED };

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

struct modrb_worker;

/*
 * Streaming (step 5a). The worker hands the body over in chunks; the handler
 * may send only once the response is committed: when the body has ended, or
 * (for a finite body) with the first chunk after MODRB_COMMIT_BYTES are
 * queued, or (for any other body) with its first chunk. Until then a failure is
 * still a clean 500 (all or nothing for ordinary pages). Once committed, the
 * worker waits (without the GVL) while MODRB_CHAN_LIMIT bytes are queued and
 * the client hasn't taken them.
 */
#define MODRB_COMMIT_BYTES (64 * 1024)
#define MODRB_CHAN_LIMIT (256 * 1024)

/* One body chunk: malloc'd by the worker, freed by the bucket that sends
 * it (or by whoever drops the channel). */
typedef struct modrb_chunk {
    struct modrb_chunk *next;
    apr_size_t len;
    char data[];
} modrb_chunk_t;

typedef struct {
    apr_thread_t *thread;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;
    int ready;
    int shutdown;
    modrb_srv_t *s;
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
    /* When the supervisor's current wait ends (0: no time limit), under
     * sup_mutex: a worker whose request deadline is earlier kicks it. */
    apr_time_t sup_wake_at;
    /* Finding 33: RubyAppAbort, and MODRB_ENDING_* once the app has ended
     * the VM (stopping is set with it). */
    int app_abort;
    volatile apr_uint32_t ending;
    /* Finding 56, under sup_mutex: Ruby has stopped; and how long whoever
     * stops it waits for that (0: not asked to stop yet). A condition of its
     * own: sup_cond is signalled for one waiter, the supervisor. */
    int ended;
    apr_thread_cond_t *ended_cond;
    apr_time_t stop_by;
} modrb_vm_t;

/* How long the VM has to stop, from an abort or from the process's stop on: the
 * running requests and the app's at_exit code. */
#define MODRB_VM_STOP_SEC 30

/*
 * A request body (finding 30), read whole by the handler before the request
 * is queued: in memory up to RubyInputMemory bytes, otherwise in a spool
 * file that is never seen by name again (unlinked at once off Windows,
 * delete-on-close on Windows), so it goes away with its last handle, also
 * when the process dies. Its own unmanaged pool holds both; refs (the
 * request record, and rack.input's Ruby object once one exists) is atomic,
 * and the last release destroys the pool, which closes the file. Written
 * only by the handler before the request is queued, read only by the worker
 * after it is popped (the queue orders the two).
 */
typedef struct {
    apr_pool_t *own;
    volatile apr_uint32_t refs;
    char *mem;          /* in memory: the bytes (NULL when spooled) */
    apr_size_t mem_cap; /* allocated for mem */
    apr_file_t *file;   /* spooled: the file, positioned anywhere */
    apr_off_t len;      /* the body's length */
} modrb_input_t;

/* One request variable, under its CGI name (CONTENT_TYPE, HTTP_HOST, ...). */
typedef struct {
    const char *name;
    const char *value;
} modrb_pair_t;

/*
 * What the Ruby side needs to know about a request, built by the handler
 * (req_view.c) in r->pool once the body has been read, before the request
 * is queued; read-only afterwards. A NULL string is an empty one.
 */
typedef struct {
    const char *method;
    const char *script_name;
    const char *path_info;
    const char *query;
    const char *server_name;
    const char *server_port;
    const char *protocol;
    const char *remote_addr;
    const char *url_scheme;
    const modrb_pair_t *vars; /* the request headers, in table order */
    int nvars;
    int timeout;      /* RubyTimeout, resolved (0: no limit) */
    int idle_timeout; /* RubyIdleTimeout, resolved (RubyTimeout's if unset) */
    int has_sendfile_roots;
} modrb_reqview_t;

/*
 * The rendezvous record for one request. It lives in its own pool, not
 * r->pool, because a handler may give up and return while its entry is
 * still queued. refs (handler + queue) is atomic, not under mutex; the last
 * release destroys own. claimed and abandoned are set under mutex: a worker
 * claims only if not abandoned, a handler abandons only if not claimed.
 * The request body is input, with references of its own.
 *
 * Who touches the host's request (host; r in the module): a worker that has
 * claimed the request, until it commits (status and headers are final,
 * committed set under mutex); from then on only the handler, which sends the
 * body. After the commit the worker touches only this record (own pool, the
 * chunk channel, s and what), so the handler may return while the worker is
 * still running the app or close.
 */
typedef struct {
    apr_pool_t *own;
    volatile apr_uint32_t refs;
    apr_pool_t *pool;
    apr_thread_mutex_t *mutex;
    apr_thread_cond_t *cond;       /* handler waits: claimed, data, done */
    apr_thread_cond_t *space_cond; /* worker waits: room in the channel */
    int claimed;
    int abandoned;
    int done;   /* the worker is finished; without a commit, a failure (status,
                   or 0 for 500) */
    void *host; /* the host's request: request_rec in the module
                   (mod_rb.h's modrb_req_r); the core never reads it */
    modrb_srv_t *s;       /* the request's server, usable after the commit */
    const char *what;     /* "METHOD /uri" in own, for logs after the commit */
    modrb_input_t *input; /* the request body; released with the record */
    const modrb_reqview_t *view; /* in r->pool; set before the request is
                                    queued */
    int status;
    apr_time_t queued; /* the whole body was here; RubyTimeout starts */
    /* The chunk channel, all under mutex. */
    modrb_chunk_t *head;
    modrb_chunk_t *tail;
    apr_size_t queued_bytes;
    apr_size_t want; /* the size of the chunk the worker waits to queue */
    int committed;   /* status and headers final; the handler may send */
    int eof;         /* the body has ended (set with or after committed) */
    int broken;      /* failed after the commit: the handler truncates */
    int client_gone; /* sending failed: the worker's next chunk raises */
    int wake;        /* modrb_chan_unblock: end the worker's space wait */
    int flush; /* step 5b: the app flushed; the handler passes a FLUSH even
                  with nothing queued, so the headers go out */
    /* Step 5c: the response body is this file (to_path or X-Sendfile under
     * RubySendfileRoot), opened in r->pool by the worker before the commit,
     * which then commits with eof; the handler sends it with file buckets.
     * NULL: the body came through the channel. */
    apr_file_t *file;
    apr_off_t file_len;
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
    MODRB_REFUSE_FAILED,     /* the app aborted too often (finding 33);
                                logged per request at debug only */
    MODRB_REFUSE_COUNT
} modrb_refusal_t;

/* req_queue.c: request records and the queue */
void modrb_vm_set(modrb_vm_t *vm);
apr_status_t modrb_vm_submit(modrb_req_t *req, modrb_refusal_t *why);
modrb_refusal_t modrb_vm_refusal(void);
modrb_refusal_t modrb_vm_unavailable(void);
void modrb_refusal_note(modrb_srv_t *s, modrb_refusal_t why);
void modrb_refusals_flush(modrb_srv_t *s, modrb_refusal_t why,
                          const char *when);
void modrb_refusals_flush_all(modrb_srv_t *s);
void modrb_vm_drain(modrb_vm_t *vm, int status);
/* what ("METHOD /uri", already escaped for the error log) is copied into the
 * record; the caller sets host, if there is one. */
modrb_req_t *modrb_req_create(apr_pool_t *pool, modrb_srv_t *s,
                              const char *what);
void modrb_req_release(modrb_req_t *req);

/* req_queue.c: request bodies (plain C; any thread) */
modrb_input_t *modrb_input_create(void);
void modrb_input_retain(modrb_input_t *in);
void modrb_input_release(modrb_input_t *in);
apr_status_t modrb_input_read(modrb_input_t *in, apr_off_t pos, char *dst,
                              apr_size_t n, apr_size_t *got);

/* req_queue.c: writing a request body (plain C; the one thread that fills
 * in, before the request is queued). dir is the spool directory, NULL if
 * none is usable; the caller logs a failure. */
typedef enum {
    MODRB_SPOOL_OK = 0,
    MODRB_SPOOL_NONE,  /* the body outgrew limit and dir is NULL */
    MODRB_SPOOL_FAILED /* creating or writing the spool file failed; see rv */
} modrb_spool_rc_t;

apr_status_t modrb_spool_create(apr_pool_t *p, const char *dir, apr_file_t **f);
modrb_spool_rc_t modrb_input_spool(modrb_input_t *in, const char *dir,
                                   apr_status_t *rv);
modrb_spool_rc_t modrb_input_append(modrb_input_t *in, apr_off_t limit,
                                    const char *dir, const char *data,
                                    apr_size_t n, apr_status_t *rv);

/* req_queue.c: the chunk channel (plain C; any thread, req->mutex inside) */
typedef enum {
    MODRB_PUT_OK = 0,
    MODRB_PUT_GONE /* the client went away; the chunk was not queued */
} modrb_put_t;

modrb_chunk_t *modrb_chunk_new(const char *data, apr_size_t len);
modrb_put_t modrb_chan_put(modrb_req_t *req, modrb_chunk_t *c);
int modrb_chan_has_room(modrb_req_t *req, apr_size_t len);
void *modrb_chan_wait_room(void *data);
void modrb_chan_unblock(void *data);
void modrb_chan_commit(modrb_req_t *req, int status, int eof);
void modrb_chan_end(modrb_req_t *req);
void modrb_chan_flush(modrb_req_t *req);
void modrb_chan_free(modrb_chunk_t *c);

/* Why a file response (step 5c) can't be sent. */
typedef enum {
    MODRB_FILE_OK = 0,
    MODRB_FILE_RELATIVE,    /* not an absolute path */
    MODRB_FILE_NOT_FOUND,   /* no such file (or a path component is missing) */
    MODRB_FILE_NOT_REGULAR, /* a directory, device, pipe... */
    MODRB_FILE_OUTSIDE,     /* its name or final path is under no root */
    MODRB_FILE_ERROR        /* anything else; see rv */
} modrb_file_rc_t;

/* req_queue.c: the reason, for log lines (plain C) */
const char *modrb_file_rc_text(modrb_file_rc_t rc);

/* Where a file response's path came from, for the host that serves it
 * (per-vhost apps F4b): X-Sendfile or the app's own to_path. The app process
 * never opens the file; this only tells its host which it is. */
typedef enum {
    MODRB_FILE_ORIGIN_SENDFILE = 0,
    MODRB_FILE_ORIGIN_TO_PATH = 1
} modrb_file_origin_t;

/* rb_vm.c: the Ruby VM thread, as the host calls it */
void modrb_vm_start(apr_pool_t *p, modrb_srv_t *s, const char *app_path,
                    int app_kind, int threads, int app_abort);
void modrb_log_versions(modrb_srv_t *s);

/*
 * What the core asks of its host. The module's are in req_view.c (the
 * request: the response head the worker writes before the commit, while it
 * owns the host's request, and the per-request log lines), host_httpd.c,
 * app_abort.c and mod_rb.c. All plain C.
 */
const char *modrb_head_name(modrb_req_t *req, const char *name, apr_size_t len);
void modrb_head_add(modrb_req_t *req, const char *name, const char *val,
                    apr_size_t len);
const char *modrb_head_take(modrb_req_t *req, const char *name);
int modrb_head_has(modrb_req_t *req, const char *name);
const char *modrb_req_strdup(modrb_req_t *req, const char *s, apr_size_t len);
modrb_file_rc_t modrb_req_file_open(modrb_req_t *req, int origin,
                                    const char *path, apr_file_t **fp,
                                    apr_off_t *len, apr_status_t *rv);

/* A log line about the request, from the worker before the commit; the
 * caller passes MODRB_LOG_MARK. */
void modrb_req_log(const char *file, int line, modrb_req_t *req, int level,
                   apr_status_t rv, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));
const char *modrb_req_escape(modrb_req_t *req, const char *s);

/* A server-level log line (finding 2b); the caller passes MODRB_LOG_MARK. */
void modrb_log_error(const char *file, int line, int level, apr_status_t rv,
                     modrb_srv_t *s, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));
/* The host's most threads per process, or 0 if it can't say (the queue's
 * depth). */
int modrb_host_max_threads(void);
#ifdef WIN32
/* A Ctrl+C, close or shutdown event on the console: stop the server. */
void modrb_host_stop_server(void);
#endif

/* The app abort counter and the process's restart (finding 33). */
int modrb_abort_failed(void);
int modrb_abort_record(modrb_srv_t *s, int *n);
/* As soon as the VM is told to stop for a restart: before its requests end and
 * the app's at_exit code runs, either of which may never be over. On the VM
 * thread, with the GVL: it must not wait. */
void modrb_abort_begun(modrb_srv_t *s);
/* Once the VM has stopped. */
void modrb_abort_recycle(modrb_srv_t *s, apr_pool_t *pchild);
/* As the process ends: the VM hasn't stopped within MODRB_VM_STOP_SEC. If this
 * returns, the VM is waited for without a limit. */
void modrb_vm_stuck(modrb_srv_t *s);
/* Finding 18, Windows (a no-op elsewhere): on the VM thread before
 * ruby_init and on each worker. */
void modrb_crash_guard_thread(void);
/* Finding 51: takes the handle APR caches for the calling worker thread, so
 * it is closed when the thread ends (Windows; no-op on Unix). Called once at
 * the start of each worker thread. */
void modrb_worker_thread_mark(void);
#ifdef _WIN32
/* rb_vm.c: an address in the Ruby DLL, to find where it was loaded from. It
 * calls nothing of Ruby. */
const void *modrb_ruby_dll_address(void);
#endif

#endif
