// Store: opening the cache dir, shared file helpers (temp + rename, shared reads, walking), clear, sizes.
#include "cache/store_impl.h"
#include "zc/fileio.h"
#include "zc/rand.h"
#include "zc/str.h"
#include <winioctl.h>
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

namespace sb {

namespace {
constexpr char CACHE_SENTINEL_NAME[] = ".simpbuild-cache";
constexpr char CACHE_SENTINEL_MAGIC[] = "simpbuild-cache 1\n";
constexpr u32 DELETE_MAX_DEPTH = 16;
}   // namespace

// ---- helpers -------------------------------------------------------------------------------------------------

bool to_wide(const char* p8, wchar_t* w) { return path_wide_long(p8, w, WCAP); }

void set_err(char* err, u32 cap, const char* what, u32 code) {
    if (err && cap) fs_error(err, cap, what, code);
}

static bool transient(DWORD e) {
    return e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ||
           e == ERROR_DELETE_PENDING;
}

static void backoff(u32 i) { Sleep(i < 4 ? 1 : i < 8 ? 5 : 50); }

bool full_path_w(const wchar_t* w, wchar_t* out) {
    wchar_t full[WCAP];
    DWORD n = GetFullPathNameW(w, WCAP, full, nullptr);
    if (!n || n >= WCAP) return false;
    if (full[0] == L'\\' && full[1] == L'\\' && (full[2] == L'?' || full[2] == L'.') && full[3] == L'\\')
        return wcscpy_s(out, WCAP, full) == 0;
    if (full[0] && full[1] == L':') return _snwprintf_s(out, WCAP, _TRUNCATE, L"\\\\?\\%s", full) > 0;
    if (full[0] == L'\\' && full[1] == L'\\') return _snwprintf_s(out, WCAP, _TRUNCATE, L"\\\\?\\UNC\\%s", full + 2) > 0;
    return false;
}

bool rename_handle(HANDLE h, const wchar_t* to_full, bool posix) {
    size_t n = wcslen(to_full);
    size_t size = sizeof(FILE_RENAME_INFO) + n * sizeof(wchar_t);
    FILE_RENAME_INFO* ri = (FILE_RENAME_INFO*)calloc(1, size);
    if (!ri) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    if (posix) ri->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    else ri->ReplaceIfExists = TRUE;
    ri->FileNameLength = (DWORD)(n * sizeof(wchar_t));
    memcpy(ri->FileName, to_full, n * sizeof(wchar_t));
    BOOL ok = SetFileInformationByHandle(h, posix ? FileRenameInfoEx : FileRenameInfo, ri, (DWORD)size);
    DWORD e = GetLastError();
    free(ri);
    SetLastError(e);
    return ok != 0;
}

static volatile LONG g_no_posix_rename;     // the file system refused POSIX renames once: MoveFileExW from then on

// POSIX rename (Windows 10 1809+, NTFS): replaces a target other processes have open (with FILE_SHARE_DELETE);
// they keep reading the old file. A plain MoveFileExW fails with ERROR_ACCESS_DENIED until every reader closes it.
static bool rename_posix(const wchar_t* from, const wchar_t* to_full, DWORD* e) {
    HANDLE h = CreateFileW(from, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        *e = GetLastError();
        return false;
    }
    bool ok = rename_handle(h, to_full, true);
    *e = ok ? 0 : GetLastError();
    CloseHandle(h);
    return ok;
}

bool move_replace(const wchar_t* from, const wchar_t* to, u32* code) {
    wchar_t to_full[WCAP];
    bool have_full = full_path_w(to, to_full);
    for (u32 i = 0;; i++) {
        DWORD e = 0;
        bool posix = have_full && !g_no_posix_rename;
        if (posix) {
            if (rename_posix(from, to_full, &e)) return true;
            if (e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_FUNCTION) {
                InterlockedExchange(&g_no_posix_rename, 1);
                posix = false;
            }
        }
        if (!posix) {
            if (MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING)) return true;
            e = GetLastError();
        }
        if (!transient(e) || i >= 16) {
            if (code) *code = e;
            return false;
        }
        backoff(i);
    }
}

