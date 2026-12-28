/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - finding 33: the app's abort counter and the child's restart.
 * Apache side: no Ruby headers (mod_rb.h only).
 *
 * An app that ends the Ruby VM (an abort_on_exception thread, a thread's
 * SystemExit, fatal, Thread.main.raise) gets a new child, as Puma would end
 * its process. Past MODRB_ABORT_MAX aborts in MODRB_ABORT_WINDOW_SEC the app
 * is failed: 503 until httpd is restarted. The count must survive mod_rb's
 * own restarts and reset on an admin's restart, stop or start:
 *
 * - Unix: an anonymous shared memory segment (apr_shm_create with a NULL
 *   name: mmap MAP_SHARED|MAP_ANON here, APR_USE_SHMEM_MMAP_ANON; apr_shm.h
 *   "Passing a NULL 'file' parameter ... anonymous shared memory segments")
 *   created once in the parent and kept across restarts through
 *   ap_retained_data, which holds only the apr_shm_t pointer (config.c
 *   2519-2533, ap_pglobal). Children inherit the mapping. Every post_config
 *   in the parent (every admin restart; a stop and start is a new process)
 *   zeroes it and records the generation, which an admin restart advances
 *   before the next config cycle (event.c:3427, prefork.c:1172). mod_rb's
 *   own child exits run nothing in the parent, so they keep the count.
 *   Nothing on disk, so no other local account can change it.
 * - mpm_winnt: the child is a new process, not a fork, and mod_rb's restart
 *   (ap_signal_parent) advances the generation like an admin's
 *   (mpm_winnt.c:874), so the count is a file in <DefaultRuntimeDir>/mod_rb
 *   (explicit protected DACL: this account and Administrators; finding 41:
 *   refused if it is a junction or link, or another account owns it; the
 *   lock is waited for 10 s at most), keyed by
 *   the parent's pid, its creation time and the generation, plus a marker
 *   that tells the next generation the restart was mod_rb's. Updates take
 *   a lock file and replace the data file by rename.
 *
 * Finding 18 (mpm_winnt): a crash (an access violation, abort(), a fatal
 * signal) counts the same way. The crash guard makes such a child exit
 * with APEXIT_CHILDSICK, so mpm_winnt starts a new child instead of
 * stopping; each child writes its pid into the record and marks it clean
 * in a pchild cleanup, and the next generation counts a previous child
 * that is gone without that mark. The precedent is IIS's Rapid-Fail
 * Protection: restart the worker, stop the app after N crashes in a
 * window. exit!(3) (or any exit 2, 3, 15) still stops the server: mpm_winnt
 * decides that before any child of mod_rb's runs.
 */

#include "mod_rb.h"
#include "http_main.h" /* ap_pglobal */
#include "http_connection.h"
#include "mpm_common.h" /* AP_SIG_GRACEFUL, ap_run_child_stopping */
#include "scoreboard.h"
#include "apr_file_io.h"
#include "apr_shm.h"

#include <stddef.h> /* offsetof */
#include <stdlib.h> /* getenv, strtoul, exit */
#include <string.h> /* memset, memmove, strcmp */

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h> /* GetSecurityInfo, SetSecurityInfo */
#include <sddl.h>   /* ConvertSidToStringSidA */
#include <signal.h> /* signal: the crash guard */
#else
#include <pthread.h> /* pthread_sigmask */
#include <signal.h>  /* kill */
#include <unistd.h>  /* getpid */
#endif

APLOG_USE_MODULE(rb);

/* The new child for the app's restart is asked for once: by the VM thread when
 * the VM has stopped, or by the thread of modrb_abort_begun when it hasn't in
 * time (finding 56). */
static volatile apr_uint32_t modrb_recycled = 0;
static apr_pool_t *modrb_pchild = NULL;

static void modrb_recycle(server_rec *s, apr_pool_t *pchild, int stuck);

/* Is httpd stopping or restarting; in a child: is the MPM ending it? */
static int modrb_httpd_stopping(void) {
    int state = 0;

    return ap_mpm_query(AP_MPMQ_MPM_STATE, &state) == APR_SUCCESS &&
           state == AP_MPMQ_STOPPING;
}

#ifndef _WIN32
/* ------------------------------------------------------------------ Unix */

/* Item 9: one entry per live child of this generation, for crash counting.
 * The child_status hook gets no exit status (ap_mpm.h:234-235), so a child
 * marks itself clean in a pchild cleanup, which every normal child exit runs
 * (clean_child_exit, event.c:775, prefork.c:231) and a crash doesn't. */
typedef struct {
    volatile apr_uint32_t pid;   /* 0 = free */
    volatile apr_uint32_t clean; /* the child ran its pchild cleanup */
} modrb_child_ent_t;

/* Every child can write this segment, so the parent reads nothing from it
 * that steers its own memory accesses: the table's size is the parent's own
 * (modrb_nent, finding 46), and pids from it are only compared. */
typedef struct {
    volatile apr_uint32_t gen;    /* set by the parent's post_config */
    volatile apr_uint32_t failed; /* the app aborted too often */
    volatile apr_uint32_t seq;    /* next slot in at[] */
    volatile apr_uint32_t at[MODRB_ABORT_MAX + 1]; /* seconds; 0 = unused */
    modrb_child_ent_t ent[1]; /* really modrb_nent of them */
} modrb_abort_shm_t;

#define MODRB_ABORT_RETAINED "mod_rb_aborts"

typedef struct {
    apr_shm_t *shm;    /* created once, in ap_pglobal */
    apr_uint32_t nent; /* its table size, fixed at creation */
} modrb_abort_retained_t;

/* Set in the parent's post_config; every child inherits the pointer and the
 * mapping across fork. */
static modrb_abort_shm_t *modrb_aborts = NULL;
/* The table's size, from the parent's retained data (private memory, never
 * the segment): every loop over ent[] is bounded by it (finding 46). */
static apr_uint32_t modrb_nent = 0;
static apr_uint32_t modrb_my_gen; /* this child's generation */
static int modrb_have_app = 0;    /* the parent counts crashes only then */

static apr_uint32_t modrb_generation(void) {
    int gen = 0;

    ap_mpm_query(AP_MPMQ_GENERATION, &gen);

    return (apr_uint32_t)gen;
}

