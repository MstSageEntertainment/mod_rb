/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/* mod_rb - run Rack applications in-process in Apache. */

#include "mod_rb.h"

#include "apr_portable.h" /* apr_os_file_get, apr_os_thread_current */
#include "apr_version.h"  /* APR_MAJOR_VERSION, APR_MINOR_VERSION */
#ifdef _WIN32
/* MultiByteToWideChar, SecureZeroMemory, GetFinalPathNameByHandleW */
#include <windows.h>
#else
#include <fcntl.h>      /* fcntl, O_NONBLOCK */
#include <limits.h>     /* PATH_MAX */
#include <unistd.h>     /* readlink */
#include "mpm_common.h" /* ap_hook_monitor */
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
    cfg->input_memory = -1;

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
    merged->input_memory =
        add->input_memory >= 0 ? add->input_memory : base->input_memory;
    /* A section that sets any RubySendfileRoot replaces the outer list, so
     * an inner location can narrow it (step 5c). */
    merged->sendfile_roots = add->sendfile_roots != NULL ? add->sendfile_roots
                                                         : base->sendfile_roots;
    merged->sendfile_server = add->sendfile_roots != NULL
                                  ? add->sendfile_server
                                  : base->sendfile_server;

    return merged;
}

static void *modrb_create_srv_cfg(apr_pool_t *p, server_rec *s) {
    return apr_pcalloc(p, sizeof(modrb_srv_cfg_t));
}

/*
 * Per-vhost apps, finding 5b: a <VirtualHost> with a RubyApp has an app of
 * its own, in a process of its own; one without uses the main config's app
 * and its settings. The vhost's app takes RubyThreads, RubyTempDir,
 * RubyAppAbort and RubyOutputLevel from the main config unless it sets them;
 * never the environment or RubyAppDir, which belong to the other app. Its
 * RubyAppDir defaults to the directory of its RubyApp file.
 */
static void *modrb_merge_srv_cfg(apr_pool_t *p, void *basev, void *addv) {
    const modrb_srv_cfg_t *base = basev;
    const modrb_srv_cfg_t *add = addv;
    modrb_srv_cfg_t *merged;

    if (add->app_path == NULL) {
        return basev;
    }

    merged = apr_pmemdup(p, add, sizeof(*add));
    merged->vhost_app = 1;

    if (add->threads == 0) {
        merged->threads = base->threads;
    }
    if (add->temp_dir == NULL) {
        merged->temp_dir = base->temp_dir;
    }
    if (!add->app_abort_set) {
        merged->app_abort = base->app_abort;
        merged->app_abort_set = base->app_abort_set;
    }
    if (!add->output_level_set) {
        merged->output_level = base->output_level;
        merged->output_level_set = base->output_level_set;
    }

    if (add->app_dir == NULL) {
        char *dir = ap_make_dirstr_parent(p, add->app_path);
        apr_size_t n = strlen(dir);

        /* Without the last slash, but "/" and "C:/" keep it */
        if (n > 1 && dir[n - 1] == '/' && dir[n - 2] != ':') {
            dir[n - 1] = '\0';
        }
        merged->app_dir = dir;
        merged->app_dir_file = add->app_file;
        merged->app_dir_line = add->app_line;
    }

    return merged;
}

/* The <VirtualHost> section a line of the config tree stands in, or NULL. */
static const ap_directive_t *modrb_vhost_of(const ap_directive_t *line) {
    while (line != NULL && strcasecmp(line->directive, "<VirtualHost") != 0) {
        line = line->parent;
    }

    return line;
}

/* The section has a RubyApp. <IfModule> and the like are already replaced by
 * their contents, and other sections don't take one, so its own lines are
 * enough. */
static int modrb_vhost_has_app(const ap_directive_t *vhost) {
    const ap_directive_t *line;

    for (line = vhost->first_child; line != NULL; line = line->next) {
        if (strcasecmp(line->directive, "RubyApp") == 0) {
            return 1;
        }
    }

    return 0;
}

static int modrb_any_vhost_app(void) {
    const ap_directive_t *line;

    for (line = ap_conftree; line != NULL; line = line->next) {
        if (strcasecmp(line->directive, "<VirtualHost") == 0 &&
            modrb_vhost_has_app(line)) {
            return 1;
        }
    }

    return 0;
}

/*
 * The context of the directives that set up an app's process: the main config
 * or a <VirtualHost> with its own RubyApp, which may come after the line.
 * Anywhere else in a <VirtualHost> they would do nothing.
 */
static const char *modrb_check_app_context(cmd_parms *cmd) {
    const char *err = ap_check_cmd_context(cmd, NOT_IN_DIR_CONTEXT);
    const ap_directive_t *vhost;

    if (err != NULL || !cmd->server->is_virtual) {
        return err;
    }

    vhost = modrb_vhost_of(cmd->directive);
    if (vhost == NULL || !modrb_vhost_has_app(vhost)) {
        return apr_pstrcat(cmd->pool, cmd->cmd->name,
                           ": in a <VirtualHost> it needs a RubyApp in the "
                           "same <VirtualHost> (it sets up that app's own "
                           "process)",
                           NULL);
    }

    return NULL;
}

/* A program that a vhost's app needs, or the error for its RubyApp line. */
static const char *modrb_vhost_program(cmd_parms *cmd, const char *name,
                                       const char **program) {
    const char *err = modrb_app_program(cmd->pool, name, program);

    return err == NULL
               ? NULL
               : apr_pstrcat(cmd->pool, "RubyApp: in a <VirtualHost> it needs ",
                             name,
                             " beside the module (cmake --install puts it "
                             "there): ",
                             err, NULL);
}

