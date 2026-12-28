/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/* mod_rb - Ruby VM thread: startup, request dispatch, shutdown */

#include "rb_internal.h"
#include "ruby/internal/memory.h"

#ifdef WIN32
/*
 * ruby_init installs a console control handler that claims Ctrl+C before
 * Apache's sees t. Windows calls handlers in reverse reistration order,
 * so registering ours after  ruby_init uts it in front. It asks httpd's
 * parent to shut down through host_httpd.c (modrb_host_stop_server).
 */
static BOOL WINAPI modrb_console_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        modrb_host_stop_server();
        return true;
    default:
        return false;
    }
}

/* Of data: a function's address would be the import thunk in this module. */
const void *modrb_ruby_dll_address(void) { return &rb_cObject; }
#else /* not WIN32 */
#include <signal.h>
#include <pthread.h>
#include <unistd.h> /* getpid */

/*
 * httpd's process signals stay httpd's (finding 17). The MPMs block every
 * signal before child_init so that threads created there cannot take the
 * MPM's signals (event.c:2668-2674, prefork.c:478-491), but Init_signal
 * ends by emptying the calling thread's mask (signal.c:1591, :740), so the
 * VM thread and every Ruby thread it creates would take them. Ruby also
 * installs its own handler for each of these that is SIG_DFL at ruby_init
 * (signal.c:1447-1461); it keeps any other, including mod_rb's signal
 * trampolines (installed in child_init on the main thread, mod_rb.c,
 * finding 25). So: block the set on the VM thread before ruby_init and
 * again right after it, before any worker exists (workers and app threads
 * inherit the mask); right after ruby_init give back what Ruby took, so no
 * signal is Ruby's during the app load; after the load give back any
 * signal whose handler is Ruby's again (an app's trap). Each gets the
 * handler it had right before ruby_init; any other handler is left alone
 * (event installs its own after child_init, event.c:1732, :2765).
 */
static const int modrb_sigs[] = {SIGINT,  SIGHUP,  SIGQUIT, SIGTERM,
                                 SIGALRM, SIGUSR1, SIGUSR2, SIGWINCH};
static const char *const modrb_sig_names[] = {"INT",  "HUP",  "QUIT", "TERM",
                                              "ALRM", "USR1", "USR2", "WINCH"};
#define MODRB_NSIGS ((int)(sizeof(modrb_sigs) / sizeof(modrb_sigs[0])))

typedef struct {
    struct sigaction before[MODRB_NSIGS]; /* right before ruby_init */
    struct sigaction after[MODRB_NSIGS];  /* right after it */
} modrb_sig_record_t;

static modrb_sig_record_t modrb_sig_record;

static void *modrb_sig_handler_of(const struct sigaction *sa) {
    return (sa->sa_flags & SA_SIGINFO) ? (void *)sa->sa_sigaction
                                       : (void *)sa->sa_handler;
}

static void modrb_sig_block_self(void) {
    sigset_t set;
    int i;

    sigemptyset(&set);

    for (i = 0; i < MODRB_NSIGS; i++) {
        sigaddset(&set, modrb_sigs[i]);
    }

    pthread_sigmask(SIG_BLOCK, &set, NULL);
}

static void modrb_sig_record_into(struct sigaction *into) {
    int i;

    for (i = 0; i < MODRB_NSIGS; i++) {
        sigaction(modrb_sigs[i], NULL, &into[i]);
    }
}

/* Ruby's handlers: those ruby_init installed in place of another. */
static void *modrb_ruby_handlers[MODRB_NSIGS];
static int modrb_n_ruby;

/* Right after ruby_init: give back every signal Ruby took (routine: each
 * that was SIG_DFL), so none is Ruby's during the app load (finding 25). */
static void modrb_sig_give_back_startup(modrb_vm_t *vm) {
    int i;

    for (i = 0; i < MODRB_NSIGS; i++) {
        void *before = modrb_sig_handler_of(&modrb_sig_record.before[i]);
        void *after = modrb_sig_handler_of(&modrb_sig_record.after[i]);

        if (after != before) {
            modrb_ruby_handlers[modrb_n_ruby++] = after;
            sigaction(modrb_sigs[i], &modrb_sig_record.before[i], NULL);
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_DEBUG, 0, vm->s,
                            "mod_rb: gave SIG%s back to httpd (Ruby took it at "
                            "startup)",
                            modrb_sig_names[i]);
        }
    }
}

/* After the app load: give back every signal whose handler is Ruby's
 * again, i.e. one the app trapped while loading. Any other handler is
 * left alone. */
static void modrb_sig_give_back_app(modrb_vm_t *vm) {
    int i, j;

    for (i = 0; i < MODRB_NSIGS; i++) {
        struct sigaction now;
        void *h;

        sigaction(modrb_sigs[i], NULL, &now);
        h = modrb_sig_handler_of(&now);

        if (h == modrb_sig_handler_of(&modrb_sig_record.before[i])) {
            continue;
        }

        for (j = 0; j < modrb_n_ruby; j++) {
            if (h == modrb_ruby_handlers[j]) {
                sigaction(modrb_sigs[i], &modrb_sig_record.before[i], NULL);
                modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                                "mod_rb: gave SIG%s back to httpd (the app "
                                "trapped it while loading)",
                                modrb_sig_names[i]);
                break;
            }
        }
    }
}

/*
 * Finding 33: around ruby_cleanup, give back every signal whose handler is
 * Ruby's (a trap the app set at runtime, or in at_exit code). Run before it,
 * so no app-trapped handler is installed while the VM is torn down: Ruby's
 * sighandler reads the VM struct while system_working is set
 * (thread_pthread.c:2674-2687), and after the timer thread is stopped it only
 * writes to a pipe nobody reads, so the signal is lost (prefork's graceful
 * exit for an app restart was). Run again after it: at_exit code may have
 * trapped something, and ruby_sig_finalize (signal.c:1471-1478) leaves SIGINT
 * SIG_IGN unless it was Ruby's, then SIG_DFL. Plain C, no Ruby calls.
 */
static void modrb_sig_give_back_end(modrb_vm_t *vm, int after_cleanup) {
    int i, j;

    for (i = 0; i < MODRB_NSIGS; i++) {
        struct sigaction now;
        void *h;
        int ruby = 0;

        sigaction(modrb_sigs[i], NULL, &now);
        h = modrb_sig_handler_of(&now);

        if (h == modrb_sig_handler_of(&modrb_sig_record.before[i])) {
            continue;
        }

        for (j = 0; j < modrb_n_ruby; j++) {
            if (h == modrb_ruby_handlers[j]) {
                ruby = 1;
                break;
            }
        }

        if (ruby) {
            sigaction(modrb_sigs[i], &modrb_sig_record.before[i], NULL);
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                            "mod_rb: gave SIG%s back to httpd (the app trapped "
                            "it at runtime)",
                            modrb_sig_names[i]);
        } else if (after_cleanup && modrb_sigs[i] == SIGINT &&
                   (h == (void *)SIG_IGN || h == (void *)SIG_DFL)) {
            sigaction(modrb_sigs[i], &modrb_sig_record.before[i], NULL);
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_DEBUG, 0, vm->s,
                            "mod_rb: gave SIGINT back to httpd (ruby_cleanup "
                            "reset it)");
        }
    }
}

/*
 * Finding 33: a SignalException that reaches the VM thread is httpd's
 * signal only if Ruby's handler is installed for it now, i.e. the app
 * trapped it at runtime, after mod_rb gave it back (signal.c:1095-1131 then
 * raises it into the main thread). Put httpd's handler back and send the
 * signal again, so httpd acts on it as it meant to; not an app abort.
 * Otherwise (the handler is still httpd's) the exception was an object the
 * app raised into this thread. signo is read from the exception's hidden
 * ivar, so no Ruby method runs. Returns 1 if the signal was handed back.
 */
static int modrb_sig_hand_back(modrb_vm_t *vm, VALUE err) {
    VALUE v;
    int signo;
    int i;

    if (!rb_obj_is_kind_of(err, rb_eSignal)) {
        return 0;
    }

    v = rb_attr_get(err, rb_intern("signo"));
    if (!FIXNUM_P(v)) {
        return 0;
    }

    signo = FIX2INT(v);

    for (i = 0; i < MODRB_NSIGS; i++) {
        struct sigaction now;

        if (modrb_sigs[i] != signo) {
            continue;
        }

        sigaction(signo, NULL, &now);
        if (modrb_sig_handler_of(&now) ==
            modrb_sig_handler_of(&modrb_sig_record.before[i])) {
            return 0;
        }

        sigaction(signo, &modrb_sig_record.before[i], NULL);
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                        "mod_rb: httpd signal SIG%s reached Ruby (the app "
                        "trapped it at runtime); handed back to httpd",
                        modrb_sig_names[i]);
        kill(getpid(), signo);
        return 1;
    }

    return 0;
}
#endif /* ifdef WIN32 */