HANDLE create_temp(const char* target8, wchar_t* wtmp, u32* code) {
    static std::atomic<u32> counter;
    char tmp8[PATH_CAP];
    bool made_dir = false;
    for (u32 attempt = 0; attempt < 6; attempt++) {
        char hex[17];
        if (!rand_hex(hex, sizeof(hex), 8)) {
            LARGE_INTEGER qpc = {};
            QueryPerformanceCounter(&qpc);
            u64 mix = GetTickCount64() ^ (u64)qpc.QuadPart ^ ((u64)GetCurrentProcessId() << 16) ^
                      ((u64)(++counter) << 32) ^ attempt;
            snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)mix);
        }
        int n = snprintf(tmp8, sizeof(tmp8), "%s.%s.tmp", target8, hex);
        if (n < 0 || n >= (int)sizeof(tmp8) || !to_wide(tmp8, wtmp)) {
            *code = ERROR_FILENAME_EXCED_RANGE;
            return INVALID_HANDLE_VALUE;
        }
        HANDLE h = CreateFileW(wtmp, GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, FILE_SHARE_DELETE, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        DWORD e = GetLastError();
        if (e == ERROR_PATH_NOT_FOUND && !made_dir) {
            made_dir = true;
            char dir[PATH_CAP];
            path_dir_of(dir, sizeof(dir), target8);
            if (dir[0] && dir_create_all(dir)) continue;
        }
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) continue;
        *code = e;
        return INVALID_HANDLE_VALUE;
    }
    *code = ERROR_FILE_EXISTS;
    return INVALID_HANDLE_VALUE;
}

bool delete_file_w(const wchar_t* w) {
    if (DeleteFileW(w)) return true;
    DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
    if (e == ERROR_ACCESS_DENIED) {
        DWORD a = GetFileAttributesW(w);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY) && !(a & FILE_ATTRIBUTE_DIRECTORY)) {
            SetFileAttributesW(w, FILE_ATTRIBUTE_NORMAL);
            return DeleteFileW(w) != 0;
        }
    }
    return false;
}

bool close_and_move_temp(HANDLE h, const wchar_t* wtmp, const wchar_t* wto, u32* code) {
    if (!g_no_posix_rename) {
        wchar_t to_full[WCAP];
        if (full_path_w(wto, to_full)) {
            if (rename_handle(h, to_full, true)) {
                if (!CloseHandle(h)) {
                    if (code) *code = GetLastError();
                    return false;
                }
                return true;
            }
            DWORD e = GetLastError();
            if (e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_FUNCTION) {
                InterlockedExchange(&g_no_posix_rename, 1);
            }
        }
    }
    if (!CloseHandle(h)) {
        if (code) *code = GetLastError();
        return false;
    }
    return move_replace(wtmp, wto, code);
}

bool write_file_atomic(const char* target8, const void* data, u32 len, char* err, u32 cap) {
    wchar_t wtmp[WCAP], wto[WCAP];
    u32 code = 0;
    if (!to_wide(target8, wto)) {
        set_err(err, cap, target8, ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    HANDLE h = create_temp(target8, wtmp, &code);
    if (h == INVALID_HANDLE_VALUE) {
        set_err(err, cap, target8, code);
        return false;
    }
    bool ok = file_write_all(h, data, len);
    if (!ok) {
        code = GetLastError();
        CloseHandle(h);
    } else {
        ok = close_and_move_temp(h, wtmp, wto, &code);
    }
    if (!ok) {
        DeleteFileW(wtmp);
        set_err(err, cap, target8, code);
    }
    return ok;
}

HANDLE open_shared(const wchar_t* w, DWORD access, u32* code) {
    for (u32 i = 0;; i++) {
        HANDLE h = CreateFileW(w, access | FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            FILE_ATTRIBUTE_TAG_INFO info = {};
            if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof(info)) ||
                (info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
                CloseHandle(h);
                if (code) *code = ERROR_ACCESS_DENIED;
                return INVALID_HANDLE_VALUE;
            }
            return h;
        }
        DWORD e = GetLastError();
        // ERROR_ACCESS_DENIED is also a real permission problem: only a few quick retries.
        if (!transient(e) || i >= 8) {
            if (code) *code = e;
            return INVALID_HANDLE_VALUE;
        }
        backoff(i);
    }
}

char* read_file_shared(const char* p8, u64 max, u32* len) {
    *len = 0;
    wchar_t w[WCAP];
    if (!to_wide(p8, w)) return nullptr;
    HANDLE h = open_shared(w, GENERIC_READ, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER size = {};
    char* buf = nullptr;
    if (max > 0xFFFFFFF0u) max = 0xFFFFFFF0u;
    if (GetFileSizeEx(h, &size) && size.QuadPart >= 0 && (u64)size.QuadPart <= max) {
        u32 n = (u32)size.QuadPart, got = 0;
        buf = (char*)malloc((size_t)n + 1);
        while (buf && got < n) {
            DWORD r = 0;
            if (!ReadFile(h, buf + got, n - got, &r, nullptr)) {
                free(buf);
                buf = nullptr;
                break;
            }
            if (!r) break;
            got += r;
        }
        if (buf) {
            buf[got] = 0;
            *len = got;
        }
    }
    CloseHandle(h);
    return buf;
}

bool name_ends_with(const wchar_t* name, const wchar_t* suffix) {
    size_t n = wcslen(name), k = wcslen(suffix);
    return n >= k && _wcsicmp(name + n - k, suffix) == 0;
}

static bool is_dots(const wchar_t* n) { return n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0)); }

