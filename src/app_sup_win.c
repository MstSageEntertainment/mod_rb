/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - the supervisor on Windows (per-vhost apps F6; app_sup.c says what it
 * is for and has what Linux does the same way). Apache side, no Ruby.
 *
 * mpm_winnt has one httpd child, and reads the whole config again for a new
 * one: at an administrator's restart, but also after a crash of the main app
 * and when mod_rb asks for a restart after an abort. In the last two an app
 * whose settings are the same keeps running.
 *
 * Nothing of mod_rb runs in httpd's parent between two reads of the config, and
 * httpd unloads the module at each: no thread, no callback, no I/O under way.
 * What must outlive a read is plain malloc'd data (modrb_sup_t): no pointer
 * into the module or a pool that is cleared.
 *
 * Each app has
 *   - a watcher and the writing end of its stdin (watch.h has the messages),
 *     whose end is the parent's;
 *   - a socket. Its file is held by a delete-on-close handle that doesn't share
 *     deletion, which the watcher gets a copy of. So Windows removes the file
 *     when the watcher has ended, however it ended, and until then refuses to
 *     delete it: that is how modrb_sup_clear knows a dead one;
 *   - a page of named shared memory: the state word, the token, the path. By
 *     its access list even this account can only read it. The parent and the
 *     watcher write with handles of their own. It has the watcher's pid too:
 *     httpd's child opens that process to notice its end, after which nobody
 *     would change the state.
 * Each generation has a table, also named: which app is which vhost's. httpd's
 * child opens both in its own post_config. The parent is then still waiting for
 * it in mpm_winnt's create_process, so they are its generation's.
 *
 * The calls and their documentation:
 *   CreateFileMappingW, OpenFileMappingW, MapViewOfFile
 *     https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/
 *   the access rights of a mapping
 *     https://learn.microsoft.com/en-us/windows/win32/memory/file-mapping-security-and-access-rights
 *   OWNER RIGHTS (OW)
 *     https://learn.microsoft.com/en-us/windows/win32/secauthz/sid-strings
 *   FILE_FLAG_DELETE_ON_CLOSE, FILE_FLAG_OPEN_REPARSE_POINT
 *     https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew
 *   PROC_THREAD_ATTRIBUTE_HANDLE_LIST
 *     https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute
 *   WSADuplicateSocketW
 *     https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsaduplicatesocketw
 *   CancelIoEx, GetOverlappedResultEx
 *     https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/
 *   ap_retained_data_get, the child_status hook
 *     https://ci.apache.org/projects/httpd/trunk/doxygen/
 */

#include "app_sup.h"
#include "win_join.h"

#include "apr_portable.h" /* apr_os_file_get */

#include <afunix.h>
#include <sddl.h>
#include <stdlib.h>
#include <string.h>

APLOG_USE_MODULE(rb);

#define MODRB_SUP_START_MS 5000 /* for all watchers started together */
/* A watcher needs up to 10 s to stop its app and 10 more if something of it
 * can't be ended. */
#define MODRB_SUP_STOP_MS 21000
#define MODRB_SUP_KILL_MS 1000

/* What a watcher has not read yet. A message is at most 13 bytes, and each new
 * httpd child is one. */
#define MODRB_SUP_PIPE 4096

/* "app-" and 20 random hexadecimal digits. */
#define MODRB_SUP_RANDOM 10

/* Change it with the two layouts below: the child may load another build. */
#define MODRB_SUP_MAGIC 0x32627273U

/* An app's page. The state word comes first (watch.h). */
typedef struct {
    volatile LONG state;
    apr_uint32_t magic;
    DWORD watcher; /* its pid; 0: none was started */
    unsigned char token[32];
    char path[MODRB_SUP_PATH];
    char name[MODRB_SUP_NAME];
    char app_path[1]; /* as long as it is */
} modrb_sup_page_t;

/* A generation's table: the number of each vhost's app, in the config's order.
 */
typedef struct {
    apr_uint32_t magic;
    apr_uint32_t n;
    apr_uint32_t app[1]; /* n of them */
} modrb_sup_table_t;

typedef struct modrb_sup_app_t modrb_sup_app_t;

struct modrb_sup_app_t {
    modrb_sup_app_t *next;
    HANDLE watcher; /* NULL: none */
    int pid;
    int retired; /* of an older generation: only the watcher is left here */
    int used;    /* by this generation */
    unsigned number;
    HANDLE pipe;
    HANDLE map;
    modrb_sup_page_t *page;
    SOCKET listener;
    HANDLE file; /* holds the socket's file */
    char name[MODRB_SUP_NAME];
    const server_rec *s; /* until pconf goes: whose log its lines go to */

    /* Everything its processes were started with, to compare; it holds secrets
     * and is never logged. */
    unsigned char *same;
    apr_size_t same_len;

    /* While it starts: the message that is being written. */
    unsigned char *start;
    apr_size_t start_len;
    OVERLAPPED giving;
};

typedef struct {
    modrb_sup_app_t *apps;
    unsigned number;
    HANDLE table;
    HANDLE child; /* httpd's */
    int keep;     /* the restart that is under way isn't an administrator's */
} modrb_sup_t;

/* Changes with the layout of the two structs above: another build of mod_rb
 * may take over after a restart, and must then not find these. */
#define MODRB_SUP_RETAINED "mod_rb_apps_win_2"

static modrb_sup_t *modrb_sup; /* set by each post_config of httpd's parent */

/* What one post_config needs for its apps. */
typedef struct {
    apr_pool_t *pconf;
    apr_pool_t *p; /* until it is done */
    const char *dir;
    int max_conns;
    SECURITY_ATTRIBUTES page;
    SECURITY_ATTRIBUTES pipe;
} modrb_sup_gen_t;

