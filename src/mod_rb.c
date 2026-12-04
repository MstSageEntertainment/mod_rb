/* mod_rb - run Rack applications in-process in Apache. */

#include "mod_rb.h"

#ifdef _WIN32
#include <windows.h> /* MultiByteToWideChar, SecureZeroMemory */
#endif
#include <errno.h>  /* EILSEQ, errno */
#include <stddef.h> /* offsetof */
#include <stdlib.h> /* _wputenv_s, setenv, free */
#include <string.h> /* strstr, strpbrk */

/*
 * The mount is set by RubyHandler On (modrb_set_handler), not here: every
 * section that uses any mod_rb directive gets a config, and taking its path
 * as the mount let a nested <Location> with only RubyTimeout move
 * SCRIPT_NAME.
 */
static void *modrb_create_dir_cfg(apr_pool_t *p, char *dir) {
    modrb_dir_cfg_t *cfg = apr_pcalloc(p, sizeof(*cfg));
    cfg->enabled = -1;
    cfg->timeout = -1;
    cfg->idle_timeout = -1;

    return cfg;
}

static void *modrb_merge_dir_cfg(apr_pool_t *p, void *basev, void *addv) {
    modrb_dir_cfg_t *base = basev;
    modrb_dir_cfg_t *add = addv;
    modrb_dir_cfg_t *merged = apr_pcalloc(p, sizeof(*merged));

    merged->mount = add->mount != NULL ? add->mount : base->mount;
    merged->enabled = add->enabled != -1 ? add->enabled : base->enabled;
    merged->timeout = add->timeout >= 0 ? add->timeout : base->timeout;
    merged->idle_timeout =
        add->idle_timeout >= 0 ? add->idle_timeout : base->idle_timeout;

    return merged;
}

static void *modrb_create_srv_cfg(apr_pool_t *p, server_rec *s) {
    return apr_pcalloc(p, sizeof(modrb_srv_cfg_t));
}

static const char *modrb_set_app(cmd_parms *cmd, void *dummy,
                                 const char *path) {
    modrb_srv_cfg_t *cfg;
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);

    if (err != NULL) {
        return err;
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    cfg->app_path = ap_server_root_relative(cmd->pool, path);
    if (cfg->app_path == NULL) {
        return apr_pstrcat(cmd->pool, "RubyApp: invalid path ", path, NULL);
    }

    /* Rack's own rule (Rack::Builder.parse_file): exactly ".ru". */
    {
        apr_size_t n = strlen(cfg->app_path);

        cfg->app_kind = n >= 3 && strcmp(cfg->app_path + n - 3, ".ru") == 0
                            ? MODRB_APP_RACKUP
                            : MODRB_APP_RUBY;
    }

    return NULL;
}

/*
 * The Rack mount for a RubyHandler On: the path of the nearest enclosing
 * <Location>, walking up through containers that aren't path sections
 * (<If>, <Limit>, <IfModule>...). The path is read from the <Location>
 * node's own arguments, as urlsection reads them, because inside <If>
 * cmd->path is the dummy "*If". A regex <Location ~>, <LocationMatch>, a
 * filesystem section, <Proxy> or <VirtualHost> found first gives no mount.
 */
static const char *modrb_location_mount(cmd_parms *cmd) {
    static const char *const stops[] = {
        "<LocationMatch", "<Directory", "<DirectoryMatch",
        "<Files",         "<FilesMatch", "<Proxy",
        "<ProxyMatch",    "<VirtualHost", NULL};
    const ap_directive_t *d;

    for (d = cmd->directive->parent; d != NULL; d = d->parent) {
        const char *const *stop;

        if (strcasecmp(d->directive, "<Location") == 0) {
            const char *endp = ap_strrchr_c(d->args, '>');
            const char *args;
            char *path;
            apr_size_t n;

            if (endp == NULL) {
                return NULL;
            }

            args = apr_pstrmemdup(cmd->temp_pool, d->args, endp - d->args);
            path = ap_getword_conf(cmd->pool, &args);

            /* "~" (a regex Location) or anything that isn't a URL path */
            if (path[0] != '/') {
                return NULL;
            }

            n = strlen(path);

            while (n > 1 && path[n - 1] == '/') {
                path[--n] = '\0';
            }

            return n > 1 ? path : NULL;
        }

        for (stop = stops; *stop != NULL; stop++) {
            if (strcasecmp(d->directive, *stop) == 0) {
                return NULL;
            }
        }
    }

    return NULL;
}