static bool dir_has_cache_sentinel(const char* dir8) {
    if (!dir8 || !dir8[0]) return false;
    u32 dl = (u32)strlen(dir8);
    bool sep = dl && is_sep(dir8[dl - 1]);
    char p[PATH_CAP];
    int n = snprintf(p, sizeof(p), "%s%s%s", dir8, sep ? "" : "\\", CACHE_SENTINEL_NAME);
    if (n <= 0 || n >= (int)sizeof(p)) return false;
    u32 len = 0;
    char* data = read_file_shared(p, 64, &len);
    const u32 want = (u32)(sizeof(CACHE_SENTINEL_MAGIC) - 1);
    bool ok = data && len == want && memcmp(data, CACHE_SENTINEL_MAGIC, want) == 0;
    free(data);
    return ok;
}

static bool dir_is_empty_or_cache_only(const char* dir8) {
    wchar_t buf[WCAP];
    if (!to_wide(dir8, buf)) return false;
    DWORD a = GetFileAttributesW(buf);
    if (a == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
    }
    if (!(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    u32 len = (u32)wcslen(buf);
    if (len + 3 >= WCAP) return false;
    wcscpy_s(buf + len, WCAP - len, L"\\*");
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(buf, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND;
    }
    bool ok = true;
    do {
        if (is_dots(fd.cFileName)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            ok = false;
            break;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (_wcsicmp(fd.cFileName, L"m") != 0 && _wcsicmp(fd.cFileName, L"r") != 0 &&
                _wcsicmp(fd.cFileName, L"tc") != 0 && _wcsicmp(fd.cFileName, L"log") != 0) {
                ok = false;
                break;
            }
        } else {
            // Allow a valid sentinel written concurrently or its in-flight atomic temp file.
            bool is_sentinel = _wcsicmp(fd.cFileName, L".simpbuild-cache") == 0 && dir_has_cache_sentinel(dir8);
            bool is_sentinel_tmp = _wcsnicmp(fd.cFileName, L".simpbuild-cache.", 17) == 0 &&
                                   name_ends_with(fd.cFileName, L".tmp");
            if (!is_sentinel && !is_sentinel_tmp) {
                ok = false;
                break;
            }
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return ok;
}

// Lists `dir` (len chars in buf) calling fn for files; recurses one level when `sub` is null.
static void walk_dir(wchar_t* buf, u32 len, const wchar_t* sub, WalkFn fn, void* user) {
    if (len + 3 >= WCAP) return;
    wcscpy_s(buf + len, WCAP - len, L"\\*");
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(buf, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    buf[len] = 0;
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (is_dots(fd.cFileName)) continue;
        u32 n = (u32)wcslen(fd.cFileName);
        if (len + 1 + n + 1 >= WCAP) continue;
        buf[len] = L'\\';
        wcscpy_s(buf + len + 1, WCAP - len - 1, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!sub && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                wchar_t name[MAX_PATH];
                wcscpy_s(name, fd.cFileName);
                walk_dir(buf, len + 1 + n, name, fn, user);
            }
        } else if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            fn(user, sub ? sub : L"", buf, &fd);
        }
        buf[len] = 0;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

void walk_two_levels(const char* base8, WalkFn fn, void* user) {
    char parent[PATH_CAP];
    path_dir_of(parent, sizeof(parent), base8);
    if (!parent[0]) return;
    wchar_t wp[WCAP], buf[WCAP];
    if (!to_wide(parent, wp) || !to_wide(base8, buf)) return;
    DWORD pa = GetFileAttributesW(wp);
    if (pa == INVALID_FILE_ATTRIBUTES || !(pa & FILE_ATTRIBUTE_DIRECTORY) || (pa & FILE_ATTRIBUTE_REPARSE_POINT))
        return;
    if (!dir_has_cache_sentinel(parent)) return;
    DWORD a = GetFileAttributesW(buf);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT))
        return;
    walk_dir(buf, (u32)wcslen(buf), nullptr, fn, user);
}

// ---- open ------------------------------------------------------------------------------------------------------

static bool env8(const wchar_t* name, char* out, u32 cap) {
    wchar_t w[WCAP];
    DWORD n = GetEnvironmentVariableW(name, w, WCAP);
    if (n == 0 || n >= WCAP) return false;
    return utf8_from_wide(out, cap, w) > 0;
}

bool store_open(Store* s, const char* dir, char* err, u32 cap) {
    if (err && cap) err[0] = 0;
    memset(s, 0, sizeof(*s));
    char raw[PATH_CAP];
    if (dir && *dir) {
        if (str_copy(raw, sizeof(raw), dir) != strlen(dir)) {
            snprintf(err, cap, "cache dir path too long");
            return false;
        }
    } else if (!env8(L"SIMPBUILD_DIR", raw, sizeof(raw)) || !raw[0]) {
        char base[PATH_CAP];
        bool have = env8(L"LOCALAPPDATA", base, sizeof(base));
        if (!have) {
            char home[PATH_CAP];
            if (env8(L"USERPROFILE", home, sizeof(home))) {
                int k = snprintf(base, sizeof(base), "%s\\AppData\\Local", home);
                have = k > 0 && k < (int)sizeof(base);
            }
        }
        int rk = have ? snprintf(raw, sizeof(raw), "%s\\simpbuild", base) : -1;
        if (!have || rk <= 0 || rk >= (int)sizeof(raw)) {
            snprintf(err, cap, "no cache dir: set SIMPBUILD_DIR");
            return false;
        }
    }
    if (path_is_network(raw) || path_is_device(raw)) {
        snprintf(err, cap, "cache dir must be a local path");
        return false;
    }
    // Absolute (GetFullPathNameW does string work only), then normalized.
    wchar_t w[WCAP], full[WCAP];
    if (!wide_from_utf8(w, WCAP, raw)) {
        snprintf(err, cap, "invalid cache dir path");
        return false;
    }
    DWORD n = GetFullPathNameW(w, WCAP, full, nullptr);
    if (n == 0 || n >= WCAP || !utf8_from_wide(s->dir, sizeof(s->dir), full)) {
        snprintf(err, cap, "cache dir path too long");
        return false;
    }
    path_normalize(s->dir);
    u32 len = (u32)strlen(s->dir);
    while (len > 3 && is_sep(s->dir[len - 1])) s->dir[--len] = 0;
    if (len <= 3) {
        snprintf(err, cap, "cache dir cannot be a drive root");
        s->dir[0] = 0;
        return false;
    }
    if (path_is_network(s->dir) || path_is_device(s->dir)) {
        snprintf(err, cap, "cache dir must be a local path");
        s->dir[0] = 0;
        return false;
    }
    if (len > STORE_DIR_MAX) {
        snprintf(err, cap, "cache dir path too long");
        s->dir[0] = 0;
        return false;
    }
    wchar_t wroot[WCAP];
    if (!to_wide(s->dir, wroot)) {
        snprintf(err, cap, "invalid cache dir path");
        s->dir[0] = 0;
        return false;
    }
    DWORD ra = GetFileAttributesW(wroot);
    if (ra != INVALID_FILE_ATTRIBUTES && (!(ra & FILE_ATTRIBUTE_DIRECTORY) || (ra & FILE_ATTRIBUTE_REPARSE_POINT))) {
        snprintf(err, cap, "%s: invalid cache directory", s->dir);
        s->dir[0] = 0;
        return false;
    }
    bool has_sentinel = (ra != INVALID_FILE_ATTRIBUTES) && dir_has_cache_sentinel(s->dir);
    if (!has_sentinel && !dir_is_empty_or_cache_only(s->dir)) {
        snprintf(err, cap, "%s: not a simpbuild cache directory", s->dir);
        s->dir[0] = 0;
        return false;
    }
    static const char* subs[] = { "", "m", "r", "tc", "log" };
    for (const char* sub : subs) {
        char p[PATH_CAP];
        wchar_t wp[WCAP];
        store_path(s, p, sizeof(p), sub);
        if (!p[0] || !to_wide(p, wp)) {
            snprintf(err, cap, "cache dir path too long");
            s->dir[0] = 0;
            return false;
        }
        DWORD a = GetFileAttributesW(wp);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
            snprintf(err, cap, "%s: reparse point refused", p);
            s->dir[0] = 0;
            return false;
        }
        if (!dir_create_all(p)) {
            snprintf(err, cap, "%s: can't create the folder", p);
            s->dir[0] = 0;
            return false;
        }
        a = GetFileAttributesW(wp);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
            snprintf(err, cap, "%s: invalid cache folder", p);
            s->dir[0] = 0;
            return false;
        }
    }
    if (!has_sentinel) {
        char sp[PATH_CAP];
        store_path(s, sp, sizeof(sp), CACHE_SENTINEL_NAME);
        if (!sp[0] || !write_file_atomic(sp, CACHE_SENTINEL_MAGIC, (u32)(sizeof(CACHE_SENTINEL_MAGIC) - 1), err, cap)) {
            s->dir[0] = 0;
            return false;
        }
    }
    char cl[64];
    if (!env8(L"SIMPBUILD_CLONE", cl, sizeof(cl)) || strcmp(cl, "0") != 0) {
        char sp[PATH_CAP];
        wchar_t wsentinel[WCAP];
        store_path(s, sp, sizeof(sp), CACHE_SENTINEL_NAME);
        if (sp[0] && to_wide(sp, wsentinel)) {
            HANDLE h = open_shared(wsentinel, FILE_READ_ATTRIBUTES, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                FSCTL_GET_INTEGRITY_INFORMATION_BUFFER integ = {};
                DWORD ret = 0;
                if (DeviceIoControl(h, FSCTL_GET_INTEGRITY_INFORMATION, nullptr, 0, &integ, sizeof(integ), &ret,
                                    nullptr)) {
                    u32 c = (u32)integ.ClusterSizeInBytes;
                    if (c >= 512 && (c & (c - 1)) == 0) s->clone_cluster = c;
                }
                CloseHandle(h);
            }
        }
    }
    s->max_bytes = 20 * GiB;
    char ms[64];
    u64 v = 0;
    if (env8(L"SIMPBUILD_MAX_SIZE", ms, sizeof(ms)) && parse_size(ms, &v) && v > 0) s->max_bytes = v;
    return true;
}