static const char *modrb_sup_error(apr_pool_t *p, const char *what,
                                   DWORD error) {
    apr_status_t rv = APR_FROM_OS_ERROR(error);

    return apr_psprintf(p, "%s: %pm", what, &rv);
}

static void modrb_sup_close(HANDLE *h) {
    if (*h != NULL) {
        CloseHandle(*h);
        *h = NULL;
    }
}

/* UTF-8, as httpd has all its strings, in UTF-16. */
static wchar_t *modrb_sup_wide(apr_pool_t *p, const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = apr_palloc(p, (apr_size_t)(n > 0 ? n : 1) * sizeof(*w));

    w[0] = 0;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);

    return w;
}

static int modrb_sup_alive(HANDLE process) {
    return process != NULL && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

/* ---- shared memory ------------------------------------------------------ */

static DWORD modrb_sup_parent(void) {
    const char *pid = getenv("AP_PARENT_PID"); /* only a child has it */

    return pid != NULL ? strtoul(pid, NULL, 10) : GetCurrentProcessId();
}

static int modrb_sup_generation(void) {
    int gen = 0;

    ap_mpm_query(AP_MPMQ_GENERATION, &gen);

    return gen;
}

#define MODRB_SUP_OBJECT 64

static void modrb_sup_table_name(wchar_t *name) {
    _snwprintf_s(name, MODRB_SUP_OBJECT, _TRUNCATE, L"Local\\mod_rb-%lu-%d",
                 modrb_sup_parent(), modrb_sup_generation());
}

static void modrb_sup_page_name(wchar_t *name, unsigned number) {
    _snwprintf_s(name, MODRB_SUP_OBJECT, _TRUNCATE, L"Local\\mod_rb-%lu-app-%u",
                 modrb_sup_parent(), number);
}

/* A new object of this name, mapped to write; NULL, with the last error, also
 * if somebody else has the name. */
static void *modrb_sup_map(const wchar_t *name, SECURITY_ATTRIBUTES *sa,
                           apr_size_t size, HANDLE *map) {
    void *view;
    DWORD error;

    *map = CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0,
                              (DWORD)size, name);
    error = GetLastError();
    view = *map != NULL && error != ERROR_ALREADY_EXISTS
               ? MapViewOfFile(*map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, size)
               : NULL;
    if (view == NULL) {
        error = error != 0 ? error : GetLastError();
        modrb_sup_close(map);
        SetLastError(error);
    }

    return view;
}

/* An access list: this account and Administrators with these rights, nobody
 * else. For an object that has them, OWNER RIGHTS keeps the account, which
 * owns it, from giving itself more. */
static int modrb_sup_access(apr_pool_t *p, const char *rights,
                            const char *owner, SECURITY_ATTRIBUTES *sa) {
    HANDLE token;
    DWORD len = 0;
    TOKEN_USER *user;
    char *sid;
    BOOL ok;

    memset(sa, 0, sizeof(*sa));
    sa->nLength = sizeof(*sa);
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return 0;
    }
    GetTokenInformation(token, TokenUser, NULL, 0, &len);
    user = apr_palloc(p, len);
    ok = GetTokenInformation(token, TokenUser, user, len, &len) &&
         ConvertSidToStringSidA(user->User.Sid, &sid);
    CloseHandle(token);
    if (!ok) {
        return 0;
    }
    ok = ConvertStringSecurityDescriptorToSecurityDescriptorA(
        apr_psprintf(p, "D:P(A;;%s;;;%s)(A;;%s;;;BA)%s", rights, sid, rights,
                     owner),
        SDDL_REVISION_1, &sa->lpSecurityDescriptor, NULL);
    LocalFree(sid);

    return ok != 0;
}

static void modrb_sup_state(const modrb_sup_app_t *a, LONG v) {
    InterlockedExchange(&a->page->state, v);
}

/* ---- a watcher's end ---------------------------------------------------- */

/* The app is given up until the next read of the config. */
static void modrb_sup_give_up(modrb_sup_app_t *a, const char *why) {
    if (a->watcher != NULL) {
        TerminateProcess(a->watcher, 1);
        WaitForSingleObject(a->watcher, MODRB_SUP_KILL_MS);
        modrb_sup_close(&a->watcher);
    }
    modrb_sup_close(&a->pipe);
    a->page->watcher = 0; /* the pid may be another process's from now on */
    modrb_sup_state(a, MODRB_APP_FAILED);
    if (why != NULL) {
        modrb_sup_log_given_up(a->s, a->name, why);
    }
}

/*
 * Send a watcher a message. Its pipe takes it at once, even if the watcher
 * isn't reading; if it can't, thousands of bytes are waiting there. Then part
 * of this message may be in it, so the watcher is of no more use. Returns 0, or
 * the error.
 */
static DWORD modrb_sup_say(const modrb_sup_app_t *a, char type, HANDLE there) {
    unsigned char msg[MODRB_WATCH_MSG_HEAD + MODRB_WATCH_MSG_HANDLE] = {0};
    apr_uint64_t v = (apr_uint64_t)(apr_uintptr_t)there;
    DWORD len = there != NULL ? MODRB_WATCH_MSG_HANDLE : 0;
    OVERLAPPED ov;
    DWORD error = 0;
    DWORD n;
    int i;

    msg[0] = (unsigned char)type;
    msg[4] = (unsigned char)len;
    for (i = 0; i < MODRB_WATCH_MSG_HANDLE; i++) {
        msg[MODRB_WATCH_MSG_HEAD + i] = (unsigned char)(v >> (56 - 8 * i));
    }

    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ov.hEvent == NULL) {
        return GetLastError();
    }
    if (!WriteFile(a->pipe, msg, MODRB_WATCH_MSG_HEAD + len, NULL, &ov)) {
        error = GetLastError();
        if (error == ERROR_IO_PENDING) {
            CancelIoEx(a->pipe, &ov);
            error = GetOverlappedResult(a->pipe, &ov, &n, TRUE)
                        ? 0
                        : GetLastError();
        }
    }
    CloseHandle(ov.hEvent);

    return error;
}

