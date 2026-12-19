// Small file / environment helpers: temp_path, file_read, file_stat, env_*, owner SD (+ the internal ones in
// internal.h).
#include "os/os.h"
#include "os/disk.h"
#include "os/internal.h"
#include "zc/fileio.h"
#include "zc/rand.h"
#include "zc/str.h"
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sb {

static constexpr u32 ENV_READ_MAX = 1024 * 1024;

static bool handle_read_capped(void* h, u64 size_hint, u32 max_bytes, Vec<char>* out) {
    out->count = 0;
    const u32 limit = max_bytes < 0xFFFFFFF0u ? max_bytes : 0xFFFFFFF0u;
    if (size_hint > limit) return false;
    if (!vec_reserve(out, (u32)size_hint + 2)) return false;      // +1 NUL, +1 so the EOF read needs no growth
    for (;;) {
        if (out->count > limit) return false;
        const u32 rem = limit - out->count + 1;                   // +1 to detect a file growing past limit
        if (out->cap - out->count < 2) {
            u64 grow = (u64)out->cap + ((u64)out->cap >> 1) + 64 * 1024;
            u64 cap_max = (u64)limit + 2;
            if (grow > cap_max) grow = cap_max;
            if (grow <= out->cap || !vec_reserve(out, (u32)grow)) return false;
        }
        u32 want = out->cap - out->count - 1;
        if (want > rem) want = rem;
        u32 got = 0;
        if (!disk_read(h, out->data + out->count, want, &got)) return false;
        if (got == 0) break;
        out->count += got;
        if (out->count > limit) return false;
    }
    out->data[out->count] = 0;
    return true;
}

bool handle_read_all(void* h, u64 size_hint, Vec<char>* out) {
    return handle_read_capped(h, size_hint, 0xFFFFFFF0u, out);
}

#ifdef _WIN32

bool os_wide(const char* path, wchar_t* out, u32 cap) { return path && path[0] && path_wide_long(path, out, cap); }

bool env_get(const char* name, char* out, u32 cap) {
    if (cap) out[0] = 0;
    wchar_t wn[128], v[PATH_CAP];
    if (!wide_from_utf8(wn, 128, name)) return false;
    SetLastError(0);
    DWORD n = GetEnvironmentVariableW(wn, v, PATH_CAP);
    if (n >= PATH_CAP) return false;
    if (n == 0) return GetLastError() != ERROR_ENVVAR_NOT_FOUND;     // set but empty
    return utf8_from_wide(out, cap, v) > 0;
}

bool env_get_vec(const char* name, Vec<char>* out) {
    out->count = 0;
    vec_append(out, "", 0);
    wchar_t wn[128];
    if (!wide_from_utf8(wn, 128, name)) return false;
    SetLastError(0);
    wchar_t small[1024];
    DWORD n = GetEnvironmentVariableW(wn, small, 1024);
    if (n == 0) return GetLastError() != ERROR_ENVVAR_NOT_FOUND;
    wchar_t* w = small;
    if (n >= 1024) {
        w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
        if (!w) return false;
        DWORD m = GetEnvironmentVariableW(wn, w, n);
        if (m == 0 || m >= n) {
            free(w);
            return false;
        }
    }
    char* s = utf8_dup(w);
    if (w != small) free(w);
    if (!s) return false;
    if (!vec_append_str(out, s)) {
        free(s);
        return false;
    }
    free(s);
    return true;
}

bool env_read(const char* name, Vec<char>* out, bool* is_set) {
    out->count = 0;
    if (is_set) *is_set = false;
    wchar_t wname[128];
    if (!wide_from_utf8(wname, ARRAY_COUNT(wname), name)) return false;
    SetLastError(0);
    DWORD n = GetEnvironmentVariableW(wname, nullptr, 0);
    if (n == 0) {
        if (GetLastError() == ERROR_ENVVAR_NOT_FOUND) return true;
        if (is_set) *is_set = true;
        return vec_append(out, "", 0);
    }
    if (n > ENV_READ_MAX) return false;
    wchar_t* wbuf = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!wbuf) return false;
    DWORD got = GetEnvironmentVariableW(wname, wbuf, n);
    if (got == 0 || got >= n) {
        free(wbuf);
        return false;
    }
    char* u = utf8_dup(wbuf);
    free(wbuf);
    if (!u) return false;
    bool ok = vec_append_str(out, u);
    free(u);
    if (ok && is_set) *is_set = true;
    return ok;
}

// The base name (ignoring trailing dots/spaces Windows strips) ends with ".exe" or ".com".
bool os_is_program(const char* p) {
    const char* base = p;
    for (const char* q = p; *q; q++)
        if (is_sep(*q)) base = q + 1;
    size_t n = strlen(base);
    while (n > 0 && (base[n - 1] == '.' || base[n - 1] == ' ')) n--;
    if (n < 5) return false;
    return _strnicmp(base + n - 4, ".exe", 4) == 0 || _strnicmp(base + n - 4, ".com", 4) == 0;
}

static unsigned long process_id() { return GetCurrentProcessId(); }

u64 os_weak_random() {
    LARGE_INTEGER qpc = {};
    QueryPerformanceCounter(&qpc);
    return GetTickCount64() ^ (u64)qpc.QuadPart ^ ((u64)GetCurrentProcessId() << 16);
}