void store_path(const Store* s, char* out, u32 cap, const char* sub) {
    if (!cap) return;
    u32 dl = (u32)strlen(s->dir);
    bool sep = dl && is_sep(s->dir[dl - 1]);
    int n = (sub && *sub) ? snprintf(out, cap, "%s%s%s", s->dir, sep ? "" : "\\", sub) : snprintf(out, cap, "%s", s->dir);
    if (n < 0 || n >= (int)cap) out[0] = 0;
}

// ---- clear -----------------------------------------------------------------------------------------------------

// Deletes everything inside buf (a folder path of len chars); removes the folder itself when remove_self.
static bool delete_tree(wchar_t* buf, u32 len, bool remove_self, u32 depth) {
    if (depth > DELETE_MAX_DEPTH) return false;
    DWORD a = GetFileAttributesW(buf);
    if (a == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
    }
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) || !(a & FILE_ATTRIBUTE_DIRECTORY)) return false;
    bool ok = true;
    if (len + 3 >= WCAP) return false;
    wcscpy_s(buf + len, WCAP - len, L"\\*");
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(buf, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    buf[len] = 0;
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (is_dots(fd.cFileName)) continue;
            u32 n = (u32)wcslen(fd.cFileName);
            if (len + 1 + n + 1 >= WCAP) {
                ok = false;
                continue;
            }
            buf[len] = L'\\';
            wcscpy_s(buf + len + 1, WCAP - len - 1, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                    if (!RemoveDirectoryW(buf)) ok = false;     // the link only, never its target
                } else if (!delete_tree(buf, len + 1 + n, true, depth + 1)) {
                    ok = false;
                }
            } else if (!delete_file_w(buf)) {
                ok = false;
            }
            buf[len] = 0;
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    } else {
        DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) ok = false;
    }
    if (remove_self && !RemoveDirectoryW(buf)) ok = false;
    return ok;
}

