/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * modrb_watch on Windows (per-vhost apps F6; watch.c says what it is for): one
 * loop, asleep while the app runs, and a thread that waits for httpd's parent.
 * The app and everything it starts are in a job object that only this process
 * has a handle to, so all of it ends with this process.
 *
 * The calls and their documentation:
 *   Job objects
 *     https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects
 *   PROC_THREAD_ATTRIBUTE_HANDLE_LIST, PROC_THREAD_ATTRIBUTE_JOB_LIST
 *     https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute
 *   WSADuplicateSocketW
 *     https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsaduplicatesocketw
 *   CreateNamedPipeW, what a write does when the pipe is full
 *     https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-createnamedpipew
 */

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>

#include "watch_os.h"
#include "win_join.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static HANDLE watch_job;
static HANDLE watch_err;          /* the log */
static volatile LONG *watch_word; /* the state */
static SOCKET watch_listener;     /* never accepted on here */
static wchar_t *watch_program;    /* modrb_host */
static wchar_t *watch_command;    /* its command line, without --control */
static wchar_t *watch_dir;        /* its directory, or NULL */

/* modrb_host's. */
static HANDLE watch_process;
static HANDLE watch_in;   /* its stdin; NULL: closed */
static HANDLE watch_ctrl; /* its control channel; NULL: closed */
static OVERLAPPED watch_giving;
static OVERLAPPED watch_hearing;
static int watch_heard; /* a read of the control channel is under way */
static char watch_line[512];
#define WATCH_OUT_PIPE (64 * 1024) /* its stdout and stderr, each */

/* From httpd's parent: watch_reader fills the buffer and sets come, the loop
 * takes what is in it and sets taken. */
static HANDLE watch_parent;
static HANDLE watch_come;
static HANDLE watch_taken;
static unsigned char watch_buf[4096];
static DWORD watch_buf_n; /* 0: the pipe is closed */
static int watch_deaf;    /* nothing more is read from it */
static int watch_bad;     /* because of a message that was refused */

/* The message that is coming. */
static unsigned char watch_msg_head[MODRB_WATCH_MSG_HEAD];
static unsigned char *watch_msg;
static size_t watch_msg_n; /* of both, so far */

/* httpd's children, by handles that can only be waited for. */
static HANDLE *watch_children;
static size_t watch_nchildren;
static int watch_leaving; /* stop once none of them is left */

/* Not GetTickCount64: that moves in steps of 10 to 16 ms, and a start would
 * come that much too early. */
int64_t watch_os_now(void) {
    LARGE_INTEGER f;
    LARGE_INTEGER t;

    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);

    return t.QuadPart / f.QuadPart * 1000 +
           t.QuadPart % f.QuadPart * 1000 / f.QuadPart;
}

long watch_os_pid(void) { return (long)GetCurrentProcessId(); }

void watch_os_time(char *when, size_t n, char *rest, size_t m) {
    FILETIME ft;
    ULARGE_INTEGER t;
    __time64_t s;
    struct tm tm;

    GetSystemTimePreciseAsFileTime(&ft); /* 100 ns since 1601 */
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    t.QuadPart -= 116444736000000000ULL;
    s = (__time64_t)(t.QuadPart / 10000000);
    _localtime64_s(&tm, &s);
    strftime(when, n, "%a %b %d %H:%M:%S", &tm);
    snprintf(rest, m, ".%06d %d", (int)(t.QuadPart / 10 % 1000000),
             tm.tm_year + 1900);
}

/* ---- the log ------------------------------------------------------------ */

/* A write to a pipe can't be given a limit, and it waits while the pipe is
 * full. So there a thread writes, one entry at a time. */
static int watch_log_pipe;
static HANDLE watch_writer; /* the thread; NULL: none */
static HANDLE watch_go;     /* there is an entry for it */
static HANDLE watch_idle;   /* it has none */
static char watch_entry[WATCH_ENTRY_PIPE];
static DWORD watch_entry_n;
static volatile LONG watch_log_gone;

