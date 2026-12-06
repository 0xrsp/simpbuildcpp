// Results: r\<hh>\<result hex>.out + .obj. The .out starts with a store header line
//     simpbuild-result 1 <obj size> <obj sha256 hex>
// followed by the caller's text, so a get verifies the object it copies (a torn / mismatched / corrupted .obj is a
// miss, never a wrong object). Objects are copied with our own read / hash / write loop: every share mode on the
// cached file (a concurrent rename-over or trim works) and a fresh mtime on the destination (Ninja sees it as new).
#include "cache/store_impl.h"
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
    snprintf(sub, sizeof(sub), "r\\%.2s\\%s.obj", hex, hex);
    store_path(s, obj, PATH_CAP, sub);
    snprintf(sub, sizeof(sub), "r\\%.2s\\%s.out", hex, hex);
    store_path(s, out, PATH_CAP, sub);
    return obj[0] && out[0];
}

// Copies the rest of `src` into a new temp file next to target8, hashing it. When `keep_open` is non-null, returns
// the open temp handle in *keep_open instead of closing it so the caller can rename without re-opening.
static bool copy_to_temp(HANDLE src, u64 size_hint, const char* target8, wchar_t* wtmp, HANDLE* keep_open,
                         Digest* digest, u64* size, u32* code) {
    if (keep_open) *keep_open = INVALID_HANDLE_VALUE;
    HANDLE t = create_temp(target8, wtmp, code);
    if (t == INVALID_HANDLE_VALUE) return false;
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
        DWORD got = 0;
        if (!ReadFile(src, buf, chunk, &got, nullptr)) {
            *code = GetLastError();
            ok = false;
            break;
        }
        if (!got) break;
        if (got > OBJ_MAX_BYTES - total) {
            *code = ERROR_FILE_TOO_LARGE;
            ok = false;
            break;
        }
        hasher_bytes(&h, buf, got);
        if (!file_write_all(t, buf, got)) {
            *code = GetLastError();
            ok = false;
            break;
        }
        total += got;
    }
    free(heap_buf);
    Digest d = hasher_end(&h);
    if (ok && digest_is_zero(d)) {
        *code = ERROR_INVALID_FUNCTION;     // BCrypt failed
        ok = false;
    }
    if (!ok) {
        CloseHandle(t);
        DeleteFileW(wtmp);
        return false;
    }
    if (keep_open) {
        *keep_open = t;
    } else if (!CloseHandle(t)) {
        *code = GetLastError();
        DeleteFileW(wtmp);
        return false;
    }
    *digest = d;
    *size = total;
    return true;
}