int modrb_abort_post_config(apr_pool_t *pconf, apr_pool_t *ptemp,
                            server_rec *s) {
    modrb_abort_retained_t *ret = ap_retained_data_get(MODRB_ABORT_RETAINED);

    if (ret == NULL) {
        ret = ap_retained_data_create(MODRB_ABORT_RETAINED, sizeof(*ret));
    }

    /* Once per parent: post_config's config-check pass and every restart
     * find the same segment. Two entries per possible child (ServerLimit;
     * httpd needs a full restart to raise it, so the size can stay). */
    if (ret->shm == NULL) {
        int limit = 0;
        apr_status_t rv;

        ap_mpm_query(AP_MPMQ_HARD_LIMIT_DAEMONS, &limit);
        ret->nent = 2 * (apr_uint32_t)(limit > 0 ? limit : 1);
        rv = apr_shm_create(&ret->shm,
                            offsetof(modrb_abort_shm_t, ent) +
                                ret->nent * sizeof(modrb_child_ent_t),
                            NULL, ap_pglobal);

        if (rv != APR_SUCCESS) {
            ret->shm = NULL;
            ap_log_error(APLOG_MARK, APLOG_CRIT, rv, s,
                         "mod_rb: could not create the app abort counter "
                         "(anonymous shared memory)");
            return HTTP_INTERNAL_SERVER_ERROR;
        }
    }

    modrb_aborts = apr_shm_baseaddr_get(ret->shm);
    modrb_nent = ret->nent;

    /* A new config cycle in this parent: an admin's restart (or the start).
     * The count starts again, and the old generation's children leave the
     * table: their exits aren't judged. */
    memset((void *)modrb_aborts, 0,
           offsetof(modrb_abort_shm_t, ent) +
               modrb_nent * sizeof(modrb_child_ent_t));
    apr_atomic_set32(&modrb_aborts->gen, modrb_generation());

    {
        modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        modrb_have_app = cfg->app_path != NULL;
    }

    return OK;
}

static int modrb_abort_mine(void) {
    return modrb_aborts != NULL &&
           apr_atomic_read32(&modrb_aborts->gen) == modrb_my_gen;
}

/* The entry of a pid, or NULL. */
static modrb_child_ent_t *modrb_ent_find(apr_uint32_t pid) {
    apr_uint32_t i;

    for (i = 0; modrb_aborts != NULL && i < modrb_nent; i++) {
        if (apr_atomic_read32(&modrb_aborts->ent[i].pid) == pid) {
            return &modrb_aborts->ent[i];
        }
    }

    return NULL;
}

/* Parent only (child_status STARTED, right after fork: event.c:750,
 * prefork.c:214, worker.c:409): the entry of a pid, in a free one. Only the
 * parent claims, so a pid never gets two entries; the CAS keeps a claim
 * from taking an entry a concurrent free hasn't finished with. */
static modrb_child_ent_t *modrb_ent_claim(apr_uint32_t pid) {
    modrb_child_ent_t *e = modrb_ent_find(pid);
    apr_uint32_t i;

    for (i = 0; e == NULL && i < modrb_nent; i++) {
        if (apr_atomic_cas32(&modrb_aborts->ent[i].pid, pid, 0) == 0) {
            apr_atomic_set32(&modrb_aborts->ent[i].clean, 0);
            e = &modrb_aborts->ent[i];
        }
    }

    return e;
}

static apr_uint32_t modrb_ents_in_use(void) {
    apr_uint32_t i, n = 0;

    for (i = 0; i < modrb_nent; i++) {
        n += apr_atomic_read32(&modrb_aborts->ent[i].pid) != 0;
    }

    return n;
}

/* Mark this child clean. Only finds, never claims: an old generation's
 * child exiting after an admin restart zeroed the table must not leave an
 * entry behind. */
static void modrb_mark_clean(void) {
    modrb_child_ent_t *e = modrb_ent_find((apr_uint32_t)getpid());

    if (e != NULL) {
        apr_atomic_set32(&e->clean, 1);
    }
}

static apr_status_t modrb_abort_clean(void *data) {
    (void)data;
    modrb_mark_clean();

    return APR_SUCCESS;
}

int modrb_abort_child_init(apr_pool_t *pchild, server_rec *s) {
    modrb_pchild = pchild;
    modrb_my_gen = modrb_generation();

    /* The parent claims this child's entry right after fork; wait for it
     * (normally there already), so a quick clean exit isn't missed. The
     * cleanup is registered before the VM starts, so the clean mark comes
     * after the VM's stop. Only for the current generation with an app. */
    if (modrb_abort_mine() && modrb_have_app) {
        apr_time_t until = apr_time_now() + apr_time_from_sec(1);

        while (modrb_ent_find((apr_uint32_t)getpid()) == NULL &&
               apr_time_now() < until) {
            apr_sleep(apr_time_from_msec(1));
        }
        if (modrb_ent_find((apr_uint32_t)getpid()) == NULL) {
            ap_log_error(APLOG_MARK, APLOG_WARNING, 0, s,
                         "mod_rb: this child (pid %d) has no entry in the "
                         "child table (%u entries); its crash wouldn't be "
                         "counted",
                         (int)getpid(), modrb_nent);
        }
        apr_pool_cleanup_register(pchild, NULL, modrb_abort_clean,
                                  apr_pool_cleanup_null);
    }

    return modrb_abort_failed();
}

int modrb_abort_failed(void) {
    return modrb_abort_mine() && apr_atomic_read32(&modrb_aborts->failed) != 0;
}

/* Add one abort at now; returns how many are in the window and sets failed
 * past MODRB_ABORT_MAX. Used by a child for its own abort and by the parent
 * for a child that ended without a clean exit. */
static int modrb_abort_add(void) {
    apr_uint32_t now = (apr_uint32_t)apr_time_sec(apr_time_now());
    apr_uint32_t i;
    int count = 0;

    i = apr_atomic_inc32(&modrb_aborts->seq) % (MODRB_ABORT_MAX + 1);
    apr_atomic_set32(&modrb_aborts->at[i], now);

    for (i = 0; i < MODRB_ABORT_MAX + 1; i++) {
        apr_uint32_t at = apr_atomic_read32(&modrb_aborts->at[i]);

        if (at != 0 && now - at < MODRB_ABORT_WINDOW_SEC) {
            count++;
        }
    }

    if (count > MODRB_ABORT_MAX) {
        apr_atomic_set32(&modrb_aborts->failed, 1);
    }

    return count;
}

