// Store: opening the cache dir, walking it, clear, sizes.
#include "cache/blob.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {
constexpr char CACHE_SENTINEL_NAME[] = ".simpbuild-cache";
constexpr char CACHE_SENTINEL_MAGIC[] = "simpbuild-cache 1\n";
}   // namespace

// ---- helpers -------------------------------------------------------------------------------------------------

void set_err(char* err, u32 cap, const char* what, u32 code) {
    if (err && cap) fs_error(err, cap, what, code);
}

bool name_ends_with(const char* name, const char* suffix) {
    const size_t n = strlen(name), k = strlen(suffix);
    return n >= k && path_same(name + n - k, suffix);
}

static bool dir_has_cache_sentinel(const char* dir8) {
    if (!dir8 || !dir8[0]) return false;
    u32 dl = (u32)strlen(dir8);
    bool sep = dl && is_sep(dir8[dl - 1]);
    char p[PATH_CAP];
    int n = snprintf(p, sizeof(p), "%s%s%s", dir8, sep ? "" : SB_SEP, CACHE_SENTINEL_NAME);
    if (n <= 0 || n >= (int)sizeof(p)) return false;
    u32 len = 0;
    char* data = disk_read_all(p, 64, &len);
    const u32 want = (u32)(sizeof(CACHE_SENTINEL_MAGIC) - 1);
    bool ok = data && len == want && memcmp(data, CACHE_SENTINEL_MAGIC, want) == 0;
    free(data);
    return ok;
}

static bool dir_is_empty_or_cache_only(const char* dir8) {
    const DiskKind k = disk_kind(dir8);
    if (k != DK_DIR) return k == DK_MISSING;
    const DiskListResult r = disk_list(dir8, DL_BAD_NAMES, [](void* user, const DiskEntry* e) {
        if (e->is_link) return false;
        if (e->is_dir)
            return path_same(e->name, "m") || path_same(e->name, "r") || path_same(e->name, "o") || path_same(e->name, "tc") ||
                   path_same(e->name, "log");
        // Allow a valid sentinel written concurrently or its in-flight atomic temp file.
        const u32 n = (u32)strlen(CACHE_SENTINEL_NAME);
        if (path_same(e->name, CACHE_SENTINEL_NAME)) return dir_has_cache_sentinel((const char*)user);
        return path_same_n(e->name, CACHE_SENTINEL_NAME, n) && e->name[n] == '.' && name_ends_with(e->name, ".tmp");
    }, (void*)dir8);
    return r == DL_OK;
}

namespace {
struct Walk {
    const char* dir;
    const char* sub;            // null = the base itself: its folders are walked too
    WalkFn fn;
    void* user;
};
}   // namespace

static bool walk_entry(void* user, const DiskEntry* e) {
    const Walk* w = (const Walk*)user;
    char full[PATH_CAP];
    const int n = snprintf(full, sizeof(full), "%s" SB_SEP "%s", w->dir, e->name);
    if (e->is_link || n < 0 || (u32)n >= sizeof(full)) return true;
    if (!e->is_dir) {
        w->fn(w->user, w->sub ? w->sub : "", full, e);
    } else if (!w->sub) {
        Walk in = {full, e->name, w->fn, w->user};
        disk_list(full, DL_TIMES, walk_entry, &in);
    }
    return true;
}

void walk_two_levels(const char* base, WalkFn fn, void* user) {
    char parent[PATH_CAP];
    path_dir_of(parent, sizeof(parent), base);
    if (!parent[0] || disk_kind(parent) != DK_DIR || !dir_has_cache_sentinel(parent) || disk_kind(base) != DK_DIR)
        return;
    Walk w = {base, nullptr, fn, user};
    disk_list(base, DL_TIMES, walk_entry, &w);
}

// ---- open ------------------------------------------------------------------------------------------------------