static const char *modrb_set_handler(cmd_parms *cmd, void *dcfg, int flag) {
    modrb_dir_cfg_t *cfg = dcfg;

    cfg->enabled = flag ? 1 : 0;

    if (flag) {
        cfg->mount = modrb_location_mount(cmd);
    }

    return NULL;
}

static const char *modrb_set_timeout(cmd_parms *cmd, void *dcfg,
                                     const char *arg) {
    modrb_dir_cfg_t *cfg = dcfg;
    char *end;
    long n = strtol(arg, &end, 10);

    if (*end != '\0' || n < 0 || n > 86400) {
        return "RubyTimeout: expected a whole number of seconds, 0 to disable";
    }

    cfg->timeout = (int)n;

    return NULL;
}

/* RubyIdleTimeout: once the response has started, the longest the app may
 * go without producing more of the body. Unset: RubyTimeout's value. */
static const char *modrb_set_idle_timeout(cmd_parms *cmd, void *dcfg,
                                          const char *arg) {
    modrb_dir_cfg_t *cfg = dcfg;
    char *end;
    long n = strtol(arg, &end, 10);

    if (*end != '\0' || n < 0 || n > 86400) {
        return "RubyIdleTimeout: expected a whole number of seconds, 0 to "
               "disable";
    }

    cfg->idle_timeout = (int)n;

    return NULL;
}

static const char *modrb_set_threads(cmd_parms *cmd, void *dummy,
                                     const char *arg) {
    modrb_srv_cfg_t *cfg;
    char *end;
    long n;
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);

    if (err != NULL) {
        return err;
    }

    n = strtol(arg, &end, 10);

    if (*end != '\0' || n < 1 || n > MODRB_THREADS_MAX) {
        return apr_psprintf(cmd->pool,
                            "RubyThreads: expected a whole number from 1 to %d",
                            MODRB_THREADS_MAX);
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);
    cfg->threads = (int)n;

    return NULL;
}

/*
 * RubyEnv and RubyPassEnv: environment variables set in the child before
 * the Ruby VM starts (modrb_env_apply). Server config only: ENV belongs to
 * the whole process, so a per-vhost value could not be honoured.
 *
 * Values may be secrets. They are never logged and never put into an error
 * message; names and file:line are.
 */
static int modrb_env_name_eq(const char *a, const char *b) {
#ifdef _WIN32
    return strcasecmp(a, b) == 0; /* Path and PATH are one variable */
#else
    return strcmp(a, b) == 0;
#endif
}

static const char *modrb_env_add(cmd_parms *cmd, const char *name,
                                 const char *value) {
    modrb_srv_cfg_t *cfg =
        ap_get_module_config(cmd->server->module_config, &rb_module);
    const char *what = cmd->cmd->name;
    modrb_env_t *e;
    int i;

    if (*name == '\0' || ap_strchr_c(name, '=') != NULL) {
        return apr_psprintf(cmd->pool,
                            "%s: the name must be non-empty and contain no '='",
                            what);
    }

    if (*value == '\0') {
        return apr_psprintf(cmd->pool,
                            "%s %s: empty value (an environment variable "
                            "cannot be empty on Windows)",
                            what, name);
    }

    if (cfg->env == NULL) {
        cfg->env = apr_array_make(cmd->pool, 8, sizeof(modrb_env_t));
    }

    for (i = 0; i < cfg->env->nelts; i++) {
        const modrb_env_t *prev = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);

        if (modrb_env_name_eq(prev->name, name)) {
            return apr_psprintf(cmd->pool,
                                "%s %s: already set by %s %s at %s:%d", what,
                                name, prev->directive, prev->name, prev->file,
                                prev->line);
        }
    }

    e = apr_array_push(cfg->env);
    e->name = apr_pstrdup(cmd->pool, name);
    e->value = apr_pstrdup(cmd->pool, value);
    e->directive = what;
    e->file = cmd->directive != NULL ? cmd->directive->filename : "?";
    e->line = cmd->directive != NULL ? cmd->directive->line_num : 0;

    return NULL;
}

/*
 * RubyEnv NAME VALUE. httpd expands ${...} over the whole config line
 * before splitting it into arguments (config.c, ap_resolve_env), and leaves
 * an undefined ${X} in place (after logging AH00111 with its name). So a
 * value still holding "${...}" was not resolved; it is refused rather than
 * passed on literally. The message says nothing about the value.
 */
