// Running processes: run_capture (one pipe, stdout + stderr merged, everything kept), run_inherit, command lines.
#include "os/os.h"
#include "os/internal.h"
#include "zc/fileio.h"
#include "zc/posix.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace sb {

static constexpr u32 CAPTURE_MAX_BYTES = 64u * 1024 * 1024;

#ifdef _WIN32

// The program of a command line as lpApplicationName, so CreateProcessW never searches the current directory: an
// explicit local path is resolved (".exe" added when it has no extension) and checked to be .exe/.com, a bare name
// is searched on the absolute PATH entries (proc.h PROC_SEARCH_SAFE). Scripts (.bat/.cmd), network and device paths
// are always refused.
static bool resolve_app(const char* cmdline, const char* cwd, wchar_t* app, u32 cap, char* err, u32 ecap) {
    const char* p = cmdline;
    while (*p == ' ' || *p == '\t') p++;
    const char* s = p;
    const char* e;
    if (*p == '"') {
        s = ++p;
        e = strchr(s, '"');
        if (!e) e = s + strlen(s);
    } else {
        e = s;
        while (*e && *e != ' ' && *e != '\t') e++;
    }
    char tok[PATH_CAP], resolved[PATH_CAP], found[PATH_CAP];
    if (e == s || (size_t)(e - s) >= sizeof(tok)) {
        snprintf(err, ecap, "bad command line");
        return false;
    }
    memcpy(tok, s, (size_t)(e - s));
    tok[e - s] = 0;
    if (path_is_network(tok) || path_is_device(tok)) {
        snprintf(err, ecap, "%s: network/device executable path refused", tok);
        return false;
    }
    if (strpbrk(tok, "\\/:")) {
        // Reject drive-relative paths ("C:foo.exe") and NTFS alternate data streams ("foo.exe:stream").
        const char* after_drive = (tok[0] && tok[1] == ':' && is_sep(tok[2])) ? tok + 2 : tok;
        if (strchr(after_drive, ':')) {
            snprintf(err, ecap, "%s: invalid executable path", tok);
            return false;
        }
        if (path_is_absolute(tok)) {
            str_copy(resolved, sizeof(resolved), tok);
        } else {
            char base_dir[PATH_CAP];
            const char* b = (cwd && cwd[0]) ? cwd : (cwd_get(base_dir, sizeof(base_dir)) ? base_dir : nullptr);
            if (!b) {
                snprintf(err, ecap, "%s: can't resolve relative path", tok);
                return false;
            }
            path_absolute(tok, b, resolved, sizeof(resolved));
            if (!resolved[0]) {
                snprintf(err, ecap, "%s: path too long", tok);
                return false;
            }
        }
        if (path_is_network(resolved) || path_is_device(resolved)) {
            snprintf(err, ecap, "%s: network/device executable path refused", tok);
            return false;
        }
        const char* base = resolved;
        for (const char* q = resolved; *q; q++)
            if (is_sep(*q)) base = q + 1;
        if (!strchr(base, '.')) {
            if (strlen(resolved) + 4 >= sizeof(resolved)) {
                snprintf(err, ecap, "%s: path too long", tok);
                return false;
            }
            strcat(resolved, ".exe");
        }
        if (!os_is_program(resolved)) {
            snprintf(err, ecap, "%s: only .exe/.com programs are allowed", tok);
            return false;
        }
        if (!os_wide(resolved, app, cap)) {
            snprintf(err, ecap, "%s: bad path", tok);
            return false;
        }
        return true;
    }
    if (strchr(tok, '.') && !os_is_program(tok)) {
        snprintf(err, ecap, "%s: only .exe/.com programs are allowed", tok);
        return false;
    }
    if (!proc_find_exe_ex(tok, PROC_SEARCH_SAFE, nullptr, found, sizeof(found)) || path_is_network(found) ||
        path_is_device(found) || !os_is_program(found) || !os_wide(found, app, cap)) {
        snprintf(err, ecap, "%s: not found", tok);
        return false;
    }
    return true;
}

static void win_error(char* err, u32 cap, const char* what, DWORD code) {
    wchar_t msg[256];
    char m8[512] = "";
    if (FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, msg, 256, nullptr)) {
        utf8_from_wide_trunc(m8, sizeof(m8), msg);
        for (char* q = m8 + strlen(m8); q > m8 && (q[-1] == '\n' || q[-1] == '\r' || q[-1] == ' ' || q[-1] == '.');)
            *--q = 0;
    }
    snprintf(err, cap, "%s: %s (%lu)", what, m8, code);
}

