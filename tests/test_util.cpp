#include "test_util.h"
#include "os/disk.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/test.h"
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>
#endif

using namespace sb;

const char* np(const char* s) {
#ifdef _WIN32
    return s;
#else
    static char ring[16][8192];
    static u32 at = 0;
    char* out = ring[at++ % 16];
    u32 n = 0;
    for (const char* p = s; *p && n + 1 < 8192; p++) {
        if ((*p == 'C' || *p == 'K') && p[1] == ':' && (p[2] == '\\' || p[2] == '/') && n + 4 < 8192) {
            out[n++] = '/';
            out[n++] = *p;
            out[n++] = '/';
            p += 2;
            continue;
        }
        const bool escape = *p == '\\' && p[1] && strchr(" #\"\\\r\n", p[1]);
        out[n++] = *p == '\\' && !escape ? '/' : *p;
    }
    out[n] = 0;
    return out;
#endif
}

#ifdef _WIN32

u32 test_pid() { return GetCurrentProcessId(); }

void env_set(const char* name, const char* value) {
    wchar_t n[128];
    wide_from_utf8(n, 128, name);
    wchar_t* v = value ? wide_dup(value) : nullptr;
    SetEnvironmentVariableW(n, v);
    free(v);
}

void set_mtime(const char* path, u64 ft) {
    wchar_t w[sb::PATH_CAP];
    wide_from_utf8(w, sb::PATH_CAP, path);
    HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    CHECKF(h != INVALID_HANDLE_VALUE, "open %s", path);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME f = {(DWORD)ft, (DWORD)(ft >> 32)};
    CHECK(SetFileTime(h, nullptr, nullptr, &f));
    CloseHandle(h);
}

bool stdout_to(StdoutTo* s, const char* path) {
    wchar_t w[sb::PATH_CAP];
    wide_from_utf8(w, sb::PATH_CAP, path);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE f = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    *s = {GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE), f};
    SetStdHandle(STD_OUTPUT_HANDLE, f);
    SetStdHandle(STD_ERROR_HANDLE, f);
    return true;
}

void stdout_back(StdoutTo* s) {
    SetStdHandle(STD_OUTPUT_HANDLE, s->old_out);
    SetStdHandle(STD_ERROR_HANDLE, s->old_err);
    CloseHandle(s->file);
}

#else

u32 test_pid() { return (u32)getpid(); }

void env_set(const char* name, const char* value) {
    if (value) setenv(name, value, 1);
    else unsetenv(name);
}

void set_mtime(const char* path, u64 ft) {
    const u64 t = ft - 116444736000000000ull;
    timespec ts[2] = {};
    ts[0].tv_nsec = UTIME_OMIT;
    ts[1].tv_sec = (time_t)(t / 10000000);
    ts[1].tv_nsec = (long)(t % 10000000) * 100;
    CHECKF(utimensat(AT_FDCWD, path, ts, 0) == 0, "set time of %s: %d", path, errno);
}

bool stdout_to(StdoutTo* s, const char* path) {
    const int f = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (f < 0) return false;
    fflush(stdout);
    *s = {(void*)(intptr_t)dup(1), (void*)(intptr_t)dup(2), (void*)(intptr_t)f};
    dup2(f, 1);
    dup2(f, 2);
    return true;
}

void stdout_back(StdoutTo* s) {
    fflush(stdout);
    dup2((int)(intptr_t)s->old_out, 1);
    dup2((int)(intptr_t)s->old_err, 2);
    close((int)(intptr_t)s->old_out);
    close((int)(intptr_t)s->old_err);
    close((int)(intptr_t)s->file);
}

#endif

EnvKeep::EnvKeep(const char* n) {
    str_copy(name, sizeof(name), n);
    Vec<char> v = {};
    bool set = false;
    value = env_read(n, &v, &set) && set ? _strdup(v.data) : nullptr;
    vec_free(&v);
}

EnvKeep::~EnvKeep() {
    env_set(name, value);
    free(value);
}

bool test_dir(const char* name, char* out, u32 cap) {
    char tmp[sb::PATH_CAP];
    test_temp_path8(name, tmp, sizeof(tmp));
    const bool ok = tmp[0] && dir_create_all(tmp) && path_long(tmp, out, cap);
    CHECKF(ok, "test folder %s", name);
    return ok;
}

u64 unix_ms_now() { return (now_filetime() - 116444736000000000ull) / 10000; }

namespace {
struct FindAny {
    const char* dir;
    char* out;
    u32 cap;
};
}   // namespace

static bool found_one(void* user, const DiskEntry* e) {
    FindAny* f = (FindAny*)user;
    if (e->is_dir) return true;
    snprintf(f->out, f->cap, "%s" SB_SEP "%s", f->dir, e->name);
    return false;
}

void any_file_in(const char* dir, char* out, u32 cap) {
    out[0] = 0;
    FindAny f = {dir, out, cap};
    disk_list(dir, DL_NAMES, found_one, &f);
}

#ifndef _WIN32
// The lock files of the tests' own slots go away with their temp folder.
TEST_EARLY(own_runtime_dir) {
    for (int i = 1; i < argc; i++)
        if (!wcscmp(argv[i], L"-l")) return -1;
    char dir[sb::PATH_CAP];
    if (test_dir("runtime", dir, sizeof(dir)) && chmod(dir, 0700) == 0) env_set("XDG_RUNTIME_DIR", dir);
    return -1;
}
#endif
