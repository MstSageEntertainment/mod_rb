/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the app process's own header (per-vhost apps, finding 4b). One
 * Ruby process per vhost app: its connection threads feed the request queue
 * and chunk channel in req_queue.c unchanged, speaking the wire protocol over
 * AF_UNIX. The core (rb_vm.c, rb_rack.c, req_queue.c) includes no header of
 * this file; modrb_host links them as they are, and host_*.c is plain C with
 * no Ruby headers. No httpd.
 */

#ifndef MODRB_HOST_H
#define MODRB_HOST_H

#include "log_entry.h"
#include "modrb_core.h"
#include "wire.h"
#include "wire_sock.h"

#include "apr_tables.h" /* the response-header store (host_view.c) */

/* The exit code an app abort answers with. */
#define MODRB_HOST_EXIT_ABORT 42
/* The exit code when a stop took too long (host_main.c, the watchdog). */
#define MODRB_HOST_EXIT_STUCK 43

/* What a connection's two frame buffers start at. Each grows to the size of a
 * frame that needs more, up to MODRB_WIRE_FRAME. */
#define MODRB_HOST_BUF_START (16 * 1024)

/* A LOG frame's buffer: the header plus the longest line the core logs. */
#define MODRB_HOST_LOG_FRAME (MODRB_WIRE_HEADER + MODRB_LOG_LINE_MAX + 64)
/* The LOG queue's depth per request; lines past it are counted, not kept. */
#define MODRB_HOST_LOG_QUEUE 16

/*
 * The stop flag: one per process, set from five places (stdin EOF, INT/TERM
 * via the sigwait thread, the Windows console handler, an app abort, a listener
 * that failed), each also setting the exit code. The accept loop polls the
 * listening socket on a 1 s tick and checks it, since a flag cannot wake a
 * blocked accept().
 */
extern volatile apr_uint32_t modrb_host_stop;
/* The exit code STOPPED reports and main returns; MODRB_HOST_EXIT_ABORT wins
 * over a plain stop (set by modrb_host_stop_request). */
extern int modrb_host_exit_code;

/* --max-conns and the worker count, set from argv before the VM starts. */
extern int modrb_host_max_conns;
extern int modrb_host_threads;

/* The HELLO token (32 bytes), from the startup input (host_input.c),
 * compared against the frame's in constant time (modrb_wire_token_eq). */
extern unsigned char modrb_host_token[MODRB_WIRE_TOKEN];

/* The spool directory, from argv (host_main), NULL when none is usable. A
 * request body is kept in memory up to the REQUEST's input_memory, else
 * appended to the spool (the app process spools in its own directory, httpd's
 * cannot be handed over). */
extern const char *modrb_host_spool_dir;

/* --log-level: modrb_log_error prints a line only at or below this level
 * (MODRB_LOG_*), default MODRB_LOG_NOTICE, as the module's default is; with
 * --control also every notice. */
extern int modrb_host_log_level;

/* host_proc.c: --control N, the control channel (watch.h). With it this
 * process's own lines go there and stdout and stderr are the app's; without it,
 * as the tests start it, the channel is what was stdout, and the lines and the
 * app's stdout go to stderr. */
extern int modrb_host_control; /* was it given? */
extern int modrb_host_ctrl_fd; /* -1: none */

/* host_proc.c: write a whole line to the control channel. */
void modrb_host_ctrl_write(const char *p, size_t n);

/* host_proc.c: a line of this process's own, before or without a request;
 * level is a MODRB_LOG_*. */
void modrb_host_say(int level, const char *fmt, ...);

/* host_proc.c: a level's name ("notice", "debug", ...) to its MODRB_LOG_*
 * value, or -1. */
int host_log_level_parse(const char *s);

/* On Linux the byte written to the control channel once the startup input may
 * be sent; READY comes after it. */
#define MODRB_HOST_ASK ">"

/* The listener's data from the startup input, for host_sock_adopt: on Windows
 * what WSADuplicateSocketW gave, on POSIX nothing (the listener is fd 3). */
typedef struct {
    unsigned char p[1024];
    size_t n;
} host_listener_t;

/* host_input.c: read the token, the listener's data and RubyPassEnv's variables
 * from fd, and set the variables. Returns NULL, or the reason for the log,
 * which holds no name and no value. Call it before any thread exists: it
 * changes the environment. */
const char *host_input_read(int fd, host_listener_t *listener);

/* host_input.c: read up to n bytes from fd. Returns the count, 0 at EOF, or -1
 * on an error. EINTR is retried on POSIX; a Windows pipe read blocks until data
 * or EOF. */
long host_fd_read(int fd, void *buf, size_t n);

/* Set the stop flag and the exit code an abort answers with. */
void modrb_host_stop_request(int code);

/* host_proc.c: one-time setup before any thread exists (the FLS index that
 * closes finding 51's thread handle at thread exit on Windows). */
void host_proc_init(void);

/*
 * The struct behind req->host (modrb_req_t.host): one per request, created by
 * the connection thread before submit. The LOG queue and the FILE_OPEN
 * round trip live here, not in modrb_req_t (no core change). After the commit
 * the worker touches neither this nor req->pool.
 */
typedef struct {
    struct host_conn *conn; /* the thread serving this request */
    const char *spool_dir;  /* RubyInputMemory's spool directory, or NULL */

    /* The response headers, exactly as the app gave them (the host does
     * not drop or rewrite one; httpd filters). Written by the worker
     * before the commit, read by the connection thread to send HEAD. NULL
     * until the first modrb_head_add. */
    apr_table_t *headers;

    /* LOG frames the worker queued with modrb_req_log, under req->mutex. The
     * connection thread drains them when it next writes; modrb_req_log also
     * signals req->cond so lines go out during a long request. log_dropped
     * counts lines past the cap (reported at the end, never silent). */
    unsigned char logq[MODRB_HOST_LOG_QUEUE][MODRB_HOST_LOG_FRAME];
    size_t logq_len[MODRB_HOST_LOG_QUEUE];
    int logq_next;            /* frames queued, 0 when empty */
    apr_uint32_t log_dropped; /* lines dropped past the cap */

    /* The FILE_OPEN round trip: the worker posts path and origin under
     * req->mutex, signals req->cond, then waits on file_cond. The connection
     * thread always answers (file_rc, file_len, file_status, file_done), with
     * an error if the socket died. file_lock guards the answer; it is the
     * wait's own lock, never held with req->mutex or vm->sup_mutex. */
    apr_thread_mutex_t *file_lock;
    apr_thread_cond_t *file_cond;
    int file_requested;    /* the worker wants a file */
    int file_origin;       /* MODRB_FILE_ORIGIN_* */
    const char *file_path; /* in the request's pool */
    modrb_file_rc_t file_rc;
    apr_off_t file_len;
    apr_status_t file_status; /* FILE_RC's apr_status, for the worker's *rv */
    int file_done;            /* the answer is in file_rc/file_len */
} host_req_t;

/*
 * One connection: its thread, pool and socket. One request per connection;
 * after END or FAIL the thread closes. This thread is the only one that
 * writes frames to its socket.
 */
typedef struct host_conn {
    apr_thread_t *thread;
    apr_pool_t *pool; /* this connection's pool, given to its request */
    host_sock_t sock; /* the connected socket */
    modrb_req_t *req; /* the request being served, NULL when none */
} host_conn_t;

/* host_conn.c: serve one connection (one request), then close. */
void *host_conn_main(void *data);

#endif /* MODRB_HOST_H */