static const char *modrb_set_env(cmd_parms *cmd, void *dummy,
                                 const char *name, const char *value) {
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);
    const char *open;

    if (err != NULL) {
        return err;
    }

    open = strstr(value, "${");
    if (open != NULL && ap_strchr_c(open + 2, '}') != NULL) {
        return apr_psprintf(cmd->pool,
                            "RubyEnv %s: the value still contains ${...} "
                            "after expansion (an undefined Define or "
                            "environment variable? httpd names it in AH00111)",
                            name);
    }

    return modrb_env_add(cmd, name, value);
}

/*
 * RubyPassEnv NAME [SOURCE]: NAME gets the value of ${SOURCE} (SOURCE
 * defaults to NAME), looked up by httpd itself: a Define (including those
 * mod_dotenv makes), else httpd's own environment. The value never passes
 * through the config line, so spaces, quotes and backslashes survive and no
 * config dump shows it.
 */
static const char *modrb_pass_env(cmd_parms *cmd, void *dummy,
                                  const char *name, const char *source) {
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);
    const char *ref;
    const char *value;

    if (err != NULL) {
        return err;
    }

    if (source == NULL) {
        source = name;
    }

    if (*source == '\0' || strpbrk(source, ":{}$") != NULL) {
        return apr_psprintf(cmd->pool,
                            "RubyPassEnv %s: the source name must be "
                            "non-empty and contain no ':', '{', '}' or '$'",
                            name);
    }

    ref = apr_pstrcat(cmd->temp_pool, "${", source, "}", NULL);
    value = ap_resolve_env(cmd->temp_pool, ref);

    if (value == NULL || strcmp(value, ref) == 0) {
        return apr_psprintf(cmd->pool,
                            "RubyPassEnv %s: %s is not defined (no Define "
                            "and no variable in httpd's environment)",
                            name, source);
    }

    return modrb_env_add(cmd, name, value);
}

/*
 * RubyAppDir <dir>: the working directory for the child, set in child_init
 * before the Ruby VM starts (modrb_app_dir_apply). Without it mod_rb leaves
 * the working directory alone: the service's child runs in httpd's install
 * directory (mpm_winnt.c sets it), a console child in its launch directory.
 * The working directory belongs to the whole process, so this reaches every
 * module in the child; server config only, as with RubyEnv. A relative path
 * resolves against ServerRoot, like every httpd path.
 */
static const char *modrb_set_app_dir(cmd_parms *cmd, void *dummy,
                                     const char *arg) {
    modrb_srv_cfg_t *cfg;
    apr_finfo_t finfo;
    apr_status_t rv;
    const char *dir;
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);

    if (err != NULL) {
        return err;
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    if (cfg->app_dir != NULL) {
        return apr_psprintf(cmd->pool, "RubyAppDir: already set at %s:%d",
                            cfg->app_dir_file, cfg->app_dir_line);
    }

    dir = ap_server_root_relative(cmd->pool, arg);
    if (dir == NULL) {
        return apr_pstrcat(cmd->pool, "RubyAppDir: invalid path ", arg, NULL);
    }

    rv = apr_stat(&finfo, dir, APR_FINFO_TYPE, cmd->temp_pool);
    if (rv != APR_SUCCESS) {
        return apr_psprintf(cmd->pool, "RubyAppDir: %s does not exist (%pm)",
                            dir, &rv);
    }

    if (finfo.filetype != APR_DIR) {
        return apr_psprintf(cmd->pool, "RubyAppDir: %s is not a directory",
                            dir);
    }

    cfg->app_dir = dir;
    cfg->app_dir_file = cmd->directive != NULL ? cmd->directive->filename : "?";
    cfg->app_dir_line = cmd->directive != NULL ? cmd->directive->line_num : 0;

    return NULL;
}

