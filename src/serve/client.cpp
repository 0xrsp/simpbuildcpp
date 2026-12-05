// simpbuild serve, client side (serve.h): pipe name, serve_record (what `simpbuild cc` calls after every cacheable
// compile: must cost nothing when no daemon runs), stop / status / detach.
#include "serve/serve.h"
#include "serve/proto.h"
#include "os/os.h"
#include "zc/hashmap.h"
#include "zc/pipe.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <windows.h>
#include <aclapi.h>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {

constexpr u32 RECORD_TIMEOUT_MS = 200;      // write + ack of one record (the daemon only queues it)
constexpr u32 BUSY_WAIT_MS = 50;            // every pipe instance busy: wait this long once for a free one

INIT_ONCE g_user_once = INIT_ONCE_STATIC_INIT;
char g_user_hex[17] = "";

BOOL CALLBACK init_user_hex(PINIT_ONCE, PVOID, PVOID*) {
    char u[1024] = "";
    if (!os_user_sid(u, sizeof(u))) {
        wchar_t w[257];
        DWORD n = ARRAY_COUNT(w);
        if (!GetUserNameW(w, &n) || !utf8_from_wide(u, sizeof(u), w)) str_copy(u, sizeof(u), "user");
    }
    snprintf(g_user_hex, sizeof(g_user_hex), "%016llx", (unsigned long long)hash64_str(u));
    return TRUE;
}

void user_part(char* out, u32 cap) {
    InitOnceExecuteOnce(&g_user_once, init_user_hex, nullptr, nullptr);
    str_copy(out, cap, g_user_hex);
}

DWORD own_integrity_rid() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return SECURITY_MANDATORY_MEDIUM_RID;
    alignas(8) u8 buf[128];
    DWORD n = 0;
    DWORD rid = SECURITY_MANDATORY_MEDIUM_RID;
    if (GetTokenInformation(tok, TokenIntegrityLevel, buf, sizeof(buf), &n)) {
        PSID sid = ((TOKEN_MANDATORY_LABEL*)buf)->Label.Sid;
        if (sid && IsValidSid(sid) && *GetSidSubAuthorityCount(sid))
            rid = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1u);
    }
    CloseHandle(tok);
    return rid;
}

// Verifies the pipe's mandatory integrity label is at least our own process's integrity level
// (prevents a lower-integrity process of the same user from intercepting an elevated client's requests).
bool pipe_integrity_ok(HANDLE h) {
    PACL sacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(h, SE_KERNEL_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, &sacl, &sd) !=
        ERROR_SUCCESS)
        return false;
    DWORD pipe_rid = SECURITY_MANDATORY_MEDIUM_RID;
    if (sacl) {
        for (DWORD i = 0; i < sacl->AceCount; i++) {
            ACE_HEADER* ace = nullptr;
            if (!GetAce(sacl, i, (void**)&ace) || ace->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) continue;
            PSID sid = &((SYSTEM_MANDATORY_LABEL_ACE*)ace)->SidStart;
            if (IsValidSid(sid) && *GetSidSubAuthorityCount(sid))
                pipe_rid = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1u);
            else
                pipe_rid = SECURITY_MANDATORY_UNTRUSTED_RID;
            break;
        }
    }
    if (sd) LocalFree(sd);
    return pipe_rid >= own_integrity_rid();
}

bool pipe_name_w(const char* cache_dir, wchar_t* out, u32 cap) {
    char name[256];
    serve_pipe_name(cache_dir, name, sizeof(name));
    return name[0] && wide_from_utf8(out, cap, name) > 0;
}

