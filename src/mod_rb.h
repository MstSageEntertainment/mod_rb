/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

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

#include "version.h"
#include "modrb_build.h" /* MODRB_REVISION, written at build time */

extern module AP_MODULE_DECLARE_DATA rb_module;

#define MODRB_THREADS_DEFAULT 4
#define MODRB_THREADS_MAX 256
#define MODRB_QUEUE_FALLBACK 256
#define MODRB_TIMEOUT_DEFAULT 30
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
/* worker/event: how long a child ending for the app's restart waits for
 * its other connections before it cuts them. */
#define MODRB_RECYCLE_WAIT_SEC 30

enum { MODRB_APP_ABORT_RESTART = 0, MODRB_APP_ABORT_IGNORE };

/* Finding 29: RubyStdout / RubyStderr. errorlog (the default) captures the
 * stream into httpd's error log; inherit leaves the child's fd as it is. */
enum { MODRB_OUTPUT_ERRORLOG = 0, MODRB_OUTPUT_INHERIT };

/* vm->ending */
enum { MODRB_ENDING_NONE = 0, MODRB_ENDING_RESTART, MODRB_ENDING_FAILED };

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
    apr_array_header_t *env;  /* of modrb_env_t, in config order */
    const char *app_dir;      /* RubyAppDir, absolute; NULL: leave it alone */
    const char *app_dir_file; /* where RubyAppDir was set, for errors */
    int app_dir_line;
    const char *temp_dir; /* RubyTempDir, absolute; NULL: APR's temp dir */
    int app_abort;        /* RubyAppAbort: MODRB_APP_ABORT_* */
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
} modrb_dir_cfg_t;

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
    /* When the supervisor's current wait ends (0: no time limit), under
     * sup_mutex: a worker whose request deadline is earlier kicks it. */
    apr_time_t sup_wake_at;
    /* Finding 33: RubyAppAbort, and MODRB_ENDING_* once the app has ended
     * the VM (stopping is set with it). */
    int app_abort;
    volatile apr_uint32_t ending;
} modrb_vm_t;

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

/*
 * The rendezvous record for one request. It lives in its own pool, not
 * r->pool, because a handler may give up and return while its entry is
 * still queued. refs (handler + queue) is atomic, not under mutex; the last
 * release destroys own. claimed and abandoned are set under mutex: a worker
 * claims only if not abandoned, a handler abandons only if not claimed.
 * The request body is input, with references of its own.
 *
 * Who touches r: a worker that has claimed the request, until it commits
 * (status and headers are final, committed set under mutex); from then on
 * only the handler, which sends the body. After the commit the worker
 * touches only this record (own pool, the chunk channel, s and what), so the
 * handler may return while the worker is still running the app or close.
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
    int done; /* the worker is finished; without a commit, a failure (status,
                 or 0 for 500) */
    request_rec *r;
    server_rec *s;        /* r->server, usable after the commit */
    const char *what;     /* "METHOD /uri" in own, for logs after the commit */
    modrb_input_t *input; /* the request body; released with the record */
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

/* req_queue.c: request records and the queue (Apache side) */
void modrb_vm_set(modrb_vm_t *vm);
apr_status_t modrb_vm_submit(modrb_req_t *req, modrb_refusal_t *why);
modrb_refusal_t modrb_vm_refusal(void);
modrb_refusal_t modrb_vm_unavailable(void);
void modrb_refusal_note(server_rec *s, modrb_refusal_t why);
void modrb_refusals_flush(server_rec *s, modrb_refusal_t why, const char *when);
void modrb_refusals_flush_all(server_rec *s);
void modrb_vm_drain(modrb_vm_t *vm, int status);
modrb_req_t *modrb_req_create(request_rec *r);
void modrb_req_release(modrb_req_t *req);

/* req_queue.c: request bodies (plain C; any thread) */
modrb_input_t *modrb_input_create(void);
void modrb_input_retain(modrb_input_t *in);
void modrb_input_release(modrb_input_t *in);
apr_status_t modrb_input_read(modrb_input_t *in, apr_off_t pos, char *dst,
                              apr_size_t n, apr_size_t *got);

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

/* mod_rb.c: a file response under RubySendfileRoot (step 5c; plain C, no
 * Ruby, so the worker calls it without the GVL; it uses r->pool, which the
 * worker owns until the commit) */
typedef enum {
    MODRB_FILE_OK = 0,
    MODRB_FILE_RELATIVE,    /* not an absolute path */
    MODRB_FILE_NOT_FOUND,   /* no such file (or a path component is missing) */
    MODRB_FILE_NOT_REGULAR, /* a directory, device, pipe... */
    MODRB_FILE_OUTSIDE,     /* its name or final path is under no root */
    MODRB_FILE_ERROR        /* anything else; see rv */
} modrb_file_rc_t;

modrb_file_rc_t modrb_file_open(request_rec *r, const apr_array_header_t *roots,
                                const char *path, apr_file_t **fp,
                                apr_off_t *len, apr_status_t *rv);
const char *modrb_file_rc_text(modrb_file_rc_t rc);

/* app_abort.c: the app abort counter and the child's restart (finding 33;
 * plain C, no Ruby) */
int modrb_abort_post_config(apr_pool_t *pconf, apr_pool_t *ptemp,
                            server_rec *s);
int modrb_abort_child_init(apr_pool_t *pchild, server_rec *s);
int modrb_abort_failed(void);
int modrb_abort_record(server_rec *s, int *n);
void modrb_abort_recycle(server_rec *s, apr_pool_t *pchild);
#ifndef _WIN32
void modrb_abort_child_status(server_rec *s, pid_t pid, ap_generation_t gen,
                              int slot, mpm_child_status state);
#endif
/* Finding 18, mpm_winnt (no-ops elsewhere): a crash ends the child with
 * APEXIT_CHILDSICK, not the CRT's 3, so httpd starts a new one. _process
 * (SIGABRT) once in child_init; _thread (SEGV, ILL, FPE) on the VM thread
 * before ruby_init and on each worker. */
void modrb_crash_guard_process(void);
void modrb_crash_guard_thread(void);

/* mod_rb.c (finding 51): takes the handle APR caches for the calling worker
 * thread, so it is closed when the thread ends (Windows; no-op on Unix).
 * Plain C, called once at the start of each worker thread. */
void modrb_worker_thread_mark(void);

/* output.c: the app's stdout and stderr into the error log (finding 29;
 * plain C, no Ruby). child_init calls it before the VM thread exists; the
 * drain runs in a pchild cleanup, and before worker/event's exit(0). */
void modrb_output_child_init(apr_pool_t *pchild, server_rec *s,
                             const modrb_srv_cfg_t *cfg);
void modrb_output_drain(void);

/* rb_vm.c: the Ruby VM thread, as the Apache side calls it */
void modrb_vm_start(apr_pool_t *p, server_rec *s, const char *app_path,
                    int app_kind, int threads, int app_abort);
void modrb_log_versions(server_rec *s);

#endif
