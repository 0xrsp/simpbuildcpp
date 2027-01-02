// disk.h. The Windows half came from src/cache and src/build unchanged in behaviour: retries, share modes, POSIX
// renames with a fallback.
#include "os/disk.h"
#include "os/internal.h"
#include "zc/posix.h"
#include "zc/fileio.h"
#include "zc/rand.h"
#include "zc/str.h"
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#ifndef __APPLE__
#include <sys/vfs.h>
#endif
#include <unistd.h>
#endif

namespace sb {

static constexpr u32 DELETE_MAX_DEPTH = 16;

// "<target>.<16 hex>.tmp"; attempt makes the fallback name (no random numbers) differ.
static bool temp_name(char* tmp8, const char* target, u32 attempt) {
    char hex[17];
    if (!rand_hex(hex, sizeof(hex), 8)) {
        static std::atomic<u32> counter;
        const u64 mix = os_weak_random() ^ ((u64)(++counter) << 32) ^ attempt;
        snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)mix);
    }
    const int n = snprintf(tmp8, PATH_CAP, "%s.%s.tmp", target, hex);
    return n > 0 && n < (int)PATH_CAP;
}

#ifdef _WIN32

static constexpr u32 WCAP = 2048;       // UTF-16 path buffers

static_assert(DISK_TOO_LONG == ERROR_FILENAME_EXCED_RANGE && DISK_TOO_LARGE == ERROR_FILE_TOO_LARGE &&
              DISK_NO_MEMORY == ERROR_NOT_ENOUGH_MEMORY && DISK_FAILED == ERROR_INVALID_FUNCTION &&
              DISK_REFUSED == ERROR_REPARSE_TAG_INVALID, "");

bool disk_missing(u32 code) { return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND; }
bool disk_gone(u32 code) { return disk_missing(code) || code == ERROR_DELETE_PENDING; }
bool disk_denied(u32 code) { return code == ERROR_ACCESS_DENIED; }
bool disk_busy(u32 code) { return code == ERROR_SHARING_VIOLATION; }
u32 disk_error() { return GetLastError(); }

// UTF-8 path -> UTF-16 ("\\?\" form when long; relative paths allowed). False when it doesn't fit / isn't UTF-8.
static bool to_wide(const char* p8, wchar_t* w) { return p8 && path_wide_long(p8, w, WCAP); }

static u64 ft64(const FILETIME& f) { return (u64)f.dwHighDateTime << 32 | f.dwLowDateTime; }

DiskKind disk_kind(const char* path) {
    wchar_t w[WCAP];
    if (!to_wide(path, w)) return DK_ERROR;
    const DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) return disk_missing(GetLastError()) ? DK_MISSING : DK_ERROR;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) return DK_LINK;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? DK_DIR : DK_FILE;
}

bool disk_stat(const char* path, u64* mtime, u64* size, bool* is_dir) {
    wchar_t w[WCAP];
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!to_wide(path, w) || !GetFileAttributesExW(w, GetFileExInfoStandard, &a)) return false;
    if (mtime) *mtime = ft64(a.ftLastWriteTime);
    if (size) *size = (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    if (is_dir) *is_dir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return true;
}

static bool is_dots(const wchar_t* n) { return n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0)); }

