/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - a Windows command line (per-vhost apps F6), for the two that start a
 * process with a list of handles: httpd's parent (app_sup_win.c) and
 * modrb_watch (watch_win.c). Plain C, no Ruby, httpd or APR.
 */

#ifndef MODRB_WIN_JOIN_H
#define MODRB_WIN_JOIN_H

#include <stdlib.h>
#include <wchar.h>
/* The arguments as one command line, which the C runtime takes apart again:
 * https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments
 */
static wchar_t *modrb_win_join(wchar_t *const *argv) {
    size_t size = 1;
    wchar_t *line;
    wchar_t *p;
    int i;

    for (i = 0; argv[i] != NULL; i++) {
        size += 2 * wcslen(argv[i]) + 3;
    }
    line = p = malloc(size * sizeof(*line));
    if (line == NULL) {
        return NULL;
    }
    for (i = 0; argv[i] != NULL; i++) {
        const wchar_t *s;
        size_t slashes = 0;

        if (i > 0) {
            *p++ = L' ';
        }
        *p++ = L'"';
        for (s = argv[i]; *s != 0; s++) {
            if (*s == L'"') { /* those before it double, and one for it */
                for (slashes++; slashes > 0; slashes--) {
                    *p++ = L'\\';
                }
            } else {
                slashes = *s == L'\\' ? slashes + 1 : 0;
            }
            *p++ = *s;
        }
        for (; slashes > 0; slashes--) {
            *p++ = L'\\';
        }
        *p++ = L'"';
    }
    *p = 0;

    return line;
}

#endif