int modrb_abort_record(modrb_srv_t *srv, int *n) {
    server_rec *s = modrb_server(srv);
    *n = 0;

    /* An old generation's child, still draining after an admin restart,
     * doesn't count into the new generation. */
    if (!modrb_abort_mine()) {
        return 0;
    }

    *n = modrb_abort_add();

    return apr_atomic_read32(&modrb_aborts->failed) != 0;
}

/*
 * Item 9: the parent's view of each child (child_status hook, Unix MPMs;
 * mpm_winnt doesn't run it). A child of this generation that exits without
 * its clean mark crashed (a signal, abort(), exit!): counted like an app
 * abort, as Windows does since r58, and past MODRB_ABORT_MAX new children
 * don't load the app. Older generations aren't judged (their entries went
 * at the restart), and neither is one that ends while httpd stops or restarts:
 * httpd kills those that take too long.
 */
void modrb_abort_child_status(server_rec *s, pid_t pid, ap_generation_t gen,
                              int slot, mpm_child_status state) {
    modrb_child_ent_t *e;
    apr_uint32_t cur;

    (void)slot;

    if (modrb_aborts == NULL || !modrb_have_app || pid <= 0) {
        return;
    }

    cur = apr_atomic_read32(&modrb_aborts->gen);

    if (state == MPM_CHILD_STARTED) {
        if ((apr_uint32_t)gen == cur &&
            modrb_ent_claim((apr_uint32_t)pid) == NULL) {
            ap_log_error(APLOG_MARK, APLOG_WARNING, 0, s,
                         "mod_rb: no free entry in the child table (%u) for "
                         "child pid %d; its crash isn't counted",
                         modrb_nent, (int)pid);
        }
        return;
    }

    if (state != MPM_CHILD_EXITED) {
        return;
    }

    e = modrb_ent_find((apr_uint32_t)pid);

    if (e == NULL) {
        ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, s,
                     "mod_rb: child pid %d (generation %d) exited: no entry, "
                     "not judged; child table %u in use",
                     (int)pid, (int)gen, modrb_ents_in_use());
        return;
    }

    if ((apr_uint32_t)gen == cur && !apr_atomic_read32(&e->clean) &&
        !modrb_httpd_stopping()) {
        int n = modrb_abort_add();

        ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                     "mod_rb: child pid %d ended without a clean exit; "
                     "counted as an app abort (%d in the last %d s)%s",
                     (int)pid, n, MODRB_ABORT_WINDOW_SEC,
                     n > MODRB_ABORT_MAX
                         ? "; the app is failed: new children answer 503 "
                           "until httpd is restarted"
                         : "");
    }

    /* Free it: clean first, the pid last (claim tests the pid). */
    apr_atomic_set32(&e->clean, 0);
    apr_atomic_set32(&e->pid, 0);

    ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, s,
                 "mod_rb: child pid %d (generation %d) exited; child table "
                 "%u in use",
                 (int)pid, (int)gen, modrb_ents_in_use());
}

/*
 * This process's connections with clients that aren't idle ones, waiting for
 * the next request (finding 58). An async MPM writes a long answer without a
 * worker, so the worker slots don't show it, and event renews the counts in its
 * scoreboard only when a queue's timeout is over, up to Timeout late (event.c
 * 2039-2083). So they are counted here: each from pre_connection until its pool
 * goes, but not while the MPM has it suspended as kept alive. In doubt it is a
 * busy one: the child then waits for it, bounded, rather than cut it.
 */
static volatile apr_uint32_t modrb_conns_busy = 0;

typedef struct {
    int idle; /* taken off the count; one thread at a time has a connection */
} modrb_conn_t;

static apr_status_t modrb_conn_gone(void *data) {
    modrb_conn_t *mc = data;

    if (!mc->idle) {
        apr_atomic_dec32(&modrb_conns_busy);
    }

    return APR_SUCCESS;
}

static int modrb_conn_new(conn_rec *c, void *csd) {
    modrb_conn_t *mc;

    (void)csd;

    /* Not a client's: an HTTP/2 stream's (its master is counted), or a
     * proxy's to a backend, which stays open for later requests. */
    if (c->master != NULL || c->sbh == NULL) {
        return DECLINED;
    }
#if AP_MODULE_MAGIC_AT_LEAST(20120211, 116)
    if (c->outgoing) {
        return DECLINED;
    }
#endif
    if (ap_get_module_config(c->conn_config, &rb_module) != NULL) {
        return DECLINED; /* counted already */
    }

    mc = apr_pcalloc(c->pool, sizeof(*mc));
    ap_set_module_config(c->conn_config, &rb_module, mc);
    apr_atomic_inc32(&modrb_conns_busy);
    /* Runs however the connection ends, also if another module refuses it. */
    apr_pool_cleanup_register(c->pool, mc, modrb_conn_gone,
                              apr_pool_cleanup_null);

    return OK;
}

#if AP_MODULE_MAGIC_AT_LEAST(20120211, 33)
static void modrb_conn_suspend(conn_rec *c, request_rec *r) {
    modrb_conn_t *mc = ap_get_module_config(c->conn_config, &rb_module);

    (void)r;

    if (mc != NULL && !mc->idle && c->cs != NULL &&
        c->cs->state == CONN_STATE_CHECK_REQUEST_LINE_READABLE) {
        mc->idle = 1;
        apr_atomic_dec32(&modrb_conns_busy);
    }
}

static void modrb_conn_resume(conn_rec *c, request_rec *r) {
    modrb_conn_t *mc = ap_get_module_config(c->conn_config, &rb_module);

    (void)r;

    if (mc != NULL && mc->idle) {
        mc->idle = 0;
        apr_atomic_inc32(&modrb_conns_busy);
    }
}
#endif

