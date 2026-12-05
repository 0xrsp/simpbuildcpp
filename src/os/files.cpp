// Small file / environment helpers: temp_path, file_read, file_stat (+ the internal ones in internal.h).
#include "os/os.h"
#include "os/internal.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <windows.h>
#include <atomic>
#include <stdio.h>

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
    vec_append_str(out, s);
    free(s);
    return true;
}

bool handle_read_all(void* h, u64 size_hint, Vec<char>* out) {
    out->count = 0;
    if (size_hint > 0xFFFFFFF0ull) return false;
    if (!vec_reserve(out, (u32)size_hint + 2)) return false;      // +1 NUL, +1 so the EOF read needs no growth
    for (;;) {
        if (out->cap - out->count < 2 && !vec_reserve(out, out->cap + (out->cap >> 1) + 64 * 1024)) return false;
        DWORD want = out->cap - out->count - 1, got = 0;
        if (!ReadFile((HANDLE)h, out->data + out->count, want, &got, nullptr)) return false;
        if (got == 0) break;
        out->count += got;
        if (out->count > 0xFFFFFFF0u) return false;
    }
    out->data[out->count] = 0;
    return true;
}

void temp_path(char* out, u32 cap, const char* dir, const char* prefix) {
    static std::atomic<u32> counter;
    const u32 dl = (u32)strlen(dir);
    const bool sep = dl && is_sep(dir[dl - 1]);
    int k = snprintf(out, cap, "%s%s%s.%lu.%llu.%u.tmp", dir, sep ? "" : "\\", prefix, GetCurrentProcessId(),
                     (unsigned long long)GetTickCount64(), ++counter);
    if ((k < 0 || (u32)k >= cap) && cap) out[0] = 0;
}

bool file_read(const char* path, Vec<char>* out) {
    out->count = 0;
    if (out->data) out->data[0] = 0;
    wchar_t w[WPATH_CAP];
    if (!os_wide(path, w, WPATH_CAP)) return false;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    bool ok = GetFileSizeEx(h, &sz) && handle_read_all(h, (u64)sz.QuadPart, out);
    CloseHandle(h);
    if (!ok) {
        out->count = 0;
        if (out->data) out->data[0] = 0;
    }
    return ok;
}

bool file_stat(const char* path, u64* mtime, u64* size) {
    bool dir = false;
    return os_stat(path, mtime, size, &dir) && !dir;
}

}   // namespace sb