// Children share our console when we are attached to one, visible or not (no extra conhost: CREATE_NO_WINDOW costs a
// hidden conhost.exe per child); without one they get a hidden console, never a window.
static DWORD console_flags() {
    DWORD pid;
    return GetConsoleProcessList(&pid, 1) ? 0 : CREATE_NO_WINDOW;
}

// STARTUPINFOEXW with an attribute list that restricts inheritance to `handles` (n >= 1).
struct InheritList {
    LPPROC_THREAD_ATTRIBUTE_LIST attrs;
    HANDLE handles[3];
};

static bool inherit_list_init(InheritList* l, u32 n) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    l->attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(size);
    if (!l->attrs) return false;
    if (!InitializeProcThreadAttributeList(l->attrs, 1, 0, &size)) {
        free(l->attrs);
        l->attrs = nullptr;
        return false;
    }
    if (!UpdateProcThreadAttribute(l->attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, l->handles, n * sizeof(HANDLE),
                                   nullptr, nullptr)) {
        DeleteProcThreadAttributeList(l->attrs);
        free(l->attrs);
        l->attrs = nullptr;
        return false;
    }
    return true;
}

static void inherit_list_free(InheritList* l) {
    if (!l->attrs) return;
    DeleteProcThreadAttributeList(l->attrs);
    free(l->attrs);
    l->attrs = nullptr;
}

bool run_spawn(const char* cmdline, const char* cwd, Spawned* s, char* err, u32 cap) {
    *s = {};
    if (cap) err[0] = 0;
    wchar_t app[WPATH_CAP];
    if (!cmdline || !resolve_app(cmdline, cwd, app, WPATH_CAP, err, cap)) return false;
    wchar_t* wcmd = wide_dup(cmdline);
    wchar_t* wcwd = cwd && cwd[0] ? wide_dup(cwd) : nullptr;
    HANDLE rd = nullptr, wr = nullptr, nul = INVALID_HANDLE_VALUE;
    InheritList il = {};
    PROCESS_INFORMATION pi = {};
    bool ok = false;
    do {
        if (!wcmd || (cwd && cwd[0] && !wcwd)) {
            snprintf(err, cap, "bad command line / working directory");
            break;
        }
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
        if (!CreatePipe(&rd, &wr, &sa, 64 * 1024)) {
            win_error(err, cap, "CreatePipe", GetLastError());
            break;
        }
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        if (nul == INVALID_HANDLE_VALUE) {
            win_error(err, cap, "NUL", GetLastError());
            break;
        }
        il.handles[0] = nul;
        il.handles[1] = wr;
        if (!inherit_list_init(&il, 2)) {
            win_error(err, cap, "process attributes", GetLastError());
            break;
        }
        STARTUPINFOEXW si = {};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nul;
        si.StartupInfo.hStdOutput = wr;
        si.StartupInfo.hStdError = wr;
        si.lpAttributeList = il.attrs;
        if (!CreateProcessW(app, wcmd, nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | console_flags(), nullptr,
                            wcwd, &si.StartupInfo, &pi)) {
            char what[PATH_CAP];
            utf8_from_wide_trunc(what, sizeof(what), app);
            win_error(err, cap, what, GetLastError());
            break;
        }
        CloseHandle(pi.hThread);
        s->process = pi.hProcess;
        s->out = rd;
        rd = nullptr;
        ok = true;
    } while (false);
    // Our copy of the write end must go, or the reader never sees EOF.
    if (rd) CloseHandle(rd);
    if (wr) CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    inherit_list_free(&il);
    free(wcmd);
    free(wcwd);
    return ok;
}

void run_spawned_close(Spawned* s) {
    if (s->process) CloseHandle((HANDLE)s->process);
    if (s->out) CloseHandle((HANDLE)s->out);
    *s = {};
}

u32 run_spawned_read(Spawned* s, void* buf, u32 n) {
    DWORD got = 0;
    return s->out && ReadFile((HANDLE)s->out, buf, n, &got, nullptr) ? got : 0;
}

void run_spawned_stop_reading(Spawned* s) {
    if (s->out) CloseHandle((HANDLE)s->out);
    s->out = nullptr;
}