static const char *modrb_set_app(cmd_parms *cmd, void *dummy,
                                 const char *path) {
    modrb_srv_cfg_t *cfg;
    const char *err = ap_check_cmd_context(cmd, NOT_IN_DIR_CONTEXT);

    if (err != NULL) {
        return err;
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    cfg->app_path = ap_server_root_relative(cmd->pool, path);
    if (cfg->app_path == NULL) {
        return apr_pstrcat(cmd->pool, "RubyApp: invalid path ", path, NULL);
    }

    cfg->app_file = cmd->directive->filename;
    cfg->app_line = cmd->directive->line_num;

    /* Its app runs in modrb_host; the main config's, in httpd's children. */
    if (cmd->server->is_virtual) {
        err = modrb_vhost_program(cmd, MODRB_HOST_PROGRAM, &cfg->program);
#ifdef MODRB_SUPERVISOR
        if (err == NULL) {
            err = modrb_vhost_program(cmd, MODRB_WATCH_PROGRAM, &cfg->watch);
        }
#endif
        if (err != NULL) {
            return err;
        }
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
        "<LocationMatch", "<Directory",   "<DirectoryMatch",
        "<Files",         "<FilesMatch",  "<Proxy",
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

/* RubyInputMemory <bytes>: the largest request body kept in memory; larger
 * ones are spooled to RubyTempDir (finding 30). 0: spool every body. */
static const char *modrb_set_input_memory(cmd_parms *cmd, void *dcfg,
                                          const char *arg) {
    modrb_dir_cfg_t *cfg = dcfg;
    char *end;
    apr_off_t n;

    if (apr_strtoff(&n, arg, &end, 10) != APR_SUCCESS || *end != '\0' ||
        n < 0 || n > MODRB_INPUT_MEMORY_MAX) {
        return apr_psprintf(cmd->pool,
                            "RubyInputMemory: expected a number of bytes from "
                            "0 to %d",
                            MODRB_INPUT_MEMORY_MAX);
    }

    cfg->input_memory = n;

    return NULL;
}

static const char *modrb_set_threads(cmd_parms *cmd, void *dummy,
                                     const char *arg) {
    modrb_srv_cfg_t *cfg;
    char *end;
    long n;
    const char *err = modrb_check_app_context(cmd);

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
 * the Ruby VM starts (modrb_env_apply). ENV belongs to the whole process, so
 * they go with an app: in the main config, or in a <VirtualHost> with its own
 * RubyApp, for that app's process. Neither gets the other's.
 *
 * Values may be secrets. They are never logged and never put into an error
 * message. Finding 48: nor are names, since httpd expands ${...} before
 * mod_rb sees the line, so a name mistyped as ${SECRET} arrives as the
 * value: errors give the directive and httpd's AH00526 the file and line,
 * the startup notice gives a count, and a name must be a portable variable
 * name ([A-Za-z_][A-Za-z0-9_]*), which refuses most values outright.
 */
static int modrb_env_name_ok(const char *name) {
    const char *c = name;

    if (!apr_isalpha(*c) && *c != '_') {
        return 0;
    }

    while (*++c != '\0') {
        if (!apr_isalnum(*c) && *c != '_') {
            return 0;
        }
    }

    return 1;
}

int modrb_env_name_eq(const char *a, const char *b) {
#ifdef _WIN32
    return strcasecmp(a, b) == 0; /* Path and PATH are one variable */
#else
    return strcmp(a, b) == 0;
#endif
}

#ifdef _WIN32
/*
 * Finding 53: the CRT's _wputenv_s, which modrb_env_set uses in the child, ends
 * the process if a name or a value has _MAX_ENV (32,767) or more UTF-16 code
 * units (ucrt, putenv.cpp). Such a child died as it started, without a line in
 * the log, and httpd started the next one at once.
 */
#define MODRB_ENV_UNITS_MAX (_MAX_ENV - 1)

/* What isn't UTF-8 has no length here; the child reports it. */
static int modrb_env_too_long(const char *s) {
    /* The count includes the NUL. */
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0) >
           MODRB_ENV_UNITS_MAX + 1;
}
#endif

#ifdef __linux__
/* The longest "NAME=value" a process can be started with, its NUL included
 * (MAX_ARG_STRLEN with pages of 4 KiB): RubyEnv's variables are in the
 * environment block of a vhost app's process. */
#define MODRB_ENV_BYTES_MAX 131072
#endif

/* passed: from RubyPassEnv. */
static const char *modrb_env_add(cmd_parms *cmd, const char *name,
                                 const char *value, int passed) {
    modrb_srv_cfg_t *cfg =
        ap_get_module_config(cmd->server->module_config, &rb_module);
    const char *what = cmd->cmd->name;
    modrb_env_t *e;
    int i;

    if (!modrb_env_name_ok(name)) {
        return apr_psprintf(cmd->pool,
                            "%s: the name must be a letter or '_', then "
                            "letters, digits and '_' (not ${...}: httpd would "
                            "put a value there)",
                            what);
    }

    if (*value == '\0') {
        return apr_psprintf(cmd->pool,
                            "%s: empty value (an environment variable "
                            "cannot be empty on Windows)",
                            what);
    }

#ifdef _WIN32
    if (modrb_env_too_long(name) || modrb_env_too_long(value)) {
        return apr_psprintf(cmd->pool,
                            "%s: the %s is too long (Windows takes at most %d "
                            "UTF-16 code units)",
                            what, modrb_env_too_long(name) ? "name" : "value",
                            MODRB_ENV_UNITS_MAX);
    }
#endif
#ifdef __linux__
    if (!passed && cmd->server->is_virtual &&
        strlen(name) + 1 + strlen(value) + 1 > MODRB_ENV_BYTES_MAX) {
        return apr_psprintf(cmd->pool,
                            "%s: the variable is too long: in a <VirtualHost> "
                            "NAME=value may have at most %d bytes (Linux "
                            "starts no process with a longer one)",
                            what, MODRB_ENV_BYTES_MAX - 1);
    }
#endif

    if (cfg->env == NULL) {
        cfg->env = apr_array_make(cmd->pool, 8, sizeof(modrb_env_t));
    }

    for (i = 0; i < cfg->env->nelts; i++) {
        const modrb_env_t *prev = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);

        if (modrb_env_name_eq(prev->name, name)) {
            return apr_psprintf(cmd->pool,
                                "%s: the name is already set by %s at %s:%d",
                                what, prev->directive, prev->file, prev->line);
        }
    }

    e = apr_array_push(cfg->env);
    e->name = apr_pstrdup(cmd->pool, name);
    e->value = apr_pstrdup(cmd->pool, value);
    e->directive = what;
    e->file = cmd->directive != NULL ? cmd->directive->filename : "?";
    e->line = cmd->directive != NULL ? cmd->directive->line_num : 0;
    e->passed = passed;

    return NULL;
}

/*
 * RubyEnv NAME VALUE. httpd expands ${...} over the whole config line
 * before splitting it into arguments (config.c, ap_resolve_env), and leaves
 * an undefined ${X} in place (after logging AH00111 with its name). So a
 * value still holding "${...}" was not resolved; it is refused rather than
 * passed on literally. The message says nothing about the value.
 */
static const char *modrb_set_env(cmd_parms *cmd, void *dummy, const char *name,
                                 const char *value) {
    const char *err = modrb_check_app_context(cmd);
    const char *open;

    if (err != NULL) {
        return err;
    }

    open = strstr(value, "${");
    if (open != NULL && ap_strchr_c(open + 2, '}') != NULL) {
        return apr_psprintf(cmd->pool,
                            "RubyEnv: the value still contains ${...} "
                            "after expansion (an undefined Define or "
                            "environment variable? httpd names it in AH00111)");
    }

    return modrb_env_add(cmd, name, value, 0);
}

/*
 * Where a source was last set. httpd's Define names are global, so a vhost
 * whose own Define or .env file lacks a name would silently get the value
 * another vhost gave it: one app's secret in another app. httpd keeps no
 * trace of a Define, so mod_rb has Define and UnDefine entries of its own
 * (httpd runs every module's entry for a line). They record the place, and
 * leave a marker in the config tree, the only way to learn the enclosing
 * <VirtualHost>: httpd doesn't say it while it reads. modrb_pre_config takes
 * the markers out again before httpd runs the tree. The record is used and
 * dropped while the config is processed.
 *
 * It is an apr_table for its comparison, the one httpd's own table of values
 * uses: "Define db_pass" replaces the value of DB_PASS. The table never looks
 * into its values, so they are modrb_origin_t.
 */
typedef struct {
    const char *file;
    int line;
    int placed;                  /* 0: no marker, the section is unknown */
    const ap_directive_t *vhost; /* if placed; NULL: the main config */
} modrb_origin_t;

static apr_table_t *modrb_origins;
static const char modrb_mark_name[] = "Define"; /* compared by address */

/* The record must start empty at each read, also where the module stays
 * loaded between them. */
static apr_status_t modrb_origins_drop(void *dummy) {
    modrb_origins = NULL;
    return APR_SUCCESS;
}

/* Core's own entry, for a caller that found mod_rb's in its place. */
static const command_rec *modrb_core_cmd(const char *name) {
    module *core = ap_find_linked_module("core.c");

    return core != NULL ? ap_find_command_in_modules(name, &core) : NULL;
}

/* A .htaccess file: read on a request thread, where core refuses both. */
static int modrb_in_htaccess(const cmd_parms *cmd) {
    return cmd->pool == cmd->temp_pool;
}

static void modrb_origin_set(cmd_parms *cmd, ap_directive_t **tree,
                             const char *name) {
    modrb_origin_t *origin;
    ap_directive_t *mark;

    if (modrb_origins == NULL) {
        modrb_origins = apr_table_make(cmd->pool, 16);
        apr_pool_cleanup_register(cmd->pool, NULL, modrb_origins_drop,
                                  apr_pool_cleanup_null);
    }

    /* The end of the lines that replace this one; a DotEnv line calls here
     * once for each name, and one marker is enough. */
    for (mark = NULL; tree != NULL && *tree != NULL; tree = &(*tree)->next) {
        mark = *tree;
    }

    if (mark != NULL && mark->directive == modrb_mark_name) {
        origin = mark->data;
    } else {
        origin = apr_pcalloc(cmd->pool, sizeof(*origin));
        origin->file = cmd->config_file->name;
        origin->line = cmd->config_file->line_number;

        if (tree != NULL) {
            mark = apr_pcalloc(cmd->pool, sizeof(*mark));
            mark->directive = modrb_mark_name;
            mark->args = "";
            mark->filename = origin->file;
            mark->line_num = origin->line;
            mark->data = origin;
            *tree = mark;
        }
    }

    apr_table_setn(modrb_origins, apr_pstrdup(cmd->pool, name),
                   (const char *)origin);
}

/*
 * Define NAME [VALUE]. httpd calls this beside core's entry, with the place
 * for the marker. mod_dotenv calls Define itself, for each line of its file,
 * and finds this entry first, so there it must do core's part too. An older
 * mod_dotenv passes NULL for the place; and only while the config is read
 * (no cmd->directive yet) is it a place in the tree at all.
 */
static const char *modrb_define_read(cmd_parms *cmd, void *mconfig,
                                     const char *name, const char *value) {
    const command_rec *core;

    /* Without a value, a Define leaves the one the name has (core.c,
     * set_define), so where that came from doesn't change either. */
    if (value != NULL && !modrb_in_htaccess(cmd)) {
        modrb_origin_set(cmd, cmd->directive == NULL ? mconfig : NULL, name);
    }

    if (strcasecmp(cmd->cmd->name, "Define") == 0) {
        return NULL;
    }

    core = modrb_core_cmd("Define");

    return core != NULL ? core->AP_TAKE2(cmd, NULL, name, value)
                        : "mod_rb: cannot locate the core Define directive";
}

static const char *modrb_undefine_read(cmd_parms *cmd, void *mconfig,
                                       const char *name) {
    const command_rec *core;

    if (modrb_origins != NULL && !modrb_in_htaccess(cmd)) {
        apr_table_unset(modrb_origins, name);
    }

    if (strcasecmp(cmd->cmd->name, "UnDefine") == 0) {
        return NULL;
    }

    core = modrb_core_cmd("UnDefine");

    return core != NULL ? core->AP_TAKE1(cmd, NULL, name)
                        : "mod_rb: cannot locate the core UnDefine directive";
}

/* Take the markers out of the tree, each origin keeping its section. */
static void modrb_marks_take(ap_directive_t **link) {
    while (*link != NULL) {
        ap_directive_t *line = *link;

        if (line->directive == modrb_mark_name) {
            modrb_origin_t *origin = line->data;

            origin->placed = 1;
            origin->vhost = modrb_vhost_of(line->parent);
            *link = line->next;
            continue;
        }

        modrb_marks_take(&line->first_child);
        link = &line->next;
    }
}

/* The whole config is read, nothing of it has run yet. */
static int modrb_pre_config(apr_pool_t *pconf, apr_pool_t *plog,
                            apr_pool_t *ptemp) {
    modrb_marks_take(&ap_conftree);

    return OK;
}

/* The config has run; the record's work is done. */
static int modrb_check_config(apr_pool_t *pconf, apr_pool_t *plog,
                              apr_pool_t *ptemp, server_rec *s) {
    modrb_origins = NULL;

    return OK;
}

/*
 * RubyPassEnv NAME [SOURCE]: NAME gets the value of ${SOURCE} (SOURCE
 * defaults to NAME), looked up by httpd itself: a Define (including those
 * mod_dotenv makes), else httpd's own environment. The value never passes
 * through the config line, so spaces, quotes and backslashes survive and no
 * config dump shows it.
 *
 * When it is looked up: httpd first reads the whole config, running Define,
 * DotEnv and every other EXEC_ON_READ directive as it goes, then walks what
 * it read and runs the rest. In the walk a Define's last value is the only
 * one left. In the main config that is what a line gets, as always. In a
 * <VirtualHost> it would hand one virtual host's secret to another that uses
 * the same source name, so there a line gets the value its source had at that
 * line, and only if no other <VirtualHost> set it (modrb_origin_check). In a
 * config where a <VirtualHost> has an app, both rules hold for the main
 * config's lines too: a value that would change after the line is an error.
 * The command table therefore has RubyPassEnv twice:
 * modrb_pass_env_read runs while the config is read, looks the value up and
 * puts the line into the config tree with the value attached; modrb_pass_env
 * runs in the walk, where the server is known.
 *
 * Every error comes from the walk, in httpd's order and with its AH00526, so
 * both entries take RAW_ARGS: httpd checks an argument count itself, in both
 * passes, and would report it from the first.
 */
static const char *modrb_pass_env_args(cmd_parms *cmd, const char *args,
                                       const char **name, const char **source) {
    *name = ap_getword_conf(cmd->pool, &args);
    *source = ap_getword_conf(cmd->pool, &args);

    /* As httpd's TAKE12 (config.c, invoke_cmd) */
    if (**name == '\0' || *args != '\0') {
        return apr_pstrcat(cmd->pool, cmd->cmd->name, " takes 1-2 arguments, ",
                           cmd->cmd->errmsg, NULL);
    }

    if (**source == '\0') {
        *source = *name;
    }

    return NULL;
}

/*
 * The source's value now, or an error.
 *
 * Finding 45: httpd expands ${...} on the line before mod_rb sees it, so a
 * source mistyped as ${SOURCE} arrives here as the value itself. So these
 * errors don't echo the arguments (httpd's AH00526 gives file and line),
 * and ap_resolve_env runs only for a source that exists: for any other
 * httpd would log AH00111 "Config variable ${<source>} is not defined".
 * Define (and mod_dotenv, through core's Define) always records the name
 * in ap_server_config_defines; ap_resolve_env falls back to getenv.
 */
static const char *modrb_pass_env_value(cmd_parms *cmd, const char *source,
                                        const char **value) {
    const char *ref;

    if (*source == '\0' || strpbrk(source, ":{}$") != NULL) {
        return "RubyPassEnv: the source must be a name, non-empty and with "
               "no ':', '{', '}' or '$' (RubyPassEnv NAME SOURCE, not "
               "${SOURCE})";
    }

    if (!ap_exists_config_define(source) && getenv(source) == NULL) {
        return "RubyPassEnv: the source is not defined (no Define and no "
               "variable in httpd's environment); give it as a name, not "
               "${SOURCE}";
    }

    ref = apr_pstrcat(cmd->temp_pool, "${", source, "}", NULL);
    *value = ap_resolve_env(cmd->temp_pool, ref);

    if (*value == NULL || strcmp(*value, ref) == 0) {
        /* A Define without a value: httpd leaves ${source} in place */
        return "RubyPassEnv: the source has no value (a Define without "
               "one?)";
    }

    return NULL;
}

/* A RubyPassEnv line's source, as it was at that line (its data). */
typedef struct {
    const char *value;
    const modrb_origin_t *origin; /* NULL: httpd's environment, -D, or a
                                     Define from before mod_rb was loaded */
} modrb_source_t;

/*
 * While the config is read: mconfig is where httpd takes the lines that
 * replace this one (as <IfModule> gives its contents). data stays NULL on any
 * error: the walk finds it again and reports it.
 */
static const char *modrb_pass_env_read(cmd_parms *cmd, void *mconfig,
                                       const char *args) {
    ap_directive_t *line = apr_pcalloc(cmd->pool, sizeof(*line));
    const char *name;
    const char *source;
    const char *value;

    line->directive = cmd->cmd->name;
    line->args = apr_pstrdup(cmd->pool, args);
    line->filename = cmd->config_file->name;
    line->line_num = cmd->config_file->line_number;
    *(ap_directive_t **)mconfig = line;

    /* A .htaccess file (read on a request thread): the walk refuses it */
    if (modrb_in_htaccess(cmd)) {
        return NULL;
    }

    if (modrb_pass_env_args(cmd, args, &name, &source) == NULL) {
        /* For a Define without a value httpd logs the warning AH00111. The
         * walk's lookup does that, so not here too. */
        int level = ap_default_loglevel;
        const char *err;

        ap_default_loglevel = APLOG_ERR;
        err = modrb_pass_env_value(cmd, source, &value);
        ap_default_loglevel = level;

        if (err == NULL) {
            modrb_source_t *was = apr_pcalloc(cmd->pool, sizeof(*was));

            was->value = apr_pstrdup(cmd->pool, value);
            if (modrb_origins != NULL) {
                was->origin = (const modrb_origin_t *)apr_table_get(
                    modrb_origins, source);
            }
            line->data = was;
        }
    }

    return NULL;
}

/* The source was not set for another <VirtualHost> than the line's. Names
 * neither: a name may be a mistyped ${SECRET} (finding 48). */
static const char *modrb_origin_check(cmd_parms *cmd,
                                      const modrb_origin_t *origin) {
    const ap_directive_t *vhost = modrb_vhost_of(cmd->directive);

    if (origin == NULL) {
        return NULL;
    }

    if (!origin->placed) {
        return apr_psprintf(cmd->pool,
                            "RubyPassEnv: update mod_dotenv: this one doesn't "
                            "tell which <VirtualHost> its line at %s:%d, "
                            "which set the source, stands in",
                            origin->file, origin->line);
    }

    if (origin->vhost == NULL || origin->vhost == vhost) {
        return NULL;
    }

    if (vhost == NULL) {
        return apr_psprintf(cmd->pool,
                            "RubyPassEnv: the source was set inside a "
                            "<VirtualHost>, at %s:%d; set it in the main "
                            "config, before this line",
                            origin->file, origin->line);
    }

    return apr_psprintf(cmd->pool,
                        "RubyPassEnv: the source was set for another "
                        "<VirtualHost>, at %s:%d; set it in this one, or in "
                        "the main config if both apps should have it",
                        origin->file, origin->line);
}

/* A line of the main config, in a config where a <VirtualHost> has an app:
 * now is the value it would get, was the one its source had at the line. */
static const char *modrb_main_source_check(cmd_parms *cmd, const char *source,
                                           const modrb_source_t *was,
                                           const char *now) {
    const modrb_origin_t *last = NULL;

    if (was != NULL && strcmp(was->value, now) == 0) {
        return modrb_origin_check(cmd, was->origin);
    }

    if (modrb_origins != NULL) {
        last = (const modrb_origin_t *)apr_table_get(modrb_origins, source);
    }

    return apr_psprintf(cmd->pool,
                        "RubyPassEnv: a <VirtualHost> here has its own "
                        "RubyApp, so the source must have its value before "
                        "this line and keep it%s",
                        last == NULL
                            ? ""
                            : apr_psprintf(cmd->pool, "; it was set at %s:%d",
                                           last->file, last->line));
}

static const char *modrb_pass_env(cmd_parms *cmd, void *dummy,
                                  const char *args) {
    const modrb_source_t *was;
    const char *err;
    const char *name;
    const char *source;
    const char *value;

    /* httpd runs both entries while it reads the config; only the walk sets
     * the directive. */
    if (cmd->directive == NULL) {
        return NULL;
    }

    err = modrb_pass_env_args(cmd, args, &name, &source);
    if (err == NULL) {
        err = modrb_check_app_context(cmd);
    }
    if (err != NULL) {
        return err;
    }

    was = cmd->directive->data;

    if (cmd->server->is_virtual && was != NULL) {
        err = modrb_origin_check(cmd, was->origin);
        return err != NULL ? err : modrb_env_add(cmd, name, was->value, 1);
    }

    err = modrb_pass_env_value(cmd, source, &value);
    if (err != NULL) {
        return err;
    }

    if (cmd->server->is_virtual) {
        return "RubyPassEnv: in a <VirtualHost> the source must have its "
               "value before this line (its Define or DotEnv comes later)";
    }

    if (modrb_any_vhost_app()) {
        err = modrb_main_source_check(cmd, source, was, value);
        if (err != NULL) {
            return err;
        }
    }

    return modrb_env_add(cmd, name, value, 1);
}

/*
 * RubyAppDir <dir>: the working directory for the child, set in child_init
 * before the Ruby VM starts (modrb_app_dir_apply). Without it mod_rb leaves
 * the working directory alone: the service's child runs in httpd's install
 * directory (mpm_winnt.c sets it), a console child in its launch directory.
 * The working directory belongs to the whole process, so this reaches every
 * module in the child; it goes with an app, as RubyEnv does. A relative path
 * resolves against ServerRoot, like every httpd path.
 */
static const char *modrb_set_app_dir(cmd_parms *cmd, void *dummy,
                                     const char *arg) {
    modrb_srv_cfg_t *cfg;
    apr_finfo_t finfo;
    apr_status_t rv;
    const char *dir;
    const char *err = modrb_check_app_context(cmd);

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

/*
 * RubyTempDir <dir>: where request bodies over RubyInputMemory are spooled
 * (finding 30). One directory for each app's process. It must
 * exist and be a directory when the config is read. On Windows the files
 * inherit this directory's ACL, so it should be one only the service's
 * account can read; off Windows they are created 0600 and unlinked at once.
 */
static const char *modrb_set_temp_dir(cmd_parms *cmd, void *dummy,
                                      const char *arg) {
    modrb_srv_cfg_t *cfg;
    apr_finfo_t finfo;
    apr_status_t rv;
    const char *dir;
    const char *err = modrb_check_app_context(cmd);

    if (err != NULL) {
        return err;
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    if (cfg->temp_dir != NULL) {
        return "RubyTempDir: already set";
    }

    dir = ap_server_root_relative(cmd->pool, arg);
    if (dir == NULL) {
        return apr_pstrcat(cmd->pool, "RubyTempDir: invalid path ", arg, NULL);
    }

    rv = apr_stat(&finfo, dir, APR_FINFO_TYPE, cmd->temp_pool);
    if (rv != APR_SUCCESS) {
        return apr_psprintf(cmd->pool, "RubyTempDir: %s does not exist (%pm)",
                            dir, &rv);
    }

    if (finfo.filetype != APR_DIR) {
        return apr_psprintf(cmd->pool, "RubyTempDir: %s is not a directory",
                            dir);
    }

    cfg->temp_dir = dir;

    return NULL;
}

/*
 * RubyAppAbort restart|ignore (finding 33): what happens when the app ends
 * the Ruby VM (an abort_on_exception thread, a thread's SystemExit, fatal,
 * Thread.main.raise). restart, the default, gets a new child; past
 * MODRB_ABORT_MAX aborts in MODRB_ABORT_WINDOW_SEC the app answers 503
 * until httpd is restarted. ignore logs it and keeps the VM.
 */
static const char *modrb_set_app_abort(cmd_parms *cmd, void *dummy,
                                       const char *arg) {
    modrb_srv_cfg_t *cfg;
    const char *err = modrb_check_app_context(cmd);

    if (err != NULL) {
        return err;
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    if (strcasecmp(arg, "restart") == 0) {
        cfg->app_abort = MODRB_APP_ABORT_RESTART;
    } else if (strcasecmp(arg, "ignore") == 0) {
        cfg->app_abort = MODRB_APP_ABORT_IGNORE;
    } else {
        return "RubyAppAbort: restart or ignore";
    }
    cfg->app_abort_set = 1;

    return NULL;
}

/*
 * RubyStdout / RubyStderr errorlog|inherit (finding 29): errorlog, the
 * default, captures the child's fd 1 / fd 2 into the error log, one line per
 * entry at RubyOutputLevel (output.c); inherit leaves the fd as httpd set it
 * up (under the Windows service stdout is NUL; stderr is the error log,
 * raw). Server config only: the fds are the process's.
 */
static const char *modrb_set_output(cmd_parms *cmd, void *dummy,
                                    const char *arg) {
    modrb_srv_cfg_t *cfg;
    int mode;
    const char *err = ap_check_cmd_context(cmd, GLOBAL_ONLY);

    if (err != NULL) {
        return err;
    }

    if (strcasecmp(arg, "errorlog") == 0) {
        mode = MODRB_OUTPUT_ERRORLOG;
    } else if (strcasecmp(arg, "inherit") == 0) {
        mode = MODRB_OUTPUT_INHERIT;
    } else {
        return apr_pstrcat(cmd->pool, cmd->cmd->name, ": errorlog or inherit",
                           NULL);
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);

    if (cmd->info == (void *)1) {
        cfg->stdout_mode = mode;
    } else {
        cfg->stderr_mode = mode;
    }

    return NULL;
}

/*
 * RubyOutputLevel <level> (finding 29): the level of the captured lines.
 * notice, the default, is always logged (log.c:1216); any other level obeys
 * LogLevel for mod_rb (LogLevel rb:...).
 */
static const char *modrb_set_output_level(cmd_parms *cmd, void *dummy,
                                          const char *arg) {
    modrb_srv_cfg_t *cfg;
    int level;
    const char *err = modrb_check_app_context(cmd);

    if (err != NULL) {
        return err;
    }

    err = ap_parse_log_level(arg, &level);
    if (err != NULL) {
        return apr_pstrcat(cmd->pool, "RubyOutputLevel: ", err, NULL);
    }

    cfg = ap_get_module_config(cmd->server->module_config, &rb_module);
    cfg->output_level = level;
    cfg->output_level_set = 1;

    return NULL;
}

/*
 * Step 5c: the canonical path of an open file or directory, read from the
 * handle itself, so every junction or symlink on the way is resolved and
 * nothing can change between the containment check and the open. Both the
 * roots (at config time) and the files (per request) come from here, so the
 * two compare byte for byte: on Windows FILE_NAME_NORMALIZED gives each
 * component's on-disk case and the same \\?\ prefix. NULL if unknown.
 */
#ifdef _WIN32
static const char *modrb_final_path_handle(apr_pool_t *p, HANDLE h) {
    DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    DWORD n = GetFinalPathNameByHandleW(h, NULL, 0, flags);
    DWORD r = 0;
    wchar_t *w = NULL;
    char *out;
    int len;
    int tries;

    /*
     * Finding 42: the call succeeds only if it returns a length below the
     * buffer's size. If the path grew in between (a rename), it returns the
     * size it needs and writes nothing. One retry with that size; after
     * that, unknown (the caller refuses the file).
     */
    for (tries = 0; tries < 2 && n != 0; tries++) {
        w = apr_palloc(p, ((apr_size_t)n + 1) * sizeof(wchar_t));
        r = GetFinalPathNameByHandleW(h, w, n + 1, flags);
        if (r != 0 && r <= n) {
            break;
        }

        n = r; /* the size needed, or 0 on an error */
        r = 0;
    }

    if (r == 0) {
        return NULL;
    }

    w[r] = L'\0';

    len = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (len <= 0) {
        return NULL;
    }

    out = apr_palloc(p, (apr_size_t)len);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, len, NULL, NULL);

    return out;
}

/* A directory's final path (RubySendfileRoot, at config time). */
static const char *modrb_final_dir(apr_pool_t *p, const char *dir) {
    int n =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, NULL, 0);
    wchar_t *w;
    HANDLE h;
    const char *out;

    if (n <= 0) {
        return NULL;
    }

    w = apr_palloc(p, (apr_size_t)n * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, w, n);

    /* FILE_FLAG_BACKUP_SEMANTICS is what opens a directory. */
    h = CreateFileW(w, FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return NULL;
    }

    out = modrb_final_path_handle(p, h);
    CloseHandle(h);

    return out;
}
#else
static const char *modrb_final_dir(apr_pool_t *p, const char *dir) {
    char *real = realpath(dir, NULL);
    const char *out;

    if (real == NULL) {
        return NULL;
    }

    out = apr_pstrdup(p, real);
    free(real);

    return out;
}
#endif

/* The final path of an open file (per request). Linux reads it from
 * /proc/self/fd; other Unix systems resolve the name with realpath instead,
 * so there a symlink swapped between the open and that call can slip past
 * the containment check (the usual race; Linux and Windows have none). */
static const char *modrb_final_path_file(apr_pool_t *p, apr_file_t *f,
                                         const char *path) {
#ifdef _WIN32
    apr_os_file_t h;

    (void)path;
    if (apr_os_file_get(&h, f) != APR_SUCCESS) {
        return NULL;
    }

    return modrb_final_path_handle(p, h);
#elif defined(__linux__)
    apr_os_file_t fd;
    char link[64];
    char buf[PATH_MAX];
    ssize_t n;

    (void)path;
    if (apr_os_file_get(&fd, f) != APR_SUCCESS) {
        return NULL;
    }

    apr_snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, buf, sizeof(buf) - 1);
    if (n <= 0 || n >= (ssize_t)sizeof(buf) - 1) {
        return NULL;
    }

    return apr_pstrmemdup(p, buf, (apr_size_t)n);
#else
    (void)f;
    return modrb_final_dir(p, path);
#endif
}

/*
 * One RubySendfileRoot. Finding 39: a path is first checked by its name
 * against the root's two spellings, the configured one and the final one,
 * with no filesystem call, so a path outside every root gets the same answer
 * whether or not it exists, and nothing outside is ever opened (a share, a
 * named pipe, a device, a FIFO). The opened file is then checked against
 * the final path, as before.
 */
typedef struct {
    const char *final; /* as modrb_final_path_handle (or realpath) gives it */
#ifdef _WIN32
    const wchar_t *spelled[2]; /* modrb_win_norm's form, UTF-16; or NULL */
#else
    const char *spelled[2];
#endif
} modrb_root_t;

#ifdef _WIN32
/* Reserved device names: Windows opens the device for them in any directory,
 * with any extension and trailing spaces ("nul .txt"), in any case. */
static const char *const modrb_dos_devices[] = {
    "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", NULL};

static int modrb_win_device(const char *seg, apr_size_t len) {
    apr_size_t n = 0;
    const unsigned char *u = (const unsigned char *)seg;
    int i;

    while (n < len && seg[n] != '.') {
        n++;
    }

    while (n > 0 && seg[n - 1] == ' ') {
        n--;
    }

    for (i = 0; modrb_dos_devices[i] != NULL; i++) {
        if (strlen(modrb_dos_devices[i]) == n &&
            strncasecmp(seg, modrb_dos_devices[i], n) == 0) {
            return 1;
        }
    }

    if (n < 4 ||
        (strncasecmp(seg, "COM", 3) != 0 && strncasecmp(seg, "LPT", 3) != 0)) {
        return 0;
    }

    /* COM0-COM9, LPT0-LPT9, and the superscript digits 1-3 (UTF-8 C2 B9,
     * C2 B2, C2 B3) that Windows also treats as devices. */
    if (n == 4) {
        return u[3] >= '0' && u[3] <= '9';
    }

    return n == 5 && u[3] == 0xC2 &&
           (u[4] == 0xB9 || u[4] == 0xB2 || u[4] == 0xB3);
}

/* A name Windows would open under another name than the one checked, or
 * not as a file: a trailing dot or space (Win32 strips them), a stream
 * (":"), a wildcard or control character, a device name. */
static int modrb_win_bad_seg(const char *seg, apr_size_t len) {
    apr_size_t i;

    if (len == 0 || seg[len - 1] == '.' || seg[len - 1] == ' ') {
        return 1;
    }

    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)seg[i];

        if (c < 0x20 || strchr("<>:\"|?*", c) != NULL) {
            return 1;
        }
    }

    return modrb_win_device(seg, len);
}