/* The loaded app, set on the VM thread and registered with the GC there;
 * workers read it into their call context. Ruby side only. */
static VALUE modrb_app;

/*
 * The versions line logged in post_config (mod_rb.c). It lives here so the
 * Apache side needs no Ruby headers.
 */
void modrb_log_versions(modrb_srv_t *s) {
    modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, s,
                    "mod_rb: Ruby API %d.%d.%d, runtime %s",
                    RUBY_API_VERSION_MAJOR, RUBY_API_VERSION_MINOR,
                    RUBY_API_VERSION_TEENY, ruby_version);
}

/*
 * rb_protect that does not swallow a kill. A kill (Thread#kill, Thread#exit,
 * a kill from another thread) marks the thread to_kill, sets errinfo to
 * INT2FIX(TAG_FATAL) and jumps TAG_FATAL (thread.c rb_threadptr_to_kill);
 * rb_protect leaves errinfo as the jump set it (eval.c). If that kill were
 * swallowed, the thread would keep running "aborting" and ignore later
 * kills, since nothing clears to_kill. So a caught kill is re-thrown and the
 * thread really ends. The test is exact: errinfo is the Fixnum of the very
 * tag caught. rb_fatal also uses TAG_FATAL but with an exception object, and
 * non-local exits carry THROW_DATA; neither is a kill.
 *
 * Rule: every rb_protect that can run on a worker thread goes through
 * modrb_protect. A bare rb_protect is allowed only on the VM thread, where a
 * re-thrown kill would have nothing above it to catch it (and where a kill
 * cannot arrive: Thread.main.kill becomes rb_exit in the caller).
 */
VALUE modrb_protect(VALUE (*func)(VALUE), VALUE arg, int *state) {
    VALUE v = rb_protect(func, arg, state);

    if (*state != 0) {
        VALUE err = rb_errinfo();

        if (FIXNUM_P(err) && FIX2INT(err) == *state) {
            rb_jump_tag(*state);
        }
    }

    return v;
}

static VALUE modrb_full_message(VALUE err) {
    return rb_funcall(err, rb_intern("full_message"), 0);
}

/* "Class: message", for one-line logs of exceptions mod_rb ignores. */
static VALUE modrb_exc_text(VALUE err) {
    return rb_sprintf("%" PRIsVALUE ": %" PRIsVALUE,
                      rb_class_name(rb_obj_class(err)),
                      rb_funcall(err, rb_intern("message"), 0));
}

/*
 * Shared by the workers and the VM thread (a failed app load). It uses
 * modrb_protect: on a worker, a kill that lands while the message is being
 * formatted ends the thread (its exit handler answers the request with
 * 500). On the VM thread that is safe today because a kill cannot be
 * delivered there (thread.c rb_thread_kill turns a kill of the main thread
 * into rb_exit in the calling thread).
 */
void modrb_log_exception(modrb_srv_t *s, const char *what) {
    int state = 0;
    VALUE err = rb_errinfo();
    VALUE msg = modrb_protect(modrb_full_message, err, &state);

    /* %.*s with RSTRING_LEN, as at every other log site: the C API does
     * not promise a NUL after a String's bytes (extension.rdoc, RSTRING_PTR:
     * "may not be NUL-terminated"; string.c str_new_static), and an
     * exception class may override full_message. */
    if (state || !RB_TYPE_P(msg, T_STRING)) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, s,
                        "mod_rb: %s: (could not format exception)", what);
    } else {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, s, "mod_rb: %s: %.*s",
                        what, (int)RSTRING_LEN(msg), RSTRING_PTR(msg));
    }

    RB_GC_GUARD(msg);
    rb_set_errinfo(Qnil);
}

/*
 * Request deadlines (step 5a; modrb_deadline_t in rb_internal.h). Both are
 * created in modrb_require_libs, on the VM thread, after the app's load.
 */
VALUE modrb_eTimeout;
static VALUE modrb_deadline_mutex;

/*
 * Set a worker's deadline (worker thread, GVL held). The RubyTimeout phase
 * (idle 0) arms it for a new request; the RubyIdleTimeout phase only moves
 * an armed one, so a request whose timeout already fired is never armed
 * again. at 0: no deadline now. If at is earlier than the supervisor's
 * planned wake-up, the supervisor is woken to wait for it instead; its wait
 * reads every worker's at under sup_mutex, so storing at before taking it
 * means no deadline is missed.
 */
void modrb_deadline_set(modrb_vm_t *vm, modrb_deadline_t *dl, apr_time_t at,
                        int idle, int secs) {
    if (idle && !dl->armed) {
        return;
    }

    if (!idle) {
        dl->armed = 1;
        dl->timed_out = 0;
    }

    dl->idle = idle;
    dl->secs = secs;
    apr_atomic_set64(&dl->at, (apr_uint64_t)at);

    if (at != 0) {
        apr_thread_mutex_lock(vm->sup_mutex);

        if (vm->sup_wake_at == 0 || at < vm->sup_wake_at) {
            apr_thread_cond_signal(vm->sup_cond);
        }

        apr_thread_mutex_unlock(vm->sup_mutex);
    }
}

static VALUE modrb_disarm_locked(VALUE arg) {
    modrb_deadline_t *dl = (modrb_deadline_t *)arg;

    dl->armed = 0;
    apr_atomic_set64(&dl->at, 0);

    return Qnil;
}

static VALUE modrb_disarm_body(VALUE arg) {
    return rb_mutex_synchronize(modrb_deadline_mutex, modrb_disarm_locked, arg);
}

static VALUE modrb_check_ints_body(VALUE unused) {
    rb_thread_check_ints();

    return Qnil;
}

/* An exception delivered while disarming: the timeout that raced the end of
 * the request is expected and dropped; anything else is logged. */
static void modrb_disarm_absorb(modrb_vm_t *vm, modrb_deadline_t *dl) {
    if (dl->timed_out && rb_obj_is_kind_of(rb_errinfo(), modrb_eTimeout)) {
        rb_set_errinfo(Qnil);
    } else {
        modrb_log_exception(vm->s, "ignored an exception raised into a "
                                   "worker as its request ended");
    }
}

/*
 * End the request's deadline (worker thread, GVL held; the ensure function
 * of call + each, so it runs on every path, before close). armed is cleared
 * holding modrb_deadline_mutex, which the supervisor holds while it decides
 * and raises; so a raise has either got in before (it is pending, and the
 * interrupt check below delivers it here, inside the request) or sees armed
 * clear and does nothing. Taking the mutex is itself an interrupt point, so
 * each pass that ends in an exception has consumed one and is retried. A
 * kill is re-thrown by modrb_protect and ends the thread.
 */
void modrb_deadline_disarm(modrb_vm_t *vm, modrb_deadline_t *dl) {
    int state;

    do {
        state = 0;
        modrb_protect(modrb_disarm_body, (VALUE)dl, &state);

        if (state != 0) {
            modrb_disarm_absorb(vm, dl);
        }
    } while (state != 0);

    do {
        state = 0;
        modrb_protect(modrb_check_ints_body, Qnil, &state);

        if (state != 0) {
            modrb_disarm_absorb(vm, dl);
        }
    } while (state != 0);
}

/*
 * config.ru mode, step 1: which Gemfile, before anything is required.
 * BUNDLE_GEMFILE wins when set (RubyEnv/RubyPassEnv, or httpd's environment).
 * Otherwise Bundler's own names and order (gems.rb, then Gemfile; bundler
 * shared_helpers.rb find_gemfile), in config.ru's own directory only, not
 * the working directory (only wherever httpd was started; the service's is
 * httpd's install directory). The search deliberately does not go upward as
 * Bundler's does: a Gemfile is Ruby code that bundler/setup runs inside
 * httpd, so searching parent directories would let anyone who can create a
 * file in a parent of the app run code in the server whenever the app has no
 * Gemfile of its own. What is found goes into BUNDLE_GEMFILE, so the app's
 * own bundler/setup (Rails' boot.rb uses ||=) sees the same file.
 * Returns [gemfile or nil, where it came from, working directory].
 */
static const char modrb_rackup_find_src[] =
    "lambda do |path|\n"
    "  given = ENV['BUNDLE_GEMFILE']\n"
    "  next [given, 'BUNDLE_GEMFILE', Dir.pwd] if given && !given.empty?\n"
    "  dir = File.dirname(File.expand_path(path))\n"
    "  found = ['gems.rb', 'Gemfile'].map { |n| File.join(dir, n) }\n"
    "                                .find { |f| File.file?(f) }\n"
    "  ENV['BUNDLE_GEMFILE'] = found if found\n"
    "  [found, 'in the config.ru directory', Dir.pwd]\n"
    "end\n";

