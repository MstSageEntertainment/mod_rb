/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the supervisor's own header (per-vhost apps F6): what app_sup.c has
 * for app_sup_linux.c and app_sup_win.c. The rest of mod_rb calls what mod_rb.h
 * declares.
 */

#ifndef MODRB_APP_SUP_H
#define MODRB_APP_SUP_H

#include "mod_rb.h"
#include "watch.h"

#include "http_main.h" /* ap_server_conf */

/* sun_path's size, on both platforms, and a socket file's name: always as
 * long, so that a path that fits at the start fits after every restart. */
#define MODRB_SUP_PATH 108
#define MODRB_SUP_SOCK_LEN 24

/* A log line's name for an app. */
#define MODRB_SUP_NAME 256

/* Where the listener's data stands in the startup input: after the header, the
 * token and its own length. */
#define MODRB_SUP_INPUT_LISTENER (12 + 32 + 4)

int modrb_sup_input(apr_pool_t *p, modrb_app_t *app, const modrb_srv_cfg_t *cfg,
                    apr_size_t listener);
char **modrb_sup_argv(apr_pool_t *p, const char *name, server_rec *s,
                      const modrb_srv_cfg_t *cfg, int max_conns);
void modrb_sup_name(char *buf, apr_size_t n, const server_rec *s);

/* s: whose log it goes to; NULL, for an older generation's app: the main one.
 */
void modrb_sup_log_given_up(const server_rec *s, const char *name,
                            const char *why);
void modrb_sup_log_too_large(const char *name, server_rec *s);
void modrb_sup_log_killed(const server_rec *s, const char *name, int pid);
void modrb_sup_log_running(server_rec *s, const modrb_srv_cfg_t *cfg, int pid);

unsigned modrb_sup_count(server_rec *main);
int modrb_sup_max_conns(void);
const char *modrb_sup_dir_fits(apr_pool_t *p, const char *dir);
int modrb_sup_cant(server_rec *main, const char *why);

#endif