DiskListResult disk_list(const char* dir, u32 flags, DiskListFn fn, void* user) {
    char pat[PATH_CAP + 2];
    const u32 dl = dir ? (u32)strlen(dir) : 0;
    if (!dl || dl >= PATH_CAP) return DL_ERROR;
    if (snprintf(pat, sizeof(pat), "%s%s*", dir, is_sep(dir[dl - 1]) ? "" : "\\") >= (int)sizeof(pat)) return DL_ERROR;
    wchar_t w[WCAP];
    if (!to_wide(pat, w)) return DL_ERROR;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND ? DL_OK : e == ERROR_PATH_NOT_FOUND ? DL_MISSING : DL_ERROR;
    }
    DiskListResult r = DL_OK;
    do {
        if (is_dots(fd.cFileName)) continue;
        char name[PATH_CAP];
        if (!utf8_from_wide(name, sizeof(name), fd.cFileName)) {
            if (!(flags & DL_BAD_NAMES)) continue;
            name[0] = 0;
        }
        const DWORD a = fd.dwFileAttributes;
        const DiskEntry e = {name, (a & FILE_ATTRIBUTE_DIRECTORY) != 0, (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0,
                             ft64(fd.ftLastWriteTime), (u64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow};
        if (!fn(user, &e)) {
            r = DL_STOPPED;
            break;
        }
    } while (FindNextFileW(h, &fd));
    if (r == DL_OK && GetLastError() != ERROR_NO_MORE_FILES) r = DL_ERROR;
    FindClose(h);
    return r;
}

bool disk_delete(const char* path, u32* code) {
    if (code) *code = DISK_TOO_LONG;
    wchar_t w[WCAP];
    if (!to_wide(path, w)) return false;
    if (DeleteFileW(w)) return true;
    if (code) *code = GetLastError();
    return false;
}

static bool delete_file_w(const wchar_t* w) {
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

bool disk_delete_hard(const char* path) {
    wchar_t w[WCAP];
    return to_wide(path, w) && delete_file_w(w);
}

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

bool disk_delete_tree(const char* dir, bool remove_self) {
    wchar_t w[WCAP];
    return to_wide(dir, w) && delete_tree(w, (u32)wcslen(w), remove_self, 0);
}

bool disk_create_private_dir(const char* path) { return dir_create_all(path) && disk_kind(path) == DK_DIR; }

// ---- open files ----------------------------------------------------------------------------------------------------

static bool transient(DWORD e) {
    return e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ||
           e == ERROR_DELETE_PENDING;
}

static void backoff(u32 i) { Sleep(i < 4 ? 1 : i < 8 ? 5 : 50); }

static bool is_plain_file(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO info = {};
    return GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof(info)) &&
           (info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0;
}

void* disk_open_shared(const char* path, u32 access, u32* code) {
    wchar_t w[WCAP];
    if (!to_wide(path, w)) {
        if (code) *code = DISK_TOO_LONG;
        return DISK_NONE;
    }
    const DWORD want = ((access & DISK_READ) ? GENERIC_READ : 0) | ((access & DISK_TOUCH) ? FILE_WRITE_ATTRIBUTES : 0);
    for (u32 i = 0;; i++) {
        HANDLE h = CreateFileW(w, want | FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            if (!is_plain_file(h)) {
                CloseHandle(h);
                if (code) *code = ERROR_ACCESS_DENIED;
                return DISK_NONE;
            }
            return h;
        }
        DWORD e = GetLastError();
        // ERROR_ACCESS_DENIED is also a real permission problem: only a few quick retries.
        if (!transient(e) || i >= 8) {
            if (code) *code = e;
            return DISK_NONE;
        }
        backoff(i);
    }
}

bool disk_close(void* h) { return CloseHandle((HANDLE)h) != 0; }

bool disk_size(void* h, u64* size) {
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx((HANDLE)h, &sz) || sz.QuadPart < 0) return false;
    *size = (u64)sz.QuadPart;
    return true;
}

bool disk_read(void* h, void* buf, u32 n, u32* got) {
    DWORD r = 0;
    *got = 0;
    if (!ReadFile((HANDLE)h, buf, n, &r, nullptr)) return false;
    *got = r;
    return true;
}

bool disk_rewind(void* h) {
    LARGE_INTEGER zero = {};
    return SetFilePointerEx((HANDLE)h, zero, nullptr, FILE_BEGIN) != 0;
}

bool disk_truncate(void* h) { return disk_rewind(h) && SetEndOfFile((HANDLE)h); }

bool disk_seek_end(void* h) {
    LARGE_INTEGER zero = {};
    return SetFilePointerEx((HANDLE)h, zero, nullptr, FILE_END) != 0;
}

bool disk_touch(void* h, u64 filetime) {
    const FILETIME ft = { (DWORD)filetime, (DWORD)(filetime >> 32) };
    return SetFileTime((HANDLE)h, nullptr, nullptr, &ft) != 0;
}

// ---- replacing a file ----------------------------------------------------------------------------------------------

// Absolute "\\?\" form of a UTF-16 path (FILE_RENAME_INFO takes no relative names). out holds WCAP units.
static bool full_path_w(const wchar_t* w, wchar_t* out) {
    wchar_t full[WCAP];
    DWORD n = GetFullPathNameW(w, WCAP, full, nullptr);
    if (!n || n >= WCAP) return false;
    if (full[0] == L'\\' && full[1] == L'\\' && (full[2] == L'?' || full[2] == L'.') && full[3] == L'\\')
        return wcscpy_s(out, WCAP, full) == 0;
    if (full[0] && full[1] == L':') return _snwprintf_s(out, WCAP, _TRUNCATE, L"\\\\?\\%s", full) > 0;
    if (full[0] == L'\\' && full[1] == L'\\') return _snwprintf_s(out, WCAP, _TRUNCATE, L"\\\\?\\UNC\\%s", full + 2) > 0;
    return false;
}

// Renames the open file `h` (opened with DELETE access) to to_full, replacing; posix = FileRenameInfoEx with
// FILE_RENAME_FLAG_POSIX_SEMANTICS. Last error set on failure.
static bool rename_handle(HANDLE h, const wchar_t* to_full, bool posix) {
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

// MoveFileExW(REPLACE_EXISTING), retried for ~0.5 s on the transient errors Windows gives while another process
// renames over / reads / deletes the same target. *code = last error on failure.
static bool move_replace(const wchar_t* from, const wchar_t* to, u32* code) {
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

void* disk_create_temp(const char* target, char* tmp8, u32* code) {
    bool made_dir = false;
    for (u32 attempt = 0; attempt < 6; attempt++) {
        wchar_t wtmp[WCAP];
        if (!temp_name(tmp8, target, attempt) || !to_wide(tmp8, wtmp)) {
            *code = ERROR_FILENAME_EXCED_RANGE;
            return DISK_NONE;
        }
        HANDLE h = CreateFileW(wtmp, GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, FILE_SHARE_DELETE, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        DWORD e = GetLastError();
        if (e == ERROR_PATH_NOT_FOUND && !made_dir) {
            made_dir = true;
            char dir[PATH_CAP];
            path_dir_of(dir, sizeof(dir), target);
            if (dir[0] && dir_create_all(dir)) continue;
        }
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) continue;
        *code = e;
        return DISK_NONE;
    }
    *code = ERROR_FILE_EXISTS;
    return DISK_NONE;
}

bool disk_move_temp(void* h, const char* tmp8, const char* to, u32* code) {
    wchar_t wtmp[WCAP], wto[WCAP];
    if (!to_wide(tmp8, wtmp) || !to_wide(to, wto)) {
        CloseHandle((HANDLE)h);
        if (code) *code = ERROR_FILENAME_EXCED_RANGE;
        return false;
    }
    if (!g_no_posix_rename) {
        wchar_t to_full[WCAP];
        if (full_path_w(wto, to_full)) {
            if (rename_handle((HANDLE)h, to_full, true)) {
                if (!CloseHandle((HANDLE)h)) {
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
    if (!CloseHandle((HANDLE)h)) {
        if (code) *code = GetLastError();
        return false;
    }
    return move_replace(wtmp, wto, code);
}

u32 disk_clone_unit(const char* path) {
    u32 unit = 0;
    HANDLE h = (HANDLE)disk_open_shared(path, 0, nullptr);      // attributes only; retries while somebody has it locked
    if (h == (HANDLE)DISK_NONE) return 0;
    FSCTL_GET_INTEGRITY_INFORMATION_BUFFER integ = {};
    DWORD ret = 0;
    if (DeviceIoControl(h, FSCTL_GET_INTEGRITY_INFORMATION, nullptr, 0, &integ, sizeof(integ), &ret, nullptr)) {
        const u32 c = (u32)integ.ClusterSizeInBytes;
        if (c >= 512 && (c & (c - 1)) == 0) unit = c;
    }
    CloseHandle(h);
    return unit;
}

// ReFS FSCTL_DUPLICATE_EXTENTS_TO_FILE.
bool disk_clone(void* from, u64 size, u32 cluster, void* to) {
    constexpr u64 CLONE_CHUNK = 512ull * 1024 * 1024;
    const HANDLE src = (HANDLE)from, dst = (HANDLE)to;
    if (cluster < 512 || cluster > CLONE_CHUNK || (cluster & (cluster - 1)) != 0 || size == 0) return false;
    BY_HANDLE_FILE_INFORMATION sbi = {}, dbi = {};
    if (!GetFileInformationByHandle(src, &sbi) || !GetFileInformationByHandle(dst, &dbi) ||
        sbi.dwVolumeSerialNumber != dbi.dwVolumeSerialNumber) {
        return false;
    }
    if ((sbi.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0) {
        DWORD ret = 0;
        if (!DeviceIoControl(dst, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr)) return false;
    }
    auto dup_all = [&](u64 aligned_bytes) -> bool {
        for (u64 off = 0; off < aligned_bytes;) {
            u64 rem = aligned_bytes - off;
            u64 chunk = rem < CLONE_CHUNK ? rem : CLONE_CHUNK;
            DUPLICATE_EXTENTS_DATA dup = {};
            dup.FileHandle = src;
            dup.SourceFileOffset.QuadPart = (LONGLONG)off;
            dup.TargetFileOffset.QuadPart = (LONGLONG)off;
            dup.ByteCount.QuadPart = (LONGLONG)chunk;
            DWORD ret = 0;
            if (!DeviceIoControl(dst, FSCTL_DUPLICATE_EXTENTS_TO_FILE, &dup, sizeof(dup), nullptr, 0, &ret, nullptr))
                return false;
            off += chunk;
        }
        return true;
    };
    const u64 mask = (u64)cluster - 1;
    const u64 aligned = (size + mask) & ~mask;
    FILE_END_OF_FILE_INFO eof = {};
    eof.EndOfFile.QuadPart = (LONGLONG)size;
    if (!SetFileInformationByHandle(dst, FileEndOfFileInfo, &eof, sizeof(eof))) return false;
    if (dup_all(aligned)) return true;
    if (aligned != size && GetLastError() == ERROR_INVALID_PARAMETER) {
        FILE_END_OF_FILE_INFO aeof = {};
        aeof.EndOfFile.QuadPart = (LONGLONG)aligned;
        if (SetFileInformationByHandle(dst, FileEndOfFileInfo, &aeof, sizeof(aeof)) && dup_all(aligned) &&
            SetFileInformationByHandle(dst, FileEndOfFileInfo, &eof, sizeof(eof))) {
            return true;
        }
    }
    return false;
}

// ---- logs ----------------------------------------------------------------------------------------------------------

void* disk_open_append(const char* path, bool can_rename, u32* code) {
    wchar_t w[WCAP];
    if (!to_wide(path, w)) {
        if (code) *code = DISK_TOO_LONG;
        return DISK_NONE;
    }
    DWORD access = FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE | (can_rename ? DELETE : 0);
    HANDLE h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (code) *code = GetLastError();
        return DISK_NONE;
    }
    if (!is_plain_file(h)) {
        CloseHandle(h);
        if (code) *code = DISK_REFUSED;
        return DISK_NONE;
    }
    return h;
}

bool disk_rename_open(void* h, const char*, const char* to) {
    wchar_t w[WCAP];
    return fs_wide(to, w, WCAP) && (rename_handle((HANDLE)h, w, true) || rename_handle((HANDLE)h, w, false));
}

void* disk_open_log(const char* path, DiskLogMode mode, u32* code) {
    wchar_t w[WCAP];
    if (!to_wide(path, w)) {
        if (code) *code = DISK_TOO_LONG;
        return DISK_NONE;
    }
    // Readers allowed, writers not: a second build in the same build dir fails here instead of mixing logs.
    const DWORD access = mode == DISK_LOG_READ ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
    const DWORD share = mode == DISK_LOG_READ    ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
                        : mode == DISK_LOG_WRITE ? FILE_SHARE_READ
                                                 : 0;
    HANDLE h = CreateFileW(w, access, share, nullptr, mode == DISK_LOG_WRITE ? OPEN_ALWAYS : OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (code) *code = GetLastError();
        return DISK_NONE;
    }
    if (!is_plain_file(h)) {
        CloseHandle(h);
        if (code) *code = DISK_REFUSED;
        return DISK_NONE;
    }
    return h;
}

bool disk_link_over(const char*, const char*, bool, u32* code) {
    if (code) *code = DISK_FAILED;
    return false;
}
bool disk_links(const char*, u64*) { return false; }
bool disk_make_read_only(const char*) { return false; }
bool disk_read_only(void*) { return false; }
void disk_delete_read_only(const char*) {}

#else   // Linux, macOS

static_assert(DISK_TOO_LONG == ENAMETOOLONG && DISK_TOO_LARGE == EFBIG && DISK_NO_MEMORY == ENOMEM &&
              DISK_FAILED == EIO && DISK_REFUSED == ELOOP, "");

bool disk_missing(u32 code) { return code == ENOENT || code == ENOTDIR; }
bool disk_gone(u32 code) { return disk_missing(code); }
bool disk_denied(u32 code) { return code == EACCES || code == EPERM || code == EROFS; }
bool disk_busy(u32 code) { return code == EWOULDBLOCK; }
u32 disk_error() { return (u32)errno; }

static int fd_of(void* h) { return (int)(intptr_t)h; }
static void* handle_of(int fd) { return (void*)(intptr_t)fd; }

DiskKind disk_kind(const char* path) {
    struct stat st;
    if (!path || lstat(path, &st) != 0) return path && disk_missing((u32)errno) ? DK_MISSING : DK_ERROR;
    return S_ISLNK(st.st_mode) ? DK_LINK : S_ISDIR(st.st_mode) ? DK_DIR : DK_FILE;
}

bool disk_stat(const char* path, u64* mtime, u64* size, bool* is_dir) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return false;
    if (mtime) *mtime = os_filetime(posix_mtime(st));
    if (size) *size = (u64)st.st_size;
    if (is_dir) *is_dir = S_ISDIR(st.st_mode);
    return true;
}

DiskListResult disk_list(const char* dir, u32 flags, DiskListFn fn, void* user) {
    DIR* d = dir ? opendir(dir) : nullptr;
    if (!d) return dir && disk_missing((u32)errno) ? DL_MISSING : DL_ERROR;
    DiskListResult r = DL_OK;
    for (;;) {
        errno = 0;
        const dirent* de = readdir(d);
        if (!de) {
            if (errno) r = DL_ERROR;
            break;
        }
        const char* n = de->d_name;
        if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2]))) continue;
        DiskEntry e = {n, de->d_type == DT_DIR, de->d_type == DT_LNK, 0, 0, 0, 0};
        struct stat st;
        if ((flags & DL_TIMES) || (de->d_type == DT_UNKNOWN && !(flags & DL_NAMES))) {
            if (fstatat(dirfd(d), n, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (disk_missing((u32)errno)) continue;     // deleted meanwhile
                r = DL_ERROR;
                break;
            }
            e.is_dir = S_ISDIR(st.st_mode);
            e.is_link = S_ISLNK(st.st_mode);
            e.mtime = os_filetime(posix_mtime(st));
            e.size = (u64)st.st_size;
            e.links = (u64)st.st_nlink;
            e.changed = os_filetime(posix_ctime(st));
        }
        if (e.is_link && !(flags & DL_NAMES)) e.is_dir = fstatat(dirfd(d), n, &st, 0) == 0 && S_ISDIR(st.st_mode);
        if (!fn(user, &e)) {
            r = DL_STOPPED;
            break;
        }
    }
    closedir(d);
    return r;
}

bool disk_delete(const char* path, u32* code) {
    if (path && path[0] && unlink(path) == 0) return true;
    if (code) *code = path && path[0] ? (u32)errno : (u32)DISK_TOO_LONG;
    return false;
}

bool disk_delete_hard(const char* path) {
    u32 code = 0;
    return disk_delete(path, &code) || disk_missing(code);
}

// Works on descriptors, so a folder swapped for a link meanwhile is never entered.
static bool delete_tree_at(int parent, const char* name, bool remove_self, u32 depth) {
    if (depth > DELETE_MAX_DEPTH) return false;
    const int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT;
    DIR* d = fdopendir(fd);
    if (!d) {
        close(fd);
        return false;
    }
    bool ok = true;
    for (;;) {
        errno = 0;
        const dirent* de = readdir(d);
        if (!de) {
            if (errno) ok = false;
            break;
        }
        const char* n = de->d_name;
        if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2]))) continue;
        if (unlinkat(fd, n, 0) == 0 || errno == ENOENT) continue;
        if ((errno != EISDIR && errno != EPERM) || !delete_tree_at(fd, n, true, depth + 1)) ok = false;
    }
    closedir(d);
    if (remove_self && unlinkat(parent, name, AT_REMOVEDIR) != 0) ok = false;
    return ok;
}

