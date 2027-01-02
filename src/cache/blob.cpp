#include "cache/blob.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/rand.h"
#include "zc/str.h"
#include "zstd.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {
constexpr u32 ZSTD_FRAME = 0xFD2FB528u;
constexpr u64 BLOB_MAX = 1024ull * 1024 * 1024;
constexpr u64 TMP_AGE = 3600ull * 1000 * FT_PER_MS;
constexpr u64 MANIFEST_AGE = 30ull * 24 * 3600 * 1000 * FT_PER_MS;

struct ModeName {
    const char* name;
    u32 bits;
};
constexpr ModeName MODE_NAMES[] = {
    {"dedupe", SM_BLOBS | SM_DEDUPE}, {"link", SM_BLOBS | SM_LINK}, {"symlink", SM_BLOBS | SM_SYMLINK},
    {"zall", SM_BLOBS | SM_ZALL},     {"zidle", SM_BLOBS | SM_ZIDLE}, {"ztext", SM_ZTEXT},
};

struct RefItem {
    Digest result, blob;
    u64 mtime, size;
};
struct BlobItem {
    Digest name;
    u64 bytes, mtime;
    u32 refs;
    bool linked, raw, packed;
};
struct BlobWalk {
    Vec<RefItem> refs;
    Vec<BlobItem> blobs;
    u64 total, freed, now;
};
}   // namespace

u32 store_modes_parse(const char* s) {
    u32 bits = 0;
    while (s && *s) {
        const size_t n = strcspn(s, "+,");
        for (const ModeName& m : MODE_NAMES)
            if (strlen(m.name) == n && memcmp(s, m.name, n) == 0) bits |= m.bits;
        s += n;
        if (*s) s++;
    }
    if (!DISK_CAN_LINK) bits &= ~(u32)(SM_LINK | SM_SYMLINK | SM_ZIDLE);
    if (!(bits & SM_LINK)) bits &= ~(u32)SM_ZIDLE;
    return bits;
}

bool text_pack(const char* data, u32 len, int level, Vec<char>* out) {
    const size_t bound = ZSTD_compressBound(len);
    if (bound > 0x7FFFFFFF || !vec_reserve(out, out->count + (u32)bound)) return false;
    const size_t n = ZSTD_compress(out->data + out->count, bound, data, len, level);
    if (ZSTD_isError(n)) return false;
    out->count += (u32)n;
    return true;
}

bool text_is_packed(const char* data, u32 len) {
    u32 m = 0;
    if (len < 4) return false;
    memcpy(&m, data, 4);
    return m == ZSTD_FRAME;
}

char* text_unpack(const char* data, u32 len, u64 max, u32* out_len) {
    const unsigned long long n = ZSTD_getFrameContentSize(data, len);
    if (n == ZSTD_CONTENTSIZE_UNKNOWN || n == ZSTD_CONTENTSIZE_ERROR || n > max || n > 0xFFFFFFFEull) return nullptr;
    char* p = (char*)malloc((size_t)n + 1);
    if (!p) return nullptr;
    const size_t got = ZSTD_decompress(p, (size_t)n, data, len);
    if (ZSTD_isError(got) || got != n) {
        free(p);
        return nullptr;
    }
    p[n] = 0;
    *out_len = (u32)n;
    return p;
}

static bool blob_path(const Store* s, const Digest& name, const char* ext, char* out) {
    char hex[65], sub[96];
    digest_hex(name, hex);
    snprintf(sub, sizeof(sub), "o" SB_SEP "%.2s" SB_SEP "%s%s", hex, hex, ext);
    store_path(s, out, PATH_CAP, sub);
    return out[0] != 0;
}

static bool write_temp(const char* target, const void* data, u64 len, u64 mtime, bool read_only, u32* code) {
    char tmp[PATH_CAP];
    void* h = disk_create_temp(target, tmp, code);
    if (h == DISK_NONE) return false;
    bool ok = !len || file_write_all(h, data, (u32)len);
    if (!ok) *code = disk_error();
    if (ok && mtime) disk_touch(h, mtime);
    if (ok && read_only) disk_read_only(h);
    if (!ok) disk_close(h);
    else ok = disk_move_temp(h, tmp, target, code);
    if (!ok) disk_delete(tmp);
    return ok;
}

