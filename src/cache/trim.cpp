// Trim: least recently used results first (by .obj last-write time), old manifests, orphan temp files.
#include "cache/blob.h"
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
static bool handle_tmp(TrimWalk* t, const char* full, const DiskEntry* e) {
    if (!name_ends_with(e->name, ".tmp")) return false;
    if (t->now > e->mtime && t->now - e->mtime > TMP_MAX_AGE && disk_delete_hard(full))
        t->freed = add_sat(t->freed, e->size);
    else
        t->other_bytes = add_sat(t->other_bytes, e->size);
    return true;
}

static bool in_its_folder(const char* sub, const char* hex) {
    const char want[3] = {hex[0], hex[1], 0};
    return path_same(sub, want);
}

// "<64 hex>.obj" / ".out" in the subdirectory named by its first two hex digits.
static bool parse_result_name(const char* sub, const char* a, Digest* id, u8* kind) {
    if (strlen(a) != 68) return false;
    if (path_same(a + 64, ".obj")) *kind = K_OBJ;
    else if (path_same(a + 64, ".out")) *kind = K_OUT;
    else return false;
    if (!digest_parse(a, id)) return false;
    char hex[65];
    digest_hex(*id, hex);
    return in_its_folder(sub, hex) && memcmp(hex, a, 64) == 0;  // lowercase, as written (else the rebuilt path wouldn't match)
}

// "<64 lowercase hex>" in the subdirectory named by its first two hex digits.
static bool parse_manifest_name(const char* sub, const char* a) {
    Digest id;
    if (strlen(a) != 64 || !digest_parse(a, &id) || digest_is_zero(id)) return false;
    char hex[65];
    digest_hex(id, hex);
    return in_its_folder(sub, hex) && memcmp(hex, a, 64) == 0;
}

static void result_cb(void* user, const char* sub, const char* full, const DiskEntry* e) {
    TrimWalk* t = (TrimWalk*)user;
    if (handle_tmp(t, full, e)) return;
    TrimFile f;
    if (!parse_result_name(sub, e->name, &f.id, &f.kind)) {
        t->other_bytes = add_sat(t->other_bytes, e->size);
        return;
    }
    f.mtime = e->mtime;
    f.size = e->size;
    if (!vec_push(&t->files, f)) t->other_bytes = add_sat(t->other_bytes, f.size);
}

static void manifest_cb(void* user, const char* sub, const char* full, const DiskEntry* e) {
    TrimWalk* t = (TrimWalk*)user;
    if (handle_tmp(t, full, e)) return;
    if (parse_manifest_name(sub, e->name) && t->now > e->mtime && t->now - e->mtime > MANIFEST_MAX_AGE &&
        disk_delete_hard(full))
        t->freed = add_sat(t->freed, e->size);
    else
        t->other_bytes = add_sat(t->other_bytes, e->size);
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
    digest_hex(id, hex);
    snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s%s", hex, hex, ext);
    store_path(s, p, sizeof(p), sub);
    return p[0] && disk_delete_hard(p);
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

u64 store_trim(Store* s, u64 target_bytes) {
    return s->modes & SM_BLOBS ? blob_trim(s, target_bytes, 0) : trim_impl(s, target_bytes, 0);
}

u64 store_freeze(Store* s, u64 idle_ms, u32* count) {
    blob_convert(s);
    return blob_freeze(s, idle_ms, 0, count);
}

void store_before_compile(Store* s, const char* obj) {
    u64 links = 0;
    if ((s->modes & (SM_LINK | SM_SYMLINK)) && disk_links(obj, &links)) disk_delete(obj);
}

void store_maybe_trim(Store* s) {
    if (g_trim_one_in > 1 && rand_u64() % g_trim_one_in != 0) return;
    char folded[PATH_CAP];
    const u32 n = (u32)strlen(s->dir);
    if (n == 0 || n >= sizeof(folded)) return;
    for (u32 i = 0; i <= n; i++) folded[i] = path_fold(s->dir[i]);
    const Digest d = digest_of(folded, n);
    if (digest_is_zero(d)) return;
    char hex[65];
    digest_hex(d, hex);
    char name[64];
    snprintf(name, sizeof(name), "simpbuild-trim-%.16s", hex);
    void* lock = named_lock(name, 0);
    if (!lock) return;
    if (s->modes & SM_BLOBS) {
        blob_freeze(s, 3600 * 1000, 250, nullptr);
        blob_trim(s, s->max_bytes / 10 * 9, s->max_bytes);
    } else {
        trim_impl(s, s->max_bytes / 10 * 9, s->max_bytes);
    }
    named_unlock(lock);
}

}   // namespace sb
