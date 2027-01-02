// Results: r\<hh>\<result hex>.out + .obj. The .out starts with a store header line
//     simpbuild-result 1 <obj size> <obj sha256 hex>
// followed by the caller's text, so a get verifies the object it copies (a torn / mismatched / corrupted .obj is a
// miss, never a wrong object). On ReFS, Btrfs, XFS... (clone_cluster > 0), objects are Copy-on-Write
// block-cloned (disk_clone) and SHA-256 verified from the cloned handle; otherwise (or cross-volume) copied with
// our own read / hash / write loop. Every share mode is used on the cached file (a concurrent rename-over or trim
// works) and a fresh mtime is set on the destination (Ninja sees it as new).
#include "cache/blob.h"
#include "zc/fileio.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {
constexpr u32 OUT_MAX_BYTES = 64 * 1024 * 1024;
constexpr u64 OBJ_MAX_BYTES = 1024ull * 1024 * 1024;
constexpr u32 COPY_BUF = 1024 * 1024;
constexpr u32 STACK_COPY_BUF = 64 * 1024;
constexpr char OUT_MAGIC[] = "simpbuild-result 1 ";
}   // namespace

static bool result_paths(const Store* s, const Digest& r, char* obj, char* out) {
    char hex[65], sub[96];
    digest_hex(r, hex);
    snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s.obj", hex, hex);
    store_path(s, obj, PATH_CAP, sub);
    snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s.out", hex, hex);
    store_path(s, out, PATH_CAP, sub);
    return obj[0] && out[0];
}

bool hash_handle(void* h, u64 size_hint, Digest* digest, u64* size, u32* code) {
    if (!disk_rewind(h)) {
        *code = disk_error();
        return false;
    }
    u8 stack_buf[STACK_COPY_BUF];
    u32 chunk = STACK_COPY_BUF;
    u8* heap_buf = nullptr;
    u8* buf = stack_buf;
    if (size_hint > STACK_COPY_BUF) {
        chunk = size_hint < COPY_BUF ? (u32)size_hint : COPY_BUF;
        heap_buf = (u8*)malloc(chunk);
        if (heap_buf) {
            buf = heap_buf;
        } else {
            chunk = STACK_COPY_BUF;
        }
    }
    Hasher hs;
    hasher_begin(&hs);
    u64 total = 0;
    bool ok = true;
    while (ok) {
        u32 got = 0;
        if (!disk_read(h, buf, chunk, &got)) {
            *code = disk_error();
            ok = false;
            break;
        }
        if (!got) break;
        if (got > OBJ_MAX_BYTES - total) {
            *code = DISK_TOO_LARGE;
            ok = false;
            break;
        }
        hasher_bytes(&hs, buf, got);
        total += got;
    }
    free(heap_buf);
    Digest d = hasher_end(&hs);
    if (ok && digest_is_zero(d)) {
        *code = DISK_FAILED;     // BCrypt failed
        ok = false;
    }
    if (!ok) return false;
    *digest = d;
    *size = total;
    return true;
}

// Copies (or block-clones) `src` into a new temp file next to target8, hashing it. The temp file's handle is returned
// open in *keep_open so the caller can rename without re-opening.
bool copy_to_temp(void* src, u64 size_hint, u32 clone_cluster, const char* target8, char* tmp8,
                         void** keep_open, Digest* digest, u64* size, u32* code) {
    *keep_open = DISK_NONE;
    void* t = disk_create_temp(target8, tmp8, code);
    if (t == DISK_NONE) return false;
    if (clone_cluster > 0 && size_hint > 0 && size_hint <= OBJ_MAX_BYTES) {
        u64 actual = 0;
        if (disk_size(src, &actual) && actual > 0 && actual <= OBJ_MAX_BYTES) {
            if (disk_clone(src, actual, clone_cluster, t) && hash_handle(t, actual, digest, size, code) &&
                *size == actual) {
                *keep_open = t;
                return true;
            }
            if (!disk_truncate(t) || !disk_rewind(src)) {
                *code = disk_error();
                disk_close(t);
                disk_delete(tmp8);
                return false;
            }
        }
    }
    u8 stack_buf[STACK_COPY_BUF];
    u32 chunk = STACK_COPY_BUF;
    u8* heap_buf = nullptr;
    u8* buf = stack_buf;
    bool ok = true;
    if (size_hint > STACK_COPY_BUF) {
        chunk = size_hint < COPY_BUF ? (u32)size_hint : COPY_BUF;
        heap_buf = (u8*)malloc(chunk);
        if (heap_buf) {
            buf = heap_buf;
        } else {
            chunk = STACK_COPY_BUF;
        }
    }
    Hasher h;
    hasher_begin(&h);
    u64 total = 0;
    while (ok) {
        u32 got = 0;
        if (!disk_read(src, buf, chunk, &got)) {
            *code = disk_error();
            ok = false;
            break;
        }
        if (!got) break;
        if (got > OBJ_MAX_BYTES - total) {
            *code = DISK_TOO_LARGE;
            ok = false;
            break;
        }
        hasher_bytes(&h, buf, got);
        if (!file_write_all(t, buf, got)) {
            *code = disk_error();
            ok = false;
            break;
        }
        total += got;
    }
    free(heap_buf);
    Digest d = hasher_end(&h);
    if (ok && digest_is_zero(d)) {
        *code = DISK_FAILED;     // BCrypt failed
        ok = false;
    }
    if (!ok) {
        disk_close(t);
        disk_delete(tmp8);
        return false;
    }
    *keep_open = t;
    *digest = d;
    *size = total;
    return true;
}