// Opens the daemon's pipe (overlapped). INVALID_HANDLE_VALUE when none runs: when the pipe doesn't exist this is
// one failing CreateFileW (no waiting, no retry).
HANDLE open_pipe(const char* cache_dir) {
    wchar_t name[300];
    if (!pipe_name_w(cache_dir, name, ARRAY_COUNT(name))) return INVALID_HANDLE_VALUE;
    const DWORD access = GENERIC_READ | GENERIC_WRITE | READ_CONTROL;
    const DWORD attrs = FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS;
    HANDLE h = CreateFileW(name, access, 0, nullptr, OPEN_EXISTING, attrs, nullptr);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(name, BUSY_WAIT_MS))
        h = CreateFileW(name, access, 0, nullptr, OPEN_EXISTING, attrs, nullptr);
    if (h == INVALID_HANDLE_VALUE) return h;
    if (!pipe_owned_by_us(h) || !pipe_integrity_ok(h)) {     // someone else's or lower-IL pipe: never talk to it
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// Sends one request line and reads the reply: "ok\n", or "<n>\n" + n bytes (then *text = those bytes). False when
// no daemon answers within timeout_ms overall.
bool request(const char* cache_dir, const char* line, u32 len, Vec<char>* text, u32 timeout_ms) {
    const u64 deadline = now_ms() + timeout_ms;
    auto remaining = [deadline]() -> u32 {
        u64 now = now_ms();
        if (now >= deadline) return 0;
        u64 d = deadline - now;
        return d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)d;
    };
    HANDLE h = open_pipe(cache_dir);
    if (h == INVALID_HANDLE_VALUE) return false;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    u32 rem = remaining();
    bool ok = ev && rem > 0 && pipe_write_all(h, line, len, ev, rem);
    Vec<char> got = {};
    bool done = false;
    while (ok && !done) {
        rem = remaining();
        if (rem == 0) {
            ok = false;
            break;
        }
        char buf[4096];
        u32 n = 0;
        ok = pipe_io(h, buf, sizeof(buf), false, ev, &n, rem) && n > 0;
        if (!ok) break;
        if (!vec_append(&got, buf, n) || !got.data) {
            ok = false;
            break;
        }
        const char* nl = (const char*)memchr(got.data, '\n', got.count);
        if (!nl) {
            ok = got.count < 32;
            continue;
        }
        u32 head = (u32)(nl - got.data);
        if (head == 2 && memcmp(got.data, "ok", 2) == 0) {
            done = true;
            if (text) text->count = 0;
            break;
        }
        u32 want = 0;
        for (u32 i = 0; i < head && ok; i++) {
            ok = got.data[i] >= '0' && got.data[i] <= '9' && i < 9;
            want = want * 10 + (u32)(got.data[i] - '0');
        }
        ok = ok && head > 0 && want <= SERVE_MAX_REPLY;
        if (ok && got.count - head - 1 >= want) {
            if (text) {
                text->count = 0;
                if (!vec_append(text, got.data + head + 1, want)) ok = false;
            }
            done = true;
        }
    }
    vec_free(&got);
    if (ev) CloseHandle(ev);
    CloseHandle(h);
    return ok && done;
}

// True when the single-instance mutex of this cache dir exists (a daemon process is alive).
bool daemon_alive(const char* cache_dir) {
    wchar_t name[128];
    serve_mutex_name(cache_dir, name, ARRAY_COUNT(name));
    if (!name[0]) return false;
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (!m) return false;
    CloseHandle(m);
    return true;
}

}   // namespace

void serve_pipe_name(const char* cache_dir, char* out, u32 cap) {
    char user[32], hex[17];
    user_part(user, sizeof(user));
    serve_id_hex(cache_dir, hex);
    int n = snprintf(out, cap, "\\\\.\\pipe\\simpbuild-%s-%s", user, hex);
    if ((n < 0 || (u32)n >= cap) && cap) out[0] = 0;
}

void serve_mutex_name(const char* cache_dir, wchar_t* out, u32 cap) {
    char user[32], hex[17];
    user_part(user, sizeof(user));
    serve_id_hex(cache_dir, hex);
    int n = swprintf(out, cap, L"Local\\simpbuild-serve-%hs-%hs", user, hex);
    if ((n < 0 || (u32)n >= cap) && cap) out[0] = 0;
}