bool store_clear(Store* s, char* err, u32 cap) {
    if (err && cap) err[0] = 0;
    if (!s || strlen(s->dir) <= 3 || path_is_network(s->dir) || path_is_device(s->dir)) {
        snprintf(err, cap, "invalid cache directory");
        return false;
    }
    wchar_t wroot[WCAP];
    if (!to_wide(s->dir, wroot)) {
        snprintf(err, cap, "invalid cache directory");
        return false;
    }
    DWORD ra = GetFileAttributesW(wroot);
    if (ra == INVALID_FILE_ATTRIBUTES || !(ra & FILE_ATTRIBUTE_DIRECTORY) || (ra & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !dir_has_cache_sentinel(s->dir)) {
        snprintf(err, cap, "%s: not a simpbuild cache directory", s->dir);
        return false;
    }
    bool ok = true;
    static const char* subs[] = { "m", "r", "tc" };
    for (const char* sub : subs) {
        char p[PATH_CAP];
        wchar_t w[WCAP];
        store_path(s, p, sizeof(p), sub);
        if (!p[0] || !to_wide(p, w)) {
            ok = false;
            continue;
        }
        DWORD a = GetFileAttributesW(w);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
            ok = false;
            if (err && cap && !err[0]) snprintf(err, cap, "%s: reparse point refused", p);
            continue;
        }
        if (!delete_tree(w, (u32)wcslen(w), false, 0)) {
            ok = false;
            if (err && cap && !err[0]) snprintf(err, cap, "%s: some files couldn't be deleted (in use?)", p);
        }
        dir_create_all(p);
    }
    if (!ok && err && cap && !err[0]) snprintf(err, cap, "cache dir path too long");
    return ok;
}

