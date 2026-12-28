/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - what the Ruby side asks of httpd outside a request: server-level
 * log lines, the MPM's thread count and (Windows) stopping the server.
 * rb_vm.c and rb_rack.c call these instead of httpd's own functions, so the
 * Ruby side calls no httpd function (finding 2b). No Ruby headers: this file
 * includes mod_rb.h only. Their prototypes are in modrb_core.h.
 */

#include "mod_rb.h"

#include <stdarg.h> /* va_list */

APLOG_USE_MODULE(rb);

/*
 * A server-level log line: ap_log_error's arguments but the module, the
 * caller passing MODRB_LOG_MARK, so file and line are where the call starts.
 * The module is this file's (rb_module, APLOG_USE_MODULE), so the line is
 * tagged rb as before (per-vhost apps F4s). The level is checked first, as
 * ap_log_error does, so a line that isn't logged isn't formatted. The text
 * goes through a buffer on the stack; httpd builds each error log line in a
 * MAX_STRING_LEN buffer too (log.c:1169), so nothing it would have kept is
 * cut.
 */
void modrb_log_error(const char *file, int line, int level, apr_status_t rv,
                     modrb_srv_t *srv, const char *fmt, ...) {
    server_rec *s = modrb_server(srv);
    char buf[MAX_STRING_LEN];
    va_list ap;

    if (!APLOG_MODULE_IS_LEVEL(s, APLOG_MODULE_INDEX, level)) {
        return;
    }

    va_start(ap, fmt);
    apr_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    ap_log_error_(file, line, APLOG_MODULE_INDEX, level, rv, s, "%s", buf);
}

/* The MPM's most threads per child (AP_MPMQ_MAX_THREADS), or 0 if it can't
 * say. */
int modrb_host_max_threads(void) {
    int n = 0;

    if (ap_mpm_query(AP_MPMQ_MAX_THREADS, &n) != APR_SUCCESS) {
        return 0;
    }

    return n;
}

#ifdef WIN32
/* Ask the parent to shut the server down (a Ctrl+C, close or shutdown event
 * on the console). */
void modrb_host_stop_server(void) {
    ap_signal_parent(MODRB_SIGNAL_PARENT_SHUTDOWN);
}
#endif