/*
 * config.ru mode, step 2: the bundle before anything from rack, so rack and
 * everything else resolve inside it (as finding 21 showed, requiring first
 * activates the newest installed gem, which a lock may refuse). Rack 3 is
 * required: rack 2's Rack::Builder.parse_file returns [app, options]
 * (rack 2.2.26 builder.rb:107) where rack 3 returns the app (rack 3.2.9
 * builder.rb:110), and mod_rb builds a Rack 3 environment. Requires go
 * through Kernel#require (RubyGems), as everywhere in an app.
 */
static const char modrb_rackup_load_src[] =
    "lambda do |path, bundled|\n"
    "  require 'bundler/setup' if bundled\n"
    "  require 'rack'\n"
    "  if Rack::RELEASE.split('.').first.to_i < 3\n"
    "    raise \"config.ru mode needs rack 3 or later; found rack \" \\\n"
    "          \"#{Rack::RELEASE} (rack 2's Rack::Builder.parse_file \" \\\n"
    "          'returns [app, options])'\n"
    "  end\n"
    "  require 'rack/builder'\n"
    "  Rack::Builder.parse_file(path)\n"
    "end\n";

static VALUE modrb_load_rackup(modrb_vm_t *vm, VALUE path) {
    ID id_call = rb_intern("call");
    VALUE find = rb_eval_string(modrb_rackup_find_src);
    VALUE load = rb_eval_string(modrb_rackup_load_src);
    VALUE found = rb_funcall(find, id_call, 1, path);
    VALUE gemfile = rb_ary_entry(found, 0);
    VALUE source = rb_ary_entry(found, 1);
    VALUE pwd = rb_ary_entry(found, 2);
    VALUE app;

    /* Logged before loading, so a relative-path or bundle problem in the
     * load has the working directory and Gemfile next to it. */
    if (NIL_P(gemfile)) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                        "mod_rb: config.ru mode: %s; Gemfile: none; working "
                        "directory: %.*s",
                        vm->app_path, (int)RSTRING_LEN(pwd), RSTRING_PTR(pwd));
    } else {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                        "mod_rb: config.ru mode: %s; Gemfile: %.*s (%.*s); "
                        "working directory: %.*s",
                        vm->app_path, (int)RSTRING_LEN(gemfile),
                        RSTRING_PTR(gemfile), (int)RSTRING_LEN(source),
                        RSTRING_PTR(source), (int)RSTRING_LEN(pwd),
                        RSTRING_PTR(pwd));
    }

    app = rb_funcall(load, id_call, 2, path, NIL_P(gemfile) ? Qfalse : Qtrue);

    RB_GC_GUARD(find);
    RB_GC_GUARD(load);
    RB_GC_GUARD(found);

    return app;
}

/*
 * Load RubyApp (VM thread, inside rb_protect). A Ruby file is evaluated at
 * top level and its value is the app; a config.ru goes through
 * modrb_load_rackup.
 */
static VALUE modrb_load_app(VALUE arg) {
    modrb_vm_t *vm = (modrb_vm_t *)arg;
    const char *path = vm->app_path;
    VALUE src;

    if (vm->app_kind == MODRB_APP_RACKUP) {
        return modrb_load_rackup(vm, rb_str_new_cstr(path));
    }

    src = rb_funcall(rb_cFile, rb_intern("read"), 1, rb_str_new_cstr(path));

    return rb_funcall(Qnil, rb_intern("eval"), 4, src,
                      rb_const_get(rb_cObject, rb_intern("TOPLEVEL_BINDING")),
                      rb_str_new_cstr(path), INT2FIX(1));
}

/*
 * The libraries the request path needs: Timeout for ModRb::Timeout's
 * superclass (the deadlines, step 5a), and StringIO, which rack.input used
 * until finding 30 (ModRb::Input now) and which apps still expect to find
 * loaded, so it stays. Required only after
 * the app has loaded, so they resolve inside the app's bundle (finding 21):
 * a Ruby-file app runs
 * bundler/setup inside its own load, and requiring them earlier activated
 * the newest installed versions, which a Gemfile.lock pinning others then
 * refused ("You have already activated timeout 0.6.1 ..."). When the bundle
 * does not list them they still load as default gems. If the app already
 * required them, this does nothing.
 */
static VALUE modrb_require_libs(VALUE unused) {
    static const char *const libs[] = {"stringio", "timeout"};
    ID id_require = rb_intern("require");
    size_t i;

    /* Kernel#require, not rb_require: RubyGems replaces Kernel#require and
     * activates the installed gem, while rb_require loads straight from the
     * load path, so an app without a bundle would get the default gem
     * (timeout 0.6.0) instead of the newest installed one (0.6.1). */
    for (i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
        rb_funcall(rb_cObject, id_require, 1, rb_str_new_cstr(libs[i]));
    }

    /* The deadline's exception, a Timeout::Error so that code written for
     * Timeout.timeout recognises it, and the mutex that orders its raise
     * against the end of a request (step 5a). Registered before assigned. */
    rb_gc_register_address(&modrb_eTimeout);
    modrb_eTimeout = rb_define_class_under(rb_define_module("ModRb"), "Timeout",
                                           rb_path2class("Timeout::Error"));
    rb_gc_register_address(&modrb_deadline_mutex);
    modrb_deadline_mutex = rb_mutex_new();

    return Qnil;
}

/* What a worker's queue wait ended with (modrb_worker_t.pop_rc). */
enum {
    MODRB_POP_INTERRUPTED, /* APR_EINTR, or the wait never ran: wait again */
    MODRB_POP_ITEM,        /* a request was popped */
    MODRB_POP_STOP         /* the queue was terminated, or a hard error */
};

/*
 * One worker slot. Only the worker's own thread touches it while that thread
 * lives; its exit handler hands it to the supervisor last, and from then on
 * only the supervisor touches it, until it starts a replacement in it.
 */
typedef struct modrb_worker {
    modrb_vm_t *vm;
    int index;
    int pop_rc;
    modrb_req_t *current;    /* popped and not yet released */
    const char *exit_reason; /* set before a normal return from the loop */
    modrb_deadline_t dl;     /* the current request's deadline (step 5a) */
} modrb_worker_t;

/*
 * Runs without the GVL. apr_queue_pop waits with a single condition wait
 * and returns APR_EINTR whenever it wakes to an empty queue (an interrupt or
 * a spurious wake-up), so APR_EINTR means "wait again", not "stop". Only
 * APR_EOF (terminated) ends the worker. pop_rc is preset by the caller, so a
 * wait that never runs also reads as interrupted.
 */
static void *modrb_queue_pop(void *data) {
    modrb_worker_t *w = data;
    void *item = NULL;
    apr_status_t rv = apr_queue_pop(w->vm->queue, &item);

    if (rv == APR_SUCCESS) {
        /* Recorded before the GVL is retaken: if the worker dies at Ruby's
         * interrupt check right after this call, its exit handler sees it. */
        w->current = item;
        w->pop_rc = MODRB_POP_ITEM;
        return item;
    }

    if (rv != APR_EINTR) {
        if (rv != APR_EOF) {
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, rv, w->vm->s,
                            "mod_rb: worker %d: waiting for requests failed",
                            w->index);
        }
        w->pop_rc = MODRB_POP_STOP;
    }

    return NULL;
}

/*
 * Unblocking function for a worker's queue wait (rb_thread_call_without_gvl).
 * Ruby calls it when another thread interrupts this worker (Thread#kill,
 * Thread#raise; ruby/thread.h). Ruby does not document which thread calls it
 * or whether the GVL is held; on 4.0.9 it ran on the interrupting thread with
 * the GVL held, once per interrupt. This function assumes none of that:
 *   - no Ruby calls: C and APR only;
 *   - safe from any thread, with or without the GVL;
 *   - safe to call any number of times (each call is one more broadcast).
 * apr_queue_interrupt_all locks the queue mutex, broadcasts not_empty and
 * not_full, and unlocks; it sets no flag (apr-util 1.6 misc/apr_queue.c).
 * Every worker blocked in apr_queue_pop wakes and, finding the queue still
 * empty, returns APR_EINTR and loops; only the target dies, at Ruby's
 * interrupt check after the call returns. A worker not yet waiting misses
 * the broadcast; if it then pops a request and dies, its exit handler
 * requeues it.
 */