static const command_rec modrb_cmds[] = {
    AP_INIT_FLAG("RubyHandler", modrb_set_handler, NULL, ACCESS_CONF,
                 "On to serve this location with the Ruby application"),
    AP_INIT_TAKE1("RubyTimeout", modrb_set_timeout, NULL, ACCESS_CONF,
                  "Seconds from a request's arrival to the start of its "
                  "response, 0 to disable"),
    AP_INIT_TAKE1("RubyIdleTimeout", modrb_set_idle_timeout, NULL, ACCESS_CONF,
                  "Seconds the application may go without producing more of "
                  "a started response (default RubyTimeout), 0 to disable"),
    AP_INIT_TAKE1("RubyApp", modrb_set_app, NULL, RSRC_CONF,
                  "Path to a Ruby file that evaluates to a Rack application"),
    AP_INIT_TAKE1("RubyThreads", modrb_set_threads, NULL, RSRC_CONF,
                  "Number of Ruby worker threads per child, 1 to 256"),
    AP_INIT_TAKE2("RubyEnv", modrb_set_env, NULL, RSRC_CONF,
                  "Environment variable NAME VALUE for the Ruby VM's process"),
    AP_INIT_TAKE12("RubyPassEnv", modrb_pass_env, NULL, RSRC_CONF,
                   "Environment variable NAME for the Ruby VM's process, from "
                   "the Define or httpd environment variable SOURCE "
                   "(default NAME)"),
    AP_INIT_TAKE1("RubyAppDir", modrb_set_app_dir, NULL, RSRC_CONF,
                  "Working directory for the child process running the Ruby "
                  "app (absolute, or relative to ServerRoot)"),
    {NULL}};

/*
 * Set one variable in this process's environment. On Windows through the
 * CRT's _wputenv_s, as Ruby's own ENV[]= does (hash.c ruby_setenv): it
 * updates both the CRT's copy and the Win32 block, which Ruby reads
 * (win32.c w32_getenv) and child processes inherit. httpd, Ruby and the
 * other modules share one CRT, so the variable is visible process-wide.
 */
static int modrb_env_set(apr_pool_t *p, const char *name, const char *value) {
#ifdef _WIN32
    int nlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1,
                                   NULL, 0);
    int vlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                                   NULL, 0);
    wchar_t *wname;
    wchar_t *wvalue;
    int rc;

    if (nlen == 0 || vlen == 0) {
        return EILSEQ; /* not valid UTF-8 */
    }

    wname = apr_palloc(p, nlen * sizeof(wchar_t));
    wvalue = apr_palloc(p, vlen * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, nlen);
    MultiByteToWideChar(CP_UTF8, 0, value, -1, wvalue, vlen);

    rc = _wputenv_s(wname, wvalue);
    /* Clears only this temporary UTF-16 copy. The value itself stays in
     * cfg->env and in the process environment (where the app reads it). */
    SecureZeroMemory(wvalue, vlen * sizeof(wchar_t));

    return rc;
#else
    return setenv(name, value, 1) == 0 ? 0 : errno;
#endif
}

/*
 * Apply RubyEnv/RubyPassEnv in the child, before the Ruby VM starts: before
 * ruby_sysinit (Ruby's init_env only fills HOME, USER, TMPDIR when missing),
 * ruby_options (RUBYOPT, RUBYLIB) and the app load (BUNDLE_GEMFILE,
 * RAILS_ENV). The parent process never runs child_init. Logs names only.
 * Returns 0 if any variable could not be set.
 */
static int modrb_env_apply(apr_pool_t *p, server_rec *s,
                           const modrb_srv_cfg_t *cfg) {
    const char *names = NULL;
    int ok = 1;
    int i;

    if (cfg->env == NULL || cfg->env->nelts == 0) {
        return 1;
    }

    for (i = 0; i < cfg->env->nelts; i++) {
        const modrb_env_t *e = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);
        int rc = modrb_env_set(p, e->name, e->value);

        if (rc != 0) {
            ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                         "mod_rb: %s %s (%s:%d) could not be set (error %d%s)",
                         e->directive, e->name, e->file, e->line, rc,
                         rc == EILSEQ ? ", not valid UTF-8" : "");
            ok = 0;
            continue;
        }

        names = names == NULL ? e->name
                              : apr_pstrcat(p, names, ", ", e->name, NULL);
    }

    if (names != NULL) {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb: environment set: %s", names);
    }

    return ok;
}

/*
 * Apply RubyAppDir in the child: after RubyEnv, before the VM thread starts,
 * so every Ruby step (ruby_options, relative RUBYLIB entries, the app load)
 * sees it. child_init runs before mpm_winnt creates the child's worker
 * threads, so no request thread exists yet. Modules whose own startup ran
 * earlier keep what they read then (PHP reads the directory once, in
 * post_config). Returns 0 if the directory could not be set.
 */
