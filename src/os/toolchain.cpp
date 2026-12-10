// find_program and the toolchain fingerprint (DESIGN.md §5).
#include "os/os.h"
#include "os/internal.h"
#include "zc/fileio.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

u32 g_tc_runs;      // number of "-###" runs in this process (tests check the cache with it)

static bool has_runnable_ext(const char* p) {
    const char* base = p;
    for (const char* q = p; *q; q++)
        if (is_sep(*q)) base = q + 1;
    size_t n = strlen(base);
    while (n > 0 && (base[n - 1] == '.' || base[n - 1] == ' ')) n--;
    if (n < 5) return false;
    return _strnicmp(base + n - 4, ".exe", 4) == 0 || _strnicmp(base + n - 4, ".com", 4) == 0;
}

bool find_program(const char* name, char* out, u32 cap) {
    if (cap) out[0] = 0;
    if (!name || !name[0]) return false;
    if (strpbrk(name, "\\/:")) {
        if (path_is_network(name) || path_is_device(name)) return false;
        const char* after_drive = (name[0] && name[1] == ':' && is_sep(name[2])) ? name + 2 : name;
        if (strchr(after_drive, ':')) return false;
        if (!has_runnable_ext(name)) return false;
        bool dir = false;
        if (!path_long(name, out, cap) || path_is_network(out) || path_is_device(out) || !has_runnable_ext(out) ||
            !os_stat(out, nullptr, nullptr, &dir) || dir) {
            if (cap) out[0] = 0;
            return false;
        }
        return true;
    }
    if (strchr(name, '.') && !has_runnable_ext(name)) return false;
    // Absolute PATH entries only (never the current directory), ".exe" / ".com" added when there is no extension.
    char found[PATH_CAP];
    if (!proc_find_exe_ex(name, PROC_SEARCH_SAFE, nullptr, found, sizeof(found)) || path_is_network(found) ||
        path_is_device(found) || !has_runnable_ext(found) || !path_long(found, out, cap) || path_is_network(out) ||
        path_is_device(out) || !has_runnable_ext(out)) {
        if (cap) out[0] = 0;
        return false;
    }
    return true;
}

// Environment that changes what the compiler does without showing on the command line.
static const char* const TC_ENV[] = {
    "INCLUDE", "EXTERNAL_INCLUDE", "VCToolsInstallDir", "WindowsSdkDir", "WindowsSDKVersion", "VCINSTALLDIR",
    "CL", "_CL_", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
};

static void hash_env(Hasher* h) {
    Vec<char> v = {};
    for (const char* name : TC_ENV) {
        const bool set = env_get_vec(name, &v);
        hasher_str(h, name);
        hasher_u64(h, set ? 1 : 0);
        if (set) hasher_str_n(h, v.data, v.count);
    }
    vec_free(&v);
}

static void lower_ascii(char* s) {
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + 32);
}

static u64 dir_mtime(const char* dir) {
    u64 m = 0;
    bool is_dir = false;
    if (!os_stat(dir, &m, nullptr, &is_dir) || !is_dir) return 0;
    return m;
}

static bool parse_u64(const char* s, const char* end, u64* v) {
    if (s == end || end - s > 20) return false;
    u64 x = 0;
    for (; s < end; s++) {
        if (*s < '0' || *s > '9') return false;
        const u64 d = (u64)(*s - '0');
        if (x > (~0ull - d) / 10) return false;
        x = x * 10 + d;
    }
    *v = x;
    return true;
}

// The cached fingerprint, when the file is well-formed and every listed directory still has its recorded mtime.
static bool tc_load(const char* file, Digest* out) {
    Vec<char> t = {};
    bool ok = file_read_capped(file, 256 * 1024, &t) && t.count > 65 && !memchr(t.data, 0, t.count);
    const char* p = t.data;
    const char* end = p + t.count;
    if (ok) ok = digest_parse(p, out) && !digest_is_zero(*out) && p[64] == '\n';
    u32 lines = 0;
    if (ok) p += 65;
    while (ok && p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        const char* sp = nl ? (const char*)memchr(p, ' ', (size_t)(nl - p)) : nullptr;
        u64 m = 0;
        if (!nl || !sp || nl - sp - 1 <= 0 || nl - sp - 1 >= (ptrdiff_t)PATH_CAP || !parse_u64(p, sp, &m) || m == 0 ||
            ++lines > 1024) {
            ok = false;
            break;
        }
        char dir[PATH_CAP];
        memcpy(dir, sp + 1, (size_t)(nl - sp - 1));
        dir[nl - sp - 1] = 0;
        if (path_is_network(dir) || path_is_device(dir) || dir_mtime(dir) != m) {
            ok = false;
            break;
        }
        p = nl + 1;
    }
    vec_free(&t);
    if (!ok || lines == 0) {
        *out = {};
        return false;
    }
    return true;
}

