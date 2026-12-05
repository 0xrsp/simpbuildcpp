// Small file / environment helpers: temp_path, file_read, file_stat, owner SD (+ the internal ones in internal.h).
#include "os/os.h"
#include "os/internal.h"
#include "zc/fileio.h"
#include "zc/rand.h"
#include "zc/str.h"
#include <windows.h>
#include <sddl.h>
#include <atomic>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

bool os_wide(const char* path, wchar_t* out, u32 cap) { return path && path[0] && path_wide_long(path, out, cap); }

bool os_stat(const char* path, u64* mtime, u64* size, bool* is_dir) {
    wchar_t w[WPATH_CAP];
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!os_wide(path, w, WPATH_CAP) || !GetFileAttributesExW(w, GetFileExInfoStandard, &a)) return false;
    if (mtime) *mtime = (u64)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
    if (size) *size = (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    if (is_dir) *is_dir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return true;
}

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
        DWORD want = out->cap - out->count - 1;
        if (want > rem) want = rem;
        DWORD got = 0;
        if (!ReadFile((HANDLE)h, out->data + out->count, want, &got, nullptr)) return false;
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

void temp_path(char* out, u32 cap, const char* dir, const char* prefix) {
    static std::atomic<u32> counter;
    const u32 dl = (u32)strlen(dir);
    const bool sep = dl && is_sep(dir[dl - 1]);
    char rhex[17];
    if (!rand_hex(rhex, sizeof(rhex), 8)) {
        LARGE_INTEGER qpc = {};
        QueryPerformanceCounter(&qpc);
        u64 mix = GetTickCount64() ^ (u64)qpc.QuadPart ^ ((u64)(++counter) << 32);
        snprintf(rhex, sizeof(rhex), "%016llx", (unsigned long long)mix);
    }
    int k = snprintf(out, cap, "%s%s%s.%lu.%s.tmp", dir, sep ? "" : "\\", prefix, GetCurrentProcessId(), rhex);
    if ((k < 0 || (u32)k >= cap) && cap) out[0] = 0;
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

bool file_read(const char* path, Vec<char>* out) { return file_read_capped(path, 0xFFFFFFF0u, out); }

bool file_stat(const char* path, u64* mtime, u64* size) {
    bool dir = false;
    return os_stat(path, mtime, size, &dir) && !dir;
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

}   // namespace sb