static bool pack_blob(Store* s, const char* raw, const char* packed) {
    u32 len = 0, code = 0;
    u64 mtime = 0;
    bool dir = false;
    if (!disk_stat(raw, &mtime, nullptr, &dir)) return false;
    char* data = disk_read_all(raw, BLOB_MAX, &len);
    Vec<char> z = {};
    const bool ok = data && text_pack(data, len, s->zlevel, &z) && write_temp(packed, z.data, z.count, mtime, false, &code);
    free(data);
    vec_free(&z);
    return ok;
}

static bool give(Store* s, const char* raw, const char* dest, u32* code) {
    if ((s->modes & SM_LINK) && s->may_link) return disk_link_over(raw, dest, false, code);
    return disk_link_over(raw, dest, true, code);
}

static bool may_share(const Store* s) { return s->may_link && (s->modes & (SM_LINK | SM_SYMLINK)); }

bool blob_put(Store* s, const Digest& result, const char* obj, Digest* digest, u64* size, u32* code) {
    void* h = disk_open_shared(obj, DISK_READ, code);
    if (h == DISK_NONE) return false;
    u64 hint = 0;
    disk_size(h, &hint);
    bool ok = hash_handle(h, hint, digest, size, code);
    disk_close(h);
    if (!ok) return false;
    char raw[PATH_CAP], packed[PATH_CAP];
    const Digest& name = (s->modes & SM_DEDUPE) ? *digest : result;
    if (!blob_path(s, name, ".obj", raw) || !blob_path(s, name, ".zst", packed)) {
        *code = DISK_TOO_LONG;
        return false;
    }
    if (s->modes & SM_ZALL) return disk_kind(packed) == DK_FILE || pack_blob(s, obj, packed);

    void* have = disk_open_shared(raw, DISK_READ, code);
    bool same = false;
    if (have != DISK_NONE) {
        Digest d;
        u64 n = 0;
        same = hash_handle(have, *size, &d, &n, code) && n == *size && digest_eq(d, *digest);
        disk_close(have);
    }
    if (same) {
        if (may_share(s)) give(s, raw, obj, code);
        return true;
    }
    if (may_share(s) && (s->modes & SM_LINK)) {
        u32 link_code = 0;
        if (disk_make_read_only(obj) && disk_link_over(obj, raw, false, &link_code)) {
            disk_delete(packed);
            return true;
        }
    }
    u32 len = 0;
    char* data = disk_read_all(obj, BLOB_MAX, &len);
    ok = data && len == *size && write_temp(raw, data, len, 0, may_share(s), code);
    free(data);
    if (ok && may_share(s)) give(s, raw, obj, code);
    return ok;
}

static bool thaw(Store* s, const char* raw, const char* packed, const Digest& want, u64 want_size, const char* dest,
                 u32* code) {
    u32 zlen = 0, len = 0;
    u64 mtime = 0;
    bool dir = false;
    if (!disk_stat(packed, &mtime, nullptr, &dir)) return false;
    char* z = disk_read_all(packed, BLOB_MAX, &zlen);
    char* data = z && text_is_packed(z, zlen) ? text_unpack(z, zlen, want_size, &len) : nullptr;
    free(z);
    bool ok = data && len == want_size && digest_eq(digest_of(data, len), want);
    if (ok && (s->modes & SM_ZALL)) {
        ok = write_temp(dest, data, len, 0, false, code);
    } else if (ok) {
        ok = write_temp(raw, data, len, mtime, true, code);
        if (ok) disk_delete(packed);
    }
    free(data);
    return ok;
}

static bool adopt_old(Store* s, const Digest& result, const char* raw, const Digest& want, u64 want_size) {
    char hex[65], sub[96], old[PATH_CAP];
    digest_hex(result, hex);
    snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s.obj", hex, hex);
    store_path(s, old, sizeof(old), sub);
    u32 len = 0, code = 0;
    char* data = old[0] ? disk_read_all(old, BLOB_MAX, &len) : nullptr;
    const bool ok = data && len == want_size && digest_eq(digest_of(data, len), want) &&
                    write_temp(raw, data, len, 0, true, &code);
    free(data);
    if (ok) disk_delete(old);
    return ok;
}