static void modrb_sup_remove(modrb_sup_app_t *a) {
    modrb_sup_app_t **link = &modrb_sup->apps;

    while (*link != a) {
        link = &(*link)->next;
    }
    *link = a->next;
    free(a);
}

/* Its generation is over, or its settings have changed: the watcher stops it
 * once the httpd children it knows have ended. */
static void modrb_sup_retire(modrb_sup_app_t *a) {
    if (a->pipe != NULL && modrb_sup_alive(a->watcher) &&
        modrb_sup_say(a, MODRB_WATCH_MSG_RETIRED, NULL) != 0 &&
        modrb_sup_alive(a->watcher)) {
        modrb_sup_log_killed(a->s, a->name, a->pid);
        TerminateProcess(a->watcher, 1);
    }
    if (a->page != NULL) {
        if (!modrb_sup_alive(a->watcher)) {
            modrb_sup_state(a, MODRB_APP_FAILED);
        }
        UnmapViewOfFile(a->page);
        a->page = NULL;
    }
    modrb_sup_close(&a->pipe);
    modrb_sup_close(&a->map);
    if (a->listener != INVALID_SOCKET) {
        closesocket(a->listener);
        a->listener = INVALID_SOCKET;
    }
    modrb_sup_close(&a->file);
    if (a->same != NULL) {
        SecureZeroMemory(a->same, a->same_len);
        free(a->same);
        a->same = NULL;
    }
    a->retired = 1;
}

/* Forget the older ones that have ended. */
static void modrb_sup_prune(void) {
    modrb_sup_app_t *a;
    modrb_sup_app_t *next;

    for (a = modrb_sup->apps; a != NULL; a = next) {
        next = a->next;
        if (a->retired && !modrb_sup_alive(a->watcher)) {
            modrb_sup_close(&a->watcher);
            modrb_sup_remove(a);
        }
    }
}

/* httpd is ending, and its child has ended or was killed. The virtual hosts'
 * logs are closed by now (plog goes before pconf, httpd's server/main.c), so
 * its lines go to the main one. */
static void modrb_sup_stop(void) {
    ULONGLONG limit = GetTickCount64() + MODRB_SUP_STOP_MS;
    modrb_sup_app_t *a;

    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        a->s = NULL;
        if (!a->retired) {
            modrb_sup_retire(a);
        }
    }
    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        ULONGLONG t = GetTickCount64();

        if (a->watcher != NULL &&
            WaitForSingleObject(a->watcher, t < limit ? (DWORD)(limit - t)
                                                      : 0) != WAIT_OBJECT_0) {
            modrb_sup_log_killed(a->s, a->name, a->pid);
            TerminateProcess(a->watcher, 1);
            WaitForSingleObject(a->watcher, MODRB_SUP_KILL_MS);
        }
    }
    modrb_sup_prune();
}

/*
 * pconf goes: a restart, or httpd's end. After an administrator's restart this
 * generation is over. Otherwise the next post_config decides, which knows the
 * settings.
 */
static apr_status_t modrb_sup_cleanup(void *data) {
    modrb_sup_app_t *a;

    (void)data;
    modrb_sup_close(&modrb_sup->table);
    if (ap_state_query(AP_SQ_MAIN_STATE) == AP_SQ_MS_EXITING) {
        modrb_sup_close(&modrb_sup->child);
        modrb_sup_stop();
        return APR_SUCCESS;
    }
    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        if (!a->retired && !modrb_sup->keep) {
            modrb_sup_retire(a);
        }
        a->s = NULL;
    }

    return APR_SUCCESS;
}

/* ---- httpd's child ------------------------------------------------------ */

/*
 * In httpd's parent, on its main thread. STARTED: mpm_winnt still has a handle
 * to the child, so the pid is no other process's. EXITED comes before the
 * config is read again, at every restart, also while the child goes on with its
 * requests: whether it has ended, or mod_rb asked for this, tells whose restart
 * it is.
 */
void modrb_sup_child_status(server_rec *s, pid_t pid, ap_generation_t gen,
                            int slot, mpm_child_status state) {
    modrb_sup_app_t *a;

    (void)gen;
    (void)slot;
    if (modrb_sup == NULL) {
        return;
    }
    if (state == MPM_CHILD_EXITED) {
        modrb_sup->keep =
            (modrb_sup->child != NULL && !modrb_sup_alive(modrb_sup->child)) ||
            modrb_abort_asked(s);
        modrb_sup_close(&modrb_sup->child);
        return;
    }
    if (state != MPM_CHILD_STARTED) {
        return;
    }

    modrb_sup_close(&modrb_sup->child);
    modrb_sup->child = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE |
                                       PROCESS_QUERY_LIMITED_INFORMATION,
                                   FALSE, (DWORD)pid);
    if (modrb_sup->child == NULL) {
        ap_log_error(APLOG_MARK, APLOG_ERR, apr_get_os_error(), s,
                     "mod_rb: can't open httpd's child %d: at the next restart "
                     "the virtual hosts' apps are stopped without waiting for "
                     "its requests",
                     (int)pid);
        return;
    }
    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        HANDLE there;
        DWORD error;

        if (a->retired || a->watcher == NULL) {
            continue;
        }
        error = DuplicateHandle(GetCurrentProcess(), modrb_sup->child,
                                a->watcher, &there, SYNCHRONIZE, FALSE, 0)
                    ? modrb_sup_say(a, MODRB_WATCH_MSG_CHILD, there)
                    : GetLastError();
        if (error != 0) {
            modrb_sup_give_up(a, modrb_sup_alive(a->watcher)
                                     ? "its watcher takes no more messages and "
                                       "was ended"
                                     : "its watcher has ended");
        }
    }
}