static DWORD WINAPI watch_write(LPVOID data) {
    (void)data;
    for (;;) {
        DWORD n;

        WaitForSingleObject(watch_go, INFINITE);
        if (!WriteFile(watch_err, watch_entry, watch_entry_n, &n, NULL)) {
            DWORD error = GetLastError();

            if (error == ERROR_NO_DATA || error == ERROR_BROKEN_PIPE) {
                InterlockedExchange(&watch_log_gone, 1);
            }
        }
        SetEvent(watch_idle);
    }
}

size_t watch_os_log_max(void) {
    return watch_log_pipe ? WATCH_ENTRY_PIPE : WATCH_ENTRY_MAX;
}

void watch_os_syslog(void) {} /* httpd has none here */

void watch_os_log_wait(int ms) {
    if (ms > 0 && watch_writer != NULL) {
        WaitForSingleObject(watch_idle, (DWORD)ms);
    } else {
        Sleep(5);
    }
}

void watch_os_log_end(int ms) {
    if (watch_writer != NULL &&
        WaitForSingleObject(watch_idle, (DWORD)ms) != WAIT_OBJECT_0) {
        CancelSynchronousIo(watch_writer); /* if it isn't waiting for httpd's */
    }
}

int watch_os_log(const char *p, size_t n) {
    DWORD done;

    if (!watch_log_pipe) {
        WriteFile(watch_err, p, (DWORD)n, &done, NULL);
        return 1;
    }
    if (watch_writer == NULL) {
        return 1;
    }
    if (WaitForSingleObject(watch_idle, 0) != WAIT_OBJECT_0) {
        return 0;
    }
    if (watch_log_gone) {
        return -1;
    }
    memcpy(watch_entry, p, n);
    watch_entry_n = (DWORD)n;
    ResetEvent(watch_idle);
    SetEvent(watch_go);

    return 1;
}

void watch_os_state(uint32_t v) { InterlockedExchange(watch_word, (LONG)v); }

/* An error's text and number. */
static void watch_error(char *buf, size_t n, DWORD error) {
    wchar_t text[160];
    char utf8[3 * 160 + 1];
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, error,
        0, text, sizeof(text) / sizeof(text[0]), NULL);
    int m;

    while (len > 0 && (text[len - 1] <= L' ' || text[len - 1] == L'.')) {
        len--;
    }
    m = len > 0 ? WideCharToMultiByte(CP_UTF8, 0, text, (int)len, utf8,
                                      sizeof(utf8) - 1, NULL, NULL)
                : 0;
    utf8[m] = '\0';
    snprintf(buf, n, "%s%serror %lu", utf8, m > 0 ? ", " : "", error);
}

static int watch_fatal(const char *what, DWORD error) {
    char why[WATCH_OS_ERROR];

    watch_error(why, sizeof(why), error);
    watch_log(WATCH_CRIT, "%s: %s", what, why);

    return 1;
}

static void watch_close(HANDLE *h) {
    if (*h != NULL) {
        CloseHandle(*h);
        *h = NULL;
    }
}

/* End what is under way on a pipe, then close it. */
static void watch_hang_up(HANDLE *pipe, OVERLAPPED *ov, int busy) {
    DWORD n;

    if (*pipe != NULL && busy) {
        CancelIoEx(*pipe, ov);
        GetOverlappedResult(*pipe, ov, &n, TRUE);
    }
    watch_close(pipe);
}

/* ---- httpd's parent ----------------------------------------------------- */

/* ReadFile on such a pipe can't be waited for together with something else. */
static DWORD WINAPI watch_reader(LPVOID data) {
    (void)data;
    for (;;) {
        DWORD n;

        if (!ReadFile(watch_parent, watch_buf, sizeof(watch_buf), &n, NULL)) {
            watch_buf_n = 0;
            SetEvent(watch_come);
            return 0;
        }
        if (n > 0) { /* 0: somebody wrote nothing */
            watch_buf_n = n;
            SetEvent(watch_come);
            WaitForSingleObject(watch_taken, INFINITE);
        }
    }
}

/* A handle of this process, which the parent has put here. */
static HANDLE watch_handle(const unsigned char *p) {
    return (HANDLE)(intptr_t)(((uint64_t)watch_be32(p) << 32) |
                              watch_be32(p + 4));
}

