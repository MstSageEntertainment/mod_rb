/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - httpd's rules for a line of its error log (per-vhost apps F8), for
 * modrb_watch and modrb_host, which have no httpd to call. Plain C.
 */

#ifndef MODRB_LOG_ENTRY_H
#define MODRB_LOG_ENTRY_H

#include <stddef.h>

/* The levels, as httpd counts them: 0 emerg to 15 trace8. */
#define MODRB_ENTRY_CRIT 2
#define MODRB_ENTRY_ERR 3
#define MODRB_ENTRY_WARNING 4
#define MODRB_ENTRY_NOTICE 5
#define MODRB_ENTRY_DEBUG 7
#define MODRB_ENTRY_LEVELS 16

/* The longest tag of an entry for syslog; a longer one is cut. */
#define MODRB_ENTRY_TAG 255

/* The level's name in the log. */
const char *modrb_entry_level(int level);

/* Does a line of this level belong in a log whose LogLevel is limit? As
 * log_error_core (httpd's server/log.c): in a file or pipe a notice always
 * does, in syslog it has no such privilege. */
int modrb_entry_wanted(int level, int limit, int syslog);

/* Escape *n bytes as ap_escape_errorlog_item does (server/util.c): nothing in
 * them can end the line or reach a terminal. NULs are left out. Writes at most
 * max bytes, without a NUL at the end, and never a part of an escape. Returns
 * how many, and in *n how much of p that was. */
size_t modrb_entry_escape(char *out, size_t max, const char *p, size_t *n);

#endif /* MODRB_LOG_ENTRY_H */
