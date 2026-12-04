/*
 * mod_rb - the Ruby side's internal header. Only rb_vm.c and rb_rack.c
 * include it: everything that touches the Ruby C API lives in those two
 * files. The Apache side (mod_rb.c, req_queue.c) includes mod_rb.h alone.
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

#define APR_IOVEC_DEFINED 1

#undef strcasecmp
#undef strncasecmp

#include "mod_rb.h"

/* One request's call into the app (a worker thread, GVL held). */
typedef struct {
    modrb_vm_t *vm;
    modrb_req_t *req;
    VALUE app;
    VALUE env;
    VALUE body;      /* Qundef until the app has returned a body */
    VALUE out;       /* the buffered response body, on success */
    VALUE close_err; /* close's error while another was in flight, or Qnil */
    int status;      /* the app's status, once the response is complete */
    int budget;      /* RubyTimeout in seconds; 0 = none */
    double left;     /* seconds of the budget left at the call */
} modrb_call_ctx_t;

/* rb_vm.c */
void modrb_log_exception(server_rec *s, const char *what);
VALUE modrb_protect(VALUE (*func)(VALUE), VALUE arg, int *state);

/* rb_rack.c */
VALUE modrb_call_app(VALUE arg);
void modrb_rack_init(void);

#endif