static void modrb_queue_unblock(void *data) {
    modrb_vm_t *vm = data;

    apr_queue_interrupt_all(vm->queue);
}

/*
 * The worker's exit handler (the ensure half of modrb_worker_main). Runs on
 * the worker's thread on any exit: a normal return, Thread#kill, or an
 * exception outside a request; possibly while the thread is being unwound.
 * It makes no Ruby call (one could be interrupted again), and takes
 * req->mutex and then vm->sup_mutex, never both at once.
 *
 * A request the worker popped but never claimed has had no Ruby run for it,
 * so it goes back on the queue (at the back; req->queued is untouched, so its
 * budget keeps counting from arrival). Only if that fails does it get a 503.
 * A claimed one gets a 500. Whoever clears w->current owns its reference.
 */
static VALUE modrb_worker_exit(VALUE arg) {
    modrb_worker_t *w = (modrb_worker_t *)arg;
    modrb_vm_t *vm = w->vm;
    modrb_req_t *req = w->current;
    int killed_in_request = 0;
    int truncated = 0;

    w->current = NULL;
    /* No raise into this slot from now on (C only: the supervisor reads
     * these with the GVL, which this thread holds). */
    w->dl.armed = 0;
    apr_atomic_set64(&w->dl.at, 0);

    if (req != NULL) {
        int requeue = 0;

        apr_thread_mutex_lock(req->mutex);

        if (!req->done && !req->abandoned) {
            if (req->claimed) {
                /* Only a kill re-thrown by modrb_protect leaves this way
                 * with a claimed, unfinished request: a 500, or, once the
                 * response has started, a truncated one (step 5a). */
                if (!req->committed) {
                    req->status = MODRB_HTTP_INTERNAL_SERVER_ERROR;
                } else if (!req->eof) {
                    req->broken = 1;
                    truncated = 1;
                }
                req->done = 1;
                apr_thread_cond_broadcast(req->cond);
                killed_in_request = 1;
            } else {
                requeue = 1;
            }
        }

        apr_thread_mutex_unlock(req->mutex);

        if (requeue && !apr_atomic_read32(&vm->stopping) &&
            apr_queue_trypush(vm->queue, req) == APR_SUCCESS) {
            /* The queue keeps the reference this worker held. */
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_DEBUG, 0, vm->s,
                            "mod_rb: requeued a request popped by worker %d",
                            w->index);
        } else {
            if (requeue) {
                apr_thread_mutex_lock(req->mutex);

                if (!req->done && !req->abandoned) {
                    req->status = MODRB_HTTP_SERVICE_UNAVAILABLE;
                    req->done = 1;
                    apr_thread_cond_broadcast(req->cond);
                }

                apr_thread_mutex_unlock(req->mutex);
            }

            modrb_req_release(req);
        }
    }

    if (killed_in_request) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                        "mod_rb: worker %d was killed during a request (%s); "
                        "replacing it",
                        w->index,
                        truncated ? "its started response was truncated"
                                  : "answered 500");
    } else if (w->exit_reason != NULL) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_DEBUG, 0, vm->s,
                        "mod_rb: worker %d exited: %s", w->index,
                        w->exit_reason);
    } else {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                        "mod_rb: worker %d exited: ended by Thread#kill or an "
                        "exception outside a request",
                        w->index);
    }

    /* Last access to w: the supervisor may reuse the slot right away. */
    apr_thread_mutex_lock(vm->sup_mutex);
    vm->exited[vm->n_exited++] = w;
    apr_thread_cond_signal(vm->sup_cond);
    apr_thread_mutex_unlock(vm->sup_mutex);

    return Qnil;
}

/*
 * A worker caught an exception raised into it outside a request (another
 * thread's Thread#raise; usually stale, meant for a request that has
 * finished). Log it as one line and clear it, so the worker keeps serving.
 * Formatting runs Ruby code, so it goes through modrb_protect: another raise
 * there gives "(could not format exception)", a kill ends the thread.
 */
static void modrb_worker_ignored(modrb_worker_t *w, const char *when) {
    VALUE err = rb_errinfo();
    VALUE text = Qnil;
    int state = 0;

    if (rb_obj_is_kind_of(err, rb_eException)) {
        text = modrb_protect(modrb_exc_text, err, &state);
    }

    if (!state && RB_TYPE_P(text, T_STRING)) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, w->vm->s,
                        "mod_rb: worker %d ignored an exception raised into it "
                        "%s: %.*s",
                        w->index, when, (int)RSTRING_LEN(text),
                        RSTRING_PTR(text));
    } else {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, w->vm->s,
                        "mod_rb: worker %d ignored an exception raised into it "
                        "%s: (could not format exception)",
                        w->index, when);
    }

    RB_GC_GUARD(text);
    rb_set_errinfo(Qnil);
}

/*
 * Backstop for kills swallowed somewhere modrb_protect does not reach (a C
 * extension's own rb_protect, say): is this worker's thread marked as
 * killed? Thread#status is "aborting" exactly when a running thread has
 * to_kill set (thread.c thread_status_name). It is the public way to ask;
 * rb_thread_to_be_killed reads the flag directly but is internal API.
 * Measured at about 105 ns per call.
 */
static int modrb_thread_aborting(void) {
    static ID id_status;
    VALUE s;
    int aborting;

    if (id_status == 0) {
        id_status = rb_intern("status");
    }

    s = rb_funcall(rb_thread_current(), id_status, 0);

    aborting = RB_TYPE_P(s, T_STRING) && RSTRING_LEN(s) == 8 &&
               memcmp(RSTRING_PTR(s), "aborting", 8) == 0;
    RB_GC_GUARD(s);

    return aborting;
}

static VALUE modrb_aborting_body(VALUE unused) {
    return modrb_thread_aborting() ? Qtrue : Qfalse;
}

/*
 * Run the backstop; if the thread is marked as killed, log it and set the
 * exit reason, and the caller returns from the loop. The Thread#status call
 * has interrupt checks of its own, so it runs under modrb_protect: a stray
 * raise delivered there is logged and survived like any idle raise, and the
 * check runs again; a kill delivered there ends the thread. Each pass
 * consumes one pending interrupt, so the loop ends.
 */
static int modrb_worker_retire_if_killed(modrb_worker_t *w, const char *when) {
    for (;;) {
        int state = 0;
        VALUE aborting = modrb_protect(modrb_aborting_body, Qnil, &state);

        if (state != 0) {
            modrb_worker_ignored(w, "while checking its status");
            continue;
        }

        if (!RTEST(aborting)) {
            return 0;
        }

        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, w->vm->s,
                        "mod_rb: worker %d found marked as killed %s (a kill "
                        "was swallowed); replacing it",
                        w->index, when);
        w->exit_reason = "retired: marked as killed";

        return 1;
    }
}

/*
 * The queue wait. Ruby checks for interrupts before and after the blocking
 * call (thread.c rb_nogvl), so a Thread#raise into an idle worker lands here,
 * possibly after a request was popped: that is in w->current and pop_rc says
 * so, whatever the caller catches.
 */
static VALUE modrb_pop_body(VALUE arg) {
    modrb_worker_t *w = (modrb_worker_t *)arg;

    w->pop_rc = MODRB_POP_INTERRUPTED;
    rb_thread_call_without_gvl(modrb_queue_pop, w, modrb_queue_unblock, w->vm);

    return Qnil;
}