bool blob_get(Store* s, const Digest& result, const Digest& want, u64 want_size, const char* dest, u32* code) {
    char raw[PATH_CAP], packed[PATH_CAP];
    const Digest& name = (s->modes & SM_DEDUPE) ? want : result;
    *code = 0;
    if (!blob_path(s, name, ".obj", raw) || !blob_path(s, name, ".zst", packed)) return false;
    for (u32 attempt = 0; attempt < 3; attempt++) {
        u32 c = 0;
        void* h = disk_open_shared(raw, DISK_READ, &c);
        if (h == DISK_NONE) {
            if (!disk_gone(c)) {
                *code = c;
                return false;
            }
            if (disk_kind(packed) == DK_FILE) {
                if (thaw(s, raw, packed, want, want_size, dest, code)) {
                    if (s->modes & SM_ZALL) return true;
                    continue;
                }
                if (disk_kind(packed) != DK_MISSING) return false;
                continue;
            }
            if (!adopt_old(s, result, raw, want, want_size) && disk_kind(raw) == DK_MISSING) return false;
            continue;
        }
        Digest d;
        u64 n = 0;
        if (may_share(s)) {
            const bool good = hash_handle(h, want_size, &d, &n, code) && n == want_size && digest_eq(d, want);
            disk_close(h);
            if (!good) {
                disk_delete(raw);
                return false;
            }
            u32 link_code = 0;
            if (give(s, raw, dest, &link_code)) return true;
            if (disk_gone(link_code)) continue;
            h = disk_open_shared(raw, DISK_READ, &c);
            if (h == DISK_NONE) continue;
        }
        char tmp[PATH_CAP];
        void* t = DISK_NONE;
        const bool copied = copy_to_temp(h, want_size, 0, dest, tmp, &t, &d, &n, code);
        disk_close(h);
        if (!copied) return false;
        if (n != want_size || !digest_eq(d, want)) {
            disk_close(t);
            disk_delete(tmp);
            return false;
        }
        disk_touch(t, now_filetime());
        if (disk_move_temp(t, tmp, dest, code)) return true;
        disk_delete(tmp);
        return false;
    }
    return false;
}

static bool name_digest(const char* name, const char* ext, Digest* d) {
    return strlen(name) == 64 + strlen(ext) && strcmp(name + 64, ext) == 0 && digest_parse(name, d);
}

static bool old_temp(BlobWalk* w, const char* full, const DiskEntry* e) {
    if (!name_ends_with(e->name, ".tmp")) return false;
    if (w->now > e->mtime && w->now - e->mtime > TMP_AGE && disk_delete_hard(full)) w->freed += e->size;
    else w->total += e->size;
    return true;
}

static void walk_results(void* user, const char*, const char* full, const DiskEntry* e) {
    BlobWalk* w = (BlobWalk*)user;
    if (old_temp(w, full, e)) return;
    w->total += e->size;
    RefItem r = {};
    if (name_digest(e->name, ".out", &r.result)) {
        r.mtime = e->mtime;
        r.size = e->size;
        vec_push(&w->refs, r);
    }
}

static void walk_manifests(void* user, const char*, const char* full, const DiskEntry* e) {
    BlobWalk* w = (BlobWalk*)user;
    if (old_temp(w, full, e)) return;
    Digest d;
    if (name_digest(e->name, "", &d) && w->now > e->mtime && w->now - e->mtime > MANIFEST_AGE && disk_delete_hard(full))
        w->freed += e->size;
    else
        w->total += e->size;
}

static void walk_blobs(void* user, const char*, const char* full, const DiskEntry* e) {
    BlobWalk* w = (BlobWalk*)user;
    if (old_temp(w, full, e)) return;
    BlobItem b = {};
    b.raw = name_digest(e->name, ".obj", &b.name);
    b.packed = !b.raw && name_digest(e->name, ".zst", &b.name);
    b.linked = e->links > 1;
    b.bytes = b.linked ? 0 : e->size;
    b.mtime = e->mtime;
    w->total += b.bytes;
    if (b.raw || b.packed) vec_push(&w->blobs, b);
}

