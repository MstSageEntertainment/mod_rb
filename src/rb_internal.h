/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the Ruby side's internal header. Only rb_vm.c and rb_rack.c
 * include it: everything that touches the Ruby C API lives in those two
 * files. The Apache side (mod_rb.c, req_view.c, ...) includes mod_rb.h alone.
 * Since per-vhost apps F4s the Ruby side sees the core's header only
 * (modrb_core.h: APR, no httpd header), so the app process can compile it.
 */

#ifndef MODRB_RB_INTERNAL_H
#define MODRB_RB_INTERNAL_H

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
#include <ruby/encoding.h>

#define APR_IOVEC_DEFINED 1

#undef strcasecmp
#undef strncasecmp

#include "modrb_core.h"

/*
 * A worker's request deadline (step 5a), in place of Timeout.timeout: before
 * the commit it is req->queued (the whole body read, finding 30) +
 * RubyTimeout, after it now + RubyIdleTimeout,
 * moved on by every chunk (and stopped while the worker waits for a slow
 * client, which httpd's Timeout bounds). The supervisor (VM thread) waits
 * for the earliest deadline and raises ModRb::Timeout into a worker whose
 * deadline has passed.
 *
 * The raise and the end of the request are ordered by a Ruby Mutex
 * (modrb_deadline_mutex): the supervisor raises only while armed is set,
 * holding the mutex, and the worker clears armed holding it, then checks for
 * interrupts. A raise that got in before that is delivered there, inside the
 * request; none can come after it, so it never lands in the next request.
 * at is read without the GVL (the supervisor's wait), hence atomic; the rest
 * is touched with the GVL held.
 */
typedef struct {
    volatile apr_uint64_t at; /* apr_time_t; 0: no deadline now */
    int armed;                /* a raise is allowed */
    int timed_out;            /* the supervisor raised for this request */
    int idle;                 /* 0: RubyTimeout's phase, 1: RubyIdleTimeout's */
    int secs;                 /* that phase's seconds, for the message */
} modrb_deadline_t;

/* One request's call into the app (a worker thread, GVL held). */
typedef struct {
    modrb_vm_t *vm;
    modrb_req_t *req;
    modrb_deadline_t *dl;
    VALUE app;
    VALUE env;
    VALUE input;     /* rack.input (ModRb::Input), closed when the call ends */
    VALUE errors;    /* rack.errors (ModRb::Errors), cut off from the request
                        when the call ends (finding 35) */
    VALUE body;      /* Qundef until the app has returned a body */
    VALUE close_err; /* close's error while another was in flight, or Qnil */
    VALUE stream;    /* step 5b: the ModRb::Stream of a call body, or Qnil */
    int status;      /* the app's status, once validated */
    int idle_secs;   /* RubyIdleTimeout in seconds; 0 = none */
    int finite;      /* the body responds to to_ary or to_path */
    int committed;   /* the response has started (modrb_chan_commit) */
    int client_gone; /* a chunk found the client gone (IOError raised; a
                        stream's write raises Errno::EPIPE) */
    int body_ended;  /* step 5b: the stream's close_write ended the body
                        while call goes on; a later failure only logs */
    int refused;     /* mod_rb refused the response itself (an X-Sendfile it
                        can't send) and logged why; req->status says how */
    apr_off_t sent;  /* body bytes handed to the channel */
} modrb_call_ctx_t;

/* rb_vm.c */
extern VALUE modrb_eTimeout; /* ModRb::Timeout < Timeout::Error */
void modrb_log_exception(modrb_srv_t *s, const char *what);
VALUE modrb_protect(VALUE (*func)(VALUE), VALUE arg, int *state);
void modrb_deadline_set(modrb_vm_t *vm, modrb_deadline_t *dl, apr_time_t at,
                        int idle, int secs);
void modrb_deadline_disarm(modrb_vm_t *vm, modrb_deadline_t *dl);

/* rb_rack.c */
VALUE modrb_call_app(VALUE arg);
void modrb_rack_init(void);

#endif