bool disk_delete_tree(const char* dir, bool remove_self) {
    return dir && dir[0] && delete_tree_at(AT_FDCWD, dir, remove_self, 0);
}

bool disk_create_private_dir(const char* path) {
    char parent[PATH_CAP];
    path_dir_of(parent, sizeof(parent), path);
    if (parent[0] && !dir_create_all(parent)) return false;
    if (mkdir(path, 0700) != 0 && errno != EEXIST) return false;
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & S_IWOTH);
}

// ---- open files ----------------------------------------------------------------------------------------------------

// *code = DISK_REFUSED for anything that isn't a plain file. O_NONBLOCK: never wait for the other end of a FIFO.
static int open_plain(const char* path, int flags, u32* code) {
    const int fd = open(path, flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0666);
    if (fd < 0) {
        if (code) *code = errno == EISDIR ? (u32)DISK_REFUSED : (u32)errno;
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        if (code) *code = DISK_REFUSED;
        return -1;
    }
    return fd;
}

void* disk_open_shared(const char* path, u32, u32* code) {      // the owner of a file may always set its times
    return handle_of(open_plain(path, O_RDONLY, code));
}

bool disk_close(void* h) { return close(fd_of(h)) == 0; }

bool disk_size(void* h, u64* size) {
    struct stat st;
    if (fstat(fd_of(h), &st) != 0) return false;
    *size = (u64)st.st_size;
    return true;
}

