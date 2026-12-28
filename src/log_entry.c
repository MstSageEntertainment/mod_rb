/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/* mod_rb - httpd's rules for a line of its error log; see log_entry.h. */

#include "log_entry.h"

const char *modrb_entry_level(int level) {
    static const char *const names[MODRB_ENTRY_LEVELS] = {
        "emerg",  "alert",  "crit",   "error",  "warn",   "notice",
        "info",   "debug",  "trace1", "trace2", "trace3", "trace4",
        "trace5", "trace6", "trace7", "trace8"};

    return level >= 0 && level < MODRB_ENTRY_LEVELS ? names[level] : "?";
}

int modrb_entry_wanted(int level, int limit, int syslog) {
    return (level == MODRB_ENTRY_NOTICE && !syslog) || level <= limit;
}

size_t modrb_entry_escape(char *out, size_t max, const char *p, size_t *n) {
    static const char hex[] = "0123456789abcdef";
    size_t len = 0;
    size_t i;

    for (i = 0; i < *n; i++) {
        unsigned char c = (unsigned char)p[i];
        char esc[4];
        size_t size = 2;
        size_t k;

        esc[0] = '\\';
        switch (c) {
        case '\0':
            continue;
        case '\b':
            esc[1] = 'b';
            break;
        case '\n':
            esc[1] = 'n';
            break;
        case '\r':
            esc[1] = 'r';
            break;
        case '\t':
            esc[1] = 't';
            break;
        case '\v':
            esc[1] = 'v';
            break;
        case '\\':
            esc[1] = '\\';
            break;
        default:
            if (c >= 0x20 && c < 0x7f) {
                esc[0] = (char)c;
                size = 1;
            } else {
                esc[1] = 'x';
                esc[2] = hex[c >> 4];
                esc[3] = hex[c & 15];
                size = 4;
            }
        }
        if (size > max - len) {
            break;
        }
        for (k = 0; k < size; k++) {
            out[len++] = esc[k];
        }
    }
    *n = i;

    return len;
}