// <user's cache folder>\simpbuild: %LOCALAPPDATA%, else in the user's profile; Linux: $XDG_CACHE_HOME, else ~/.cache.
static bool default_dir(char* out, u32 cap) {
    char base[PATH_CAP];
#ifdef _WIN32
    const char* const own = "LOCALAPPDATA";
    const char* const home = "USERPROFILE";
    const char* const in_home = "%s\\AppData\\Local\\simpbuild";
    const bool have = env_get(own, base, sizeof(base)) && base[0];
#else
    const char* const own = "XDG_CACHE_HOME";
    const char* const home = "HOME";
    const char* const in_home = "%s/.cache/simpbuild";
    const bool have = env_get(own, base, sizeof(base)) && base[0] == '/';   // the spec: ignored when not absolute
#endif
    if (!have && (!env_get(home, base, sizeof(base)) || !base[0])) return false;
    const int n = have ? snprintf(out, cap, "%s" SB_SEP "simpbuild", base) : snprintf(out, cap, in_home, base);
    return n > 0 && (u32)n < cap;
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
    } else if ((!env_get("SIMPBUILD_DIR", raw, sizeof(raw)) || !raw[0]) && !default_dir(raw, sizeof(raw))) {
        snprintf(err, cap, "no cache dir: set SIMPBUILD_DIR");
        return false;
    }
    if (path_is_network(raw) || path_is_device(raw)) {
        snprintf(err, cap, "cache dir must be a local path");
        return false;
    }
    // Absolute and normalized (string work only).
    if (!path_full(raw, s->dir, sizeof(s->dir))) {
        snprintf(err, cap, "cache dir path too long");
        return false;
    }
    u32 len = (u32)strlen(s->dir);
    while (len > PATH_ROOT_MAX && is_sep(s->dir[len - 1])) s->dir[--len] = 0;
    if (len <= PATH_ROOT_MAX) {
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
    const DiskKind kind = disk_kind(s->dir);
    if (kind == DK_FILE || kind == DK_LINK) {
        snprintf(err, cap, "%s: invalid cache directory", s->dir);
        s->dir[0] = 0;
        return false;
    }
    const bool has_sentinel = kind == DK_DIR && dir_has_cache_sentinel(s->dir);
    if (!has_sentinel && !dir_is_empty_or_cache_only(s->dir)) {
        snprintf(err, cap, "%s: not a simpbuild cache directory", s->dir);
        s->dir[0] = 0;
        return false;
    }
    static const char* subs[] = { "", "m", "r", "o", "tc", "log" };
    for (const char* sub : subs) {
        char p[PATH_CAP];
        store_path(s, p, sizeof(p), sub);
        if (!p[0]) {
            snprintf(err, cap, "cache dir path too long");
            s->dir[0] = 0;
            return false;
        }
        if (disk_kind(p) == DK_LINK) {
            snprintf(err, cap, "%s: reparse point refused", p);
            s->dir[0] = 0;
            return false;
        }
        if (!disk_create_private_dir(p)) {
            const char* what = "can't create the folder";
#ifndef _WIN32
            if (disk_kind(p) == DK_DIR) what = "belongs to another user, or everybody can write to it";
#endif
            snprintf(err, cap, "%s: %s", p, what);
            s->dir[0] = 0;
            return false;
        }
    }
    if (!has_sentinel) {
        char sp[PATH_CAP];
        store_path(s, sp, sizeof(sp), CACHE_SENTINEL_NAME);
        if (!sp[0] || !disk_write_atomic(sp, CACHE_SENTINEL_MAGIC, (u32)(sizeof(CACHE_SENTINEL_MAGIC) - 1), err, cap)) {
            s->dir[0] = 0;
            return false;
        }
    }
    char cl[64];
    if (!env_get("SIMPBUILD_CLONE", cl, sizeof(cl)) || strcmp(cl, "0") != 0) {
        char sp[PATH_CAP];
        store_path(s, sp, sizeof(sp), CACHE_SENTINEL_NAME);
        if (sp[0]) s->clone_cluster = disk_clone_unit(sp);
    }
    char mode[128];
    if (env_get("SIMPBUILD_STORE", mode, sizeof(mode))) s->modes = store_modes_parse(mode);
    s->zlevel = 3;
    if (env_get("SIMPBUILD_ZLEVEL", mode, sizeof(mode)) && atoi(mode) > 0 && atoi(mode) <= 19) s->zlevel = atoi(mode);
    s->max_bytes = 20 * GiB;
    char ms[64];
    u64 v = 0;
    if (env_get("SIMPBUILD_MAX_SIZE", ms, sizeof(ms)) && parse_size(ms, &v) && v > 0) s->max_bytes = v;
    return true;
}

void store_path(const Store* s, char* out, u32 cap, const char* sub) {
    if (!cap) return;
    u32 dl = (u32)strlen(s->dir);
    bool sep = dl && is_sep(s->dir[dl - 1]);
    int n = (sub && *sub) ? snprintf(out, cap, "%s%s%s", s->dir, sep ? "" : SB_SEP, sub) : snprintf(out, cap, "%s", s->dir);
    if (n < 0 || n >= (int)cap) out[0] = 0;
}

// ---- clear -----------------------------------------------------------------------------------------------------

bool store_clear(Store* s, char* err, u32 cap) {
    if (err && cap) err[0] = 0;
    if (!s || strlen(s->dir) <= PATH_ROOT_MAX || path_is_network(s->dir) || path_is_device(s->dir)) {
        snprintf(err, cap, "invalid cache directory");
        return false;
    }
    if (disk_kind(s->dir) != DK_DIR || !dir_has_cache_sentinel(s->dir)) {
        snprintf(err, cap, "%s: not a simpbuild cache directory", s->dir);
        return false;
    }
    bool ok = true;
    static const char* subs[] = { "m", "r", "o", "tc" };
    for (const char* sub : subs) {
        char p[PATH_CAP];
        store_path(s, p, sizeof(p), sub);
        if (!p[0]) {
            ok = false;
            continue;
        }
        if (disk_kind(p) == DK_LINK) {
            ok = false;
            if (err && cap && !err[0]) snprintf(err, cap, "%s: reparse point refused", p);
            continue;
        }
        if (!disk_delete_tree(p, false)) {
            ok = false;
            if (err && cap && !err[0]) snprintf(err, cap, "%s: some files couldn't be deleted (in use?)", p);
        }
        disk_create_private_dir(p);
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