static VALUE modrb_worker_loop(VALUE arg) {
    modrb_worker_t *w = (modrb_worker_t *)arg;
    modrb_vm_t *vm = w->vm;

    for (;;) {
        modrb_req_t *req;
        modrb_call_ctx_t ctx;
        int state = 0;
        int failed;
        VALUE v;

#ifndef WIN32
        /* Again before every request: Ruby's vfork path (system, spawn,
         * backticks, IO.popen) leaves the calling thread with an empty mask
         * (process.c: the vfork child's sigemptyset at :4007 writes into
         * the parent's saved mask, restored at :4057) (finding 17). */
        modrb_sig_block_self();
#endif

        /* A raise into the idle worker is logged and survived; a request
         * popped before it landed is still served. A kill is re-thrown and
         * ends the thread; its exit handler requeues an unclaimed request. */
        modrb_protect(modrb_pop_body, (VALUE)w, &state);

        if (state != 0) {
            modrb_worker_ignored(w, "while idle");
            state = 0;

            if (modrb_worker_retire_if_killed(w, "after an ignored "
                                                 "exception")) {
                return Qnil;
            }
        }

        req = w->current;

        if (w->pop_rc == MODRB_POP_STOP) {
            w->exit_reason = "the request queue was terminated";
            return Qnil;
        }

        if (w->pop_rc != MODRB_POP_ITEM) {
            continue;
        }

        /* Claim it, unless its handler already gave up and returned. */
        apr_thread_mutex_lock(req->mutex);

        if (req->abandoned) {
            apr_thread_mutex_unlock(req->mutex);
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_DEBUG, 0, vm->s,
                            "mod_rb: skipped an abandoned request");
            w->current = NULL;
            modrb_req_release(req);
            continue;
        }

        req->claimed = 1;
        apr_thread_mutex_unlock(req->mutex);

        ctx.vm = vm;
        ctx.req = req;
        ctx.dl = &w->dl;
        ctx.app = modrb_app;
        ctx.input = Qnil;
        ctx.close_err = Qnil;
        ctx.stream = Qnil;
        ctx.committed = 0;
        ctx.client_gone = 0;
        ctx.body_ended = 0;
        ctx.refused = 0;
        ctx.sent = 0;

        /* A kill during the request is re-thrown by modrb_protect before
         * the request is completed: the exit handler answers it with 500
         * (or truncates a started response) and releases it, and the
         * supervisor replaces this thread. */
        v = modrb_protect(modrb_call_app, (VALUE)&ctx, &state);

        /* Logged before locking: req->mutex is never held across Ruby. */
        failed = state != 0 || v != Qtrue;

        if (failed) {
            if (ctx.refused) {
                /* Already logged with the reason (modrb_refuse). */
                rb_set_errinfo(Qnil);
            } else if (ctx.client_gone) {
                /* The client's doing, not the app's: info, no trace. */
                modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_INFO, 0, vm->s,
                                "mod_rb: client went away after %" APR_OFF_T_FMT
                                " body bytes (%s); the body was closed",
                                ctx.sent, req->what);
                rb_set_errinfo(Qnil);
            } else if (ctx.committed) {
                char what[320];

                /* Step 5b: after a stream's close_write the client already
                 * has the whole response. */
                apr_snprintf(what, sizeof(what),
                             ctx.body_ended
                                 ? "the app failed after its body ended "
                                   "(%" APR_OFF_T_FMT
                                   " body bytes, response complete; %s)"
                                 : "streaming aborted after %" APR_OFF_T_FMT
                                   " body bytes (%s)",
                             ctx.sent, req->what);
                modrb_log_exception(vm->s, what);
            } else {
                modrb_log_exception(vm->s, "handling request");
            }
        }

        /* close raised while that exception was in flight: logged after it
         * (modrb_close_body, finding 26). */
        if (!NIL_P(ctx.close_err)) {
            rb_set_errinfo(ctx.close_err);
            modrb_log_exception(vm->s, "closing body");
            ctx.close_err = Qnil;
        }

        apr_thread_mutex_lock(req->mutex);

        /* On success the body has ended (eof) and the handler is sending
         * or has sent it. A failure before the commit is done without a
         * commit: a clean 500 (or the 503 already in req->status); after
         * it, the handler truncates. */
        if (failed && req->committed && !req->eof) {
            req->broken = 1;
        }

        req->done = 1;
        apr_thread_cond_broadcast(req->cond);
        apr_thread_mutex_unlock(req->mutex);

        w->current = NULL;
        modrb_req_release(req);

        if (modrb_worker_retire_if_killed(w, "after a request")) {
            return Qnil;
        }
    }
}

/* A worker thread: the request loop, with modrb_worker_exit on any exit. */
static VALUE modrb_worker_main(void *data) {
    /* Finding 18: a crash on this thread ends the child as restartable. */
    modrb_crash_guard_thread();
    /* Finding 51: the handle APR caches for this thread, closed at its end. */
    modrb_worker_thread_mark();

    return rb_ensure(modrb_worker_loop, (VALUE)data, modrb_worker_exit,
                     (VALUE)data);
}

typedef struct {
    modrb_vm_t *vm;
    apr_time_t deadline; /* 0: wait for an exit only (nothing pending) */
    modrb_worker_t **batch;
    int n;
    modrb_worker_t *workers; /* every slot, for the request deadlines */
    int n_workers;
} modrb_sup_wait_t;

/*
 * The supervisor's state. It lives in modrb_vm_main's frame, outside every
 * rb_protect, so an exception that ends a protected call (the wait, or
 * starting a thread) loses none of it. Only the VM thread touches it.
 * A worker slot is always in exactly one place: running (counted in live),
 * vm->exited, sw.batch, or pending.
 */
typedef struct {
    int live;      /* worker threads running */
    int pending_n; /* slots waiting for a start, oldest first */
    modrb_worker_t **pending;
    apr_time_t starts[MODRB_RESPAWN_MAX]; /* replacement rate (0 = unused) */
    apr_time_t deferred_logged;           /* last "deferred" crit line */
    apr_time_t retry_at;    /* after a failed start: not before this */
    apr_time_t fail_logged; /* last "could not start" line */
    int fail_suppressed;    /* failed starts not logged since then */
    modrb_sup_wait_t sw;
} modrb_sup_t;

/*
 * The supervisor's wait, without the GVL; holds vm->sup_mutex only. Returns
 * when a worker has exited, when kicked (modrb_sup_unblock), at the
 * deadline, or when a worker's request deadline passes (step 5a), with the
 * exited workers moved into sw->batch.
 *
 * Every pass reads each worker's request deadline (atomic) and waits for
 * the earliest, publishing it in vm->sup_wake_at; a worker that sets an
 * earlier one signals sup_cond (modrb_deadline_set), and the next pass sees
 * it. A deadline moved later only costs one early pass.
 */
static void *modrb_sup_wait(void *data) {
    modrb_sup_wait_t *sw = data;
    modrb_vm_t *vm = sw->vm;
    int i;

    apr_thread_mutex_lock(vm->sup_mutex);

    while (vm->n_exited == 0 && !vm->sup_kick) {
        apr_time_t wake = sw->deadline;

        for (i = 0; i < sw->n_workers; i++) {
            apr_time_t at =
                (apr_time_t)apr_atomic_read64(&sw->workers[i].dl.at);

            if (at != 0 && (wake == 0 || at < wake)) {
                wake = at;
            }
        }

        vm->sup_wake_at = wake;

        if (wake != 0) {
            apr_time_t now = apr_time_now();

            if (now >= wake) {
                break;
            }

            apr_thread_cond_timedwait(vm->sup_cond, vm->sup_mutex, wake - now);
        } else {
            apr_thread_cond_wait(vm->sup_cond, vm->sup_mutex);
        }
    }

    /* Awake: any deadline a worker sets now signals, and the next wait
     * reads them all anyway. */
    vm->sup_wake_at = 0;

    for (i = 0; i < vm->n_exited; i++) {
        sw->batch[i] = vm->exited[i];
    }

    sw->n = vm->n_exited;
    vm->n_exited = 0;
    vm->sup_kick = 0;

    apr_thread_mutex_unlock(vm->sup_mutex);

    return NULL;
}

/*
 * Wakes the supervisor's wait: its unblocking function, and the kick from
 * modrb_vm_stop. Same contract as modrb_queue_unblock: no Ruby calls, any
 * thread, with or without the GVL, any number of times. The kick is a flag
 * under sup_mutex, so a wake-up before the wait starts is not lost.
 */
static void modrb_sup_unblock(void *data) {
    modrb_vm_t *vm = data;

    apr_thread_mutex_lock(vm->sup_mutex);
    vm->sup_kick = 1;
    apr_thread_cond_broadcast(vm->sup_cond);
    apr_thread_mutex_unlock(vm->sup_mutex);
}

/*
 * Replacement rate: the start times of the last MODRB_RESPAWN_MAX
 * replacements (0 = unused). A start is allowed when one of them is unused
 * or older than the window; the next allowed time is the oldest + window.
 */
static int modrb_start_allowed(const apr_time_t *starts, apr_time_t now) {
    int i;

    for (i = 0; i < MODRB_RESPAWN_MAX; i++) {
        if (starts[i] == 0 ||
            now - starts[i] >= apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC)) {
            return 1;
        }
    }

    return 0;
}

static apr_time_t modrb_next_start(const apr_time_t *starts) {
    apr_time_t oldest = starts[0];
    int i;

    for (i = 1; i < MODRB_RESPAWN_MAX; i++) {
        if (starts[i] < oldest) {
            oldest = starts[i];
        }
    }

    return oldest + apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC);
}

static void modrb_start_record(apr_time_t *starts, apr_time_t now) {
    int oldest = 0;
    int i;

    for (i = 1; i < MODRB_RESPAWN_MAX; i++) {
        if (starts[i] < starts[oldest]) {
            oldest = i;
        }
    }

    starts[oldest] = now;
}

