// Trim: least recently used results first (by .obj last-write time), old manifests, orphan temp files.
#include "cache/store_impl.h"
#include "os/os.h"
#include "zc/rand.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

u32 g_trim_one_in = 200;

namespace {
constexpr u64 TMP_MAX_AGE = 3600ull * 1000 * FT_PER_MS;               // 1 hour
constexpr u64 MANIFEST_MAX_AGE = 30ull * 24 * 3600 * 1000 * FT_PER_MS;  // 30 days

u64 add_sat(u64 a, u64 b) { return a > ~0ull - b ? ~0ull : a + b; }
u64 sub_sat(u64 a, u64 b) { return a > b ? a - b : 0; }

enum : u8 { K_OBJ = 1, K_OUT = 2 };

struct TrimFile {
    Digest id;
    u64 mtime;
    u64 size;
    u8 kind;
};

struct TrimItem {
    Digest id;
    u64 mtime;      // the .obj's (the .out's for an orphan .out)
    u64 bytes;
    u8 kinds;
};

struct TrimWalk {
    Vec<TrimFile> files;
    u64 other_bytes;    // manifests, foreign files, young temp files
    u64 freed;
    u64 now;
};
}   // namespace

// Old temp files from crashed writers: deleted (true). Young ones are counted.
static bool handle_tmp(TrimWalk* t, const wchar_t* full, const WIN32_FIND_DATAW* fd) {
    if (!name_ends_with(fd->cFileName, L".tmp")) return false;
    u64 size = fd_size(fd), mt = fd_mtime(fd);
    if (t->now > mt && t->now - mt > TMP_MAX_AGE && delete_file_w(full)) t->freed = add_sat(t->freed, size);
    else t->other_bytes = add_sat(t->other_bytes, size);
    return true;
}

// "<64 hex>.obj" / ".out" in the subdirectory named by its first two hex digits.
static bool parse_result_name(const wchar_t* sub, const wchar_t* name, Digest* id, u8* kind) {
    char a[72];
    u32 i = 0;
    for (; name[i]; i++) {
        if (i >= 68 || name[i] >= 128) return false;
        a[i] = (char)name[i];
    }
    if (i != 68) return false;
    a[i] = 0;
    if (_stricmp(a + 64, ".obj") == 0) *kind = K_OBJ;
    else if (_stricmp(a + 64, ".out") == 0) *kind = K_OUT;
    else return false;
    if (!digest_parse(a, id)) return false;
    char hex[65];
    digest_hex(*id, hex);
    return sub[0] && sub[1] && !sub[2] && (wchar_t)hex[0] == (sub[0] | 0x20) && (wchar_t)hex[1] == (sub[1] | 0x20) &&
           memcmp(hex, a, 64) == 0;     // lowercase, as written (else the rebuilt path wouldn't match)
}

// "<64 lowercase hex>" in the subdirectory named by its first two hex digits.
static bool parse_manifest_name(const wchar_t* sub, const wchar_t* name) {
    char a[65];
    u32 i = 0;
    for (; name[i]; i++) {
        if (i >= 64 || name[i] >= 128) return false;
        a[i] = (char)name[i];
    }
    if (i != 64) return false;
    a[64] = 0;
    Digest id;
    if (!digest_parse(a, &id) || digest_is_zero(id)) return false;
    char hex[65];
    digest_hex(id, hex);
    return sub[0] && sub[1] && !sub[2] && (wchar_t)hex[0] == (sub[0] | 0x20) && (wchar_t)hex[1] == (sub[1] | 0x20) &&
           memcmp(hex, a, 64) == 0;
}

static void result_cb(void* user, const wchar_t* sub, const wchar_t* full, const WIN32_FIND_DATAW* fd) {
    TrimWalk* t = (TrimWalk*)user;
    if (handle_tmp(t, full, fd)) return;
    TrimFile f;
    if (!parse_result_name(sub, fd->cFileName, &f.id, &f.kind)) {
        t->other_bytes = add_sat(t->other_bytes, fd_size(fd));
        return;
    }
    f.mtime = fd_mtime(fd);
    f.size = fd_size(fd);
    if (!vec_push(&t->files, f)) t->other_bytes = add_sat(t->other_bytes, f.size);
}

static void manifest_cb(void* user, const wchar_t* sub, const wchar_t* full, const WIN32_FIND_DATAW* fd) {
    TrimWalk* t = (TrimWalk*)user;
    if (handle_tmp(t, full, fd)) return;
    u64 size = fd_size(fd), mt = fd_mtime(fd);
    if (parse_manifest_name(sub, fd->cFileName) && t->now > mt && t->now - mt > MANIFEST_MAX_AGE &&
        delete_file_w(full))
        t->freed = add_sat(t->freed, size);
    else
        t->other_bytes = add_sat(t->other_bytes, size);
}