/*
 * Finding 39: a Windows path in one spelling, from the string alone (no
 * filesystem call): X:\a\b or \\server\share\a\b, every separator a single
 * backslash, no "." segments, each ".." applied. NULL when it is anything
 * else: *relative is set for a drive-relative (C:a) or rooted (\a) path;
 * otherwise it is refused as outside: \\?\ and \\.\ (which skip Win32's own
 * normalization), a ".." above the drive or share, or a segment that
 * modrb_win_bad_seg refuses. The file is then opened by this spelling.
 */
static char *modrb_win_norm(apr_pool_t *p, const char *path, int *relative) {
    apr_size_t len = strlen(path);
    char *in = apr_pstrmemdup(p, path, len);
    char *out = apr_palloc(p, len + 2);
    apr_size_t o, base;
    char *s;

    *relative = 0;
    for (s = in; *s != '\0'; s++) {
        if (*s == '/') {
            *s = '\\';
        }
    }

    if (((in[0] | 0x20) >= 'a' && (in[0] | 0x20) <= 'z') && in[1] == ':') {
        if (in[2] != '\\') {
            *relative = 1;
            return NULL;
        }

        out[0] = in[0];
        out[1] = ':';
        o = 2;
        s = in + 3;
    } else if (in[0] == '\\' && in[1] == '\\') {
        char *server = in + 2;
        char *share = strchr(server, '\\');
        char *end;

        /* "?" and "." as the server are \\?\ and \\.\ (refused by
         * modrb_win_bad_seg); neither name may be empty. */
        if (share == NULL ||
            modrb_win_bad_seg(server, (apr_size_t)(share - server))) {
            return NULL;
        }

        share++;
        end = strchr(share, '\\');
        if (end == NULL) {
            end = share + strlen(share);
        }

        if (modrb_win_bad_seg(share, (apr_size_t)(end - share))) {
            return NULL;
        }

        o = (apr_size_t)(end - in);
        memcpy(out, in, o);
        s = *end != '\0' ? end + 1 : end;
    } else {
        *relative = 1;
        return NULL;
    }

    base = o;
    while (*s != '\0') {
        char *e = strchr(s, '\\');
        apr_size_t n = e != NULL ? (apr_size_t)(e - s) : strlen(s);

        if (n == 0 || (n == 1 && s[0] == '.')) {
            /* a repeated separator or "." */
        } else if (n == 2 && s[0] == '.' && s[1] == '.') {
            if (o == base) {
                return NULL; /* above the drive or share */
            }

            while (out[o - 1] != '\\') {
                o--;
            }
            o--;
        } else {
            if (modrb_win_bad_seg(s, n)) {
                return NULL;
            }

            out[o++] = '\\';
            memcpy(out + o, s, n);
            o += n;
        }

        s += n;
        if (*s != '\0') {
            s++;
        }
    }

    if (o == base) {
        out[o++] = '\\'; /* X:\ or \\server\share\ */
    }
    out[o] = '\0';

    return out;
}