/* The first message: the state, then modrb_host's startup input. */
static const char *watch_first(watch_t *w, size_t n) {
    HANDLE state = watch_handle(watch_msg);
    unsigned char *input = watch_msg + MODRB_WATCH_MSG_HANDLE;
    WSAPROTOCOL_INFOW info;
    struct sockaddr_storage sa;
    const char *why;
    uint32_t len;
    int size = sizeof(sa);
    int on = 0;
    int on_size = sizeof(on);

    n -= MODRB_WATCH_MSG_HANDLE;
    why = watch_input_head(input, &len);
    if (why != NULL) {
        return why;
    }
    if (len != n - WATCH_HEAD ||
        !watch_input_ok(input + WATCH_HEAD, len, sizeof(info))) {
        return "it is malformed";
    }

    memcpy(&info, input + WATCH_HEAD + WATCH_TOKEN + 4, sizeof(info));
    watch_listener =
        WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                   &info, 0, WSA_FLAG_OVERLAPPED);
    if (watch_listener == INVALID_SOCKET ||
        getsockopt(watch_listener, SOL_SOCKET, SO_ACCEPTCONN, (char *)&on,
                   &on_size) != 0 ||
        !on ||
        getsockname(watch_listener, (struct sockaddr *)&sa, &size) != 0 ||
        sa.ss_family != AF_UNIX) {
        return "its listener is not valid";
    }
    SetHandleInformation((HANDLE)watch_listener, HANDLE_FLAG_INHERIT, 0);

    watch_word = MapViewOfFile(state, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                               sizeof(*watch_word));
    if (watch_word == NULL) {
        return "its state is not valid";
    }
    CloseHandle(state);

    w->input = input;
    w->input_len = n;
    watch_msg = NULL; /* it stays */

    return NULL;
}

/* An httpd child to wait for. */
static const char *watch_child(void) {
    HANDLE h = watch_handle(watch_msg);
    HANDLE *more;
    size_t kept = 0;
    size_t i;

    /* The pseudo handles are negative, and would be this process. */
    if ((intptr_t)h <= 0 || WaitForSingleObject(h, 0) == WAIT_FAILED) {
        return "its handle is not valid";
    }
    SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);

    for (i = 0; i < watch_nchildren; i++) {
        if (WaitForSingleObject(watch_children[i], 0) == WAIT_OBJECT_0) {
            CloseHandle(watch_children[i]);
        } else {
            watch_children[kept++] = watch_children[i];
        }
    }
    watch_nchildren = kept;
    more = realloc(watch_children, (kept + 1) * sizeof(*more));
    if (more == NULL) {
        return "no memory";
    }
    watch_children = more;
    watch_children[watch_nchildren++] = h;

    return NULL;
}

/* A message's header: is it one that may come now, and of a length it can have?
 * Before the first message only that one may come, and it only then. */
static const char *watch_message_head(const watch_t *w, uint32_t *len) {
    int type = watch_msg_head[0];

    *len = watch_be32(watch_msg_head + 1);
    if (type != MODRB_WATCH_MSG_START && type != MODRB_WATCH_MSG_CHILD &&
        type != MODRB_WATCH_MSG_RETIRED) {
        return "it is of an unknown type";
    }
    if ((type == MODRB_WATCH_MSG_START) != (w->input == NULL) ||
        watch_leaving) {
        return "it does not belong here";
    }
    if (type == MODRB_WATCH_MSG_START) {
        if (*len > MODRB_WATCH_MSG_HANDLE + WATCH_HEAD + WATCH_INPUT_MAX) {
            return "it is too large";
        }
        return *len < MODRB_WATCH_MSG_HANDLE + WATCH_HEAD + WATCH_INPUT_MIN
                   ? "it is malformed"
                   : NULL;
    }

    return *len == (type == MODRB_WATCH_MSG_CHILD ? MODRB_WATCH_MSG_HANDLE : 0u)
               ? NULL
               : "it has a wrong length";
}

/* Take n bytes from httpd's parent. Returns NULL, or why a message in them is
 * refused; a reason never holds what was in it. */