static int modrb_app_dir_apply(apr_pool_t *p, server_rec *s,
                               const modrb_srv_cfg_t *cfg) {
    apr_status_t rv;

    if (cfg->app_dir == NULL) {
        return 1;
    }

    rv = apr_filepath_set(cfg->app_dir, p);
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                     "mod_rb: RubyAppDir %s (%s:%d) could not be set",
                     cfg->app_dir, cfg->app_dir_file, cfg->app_dir_line);
        return 0;
    }

    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                 "mod_rb: working directory set to %s (RubyAppDir)",
                 cfg->app_dir);

    return 1;
}

#ifndef _WIN32
#include <signal.h>
#include <pthread.h>

/*
 * The signal trampoline (finding 25). A Ruby thread can end up with httpd's
 * signals unblocked (Ruby's vfork path empties the caller's mask), and
 * under prefork a process-directed SIGTERM run there as just_die joins the
 * VM thread, which waits for that Ruby thread: a deadlock. So for each
 * signal of the set that has a handler function when mod_rb's child_init
 * runs (the MPM's, or a module's whose child_init ran earlier), mod_rb
 * keeps that handler and installs this trampoline in its place: on the
 * main thread it runs the saved handler; on any other thread only a signal
 * aimed at that thread on purpose (si_code SI_TKILL: tgkill, tkill,
 * pthread_kill) runs it there, and every other one is sent on to the main
 * thread, where it stays pending until that thread can take it. Process-
 * wide signals come with several codes on Linux 6.18: SI_USER from kill()
 * (signal.c:3939), SI_KERNEL from alarm()/setitimer(ITIMER_REAL) and a
 * terminal's Ctrl+C (SEND_SIG_PRIV, signal.c:1105-1109; itimer.c:182;
 * n_tty.c:1055), SI_TIMER from a POSIX timer (posix-timers.c:530), SI_QUEUE
 * from sigqueue. A SIGEV_THREAD_ID timer is thread-directed but also SI_TIMER
 * (posix-timers.c:524-525), so it is forwarded too: Linux-only, rare, and
 * running on the main thread is the safer default.
 *
 * Installed here, on the main thread, before the VM thread exists: no other
 * thread of this child can change a handler in between, and a module whose
 * child_init runs later simply replaces the trampoline (it wins, as it
 * would without mod_rb). ruby_init keeps the trampolines (it replaces only
 * SIG_DFL handlers, signal.c:1458).
 *
 * Async-signal-safety: only pthread_self and pthread_kill (listed in
 * signal-safety(7) since POSIX.1-2008 TC1), reads of data written before
 * the handler was installed, the saved handler itself (it was going to run
 * in signal context anyway), and errno saved and restored. pthread_equal is
 * not on that list; it is a value comparison in glibc, and the alternative,
 * a thread-local "main thread" flag, is worse in a dlopen'd module, where
 * reading it can go through __tls_get_addr.
 */
static const int modrb_tramp_sigs[] = {SIGINT,  SIGHUP,  SIGQUIT, SIGTERM,
                                       SIGALRM, SIGUSR1, SIGUSR2, SIGWINCH};
static const char *const modrb_tramp_names[] = {
    "INT", "HUP", "QUIT", "TERM", "ALRM", "USR1", "USR2", "WINCH"};
#define MODRB_TRAMP_N                                                          \
    ((int)(sizeof(modrb_tramp_sigs) / sizeof(modrb_tramp_sigs[0])))

static struct sigaction modrb_tramp_saved[MODRB_TRAMP_N];
static pthread_t modrb_tramp_main;

static void modrb_tramp(int sig, siginfo_t *si, void *uc) {
    int saved_errno = errno;
    int i;

    for (i = 0; i < MODRB_TRAMP_N; i++) {
        if (modrb_tramp_sigs[i] == sig) {
            break;
        }
    }

    if (i < MODRB_TRAMP_N) {
        const struct sigaction *sa = &modrb_tramp_saved[i];

        if (!pthread_equal(pthread_self(), modrb_tramp_main) &&
            (si == NULL || si->si_code != SI_TKILL)) {
            pthread_kill(modrb_tramp_main, sig);
        } else if (sa->sa_flags & SA_SIGINFO) {
            sa->sa_sigaction(sig, si, uc);
        } else if (sa->sa_handler != SIG_DFL && sa->sa_handler != SIG_IGN) {
            sa->sa_handler(sig);
        }
    }

    errno = saved_errno;
}