/* ---- a watcher's start -------------------------------------------------- */

/* A virtual host's log, httpd's own handle, or NULL. */
static HANDLE modrb_sup_log_of(const server_rec *s) {
    apr_os_file_t log;

    return s->error_log != NULL &&
                   apr_os_file_get(&log, s->error_log) == APR_SUCCESS &&
                   log != INVALID_HANDLE_VALUE
               ? log
               : NULL;
}

/* The same for its watcher, which can only append to it. A pipe has no such
 * right, and there every write is one. */
static HANDLE modrb_sup_log(HANDLE log) {
    HANDLE me = GetCurrentProcess();
    HANDLE h = NULL;

    if (log != NULL) {
        DuplicateHandle(me, log, me, &h,
                        SYNCHRONIZE | FILE_READ_ATTRIBUTES |
                            (GetFileType(log) == FILE_TYPE_PIPE
                                 ? FILE_WRITE_DATA
                                 : FILE_APPEND_DATA),
                        TRUE, 0);
    }

    return h;
}

/* The watcher's stdin: nobody else can have the name first or connect to it
 * later (one instance, which has its client when this returns). */
static DWORD modrb_sup_pipe(modrb_sup_gen_t *g, modrb_sup_app_t *a,
                            HANDLE *theirs) {
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    unsigned char r[16];
    char hex[2 * sizeof(r) + 1];
    wchar_t *name;
    DWORD size = MODRB_SUP_PIPE;

#ifdef MODRB_SUP_TEST
    if (getenv("MODRB_SUP_TEST_PIPE") != NULL) {
        size = (DWORD)atoi(getenv("MODRB_SUP_TEST_PIPE"));
    }
#endif
    if (apr_generate_random_bytes(r, sizeof(r)) != APR_SUCCESS) {
        return ERROR_GEN_FAILURE;
    }
    ap_bin2hex(r, sizeof(r), hex);
    name = modrb_sup_wide(g->p,
                          apr_pstrcat(g->p, "\\\\.\\pipe\\mod_rb-", hex, NULL));
    a->pipe = CreateNamedPipeW(name,
                               PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED |
                                   FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_WAIT |
                                   PIPE_REJECT_REMOTE_CLIENTS,
                               1, size, 0, 0, &g->pipe);
    if (a->pipe == INVALID_HANDLE_VALUE) {
        a->pipe = NULL;
        return GetLastError();
    }
    *theirs =
        CreateFileW(name, GENERIC_READ, 0, &inherit, OPEN_EXISTING, 0, NULL);
    if (*theirs == INVALID_HANDLE_VALUE) {
        *theirs = NULL;
        return GetLastError();
    }

    return 0;
}

/* modrb_app_environ's strings as CreateProcess wants them: one after the other,
 * each with its NUL, and one more. */
static wchar_t *modrb_sup_block(apr_pool_t *p, const char *const *env) {
    apr_size_t n = 1;
    wchar_t *block;
    wchar_t *w;
    int i;

    for (i = 0; env[i] != NULL; i++) {
        n += strlen(env[i]) + 1;
    }
    block = w = apr_palloc(p, n * sizeof(*w));
    for (i = 0; env[i] != NULL; i++) {
        w += MultiByteToWideChar(CP_UTF8, 0, env[i], -1, w,
                                 (int)(n - (apr_size_t)(w - block)));
    }
    *w = 0;

    return block;
}

/* Create the watcher, which inherits these three handles and no other. It has
 * no console, so a Ctrl+C for httpd isn't one for it. */
static DWORD modrb_sup_create(apr_pool_t *p, const modrb_app_t *app,
                              HANDLE std[3], PROCESS_INFORMATION *pi) {
    STARTUPINFOEXW si;
    SIZE_T size = 0;
    DWORD error = ERROR_NOT_ENOUGH_MEMORY;
    wchar_t **argv;
    wchar_t *command;
    int n;

    for (n = 0; app->argv[n] != NULL; n++) {
        ;
    }
    argv = apr_pcalloc(p, (apr_size_t)(n + 1) * sizeof(*argv));
    while (n-- > 0) {
        argv[n] = modrb_sup_wide(p, app->argv[n]);
    }
    command = modrb_win_join(argv);
    if (command == NULL) {
        return error;
    }

    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = std[0];
    si.StartupInfo.hStdOutput = std[1];
    si.StartupInfo.hStdError = std[2];
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    si.lpAttributeList = apr_palloc(p, size);
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size)) {
        error = GetLastError();
        free(command);
        return error;
    }
    error = UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                      PROC_THREAD_ATTRIBUTE_HANDLE_LIST, std,
                                      3 * sizeof(HANDLE), NULL, NULL) &&
                    CreateProcessW(
                        argv[0], command, NULL, NULL, TRUE,
                        DETACHED_PROCESS | CREATE_UNICODE_ENVIRONMENT |
                            EXTENDED_STARTUPINFO_PRESENT,
                        modrb_sup_block(p, app->env), NULL, &si.StartupInfo, pi)
                ? 0
                : GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(command);

    return error;
}

