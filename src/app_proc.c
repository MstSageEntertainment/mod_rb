/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * What httpd's parent needs to start a vhost app's process (per-vhost apps,
 * finding 6): the programs, modrb_host and modrb_watch, and the environment
 * they are given. app_sup.c starts them. Plain C with APR and httpd, no Ruby.
 *
 * The calls and their documentation:
 *   dladdr            https://man7.org/linux/man-pages/man3/dladdr.3.html
 *   GetModuleHandleExW, GetModuleFileNameW
 *     https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/
 *   an environment block's order
 *     https://learn.microsoft.com/en-us/windows/win32/procthread/changing-environment-variables
 */

#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* dladdr */
#endif
#endif

#include "mod_rb.h"

#include "apr_env.h"
#include "apr_file_info.h"
#include "apr_strings.h"
#include "apr_user.h"

#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include "unixd.h" /* ap_unixd_config */
#include <dlfcn.h>
#include <unistd.h>
#endif

/*
 * The directory, without its last separator, that the module (DLL, shared
 * object) holding addr was loaded from; NULL if unknown. addr is of data or of
 * an imported function, never of a thunk in this module.
 */
static const char *modrb_dir_of(apr_pool_t *p, const void *addr) {
    char *path;
    char *end;
#ifdef _WIN32
    HMODULE mod;
    wchar_t *w;
    DWORD size = MAX_PATH;
    DWORD n;
    int len;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)addr, &mod)) {
        return NULL;
    }

    /* It returns size if the path didn't fit. */
    for (;;) {
        w = apr_palloc(p, size * sizeof(wchar_t));
        n = GetModuleFileNameW(mod, w, size);
        if (n < size) {
            break;
        }
        size *= 2;
    }

    len = n == 0 ? 0
                 : WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1,
                                       NULL, 0, NULL, NULL);
    if (len <= 0) {
        return NULL;
    }
    path = apr_palloc(p, (apr_size_t)len);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, path, len, NULL, NULL);
    end = strrchr(path, '\\');
#else
    Dl_info info;

    /* The path given to dlopen, which httpd makes absolute. Any other would
     * mean a different file after a change of directory. */
    if (dladdr(addr, &info) == 0 || info.dli_fname == NULL ||
        info.dli_fname[0] != '/') {
        return NULL;
    }
    path = apr_pstrdup(p, info.dli_fname);
    end = strrchr(path, '/');
#endif

    if (end == NULL) {
        return NULL;
    }
    *end = '\0';

    return path;
}

/*
 * A program's path: beside this module's own file, where cmake --install puts
 * both, and nowhere else: not PATH, not the working directory. Returns NULL, or
 * why there is none, for the config error.
 */
const char *modrb_app_program(apr_pool_t *p, const char *name,
                              const char **program) {
    const char *dir = modrb_dir_of(p, &rb_module);
    apr_finfo_t finfo;
    apr_status_t rv;
    char *path;
#ifdef _WIN32
    char *c;
#endif

    if (dir == NULL) {
        return "can't tell where the module was loaded from";
    }

    path = apr_pstrcat(p, dir, "/", name, NULL);
#ifdef _WIN32
    for (c = path; *c != '\0'; c++) {
        if (*c == '\\') {
            *c = '/'; /* as httpd writes its paths */
        }
    }
#endif
    *program = path;
    rv = apr_stat(&finfo, *program, APR_FINFO_TYPE | APR_FINFO_PROT, p);
    if (rv != APR_SUCCESS && rv != APR_INCOMPLETE) {
        return apr_psprintf(p, "%s: %pm", *program, &rv);
    }
    if (finfo.filetype != APR_REG) {
        return apr_pstrcat(p, *program, " is not a file", NULL);
    }
#ifndef _WIN32
    if (!(finfo.protection & (APR_UEXECUTE | APR_GEXECUTE | APR_WEXECUTE))) {
        return apr_pstrcat(p, *program, " is not executable", NULL);
    }
#endif

    return NULL;
}

/* What a vhost app's process gets of httpd's own environment. */
static const char *const modrb_base_names[] = {
#ifdef _WIN32
    "SystemRoot",
    "windir",
    "SystemDrive",
    "ComSpec",
    "PATHEXT",
    "PATH",
    "TEMP",
    "TMP",
    "USERPROFILE",
    "NUMBER_OF_PROCESSORS",
    "PROCESSOR_ARCHITECTURE",
#else
    "PATH", "LANG", "LC_ALL", "TZ", "TMPDIR",
#endif
    NULL};

typedef struct {
    const char *name;
    const char *value;
} modrb_var_t;