void modrb_abort_hooks(void) {
    ap_hook_pre_connection(modrb_conn_new, NULL, NULL, APR_HOOK_FIRST);
#if AP_MODULE_MAGIC_AT_LEAST(20120211, 33)
    ap_hook_suspend_connection(modrb_conn_suspend, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_resume_connection(modrb_conn_resume, NULL, NULL, APR_HOOK_MIDDLE);
#endif
    ap_hook_child_status(modrb_abort_child_status, NULL, NULL, APR_HOOK_MIDDLE);
}

/* What this process still does for clients: an async MPM's connections, or else
 * its worker slots that aren't idle, dead or starting. */
static int modrb_child_busy(int slot, int threads) {
    int async = 0;
    int busy = 0;
    int i;

    if (ap_mpm_query(AP_MPMQ_IS_ASYNC, &async) == APR_SUCCESS && async) {
        return (int)apr_atomic_read32(&modrb_conns_busy);
    }
    if (slot < 0) {
        return 0;
    }

    for (i = 0; i < threads; i++) {
        worker_score *ws = ap_get_scoreboard_worker_from_indexes(slot, i);

        switch (ws->status) {
        case SERVER_DEAD:
        case SERVER_READY:
        case SERVER_STARTING:
        case SERVER_IDLE_KILL:
            break;
        default:
            busy++;
        }
    }

    return busy;
}

/*
 * worker, event (and any other threaded Unix MPM): no public way to end a
 * child gracefully (signal_threads is static, worker.c:311, event.c:625; a
 * self-SIGTERM only wakes the pod loop, event.c:2765-2790). So: wait until
 * this process's other connections are done, bounded, then do what
 * clean_child_exit does short of destroying pchild (the MPM's threads are
 * still alive and use it): child_stopping, then exit(0), which the parent
 * treats as a normal exit and refills (mpm_unix.c:386-410, event.c:3173-3200).
 * Never APEXIT_CHILDSICK. Lost: pchild cleanups of other modules (e.g.
 * BufferedLogs entries); per-app instances avoid all of this.
 */
static void modrb_recycle_threaded(server_rec *s, apr_pool_t *pchild,
                                   int stuck) {
    apr_proc_t me;
    int slot;
    int threads = 0;
    int busy = 0;
    apr_time_t until =
        apr_time_now() + apr_time_from_sec(MODRB_RECYCLE_WAIT_SEC);

    me.pid = getpid();
    slot = ap_find_child_by_pid(&me);
    ap_mpm_query(AP_MPMQ_HARD_LIMIT_THREADS, &threads);

    while ((busy = modrb_child_busy(slot, threads)) > 0 &&
           apr_time_now() < until) {
        apr_sleep(apr_time_from_msec(100));
    }

    if (busy > 0) {
        ap_log_error(APLOG_MARK, APLOG_WARNING, 0, s,
                     "mod_rb: ending this child (pid %d) for the app's "
                     "restart with %d other connection(s) still busy after "
                     "%d s; they are cut",
                     (int)me.pid, busy, MODRB_RECYCLE_WAIT_SEC);
    } else {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb: ending this child (pid %d) for the app's "
                     "restart; httpd starts a new one",
                     (int)me.pid);
    }

    ap_run_child_stopping(pchild, 1);
    /* exit(0) skips pchild's cleanups: log what the app wrote last (Ruby's
     * report of the exception that ended it, finding 29), and mark this
     * child clean (item 9): its abort is already counted. */
    modrb_output_drain();
    modrb_mark_clean();
    if (stuck) {
        _exit(0); /* exit's handlers would run beside Ruby */
    }
    exit(0);
}

static void modrb_recycle(server_rec *s, apr_pool_t *pchild, int stuck) {
    if (strcmp(ap_show_mpm(), "prefork") == 0) {
        /* prefork's own per-child graceful exit: its AP_SIG_GRACEFUL handler
         * (stop_listening, prefork.c:772, :365-372) ends the loop after the
         * current connection and the child exits through clean_child_exit(0).
         * kill, not raise: this thread blocks the signal; the main thread
         * takes it (mod_rb's trampoline runs prefork's handler there). */
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb: ending this child (pid %d) gracefully for the "
                     "app's restart; httpd starts a new one",
                     (int)getpid());
        kill(getpid(), AP_SIG_GRACEFUL);
        return;
    }

    modrb_recycle_threaded(s, pchild, stuck);
}

#else /* _WIN32 */
/* -------------------------------------------------------------- mpm_winnt */

#define MODRB_ABORT_MAGIC 0x4142524dU /* "MRBA" */
#define MODRB_ABORT_VERSION 2U        /* 2: the child fields (finding 18) */

typedef struct {
    apr_uint32_t magic;
    apr_uint32_t version;
    apr_uint64_t ppid;   /* the httpd parent */
    apr_uint64_t pctime; /* its creation time (FILETIME) */
    apr_int64_t gen;     /* the generation that wrote it */
    apr_int64_t marker;  /* -1, or the generation that asked for a restart */
    apr_uint32_t failed;
    apr_uint32_t n;
    apr_uint64_t cpid;   /* the child that took the record last */
    apr_uint64_t cctime; /* its creation time (FILETIME) */
    apr_uint32_t clean;  /* it ran its pchild cleanup: no crash */
    apr_uint32_t pad;
    apr_int64_t at[MODRB_ABORT_MAX + 1]; /* seconds */
    apr_uint32_t sum;                    /* FNV-1a of everything before it */
} modrb_abort_rec_t;

typedef struct {
    apr_uint64_t ppid;
    apr_uint64_t pctime;
    apr_int64_t gen;
} modrb_abort_key_t;

static const char *modrb_abort_data = NULL;  /* the data file */
static const char *modrb_abort_lockf = NULL; /* never replaced */
static modrb_abort_key_t modrb_key;
static int modrb_stale = 0; /* an older generation than the file's */
static volatile apr_uint32_t modrb_failed = 0;
static apr_uint64_t modrb_my_ctime; /* this child's creation time */

static apr_uint32_t modrb_fnv(const void *p, apr_size_t n, apr_uint32_t h) {
    const unsigned char *b = p;
    apr_size_t i;

    for (i = 0; i < n; i++) {
        h ^= b[i];
        h *= 16777619U;
    }

    return h;
}

static apr_uint32_t modrb_rec_sum(const modrb_abort_rec_t *r) {
    return modrb_fnv(r, offsetof(modrb_abort_rec_t, sum), 2166136261U);
}

/* The directory and its file names: one pair per instance (ServerRoot and
 * the config file), so instances sharing a runtime directory don't meet. */
static const char *modrb_abort_dir(apr_pool_t *p) {
    return ap_runtime_dir_relative(p, "mod_rb");
}

static void modrb_abort_paths(apr_pool_t *p, server_rec *s) {
    /* The main server's defining file is the config file. */
    const char *who = apr_pstrcat(
        p, ap_server_root, "|", s->defn_name != NULL ? s->defn_name : "", NULL);
    apr_uint32_t h = modrb_fnv(who, strlen(who), 2166136261U);
    const char *dir = modrb_abort_dir(p);

    modrb_abort_data = apr_psprintf(p, "%s/aborts-%08x", dir, h);
    modrb_abort_lockf = apr_psprintf(p, "%s/aborts-%08x.lock", dir, h);
}