/* The first message: the state, then the startup input with a copy of the
 * listener. It is written while the other watchers are started. */
static DWORD modrb_sup_begin(modrb_sup_app_t *a, const modrb_app_t *app) {
    HANDLE me = GetCurrentProcess();
    WSAPROTOCOL_INFOW info;
    HANDLE state;
    HANDLE file;
    apr_uint64_t v;
    unsigned char *w;
    int i;

    /* It never hears of the second one: that is there until it ends. */
    if (!DuplicateHandle(me, a->map, a->watcher, &state,
                         FILE_MAP_READ | FILE_MAP_WRITE, FALSE, 0) ||
        !DuplicateHandle(me, a->file, a->watcher, &file, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        return GetLastError();
    }
    if (WSADuplicateSocketW(a->listener, (DWORD)a->pid, &info) != 0) {
        return (DWORD)WSAGetLastError();
    }

    a->start_len =
        MODRB_WATCH_MSG_HEAD + MODRB_WATCH_MSG_HANDLE + app->input_len;
    a->start = w = malloc(a->start_len);
    a->giving.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (w == NULL || a->giving.hEvent == NULL) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    v = MODRB_WATCH_MSG_HANDLE + app->input_len;
    *w++ = MODRB_WATCH_MSG_START;
    for (i = 24; i >= 0; i -= 8) {
        *w++ = (unsigned char)(v >> i);
    }
    v = (apr_uint64_t)(apr_uintptr_t)state;
    for (i = 56; i >= 0; i -= 8) {
        *w++ = (unsigned char)(v >> i);
    }
    memcpy(w, app->input, app->input_len);
    memcpy(w + MODRB_SUP_INPUT_LISTENER, &info, sizeof(info));

    if (!WriteFile(a->pipe, a->start, (DWORD)a->start_len, NULL, &a->giving) &&
        GetLastError() != ERROR_IO_PENDING) {
        return GetLastError();
    }

    return 0;
}

/* The first message has been read, or won't be. */
static void modrb_sup_begun(modrb_sup_app_t *a) {
    if (a->start != NULL) {
        SecureZeroMemory(a->start, a->start_len);
        free(a->start);
        a->start = NULL;
    }
    modrb_sup_close(&a->giving.hEvent);
}

static void modrb_sup_spawn(modrb_sup_gen_t *g, modrb_sup_app_t *a,
                            const modrb_app_t *app) {
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    PROCESS_INFORMATION pi;
    HANDLE std[3] = {NULL, NULL, NULL};
    HANDLE log = modrb_sup_log(modrb_sup_log_of(a->s));
    DWORD error;

    memset(&pi, 0, sizeof(pi));
    error = modrb_sup_pipe(g, a, &std[0]);
    if (error == 0) {
        std[1] = CreateFileW(L"NUL", GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                             OPEN_EXISTING, 0, NULL);
        std[2] = log != NULL ? log : std[1];
        error = std[1] != INVALID_HANDLE_VALUE
                    ? modrb_sup_create(g->p, app, std, &pi)
                    : GetLastError();
    }
    /* httpd's child inherits every handle that can be inherited, so these must
     * not be there when it is started. */
    modrb_sup_close(&std[0]);
    if (std[1] != NULL && std[1] != INVALID_HANDLE_VALUE) {
        CloseHandle(std[1]);
    }
    modrb_sup_close(&log);
    if (error != 0) {
        modrb_sup_give_up(a, modrb_sup_error(g->p,
                                             apr_pstrcat(g->p, "can't run ",
                                                         app->argv[0], NULL),
                                             error));
        return;
    }
    CloseHandle(pi.hThread);
    a->watcher = pi.hProcess;
    a->pid = (int)pi.dwProcessId;
    a->page->watcher = pi.dwProcessId;

    error = modrb_sup_begin(a, app);
    if (error != 0) {
        modrb_sup_begun(a);
        modrb_sup_give_up(
            a, modrb_sup_alive(a->watcher)
                   ? modrb_sup_error(g->p, "can't set up its watcher", error)
                   : "its watcher ended as it started");
    }
}

/* Wait until the pipe of every new watcher has taken its first message: a small
 * one at once, one with many variables as the watcher reads it. httpd does
 * nothing else meanwhile, so there is one limit for them all. */
static void modrb_sup_wait(void) {
    ULONGLONG limit = GetTickCount64() + MODRB_SUP_START_MS;
    modrb_sup_app_t *a;

    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        ULONGLONG t = GetTickCount64();
        const char *why = NULL;
        DWORD n;

        if (a->start == NULL) {
            continue;
        }
        if (!GetOverlappedResultEx(a->pipe, &a->giving, &n,
                                   t < limit ? (DWORD)(limit - t) : 0, FALSE)) {
            DWORD error = GetLastError();

            why = "its watcher ended as it started";
            if (error == WAIT_TIMEOUT || error == ERROR_IO_INCOMPLETE) {
                why = "its watcher didn't take its startup input within 5 s "
                      "and was ended";
                CancelIoEx(a->pipe, &a->giving);
                GetOverlappedResult(a->pipe, &a->giving, &n, TRUE);
            }
        }
        modrb_sup_begun(a);
        if (why != NULL) {
            modrb_sup_give_up(a, why);
        }
    }
}

/* ---- an app's socket ---------------------------------------------------- */

/*
 * Remove the socket files that nothing removed: Windows does it when their
 * watchers end, but not if the power fails. Another httpd may share the
 * directory. Windows refuses to delete a living one, and its app sees nothing.
 */