/* UTF-8 to UTF-16, *n its length without the NUL. NULL if not UTF-8. */
static wchar_t *modrb_wide(apr_pool_t *p, const char *s, int *n) {
    int len =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    wchar_t *w;

    if (len <= 0) {
        return NULL;
    }

    w = apr_palloc(p, (apr_size_t)len * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, len);
    *n = len - 1;

    return w;
}

/* A final path (\\?\C:\a, \\?\UNC\server\share\a) as modrb_win_norm spells
 * it, in UTF-16; NULL if it can't be. */
static const wchar_t *modrb_win_spelling(apr_pool_t *p, const char *path) {
    char *norm;
    int relative;
    int n;

    if (strncmp(path, "\\\\?\\UNC\\", 8) == 0) {
        path = apr_pstrcat(p, "\\\\", path + 8, NULL);
    } else if (strncmp(path, "\\\\?\\", 4) == 0) {
        path += 4;
    }

    norm = modrb_win_norm(p, path, &relative);

    return norm != NULL ? modrb_wide(p, norm, &n) : NULL;
}

/* path (n units) is root or lies below it, in any case: the file systems'
 * own comparison (CompareStringOrdinal ignoring case), whole names only. */
static int modrb_win_under(const wchar_t *path, int n, const wchar_t *root) {
    int len = (int)wcslen(root);

    if (len == 0 || n < len ||
        CompareStringOrdinal(path, len, root, len, TRUE) != CSTR_EQUAL) {
        return 0;
    }

    return root[len - 1] == L'\\' || n == len || path[len] == L'\\';
}
#endif