/* Only this process's account and Administrators, full control, inherited
 * by the files inside, nothing inherited from above. Set through h, the
 * directory itself (never what a link points to). */
static DWORD modrb_abort_dir_acl(HANDLE h, PSID user, PSID admins,
                                 apr_pool_t *p) {
    DWORD aclsize = sizeof(ACL) +
                    2 * (sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD)) +
                    GetLengthSid(user) + GetLengthSid(admins);
    ACL *acl = apr_pcalloc(p, aclsize);

    if (!InitializeAcl(acl, aclsize, ACL_REVISION) ||
        !AddAccessAllowedAceEx(acl, ACL_REVISION,
                               OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE,
                               FILE_ALL_ACCESS, user) ||
        !AddAccessAllowedAceEx(acl, ACL_REVISION,
                               OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE,
                               FILE_ALL_ACCESS, admins)) {
        return GetLastError();
    }

    return SetSecurityInfo(h, SE_FILE_OBJECT,
                           DACL_SECURITY_INFORMATION |
                               PROTECTED_DACL_SECURITY_INFORMATION,
                           NULL, NULL, acl, NULL);
}

/*
 * Finding 41: the directory must be a real directory (not a junction or a
 * symbolic link, whose target would get the counter's files) owned by this
 * account or Administrators (an owner may always rewrite the access list,
 * so another account's directory could be changed back after ours is set).
 * One handle on the directory entry itself (FILE_FLAG_OPEN_REPARSE_POINT)
 * for the checks and the access list. Logs and returns non-zero on a
 * refusal.
 */
static int modrb_abort_dir_take(const char *dir, apr_pool_t *p, server_rec *s) {
    HANDLE tok = NULL;
    DWORD len = 0;
    TOKEN_USER *tu;
    BYTE admins[SECURITY_MAX_SID_SIZE];
    DWORD asz = sizeof(admins);
    BY_HANDLE_FILE_INFORMATION fi;
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    int wlen;
    wchar_t *wdir;
    HANDLE h;
    DWORD rc = ERROR_SUCCESS;
    const char *what = NULL;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        rc = GetLastError();
        goto failed;
    }
    GetTokenInformation(tok, TokenUser, NULL, 0, &len);
    tu = apr_palloc(p, len);
    if (!GetTokenInformation(tok, TokenUser, tu, len, &len)) {
        rc = GetLastError();
        CloseHandle(tok);
        goto failed;
    }
    CloseHandle(tok);
    if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, admins, &asz)) {
        rc = GetLastError();
        goto failed;
    }

    wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, NULL, 0);
    if (wlen == 0) {
        rc = ERROR_NO_UNICODE_TRANSLATION;
        goto failed;
    }
    wdir = apr_palloc(p, wlen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, dir, -1, wdir, wlen);

    h = CreateFileW(wdir, READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        rc = GetLastError();
        goto failed;
    }

    if (!GetFileInformationByHandle(h, &fi)) {
        rc = GetLastError();
    } else if (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        what = "is a junction or link";
    } else if (!(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        what = "is not a directory";
    } else if ((rc = GetSecurityInfo(h, SE_FILE_OBJECT,
                                     OWNER_SECURITY_INFORMATION, &owner, NULL,
                                     NULL, NULL, &sd)) != ERROR_SUCCESS) {
        /* rc is set */
    } else if (!EqualSid(owner, tu->User.Sid) && !EqualSid(owner, admins)) {
        char *sid = NULL;

        what = apr_pstrcat(
            p, "is owned by another account (",
            ConvertSidToStringSidA(owner, &sid) ? sid : "unknown", ")", NULL);
        if (sid != NULL) {
            LocalFree(sid);
        }
    } else {
        /* Set on every start: whatever the runtime directory would pass down
         * (Authenticated Users Modify, say) must not reach the counter. */
        rc = modrb_abort_dir_acl(h, tu->User.Sid, admins, p);
    }
    if (sd != NULL) {
        LocalFree(sd);
    }
    CloseHandle(h);

    if (what != NULL) {
        ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                     "mod_rb: %s %s; refusing it for the app abort counter "
                     "(one runtime directory per instance, not writable by "
                     "other accounts)",
                     dir, what);
        return 1;
    }
    if (rc == ERROR_SUCCESS) {
        return 0;
    }

failed:
    ap_log_error(APLOG_MARK, APLOG_CRIT, APR_FROM_OS_ERROR(rc), s,
                 "mod_rb: could not check or set the access list of %s (this "
                 "account and Administrators only) for the app abort "
                 "counter",
                 dir);
    return 1;
}

