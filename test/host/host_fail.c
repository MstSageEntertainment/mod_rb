/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - modrb_host with failures on request: the program's own host_main.c
 * and host_conn.c, with some calls replaced by wrappers.
 *
 * Thread creations (finding 52; rows.rb, thread-fail): the test names the
 * thread's function and which of its creations fail:
 *
 *   MODRB_HOST_TEST_FAIL=host_conn_entry=1101
 *
 * 1 fails, 0 doesn't, in the order of the calls; past the end none fails.
 *
 * A connection's large allocations (rows.rb, buffers): with
 * MODRB_HOST_TEST_ALLOC=1 each one of 16,000 bytes or more is written to
 * stderr; one over MODRB_HOST_TEST_ALLOC_MAX bytes fails.
 *
 * The watchdog's limit (rows.rb, watchdog): MODRB_HOST_TEST_STOP_MS.
 *
 * Not installed.
 */

#include "host.h"

#include <stdio.h>  /* fprintf */
#include <stdlib.h> /* getenv, malloc, strtoul */
#include <string.h> /* strncmp, strlen */

static apr_status_t host_test_thread_create(apr_thread_t **th,
                                            apr_threadattr_t *attr,
                                            apr_thread_start_t func,
                                            const char *name, void *data,
                                            apr_pool_t *pool) {
    static size_t calls = 0; /* main makes every call counted here */
    const char *want = getenv("MODRB_HOST_TEST_FAIL");
    size_t n = strlen(name);

    if (want != NULL && strncmp(want, name, n) == 0 && want[n] == '=') {
        want += n + 1;
        if (calls < strlen(want) && want[calls++] == '1') {
            return APR_ENOMEM;
        }
    }

    return apr_thread_create(th, attr, func, data, pool);
}

#define apr_thread_create(th, attr, func, data, pool)                          \
    host_test_thread_create(th, attr, func, #func, data, pool)

static int host_test_stop_ms(void) {
    const char *ms = getenv("MODRB_HOST_TEST_STOP_MS");

    return ms != NULL ? (int)strtoul(ms, NULL, 10) : 30000;
}

#define HOST_STOP_MS host_test_stop_ms()

#include "../../src/host_main.c"

/* Whether an allocation of n bytes may be made; a large one is written down. */
static int host_test_alloc(size_t n) {
    const char *max = getenv("MODRB_HOST_TEST_ALLOC_MAX");

    if (n >= 16000 && getenv("MODRB_HOST_TEST_ALLOC") != NULL) {
        fprintf(stderr, "TEST alloc %lu\n", (unsigned long)n);
    }
    return max == NULL || n <= strtoul(max, NULL, 10);
}

static void *host_test_malloc(size_t n) {
    return host_test_alloc(n) ? malloc(n) : NULL;
}

/* The request's record is large (its LOG queue) but not a frame buffer. */
static void *host_test_palloc(apr_pool_t *p, apr_size_t n) {
    return n == sizeof(host_req_t) || host_test_alloc(n) ? apr_palloc(p, n)
                                                         : NULL;
}

#define malloc(n) host_test_malloc(n)
#define apr_palloc(p, n) host_test_palloc(p, n)

#include "../../src/host_conn.c"