/* path is root itself or lies below it. Both are final paths. */
static int modrb_path_under(const char *path, const char *root) {
    apr_size_t n = strlen(root);

    if (n == 0 || strncmp(path, root, n) != 0) {
        return 0;
    }

    if (root[n - 1] == '/' || root[n - 1] == '\\') {
        return 1; /* a drive or file system root */
    }

    return path[n] == '/' || path[n] == '\\';
}

/*
 * RubySendfileRoot <dir> (step 5c): a directory whose files the app may hand
 * to httpd to send, as a body's to_path or an X-Sendfile header. Repeatable;
 * a section that sets any replaces the outer section's list. Relative paths
 * resolve against ServerRoot. The directory must exist. A path must name it
 * as configured or by its final path (junctions and symlinks resolved), and
 * the opened file's final path must lie under the final path (finding 39).
 */
static const char *modrb_add_sendfile_root(cmd_parms *cmd, void *dcfg,
                                           const char *arg) {
    modrb_dir_cfg_t *cfg = dcfg;
    apr_finfo_t finfo;
    apr_status_t rv;
    const char *dir;
    const char *final;
    modrb_root_t *root;

    dir = ap_server_root_relative(cmd->pool, arg);
    if (dir == NULL) {
        return apr_pstrcat(cmd->pool, "RubySendfileRoot: invalid path ", arg,
                           NULL);
    }

    rv = apr_stat(&finfo, dir, APR_FINFO_TYPE, cmd->temp_pool);
    if (rv != APR_SUCCESS) {
        return apr_psprintf(
            cmd->pool, "RubySendfileRoot: %s does not exist (%pm)", dir, &rv);
    }

    if (finfo.filetype != APR_DIR) {
        return apr_psprintf(cmd->pool,
                            "RubySendfileRoot: %s is not a directory", dir);
    }

    final = modrb_final_dir(cmd->pool, dir);
    if (final == NULL) {
        return apr_psprintf(cmd->pool, "RubySendfileRoot: could not resolve %s",
                            dir);
    }

    root = apr_pcalloc(cmd->pool, sizeof(*root));
    root->final = final;
#ifdef _WIN32
    {
        int relative;
        int n;
        const char *norm = modrb_win_norm(cmd->pool, dir, &relative);

        root->spelled[0] =
            norm != NULL ? modrb_wide(cmd->pool, norm, &n) : NULL;
        root->spelled[1] = modrb_win_spelling(cmd->pool, final);
    }
#else
    root->spelled[0] = dir;
    root->spelled[1] = final;
#endif

    if (root->spelled[0] == NULL && root->spelled[1] == NULL) {
        return apr_psprintf(cmd->pool,
                            "RubySendfileRoot: %s has no spelling a file's "
                            "path could be checked against",
                            dir);
    }

    if (cfg->sendfile_roots == NULL) {
        cfg->sendfile_roots =
            apr_array_make(cmd->pool, 2, sizeof(modrb_root_t *));
    }

    APR_ARRAY_PUSH(cfg->sendfile_roots, modrb_root_t *) = root;
    cfg->sendfile_server = cmd->server; /* one section is in one server */

    return NULL;
}

/*
 * Finding 39: path's spelling for the open, if it names a file under one of
 * roots by the root's configured or final spelling (no filesystem call).
 * NULL with *rc set otherwise. Windows: modrb_win_norm, compared ignoring
 * case. Unix: apr_filepath_merge's NOTABOVEROOT test (a plain string
 * compare, whole names only, ".." applied by name), case-sensitive.
 */
static const char *modrb_root_spelling(apr_pool_t *p,
                                       const apr_array_header_t *roots,
                                       const char *path, modrb_file_rc_t *rc) {
    int i, j;
#ifdef _WIN32
    int relative;
    int n;
    const wchar_t *w;
    const char *norm = modrb_win_norm(p, path, &relative);

    if (norm == NULL) {
        *rc = relative ? MODRB_FILE_RELATIVE : MODRB_FILE_OUTSIDE;
        return NULL;
    }

    w = modrb_wide(p, norm, &n);
    for (i = 0; w != NULL && i < roots->nelts; i++) {
        const modrb_root_t *root = APR_ARRAY_IDX(roots, i, modrb_root_t *);

        for (j = 0; j < 2; j++) {
            if (root->spelled[j] != NULL &&
                modrb_win_under(w, n, root->spelled[j])) {
                return norm;
            }
        }
    }
#else
    char *norm;

    /* merge would take a relative path as one below the root */
    if (path[0] != '/') {
        *rc = MODRB_FILE_RELATIVE;
        return NULL;
    }

    for (i = 0; i < roots->nelts; i++) {
        const modrb_root_t *root = APR_ARRAY_IDX(roots, i, modrb_root_t *);

        for (j = 0; j < 2; j++) {
            if (apr_filepath_merge(&norm, root->spelled[j], path,
                                   APR_FILEPATH_NOTABOVEROOT |
                                       APR_FILEPATH_NOTRELATIVE,
                                   p) == APR_SUCCESS) {
                return norm;
            }
        }
    }
#endif

    *rc = MODRB_FILE_OUTSIDE;

    return NULL;
}

/*
 * Step 5c: open path for a file response, if it is a regular file under one
 * of roots: by its name first (modrb_root_spelling, which also gives the
 * spelling that is opened), then by the opened file's final path. Called by
 * the worker before the commit, without the GVL; the file lives in r->pool,
 * as with httpd's own default handler, so core's setaside of file buckets
 * and the pool's cleanup handle its lifetime (never closed explicitly once
 * sent). On Windows APR opens with FILE_SHARE_DELETE (apr open.c:345-346),
 * so the app may delete the file while it is being sent. On Unix the open is
 * non-blocking, so a FIFO with no writer is refused at once instead of
 * holding the worker; a regular file gets blocking mode back.
 */