int modrb_abort_post_config(apr_pool_t *pconf, apr_pool_t *ptemp,
                            server_rec *s) {
    const char *dir = modrb_abort_dir(ptemp);
    apr_status_t rv = apr_dir_make(dir, APR_FPROT_OS_DEFAULT, ptemp);

    if (rv != APR_SUCCESS && !APR_STATUS_IS_EEXIST(rv)) {
        ap_log_error(APLOG_MARK, APLOG_CRIT, rv, s,
                     "mod_rb: could not create %s for the app abort counter",
                     dir);
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    if (modrb_abort_dir_take(dir, ptemp, s) != 0) {
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    return OK;
}

static void modrb_abort_key_now(modrb_abort_key_t *k) {
    const char *env = getenv("AP_PARENT_PID"); /* set for the child only */
    DWORD pid =
        env != NULL ? (DWORD)strtoul(env, NULL, 10) : GetCurrentProcessId();
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    int gen = 0;

    memset(k, 0, sizeof(*k));
    k->ppid = pid;

    if (h != NULL) {
        FILETIME c, e, kt, ut;

        if (GetProcessTimes(h, &c, &e, &kt, &ut)) {
            k->pctime =
                ((apr_uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
        }
        CloseHandle(h);
    }

    ap_mpm_query(AP_MPMQ_GENERATION, &gen);
    k->gen = gen;
}

static int modrb_key_same_parent(const modrb_abort_rec_t *r,
                                 const modrb_abort_key_t *k) {
    return r->ppid == k->ppid && r->pctime == k->pctime;
}

static void modrb_rec_fresh(modrb_abort_rec_t *r, const modrb_abort_key_t *k) {
    memset(r, 0, sizeof(*r));
    r->magic = MODRB_ABORT_MAGIC;
    r->version = MODRB_ABORT_VERSION;
    r->ppid = k->ppid;
    r->pctime = k->pctime;
    r->gen = k->gen;
    r->marker = -1;
}

/* Under the lock. 1: a valid record; 0: none (no file); -1: damaged; -2:
 * it could not be opened (*orv says why, if orv isn't NULL). */
static int modrb_rec_read(modrb_abort_rec_t *r, apr_pool_t *p,
                          apr_status_t *orv) {
    apr_file_t *f;
    apr_size_t got = 0;
    apr_status_t rv =
        apr_file_open(&f, modrb_abort_data, APR_FOPEN_READ | APR_FOPEN_BINARY,
                      APR_FPROT_OS_DEFAULT, p);

    if (orv != NULL) {
        *orv = rv;
    }
    if (rv != APR_SUCCESS) {
        return APR_STATUS_IS_ENOENT(rv) ? 0 : -2;
    }

    memset(r, 0, sizeof(*r));
    rv = apr_file_read_full(f, r, sizeof(*r), &got);
    apr_file_close(f);

    /* An older mod_rb's record: replaced without a warning. */
    if (got >= 2 * sizeof(apr_uint32_t) && r->magic == MODRB_ABORT_MAGIC &&
        r->version != MODRB_ABORT_VERSION) {
        return 0;
    }

    if (got != sizeof(*r) || r->magic != MODRB_ABORT_MAGIC ||
        r->version != MODRB_ABORT_VERSION || r->sum != modrb_rec_sum(r) ||
        r->n > MODRB_ABORT_MAX + 1) {
        return -1;
    }

    return 1;
}

/* Under the lock: write a temporary file, then rename it over the data
 * file (MoveFileEx with replace; nobody else holds it open). */
static apr_status_t modrb_rec_write(modrb_abort_rec_t *r, apr_pool_t *p) {
    const char *tmp =
        apr_psprintf(p, "%s.%lu.tmp", modrb_abort_data, GetCurrentProcessId());
    apr_file_t *f;
    apr_status_t rv;

    r->sum = modrb_rec_sum(r);

    rv = apr_file_open(&f, tmp,
                       APR_FOPEN_WRITE | APR_FOPEN_CREATE | APR_FOPEN_TRUNCATE |
                           APR_FOPEN_BINARY,
                       APR_FPROT_OS_DEFAULT, p);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    rv = apr_file_write_full(f, r, sizeof(*r), NULL);
    if (rv == APR_SUCCESS) {
        rv = apr_file_sync(f);
    }
    apr_file_close(f);

    if (rv == APR_SUCCESS) {
        rv = apr_file_rename(tmp, modrb_abort_data, p);
    }

    if (rv != APR_SUCCESS) {
        apr_file_remove(tmp, p);
    }

    return rv;
}

/* Finding 41: never wait forever (a lock held by another process would hang
 * child_init): LockFileEx with LOCKFILE_FAIL_IMMEDIATELY (APR's NONBLOCK),
 * retried every 50 ms up to MODRB_LOCK_WAIT_MS. The callers log a failure
 * and go on without the count. */
#define MODRB_LOCK_WAIT_MS 10000

static apr_status_t modrb_lock_wait(apr_file_t **lf, apr_pool_t *p, int ms) {
    apr_status_t rv =
        apr_file_open(lf, modrb_abort_lockf,
                      APR_FOPEN_READ | APR_FOPEN_WRITE | APR_FOPEN_CREATE,
                      APR_FPROT_OS_DEFAULT, p);
    int waited;

    if (rv != APR_SUCCESS) {
        return rv;
    }

    for (waited = 0;; waited += 50) {
        rv = apr_file_lock(*lf, APR_FLOCK_EXCLUSIVE | APR_FLOCK_NONBLOCK);
        if (rv == APR_SUCCESS || !APR_STATUS_IS_EAGAIN(rv) || waited >= ms) {
            break;
        }
        apr_sleep(apr_time_from_msec(50));
    }
    if (rv != APR_SUCCESS) {
        apr_file_close(*lf);
    }

    return rv;
}

static apr_status_t modrb_lock(apr_file_t **lf, apr_pool_t *p) {
    return modrb_lock_wait(lf, p, MODRB_LOCK_WAIT_MS);
}

static void modrb_unlock(apr_file_t *lf) {
    apr_file_unlock(lf);
    apr_file_close(lf);
}

static apr_uint64_t modrb_ft64(const FILETIME *f) {
    return ((apr_uint64_t)f->dwHighDateTime << 32) | f->dwLowDateTime;
}

/* Keep the aborts still in the window, add one at now, and set failed past
 * MODRB_ABORT_MAX. */
static void modrb_rec_add(modrb_abort_rec_t *r, apr_int64_t now) {
    apr_uint32_t i, kept = 0;

    for (i = 0; i < r->n; i++) {
        if (now - r->at[i] < MODRB_ABORT_WINDOW_SEC) {
            r->at[kept++] = r->at[i];
        }
    }
    if (kept == MODRB_ABORT_MAX + 1) { /* already failed; keep the newest */
        memmove(&r->at[0], &r->at[1], sizeof(r->at[0]) * MODRB_ABORT_MAX);
        kept--;
    }
    r->at[kept++] = now;
    r->n = kept;

    if (r->n > MODRB_ABORT_MAX) {
        r->failed = 1;
    }
}

/*
 * Finding 18: did the child that took the record last end without its
 * pchild cleanup (a crash: an access violation, abort(), a fatal signal)?
 * 1 if it's gone and wasn't clean. *code is its exit status; *known is 0
 * when that can't be read (the pid is gone or reused).
 */
static int modrb_prev_child_crashed(const modrb_abort_rec_t *r, DWORD *code,
                                    int *known) {
    HANDLE h;
    FILETIME c, e, kt, ut;
    int gone = 1;

    *code = 0;
    *known = 0;

    if (r->cpid == 0 || r->clean) {
        return 0;
    }

    h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)r->cpid);
    if (h == NULL) {
        return 1;
    }

    if (GetProcessTimes(h, &c, &e, &kt, &ut) && modrb_ft64(&c) == r->cctime) {
        if (!GetExitCodeProcess(h, code) || *code == STILL_ACTIVE) {
            gone = 0; /* still running: draining, not crashed */
        } else {
            *known = 1;
        }
    }
    CloseHandle(h);

    return gone;
}

/* A pchild cleanup, registered before the VM starts, so it runs after the
 * VM's stop: this child ended cleanly, if the record is still its own. */
static apr_status_t modrb_abort_clean(void *data) {
    server_rec *s = data;
    apr_pool_t *p;
    apr_file_t *lf;
    modrb_abort_rec_t r;
    apr_status_t rv;

    apr_pool_create_unmanaged_ex(&p, NULL, NULL);

    if (modrb_lock(&lf, p) == APR_SUCCESS) {
        if (modrb_rec_read(&r, p, NULL) > 0 &&
            r.cpid == GetCurrentProcessId() && r.cctime == modrb_my_ctime &&
            !r.clean) {
            r.clean = 1;
            rv = modrb_rec_write(&r, p);
            if (rv != APR_SUCCESS) {
                ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                             "mod_rb: could not write %s", modrb_abort_data);
            }
        }
        modrb_unlock(lf);
    }

    apr_pool_destroy(p);

    return APR_SUCCESS;
}

int modrb_abort_child_init(apr_pool_t *pchild, server_rec *s) {
    apr_pool_t *p;
    apr_file_t *lf;
    modrb_abort_rec_t r;
    apr_status_t rv;
    int got;
    DWORD code;
    int known;

    modrb_pchild = pchild;
    modrb_abort_paths(pchild, s);
    modrb_abort_key_now(&modrb_key);

    {
        FILETIME c, e, kt, ut;

        if (GetProcessTimes(GetCurrentProcess(), &c, &e, &kt, &ut)) {
            modrb_my_ctime = modrb_ft64(&c);
        }
    }

    apr_pool_create(&p, pchild);

    rv = modrb_lock(&lf, p);
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                     "mod_rb: could not lock %s; the app abort count starts "
                     "again in this child",
                     modrb_abort_lockf);
        apr_pool_destroy(p);
        return 0;
    }

    got = modrb_rec_read(&r, p, &rv);

    if (got <= 0) {
        if (got == -2) {
            ap_log_error(APLOG_MARK, APLOG_WARNING, rv, s,
                         "mod_rb: %s could not be read; the app abort count "
                         "starts again",
                         modrb_abort_data);
        } else if (got < 0) {
            ap_log_error(APLOG_MARK, APLOG_WARNING, 0, s,
                         "mod_rb: %s is damaged; the app abort count starts "
                         "again",
                         modrb_abort_data);
        }
        modrb_rec_fresh(&r, &modrb_key);
    } else if (modrb_key_same_parent(&r, &modrb_key) &&
               r.gen == modrb_key.gen) {
        /* The same generation: a child replaced without a restart. */
    } else if (modrb_key_same_parent(&r, &modrb_key) && r.marker >= 0 &&
               r.marker == modrb_key.gen - 1) {
        /* The restart mod_rb asked for: keep the count. */
        r.gen = modrb_key.gen;
        r.marker = -1;
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb: the app abort count (%u in the last %d s) "
                     "carries over mod_rb's own restart",
                     r.n, MODRB_ABORT_WINDOW_SEC);
    } else if (modrb_key_same_parent(&r, &modrb_key) &&
               r.gen == modrb_key.gen - 1 &&
               modrb_prev_child_crashed(&r, &code, &known)) {
        /* Finding 18: the last child crashed and mpm_winnt started this one
         * (any exit status but 2, 3 and 15). Counted like an app abort, as
         * IIS's Rapid-Fail Protection counts a worker process's crashes. */
        r.gen = modrb_key.gen;
        r.marker = -1;
        modrb_rec_add(&r, apr_time_sec(apr_time_now()));
        ap_log_error(
            APLOG_MARK, APLOG_ERR, 0, s,
            "mod_rb: the previous child (pid %lu) ended without a "
            "clean exit%s; counted as an app abort (%u in the last "
            "%d s)",
            (unsigned long)r.cpid,
            known ? apr_psprintf(p, " (status 0x%lx)", (unsigned long)code)
                  : "",
            r.n, MODRB_ABORT_WINDOW_SEC);
    } else if (!modrb_key_same_parent(&r, &modrb_key) ||
               modrb_key.gen > r.gen) {
        /* An admin's restart, stop or start. */
        modrb_rec_fresh(&r, &modrb_key);
    } else {
        /* Older than the file: draining after a restart. Don't write. */
        modrb_stale = 1;
        modrb_unlock(lf);
        apr_pool_destroy(p);
        return 0;
    }

    /* This child takes the record: unclean until its pchild cleanup. */
    r.cpid = GetCurrentProcessId();
    r.cctime = modrb_my_ctime;
    r.clean = 0;

    rv = modrb_rec_write(&r, p);
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s, "mod_rb: could not write %s",
                     modrb_abort_data);
    } else {
        apr_pool_cleanup_register(pchild, s, modrb_abort_clean,
                                  apr_pool_cleanup_null);
    }

    modrb_unlock(lf);
    apr_pool_destroy(p);

    apr_atomic_set32(&modrb_failed, r.failed != 0);

    return r.failed != 0;
}