/* A name that is already there gets the new spelling and value. */
static void modrb_var_set(apr_array_header_t *vars, const char *name,
                          const char *value) {
    modrb_var_t *v = NULL;
    int i;

    for (i = 0; i < vars->nelts && v == NULL; i++) {
        if (modrb_env_name_eq(APR_ARRAY_IDX(vars, i, modrb_var_t).name, name)) {
            v = &APR_ARRAY_IDX(vars, i, modrb_var_t);
        }
    }
    if (v == NULL) {
        v = apr_array_push(vars);
    }
    v->name = name;
    v->value = value;
}

#ifdef _WIN32
/* Windows wants the block sorted by name, ignoring case. The names are ASCII:
 * modrb_env_name_ok, and the list above. */
static int modrb_var_cmp(const void *a, const void *b) {
    const char *x = ((const modrb_var_t *)a)->name;
    const char *y = ((const modrb_var_t *)b)->name;

    while (*x != '\0' && apr_toupper(*x) == apr_toupper(*y)) {
        x++;
        y++;
    }

    return (unsigned char)apr_toupper(*x) - (unsigned char)apr_toupper(*y);
}

/*
 * The directories of the DLLs modrb_host is linked with, as this process has
 * them loaded, before path: without them it can't start, and Windows finds them
 * through PATH only. NULL if one is unknown.
 */
static const char *modrb_dll_path(apr_pool_t *p, const char *path) {
    const char *apr = modrb_dir_of(p, (const void *)apr_palloc);
    const char *ruby = modrb_dir_of(p, modrb_ruby_dll_address());

    if (apr == NULL || ruby == NULL) {
        return NULL;
    }

    return apr_pstrcat(p, apr, ";", ruby, path != NULL ? ";" : NULL, path,
                       NULL);
}
#else
/* HOME and USER of the account the process will run as: User's if httpd was
 * started by root, else httpd's own. Without a passwd entry, neither. */
static void modrb_account_vars(apr_pool_t *p, apr_array_header_t *vars) {
    uid_t uid = geteuid() == 0 ? ap_unixd_config.user_id : geteuid();
    char *name;
    char *home;

    if (apr_uid_name_get(&name, uid, p) != APR_SUCCESS) {
        return;
    }
    modrb_var_set(vars, "USER", name);
    if (apr_uid_homepath_get(&home, name, p) == APR_SUCCESS) {
        modrb_var_set(vars, "HOME", home);
    }
}
#endif

/*
 * The environment a vhost app's process is started with: "NAME=value" strings
 * in UTF-8, NULL-terminated. Built from nothing: the base list, then the app's
 * RubyEnv variables in place of it. RubyPassEnv's are not in it: they may be
 * secret, and go through the startup input (host_input.c). To be called once
 * the whole config has run, since User may come last. NULL if it can't be
 * built.
 */
const char *const *modrb_app_environ(apr_pool_t *p,
                                     const modrb_srv_cfg_t *cfg) {
    apr_array_header_t *vars = apr_array_make(p, 32, sizeof(modrb_var_t));
    const char **out;
    int i;

    for (i = 0; modrb_base_names[i] != NULL; i++) {
        char *value; /* UTF-8, on Windows too */

        if (apr_env_get(&value, modrb_base_names[i], p) == APR_SUCCESS) {
            modrb_var_set(vars, modrb_base_names[i], value);
        }
    }
#ifndef _WIN32
    modrb_account_vars(p, vars);
#endif

    for (i = 0; cfg->env != NULL && i < cfg->env->nelts; i++) {
        const modrb_env_t *e = &APR_ARRAY_IDX(cfg->env, i, modrb_env_t);

        if (!e->passed) {
            modrb_var_set(vars, e->name, e->value);
        }
    }

#ifdef _WIN32
    {
        modrb_var_t *path = NULL;

        for (i = 0; i < vars->nelts; i++) {
            if (modrb_env_name_eq(APR_ARRAY_IDX(vars, i, modrb_var_t).name,
                                  "PATH")) {
                path = &APR_ARRAY_IDX(vars, i, modrb_var_t);
            }
        }
        if (path == NULL) {
            path = apr_array_push(vars);
            path->name = "PATH";
            path->value = NULL;
        }
        path->value = modrb_dll_path(p, path->value);
        if (path->value == NULL) {
            return NULL;
        }
    }
    qsort(vars->elts, (size_t)vars->nelts, sizeof(modrb_var_t), modrb_var_cmp);
#endif

    out = apr_palloc(p, ((apr_size_t)vars->nelts + 1) * sizeof(*out));
    for (i = 0; i < vars->nelts; i++) {
        const modrb_var_t *v = &APR_ARRAY_IDX(vars, i, modrb_var_t);

        out[i] = apr_pstrcat(p, v->name, "=", v->value, NULL);
    }
    out[i] = NULL;

    return out;
}