bool disk_read(void* h, void* buf, u32 n, u32* got) {
    *got = 0;
    ssize_t r;
    do r = read(fd_of(h), buf, n);
    while (r < 0 && errno == EINTR);
    if (r < 0) return false;
    *got = (u32)r;
    return true;
}

bool disk_rewind(void* h) { return lseek(fd_of(h), 0, SEEK_SET) == 0; }
bool disk_truncate(void* h) { return disk_rewind(h) && ftruncate(fd_of(h), 0) == 0; }
bool disk_seek_end(void* h) { return lseek(fd_of(h), 0, SEEK_END) >= 0; }

bool disk_touch(void* h, u64 filetime) {
    const timespec t = os_timespec(filetime);
    const timespec both[2] = {t, t};
    return futimens(fd_of(h), both) == 0;
}

// ---- replacing a file ----------------------------------------------------------------------------------------------

void* disk_create_temp(const char* target, char* tmp8, u32* code) {
    bool made_dir = false;
    for (u32 attempt = 0; attempt < 6; attempt++) {
        if (!temp_name(tmp8, target, attempt)) {
            *code = DISK_TOO_LONG;
            return DISK_NONE;
        }
        const int fd = open(tmp8, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (fd >= 0) return handle_of(fd);
        const u32 e = (u32)errno;
        if (e == ENOENT && !made_dir) {
            made_dir = true;
            char dir[PATH_CAP];
            path_dir_of(dir, sizeof(dir), target);
            if (dir[0] && dir_create_all(dir)) continue;
        }
        if (e == EEXIST) continue;
        *code = e;
        return DISK_NONE;
    }
    *code = EEXIST;
    return DISK_NONE;
}

bool disk_move_temp(void* h, const char* tmp8, const char* to, u32* code) {
    // Closed first: a full disk or a network file system may only report a failed write now.
    if (close(fd_of(h)) != 0 || rename(tmp8, to) != 0) {
        if (code) *code = (u32)errno;
        return false;
    }
    return true;
}

bool disk_link_over(const char* from, const char* to, bool symbolic, u32* code) {
    char tmp[PATH_CAP];
    bool made_dir = false;
    for (u32 attempt = 0; attempt < 6; attempt++) {
        if (!temp_name(tmp, to, attempt)) {
            if (code) *code = DISK_TOO_LONG;
            return false;
        }
        if ((symbolic ? symlink(from, tmp) : link(from, tmp)) == 0) {
            const bool ok = rename(tmp, to) == 0;
            if (!ok && code) *code = (u32)errno;
            unlink(tmp);
            return ok;
        }
        const int e = errno;
        if (code) *code = (u32)e;
        if (e == ENOENT && !made_dir) {
            made_dir = true;
            char dir[PATH_CAP];
            path_dir_of(dir, sizeof(dir), to);
            if (dir[0] && dir_create_all(dir)) continue;
        }
        if (e != EEXIST) return false;
    }
    return false;
}

bool disk_links(const char* path, u64* links) {
    struct stat st;
    if (lstat(path, &st) != 0) return false;
    *links = (u64)st.st_nlink;
    return true;
}

bool disk_make_read_only(const char* path) { return chmod(path, 0444) == 0; }
bool disk_read_only(void* h) { return fchmod(fd_of(h), 0444) == 0; }

void disk_delete_read_only(const char* path) {
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) && !(st.st_mode & S_IWUSR)) unlink(path);
}