static const char *watch_take(watch_t *w, const unsigned char *p, size_t n) {
    while (n > 0) {
        const char *why = NULL;
        uint32_t len;
        size_t part;

        if (watch_msg_n < MODRB_WATCH_MSG_HEAD) {
            watch_msg_head[watch_msg_n++] = *p++;
            n--;
            if (watch_msg_n < MODRB_WATCH_MSG_HEAD) {
                continue;
            }
            why = watch_message_head(w, &len);
            if (why != NULL) {
                return why;
            }
            if (len > 0 && (watch_msg = malloc(len)) == NULL) {
                return "no memory";
            }
        }

        len = watch_be32(watch_msg_head + 1);
        part = MODRB_WATCH_MSG_HEAD + (size_t)len - watch_msg_n;
        part = part < n ? part : n;
        if (part > 0) {
            memcpy(watch_msg + (watch_msg_n - MODRB_WATCH_MSG_HEAD), p, part);
            watch_msg_n += part;
            p += part;
            n -= part;
        }
        if (watch_msg_n < MODRB_WATCH_MSG_HEAD + (size_t)len) {
            continue;
        }

        if (watch_msg_head[0] == MODRB_WATCH_MSG_START) {
            why = watch_first(w, len);
        } else if (watch_msg_head[0] == MODRB_WATCH_MSG_CHILD) {
            why = watch_child();
        } else {
            watch_leaving = 1;
        }
        if (why != NULL) {
            return why;
        }
        free(watch_msg);
        watch_msg = NULL;
        watch_msg_n = 0;
    }

    return NULL;
}

/* Something came from httpd's parent, or it is gone. */
static const char *watch_parent_said(watch_t *w) {
    const char *why;

    if (watch_buf_n == 0) {
        watch_deaf = 1;
        watch_leaving = 1;
        return watch_msg_n > 0 || w->input == NULL ? "it ends early" : NULL;
    }
    why = watch_take(w, watch_buf, watch_buf_n);
    SecureZeroMemory(watch_buf, watch_buf_n);
    if (why == NULL) {
        ResetEvent(watch_come); /* before the reader goes on */
        SetEvent(watch_taken);
    } else {
        /* What follows can't be understood either: as if the parent had gone */
        watch_deaf = 1;
        watch_leaving = 1;
    }

    return why;
}

/* Wait for the first message. Returns NULL, or why not. */
static const char *watch_input(watch_t *w) {
    int64_t limit = watch_os_now() + watch_wait_ms(WATCH_INPUT_S);

    while (w->input == NULL) {
        int64_t left = limit - watch_os_now();
        const char *why;

        if (left <= 0 ||
            WaitForSingleObject(watch_come, (DWORD)left) != WAIT_OBJECT_0) {
            return "it did not come in time";
        }
        why = watch_parent_said(w);
        if (why != NULL) {
            return why;
        }
    }

    return NULL;
}

/* ---- the app's output --------------------------------------------------- */

typedef struct {
    HANDLE pipe; /* NULL: closed */
    OVERLAPPED ov;
    int busy; /* a read is under way */
    char buf[4096];
    DWORD at;
    DWORD left;
} watch_output_t;

/* Each where it was made: a read that is under way writes to it. */
static watch_output_t *watch_outs[WATCH_OUTS];

static void watch_out_start(watch_output_t *o) {
    o->busy = ReadFile(o->pipe, o->buf, sizeof(o->buf), NULL, &o->ov) ||
              GetLastError() == ERROR_IO_PENDING;
    if (!o->busy) {
        watch_close(&o->pipe);
        SetEvent(o->ov.hEvent); /* its end is to be noticed */
    }
}

/* pipe is its from now on. Returns 0, or -1: no memory. */
static int watch_out_new(int i, HANDLE *pipe) {
    watch_output_t *o = calloc(1, sizeof(*o));

    if (o != NULL) {
        o->ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    }
    if (o == NULL || o->ov.hEvent == NULL) {
        free(o);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return -1;
    }
    o->pipe = *pipe;
    *pipe = NULL;
    watch_outs[i] = o;
    watch_out_start(o);

    return 0;
}

void watch_os_out_close(int i) {
    watch_output_t *o = watch_outs[i];

    if (o != NULL) {
        watch_hang_up(&o->pipe, &o->ov, o->busy);
        CloseHandle(o->ov.hEvent);
        free(o);
        watch_outs[i] = NULL;
    }
}