// ---- sizes -----------------------------------------------------------------------------------------------------

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

bool parse_size(const char* s, u64* out) {
    if (!s) return false;
    while (*s == ' ' || *s == '\t') s++;
    u64 whole = 0, frac = 0, den = 1;
    bool digits = false;
    while (*s >= '0' && *s <= '9') {
        u32 d = (u32)(*s - '0');
        if (whole > (~0ull - d) / 10) return false;
        whole = whole * 10 + d;
        digits = true;
        s++;
    }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            if (den < 1000000000000ull) {
                frac = frac * 10 + (u64)(*s - '0');
                den *= 10;
            }
            digits = true;
            s++;
        }
    }
    if (!digits) return false;
    while (*s == ' ' || *s == '\t') s++;
    u64 mul = 1;
    switch (lower(*s)) {
    case 'k': mul = KiB; break;
    case 'm': mul = MiB; break;
    case 'g': mul = GiB; break;
    case 't': mul = 1024 * GiB; break;
    default: break;
    }
    if (mul > 1) {
        s++;
        if (lower(*s) == 'i') {
            s++;
            if (lower(*s) != 'b') return false;
            s++;
        } else if (lower(*s) == 'b') {
            s++;
        }
    } else if (lower(*s) == 'b') {
        s++;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (*s) return false;
    if (whole > ~0ull / mul) return false;
    u64 v = whole * mul;
    u64 f = (u64)((double)frac * (double)mul / (double)den);
    if (v > ~0ull - f) return false;
    *out = v + f;
    return true;
}

void format_size(u64 bytes, char* out, u32 cap) {
    if (!cap) return;
    if (bytes < 1024) {
        snprintf(out, cap, "%llu B", (unsigned long long)bytes);
        return;
    }
    static const char* units[] = { "B", "KB", "MB", "GB", "TB", "PB", "EB" };
    double v = (double)bytes;
    u32 u = 0;
    while (v >= 1024.0 && u < 6) {
        v /= 1024.0;
        u++;
    }
    char num[32];
    if (v < 9.95) {
        snprintf(num, sizeof(num), "%.1f", v);
        size_t n = strlen(num);
        if (n >= 2 && num[n - 2] == '.' && num[n - 1] == '0') num[n - 2] = 0;
    } else {
        snprintf(num, sizeof(num), "%.0f", v);
    }
    snprintf(out, cap, "%s %s", num, units[u]);
}

}   // namespace sb