/*
 * rb_protect body: the supervisor's wait. The caller presets sw.n to 0, so
 * an exception delivered before the wait runs (Ruby's interrupt check on the
 * way in) moves nothing; one delivered after it (the check on the way out)
 * leaves a complete batch in sw, which the caller still processes.
 */
static VALUE modrb_sup_wait_body(VALUE arg) {
    modrb_sup_t *sup = (modrb_sup_t *)arg;

    rb_thread_call_without_gvl(modrb_sup_wait, &sup->sw, modrb_sup_unblock,
                               sup->sw.vm);

    return Qnil;
}

static void modrb_absorb(modrb_vm_t *vm, const char *what, int log);
static void modrb_vm_aborted(modrb_vm_t *vm, const char *where);

typedef struct {
    modrb_worker_t *w;
    VALUE list;
} modrb_raise_arg_t;

/*
 * Holding modrb_deadline_mutex: raise ModRb::Timeout into the worker if its
 * deadline has passed and it is still armed. Disarmed first, so it is
 * raised once per request; at is cleared either way, so a passed deadline
 * the supervisor can't act on doesn't wake it again and again.
 */
static VALUE modrb_deadline_raise_locked(VALUE arg) {
    modrb_raise_arg_t *a = (modrb_raise_arg_t *)arg;
    modrb_deadline_t *dl = &a->w->dl;
    apr_time_t at = (apr_time_t)apr_atomic_read64(&dl->at);
    VALUE exc;

    if (at == 0 || at > apr_time_now()) {
        return Qnil;
    }

    apr_atomic_set64(&dl->at, 0);

    if (!dl->armed) {
        return Qnil;
    }

    exc = rb_exc_new_str(
        modrb_eTimeout,
        rb_sprintf("%s of %ds exceeded",
                   dl->idle ? "RubyIdleTimeout" : "RubyTimeout", dl->secs));
    dl->armed = 0;
    dl->timed_out = 1;

    rb_funcall(rb_ary_entry(a->list, a->w->index), rb_intern("raise"), 1, exc);

    return Qnil;
}

static VALUE modrb_deadline_raise_body(VALUE arg) {
    return rb_mutex_synchronize(modrb_deadline_mutex,
                                modrb_deadline_raise_locked, arg);
}

/*
 * After each wait (VM thread, GVL held): every worker whose request deadline
 * has passed gets ModRb::Timeout raised into it, as Timeout.timeout's own
 * thread would. Under a bare rb_protect: this is the VM thread.
 */
static void modrb_deadlines_enforce(modrb_vm_t *vm, modrb_sup_wait_t *sw,
                                    VALUE list) {
    apr_time_t now = apr_time_now();
    int i;

    for (i = 0; i < sw->n_workers; i++) {
        apr_time_t at = (apr_time_t)apr_atomic_read64(&sw->workers[i].dl.at);
        modrb_raise_arg_t a;
        int state = 0;

        if (at == 0 || at > now) {
            continue;
        }

        a.w = &sw->workers[i];
        a.list = list;
        rb_protect(modrb_deadline_raise_body, (VALUE)&a, &state);

        if (state) {
            modrb_vm_aborted(vm, "while enforcing a request timeout");
        }
    }
}

/*
 * rb_protect body: start a worker thread. thread_create_core (thread.c) has
 * no interrupt check and raises only before a thread exists (frozen
 * ThreadGroup, failed allocation, or native_thread_create failing, after
 * which the thread is removed), so an exception here means no thread was
 * started.
 */
static VALUE modrb_create_body(VALUE arg) {
    return rb_thread_create(modrb_worker_main, (void *)arg);
}

/*
 * After a non-zero rb_protect state on the VM thread: log what was caught
 * (when log is set) as one line, "<what>: <Class>: <message>", and clear it.
 * Formatting runs Ruby code, so it is protected too.
 */
static void modrb_absorb(modrb_vm_t *vm, const char *what, int log) {
    VALUE err = rb_errinfo();

    if (log) {
        int state = 0;
        VALUE text = Qnil;

        if (rb_obj_is_kind_of(err, rb_eException)) {
            text = rb_protect(modrb_exc_text, err, &state);
        }

        if (!state && RB_TYPE_P(text, T_STRING)) {
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                            "mod_rb: %s: %.*s", what, (int)RSTRING_LEN(text),
                            RSTRING_PTR(text));
        } else {
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                            "mod_rb: %s: (could not format exception)", what);
        }

        RB_GC_GUARD(text);
    }

    rb_set_errinfo(Qnil);
}

/*
 * Finding 33: an exception reached the VM thread, Ruby's main thread, inside
 * one of its protected calls. What can arrive there (Ruby 4.0.9): the
 * exception of a thread with abort_on_exception, or of any thread under
 * Thread.abort_on_exception or $DEBUG (thread.c:745-746, forwarded at
 * :774-777); a thread's SystemExit (:726-731) or fatal (:720-724); the
 * deadlock check's fatal (:5918-5924); Thread.main.raise (:2969); and a
 * signal's exception after an app's runtime trap (signal.c:1095-1131). All
 * but the signal are the app ending the VM: as Puma ends its process,
 * RubyAppAbort restart (the default) gets a new child, and past
 * MODRB_ABORT_MAX in the window the app is failed (503 until httpd is
 * restarted). RubyAppAbort ignore logs it and goes on (before r53, always).
 *
 * Either way the VM stops as at shutdown: queued requests get 503, new ones
 * are refused, and the workers end after their current request (bounded by
 * RubyTimeout, as always); then modrb_vm_main asks for the new child.
 */
static void modrb_vm_aborted(modrb_vm_t *vm, const char *where) {
    VALUE err = rb_errinfo();
    const char *kind;
    char what[256];
    int n = 0;
    int failed;

#ifndef WIN32
    if (modrb_sig_hand_back(vm, err)) {
        rb_set_errinfo(Qnil);
        return;
    }
#endif

    if (vm->app_abort == MODRB_APP_ABORT_IGNORE) {
        apr_snprintf(what, sizeof(what),
                     "ignored an exception raised into the VM thread (%s)",
                     where);
        modrb_absorb(vm, what, 1);
        return;
    }

    kind = rb_obj_is_kind_of(err, rb_eSystemExit) ? "SystemExit"
           : rb_obj_is_kind_of(err, rb_eFatal)    ? "fatal"
                                                  : "an exception";

    if (apr_atomic_read32(&vm->ending) != MODRB_ENDING_NONE) {
        apr_snprintf(what, sizeof(what),
                     "the app ended the Ruby VM again (%s) while it was "
                     "stopping",
                     kind);
        modrb_absorb(vm, what, 1);
        return;
    }

    failed = modrb_abort_record(vm->s, &n);

    if (failed) {
        apr_snprintf(what, sizeof(what),
                     "the app ended the Ruby VM (%s; abort %d in %d s, over "
                     "the limit of %d)",
                     kind, n, MODRB_ABORT_WINDOW_SEC, MODRB_ABORT_MAX);
    } else if (n > 0) {
        apr_snprintf(what, sizeof(what),
                     "the app ended the Ruby VM (%s; abort %d of at most %d "
                     "in %d s); restarting the child",
                     kind, n, MODRB_ABORT_MAX, MODRB_ABORT_WINDOW_SEC);
    } else {
        /* Not counted: this child's generation is no longer current. */
        apr_snprintf(what, sizeof(what),
                     "the app ended the Ruby VM (%s); restarting the child",
                     kind);
    }

    modrb_absorb(vm, what, 1);

    if (failed) {
        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                        "mod_rb: the app aborted %d times in %d s; serving 503 "
                        "until httpd is restarted",
                        n, MODRB_ABORT_WINDOW_SEC);
    }

    apr_atomic_set32(&vm->ending,
                     failed ? MODRB_ENDING_FAILED : MODRB_ENDING_RESTART);
    apr_atomic_set32(&vm->stopping, 1);
    apr_thread_mutex_lock(vm->sup_mutex);
    vm->stop_by = apr_time_now() + apr_time_from_sec(MODRB_VM_STOP_SEC);
    apr_thread_mutex_unlock(vm->sup_mutex);
    if (!failed) {
        modrb_abort_begun(vm->s); /* findings 55 and 56 */
    }
    modrb_vm_drain(vm, MODRB_HTTP_SERVICE_UNAVAILABLE);
    apr_queue_term(vm->queue);
}

/*
 * Start a worker thread in slot w (VM thread, GVL held, no mod_rb mutex).
 * On failure no thread exists, the slot stays wherever the caller keeps it,
 * and retry_at is set, so a pending slot always has a time to try again.
 * The first failure is logged, then at most one line per window.
 */