// Next quoted token of clang's "-###" output ("..." with \\ and \" escapes). False at the end.
static bool next_token(const char** pp, const char* end, char* tok, u32 cap, bool* fits) {
    const char* p = *pp;
    while (p < end && *p != '"') p++;
    if (p >= end) return false;
    p++;
    u32 n = 0;
    *fits = true;
    while (p < end && *p != '"') {
        char ch = *p++;
        if (ch == '\\' && p < end && (*p == '\\' || *p == '"')) ch = *p++;
        if (n + 1 < cap) tok[n++] = ch;
        else *fits = false;
    }
    tok[n] = 0;
    *pp = p < end ? p + 1 : end;
    return true;
}

// Adds dir to the '\n'-separated list unless it's there already (case-insensitive) or a drive root.
static bool add_watch_dir(Vec<char>* list, const char* dir) {
    const u32 n = (u32)strlen(dir);
    if (n <= 3) return true;
    for (const char* p = list->data; p && *p;) {
        const char* nl = strchr(p, '\n');
        if (!nl) return false;
        const u32 len = (u32)(nl - p);
        if (len == n && _strnicmp(p, dir, n) == 0) return true;
        p = nl + 1;
    }
    const u32 mark = list->count;
    if (!vec_append(list, dir, n) || !vec_append(list, "\n", 1)) {
        if (list->data) {
            list->count = mark;
            list->data[mark] = 0;
        }
        return false;
    }
    return true;
}

namespace {
struct TcLock {
    HANDLE h;
    ~TcLock() {
        if (h) {
            ReleaseMutex(h);
            CloseHandle(h);
        }
    }
};
}   // namespace

bool toolchain_fingerprint(const char* store_dir, const char* compiler, Digest* out, char* err, u32 cap) {
    return toolchain_fingerprint_ex(store_dir, compiler, nullptr, out, err, cap);
}

static bool append_opt_flag(Vec<char>* cmd, const char* prefix, const char* val) {
    if (!val || !val[0]) return true;
    char buf[PATH_CAP + 64];
    int n = snprintf(buf, sizeof(buf), "%s%s", prefix, val);
    if (n < 0 || (u32)n >= sizeof(buf)) return false;
    const u32 before = cmd->count;
    cmdline_arg(cmd, buf);
    return cmd->data != nullptr && cmd->count > before;
}