static void modrb_sup_clear(apr_pool_t *p, const char *dir) {
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW(
        modrb_sup_wide(p, apr_pstrcat(p, dir, "/app-*", NULL)), &f);

    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
            f.dwReserved0 == IO_REPARSE_TAG_AF_UNIX &&
            wcslen(f.cFileName) == MODRB_SUP_SOCK_LEN) {
            char name[3 * MODRB_SUP_SOCK_LEN + 1];

            WideCharToMultiByte(CP_UTF8, 0, f.cFileName, -1, name, sizeof(name),
                                NULL, NULL);
            DeleteFileW(
                modrb_sup_wide(p, apr_pstrcat(p, dir, "/", name, NULL)));
        }
    } while (FindNextFileW(h, &f));
    FindClose(h);
}

/* The app's socket, listening, its file in our hand. Returns NULL, or why not.
 */
static const char *modrb_sup_listen(modrb_sup_gen_t *g, modrb_sup_app_t *a) {
    struct sockaddr_un at;
    const char *path = NULL;
    DWORD error = 0;
    int tries;

    /* Another httpd's modrb_sup_clear may come between bind and CreateFile. */
    for (tries = 0; tries < 3; tries++) {
        unsigned char r[MODRB_SUP_RANDOM];
        char hex[2 * sizeof(r) + 1];
        wchar_t *wide;

        if (apr_generate_random_bytes(r, sizeof(r)) != APR_SUCCESS) {
            return "no random bytes";
        }
        ap_bin2hex(r, sizeof(r), hex);
        path = apr_pstrcat(g->p, g->dir, "/app-", hex, NULL);
        wide = modrb_sup_wide(g->p, path);
        memset(&at, 0, sizeof(at));
        at.sun_family = AF_UNIX;
        apr_cpystrn(at.sun_path, path, sizeof(at.sun_path));

        a->listener =
            WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0,
                       WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        if (a->listener == INVALID_SOCKET ||
            bind(a->listener, (struct sockaddr *)&at, sizeof(at)) != 0) {
            error = (DWORD)WSAGetLastError();
            break;
        }
        a->file = CreateFileW(
            wide, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_DELETE_ON_CLOSE, NULL);
        if (a->file != INVALID_HANDLE_VALUE) {
            if (listen(a->listener, g->max_conns) == 0) {
                apr_cpystrn(a->page->path, path, sizeof(a->page->path));
                return NULL;
            }
            error = (DWORD)WSAGetLastError();
            break;
        }
        error = GetLastError();
        a->file = NULL;
        closesocket(a->listener);
        a->listener = INVALID_SOCKET;
        if (error != ERROR_FILE_NOT_FOUND) {
            DeleteFileW(wide);
            break;
        }
    }

    return modrb_sup_error(
        g->p, apr_pstrcat(g->p, "can't listen at ", path, NULL), error);
}

/* ---- the same settings? ------------------------------------------------- */

/*
 * Everything that a new process of this app would be started with, one after
 * the other: its arguments (with mod_rb's version), its environment,
 * RubyPassEnv's variables (input, still without a token), its socket's
 * directory and its virtual host's log. A log file that was moved away is
 * another one, and so is every pipe: httpd starts a new logger at each read of
 * the config and ends the old one.
 */
static int modrb_sup_settings(modrb_sup_gen_t *g, const server_rec *s,
                              const modrb_app_t *app, unsigned char **same,
                              apr_size_t *len) {
    apr_array_header_t *v = apr_array_make(g->p, 64, sizeof(const char *));
    BY_HANDLE_FILE_INFORMATION f;
    unsigned char *w;
    apr_size_t n = 0;
    HANDLE log = modrb_sup_log_of(s);
    int i;

    for (i = 0; app->argv[i] != NULL; i++) {
        APR_ARRAY_PUSH(v, const char *) = app->argv[i];
    }
    APR_ARRAY_PUSH(v, const char *) = "";
    for (i = 0; app->env[i] != NULL; i++) {
        APR_ARRAY_PUSH(v, const char *) = app->env[i];
    }
    APR_ARRAY_PUSH(v, const char *) = "";
    APR_ARRAY_PUSH(v, const char *) = g->dir;
    if (log == NULL) {
        APR_ARRAY_PUSH(v, const char *) = "no log";
    } else if (GetFileType(log) == FILE_TYPE_DISK &&
               GetFileInformationByHandle(log, &f)) {
        APR_ARRAY_PUSH(v, const char *) =
            apr_psprintf(g->p, "log %lx %lx %lx", f.dwVolumeSerialNumber,
                         f.nFileIndexHigh, f.nFileIndexLow);
    } else {
        APR_ARRAY_PUSH(v, const char *) =
            apr_psprintf(g->p, "log %u", modrb_sup->number);
    }

    for (i = 0; i < v->nelts; i++) {
        n += strlen(APR_ARRAY_IDX(v, i, const char *)) + 1;
    }
    *len = n + app->input_len;
    *same = w = malloc(*len);
    if (w == NULL) {
        return 0;
    }
    for (i = 0; i < v->nelts; i++) {
        const char *part = APR_ARRAY_IDX(v, i, const char *);

        n = strlen(part) + 1;
        memcpy(w, part, n);
        w += n;
    }
    if (app->input_len > 0) {
        memcpy(w, app->input, app->input_len);
    }

    return 1;
}

/* A running app with these settings that no vhost of this generation has. */
static modrb_sup_app_t *modrb_sup_find(const unsigned char *same,
                                       apr_size_t len) {
    modrb_sup_app_t *a;

    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        if (!a->retired && !a->used && a->same_len == len && a->same != NULL &&
            memcmp(a->same, same, len) == 0 && modrb_sup_alive(a->watcher)) {
            return a;
        }
    }

    return NULL;
}