int modrb_abort_failed(void) { return apr_atomic_read32(&modrb_failed) != 0; }

/* In httpd's parent, before the generation changes. Its child has written the
 * marker before it signals, so only its predecessor, still draining, can have
 * the lock; the parent waits for it half a second at most, and then takes the
 * restart for an administrator's. */
int modrb_abort_asked(server_rec *s) {
    modrb_abort_key_t key;
    modrb_abort_rec_t r;
    apr_file_t *lf;
    apr_pool_t *p;
    int asked = 0;

    apr_pool_create_unmanaged_ex(&p, NULL, NULL);
    modrb_abort_paths(p, s);
    modrb_abort_key_now(&key);
    if (modrb_lock_wait(&lf, p, 500) == APR_SUCCESS) {
        asked = modrb_rec_read(&r, p, NULL) > 0 &&
                modrb_key_same_parent(&r, &key) && r.gen == key.gen &&
                r.marker == key.gen;
        modrb_unlock(lf);
    }
    modrb_abort_data = NULL;
    modrb_abort_lockf = NULL;
    apr_pool_destroy(p);

    return asked;
}

int modrb_abort_record(modrb_srv_t *srv, int *n) {
    server_rec *s = modrb_server(srv);
    apr_int64_t now = apr_time_sec(apr_time_now());
    apr_pool_t *p;
    apr_file_t *lf;
    modrb_abort_rec_t r;
    apr_status_t rv;

    *n = 0;

    if (modrb_stale || modrb_abort_data == NULL) {
        return 0;
    }

    apr_pool_create_unmanaged_ex(&p, NULL, NULL);

    rv = modrb_lock(&lf, p);
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                     "mod_rb: could not lock %s; this abort is not counted",
                     modrb_abort_lockf);
        apr_pool_destroy(p);
        return 0;
    }

    if (modrb_rec_read(&r, p, NULL) <= 0) {
        modrb_rec_fresh(&r, &modrb_key);
    } else if (!modrb_key_same_parent(&r, &modrb_key) ||
               r.gen != modrb_key.gen) {
        /* A newer generation owns the file now. */
        modrb_stale = 1;
        modrb_unlock(lf);
        apr_pool_destroy(p);
        return 0;
    }

    modrb_rec_add(&r, now);

    if (!r.failed) {
        /* The next generation is this restart's: it keeps the count. */
        r.marker = modrb_key.gen;
    }

    rv = modrb_rec_write(&r, p);
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s, "mod_rb: could not write %s",
                     modrb_abort_data);
    }

    modrb_unlock(lf);
    apr_pool_destroy(p);

    *n = (int)r.n;
    apr_atomic_set32(&modrb_failed, r.failed != 0);

    return r.failed != 0;
}