static int modrb_start_worker(modrb_vm_t *vm, modrb_sup_t *sup,
                              modrb_worker_t *w, VALUE list) {
    int state = 0;
    VALUE t;
    apr_time_t now;

    w->pop_rc = MODRB_POP_INTERRUPTED;
    w->current = NULL;
    w->exit_reason = NULL;

    t = rb_protect(modrb_create_body, (VALUE)w, &state);

    if (state == 0) {
        rb_ary_store(list, w->index, t);
        sup->live++;
        return 1;
    }

    now = apr_time_now();
    sup->retry_at = now + MODRB_WAIT_TICK;

    if (sup->fail_logged == 0 ||
        now - sup->fail_logged >= apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC)) {
        char what[160];

        apr_snprintf(what, sizeof(what),
                     "could not start worker %d (%d more failed start(s) "
                     "not logged); retrying every second",
                     w->index, sup->fail_suppressed);
        modrb_absorb(vm, what, 1);
        sup->fail_logged = now;
        sup->fail_suppressed = 0;
    } else {
        modrb_absorb(vm, NULL, 0);
        sup->fail_suppressed++;
    }

    return 0;
}

/*
 * The VM thread after startup: replaces dead workers instead of joining
 * them (Thread#join would re-raise a worker's exception here). GVL held
 * except inside modrb_sup_wait. Past MODRB_RESPAWN_MAX replacements in the
 * window, replacement waits until the window allows it; while no worker is
 * alive, no_workers is set and requests get 503 at once. Returns once
 * stopping is set and every worker has exited.
 *
 * Exceptions raised into this thread (Thread.main.raise, a thread's
 * SystemExit forwarded to the main thread, abort_on_exception) can only
 * arrive inside the two protected calls, the wait and starting a thread;
 * everything else here is C. modrb_vm_aborted decides (finding 33): with
 * RubyAppAbort restart the VM stops and the child is replaced, with ignore
 * they are logged and ignored. All state is in *sup, outside the
 * protected calls, so none is lost when one of them ends early.
 */
static void modrb_supervise(modrb_vm_t *vm, modrb_sup_t *sup, VALUE list) {
    for (;;) {
        int stopping = apr_atomic_read32(&vm->stopping) != 0;
        int state = 0;
        apr_time_t now;
        int i;

        if (stopping) {
            sup->pending_n = 0;

            if (sup->live == 0) {
                break;
            }
        }

        now = apr_time_now();

        if (!stopping) {
            /* Start what the retry time and the rate allow. A slot leaves
             * pending only once its thread exists. */
            while (sup->pending_n > 0 && now >= sup->retry_at &&
                   modrb_start_allowed(sup->starts, now)) {
                modrb_worker_t *w = sup->pending[0];

                if (!modrb_start_worker(vm, sup, w, list)) {
                    break; /* stays at the head; retry_at is set */
                }

                for (i = 1; i < sup->pending_n; i++) {
                    sup->pending[i - 1] = sup->pending[i];
                }
                sup->pending_n--;
                modrb_start_record(sup->starts, now);

                modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                                "mod_rb: started a replacement for worker %d",
                                w->index);
            }

            if (sup->pending_n > 0 && !modrb_start_allowed(sup->starts, now) &&
                (sup->deferred_logged == 0 ||
                 now - sup->deferred_logged >=
                     apr_time_from_sec(MODRB_RESPAWN_WINDOW_SEC))) {
                modrb_log_error(
                    MODRB_LOG_MARK, MODRB_LOG_CRIT, 0, vm->s,
                    "mod_rb: replacing %d Ruby worker(s) deferred: "
                    "%d replacements in %d s; next in %d s",
                    sup->pending_n, MODRB_RESPAWN_MAX, MODRB_RESPAWN_WINDOW_SEC,
                    (int)apr_time_sec(modrb_next_start(sup->starts) - now));
                sup->deferred_logged = now;
            }

            if (sup->live == 0 && !apr_atomic_read32(&vm->no_workers)) {
                apr_atomic_set32(&vm->no_workers, 1);
                modrb_log_error(
                    MODRB_LOG_MARK, MODRB_LOG_CRIT, 0, vm->s,
                    "mod_rb: no live Ruby workers; requests get 503 "
                    "until one is started");
                modrb_vm_drain(vm, MODRB_HTTP_SERVICE_UNAVAILABLE);
            }

            if (sup->live > 0 && apr_atomic_read32(&vm->no_workers)) {
                apr_atomic_set32(&vm->no_workers, 0);
                modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                                "mod_rb: Ruby workers available again");
                /* The refusals counted since the last such line. */
                modrb_refusals_flush(vm->s, MODRB_REFUSE_NO_WORKERS,
                                     "while no Ruby worker was alive");
            }
        }

        /* A deadline of 0 means only "nothing pending" (or stopping). With a
         * slot pending, wake when it may be tried: at the retry time if the
         * rate allows a start now, else when the window frees. */
        sup->sw.deadline = 0;

        if (!stopping && sup->pending_n > 0) {
            apr_time_t at = modrb_start_allowed(sup->starts, now)
                                ? sup->retry_at
                                : modrb_next_start(sup->starts);

            /* Defensive: at is normally in the future here (a failed start
             * sets retry_at ahead; a closed window ends later). If not, wake
             * at once rather than ever passing 0 (wait for an exit only). */
            sup->sw.deadline = at > now ? at : now + 1;
        }

        sup->sw.n = 0;
        rb_protect(modrb_sup_wait_body, (VALUE)sup, &state);

        if (state) {
            modrb_vm_aborted(vm, "while waiting");
        }

        /* Runs whether or not the wait ended in an exception. */
        modrb_deadlines_enforce(vm, &sup->sw, list);

        stopping = apr_atomic_read32(&vm->stopping) != 0;

        for (i = 0; i < sup->sw.n; i++) {
            sup->live--;

            if (!stopping) {
                sup->pending[sup->pending_n++] = sup->sw.batch[i];
            }
        }

        sup->sw.n = 0;
    }
}

static void *APR_THREAD_FUNC modrb_vm_main(apr_thread_t *thread, void *data) {
    modrb_vm_t *vm = data;

    static char *argv_storage[] = {"mod_rb", NULL};
    int argc = 1;
    char **argv = argv_storage;

#ifndef WIN32
    /* Threads Ruby creates inside ruby_init inherit this (finding 17). */
    modrb_sig_block_self();
#endif

    /* Finding 18: before ruby_init, so Ruby's handlers chain to it after
     * their report. */
    modrb_crash_guard_thread();

    ruby_sysinit(&argc, &argv);
    {
        RUBY_INIT_STACK;

#ifndef WIN32
        modrb_sig_record_into(modrb_sig_record.before);
#endif

        ruby_init();

#ifndef WIN32
        modrb_sig_record_into(modrb_sig_record.after);
        modrb_sig_give_back_startup(vm);
        /* Init_signal has just emptied this thread's mask, and every worker
         * inherits it. A process signal is then forwarded to the main
         * thread by mod_rb's trampoline (finding 25), but blocking keeps it
         * off Ruby threads (no EINTR, no forwarding hop) (finding 17). */
        modrb_sig_block_self();
#endif

        {
            static char *opt_argv[] = {"mod_rb", "-e", "", NULL};
            int opt_argc = 3;
            void *node = ruby_options(opt_argc, opt_argv);
            int state = 0;

            if (!ruby_executable_node(node, &state)) {
                modrb_log_error(
                    MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                    "mod_rb: ruby_options returned no executable node"
                    " (state %d)",
                    state);
            } else {
                state = ruby_exec_node(node);

                if (state) {
                    modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                                    "mod_rb: ruby_startup failed (state  %d)",
                                    state);
                }
            }
        }

        /* stringio and timeout are required after the app loads
         * (modrb_require_libs), not here: see there.
         *
         * Windows only: elsewhere these lines would put Ruby's handler over
         * prefork's just_die ("DEFAULT" means Ruby's handler, signal.c:1239),
         * and the signals are handled by modrb_sig_restore (finding 17). */
#ifdef WIN32
        {
            int state = 0;

            rb_eval_string_protect("Signal.trap('INT', 'DEFAULT')\n"
                                   "Signal.trap('TERM', 'DEFAULT')\n",
                                   &state);

            if (state) {
                modrb_log_error(
                    MODRB_LOG_MARK, MODRB_LOG_WARNING, 0, vm->s,
                    "mod_rb: could not restore default signal handlers");
                rb_set_errinfo(Qnil);
            }
        }
#endif /* ifdef WIN32 */
        /* Finding 29: stdout may be a pipe to the error log now (output.c),
         * and Ruby buffers an IO that isn't a tty; Logger doesn't set sync
         * on an IO it is given (log_device.rb:78-90), nor does Rails. */
        {
            int state = 0;

            rb_eval_string_protect("STDOUT.sync = true\n"
                                   "STDERR.sync = true\n",
                                   &state);

            if (state) {
                modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_WARNING, 0, vm->s,
                                "mod_rb: could not set STDOUT.sync");
                rb_set_errinfo(Qnil);
            }
        }
        modrb_rack_init();