/* ---- a generation ------------------------------------------------------- */

/* A vhost's app for this generation: one that runs already, or a new one that
 * is ready to be started (app->input is then set). Returns NULL, or why httpd
 * can't start. */
static const char *modrb_sup_add(modrb_sup_gen_t *g, server_rec *s,
                                 modrb_srv_cfg_t *cfg, modrb_sup_app_t **out) {
    modrb_app_t *app = apr_pcalloc(g->pconf, sizeof(*app));
    char name[MODRB_SUP_NAME];
    wchar_t object[MODRB_SUP_OBJECT];
    unsigned char *same = NULL;
    apr_size_t len = 0;
    modrb_sup_app_t *a;
    const char *why;
    int fits;

    modrb_sup_name(name, sizeof(name), s);
    app->pconf = g->pconf;
    app->argv = modrb_sup_argv(g->pconf, name, s, cfg, g->max_conns);
    app->env = modrb_app_environ(g->pconf, cfg);
    if (app->env == NULL) {
        return "its environment can't be built";
    }
    fits = modrb_sup_input(g->pconf, app, cfg, sizeof(WSAPROTOCOL_INFOW));
    if (!modrb_sup_settings(g, s, app, &same, &len)) {
        return "no memory";
    }

    a = modrb_sup_find(same, len);
    if (a != NULL) {
        SecureZeroMemory(same, len);
        free(same);
        app->input = NULL;
    } else {
        apr_size_t size = sizeof(modrb_sup_page_t) + strlen(cfg->app_path);

        a = calloc(1, sizeof(*a));
        if (a == NULL) {
            free(same);
            return "no memory";
        }
        a->same = same;
        a->same_len = len;
        a->listener = INVALID_SOCKET;
        a->number = ++modrb_sup->number;
        a->s = s; /* also for a line before it is ready */
        apr_cpystrn(a->name, name, sizeof(a->name));
        /* From here on modrb_sup_cleanup takes it back. */
        a->next = modrb_sup->apps;
        modrb_sup->apps = a;

        modrb_sup_page_name(object, a->number);
        a->page = modrb_sup_map(object, &g->page, size, &a->map);
        if (a->page == NULL) {
            return modrb_sup_error(g->p, "no memory to share", GetLastError());
        }
        a->page->magic = MODRB_SUP_MAGIC;
        apr_cpystrn(a->page->name, name, sizeof(a->page->name));
        memcpy(a->page->app_path, cfg->app_path, strlen(cfg->app_path));
        if (apr_generate_random_bytes(a->page->token, sizeof(a->page->token)) !=
            APR_SUCCESS) {
            return "no random bytes";
        }
        why = modrb_sup_listen(g, a);
        if (why != NULL) {
            return why;
        }
        modrb_sup_state(a, MODRB_APP_STARTING);
        if (fits) {
            memcpy(app->input + MODRB_SUP_INPUT_LISTENER - 4 -
                       sizeof(a->page->token),
                   a->page->token, sizeof(a->page->token));
        } else {
            modrb_sup_give_up(a, NULL);
            modrb_sup_log_too_large(a->name, s);
        }
    }
    a->used = 1;
    a->s = s;
    app->path = a->page->path;
    app->state = (const apr_uint32_t *)&a->page->state;
    memcpy(app->token, a->page->token, sizeof(app->token));
    cfg->app = app;
    *out = a;

    return NULL;
}

/* A named object, mapped to read. */
static const void *modrb_sup_read(const wchar_t *name) {
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    const void *view = NULL;

    if (h != NULL) {
        view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(h);
    }

    return view;
}

/*
 * In httpd's child, which has read the config itself: the app of each vhost, as
 * the parent has it. The two compare the name and the RubyApp, in case the
 * config was changed in between. The mappings and handles stay until the
 * process ends.
 */
static void modrb_sup_child_find(apr_pool_t *pconf, server_rec *main) {
    wchar_t name[MODRB_SUP_OBJECT];
    const modrb_sup_table_t *t;
    server_rec *s;
    unsigned i = 0;

    modrb_sup_table_name(name);
    t = modrb_sup_read(name);
    if (t != NULL && t->magic != MODRB_SUP_MAGIC) {
        t = NULL;
    }
    for (s = main; s != NULL; s = s->next) {
        modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);
        const modrb_sup_page_t *page = NULL;
        char who[MODRB_SUP_NAME];

        if (!cfg->vhost_app) {
            continue;
        }
        if (t != NULL && i < t->n) {
            modrb_sup_page_name(name, t->app[i]);
            page = modrb_sup_read(name);
        }
        i++;
        modrb_sup_name(who, sizeof(who), s);
        cfg->app = NULL;
        if (page != NULL && page->magic == MODRB_SUP_MAGIC &&
            strcmp(page->name, who) == 0 &&
            strcmp(page->app_path, cfg->app_path) == 0) {
            modrb_app_t *app = apr_pcalloc(pconf, sizeof(*app));

            app->path = page->path;
            app->state = (const apr_uint32_t *)&page->state;
            memcpy(app->token, page->token, sizeof(app->token));
            app->name = page->name;
            app->notes = apr_pcalloc(pconf, sizeof(*app->notes));
            /* The parent has a handle to it, so the pid is no other
             * process's, also if it has ended. */
            if (page->watcher != 0) {
                app->watcher = OpenProcess(SYNCHRONIZE, FALSE, page->watcher);
                if (app->watcher == NULL) {
                    ap_log_error(APLOG_MARK, APLOG_ERR, apr_get_os_error(), s,
                                 "mod_rb: vhost app %s: can't open its "
                                 "watcher, pid %lu; if that ends, this httpd "
                                 "child won't notice",
                                 who, page->watcher);
                }
            }
            cfg->app = app;
        } else {
            ap_log_error(APLOG_MARK, APLOG_ERR, 0, s,
                         "mod_rb: vhost app %s: this httpd child finds no "
                         "process of it: the config was changed after httpd's "
                         "parent read it; its requests get 503 until httpd is "
                         "restarted",
                         who);
        }
    }
}