static int modrb_has_function(const struct sigaction *sa) {
    if (sa->sa_flags & SA_SIGINFO) {
        return sa->sa_sigaction != NULL;
    }

    return sa->sa_handler != SIG_DFL && sa->sa_handler != SIG_IGN;
}

static void modrb_tramp_install(server_rec *s) {
    int i;

    modrb_tramp_main = pthread_self();

    for (i = 0; i < MODRB_TRAMP_N; i++) {
        struct sigaction cur;
        struct sigaction t;

        if (sigaction(modrb_tramp_sigs[i], NULL, &cur) != 0 ||
            !modrb_has_function(&cur)) {
            continue; /* SIG_DFL, SIG_IGN: no handler to protect */
        }

        modrb_tramp_saved[i] = cur;

        memset(&t, 0, sizeof(t));
        t.sa_sigaction = modrb_tramp;
        t.sa_mask = cur.sa_mask;
        t.sa_flags = SA_SIGINFO |
                     (cur.sa_flags & (SA_RESTART | SA_ONSTACK | SA_NODEFER));
        sigaction(modrb_tramp_sigs[i], &t, NULL);

        ap_log_error(APLOG_MARK, APLOG_DEBUG, 0, s,
                     "mod_rb: signal trampoline for SIG%s",
                     modrb_tramp_names[i]);
    }
}
#endif /* ifndef _WIN32 */

static void modrb_child_init(apr_pool_t *p, server_rec *s) {
    modrb_srv_cfg_t *cfg = ap_get_module_config(s->module_config, &rb_module);
    const char *app_path = cfg->app_path;

#ifndef _WIN32
    /* Before the VM thread exists (finding 25). */
    modrb_tramp_install(s);
#endif

    if (!modrb_env_apply(p, s, cfg) && app_path != NULL) {
        ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                     "mod_rb: not loading %s: its environment could not be "
                     "set (see above); requests will get 503",
                     app_path);
        app_path = NULL;
    }

    if (!modrb_app_dir_apply(p, s, cfg) && app_path != NULL) {
        ap_log_error(APLOG_MARK, APLOG_CRIT, 0, s,
                     "mod_rb: not loading %s: its working directory could "
                     "not be set (see above); requests will get 503",
                     app_path);
        app_path = NULL;
    }

    modrb_vm_start(p, s, app_path, cfg->app_kind, cfg->threads);
}