void serve_record(const char* cache_dir, const CompileRecord* r) {
    if (!r || !r->cwd || !r->obj || r->argc < 1 || !r->argv) return;
    HANDLE h = open_pipe(cache_dir);
    if (h == INVALID_HANDLE_VALUE) return;      // no daemon: the common case, one failed CreateFileW

    // The environment the key depends on, so the prewarm compiles what this build compiles.
    Vec<char> envbuf = {};
    Vec<u32> envoff = {};
    constexpr u32 VAL_CAP = 32768;
    wchar_t* val = (wchar_t*)malloc(VAL_CAP * sizeof(wchar_t));
    for (u32 i = 0; i < SERVE_ENV_COUNT && val; i++) {
        wchar_t wn[64];
        if (!wide_from_utf8(wn, ARRAY_COUNT(wn), SERVE_ENV[i])) continue;
        SetLastError(0);
        DWORD n = GetEnvironmentVariableW(wn, val, VAL_CAP);
        bool set = n > 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        if (n >= VAL_CAP) continue;
        u32 off = envbuf.count;
        bool eok = vec_append_str(&envbuf, SERVE_ENV[i]);
        if (eok && set) {
            eok = vec_append(&envbuf, "=", 1);
            if (eok && n > 0) {
                char* v = utf8_dup(val, n);
                eok = v && vec_append_str(&envbuf, v);
                free(v);
            }
        }
        if (eok) eok = vec_append(&envbuf, "", 1);     // keep the NUL between entries
        if (!eok || !vec_push(&envoff, off)) envbuf.count = off;
    }
    const char* env[SERVE_ENV_MAX];
    u32 envc = 0;
    for (u32 i = 0; i < envoff.count && envbuf.data; i++) env[envc++] = envbuf.data + envoff.data[i];

    Vec<char> line = {};
    serve_encode_record(&line, r, envc, env);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (line.data && line.count <= SERVE_MAX_LINE && ev && pipe_write_all(h, line.data, line.count, ev,
                                                                           RECORD_TIMEOUT_MS)) {
        // Wait for the ack: a client that closes right after writing can lose its message (the server instance
        // may not have been connected yet).
        char ack[8];
        u32 n = 0;
        pipe_io(h, ack, sizeof(ack), false, ev, &n, RECORD_TIMEOUT_MS);
    }
    if (ev) CloseHandle(ev);
    CloseHandle(h);
    vec_free(&line);
    vec_free(&envbuf);
    vec_free(&envoff);
    free(val);
}

bool serve_stop(const char* cache_dir) {
    // The reply may be lost when the daemon closes its pipe right away: what counts is that it goes away.
    if (!request(cache_dir, "stop\n", 5, nullptr, 2000) && !daemon_alive(cache_dir)) return false;
    // Wait for the process to be gone (its mutex disappears with it), so a new one can start right after.
    for (u32 i = 0; i < 300 && daemon_alive(cache_dir); i++) Sleep(50);
    return !daemon_alive(cache_dir);
}

bool serve_status(const char* cache_dir, Vec<char>* text) {
    return request(cache_dir, "status\n", 7, text, 5000);
}

bool serve_detach(const char* cache_dir, const char* self_exe) {
    if (request(cache_dir, "ping\n", 5, nullptr, 1000)) return true;
    wchar_t* app = wide_dup(self_exe);
    Vec<char> cmd = {};
    cmdline_arg(&cmd, self_exe);
    cmdline_arg(&cmd, "serve");
    wchar_t* wcmd = cmd.data ? wide_dup(cmd.data) : nullptr;
    wchar_t* wdir = wide_dup(cache_dir);
    bool started = false;
    if (app && wcmd) {
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi = {};
        const DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
        // Leave the caller's job when allowed (a shell or build tool that kills its tree must not take us along).
        started = CreateProcessW(app, wcmd, nullptr, nullptr, FALSE, flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, wdir,
                                 &si, &pi) ||
                  CreateProcessW(app, wcmd, nullptr, nullptr, FALSE, flags, nullptr, wdir, &si, &pi);
        if (started) {
            CloseHandle(pi.hThread);
            // Ready when it answers (or gone: another one won the race, or it failed).
            for (u32 i = 0; i < 100; i++) {
                if (request(cache_dir, "ping\n", 5, nullptr, 1000)) break;
                if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) break;
            }
            CloseHandle(pi.hProcess);
            started = request(cache_dir, "ping\n", 5, nullptr, 1000);
        }
    }
    free(app);
    free(wcmd);
    free(wdir);
    vec_free(&cmd);
    return started;
}

}   // namespace sb