/* The table of this generation, whose apps are all there. */
static const char *modrb_sup_publish(modrb_sup_gen_t *g,
                                     modrb_sup_app_t *const *apps, unsigned n) {
    wchar_t name[MODRB_SUP_OBJECT];
    modrb_sup_table_t *t;
    unsigned i;

    modrb_sup_table_name(name);
    t = modrb_sup_map(name, &g->page, sizeof(*t) + n * sizeof(t->app[0]),
                      &modrb_sup->table);
    if (t == NULL) {
        return modrb_sup_error(g->p, "no memory to share", GetLastError());
    }
    for (i = 0; i < n; i++) {
        t->app[i] = apps[i]->number;
    }
    t->n = n;
    t->magic = MODRB_SUP_MAGIC;
    UnmapViewOfFile(t);

    return NULL;
}

/* The apps of this read of the config. Returns NULL, or why httpd can't start.
 */
static const char *modrb_sup_begin_all(modrb_sup_gen_t *g, server_rec *main,
                                       unsigned n) {
    modrb_sup_app_t **apps = apr_pcalloc(g->p, n * sizeof(*apps));
    modrb_sup_app_t *a;
    const char *why;
    server_rec *s;
    unsigned i = 0;

    if (g->dir == NULL) {
        return "DefaultRuntimeDir is not a usable path";
    }
    why = modrb_sup_dir_fits(g->p, g->dir);
    if (why != NULL) {
        return why;
    }
    /* 0x20005: read it and its access list. */
    if (!modrb_sup_access(g->p, "0x20005", "(A;;RC;;;OW)", &g->page) ||
        !modrb_sup_access(g->p, "FA", "", &g->pipe)) {
        return modrb_sup_error(g->p, "no access list", GetLastError());
    }
    g->max_conns = modrb_sup_max_conns();

    for (s = main; s != NULL; s = s->next) {
        modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        if (cfg->vhost_app) {
            why = modrb_sup_add(g, s, cfg, &apps[i++]);
            if (why != NULL) {
                return why;
            }
        }
    }
    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        if (!a->retired && !a->used) {
            modrb_sup_retire(a);
        }
    }

    i = 0;
    for (s = main; s != NULL; s = s->next) {
        const modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        if (cfg->vhost_app) {
            a = apps[i++];
            if (cfg->app->input != NULL) {
                modrb_sup_spawn(g, a, cfg->app);
            }
        }
    }
    modrb_sup_wait();

    return modrb_sup_publish(g, apps, n);
}

/*
 * The last of all post_config hooks, so nothing starts for a config that
 * another module refuses. httpd -t doesn't come here, and the first of the two
 * reads at httpd's start is left out.
 */
int modrb_sup_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                          apr_pool_t *ptemp, server_rec *main) {
    modrb_sup_gen_t g;
    modrb_sup_app_t *a;
    const char *why = NULL;
    server_rec *s;
    unsigned n = modrb_sup_count(main);

    (void)plog;
    if (ap_state_query(AP_SQ_MAIN_STATE) == AP_SQ_MS_CREATE_PRE_CONFIG) {
        return OK;
    }
    if (getenv("AP_PARENT_PID") != NULL) {
        if (n > 0) {
            modrb_sup_child_find(pconf, main);
        }
        return OK;
    }

    modrb_sup = ap_retained_data_get(MODRB_SUP_RETAINED);
    if (modrb_sup == NULL) {
        if (n == 0) {
            return OK;
        }
        modrb_sup =
            ap_retained_data_create(MODRB_SUP_RETAINED, sizeof(*modrb_sup));
    }
    apr_pool_cleanup_register(pconf, NULL, modrb_sup_cleanup,
                              apr_pool_cleanup_null);
    modrb_sup_prune();
    for (a = modrb_sup->apps; a != NULL; a = a->next) {
        a->used = 0;
        if (n == 0 && !a->retired) {
            modrb_sup_retire(a);
        }
    }
    modrb_sup->keep = 0;
    if (n == 0) {
        return OK;
    }

    memset(&g, 0, sizeof(g));
    g.pconf = pconf;
    g.p = ptemp;
    g.dir = ap_runtime_dir_relative(pconf, "mod_rb");
    if (g.dir != NULL) {
        modrb_sup_clear(ptemp, g.dir);
    }
    why = modrb_sup_begin_all(&g, main, n);
    LocalFree(g.page.lpSecurityDescriptor);
    LocalFree(g.pipe.lpSecurityDescriptor);
    if (why != NULL) {
        return modrb_sup_cant(main, why);
    }

    for (s = main; s != NULL; s = s->next) {
        const modrb_srv_cfg_t *cfg =
            ap_get_module_config(s->module_config, &rb_module);

        for (a = modrb_sup->apps; a != NULL; a = a->next) {
            if (cfg->app != NULL && a->page != NULL &&
                cfg->app->path == a->page->path && a->watcher != NULL) {
                modrb_sup_log_running(s, cfg, a->pid);
            }
        }
    }
    /* One process that is httpd's parent and its child at once (httpd -X). */
    if (ap_exists_config_define("ONE_PROCESS") ||
        ap_exists_config_define("DEBUG")) {
        modrb_sup_child_find(pconf, main);
    }

    return OK;
}