static bool put_modes(Store* s, const Digest& result, const char* obj_path, const char* out8, const void* text,
                      u32 text_len, char* err, u32 cap) {
    Digest d;
    u64 size = 0;
    u32 code = 0;
    if (!blob_put(s, result, obj_path, &d, &size, &code)) {
        set_err(err, cap, obj_path, code);
        return false;
    }
    char head[128], hex[65];
    digest_hex(d, hex);
    const int hn = snprintf(head, sizeof(head), "%s%llu %s\n", OUT_MAGIC, (unsigned long long)size, hex);
    Vec<char> body = {};
    bool ok = vec_append(&body, head, (u32)hn);
    if (ok && (s->modes & SM_ZTEXT) && text_len) ok = text_pack((const char*)text, text_len, s->zlevel, &body);
    else if (ok && text_len) ok = vec_append(&body, (const char*)text, text_len);
    if (ok) ok = disk_write_atomic(out8, body.data, body.count, err, cap);
    vec_free(&body);
    return ok;
}

bool store_result_put(Store* s, const Digest& result, const char* obj_path, const void* text, u32 text_len, char* err,
                      u32 cap) {
    if (err && cap) err[0] = 0;
    char obj8[PATH_CAP], out8[PATH_CAP], tmp8[PATH_CAP];
    u32 code = 0;
    if (!result_paths(s, result, obj8, out8)) {
        set_err(err, cap, s->dir, DISK_TOO_LONG);
        return false;
    }
    if (s->modes) return put_modes(s, result, obj_path, out8, text, text_len, err, cap);
    void* src = disk_open_shared(obj_path, DISK_READ, &code);
    if (src == DISK_NONE) {
        set_err(err, cap, obj_path, code);
        return false;
    }
    // Object into a temp file first (hash known), then the .out, then the object renamed in: an .obj that exists
    // always has its .out.
    u64 src_hint = 0;
    if (!disk_size(src, &src_hint) || !src_hint) src_hint = COPY_BUF;
    Digest d;
    u64 size = 0;
    void* htmp = DISK_NONE;
    bool ok = copy_to_temp(src, src_hint, s->clone_cluster, obj8, tmp8, &htmp, &d, &size, &code);
    disk_close(src);
    if (!ok) {
        set_err(err, cap, obj8, code);
        return false;
    }
    char head[128], hex[65];
    digest_hex(d, hex);
    int hn = snprintf(head, sizeof(head), "%s%llu %s\n", OUT_MAGIC, (unsigned long long)size, hex);
    u64 total = (hn > 0 && (u32)hn < sizeof(head)) ? (u64)hn + text_len : (u64)OUT_MAX_BYTES + 1;
    char* body = total <= OUT_MAX_BYTES ? (char*)malloc((size_t)total) : nullptr;
    if (!body) {
        disk_close(htmp);
        disk_delete(tmp8);
        snprintf(err, cap, "%s: output too large", out8);
        return false;
    }
    memcpy(body, head, (size_t)hn);
    if (text_len) memcpy(body + hn, text, text_len);
    ok = disk_write_atomic(out8, body, (u32)total, err, cap);
    free(body);
    if (ok) {
        ok = disk_move_temp(htmp, tmp8, obj8, &code);
        htmp = DISK_NONE;
        if (!ok) set_err(err, cap, obj8, code);
    }
    if (htmp != DISK_NONE) disk_close(htmp);
    if (!ok) disk_delete(tmp8);
    return ok;
}