#ifdef __APPLE__

// APFS only clones into a file that isn't there yet (clonefile), and `to` is open already: files are copied.
u32 disk_clone_unit(const char*) { return 0; }
bool disk_clone(void*, u64, u32, void*) { return false; }

#else

// From linux/fs.h and linux/magic.h, which need the kernel's headers.
#define SB_FICLONE _IOW(0x94, 9, int)

u32 disk_clone_unit(const char* path) {
    struct statfs fs;
    if (statfs(path, &fs) != 0) return 0;
    switch ((u32)fs.f_type) {
    case 0x9123683Eu:           // Btrfs
    case 0x58465342u:           // XFS (made without reflink support: the clone fails, the file is copied)
    case 0xCA451A4Eu:           // bcachefs
        return fs.f_bsize > 0 ? (u32)fs.f_bsize : 4096;
    default: return 0;
    }
}

bool disk_clone(void* from, u64 size, u32 unit, void* to) {
    return unit && size && ioctl(fd_of(to), SB_FICLONE, fd_of(from)) == 0;
}

#endif

// ---- logs ----------------------------------------------------------------------------------------------------------

void* disk_open_append(const char* path, bool, u32* code) {
    return handle_of(open_plain(path, O_WRONLY | O_APPEND | O_CREAT, code));
}