static int by_name(const void* a, const void* b) {
    return memcmp(((const BlobItem*)a)->name.b, ((const BlobItem*)b)->name.b, 32);
}
static int by_age(const void* a, const void* b) {
    const u64 x = ((const RefItem*)a)->mtime, y = ((const RefItem*)b)->mtime;
    return x < y ? -1 : x > y;
}

static BlobItem* find_blob(BlobWalk* w, const Digest& d) {
    BlobItem k = {};
    k.name = d;
    return w->blobs.count ? (BlobItem*)bsearch(&k, w->blobs.data, w->blobs.count, sizeof(BlobItem), by_name) : nullptr;
}

static void drop_blob(Store* s, BlobWalk* w, BlobItem* b) {
    char p[PATH_CAP];
    if (b->raw && blob_path(s, b->name, ".obj", p)) disk_delete_hard(p);
    if (b->packed && blob_path(s, b->name, ".zst", p)) disk_delete_hard(p);
    w->total = w->total > b->bytes ? w->total - b->bytes : 0;
    w->freed += b->bytes;
    b->bytes = 0;
}

u64 blob_trim(Store* s, u64 target, u64 only_over) {
    BlobWalk w = {};
    w.now = now_filetime();
    char p[PATH_CAP];
    store_path(s, p, sizeof(p), "r");
    walk_two_levels(p, walk_results, &w);
    store_path(s, p, sizeof(p), "m");
    walk_two_levels(p, walk_manifests, &w);
    store_path(s, p, sizeof(p), "o");
    walk_two_levels(p, walk_blobs, &w);
    if (w.total > target && (!only_over || w.total > only_over)) {
        if (w.blobs.count) qsort(w.blobs.data, w.blobs.count, sizeof(BlobItem), by_name);
        u32 uniq = 0;
        for (u32 i = 0; i < w.blobs.count; i++) {
            BlobItem& b = w.blobs.data[i];
            if (uniq && digest_eq(w.blobs.data[uniq - 1].name, b.name)) {
                BlobItem& a = w.blobs.data[uniq - 1];
                a.bytes += b.bytes;
                a.raw |= b.raw;
                a.packed |= b.packed;
                a.linked |= b.linked;
            } else {
                w.blobs.data[uniq++] = b;
            }
        }
        w.blobs.count = uniq;
        for (u32 i = 0; i < w.refs.count; i++) {
            RefItem& r = w.refs.data[i];
            r.blob = r.result;
            char head[192];
            u64 size = 0;
            Digest d;
            u32 off = 0;
            if ((s->modes & SM_DEDUPE) && blob_path(s, r.result, "", p)) {
                char hex[65], sub[96];
                digest_hex(r.result, hex);
                snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s.out", hex, hex);
                store_path(s, p, sizeof(p), sub);
                const u32 n = file_read_head(p, head, sizeof(head));
                if (n != ~0u && parse_out_header(head, n, &size, &d, &off)) r.blob = d;
            }
            if (BlobItem* b = find_blob(&w, r.blob)) b->refs++;
        }
        for (u32 i = 0; i < w.blobs.count; i++) {
            BlobItem* b = &w.blobs.data[i];
            if (!b->refs && !b->linked && w.now > b->mtime && w.now - b->mtime > TMP_AGE) drop_blob(s, &w, b);
        }
        if (w.refs.count) qsort(w.refs.data, w.refs.count, sizeof(RefItem), by_age);
        for (u32 i = 0; i < w.refs.count && w.total > target; i++) {
            const RefItem& r = w.refs.data[i];
            BlobItem* b = find_blob(&w, r.blob);
            if (b && b->linked) continue;
            char hex[65], sub[96];
            digest_hex(r.result, hex);
            snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s.obj", hex, hex);
            store_path(s, p, sizeof(p), sub);
            u64 old_size = 0, t = 0;
            bool dir = false;
            if (disk_stat(p, &t, &old_size, &dir) && disk_delete_hard(p)) {
                w.total -= old_size < w.total ? old_size : w.total;
                w.freed += old_size;
            }
            memcpy(p + strlen(p) - 4, ".out", 4);
            if (!disk_delete_hard(p)) continue;
            w.total -= r.size < w.total ? r.size : w.total;
            w.freed += r.size;
            if (b && b->refs && --b->refs == 0) drop_blob(s, &w, b);
        }
    }
    vec_free(&w.refs);
    vec_free(&w.blobs);
    return w.freed;
}