void watch_os_out_move(int from, int to) {
    watch_os_out_close(to);
    watch_outs[to] = watch_outs[from];
    watch_outs[from] = NULL;
}

long watch_os_out_read(int i, char *buf, size_t n) {
    watch_output_t *o = watch_outs[i];

    if (o != NULL && o->pipe != NULL && o->left == 0) {
        if (!GetOverlappedResult(o->pipe, &o->ov, &o->left, FALSE)) {
            if (GetLastError() == ERROR_IO_INCOMPLETE) {
                o->left = 0;
                return 0;
            }
            o->busy = 0;
            o->left = 0;
            watch_close(&o->pipe);
        }
        o->at = 0;
    }
    if (o == NULL || (o->pipe == NULL && o->left == 0)) {
        watch_os_out_close(i);
        return -1;
    }
    n = n < o->left ? n : o->left;
    memcpy(buf, o->buf + o->at, n);
    o->at += (DWORD)n;
    o->left -= (DWORD)n;
    if (o->left == 0) {
        watch_out_start(o);
    }

    return (long)n; /* 0: somebody wrote nothing */
}

/* ---- modrb_host's life -------------------------------------------------- */

/*
 * A pipe to or from modrb_host, whose end here can be waited for together with
 * other things: CreatePipe has no such ends. Nobody else can have the name
 * first or connect to it later (one instance, which has its client when this
 * returns). Without a buffer a write ends when all of it has been read. size:
 * the buffer of one from it.
 */
static int watch_pipe(HANDLE *ours, HANDLE *theirs, int to_app, DWORD size) {
    static unsigned serial;
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    LARGE_INTEGER t;
    wchar_t name[96];

    QueryPerformanceCounter(&t);
    swprintf(name, sizeof(name) / sizeof(name[0]),
             L"\\\\.\\pipe\\modrb-watch-%lu-%u-%llx", GetCurrentProcessId(),
             ++serial, (unsigned long long)t.QuadPart);
    *ours = CreateNamedPipeW(
        name,
        (to_app ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) |
            FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, size, 0,
        NULL);
    if (*ours == INVALID_HANDLE_VALUE) {
        *ours = NULL;
        return -1;
    }
    *theirs = CreateFileW(name, to_app ? GENERIC_READ : GENERIC_WRITE, 0,
                          &inherit, OPEN_EXISTING, 0, NULL);
    if (*theirs == INVALID_HANDLE_VALUE) {
        *theirs = NULL;
        return -1;
    }

    return 0;
}

/* Create modrb_host, suspended, with its ends of the four pipes: stdin, stdout,
 * stderr, control. The job is given here and not afterwards: a watcher killed
 * in between would leave a suspended process behind. */
static int watch_create(HANDLE std[4], PROCESS_INFORMATION *pi) {
    size_t len = wcslen(watch_command) + 48;
    wchar_t *command;
    STARTUPINFOEXW si;
    SIZE_T size = 0;
    DWORD error;
    BOOL ok;

    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = std[0];
    si.StartupInfo.hStdOutput = std[1];
    si.StartupInfo.hStdError = std[2];

    InitializeProcThreadAttributeList(NULL, 2, 0, &size);
    si.lpAttributeList = malloc(size);
    if (si.lpAttributeList == NULL) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return -1;
    }
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &size)) {
        error = GetLastError();
        free(si.lpAttributeList);
        SetLastError(error);
        return -1;
    }
    command = malloc(len * sizeof(*command));
    if (command == NULL) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
        free(si.lpAttributeList);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return -1;
    }
    _snwprintf_s(command, len, _TRUNCATE, L"%ls --control %llu", watch_command,
                 (unsigned long long)(uintptr_t)std[3]);
    ok = UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                   PROC_THREAD_ATTRIBUTE_HANDLE_LIST, std,
                                   4 * sizeof(*std), NULL, NULL) &&
         UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                   PROC_THREAD_ATTRIBUTE_JOB_LIST, &watch_job,
                                   sizeof(watch_job), NULL, NULL) &&
         CreateProcessW(watch_program, command, NULL, NULL, TRUE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW |
                            EXTENDED_STARTUPINFO_PRESENT,
                        NULL, watch_dir, &si.StartupInfo, pi);
    error = GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    free(command);
    SetLastError(error);

    return ok ? 0 : -1;
}