i32 run_spawned_wait(Spawned* s) {
    WaitForSingleObject((HANDLE)s->process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess((HANDLE)s->process, &code);
    return (i32)code;
}

bool cmdline_split(const char* cmdline, Vec<char*>* out) {
    if (!cmdline || !cmdline[0]) return false;
    wchar_t* wcl = wide_dup(cmdline);
    if (!wcl) return false;
    int argc = 0;
    wchar_t** wargv = CommandLineToArgvW(wcl, &argc);
    free(wcl);
    if (!wargv) return false;
    bool ok = argc >= 1;
    for (int i = 0; i < argc && ok; i++) {
        char* a = wargv[i][0] ? utf8_dup(wargv[i]) : (char*)calloc(1, 1);
        ok = a && vec_push(out, a);
        if (!ok) free(a);
    }
    LocalFree(wargv);
    return ok;
}

const char* args_get(int* argc, char*** argv, char** cmdline) {
    const wchar_t* wcl = GetCommandLineW();
    int n = 0;
    wchar_t** wargv = CommandLineToArgvW(wcl, &n);
    if (!wargv || n < 1) return "can't read the command line";
    char** a = (char**)calloc((size_t)n + 1, sizeof(char*));
    if (!a) return "out of memory";
    for (int i = 0; i < n; i++) {
        a[i] = wargv[i][0] ? utf8_dup(wargv[i]) : (char*)calloc(1, 1);
        if (!a[i]) return "invalid UTF-16 argument or out of memory";      // we are about to exit
    }
    LocalFree(wargv);
    *argc = n;
    *argv = a;
    *cmdline = utf8_dup(wcl);
    return nullptr;
}

bool run_inherit(const char* cmdline, const char* cwd, i32* exit_code, char* err, u32 cap) {
    if (exit_code) *exit_code = -1;
    if (cap) err[0] = 0;
    wchar_t app[WPATH_CAP];
    if (!cmdline || !resolve_app(cmdline, cwd, app, WPATH_CAP, err, cap)) return false;
    wchar_t* wcmd = wide_dup(cmdline);
    wchar_t* wcwd = cwd && cwd[0] ? wide_dup(cwd) : nullptr;
    InheritList il = {};
    HANDLE dup[3] = {};
    bool ok = false;
    do {
        if (!wcmd || (cwd && cwd[0] && !wcwd)) {
            snprintf(err, cap, "bad command line / working directory");
            break;
        }
        // Inheritable duplicates of our std handles, and only those are inherited.
        static const DWORD which[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
        u32 n = 0;
        const HANDLE self = GetCurrentProcess();
        for (u32 i = 0; i < 3; i++) {
            HANDLE h = GetStdHandle(which[i]);
            if (!h || h == INVALID_HANDLE_VALUE) continue;
            if (!DuplicateHandle(self, h, self, &dup[i], 0, TRUE, DUPLICATE_SAME_ACCESS)) {
                dup[i] = nullptr;
                continue;
            }
            il.handles[n++] = dup[i];
        }
        if (n && !inherit_list_init(&il, n)) {
            win_error(err, cap, "process attributes", GetLastError());
            break;
        }
        STARTUPINFOEXW si = {};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = dup[0];
        si.StartupInfo.hStdOutput = dup[1];
        si.StartupInfo.hStdError = dup[2];
        si.lpAttributeList = il.attrs;
        PROCESS_INFORMATION pi = {};
        const DWORD flags = (n ? EXTENDED_STARTUPINFO_PRESENT : 0) | console_flags();
        if (!CreateProcessW(app, wcmd, nullptr, nullptr, n ? TRUE : FALSE, flags, nullptr, wcwd, &si.StartupInfo,
                            &pi)) {
            char what[PATH_CAP];
            utf8_from_wide_trunc(what, sizeof(what), app);
            win_error(err, cap, what, GetLastError());
            break;
        }
        CloseHandle(pi.hThread);
        for (u32 i = 0; i < 3; i++) {
            if (dup[i]) CloseHandle(dup[i]);
            dup[i] = nullptr;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (exit_code) *exit_code = (i32)code;
        CloseHandle(pi.hProcess);
        ok = true;
    } while (false);
    for (HANDLE h : dup)
        if (h) CloseHandle(h);
    inherit_list_free(&il);
    free(wcmd);
    free(wcwd);
    return ok;
}

#else

// The rules of CommandLineToArgvW for arguments (2n backslashes + '"' = n backslashes + quote toggle, 2n+1 + '"' = n +
// literal quote, "" inside quotes = literal quote), for argv[0] too: what cmdline_arg writes comes back unchanged.
bool cmdline_split(const char* cmdline, Vec<char*>* out) {
    if (!cmdline) return false;
    const size_t len = strlen(cmdline);
    char* tok = (char*)malloc(len + 1);         // no argument is longer than the line
    if (!tok) return false;
    const u32 before = out->count;
    const char* s = cmdline;
    bool ok = true;
    for (;;) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        size_t n = 0;
        bool quoted = false;
        while (*s && (quoted || (*s != ' ' && *s != '\t'))) {
            if (*s == '\\') {
                size_t k = 0;
                while (s[k] == '\\') k++;
                s += k;
                if (*s == '"') {
                    for (size_t i = 0; i < k / 2; i++) tok[n++] = '\\';
                    if (k & 1) tok[n++] = *s++;
                } else {
                    for (size_t i = 0; i < k; i++) tok[n++] = '\\';
                }
            } else if (*s == '"') {
                if (quoted && s[1] == '"') {
                    tok[n++] = '"';
                    s++;
                }
                quoted = !quoted;
                s++;
            } else {
                tok[n++] = *s++;
            }
        }
        char* a = (char*)malloc(n + 1);
        if (!a || !vec_push(out, a)) {
            free(a);
            ok = false;
            break;
        }
        memcpy(a, tok, n);
        a[n] = 0;
    }
    free(tok);
    return ok && out->count > before;
}

static void args_free(Vec<char*>* v) {
    for (u32 i = 0; i < v->count; i++) free(v->data[i]);
    vec_free(v);
}

// The program argv[0] names, absolute: a path (relative to the child's cwd) or a bare name on the absolute PATH
// entries, never the current directory; never a script.
static bool resolve_app(const char* tok, const char* cwd, char* app, u32 cap, char* err, u32 ecap) {
    if (!tok[0]) {
        snprintf(err, ecap, "bad command line");
        return false;
    }
    if (strchr(tok, '/')) {
        char base[PATH_CAP];
        if (tok[0] != '/' && (!cwd || !cwd[0])) {
            if (!cwd_get(base, sizeof(base))) {
                snprintf(err, ecap, "%s: can't resolve relative path", tok);
                return false;
            }
            cwd = base;
        }
        // Not normalized: "link/../tool" means what the system makes of it.
        const int n = tok[0] == '/' ? snprintf(app, cap, "%s", tok) : snprintf(app, cap, "%s/%s", cwd, tok);
        if (n < 0 || (u32)n >= cap) {
            snprintf(err, ecap, "%s: path too long", tok);
            return false;
        }
    } else if (!proc_find_exe_ex(tok, PROC_SEARCH_SAFE, nullptr, app, cap)) {
        snprintf(err, ecap, "%s: not found", tok);
        return false;
    }
    struct stat st;
    if (stat(app, &st) != 0) {
        fs_error(err, ecap, tok, (u32)errno);
        return false;
    }
    if (!os_is_program(app)) {
        snprintf(err, ecap, "%s: not a program (no execute permission, or a script: start its interpreter)", tok);
        return false;
    }
    return true;
}

#ifdef __APPLE__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"    // its new name needs macOS 26
static int add_chdir(posix_spawn_file_actions_t* fa, const char* dir) {
    return posix_spawn_file_actions_addchdir_np(fa, dir);
}
#pragma clang diagnostic pop
#else
static int add_chdir(posix_spawn_file_actions_t* fa, const char* dir) {
    return posix_spawn_file_actions_addchdir_np(fa, dir);
}
#endif

// Starts cmdline; out_wr >= 0: stdin /dev/null and both outputs there, else our own three. 0 or an errno (err filled).
static int start(const char* cmdline, const char* cwd, int out_wr, pid_t* pid, char* err, u32 cap) {
    Vec<char*> argv = {};
    char app[2 * PATH_CAP];
    int rc = EINVAL;
    char* end = nullptr;
    if (!cmdline_split(cmdline, &argv)) {
        snprintf(err, cap, "bad command line");
    } else if (!vec_push(&argv, end)) {
        snprintf(err, cap, "out of memory");
    } else if (resolve_app(argv.data[0], cwd, app, sizeof(app), err, cap)) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        rc = 0;
        if (out_wr >= 0) {
            rc = posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
            if (!rc) rc = posix_spawn_file_actions_adddup2(&fa, out_wr, STDOUT_FILENO);
            if (!rc) rc = posix_spawn_file_actions_adddup2(&fa, out_wr, STDERR_FILENO);
        }
        if (!rc && cwd && cwd[0]) rc = add_chdir(&fa, cwd);
        posix_spawnattr_t at;
        posix_spawnattr_init(&at);
#ifdef __APPLE__
        // The child gets the three above and nothing else, whatever another thread is opening right now.
        for (int fd = 0; out_wr < 0 && fd < 3 && !rc; fd++)
            if (fcntl(fd, F_GETFD) >= 0) rc = posix_spawn_file_actions_addinherit_np(&fa, fd);
        if (!rc) rc = posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
        if (!rc) rc = posix_spawn(pid, app, &fa, &at, argv.data, environ);
        posix_spawnattr_destroy(&at);
        posix_spawn_file_actions_destroy(&fa);
        if (rc) fs_error(err, cap, app, (u32)rc);
    }
    args_free(&argv);
    return rc;
}

static i32 wait_child(pid_t pid) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

bool run_spawn(const char* cmdline, const char* cwd, Spawned* s, char* err, u32 cap) {
    *s = {};
    if (cap) err[0] = 0;
    int p[2];
    if (!posix_pipe(p)) {
        fs_error(err, cap, "pipe", (u32)errno);
        return false;
    }
    pid_t pid = 0;
    const int rc = start(cmdline, cwd, p[1], &pid, err, cap);
    close(p[1]);                // or the reader never sees the end
    if (rc) {
        close(p[0]);
        return false;
    }
    s->process = (void*)(intptr_t)pid;
    s->out = (void*)(intptr_t)(p[0] + 1);
    return true;
}

u32 run_spawned_read(Spawned* s, void* buf, u32 n) {
    if (!s->out) return 0;
    ssize_t r;
    do r = read((int)(intptr_t)s->out - 1, buf, n);
    while (r < 0 && errno == EINTR);
    return r > 0 ? (u32)r : 0;
}

void run_spawned_stop_reading(Spawned* s) {
    if (s->out) close((int)(intptr_t)s->out - 1);
    s->out = nullptr;
}

i32 run_spawned_wait(Spawned* s) {
    if (!s->process) return -1;
    const i32 code = wait_child((pid_t)(intptr_t)s->process);
    s->process = nullptr;
    return code;
}

void run_spawned_close(Spawned* s) {
    run_spawned_stop_reading(s);
    if (s->process) waitpid((pid_t)(intptr_t)s->process, nullptr, WNOHANG);    // given up on: gone with us if it still runs
    *s = {};
}

bool run_inherit(const char* cmdline, const char* cwd, i32* exit_code, char* err, u32 cap) {
    if (exit_code) *exit_code = -1;
    if (cap) err[0] = 0;
    pid_t pid = 0;
    if (start(cmdline, cwd, -1, &pid, err, cap) != 0) return false;
    const i32 code = wait_child(pid);
    if (exit_code) *exit_code = code;
    return true;
}

#endif

bool run_capture(const char* cmdline, const char* cwd, RunResult* r, char* err, u32 cap) {
    *r = {};
    r->exit_code = -1;
    if (!vec_append(&r->output, "", 0)) {
        snprintf(err, cap, "out of memory");
        return false;
    }
    Spawned s;
    if (!run_spawn(cmdline, cwd, &s, err, cap)) return false;
    // Read until every holder of the write end (the child, anything it started) is gone, capped at CAPTURE_MAX_BYTES.
    bool capped = false;
    for (;;) {
        if (r->output.count >= CAPTURE_MAX_BYTES) {
            capped = true;
            break;
        }
        const u32 rem = CAPTURE_MAX_BYTES - r->output.count;
        const u32 chunk = rem < 64 * 1024 ? rem : 64 * 1024;
        if (r->output.cap - r->output.count < chunk + 1) {
            if (chunk >= 0xFFFFFFFFu - r->output.count || !vec_reserve(&r->output, r->output.count + chunk + 1)) {
                capped = true;
                break;
            }
        }
        u32 avail = r->output.cap - r->output.count - 1;
        if (avail > rem) avail = rem;
        const u32 got = run_spawned_read(&s, r->output.data + r->output.count, avail);
        if (!got) break;
        r->output.count += got;
    }
    if (r->output.data) r->output.data[r->output.count] = 0;
    // Close read end before waiting so a child still writing gets a broken pipe instead of deadlocking.
    if (capped) run_spawned_stop_reading(&s);
    r->exit_code = run_spawned_wait(&s);
    run_spawned_close(&s);
    return true;
}

void run_result_free(RunResult* r) {
    vec_free(&r->output);
    r->exit_code = 0;
}

void cmdline_from_argv(Vec<char>* out, int argc, const char* const* argv) {
    vec_append(out, "", 0);
    for (int i = 0; i < argc; i++) cmdline_arg(out, argv[i]);
}

}   // namespace sb