static int cmp_file(const void* a, const void* b) {
    const TrimFile* x = (const TrimFile*)a;
    const TrimFile* y = (const TrimFile*)b;
    int c = memcmp(x->id.b, y->id.b, 32);
    return c ? c : (int)x->kind - (int)y->kind;
}

static int cmp_item(const void* a, const void* b) {
    u64 x = ((const TrimItem*)a)->mtime, y = ((const TrimItem*)b)->mtime;
    return x < y ? -1 : x > y ? 1 : 0;
}

static bool delete_result_file(const Store* s, const Digest& id, const char* ext) {
    char hex[65], sub[96], p[PATH_CAP];
    wchar_t w[WCAP];
    digest_hex(id, hex);
    snprintf(sub, sizeof(sub), "r\\%.2s\\%s%s", hex, hex, ext);
    store_path(s, p, sizeof(p), sub);
    return p[0] && to_wide(p, w) && delete_file_w(w);
}

// Walks r\ and m\ (removing old temp files and old manifests on the way). Then, unless the total is <= only_over
// (0 = always), deletes results oldest first until the total is <= target. Returns bytes freed.
static u64 trim_impl(Store* s, u64 target, u64 only_over) {
    TrimWalk t = {};
    t.now = now_filetime();
    char p[PATH_CAP];
    store_path(s, p, sizeof(p), "r");
    if (p[0]) walk_two_levels(p, result_cb, &t);
    store_path(s, p, sizeof(p), "m");
    if (p[0]) walk_two_levels(p, manifest_cb, &t);

    // Pair .obj / .out by result id.
    Vec<TrimItem> items = {};
    if (t.files.count) qsort(t.files.data, t.files.count, sizeof(TrimFile), cmp_file);
    u64 total = t.other_bytes;
    for (u32 i = 0; i < t.files.count;) {
        TrimItem it = {};
        it.id = t.files.data[i].id;
        for (; i < t.files.count && digest_eq(t.files.data[i].id, it.id); i++) {
            const TrimFile& f = t.files.data[i];
            it.bytes = add_sat(it.bytes, f.size);
            if (f.kind == K_OBJ || !(it.kinds & K_OBJ)) it.mtime = f.mtime;
            it.kinds |= f.kind;
        }
        total = add_sat(total, it.bytes);
        if (!vec_push(&items, it)) total = ~0ull >> 1;      // out of memory: don't trust the total, delete what we have
    }
    vec_free(&t.files);

    if (!only_over || total > only_over) {
        if (items.count) qsort(items.data, items.count, sizeof(TrimItem), cmp_item);
        for (u32 i = 0; i < items.count && total > target; i++) {
            const TrimItem& it = items.data[i];
            // The .obj first: without it the pair is a miss, so a half-deleted pair is never "complete".
            if ((it.kinds & K_OBJ) && !delete_result_file(s, it.id, ".obj")) continue;
            if (!delete_result_file(s, it.id, ".out") && !(it.kinds & K_OBJ)) continue;
            total = sub_sat(total, it.bytes);
            t.freed = add_sat(t.freed, it.bytes);
        }
    }
    vec_free(&items);
    return t.freed;
}

u64 store_trim(Store* s, u64 target_bytes) { return trim_impl(s, target_bytes, 0); }

void store_maybe_trim(Store* s) {
    if (g_trim_one_in > 1 && rand_u64() % g_trim_one_in != 0) return;
    char lower[PATH_CAP];
    const u32 n = (u32)strlen(s->dir);
    if (n == 0 || n >= sizeof(lower)) return;
    for (u32 i = 0; i <= n; i++) {
        const char c = s->dir[i];
        lower[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    const Digest d = digest_of(lower, n);
    if (digest_is_zero(d)) return;
    char hex[65];
    digest_hex(d, hex);
    wchar_t name[64];
    swprintf(name, ARRAY_COUNT(name), L"Local\\simpbuild-trim-%.16hs", hex);
    void* sd = nullptr;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, FALSE };
    if (os_owner_sd(&sd)) sa.lpSecurityDescriptor = sd;
    HANDLE m = CreateMutexW(sd ? &sa : nullptr, FALSE, name);
    os_free_sd(sd);
    if (!m) return;
    DWORD w = WaitForSingleObject(m, 0);
    if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) {
        trim_impl(s, s->max_bytes / 10 * 9, s->max_bytes);
        ReleaseMutex(m);
    }
    CloseHandle(m);
}

}   // namespace sb
