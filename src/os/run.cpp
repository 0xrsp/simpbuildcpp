// Running processes: run_capture (one pipe, stdout + stderr merged, everything kept), run_inherit, cmdline_from_argv.
#include "os/os.h"
#include "os/internal.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <windows.h>
#include <stdio.h>

namespace sb {

// The program of a command line as lpApplicationName, so CreateProcessW never searches the current directory: an
// absolute first token is used as is (".exe" added when it has no extension), a bare name is searched on the
// absolute PATH entries (proc.h PROC_SEARCH_SAFE).
static bool resolve_app(const char* cmdline, wchar_t* app, u32 cap, char* err, u32 ecap) {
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
    char tok[PATH_CAP], found[PATH_CAP];
    if (e == s || (u32)(e - s) >= sizeof(tok)) {
        snprintf(err, ecap, "bad command line");
        return false;
    }
    memcpy(tok, s, (size_t)(e - s));
    tok[e - s] = 0;
    if (path_is_absolute(tok)) {
        const char* base = tok;
        for (const char* q = tok; *q; q++)
            if (is_sep(*q)) base = q + 1;
        if (!strchr(base, '.') && strlen(tok) + 4 < sizeof(tok)) strcat(tok, ".exe");
        if (!os_wide(tok, app, cap)) {
            snprintf(err, ecap, "%s: bad path", tok);
            return false;
        }
        return true;
    }
    if (!proc_find_exe_ex(tok, PROC_SEARCH_SAFE, nullptr, found, sizeof(found)) || !os_wide(found, app, cap)) {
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
    if (!cmdline || !resolve_app(cmdline, app, WPATH_CAP, err, cap)) return false;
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

bool run_capture(const char* cmdline, const char* cwd, RunResult* r, char* err, u32 cap) {
    *r = {};
    r->exit_code = -1;
    vec_append(&r->output, "", 0);
    Spawned s;
    if (!run_spawn(cmdline, cwd, &s, err, cap)) return false;
    // Read until every holder of the write end (the child, anything it started) is gone.
    for (;;) {
        if (r->output.cap - r->output.count < 64 * 1024 + 1 &&
            !vec_reserve(&r->output, r->output.count + 64 * 1024 + 1))
            break;
        DWORD got = 0;
        if (!ReadFile((HANDLE)s.out, r->output.data + r->output.count, r->output.cap - r->output.count - 1, &got,
                      nullptr) ||
            got == 0)
            break;
        r->output.count += got;
    }
    r->output.data[r->output.count] = 0;
    WaitForSingleObject((HANDLE)s.process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess((HANDLE)s.process, &code);
    r->exit_code = (i32)code;
    run_spawned_close(&s);
    return true;
}

bool run_inherit(const char* cmdline, const char* cwd, i32* exit_code, char* err, u32 cap) {
    if (exit_code) *exit_code = -1;
    if (cap) err[0] = 0;
    wchar_t* wcmd = cmdline ? wide_dup(cmdline) : nullptr;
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
        if (!CreateProcessW(nullptr, wcmd, nullptr, nullptr, n ? TRUE : FALSE, flags, nullptr, wcwd, &si.StartupInfo,
                            &pi)) {
            win_error(err, cap, "CreateProcess", GetLastError());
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

void run_result_free(RunResult* r) {
    vec_free(&r->output);
    r->exit_code = 0;
}

void cmdline_from_argv(Vec<char>* out, int argc, const char* const* argv) {
    vec_append(out, "", 0);
    for (int i = 0; i < argc; i++) cmdline_arg(out, argv[i]);
}

}   // namespace sb