bool store_result_put(Store* s, const Digest& result, const char* obj_path, const void* text, u32 text_len, char* err,
                      u32 cap) {
    if (err && cap) err[0] = 0;
    char obj8[PATH_CAP], out8[PATH_CAP];
    wchar_t w[WCAP], wtmp[WCAP];
    u32 code = 0;
    if (!result_paths(s, result, obj8, out8)) {
        set_err(err, cap, s->dir, ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    if (!to_wide(obj_path, w)) {
        set_err(err, cap, obj_path, ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    HANDLE src = open_shared(w, GENERIC_READ, &code);
    if (src == INVALID_HANDLE_VALUE) {
        set_err(err, cap, obj_path, code);
        return false;
    }
    // Object into a temp file first (hash known), then the .out, then the object renamed in: an .obj that exists
    // always has its .out.
    LARGE_INTEGER src_sz = {};
    u64 src_hint = (GetFileSizeEx(src, &src_sz) && src_sz.QuadPart > 0) ? (u64)src_sz.QuadPart : COPY_BUF;
    Digest d;
    u64 size = 0;
    HANDLE htmp = INVALID_HANDLE_VALUE;
    bool ok = copy_to_temp(src, src_hint, obj8, wtmp, &htmp, &d, &size, &code);
    CloseHandle(src);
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
        CloseHandle(htmp);
        DeleteFileW(wtmp);
        snprintf(err, cap, "%s: output too large", out8);
        return false;
    }
    memcpy(body, head, (size_t)hn);
    if (text_len) memcpy(body + hn, text, text_len);
    ok = write_file_atomic(out8, body, (u32)total, err, cap);
    free(body);
    if (ok) {
        if (!to_wide(obj8, w)) {
            CloseHandle(htmp);
            ok = false;
            code = ERROR_FILENAME_EXCED_RANGE;
        } else {
            ok = close_and_move_temp(htmp, wtmp, w, &code);
            htmp = INVALID_HANDLE_VALUE;
        }
        if (!ok) set_err(err, cap, obj8, code);
    }
    if (htmp != INVALID_HANDLE_VALUE) CloseHandle(htmp);
    if (!ok) DeleteFileW(wtmp);
    return ok;
}

// "simpbuild-result 1 <size> <64 hex>\n" -> size, digest, offset of the text.
static bool parse_out_header(const char* data, u32 len, u64* size, Digest* d, u32* text_off) {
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

bool store_result_get(Store* s, const Digest& result, const char* dest_obj, Vec<char>* text, char* err, u32 cap) {
    if (err && cap) err[0] = 0;
    char obj8[PATH_CAP], out8[PATH_CAP];
    wchar_t wobj[WCAP], wdest[WCAP], wtmp[WCAP];
    u32 code = 0;
    if (!result_paths(s, result, obj8, out8) || !to_wide(obj8, wobj)) return false;
    if (!to_wide(dest_obj, wdest)) {
        set_err(err, cap, dest_obj, ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    bool can_touch = true;
    HANDLE src = open_shared(wobj, GENERIC_READ | FILE_WRITE_ATTRIBUTES, &code);
    if (src == INVALID_HANDLE_VALUE && code == ERROR_ACCESS_DENIED) {   // read-only cache: no LRU touch
        can_touch = false;
        src = open_shared(wobj, GENERIC_READ, &code);
    }
    if (src == INVALID_HANDLE_VALUE) {
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND || code == ERROR_DELETE_PENDING)
            return false;                                               // miss
        set_err(err, cap, obj8, code);
        return false;
    }
    // Anything wrong with the .out (absent, torn, foreign) or an object that doesn't match it: a miss.
    u32 len = 0;
    char* out = read_file_shared(out8, OUT_MAX_BYTES, &len);
    u64 want_size = 0;
    Digest want = {};
    u32 text_off = 0;
    LARGE_INTEGER sz = {};
    if (!out || !parse_out_header(out, len, &want_size, &want, &text_off) || !GetFileSizeEx(src, &sz) ||
        sz.QuadPart < 0 || (u64)sz.QuadPart > OBJ_MAX_BYTES || want_size > OBJ_MAX_BYTES ||
        (u64)sz.QuadPart != want_size) {
        free(out);
        CloseHandle(src);
        return false;
    }
    Digest got;
    u64 got_size = 0;
    HANDLE htmp = INVALID_HANDLE_VALUE;
    if (!copy_to_temp(src, want_size, dest_obj, wtmp, &htmp, &got, &got_size, &code)) {
        free(out);
        CloseHandle(src);
        set_err(err, cap, dest_obj, code);
        return false;
    }
    if (got_size != want_size || !digest_eq(got, want)) {
        CloseHandle(htmp);
        DeleteFileW(wtmp);
        free(out);
        CloseHandle(src);
        return false;
    }
    // Prepare the output text before renaming wtmp over dest_obj so OOM never leaves a half-applied hit.
    text->count = 0;
    if (!vec_append(text, out + text_off, len - text_off)) {
        CloseHandle(htmp);
        DeleteFileW(wtmp);
        free(out);
        CloseHandle(src);
        set_err(err, cap, dest_obj, ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    free(out);
    if (can_touch) {
        u64 now = now_filetime();
        FILETIME ft = { (DWORD)now, (DWORD)(now >> 32) };
        SetFileTime(src, nullptr, nullptr, &ft);
    }
    CloseHandle(src);
    if (!close_and_move_temp(htmp, wtmp, wdest, &code)) {
        DeleteFileW(wtmp);
        text->count = 0;
        if (text->data) text->data[0] = 0;
        set_err(err, cap, dest_obj, code);
        return false;
    }
    return true;
}

}   // namespace sb