static int modrb_read_body(request_rec *r, const char **body, apr_size_t *len) {
    apr_bucket_brigade *bb;
    apr_bucket_brigade *all;
    apr_status_t rv;
    char *data;
    int seen_eos = 0;

    bb = apr_brigade_create(r->pool, r->connection->bucket_alloc);
    all = apr_brigade_create(r->pool, r->connection->bucket_alloc);

    while (!seen_eos) {
        apr_bucket *b;

        rv = ap_get_brigade(r->input_filters, bb, AP_MODE_READBYTES,
                            APR_BLOCK_READ, 8192);

        if (rv != APR_SUCCESS) {
            ap_log_rerror(APLOG_MARK, APLOG_ERR, rv, r,
                          "mod_rb: error reading request body");
            return HTTP_BAD_REQUEST;
        }

        for (b = APR_BRIGADE_FIRST(bb); b != APR_BRIGADE_SENTINEL(bb);
             b = APR_BUCKET_NEXT(b)) {
            if (APR_BUCKET_IS_EOS(b)) {
                seen_eos = 1;
                break;
            }
        }

        APR_BRIGADE_CONCAT(all, bb);
    }

    rv = apr_brigade_pflatten(all, &data, len, r->pool);

    if (rv != APR_SUCCESS) {
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    *body = data;
    return OK;
}

/* A heap bucket's free function: data is a chunk's data[] (modrb_chunk_t),
 * handed over without a copy. */
static void modrb_chunk_bucket_free(void *data) {
    free((char *)data - offsetof(modrb_chunk_t, data));
}

/*
 * After the commit: send the body as the worker queues it (step 5a). Each
 * pass takes everything queued, which frees the channel for the worker, and
 * passes it on with a FLUSH, so the client gets data as the app produces it;
 * with the body's end it passes EOS instead. A response whose whole body was
 * queued before the commit (an ordinary page) goes down in one brigade with
 * EOS, so httpd still computes Content-Length; otherwise HTTP/1.1 gets
 * chunked encoding.
 *
 * A failure after the commit (the app raised, the idle timeout, a kill)
 * ends the body with an error bucket of 502 and EOS: httpd's own signal for
 * a response broken after its headers went out, as mod_proxy uses it. The
 * chunk filter then leaves out the last chunk and the connection is closed
 * (chunk_filter.c:76-85, :165-180; http_filters.c:1908-1911), and HTTP/2
 * resets the stream, so the client can tell the body is incomplete. The
 * access log keeps the app's status.
 *
 * If sending fails (the client went away, or httpd's Timeout ran out on a
 * slow client), the rest is dropped and client_gone makes the app's next
 * chunk raise IOError in the worker. Either way the handler can return:
 * after the commit the worker never touches r.
 */
static int modrb_send_body(request_rec *r, modrb_req_t *req) {
    conn_rec *c = r->connection;
    apr_bucket_brigade *bb = apr_brigade_create(r->pool, c->bucket_alloc);
    apr_off_t sent = 0;

    for (;;) {
        modrb_chunk_t *list;
        int eof;
        int broken;
        apr_status_t rv;

        apr_thread_mutex_lock(req->mutex);

        /* The worker signals every chunk and the end; the tick is only a
         * safety net. */
        while (req->head == NULL && !req->eof && !req->broken && !req->done) {
            apr_thread_cond_timedwait(req->cond, req->mutex, MODRB_WAIT_TICK);
        }

        list = req->head;
        req->head = NULL;
        req->tail = NULL;
        req->queued_bytes = 0;
        eof = req->eof;
        /* done without eof is a worker that ended without saying how:
         * treat it as broken. */
        broken = req->broken || (req->done && !req->eof);
        apr_thread_cond_broadcast(req->space_cond);
        apr_thread_mutex_unlock(req->mutex);

        while (list != NULL) {
            modrb_chunk_t *next = list->next;

            sent += (apr_off_t)list->len;
            APR_BRIGADE_INSERT_TAIL(
                bb, apr_bucket_heap_create(list->data, list->len,
                                           modrb_chunk_bucket_free,
                                           c->bucket_alloc));
            list = next;
        }

        if (broken) {
            /* The data goes out on its own first: an error bucket in the
             * brigade that sends the headers makes the header filter drop
             * the brigade and answer with an error page instead
             * (http_filters.c:1513-1518), which would make the outcome depend
             * on how fast the worker failed. */
            if (!APR_BRIGADE_EMPTY(bb)) {
                APR_BRIGADE_INSERT_TAIL(
                    bb, apr_bucket_flush_create(c->bucket_alloc));
                ap_pass_brigade(r->output_filters, bb);
                apr_brigade_cleanup(bb);
            }
            APR_BRIGADE_INSERT_TAIL(
                bb, ap_bucket_error_create(HTTP_BAD_GATEWAY, NULL, r->pool,
                                           c->bucket_alloc));
            APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_eos_create(c->bucket_alloc));
        } else if (eof) {
            APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_eos_create(c->bucket_alloc));
        } else {
            APR_BRIGADE_INSERT_TAIL(bb,
                                    apr_bucket_flush_create(c->bucket_alloc));
        }

        rv = ap_pass_brigade(r->output_filters, bb);
        apr_brigade_cleanup(bb);

        if (broken) {
            ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                          "mod_rb: response truncated after %" APR_OFF_T_FMT
                          " body bytes: the app failed after it started "
                          "(see the worker's line)",
                          sent);
            return OK;
        }

        if (rv != APR_SUCCESS || c->aborted) {
            if (!eof) {
                apr_thread_mutex_lock(req->mutex);
                req->client_gone = 1;
                list = req->head;
                req->head = NULL;
                req->tail = NULL;
                req->queued_bytes = 0;
                apr_thread_cond_broadcast(req->space_cond);
                apr_thread_mutex_unlock(req->mutex);
                modrb_chan_free(list);
            }

            ap_log_rerror(
                APLOG_MARK, APLOG_INFO, rv, r,
                "mod_rb: sending the response failed after %" APR_OFF_T_FMT
                " body bytes (client gone or too slow)",
                sent);
            return OK;
        }

        if (eof) {
            return OK;
        }
    }
}