namespace {
struct Freeze {
    Store* s;
    u64 now, idle, deadline_ms, saved;
    u32 count;
};
}   // namespace

static void freeze_one(void* user, const char*, const char* full, const DiskEntry* e) {
    Freeze* f = (Freeze*)user;
    Digest d;
    if (f->deadline_ms && now_ms() > f->deadline_ms) return;
    if (e->links != 1 || !name_digest(e->name, ".obj", &d)) return;
    if (f->now < e->changed || f->now - e->changed < f->idle) return;
    char packed[PATH_CAP];
    if (!blob_path(f->s, d, ".zst", packed) || !pack_blob(f->s, full, packed)) return;
    u64 links = 0, t = 0, z = 0;
    bool dir = false;
    if (!disk_links(full, &links) || links != 1) {
        disk_delete(packed);
        return;
    }
    disk_delete_hard(full);
    if (disk_stat(packed, &t, &z, &dir) && z < e->size) f->saved += e->size - z;
    f->count++;
}

static void convert_result(void* user, const char*, const char* full, const DiskEntry* e) {
    Store* s = (Store*)user;
    Digest result, content;
    if (!name_digest(e->name, ".out", &result)) return;
    u32 len = 0, off = 0, code = 0;
    u64 size = 0;
    char* out = disk_read_all(full, 64 * 1024 * 1024, &len);
    if (out && parse_out_header(out, len, &size, &content, &off)) {
        char old[PATH_CAP], raw[PATH_CAP], packed[PATH_CAP];
        const Digest& name = (s->modes & SM_DEDUPE) ? content : result;
        str_copy(old, sizeof(old), full);
        memcpy(old + strlen(old) - 4, ".obj", 4);
        if (disk_kind(old) == DK_FILE && blob_path(s, name, ".obj", raw) && blob_path(s, name, ".zst", packed)) {
            const bool have = disk_kind(raw) == DK_FILE || disk_kind(packed) == DK_FILE;
            if (have || (disk_make_read_only(old) && disk_link_over(old, raw, false, &code))) disk_delete(old);
        }
        if ((s->modes & SM_ZTEXT) && len > off && !text_is_packed(out + off, len - off)) {
            Vec<char> body = {};
            if (vec_append(&body, out, off) && text_pack(out + off, len - off, s->zlevel, &body))
                write_temp(full, body.data, body.count, e->mtime, false, &code);
            vec_free(&body);
        }
    }
    free(out);
}

static void convert_manifest(void* user, const char*, const char* full, const DiskEntry* e) {
    Store* s = (Store*)user;
    Digest d;
    if (!(s->modes & SM_ZTEXT) || !name_digest(e->name, "", &d)) return;
    u32 len = 0, code = 0;
    char* data = disk_read_all(full, 4 * 1024 * 1024, &len);
    Vec<char> z = {};
    if (data && len && !text_is_packed(data, len) && text_pack(data, len, s->zlevel, &z))
        write_temp(full, z.data, z.count, e->mtime, false, &code);
    vec_free(&z);
    free(data);
}

void blob_convert(Store* s) {
    if (!(s->modes & SM_BLOBS) || !DISK_CAN_LINK) return;
    char p[PATH_CAP];
    store_path(s, p, sizeof(p), "r");
    walk_two_levels(p, convert_result, s);
    store_path(s, p, sizeof(p), "m");
    walk_two_levels(p, convert_manifest, s);
}

u64 blob_freeze(Store* s, u64 idle_ms, u64 budget_ms, u32* count) {
    if (!(s->modes & SM_ZIDLE)) return 0;
    Freeze f = {s, now_filetime(), idle_ms * FT_PER_MS, budget_ms ? now_ms() + budget_ms : 0, 0, 0};
    char p[PATH_CAP];
    store_path(s, p, sizeof(p), "o");
    walk_two_levels(p, freeze_one, &f);
    if (count) *count = f.count;
    return f.saved;
}

}   // namespace sb