modrb_file_rc_t modrb_file_open(request_rec *r, const apr_array_header_t *roots,
                                const char *path, apr_file_t **fp,
                                apr_off_t *len, apr_status_t *rv) {
    modrb_file_rc_t rc;
    const char *final;
    apr_file_t *f;
    apr_finfo_t finfo;
    apr_int32_t flags =
        APR_FOPEN_READ | APR_FOPEN_BINARY | APR_FOPEN_SENDFILE_ENABLED;
    int i;

    *rv = APR_SUCCESS;
    *fp = NULL;

    if (roots == NULL || roots->nelts == 0) {
        return MODRB_FILE_OUTSIDE;
    }

    path = modrb_root_spelling(r->pool, roots, path, &rc);
    if (path == NULL) {
        return rc;
    }

#ifndef _WIN32
    flags |= APR_FOPEN_NONBLOCK;
#endif

    *rv = apr_file_open(&f, path, flags, APR_OS_DEFAULT, r->pool);
    if (*rv != APR_SUCCESS) {
        apr_status_t srv = apr_stat(&finfo, path, APR_FINFO_TYPE, r->pool);

        if (APR_STATUS_IS_ENOENT(*rv) || APR_STATUS_IS_ENOTDIR(*rv) ||
            APR_STATUS_IS_ENOENT(srv)) {
            return MODRB_FILE_NOT_FOUND;
        }

        if (srv == APR_SUCCESS && finfo.filetype != APR_REG) {
            return MODRB_FILE_NOT_REGULAR; /* Windows won't open a dir */
        }

        return MODRB_FILE_ERROR;
    }

    *rv = apr_file_info_get(&finfo, APR_FINFO_TYPE | APR_FINFO_SIZE, f);
    if (*rv != APR_SUCCESS) {
        apr_file_close(f);
        return MODRB_FILE_ERROR;
    }

    if (finfo.filetype != APR_REG) {
        apr_file_close(f);
        return MODRB_FILE_NOT_REGULAR;
    }

#ifndef _WIN32
    {
        apr_os_file_t fd;
        int fl = -1;

        if (apr_os_file_get(&fd, f) == APR_SUCCESS) {
            fl = fcntl(fd, F_GETFL);
        }

        if (fl == -1 || fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) == -1) {
            *rv = fl == -1 ? APR_EGENERAL : APR_FROM_OS_ERROR(errno);
            apr_file_close(f);
            return MODRB_FILE_ERROR;
        }
    }
#endif

    final = modrb_final_path_file(r->pool, f, path);
    if (final == NULL) {
        apr_file_close(f);
        return MODRB_FILE_ERROR;
    }

    for (i = 0; i < roots->nelts; i++) {
        const modrb_root_t *root = APR_ARRAY_IDX(roots, i, modrb_root_t *);

        if (modrb_path_under(final, root->final)) {
            *fp = f;
            *len = finfo.size;
            return MODRB_FILE_OK;
        }
    }

    apr_file_close(f);

    return MODRB_FILE_OUTSIDE;
}

#define MODRB_PASS_ENV_HELP                                                    \
    "Environment variable NAME for the Ruby VM's process, from the Define "    \
    "or httpd environment variable SOURCE (default NAME)"

static const command_rec modrb_cmds[] = {
    /* Beside core's, with its arguments, contexts and help (core.c), so that
     * every error reads the same. */
    AP_INIT_TAKE12("Define", modrb_define_read, NULL,
                   EXEC_ON_READ | ACCESS_CONF | RSRC_CONF,
                   "Define a variable, optionally to a value.  Same as "
                   "passing -D to the command line."),
    AP_INIT_TAKE1("UnDefine", modrb_undefine_read, NULL,
                  EXEC_ON_READ | ACCESS_CONF | RSRC_CONF,
                  "Undefine the existence of a variable. Undo a Define."),
    AP_INIT_FLAG("RubyHandler", modrb_set_handler, NULL, ACCESS_CONF,
                 "On to serve this location with the Ruby application"),
    AP_INIT_TAKE1("RubyTimeout", modrb_set_timeout, NULL, ACCESS_CONF,
                  "Seconds from the end of a request's body to the start of "
                  "its response, 0 to disable"),
    AP_INIT_TAKE1("RubyIdleTimeout", modrb_set_idle_timeout, NULL, ACCESS_CONF,
                  "Seconds the application may go without producing more of "
                  "a started response (default RubyTimeout), 0 to disable"),
    AP_INIT_TAKE1("RubyApp", modrb_set_app, NULL, RSRC_CONF,
                  "Path to a Ruby file that evaluates to a Rack application"),
    AP_INIT_TAKE1("RubyThreads", modrb_set_threads, NULL, RSRC_CONF,
                  "Number of Ruby worker threads per child, 1 to 256"),
    AP_INIT_TAKE2("RubyEnv", modrb_set_env, NULL, RSRC_CONF,
                  "Environment variable NAME VALUE for the Ruby VM's process"),
    /* Twice, and in this order: httpd looks for EXEC_ON_READ in the entry
     * registered last (config.c, ap_build_config_sub). */
    AP_INIT_RAW_ARGS("RubyPassEnv", modrb_pass_env, NULL, RSRC_CONF,
                     MODRB_PASS_ENV_HELP),
    AP_INIT_RAW_ARGS("RubyPassEnv", modrb_pass_env_read, NULL,
                     RSRC_CONF | EXEC_ON_READ, MODRB_PASS_ENV_HELP),
    AP_INIT_TAKE1("RubyAppDir", modrb_set_app_dir, NULL, RSRC_CONF,
                  "Working directory for the child process running the Ruby "
                  "app (absolute, or relative to ServerRoot)"),
    AP_INIT_TAKE1("RubyTempDir", modrb_set_temp_dir, NULL, RSRC_CONF,
                  "Directory for request bodies larger than RubyInputMemory "
                  "(absolute, or relative to ServerRoot)"),
    AP_INIT_TAKE1("RubyInputMemory", modrb_set_input_memory, NULL, ACCESS_CONF,
                  "Largest request body kept in memory, in bytes; larger "
                  "ones go to a file in RubyTempDir (0: always)"),
    AP_INIT_TAKE1("RubySendfileRoot", modrb_add_sendfile_root, NULL,
                  ACCESS_CONF,
                  "Directory whose files the app may have httpd send (a "
                  "body's to_path, an X-Sendfile header); repeatable"),
    AP_INIT_TAKE1("RubyAppAbort", modrb_set_app_abort, NULL, RSRC_CONF,
                  "restart (default): a new child when the app ends the Ruby "
                  "VM, 503 once it has done so too often; ignore: log it"),
    AP_INIT_TAKE1("RubyStdout", modrb_set_output, (void *)1, RSRC_CONF,
                  "errorlog (default): the app's stdout into the error log, "
                  "one entry per line; inherit: leave it as it is"),
    AP_INIT_TAKE1("RubyStderr", modrb_set_output, (void *)2, RSRC_CONF,
                  "errorlog (default): the app's stderr into the error log, "
                  "one entry per line; inherit: leave it as it is (raw)"),
    AP_INIT_TAKE1("RubyOutputLevel", modrb_set_output_level, NULL, RSRC_CONF,
                  "Log level of the captured stdout and stderr lines "
                  "(default notice, always logged)"),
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
    int nlen =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, NULL, 0);
    int vlen =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1, NULL, 0);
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
 * RAILS_ENV). The parent process never runs child_init. Logs a count and
 * file:line only (finding 48: a name may be a mistyped ${SECRET}).
 * Returns 0 if any variable could not be set.
 */
static int modrb_env_apply(apr_pool_t *p, server_rec *s,
                           const modrb_srv_cfg_t *cfg) {
    int set = 0;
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
                         "mod_rb: %s at %s:%d could not be set (error %d%s)",
                         e->directive, e->file, e->line, rc,
                         rc == EILSEQ ? ", not valid UTF-8" : "");
            ok = 0;
            continue;
        }

        set++;
    }

    if (set > 0) {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb: environment set: %d variable%s", set,
                     set == 1 ? "" : "s");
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

/*
 * Spooling request bodies (finding 30). The directory is resolved once per
 * child (modrb_temp_dir_init); NULL means spooling is unavailable, and a body
 * over RubyInputMemory then gets 500.
 */
static const char *modrb_temp_dir = NULL;

static void modrb_temp_dir_init(apr_pool_t *p, server_rec *s,
                                const modrb_srv_cfg_t *cfg) {
    const char *dir = cfg->temp_dir;
    apr_file_t *f;
    apr_status_t rv;

    if (dir == NULL) {
        rv = apr_temp_dir_get(&dir, p);
        if (rv != APR_SUCCESS) {
            ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                         "mod_rb: no temporary directory found (set "
                         "RubyTempDir); request bodies over RubyInputMemory "
                         "will get 500");
            return;
        }
    }

    rv = modrb_spool_create(p, dir, &f);
    if (rv != APR_SUCCESS) {
        ap_log_error(APLOG_MARK, APLOG_ERR, rv, s,
                     "mod_rb: cannot create files in %s%s; request bodies "
                     "over RubyInputMemory will get 500",
                     dir, cfg->temp_dir != NULL ? " (RubyTempDir)" : "");
        return;
    }

    apr_file_close(f);
    modrb_temp_dir = dir;

    ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                 "mod_rb: large request bodies are spooled to %s%s", dir,
                 cfg->temp_dir != NULL ? " (RubyTempDir)"
                                       : " (the process's temporary "
                                         "directory; no RubyTempDir)");
}