// "simpbuild-result 1 <size> <64 hex>\n" -> size, digest, offset of the text.
bool parse_out_header(const char* data, u32 len, u64* size, Digest* d, u32* text_off) {
    const u32 m = sizeof(OUT_MAGIC) - 1;
    if (len < m || memcmp(data, OUT_MAGIC, m) != 0) return false;
    u32 i = m;
    u64 v = 0;
    u32 digits = 0;
    while (i < len && data[i] >= '0' && data[i] <= '9' && digits < 19) {
        v = v * 10 + (u64)(data[i] - '0');
        i++;
        digits++;
    }
    if (!digits || i + 1 + 64 + 1 > len || data[i] != ' ' || data[i + 65] != '\n') return false;
    char hex[65];
    memcpy(hex, data + i + 1, 64);
    hex[64] = 0;
    if (!digest_parse(hex, d) || digest_is_zero(*d)) return false;
    *size = v;
    *text_off = i + 66;
    return true;
}

static bool get_modes(Store* s, const Digest& result, const char* dest, const char* out8, Vec<char>* text, char* err,
                      u32 cap) {
    u32 len = 0, off = 0, code = 0;
    u64 size = 0;
    Digest want;
    char* out = disk_read_all(out8, OUT_MAX_BYTES, &len);
    bool ok = out && parse_out_header(out, len, &size, &want, &off) && size <= OBJ_MAX_BYTES;
    if (ok && text_is_packed(out + off, len - off)) {
        u32 n = 0;
        char* plain = text_unpack(out + off, len - off, OUT_MAX_BYTES, &n);
        free(out);
        out = plain;
        off = 0;
        len = n;
        ok = plain != nullptr;
    }
    text->count = 0;
    ok = ok && vec_append(text, out + off, len - off);
    free(out);
    if (!ok) return false;
    if (!blob_get(s, result, want, size, dest, &code)) {
        text->count = 0;
        if (text->data) text->data[0] = 0;
        if (code) set_err(err, cap, dest, code);
        return false;
    }
    void* h = disk_open_shared(out8, DISK_READ | DISK_TOUCH, &code);
    if (h != DISK_NONE) {
        disk_touch(h, now_filetime());
        disk_close(h);
    }
    return true;
}

bool store_result_get(Store* s, const Digest& result, const char* dest_obj, Vec<char>* text, char* err, u32 cap) {
    if (err && cap) err[0] = 0;
    char obj8[PATH_CAP], out8[PATH_CAP], tmp8[PATH_CAP];
    u32 code = 0;
    if (!result_paths(s, result, obj8, out8)) return false;
    if (s->modes) return get_modes(s, result, dest_obj, out8, text, err, cap);
    bool can_touch = true;
    void* src = disk_open_shared(obj8, DISK_READ | DISK_TOUCH, &code);
    if (src == DISK_NONE && disk_denied(code)) {    // read-only cache: no LRU touch
        can_touch = false;
        src = disk_open_shared(obj8, DISK_READ, &code);
    }
    if (src == DISK_NONE) {
        if (disk_gone(code)) return false;          // miss
        set_err(err, cap, obj8, code);
        return false;
    }
    // Anything wrong with the .out (absent, torn, foreign) or an object that doesn't match it: a miss.
    u32 len = 0;
    char* out = disk_read_all(out8, OUT_MAX_BYTES, &len);
    u64 want_size = 0;
    Digest want = {};
    u32 text_off = 0;
    u64 sz = 0;
    if (!out || !parse_out_header(out, len, &want_size, &want, &text_off) || !disk_size(src, &sz) ||
        sz > OBJ_MAX_BYTES || want_size > OBJ_MAX_BYTES || sz != want_size) {
        free(out);
        disk_close(src);
        return false;
    }
    Digest got;
    u64 got_size = 0;
    void* htmp = DISK_NONE;
    if (!copy_to_temp(src, want_size, s->clone_cluster, dest_obj, tmp8, &htmp, &got, &got_size, &code)) {
        free(out);
        disk_close(src);
        set_err(err, cap, dest_obj, code);
        return false;
    }
    if (got_size != want_size || !digest_eq(got, want)) {
        disk_close(htmp);
        disk_delete(tmp8);
        free(out);
        disk_close(src);
        return false;
    }
    // Prepare the output text before renaming tmp8 over dest_obj so OOM never leaves a half-applied hit.
    text->count = 0;
    if (!vec_append(text, out + text_off, len - text_off)) {
        disk_close(htmp);
        disk_delete(tmp8);
        free(out);
        disk_close(src);
        set_err(err, cap, dest_obj, DISK_NO_MEMORY);
        return false;
    }
    free(out);
    const u64 now = now_filetime();
    if (can_touch) disk_touch(src, now);
    disk_close(src);
    disk_touch(htmp, now);
    if (!disk_move_temp(htmp, tmp8, dest_obj, &code)) {
        disk_delete(tmp8);
        text->count = 0;
        if (text->data) text->data[0] = 0;
        set_err(err, cap, dest_obj, code);
        return false;
    }
    return true;
}

}   // namespace sb