static void modrb_recycle(server_rec *s, apr_pool_t *pchild, int stuck) {
    (void)pchild;
    (void)stuck;
    /* mpm_winnt's graceful restart: a new child, the old one drains. It
     * re-reads the config and recycles every module of this instance. */
    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                 "mod_rb: asking httpd for a new child for the app's restart");
    ap_signal_parent(MODRB_SIGNAL_PARENT_RESTART);
}

/* ------------------------------------------------------- crash guard (18) */

/* The CRT's own end for abort() and a fatal signal is exit status 3,
 * APEXIT_CHILDINIT, which mpm_winnt reads as "the child can't start" and
 * answers by stopping the whole server (mpm_winnt.c:849-876). A crash in
 * the app is the child's, not the server's: end with APEXIT_CHILDSICK
 * instead, so mpm_winnt starts a new child, and the next child counts the
 * crash (modrb_abort_child_init). _exit only: nothing else is safe here. */
static void __cdecl modrb_crash_exit(int sig) {
    (void)sig;
    _exit(APEXIT_CHILDSICK);
}

void modrb_crash_guard_process(void) {
    /* Process-wide in the UCRT. Before ruby_init, so Ruby keeps it and
     * calls it after its report (signal.c:1451-1455, error.c:1134). */
    signal(SIGABRT, modrb_crash_exit);
}

void modrb_crash_guard_thread(void) {
    /* Per thread in the UCRT (measured): the VM thread before ruby_init
     * (Ruby chains to it), and every worker, which Ruby leaves at the
     * default. */
    signal(SIGSEGV, modrb_crash_exit);
    signal(SIGILL, modrb_crash_exit);
    signal(SIGFPE, modrb_crash_exit);
}
#endif /* _WIN32 */

/* ------------------------------------------- a VM that doesn't stop (56) */

/* The VM thread, once the VM has stopped. */
void modrb_abort_recycle(modrb_srv_t *srv, apr_pool_t *pchild) {
    if (apr_atomic_cas32(&modrb_recycled, 1, 0) == 0) {
        modrb_recycle(modrb_server(srv), pchild, 0);
    }
}

static void *APR_THREAD_FUNC modrb_limit_main(apr_thread_t *th, void *data) {
    server_rec *s = data;
    apr_time_t until = apr_time_now() + apr_time_from_sec(MODRB_VM_STOP_SEC);
#ifndef _WIN32
    sigset_t all;

    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
#endif

    (void)th;

    while (apr_time_now() < until) {
        if (apr_atomic_read32(&modrb_recycled)) {
            return NULL;
        }
        apr_sleep(apr_time_from_msec(100));
    }

    /* If httpd is ending this child already, modrb_vm_stuck is its limit. */
    if (modrb_httpd_stopping() ||
        apr_atomic_cas32(&modrb_recycled, 1, 0) != 0) {
        return NULL;
    }

    ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                 "mod_rb: Ruby has not stopped %d s after the app ended it (an "
                 "at_exit or a request that doesn't end?); restarting the app "
                 "without waiting for it",
                 MODRB_VM_STOP_SEC);
    modrb_recycle(s, modrb_pchild, 1);

    return NULL;
}

void modrb_abort_begun(modrb_srv_t *srv) {
    server_rec *s = modrb_server(srv);
    apr_threadattr_t *attr;
    apr_thread_t *th;
    apr_pool_t *p;
    apr_status_t rv;

#ifndef _WIN32
    /* The abort is counted. However this child ends now, it isn't again. */
    modrb_mark_clean();
#endif

    /* Never freed: the thread may be there until the process ends. */
    apr_pool_create_unmanaged_ex(&p, NULL, NULL);
    rv = apr_threadattr_create(&attr, p);
    if (rv == APR_SUCCESS) {
        rv = apr_threadattr_detach_set(attr, 1);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_thread_create(&th, attr, modrb_limit_main, s, p);
    }
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                     "mod_rb: could not start the thread that limits the "
                     "app's end; it is waited for without a limit");
    }
}

/*
 * httpd ends this child and has seen to its connections, but Ruby is still
 * there. Returning would free pools under its threads, so the process ends
 * here, as cleanly as it can. Lost: pchild cleanups of other modules, as at an
 * abort under worker and event.
 */
void modrb_vm_stuck(modrb_srv_t *srv) {
    server_rec *s = modrb_server(srv);

    ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                 "mod_rb: Ruby has not stopped within %d s (an at_exit or a "
                 "request that doesn't end?); ending this child (pid %d) "
                 "without waiting for it",
                 MODRB_VM_STOP_SEC, (int)getpid());
    modrb_output_drain();
#ifdef _WIN32
    modrb_abort_clean(s);
    /* Not exit or _exit: they run the DLLs' detach code, which can wait for a
     * lock that a stuck thread holds. */
    TerminateProcess(GetCurrentProcess(), 0);
#else
    modrb_mark_clean();
    _exit(0);
#endif
}

#ifndef _WIN32
/* Unix MPMs already restart a child that dies of a signal. */
void modrb_crash_guard_process(void) {}
void modrb_crash_guard_thread(void) {}
#endif
