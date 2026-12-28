/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - what httpd's parent and modrb_watch agree on (per-vhost apps F6).
 * The parent starts one modrb_watch per vhost app and generation:
 *
 *   modrb_watch --name NAME --parent PID --version V --revision R
 *               [--dir DIR] [--log-level N] [--output-level N]
 *               [--syslog FACILITY --syslog-tag TAG]
 *               -- PROGRAM ARGUMENT...
 *
 * with modrb_host's environment and nothing secret. PID is its own, and is not
 * given on Windows; V and R are what modrb_host must say it is. The exit code
 * is 0 after an orderly end, else 1. stderr is the log of the app's virtual
 * host. The levels are httpd's, 0 to 15: LogLevel there, and RubyOutputLevel.
 * With --syslog (Linux) the log is syslog instead, FACILITY as syslog.h has it.
 *
 * PROGRAM is started with two more arguments, --control N: the descriptor
 * (MODRB_WATCH_HOST_CONTROL), or on Windows the handle, of its control channel.
 * What it says there, a line each: READY and STOPPED (host_main.c); L, a digit
 * and a blank: a line for the log at that level, escaped. Its stdout and stderr
 * are the app's.
 *
 * Linux: with the descriptors below. The parent must not write the startup
 * input (host_input.c has the layout) before it has read MODRB_WATCH_ASK.
 *
 * Windows: stdin is a pipe that the parent keeps open and writes messages to:
 *
 *   1 byte    the type, MODRB_WATCH_MSG_...
 *   4 bytes   the length of the rest, big-endian, checked for each type
 *
 * The first is START, within 10 s, and only one. A message that isn't as
 * described here counts like the parent's end, and the exit code is then 1. The
 * app is stopped when its generation is retired or the parent is gone (the pipe
 * is closed), and all the httpd children in CHILD messages have ended. No other
 * process may hold the pipe's writing end.
 */

#ifndef MODRB_WATCH_H
#define MODRB_WATCH_H

#ifdef _WIN32

/* A handle's value, 8 bytes, big-endian: one the parent has made in the
 * watcher's process with DuplicateHandle; the watcher closes it. */
#define MODRB_WATCH_MSG_HANDLE 8
#define MODRB_WATCH_MSG_HEAD 5

/* The handle of a file mapping whose first 4 bytes are the state word, to read
 * and write; then the startup input, with a copy of the listener for the
 * watcher's process (WSADuplicateSocketW). */
#define MODRB_WATCH_MSG_START 'S'
/* An httpd child of this generation: a handle to wait for, SYNCHRONIZE only. */
#define MODRB_WATCH_MSG_CHILD 'C'
/* The generation is retired: no more httpd children of it. Nothing follows. */
#define MODRB_WATCH_MSG_RETIRED 'R'

#else

#define MODRB_WATCH_FD_INPUT 0      /* a socket: the ask out, the input in */
#define MODRB_WATCH_FD_LISTENER 3   /* the app's, bound and listening */
#define MODRB_WATCH_FD_GENERATION 4 /* a pipe; its EOF ends the generation */
#define MODRB_WATCH_FD_STATE 5      /* the state word, writable */

/* modrb_host's; 3 is its listener. */
#define MODRB_WATCH_HOST_CONTROL 4

/* The byte that says the watcher's memory is closed to others. */
#define MODRB_WATCH_ASK ">"

#endif

/* The state: one 32-bit word, written by the watcher while it lives with a
 * release store, read by httpd's children with an acquire load. */
#define MODRB_APP_STARTING 1
#define MODRB_APP_READY 2
#define MODRB_APP_FAILED 3
/* It ended, and is started again only after a delay: until then nothing loads,
 * so there is nothing for a request to wait for. */
#define MODRB_APP_WAITING 4

#endif /* MODRB_WATCH_H */