/* Start to read the control channel. */
static void watch_hear(void) {
    watch_heard = ReadFile(watch_ctrl, watch_line, sizeof(watch_line), NULL,
                           &watch_hearing) ||
                  GetLastError() == ERROR_IO_PENDING;
    if (!watch_heard) {
        watch_close(&watch_ctrl);
    }
}

int watch_os_start(watch_t *w, char *why, size_t n) {
    PROCESS_INFORMATION pi;
    WSAPROTOCOL_INFOW info;
    HANDLE outs[2] = {NULL, NULL};
    HANDLE theirs[4] = {NULL, NULL, NULL, NULL};
    DWORD error = 0;
    size_t len;
    int i;

    memset(&pi, 0, sizeof(pi));
    if (watch_pipe(&watch_in, &theirs[0], 1, 0) != 0 ||
        watch_pipe(&outs[0], &theirs[1], 0, WATCH_OUT_PIPE) != 0 ||
        watch_pipe(&outs[1], &theirs[2], 0, WATCH_OUT_PIPE) != 0 ||
        watch_pipe(&watch_ctrl, &theirs[3], 0, sizeof(watch_line)) != 0 ||
        watch_out_new(0, &outs[0]) != 0 || watch_out_new(1, &outs[1]) != 0 ||
        watch_create(theirs, &pi) != 0) {
        error = GetLastError();
    } else if (WSADuplicateSocketW(watch_listener, pi.dwProcessId, &info) !=
               0) {
        /* its own copy of the listener, before it runs */
        error = (DWORD)WSAGetLastError();
    } else {
        watch_hear();
        if (ResumeThread(pi.hThread) == (DWORD)-1) {
            error = GetLastError();
        }
    }
    for (i = 0; i < 4; i++) {
        watch_close(&theirs[i]);
    }
    watch_close(&pi.hThread);
    if (error != 0) {
        if (pi.hProcess != NULL) {
            TerminateProcess(pi.hProcess, 1);
            watch_close(&pi.hProcess);
            w->leftovers = 1; /* until the job is empty */
        }
        watch_close(&watch_in);
        watch_hang_up(&watch_ctrl, &watch_hearing, watch_heard);
        for (i = 0; i < 2; i++) {
            watch_close(&outs[i]);
            watch_os_out_close(i);
        }
        watch_error(why, n, error);
        len = strlen(why);
        snprintf(why + len, n - len, ": %s",
                 error == ERROR_DIRECTORY && w->dir != NULL ? w->dir
                                                            : w->program[0]);
        return -1;
    }

    watch_process = pi.hProcess;
    w->host = (long)pi.dwProcessId;
    memcpy(w->input + WATCH_HEAD + WATCH_TOKEN + 4, &info, sizeof(info));
    if (!WriteFile(watch_in, w->input, (DWORD)w->input_len, NULL,
                   &watch_giving) &&
        GetLastError() != ERROR_IO_PENDING) {
        watch_close(&watch_in); /* it has ended, or the limit ends it */
    }

    return 0;
}

void watch_os_kill(watch_t *w) {
    (void)w;
    TerminateProcess(watch_process, 1);
}

void watch_os_hang_up(watch_t *w) {
    (void)w;
    watch_hang_up(&watch_in, &watch_giving, 1);
}

void watch_os_forget(watch_t *w) {
    (void)w;
    watch_hang_up(&watch_in, &watch_giving, 1);
    watch_hang_up(&watch_ctrl, &watch_hearing, watch_heard);
    watch_heard = 0;
    watch_close(&watch_process);
}

void watch_os_clear(void) { TerminateJobObject(watch_job, 1); }

/* Has modrb_host read all of its startup input? */
static void watch_give(watch_t *w) {
    DWORD n;

    if (w->phase != WATCH_GIVING || watch_in == NULL) {
        return;
    }
    if (GetOverlappedResult(watch_in, &watch_giving, &n, FALSE)) {
        watch_given(w);
    } else if (GetLastError() != ERROR_IO_INCOMPLETE) {
        /* It has ended or closed its stdin. The limit ends it if it lives. */
        watch_close(&watch_in);
    }
}

