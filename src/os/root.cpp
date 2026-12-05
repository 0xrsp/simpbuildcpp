// Paths and the worktree root: cwd_get, path_long, path_absolute, root_detect.
#include "os/os.h"
#include "os/internal.h"
#include "zc/str.h"
#include <windows.h>
#include <stdio.h>

namespace sb {

bool cwd_get(char* out, u32 cap) {
    if (cap) out[0] = 0;
    wchar_t w[WPATH_CAP];
    DWORD n = GetCurrentDirectoryW(WPATH_CAP, w);
    if (n == 0 || n >= WPATH_CAP || !utf8_from_wide(out, cap, w)) return false;
    path_normalize(out);
    return true;
}

static bool wstarts(const wchar_t* s, const wchar_t* prefix) { return wcsncmp(s, prefix, wcslen(prefix)) == 0; }

bool path_long(const char* in, char* out, u32 cap) {
    if (cap) out[0] = 0;
    wchar_t w[WPATH_CAP];
    if (!in || !in[0] || !wide_from_utf8(w, WPATH_CAP, in)) return false;
    // The full path goes 8 chars into buf so a "\\?\" / "\\?\UNC\" prefix can be put in front without copying.
    wchar_t buf[WPATH_CAP + 8];
    wchar_t* full = buf + 8;
    DWORD n = GetFullPathNameW(w, WPATH_CAP, full, nullptr);
    if (n == 0 || n >= WPATH_CAP) return false;
    const wchar_t* src = full;
    if (n >= MAX_PATH - 12 && !wstarts(full, L"\\\\?\\") && !wstarts(full, L"\\\\.\\")) {
        if (full[0] == L'\\' && full[1] == L'\\') {
            src = full - 6;                              // "\\srv\x" -> "\\?\UNC\srv\x"
            memcpy((wchar_t*)src, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t));
        } else {
            src = full - 4;
            memcpy((wchar_t*)src, L"\\\\?\\", 4 * sizeof(wchar_t));
        }
    }
    wchar_t lng[WPATH_CAP + 8];
    n = GetLongPathNameW(src, lng, WPATH_CAP + 8);
    if (n == 0 || n >= WPATH_CAP + 8) return false;
    const wchar_t* res = lng;
    if (wstarts(lng, L"\\\\?\\UNC\\")) {
        res = lng + 6;
        lng[6] = L'\\';                                  // "\\?\UNC\srv" -> "\\srv"
        lng[7] = L'\\';
    } else if (wstarts(lng, L"\\\\?\\")) {
        res = lng + 4;
    }
    if (!utf8_from_wide(out, cap, res)) return false;
    path_normalize(out);
    return true;
}

void path_absolute(const char* path, const char* base, char* out, u32 cap) {
    if (cap) out[0] = 0;
    if (!path || !cap) return;
    int k;
    if (path_is_absolute(path) || !base || !base[0] || (path[0] && path[1] == ':'))
        k = snprintf(out, cap, "%s", path);              // absolute, no base, or "C:x" (needs the disk: kept)
    else if (is_sep(path[0]) && base[0] && base[1] == ':')
        k = snprintf(out, cap, "%c:%s", base[0], path);  // "\x": root of base's drive
    else if (!path[0])
        k = snprintf(out, cap, "%s", base);
    else
        k = snprintf(out, cap, "%s\\%s", base, path);
    if (k < 0 || (u32)k >= cap) {
        out[0] = 0;
        return;
    }
    path_normalize(out);
}

static bool path_exists(const char* path) {
    wchar_t w[WPATH_CAP];
    return os_wide(path, w, WPATH_CAP) && GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
}

// Length of the part of a normalized absolute path that is never stripped: "C:\" (3) or "\\srv\share".
static u32 root_prefix_len(const char* p) {
    if (p[0] && p[1] == ':') return p[2] == '\\' ? 3 : 2;
    if (p[0] == '\\' && p[1] == '\\') {
        const char* s = strchr(p + 2, '\\');
        if (!s) return (u32)strlen(p);
        const char* e = strchr(s + 1, '\\');
        return e ? (u32)(e - p) : (u32)strlen(p);
    }
    return 0;
}

bool root_detect(const char* explicit_root, const char* cwd, char* out, u32 cap) {
    if (cap) out[0] = 0;
    if (explicit_root && explicit_root[0]) return path_long(explicit_root, out, cap);
    char env[PATH_CAP];
    if (env_get("SIMPBUILD_ROOT", env, sizeof(env)) && env[0]) return path_long(env, out, cap);
    char cur[PATH_CAP];
    if (!cwd || !cwd[0]) {
        if (!cwd_get(cur, sizeof(cur))) return false;
        cwd = cur;
    }
    char dir[PATH_CAP];
    if (!path_long(cwd, dir, sizeof(dir))) return false;
    u32 len = (u32)strlen(dir);
    const u32 min = root_prefix_len(dir);
    if (min == 0) return false;
    char probe[PATH_CAP + 8];
    for (;;) {
        const bool sep = len && dir[len - 1] == '\\';
        int k = snprintf(probe, sizeof(probe), "%.*s%s.git", (int)len, dir, sep ? "" : "\\");
        if (k > 0 && (u32)k < sizeof(probe) && path_exists(probe)) {
            if (len >= cap) return false;
            memcpy(out, dir, len);
            out[len] = 0;
            return true;
        }
        if (len <= min) return false;
        u32 i = len;
        while (i > 0 && dir[i - 1] != '\\') i--;
        if (i == 0) return false;
        len = i - 1;                                     // drop "\name"
        if (len < min) len = min;                        // "C:\x" -> "C:\" (keeps its separator)
    }
}

}   // namespace sb