static int modrb_handler(request_rec *r) {
    modrb_req_t *req;
    apr_status_t rv;
    modrb_refusal_t why = MODRB_REFUSE_NONE;
    apr_time_t deadline = 0;
    int secs;
    int done;
    int committed;
    int status = 0;

    modrb_dir_cfg_t *dcfg = ap_get_module_config(r->per_dir_config, &rb_module);
    if (dcfg == NULL || dcfg->enabled != 1) {
        return DECLINED;
    }

    req = modrb_req_create(r);
    if (req == NULL) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                      "mod_rb: could not create the request record");
        return HTTP_INTERNAL_SERVER_ERROR;
    }

    {
        int rc = modrb_read_body(r, &req->body, &req->body_len);

        if (rc != OK) {
            modrb_req_release(req); /* the queue's reference, never used */
            modrb_req_release(req);
            return rc;
        }
    }

    rv = modrb_vm_submit(req, &why);
    if (rv != APR_SUCCESS) {
        if (why != MODRB_REFUSE_NONE) {
            /* No app, no worker, or stopping: one line per window. */
            modrb_refusal_note(r->server, why);
        } else {
            ap_log_rerror(APLOG_MARK, APLOG_ERR, rv, r,
                          rv == APR_EAGAIN ? "mod_rb: request queue full"
                                           : "mod_rb: could not queue the "
                                             "request");
        }
        modrb_req_release(req); /* the queue never took it */
        modrb_req_release(req);
        return HTTP_SERVICE_UNAVAILABLE;
    }

    /* The same budget modrb_call_app applies, counted from arrival. */
    secs = dcfg->timeout >= 0 ? dcfg->timeout : MODRB_TIMEOUT_DEFAULT;
    if (secs > 0) {
        deadline = req->queued + apr_time_from_sec(secs);
    }

    /*
     * Wait in ticks. While no worker has claimed the request, give up once
     * the budget is spent, no worker is alive, or the VM is stopping. Once
     * claimed, the worker owns r, so wait for the commit (or done, on a
     * failure before it); with no budget left the tick is the full second,
     * never zero. The worker's budget (RubyTimeout) runs to the commit.
     */
    apr_thread_mutex_lock(req->mutex);

    while (!req->done && !req->committed) {
        apr_interval_time_t wait = MODRB_WAIT_TICK;

        if (!req->claimed) {
            apr_time_t now = apr_time_now();

            /* What this check saw is what the request is refused for. */
            why = modrb_vm_unavailable();
            if (why != MODRB_REFUSE_NONE ||
                (deadline != 0 && now >= deadline)) {
                req->abandoned = 1;
                break;
            }

            if (deadline != 0 && deadline - now < wait) {
                wait = deadline - now;
            }
        }

        apr_thread_cond_timedwait(req->cond, req->mutex, wait);
    }

    committed = req->committed;
    done = req->done || committed;
    if (done) {
        status = req->status;
    }

    apr_thread_mutex_unlock(req->mutex);

    if (committed) {
        /* Status and headers are final and r is the handler's again. */
        int rc;

        r->status = status;
        rc = modrb_send_body(r, req);
        modrb_req_release(req);

        return rc;
    }

    modrb_req_release(req);

    if (!done) {
        if (why != MODRB_REFUSE_NONE) {
            modrb_refusal_note(r->server, why);
        } else {
            ap_log_rerror(APLOG_MARK, APLOG_WARNING, 0, r,
                          "mod_rb: no Ruby worker took the request within "
                          "its budget");
        }
        return HTTP_SERVICE_UNAVAILABLE;
    }

    /* Done without a commit is always a failure: the status set with done
     * (503 when the request was drained or couldn't be requeued, or its
     * budget was spent before the call), or 0 for 500. */
    return status != 0 ? status : HTTP_INTERNAL_SERVER_ERROR;
}

static int modrb_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                             apr_pool_t *ptemp, server_rec *s) {
    modrb_log_versions(s);
    return OK;
}

static void modrb_register_hooks(apr_pool_t *p) {
    ap_hook_post_config(modrb_post_config, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_child_init(modrb_child_init, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_handler(modrb_handler, NULL, NULL, APR_HOOK_MIDDLE);
}

AP_DECLARE_MODULE(rb) = {
    STANDARD20_MODULE_STUFF,
    modrb_create_dir_cfg, /* per-directory config creator */
    modrb_merge_dir_cfg,  /* per-directory config merger */
    modrb_create_srv_cfg, /* per-server config creator  */
    NULL,                 /* per-server config merger  */
    modrb_cmds,           /* command table            */
    modrb_register_hooks};