bool file_read_capped(const char* path, u32 max_bytes, Vec<char>* out) {
    out->count = 0;
    if (out->data) out->data[0] = 0;
    wchar_t w[WPATH_CAP];
    if (!os_wide(path, w, WPATH_CAP)) return false;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && (u64)sz.QuadPart <= max_bytes &&
              handle_read_capped(h, (u64)sz.QuadPart, max_bytes, out);
    CloseHandle(h);
    if (!ok) {
        out->count = 0;
        if (out->data) out->data[0] = 0;
    }
    return ok;
}

bool os_user_sid(char* out, u32 cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    DWORD need = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
    bool ok = false;
    if (need > 0 && need <= 64 * 1024) {
        void* buf = malloc(need);
        if (buf && GetTokenInformation(tok, TokenUser, buf, need, &need)) {
            const TOKEN_USER* tu = (const TOKEN_USER*)buf;
            LPWSTR wsid = nullptr;
            if (tu->User.Sid && ConvertSidToStringSidW(tu->User.Sid, &wsid)) {
                ok = utf8_from_wide(out, cap, wsid) > 0;
                LocalFree(wsid);
            }
        }
        free(buf);
    }
    CloseHandle(tok);
    if (!ok) out[0] = 0;
    return ok;
}

bool os_owner_sd(void** out_sd) {
    if (!out_sd) return false;
    *out_sd = nullptr;
    char sid[256];
    if (!os_user_sid(sid, sizeof(sid))) return false;
    char sddl8[320];
    int n = snprintf(sddl8, sizeof(sddl8), "D:P(A;;GA;;;%s)", sid);
    if (n <= 0 || (u32)n >= sizeof(sddl8)) return false;
    wchar_t wsddl[320];
    if (!wide_from_utf8(wsddl, ARRAY_COUNT(wsddl), sddl8)) return false;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(wsddl, SDDL_REVISION_1, &sd, nullptr)) return false;
    *out_sd = sd;
    return true;
}

void os_free_sd(void* sd) {
    if (sd) LocalFree(sd);
}

#else

// Values aren't checked for UTF-8: paths on Linux are bytes.
bool env_get(const char* name, char* out, u32 cap) {
    if (cap) out[0] = 0;
    const char* v = getenv(name);
    const size_t n = v ? strlen(v) : 0;
    if (!v || n >= cap) return false;
    memcpy(out, v, n + 1);
    return true;
}

bool env_get_vec(const char* name, Vec<char>* out) {
    out->count = 0;
    const char* v = getenv(name);
    return vec_append_str(out, v ? v : "") && v;
}

bool env_read(const char* name, Vec<char>* out, bool* is_set) {
    out->count = 0;
    if (is_set) *is_set = false;
    const char* v = getenv(name);
    if (!v) return true;
    if (strlen(v) > ENV_READ_MAX || !vec_append_str(out, v)) return false;
    if (is_set) *is_set = true;
    return true;
}

bool os_is_program(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 && errno != EACCES) return false;        // executable but not readable is fine
    struct stat st;
    bool ok = (fd >= 0 ? fstat(fd, &st) : stat(path, &st)) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
    char head[2];
    if (ok && fd >= 0 && pread(fd, head, 2, 0) == 2 && head[0] == '#' && head[1] == '!') ok = false;
    if (fd >= 0) close(fd);
    return ok;
}

static unsigned long process_id() { return (unsigned long)getpid(); }

u64 os_weak_random() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000007ull ^ (u64)t.tv_nsec ^ ((u64)getpid() << 40);
}

bool file_read_capped(const char* path, u32 max_bytes, Vec<char>* out) {
    out->count = 0;
    if (out->data) out->data[0] = 0;
    const int fd = path ? open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
    if (fd < 0) return false;
    struct stat st;
    const bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (u64)st.st_size <= max_bytes &&
                    handle_read_capped((void*)(intptr_t)fd, (u64)st.st_size, max_bytes, out);
    close(fd);
    if (!ok) {
        out->count = 0;
        if (out->data) out->data[0] = 0;
    }
    return ok;
}

#endif

void temp_path(char* out, u32 cap, const char* dir, const char* prefix) {
    static std::atomic<u32> counter;
    const u32 dl = (u32)strlen(dir);
    const bool sep = dl && is_sep(dir[dl - 1]);
    char rhex[17];
    if (!rand_hex(rhex, sizeof(rhex), 8)) {
        u64 mix = os_weak_random() ^ ((u64)(++counter) << 32);
        snprintf(rhex, sizeof(rhex), "%016llx", (unsigned long long)mix);
    }
    int k = snprintf(out, cap, "%s%s%s.%lu.%s.tmp", dir, sep ? "" : SB_SEP, prefix, process_id(), rhex);
    if ((k < 0 || (u32)k >= cap) && cap) out[0] = 0;
}

bool file_read(const char* path, Vec<char>* out) { return file_read_capped(path, 0xFFFFFFF0u, out); }

bool file_stat(const char* path, u64* mtime, u64* size) {
    bool dir = false;
    return disk_stat(path, mtime, size, &dir) && !dir;
}

}   // namespace sb