/* What modrb_host has said. */
static void watch_listen(watch_t *w) {
    DWORD n;

    while (watch_ctrl != NULL) {
        if (!GetOverlappedResult(watch_ctrl, &watch_hearing, &n, FALSE)) {
            if (GetLastError() != ERROR_IO_INCOMPLETE) {
                watch_close(&watch_ctrl);
            }
            return; /* nothing more now */
        }
        watch_give(w); /* it read before it spoke */
        watch_said(w, watch_line, n);
        watch_hear();
    }
}

/* modrb_host has ended with this code. */
static void watch_status(watch_t *w, DWORD code) {
    char how[80];

    /* What ends a crashed process is an NTSTATUS, known by its hex form. */
    if (code > 0x7fffffff) {
        snprintf(how, sizeof(how), "with exit code 0x%08lX", code);
    } else {
        snprintf(how, sizeof(how), "with exit code %lu%s", code,
                 watch_code((long)code));
    }
    watch_ended(w, how);
}

/* Is anything left in the job? */
static int watch_left(void) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info;

    return !QueryInformationJobObject(watch_job,
                                      JobObjectBasicAccountingInformation,
                                      &info, sizeof(info), NULL) ||
           info.ActiveProcesses > 0;
}

int watch_os_wait(watch_t *w, int ms) {
    HANDLE h[6 + WATCH_OUTS];
    DWORD n = 0;
    int i;

    if (watch_leaving && !w->stopping) {
        /* One at a time: none may be left, so the order doesn't matter. */
        while (watch_nchildren > 0 &&
               WaitForSingleObject(watch_children[watch_nchildren - 1], 0) ==
                   WAIT_OBJECT_0) {
            CloseHandle(watch_children[--watch_nchildren]);
        }
        if (watch_nchildren == 0) {
            watch_stop(w);
            return 0; /* that changed how long to wait */
        }
        h[n++] = watch_children[watch_nchildren - 1];
    }
    if (!watch_deaf) {
        h[n++] = watch_come;
    }
    if (watch_process != NULL) {
        h[n++] = watch_process;
    }
    if (watch_ctrl != NULL) {
        h[n++] = watch_hearing.hEvent;
    }
    if (w->phase == WATCH_GIVING && watch_in != NULL) {
        h[n++] = watch_giving.hEvent;
    }
    if (watch_out_waits()) {
        h[n++] = watch_idle;
    }
    for (i = 0; i < WATCH_OUTS; i++) {
        if (watch_out_reads(i)) {
            h[n++] = watch_outs[i]->ov.hEvent;
        }
    }
    if (n == 0) {
        Sleep(ms < 0 ? INFINITE : (DWORD)ms);
    } else if (WaitForMultipleObjects(
                   n, h, FALSE, ms < 0 ? INFINITE : (DWORD)ms) == WAIT_FAILED) {
        watch_fatal("the watcher can't wait", GetLastError());
        return -1; /* the app ends with it: the job */
    }

    if (!watch_deaf && WaitForSingleObject(watch_come, 0) == WAIT_OBJECT_0) {
        const char *why = watch_parent_said(w);

        if (why != NULL) {
            watch_bad = 1;
            watch_log(WATCH_CRIT,
                      "a message from httpd's parent is refused: %s; the app "
                      "is stopped once httpd's children are gone",
                      why);
        }
    }
    watch_give(w);
    watch_listen(w);
    if (watch_process != NULL &&
        WaitForSingleObject(watch_process, 0) == WAIT_OBJECT_0) {
        DWORD code = 1;

        w->reaped = 1;
        GetExitCodeProcess(watch_process, &code);
        watch_listen(w); /* what it said before it ended */
        watch_status(w, code);
    }
    if (w->host == 0 && !watch_left()) {
        w->leftovers = 0;
    }

    return 0;
}

/* ---- the start ---------------------------------------------------------- */

/* The arguments in UTF-8, as the log is and watch_options wants them. */
static char **watch_utf8(int argc, wchar_t **argv) {
    char **out = calloc((size_t)argc + 1, sizeof(*out));
    int i;

    for (i = 0; out != NULL && i < argc; i++) {
        int n =
            WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, NULL, 0, NULL, NULL);

        out[i] = malloc((size_t)n);
        if (out[i] == NULL) {
            return NULL;
        }
        WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, out[i], n, NULL, NULL);
    }

    return out;
}