static void modrb_child_init(apr_pool_t *p, server_rec *s) {
    modrb_srv_cfg_t *cfg = ap_get_module_config(s->module_config, &rb_module);
    const char *app_path = cfg->app_path;

#ifdef __linux__
    modrb_sup_child_init();
#endif
#ifndef _WIN32
    /* Before the VM thread exists (finding 25). */
    modrb_tramp_install(s);
#endif

    /* Finding 18: before ruby_init, which keeps it and chains to it. */
    modrb_crash_guard_process();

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

    /* After RubyEnv (TMP, TEMP and TMPDIR may come from it). */
    modrb_temp_dir_init(p, s, cfg);

    /* Finding 33: an app that aborted too often in this httpd's run isn't
     * loaded again; every request gets 503 (debug line each). */
    if (modrb_abort_child_init(p, s) &&
        cfg->app_abort != MODRB_APP_ABORT_IGNORE) {
        if (app_path != NULL) {
            ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                         "mod_rb: not loading %s: the app aborted too often; "
                         "serving 503 until httpd is restarted",
                         app_path);
        }
        return;
    }

    /* Finding 29: before the VM thread exists, so before ruby_sysinit.
     * Only with an app: without one nothing of mod_rb's writes there. */
    if (app_path != NULL) {
        modrb_output_child_init(p, s, cfg);
    }

    modrb_vm_start(p, modrb_srv(s), app_path, cfg->app_kind, cfg->threads,
                   cfg->app_abort);
}

/* How much one ap_get_brigade call asks for while reading a request body. */
#define MODRB_READ_BYTES (64 * 1024)

/*
 * A read of the request body failed. httpd's own input filter has already
 * answered and logged what it detected itself (LimitRequestBody: 413 and
 * AH01588/AH01591 at info), and returns AP_FILTER_ERROR, which is passed on
 * untouched; anything else is mapped as httpd maps it. A timed-out read
 * (mod_reqtimeout's RequestReadTimeout, AH01382) is 408: on Windows it comes
 * back as the socket's own WSAETIMEDOUT (OS 10060), which
 * ap_map_http_request_error's exact APR_TIMEUP/APR_ETIMEDOUT cases miss
 * (http_filters.c:1595-1615) and would turn into 400, so APR's
 * APR_STATUS_IS_* tests, which know the Windows codes, come first. Both are
 * the client's doing: info, not error.
 */
static int modrb_read_failed(request_rec *r, apr_status_t rv) {
    int status = APR_STATUS_IS_TIMEUP(rv) || APR_STATUS_IS_ETIMEDOUT(rv)
                     ? HTTP_REQUEST_TIME_OUT
                     : ap_map_http_request_error(rv, HTTP_BAD_REQUEST);

    if (status != AP_FILTER_ERROR) {
        ap_log_rerror(APLOG_MARK, APLOG_INFO, rv, r,
                      status == HTTP_REQUEST_TIME_OUT
                          ? "mod_rb: the request body did not arrive in time"
                          : "mod_rb: could not read the request body (client "
                            "gone?)");
    }

    return status;
}

/* The answer to modrb_input_spool's or modrb_input_append's result
 * (req_queue.c, per-vhost apps F4a): OK, or a logged 500. */
static int modrb_spool_answer(request_rec *r, modrb_spool_rc_t rc,
                              apr_status_t rv) {
    switch (rc) {
    case MODRB_SPOOL_OK:
        return OK;
    case MODRB_SPOOL_NONE:
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                      "mod_rb: the request body is larger than "
                      "RubyInputMemory and no spool directory is usable "
                      "(see the startup lines)");
        break;
    default:
        ap_log_rerror(APLOG_MARK, APLOG_ERR, rv, r,
                      "mod_rb: could not spool the request body to %s",
                      modrb_temp_dir);
        break;
    }

    return HTTP_INTERNAL_SERVER_ERROR;
}

/*
 * Read the whole request body before the request is queued (finding 30):
 * up to limit bytes into memory, anything larger into a spool file (from the
 * start when Content-Length says so), so neither an upload's size nor its
 * pace reaches the Ruby side. Each brigade is written out and emptied
 * before the next is read, so memory stays at one read's worth. Slow or
 * stalled clients are bounded by httpd: mod_reqtimeout (RequestReadTimeout)
 * and Timeout per read; sizes by LimitRequestBody.
 */
int modrb_read_body(request_rec *r, apr_off_t limit, modrb_input_t *in) {
    apr_bucket_brigade *bb;
    const char *cl = apr_table_get(r->headers_in, "Content-Length");
    int seen_eos = 0;
    int rc = OK;

    if (cl != NULL) {
        apr_off_t clen;
        char *end;

        /* HTTP_IN has already refused an invalid one. */
        if (apr_strtoff(&clen, cl, &end, 10) == APR_SUCCESS && *end == '\0') {
            if (clen > limit) {
                apr_status_t rv;
                modrb_spool_rc_t src =
                    modrb_input_spool(in, modrb_temp_dir, &rv);

                rc = modrb_spool_answer(r, src, rv);
                if (rc != OK) {
                    return rc;
                }
            } else if (clen > 0) {
                in->mem = apr_palloc(in->own, (apr_size_t)clen);
                in->mem_cap = (apr_size_t)clen;
            }
        }
    }

    bb = apr_brigade_create(r->pool, r->connection->bucket_alloc);

    while (!seen_eos && rc == OK) {
        apr_bucket *b;
        apr_status_t rv;

        rv = ap_get_brigade(r->input_filters, bb, AP_MODE_READBYTES,
                            APR_BLOCK_READ, MODRB_READ_BYTES);
        if (rv != APR_SUCCESS) {
            rc = modrb_read_failed(r, rv);
            break;
        }

        for (b = APR_BRIGADE_FIRST(bb); b != APR_BRIGADE_SENTINEL(bb);
             b = APR_BUCKET_NEXT(b)) {
            const char *data;
            apr_size_t n;

            if (APR_BUCKET_IS_EOS(b)) {
                seen_eos = 1;
                break;
            }

            if (APR_BUCKET_IS_METADATA(b)) {
                continue;
            }

            rv = apr_bucket_read(b, &data, &n, APR_BLOCK_READ);
            if (rv != APR_SUCCESS) {
                rc = modrb_read_failed(r, rv);
                break;
            }

            if (n > 0) {
                modrb_spool_rc_t src =
                    modrb_input_append(in, limit, modrb_temp_dir, data, n, &rv);

                rc = modrb_spool_answer(r, src, rv);
                if (rc != OK) {
                    break;
                }
            }
        }

        apr_brigade_cleanup(bb);
    }

    apr_brigade_destroy(bb);

    return rc;
}

/* A heap bucket's free function: data is a chunk's data[] (modrb_chunk_t),
 * handed over without a copy. */
static void modrb_chunk_bucket_free(void *data) {
    free((char *)data - offsetof(modrb_chunk_t, data));
}

/*
 * End a response that failed after its start: what bb still has, then an error
 * bucket and EOS (see modrb_send_body). The data goes out on its own first: an
 * error bucket in the brigade that sends the headers makes the header filter
 * drop the brigade and answer with an error page instead
 * (http_filters.c:1513-1518), which would make the outcome depend on how fast
 * the app failed.
 */
void modrb_pass_broken(request_rec *r, apr_bucket_brigade *bb) {
    apr_bucket_alloc_t *alloc = r->connection->bucket_alloc;

    if (!APR_BRIGADE_EMPTY(bb)) {
        APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_flush_create(alloc));
        ap_pass_brigade(r->output_filters, bb);
        apr_brigade_cleanup(bb);
    }
    APR_BRIGADE_INSERT_TAIL(
        bb, ap_bucket_error_create(HTTP_BAD_GATEWAY, NULL, r->pool, alloc));
    APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_eos_create(alloc));
    ap_pass_brigade(r->output_filters, bb);
    apr_brigade_cleanup(bb);
}

/*
 * Step 5c: a file is the response's body. One brigade, file buckets plus EOS,
 * as httpd's default handler sends a static file: Content-Length from the
 * file's size (replacing the app's, e.g. Rack::Sendfile's "0"), EnableSendfile
 * and EnableMMAP apply, HEAD drops the body, and httpd's byterange filter
 * serves Range requests (finding 31: for file bodies only).
 */