#ifdef WIN32
        SetConsoleCtrlHandler(modrb_console_handler, TRUE);
#endif /* ifdef WIN32 */

        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                        "mod_rb: %s", ruby_description);

        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                        "mod_rb: app path: %s",
                        vm->app_path ? vm->app_path : "(none)");
        if (vm->app_path == NULL) {
            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                            "mod_rb: no RubyApp configured");
        } else {
            int state = 0;
            VALUE app = rb_protect(modrb_load_app, (VALUE)vm, &state);

            if (state) {
                modrb_log_exception(vm->s, "loading app");
            } else if (!rb_respond_to(app, rb_intern("call"))) {
                modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                                "mod_rb: %s did not evaluate to an object "
                                "responding to #call",
                                vm->app_path);
            } else {
                /* After the app, so they resolve inside its bundle. */
                rb_protect(modrb_require_libs, Qnil, &state);

                if (state) {
                    modrb_log_exception(vm->s,
                                        "loading app (stringio/timeout)");
                } else {
                    modrb_app = app;
                    rb_gc_register_address(&modrb_app);
                    vm->app_loaded = 1;
                    modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                                    "mod_rb: loaded app from %s", vm->app_path);
                }
            }
        }

#ifndef WIN32
        /* Before any worker exists; whether or not the app loaded. Block
         * again too: an app load that ran a process (Bundler, Rails) has
         * emptied this thread's mask (see modrb_worker_loop), and the
         * workers inherit it. */
        modrb_sig_give_back_app(vm);
        modrb_sig_block_self();
#endif

        {
            int n = vm->threads;
            modrb_worker_t *workers =
                apr_pcalloc(vm->pool, sizeof(*workers) * n);
            VALUE list = rb_ary_new_capa(n);
            modrb_sup_t sup;
            int i;

            memset(&sup, 0, sizeof(sup));
            sup.pending = apr_pcalloc(vm->pool, sizeof(*sup.pending) * n);
            sup.sw.vm = vm;
            sup.sw.batch = apr_pcalloc(vm->pool, sizeof(*sup.sw.batch) * n);
            sup.sw.workers = workers;
            sup.sw.n_workers = n;

            for (i = 0; i < n; i++) {
                workers[i].vm = vm;
                workers[i].index = i;
                rb_ary_store(list, i, Qnil);
            }

            /* A slot whose first start fails goes to pending, with
             * retry_at set, and the supervisor retries it. */
            for (i = 0; i < n; i++) {
                if (!modrb_start_worker(vm, &sup, &workers[i], list)) {
                    sup.pending[sup.pending_n++] = &workers[i];
                }
            }

            modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                            "mod_rb: %d worker threads", sup.live);

            if (sup.live < n) {
                modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_ERR, 0, vm->s,
                                "mod_rb: only %d of %d worker threads started; "
                                "retrying the rest",
                                sup.live, n);
            }

            apr_thread_mutex_lock(vm->mutex);
            vm->ready = 1;
            apr_thread_cond_broadcast(vm->cond);
            apr_thread_mutex_unlock(vm->mutex);

            modrb_supervise(vm, &sup, list);

            RB_GC_GUARD(list);
        }

        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                        "mod_rb: shutting down Ruby VM");

#ifndef WIN32
        modrb_sig_give_back_end(vm, 0);
#endif
        ruby_cleanup(0);
#ifndef WIN32
        modrb_sig_give_back_end(vm, 1);
#endif

        modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, vm->s,
                        "mod_rb: VM thread stopped");
    }

    apr_thread_mutex_lock(vm->sup_mutex);
    vm->ended = 1;
    apr_thread_cond_broadcast(vm->ended_cond);
    apr_thread_mutex_unlock(vm->sup_mutex);

    /* Finding 33: the app ended the VM and may restart. Plain C from here;
     * on worker/event this doesn't return. */
    if (apr_atomic_read32(&vm->ending) == MODRB_ENDING_RESTART) {
        modrb_abort_recycle(vm->s, vm->pool);
    }

    apr_thread_exit(thread, APR_SUCCESS);
    return NULL;
}

/*
 * Finding 56: has the VM stopped, or does it by stop_by? An at_exit that never
 * returns, or a request that can't be interrupted, would hold the process's end
 * up for ever. On sup_mutex, not vm->mutex: under prefork this can run in a
 * signal handler that interrupted modrb_vm_start's wait.
 */
static int modrb_vm_ended(modrb_vm_t *vm) {
    apr_time_t now;
    int ended;

    apr_thread_mutex_lock(vm->sup_mutex);
    if (vm->stop_by == 0) {
        vm->stop_by = apr_time_now() + apr_time_from_sec(MODRB_VM_STOP_SEC);
    }
    while (!vm->ended && (now = apr_time_now()) < vm->stop_by) {
        apr_thread_cond_timedwait(vm->ended_cond, vm->sup_mutex,
                                  vm->stop_by - now);
    }
    ended = vm->ended;
    apr_thread_mutex_unlock(vm->sup_mutex);

    return ended;
}

static apr_status_t modrb_vm_stop(void *data) {
    modrb_vm_t *vm = data;
    apr_status_t rv;

    apr_atomic_set32(&vm->stopping, 1);
    /* A supervisor sleeping until the replacement window frees must not
     * hold shutdown up: wake it so it sees stopping. */
    modrb_sup_unblock(vm);
    modrb_vm_drain(vm, MODRB_HTTP_SERVICE_UNAVAILABLE);
    apr_queue_term(vm->queue);

    if (vm->thread != NULL) {
        if (!modrb_vm_ended(vm)) {
            modrb_vm_stuck(vm->s); /* httpd's child ends here */
        }
        apr_thread_join(&rv, vm->thread);
    }

    /* No refusal count is lost: log what is still pending (finding 16). */
    modrb_refusals_flush_all(vm->s);

    return APR_SUCCESS;
}

void modrb_vm_start(apr_pool_t *p, modrb_srv_t *s, const char *app_path,
                    int app_kind, int threads, int app_abort) {
    modrb_vm_t *vm = apr_pcalloc(p, sizeof(*vm));
    int depth = 0;

    vm->s = s;
    vm->app_abort = app_abort;
    vm->pool = p;
    vm->threads = threads > 0 ? threads : MODRB_THREADS_DEFAULT;
    vm->app_path = app_path;
    vm->app_kind = app_kind;

    apr_thread_mutex_create(&vm->mutex, APR_THREAD_MUTEX_DEFAULT, p);
    apr_thread_cond_create(&vm->cond, p);
    apr_thread_mutex_create(&vm->sup_mutex, APR_THREAD_MUTEX_DEFAULT, p);
    apr_thread_cond_create(&vm->sup_cond, p);
    apr_thread_cond_create(&vm->ended_cond, p);
    /* Each live worker exits at most once before the supervisor collects
     * it, so RubyThreads entries are enough. */
    vm->exited = apr_pcalloc(p, sizeof(*vm->exited) * vm->threads);
    depth = modrb_host_max_threads();
    if (depth < 1) {
        depth = MODRB_QUEUE_FALLBACK;
    }

    modrb_log_error(MODRB_LOG_MARK, MODRB_LOG_NOTICE, 0, s,
                    "mod_rb: queue depth %d", depth);

    apr_queue_create(&vm->queue, depth, p);

    /* Stop and join the VM thread before APR destroys pchild's subpools,
     * one of which is that thread's own pool: as an ordinary cleanup it ran
     * after them, so apr_thread_exit destroyed the pool a second time
     * (finding 23). Registered before the thread starts, so a stop during
     * the app load (prefork's just_die on the main thread) still stops the
     * VM in order (finding 17); the supervisor starts with stopping set. */
    apr_pool_pre_cleanup_register(p, vm, modrb_vm_stop);

    if (apr_thread_create(&vm->thread, NULL, modrb_vm_main, vm, p) !=
        APR_SUCCESS) {
        vm->thread = NULL;
    }

    apr_thread_mutex_lock(vm->mutex);
    while (!vm->ready) {
        apr_thread_cond_wait(vm->cond, vm->mutex);
    }
    apr_thread_mutex_unlock(vm->mutex);

    modrb_vm_set(vm);
}