/* The log: the one given, or NUL. */
static int watch_log_open(void) {
    HANDLE given = GetStdHandle(STD_ERROR_HANDLE);

    watch_err = given != NULL && given != INVALID_HANDLE_VALUE
                    ? given
                    : CreateFileW(L"NUL", GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                  OPEN_EXISTING, 0, NULL);
    if (watch_err == INVALID_HANDLE_VALUE) {
        return -1;
    }
    SetHandleInformation(watch_err, HANDLE_FLAG_INHERIT, 0);
    watch_log_pipe = GetFileType(watch_err) == FILE_TYPE_PIPE;
    if (watch_log_pipe) {
        watch_go = CreateEventW(NULL, FALSE, FALSE, NULL);
        watch_idle = CreateEventW(NULL, TRUE, TRUE, NULL);
        if (watch_go != NULL && watch_idle != NULL) {
            watch_writer = CreateThread(NULL, 0, watch_write, NULL, 0, NULL);
        }
    }

    return 0;
}

/* The job: it ends all that is in it when its last handle goes, which is this
 * process's, and it lets nothing leave it (no BREAKAWAY limit). */
static int watch_job_open(void) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;

    memset(&limits, 0, sizeof(limits));
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    watch_job = CreateJobObjectW(NULL, NULL);

    return watch_job != NULL &&
                   SetInformationJobObject(watch_job,
                                           JobObjectExtendedLimitInformation,
                                           &limits, sizeof(limits))
               ? 0
               : -1;
}

static int watch_main(int argc, wchar_t **wargv) {
    static watch_t w;
    WSADATA wsa;
    HANDLE th;
    char **argv = watch_utf8(argc, wargv);
    const char *why;
    int rc;
    int i;

    if (argv == NULL || watch_log_open() != 0 ||
        watch_options(&w, argc, argv) != 0) {
        return 1;
    }
    watch_program = wargv[w.program - argv];
    watch_command = modrb_win_join(wargv + (w.program - argv));
    for (i = 0; i < argc; i++) {
        if (argv[i] == w.dir) {
            watch_dir = wargv[i];
        }
    }
    if (watch_command == NULL) {
        return watch_fatal("the watcher can't start", ERROR_NOT_ENOUGH_MEMORY);
    }
    /* Inherited by the app: a DLL that is missing is an exit code, and not a
     * window that waits for somebody. */
    SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS);

    watch_parent = GetStdHandle(STD_INPUT_HANDLE);
    if (GetFileType(watch_parent) != FILE_TYPE_PIPE) {
        watch_log(WATCH_CRIT, "the watcher was given wrong handles");
        return 1;
    }
    SetHandleInformation(watch_parent, HANDLE_FLAG_INHERIT, 0);
    if (watch_job_open() != 0) {
        return watch_fatal("the watcher can't make a job", GetLastError());
    }
    rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (rc != 0) {
        return watch_fatal("the watcher can't use sockets", (DWORD)rc);
    }
    watch_come = CreateEventW(NULL, TRUE, FALSE, NULL);
    watch_taken = CreateEventW(NULL, FALSE, FALSE, NULL);
    watch_giving.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    watch_hearing.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (watch_come == NULL || watch_taken == NULL ||
        watch_giving.hEvent == NULL || watch_hearing.hEvent == NULL) {
        return watch_fatal("the watcher can't start", GetLastError());
    }
    th = CreateThread(NULL, 0, watch_reader, NULL, 0, NULL);
    if (th == NULL) {
        return watch_fatal("the watcher can't start a thread", GetLastError());
    }
    CloseHandle(th);

    why = watch_input(&w);
    if (why != NULL) {
        watch_log(WATCH_CRIT, "the watcher's startup input is refused: %s",
                  why);
        return 1;
    }

    rc = watch_run(&w);
    SecureZeroMemory(w.input, w.input_len);

    return watch_bad ? 1 : rc;
}

int wmain(int argc, wchar_t **argv) {
    int rc = watch_main(argc, argv);

    watch_out_end(rc == 0);

    return rc;
}