static bool still_named(int fd, const char* path) {
    struct stat a, b;
    return fstat(fd, &a) == 0 && lstat(path, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool disk_rename_open(void* h, const char* from, const char* to) {
    // Everybody rotating this file holds it open: the lock on it orders them, and the second one finds it renamed.
    const int fd = fd_of(h);
    if (flock(fd, LOCK_EX) != 0) return false;
    const bool ok = !still_named(fd, from) || rename(from, to) == 0;
    flock(fd, LOCK_UN);
    return ok;
}

void* disk_open_log(const char* path, DiskLogMode mode, u32* code) {
    if (mode == DISK_LOG_READ) return handle_of(open_plain(path, O_RDONLY, code));
    for (u32 i = 0; i < 100; i++) {
        const int fd = open_plain(path, O_RDWR | (mode == DISK_LOG_WRITE ? O_CREAT : 0), code);
        if (fd < 0) return DISK_NONE;
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            if (code) *code = (u32)errno;
            close(fd);
            return DISK_NONE;
        }
        if (still_named(fd, path)) return handle_of(fd);
        close(fd);              // a --clean deleted it between our open and our lock: take the new one
    }
    if (code) *code = EWOULDBLOCK;
    return DISK_NONE;
}

#endif

char* disk_read_all(const char* path, u64 max, u32* len) {
    *len = 0;
    void* h = disk_open_shared(path, DISK_READ, nullptr);
    if (h == DISK_NONE) return nullptr;
    u64 size = 0;
    char* buf = nullptr;
    if (max > 0xFFFFFFF0u) max = 0xFFFFFFF0u;
    if (disk_size(h, &size) && size <= max) {
        const u32 n = (u32)size;
        u32 got = 0;
        buf = (char*)malloc((size_t)n + 1);
        while (buf && got < n) {
            u32 r = 0;
            if (!disk_read(h, buf + got, n - got, &r)) {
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
    disk_close(h);
    return buf;
}

bool disk_write_atomic(const char* target, const void* data, u32 len, char* err, u32 cap) {
    char tmp[PATH_CAP];
    u32 code = 0;
    void* h = disk_create_temp(target, tmp, &code);
    bool ok = h != DISK_NONE;
    if (ok) {
        ok = file_write_all(h, data, len);
        if (!ok) {
            code = disk_error();
            disk_close(h);
        } else {
            ok = disk_move_temp(h, tmp, target, &code);
        }
        if (!ok) disk_delete(tmp);
    }
    if (!ok && err && cap) fs_error(err, cap, target, code);
    return ok;
}

}   // namespace sb