bool toolchain_fingerprint_ex(const char* store_dir, const char* compiler, const ToolchainSpec* spec, Digest* out,
                              char* err, u32 cap) {
    *out = {};
    if (cap) err[0] = 0;
    const bool gnu = spec && spec->gnu;
    const u8 lang = gnu ? spec->lang : 1;
    const char* target = (gnu && spec->target) ? spec->target : "";
    const char* sysroot = (gnu && spec->sysroot) ? spec->sysroot : "";
    const char* stdlib = (gnu && spec->stdlib) ? spec->stdlib : "";
    const char* gcc_tc = (gnu && spec->gcc_toolchain) ? spec->gcc_toolchain : "";

    u64 cm = 0, cs = 0;
    char lower[PATH_CAP];
    if (!compiler || strlen(compiler) >= sizeof(lower) || !file_stat(compiler, &cm, &cs)) {
        snprintf(err, cap, "%s: compiler not found", compiler ? compiler : "(null)");
        return false;
    }
    strcpy(lower, compiler);
    lower_ascii(lower);

    Hasher kh;
    hasher_begin(&kh);
    hasher_str(&kh, gnu ? "simpbuild-tc-key-gnu" : "simpbuild-tc-key");
    hasher_u64(&kh, FORMAT_VERSION);
    hasher_str(&kh, lower);
    hasher_u64(&kh, cs);
    hasher_u64(&kh, cm);
    if (gnu) {
        hasher_u64(&kh, lang);
        hasher_str(&kh, target);
        hasher_str(&kh, sysroot);
        hasher_str(&kh, stdlib);
        hasher_str(&kh, gcc_tc);
    }
    hash_env(&kh);
    const Digest key = hasher_end(&kh);
    if (digest_is_zero(key)) {
        snprintf(err, cap, "hashing failed");
        return false;
    }
    char hex[65], file[PATH_CAP];
    digest_hex(key, hex);
    const u32 sl = (u32)strlen(store_dir);
    int k = snprintf(file, sizeof(file), "%s%stc\\%s", store_dir, sl && is_sep(store_dir[sl - 1]) ? "" : "\\", hex);
    const bool have_file = k > 0 && (u32)k < sizeof(file);
    if (have_file && tc_load(file, out)) return true;

    // One -### per toolchain at a time: at the start of a build with an empty cache every compile gets here at once.
    // The others wait, then find the file written. Released (or abandoned at exit) on every path out.
    TcLock lock = {};
    if (have_file) {
        wchar_t name[64];
        swprintf(name, ARRAY_COUNT(name), L"Local\\simpbuild-tc-%.16hs", hex);
        void* sd = nullptr;
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, FALSE };
        if (os_owner_sd(&sd)) sa.lpSecurityDescriptor = sd;
        lock.h = CreateMutexW(sd ? &sa : nullptr, FALSE, name);
        os_free_sd(sd);
        if (lock.h) {
            const DWORD w = WaitForSingleObject(lock.h, 30000);
            if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
                CloseHandle(lock.h);
                lock.h = nullptr;
            }
        }
        if (lock.h && tc_load(file, out)) return true;
    }

    // Ask the driver which system include dirs it uses (NUL: an input that exists, -### doesn't read it).
    Vec<char> cmd = {};
    cmdline_arg(&cmd, compiler);
    bool cmd_ok = cmd.count > 0;
    if (gnu) {
        cmd_ok = cmd_ok && vec_append_str(&cmd, " -###") &&
                 append_opt_flag(&cmd, "--target=", target) &&
                 append_opt_flag(&cmd, "--sysroot=", sysroot) &&
                 append_opt_flag(&cmd, "-stdlib=", stdlib) &&
                 append_opt_flag(&cmd, "--gcc-toolchain=", gcc_tc) &&
                 vec_append_str(&cmd, lang == 0 ? " -x c -c NUL" : " -x c++ -c NUL");
    } else {
        cmd_ok = cmd_ok && vec_append_str(&cmd, " -### /c /TP NUL");
    }
    if (!cmd_ok) {
        vec_free(&cmd);
        snprintf(err, cap, "out of memory");
        return false;
    }
    RunResult r = {};
    const bool ran = run_capture(cmd.data, nullptr, &r, err, cap);
    vec_free(&cmd);
    if (!ran) return false;
    g_tc_runs++;
    if (r.exit_code != 0) {
        snprintf(err, cap, "%s -### failed (exit %d)", compiler, r.exit_code);
        run_result_free(&r);
        return false;
    }

    Hasher fh;
    hasher_begin(&fh);
    hasher_str(&fh, gnu ? "simpbuild-tc-gnu" : "simpbuild-tc");
    hasher_digest(&fh, key);
    Vec<char> watch = {};
    bool bad = !vec_append(&watch, "", 0);
    u32 ndirs = 0;
    char prev[64] = "", tok[PATH_CAP];
    const char* p = r.output.data;
    const char* end = p + r.output.count;
    bool fits;
    while (next_token(&p, end, tok, sizeof(tok), &fits)) {
        const bool inc = !strcmp(prev, "-internal-isystem") || !strcmp(prev, "-internal-externc-isystem");
        if (inc || !strcmp(prev, "-triple") || !strcmp(prev, "-resource-dir") || !strcmp(prev, "-isysroot") ||
            str_starts_with(tok, "-fms-compatibility-version=")) {
            if (!fits) bad = true;
            hasher_str(&fh, prev);
            hasher_str(&fh, tok);
        }
        if (inc && fits) {
            ndirs++;
            // A new SDK / MSVC version appears next to the used one: watch the parent and the grandparent
            // ("...\MSVC\14.52.37025\include" -> "...\MSVC\14.52.37025", "...\MSVC"). For GNU sysroots, also watch
            // the include dir itself when it exists.
            char d1[PATH_CAP], d2[PATH_CAP];
            path_normalize(tok);
            if (gnu && dir_mtime(tok) != 0 && !add_watch_dir(&watch, tok)) bad = true;
            path_dir_of(d1, sizeof(d1), tok);
            path_dir_of(d2, sizeof(d2), d1);
            if (d1[0] && !add_watch_dir(&watch, d1)) bad = true;
            if (d2[0] && !add_watch_dir(&watch, d2)) bad = true;
        }
        str_copy(prev, sizeof(prev), fits ? tok : "");
    }
    run_result_free(&r);
    *out = hasher_end(&fh);
    if (bad || ndirs == 0 || watch.count == 0 || digest_is_zero(*out)) {
        snprintf(err, cap, "%s -###: %s", compiler, bad ? "path too long" : "no system include dirs reported");
        *out = {};
        vec_free(&watch);
        return false;
    }

    if (have_file) {
        Vec<char> text = {};
        char line[PATH_CAP + 32];
        digest_hex(*out, hex);
        bool text_ok = vec_append(&text, hex, 64) && vec_append(&text, "\n", 1);
        u32 written_dirs = 0;
        for (const char* d = watch.data; text_ok && d && *d;) {
            const char* nl = strchr(d, '\n');
            if (!nl) {
                text_ok = false;
                break;
            }
            const size_t len = (size_t)(nl - d);
            if (len == 0 || len >= PATH_CAP) {
                text_ok = false;
                break;
            }
            char dir[PATH_CAP];
            memcpy(dir, d, len);
            dir[len] = 0;
            const u64 dm = dir_mtime(dir);
            if (dm != 0 && !path_is_network(dir) && !path_is_device(dir)) {
                const int ln = snprintf(line, sizeof(line), "%llu %s\n", (unsigned long long)dm, dir);
                if (ln <= 0 || (u32)ln >= sizeof(line) || !vec_append(&text, line, (u32)ln)) {
                    text_ok = false;
                    break;
                }
                written_dirs++;
            }
            d = nl + 1;
        }
        // Not being able to cache it isn't an error: the next call runs -### again.
        if (text_ok && written_dirs > 0 && text.data)
            file_write_atomic_ex(file, text.data, text.count, ATOMIC_CREATE_DIRS, nullptr, 0);
        vec_free(&text);
    }
    vec_free(&watch);
    return true;
}

}   // namespace sb
