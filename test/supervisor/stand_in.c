/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * In modrb_watch's place for the supervisor's tests on Windows
 * (test/supervisor/windows.rb): a watcher that hangs. MODRB_T_STAND_IN in its
 * environment says when: "start", after it has read the first message; anything
 * else, before that. Not installed.
 */

#include <windows.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    static unsigned char buf[65536];
    const char *mode = getenv("MODRB_T_STAND_IN");
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD left = 5; /* the header (watch.h) */
    DWORD n;
    int body = 0;

    while (
        mode != NULL && strcmp(mode, "start") == 0 && left > 0 &&
        ReadFile(in, buf, left < sizeof(buf) ? left : sizeof(buf), &n, NULL)) {
        left -= n;
        if (left == 0 && !body) {
            body = 1;
            left = (DWORD)buf[1] << 24 | (DWORD)buf[2] << 16 |
                   (DWORD)buf[3] << 8 | buf[4];
        }
    }
    Sleep(INFINITE);

    return 0;
}