int modrb_send_file(request_rec *r, apr_file_t *file, apr_off_t len) {
    conn_rec *c = r->connection;
    apr_bucket_brigade *bb = apr_brigade_create(r->pool, c->bucket_alloc);
    apr_status_t rv;

    apr_table_unset(r->headers_out, "Content-Length");
    ap_set_content_length(r, len);

    if (len > 0) {
        apr_brigade_insert_file(bb, file, 0, len, r->pool);
    }
    APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_eos_create(c->bucket_alloc));

    rv = ap_pass_brigade(r->output_filters, bb);
    apr_brigade_cleanup(bb);

    if (rv != APR_SUCCESS || c->aborted) {
        ap_log_rerror(APLOG_MARK, APLOG_INFO, rv, r,
                      "mod_rb: sending the file response failed (client "
                      "gone or too slow)");
    }

    return OK;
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

    /* Step 5c: the body is a file; the worker committed with eof and has moved
     * on. */
    if (req->file != NULL) {
        return modrb_send_file(r, req->file, req->file_len);
    }

    for (;;) {
        modrb_chunk_t *list;
        int eof;
        int broken;
        apr_status_t rv;

        apr_thread_mutex_lock(req->mutex);

        /* The worker signals every chunk and the end; the tick is only a
         * safety net. */
        while (req->head == NULL && !req->eof && !req->broken && !req->done &&
               !req->flush) {
            apr_thread_cond_timedwait(req->cond, req->mutex, MODRB_WAIT_TICK);
        }

        /* An app's flush (step 5b) needs no data: the FLUSH below sends
         * the headers. */
        req->flush = 0;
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
            modrb_pass_broken(r, bb);
            ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                          "mod_rb: response truncated after %" APR_OFF_T_FMT
                          " body bytes: the app failed after it started "
                          "(see the worker's line)",
                          sent);
            return OK;
        }

        if (eof) {
            APR_BRIGADE_INSERT_TAIL(bb, apr_bucket_eos_create(c->bucket_alloc));
        } else {
            APR_BRIGADE_INSERT_TAIL(bb,
                                    apr_bucket_flush_create(c->bucket_alloc));
        }

        rv = ap_pass_brigade(r->output_filters, bb);
        apr_brigade_cleanup(bb);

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

    const modrb_srv_cfg_t *scfg;
    modrb_dir_cfg_t *dcfg = ap_get_module_config(r->per_dir_config, &rb_module);
    if (dcfg == NULL || dcfg->enabled != 1) {
        return DECLINED;
    }

    /* Per-vhost apps: a vhost's own app has a process of its own, and the main
     * config's app must never answer for it. So this comes before anything
     * looks at the VM. */
    scfg = ap_get_module_config(r->server->module_config, &rb_module);
    if (scfg->vhost_app) {
        return modrb_app_handler(r, dcfg, scfg->app);
    }

    /* Finding 44: a refusal already known gets its 503 before the body is
     * read (and spooled): the client's upload is not waited for. Closing
     * the connection tells httpd not to read it either (a 503 already
     * does, ap_discard_request_body); a full queue shows only at the push
     * below. */
    why = modrb_vm_refusal();
    if (why != MODRB_REFUSE_NONE) {
        modrb_refusal_note(modrb_srv(r->server), why);
        r->connection->keepalive = AP_CONN_CLOSE;
        return HTTP_SERVICE_UNAVAILABLE;
    }

    /* what is escaped: it goes into error-log lines after the commit. */
    req = modrb_req_create(
        r->pool, modrb_srv(r->server),
        ap_escape_logitem(r->pool,
                          apr_pstrcat(r->pool, r->method, " ", r->uri, NULL)));
    if (req == NULL) {
        ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                      "mod_rb: could not create the request record");
        return HTTP_INTERNAL_SERVER_ERROR;
    }
    req->host = r;

    {
        int rc;

        req->input = modrb_input_create();
        rc = req->input != NULL
                 ? modrb_read_body(r, modrb_input_limit(dcfg), req->input)
                 : HTTP_INTERNAL_SERVER_ERROR;

        if (rc != OK) {
            /* Both references: the body (and any spool file) goes now. */
            modrb_req_release(req); /* the queue's reference, never used */
            modrb_req_release(req);
            return rc;
        }
    }

    /* What the worker builds the Rack env from: it reads this, not r. */
    modrb_reqview_build(r, req);

    /* RubyTimeout starts now that the whole body is here (finding 30): it
     * measures the app, not the upload, which httpd bounds itself. A request
     * requeued after its worker died keeps this time. */
    req->queued = apr_time_now();

    rv = modrb_vm_submit(req, &why);
    if (rv != APR_SUCCESS) {
        if (why != MODRB_REFUSE_NONE) {
            /* No app, no worker, or stopping: one line per window. */
            modrb_refusal_note(modrb_srv(r->server), why);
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

    /* The same budget modrb_call_app applies, counted from req->queued. */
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

        /* Finding 31: httpd's byterange filter serves Range on any 200
         * that reaches it in one brigade with EOS, which for an app's body
         * depended on whether it ended before the commit. Ranges are for
         * file bodies only (step 5c); the app has already seen the header,
         * and an app that answers a Range itself sets Content-Range, which
         * the filter leaves alone anyway. */
        if (req->file == NULL) {
            apr_table_unset(r->headers_in, "Range");
        }

        rc = modrb_send_body(r, req);
        modrb_req_release(req);

        return rc;
    }

    modrb_req_release(req);

    if (!done) {
        if (why != MODRB_REFUSE_NONE) {
            modrb_refusal_note(modrb_srv(r->server), why);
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

#if defined(_MSC_FULL_VER)
#define MODRB_COMPILER "MSVC " MODRB_STR(_MSC_FULL_VER)
#elif defined(__clang__)
#define MODRB_COMPILER "clang " __clang_version__
#elif defined(__GNUC__)
#define MODRB_COMPILER "gcc " __VERSION__
#else
#define MODRB_COMPILER "an unknown compiler"
#endif

#ifndef MODRB_SUPERVISOR
/* Per-vhost apps, finding 5b: where a vhost's app has no process (app_sup.c),
 * one line for each such vhost at every start: not after the first of httpd's
 * two reads at startup. */
static void modrb_vhost_apps_note(server_rec *s) {
    if (ap_state_query(AP_SQ_MAIN_STATE) == AP_SQ_MS_CREATE_PRE_CONFIG) {
        return;
    }

    for (; s != NULL; s = s->next) {
        const modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        if (cfg->vhost_app) {
            ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                         "mod_rb: the RubyApp in the <VirtualHost> %s (%s:%d) "
                         "is not served yet: this version can't start its "
                         "process; its requests will get 503",
                         s->server_hostname != NULL ? s->server_hostname : "?",
                         cfg->app_file, cfg->app_line);
        }
    }
}
#endif

static int modrb_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                             apr_pool_t *ptemp, server_rec *s) {
    /* Item 12: which mod_rb this is. Not added to the Server header
     * (ap_add_version_component): ServerTokens defaults to Full, so it
     * would advertise the version to every client. */
    if (strcmp(MODRB_REVISION, "unknown") == 0) {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb %s (revision unknown), built %s with %s",
                     MODRB_VERSION, __DATE__, MODRB_COMPILER);
    } else {
        ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
                     "mod_rb %s (r%s), built %s with %s", MODRB_VERSION,
                     MODRB_REVISION, __DATE__, MODRB_COMPILER);
    }
    modrb_log_versions(modrb_srv(s));
#ifndef MODRB_SUPERVISOR
    modrb_vhost_apps_note(s);
#endif

    /* The app abort counter (finding 33): a startup error if it can't be
     * set up, rather than restarting an aborting app without a limit. */
    return modrb_abort_post_config(pconf, ptemp, s);
}

#ifdef _WIN32
/*
 * Finding 51: each worker thread that ends must not leave a handle to itself.
 *
 * httpd's error log prints the tid field through apr_os_thread_current()
 * (log.c:650). On a thread APR didn't create, APR 1.7.6 duplicates a real
 * handle to the thread and caches it in a TLS slot that nothing ever closes
 * (threadproc/win32/thread.c:209-227; checked 2026-12-16: APR 1.8.x and
 * trunk do the same, and close it only through an apr_thread_t that wraps
 * it, which mod_rb never makes). Ruby creates the worker threads, and every
 * worker that logs once keeps that handle after it ends (one per killed
 * worker, at least: its exit line).
 *
 * The worker takes that handle itself when it starts (APR caches it, so its
 * later log lines get the same one) and keeps it in modrb_worker_handle.
 * The close runs at DLL_THREAD_DETACH, the thread's last code: Ruby can
 * still run app code on the thread after modrb_worker_exit returns (thread
 * end hooks, the report_on_exception write, thread.c:700-799 in Ruby 4.0.9).
 * At detach only DllMains and TLS callbacks are left; httpd 2.4.69, APR
 * 1.7.6 and apr-util 1.6.5 have none, and Ruby and its gems don't import
 * APR. DllMain makes only the CloseHandle (kernel32 under the loader lock,
 * per Microsoft's DllMain best practices) and no APR call. APR's slot can't
 * be cleared (libapr doesn't export its index), so it keeps the closed value
 * until the thread is gone. Only worker threads: an APR-created thread's
 * slot holds a handle APR owns and closes itself. Another APR line takes no
 * handle, so it leaks again rather than closes twice.
 */
static __declspec(thread) HANDLE modrb_worker_handle;

void modrb_worker_thread_mark(void) {
#if APR_MAJOR_VERSION == 1 && APR_MINOR_VERSION == 7
    modrb_worker_handle = apr_os_thread_current();
#endif
}

BOOL WINAPI DllMain(HINSTANCE dll, DWORD reason, LPVOID reserved) {
    (void)dll;
    (void)reserved;
    if (reason == DLL_THREAD_DETACH && modrb_worker_handle != NULL) {
        CloseHandle(modrb_worker_handle);
        modrb_worker_handle = NULL;
    }
    return TRUE;
}
#else
void modrb_worker_thread_mark(void) {}
#endif

static void modrb_register_hooks(apr_pool_t *p) {
    /* Finding 18: the child must finish mpm_winnt's listener handoff
     * (winnt_child_init, mpm_winnt.c:1661-1678) before the app loads, or a
     * load crash kills the parent: create_process is still waiting for the
     * child to take its listeners, and a child that dies there makes it
     * log AH00419 and exit. Other MPMs have no "mpm_winnt.c" hook, and
     * APR ignores a predecessor that isn't registered. */
    static const char *const modrb_child_init_pre[] = {"mpm_winnt.c", NULL};

    /* Before any module sees the config tree. */
    ap_hook_pre_config(modrb_pre_config, NULL, NULL, APR_HOOK_REALLY_FIRST);
    ap_hook_check_config(modrb_check_config, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_post_config(modrb_post_config, NULL, NULL, APR_HOOK_MIDDLE);
    ap_hook_child_init(modrb_child_init, modrb_child_init_pre, NULL,
                       APR_HOOK_MIDDLE);
#ifdef MODRB_SUPERVISOR
    /* Per-vhost apps, finding 6: their processes, once every other module has
     * accepted the config. */
    ap_hook_post_config(modrb_sup_post_config, NULL, NULL,
                        APR_HOOK_REALLY_LAST);
#endif
#ifdef __linux__
    ap_hook_monitor(modrb_sup_monitor, NULL, NULL, APR_HOOK_MIDDLE);
#endif
#ifdef _WIN32
    ap_hook_child_status(modrb_sup_child_status, NULL, NULL, APR_HOOK_MIDDLE);
#endif
    ap_hook_handler(modrb_handler, NULL, NULL, APR_HOOK_MIDDLE);
#ifndef _WIN32
    /* Item 9: the parent judges each child's exit (crash counting). Finding
     * 58: what a child still does for others as it ends for the app. */
    modrb_abort_hooks();
#endif
}

AP_DECLARE_MODULE(rb) = {
    STANDARD20_MODULE_STUFF,
    modrb_create_dir_cfg, /* per-directory config creator */
    modrb_merge_dir_cfg,  /* per-directory config merger */
    modrb_create_srv_cfg, /* per-server config creator  */
    modrb_merge_srv_cfg,  /* per-server config merger  */
    modrb_cmds,           /* command table            */
    modrb_register_hooks};
