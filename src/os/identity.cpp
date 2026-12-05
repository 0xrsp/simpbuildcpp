// File identity (DESIGN.md §2): content hash under the root, H(path, size, mtime) elsewhere; memoized per process.
#include "os/os.h"
#include "os/internal.h"
#include <windows.h>

namespace sb {

void id_init(IdCtx* c, const char* root, u64 not_after) {
    *c = {};
    c->root = root && root[0] ? root : nullptr;
    c->not_after = not_after;
    strpool_init(&c->paths);
}

void id_free(IdCtx* c) {
    hm_free(&c->memo);
    vec_free(&c->ids);
    vec_free(&c->flags);
    vec_free(&c->ok);
    vec_free(&c->path_off);
    strpool_free(&c->paths);
}

// "__DATE__", "__TIME__", "__TIMESTAMP__" anywhere in the text (comments and strings included: conservative).
static bool has_time_macro(const char* p, u32 n) {
    const char* end = p + n;
    while (p + 8 <= end) {
        const char* u = (const char*)memchr(p, '_', (size_t)(end - p - 7));
        if (!u) return false;
        if (u[1] == '_') {
            const u32 rest = (u32)(end - u);
            if (!memcmp(u + 2, "DATE__", 6) || !memcmp(u + 2, "TIME__", 6) ||
                (rest >= 13 && !memcmp(u + 2, "TIMESTAMP__", 11)))
                return true;
        }
        p = u + 1;
    }
    return false;
}

static u64 ft64(const FILETIME& f) { return (u64)f.dwHighDateTime << 32 | f.dwLowDateTime; }

// Content identity: one open, one info query, one read (+ a last-write recheck after it).
static bool identify_content(const char* path, Digest* out, u32* fl, u64* mtime) {
    wchar_t w[WPATH_CAP];
    if (!os_wide(path, w, WPATH_CAP)) return false;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    Vec<char> data = {};
    bool ok = GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
              handle_read_all(h, (u64)info.nFileSizeHigh << 32 | info.nFileSizeLow, &data);
    if (ok) {
        *mtime = ft64(info.ftLastWriteTime);
        FILETIME after;
        // Written while we read: the content may be torn. Never store anything built from it.
        if (!GetFileTime(h, nullptr, nullptr, &after) || ft64(after) != *mtime) *fl |= ID_TOO_NEW;
    }
    CloseHandle(h);
    if (ok) {
        Hasher hs;
        hasher_begin(&hs);
        hasher_bytes(&hs, "c", 1);
        hasher_bytes(&hs, data.data, data.count);
        *out = hasher_end(&hs);
        *fl |= ID_CONTENT;
        if (has_time_macro(data.data, data.count)) *fl |= ID_TIME_MACRO;
        ok = !digest_is_zero(*out);
    }
    vec_free(&data);
    return ok;
}

static bool identify_stat(const char* path, const char* lower_path, Digest* out, u64* mtime) {
    u64 size = 0;
    bool dir = false;
    if (!os_stat(path, mtime, &size, &dir) || dir) return false;
    Hasher hs;
    hasher_begin(&hs);
    hasher_bytes(&hs, "s", 1);
    hasher_str(&hs, lower_path);
    hasher_u64(&hs, size);
    hasher_u64(&hs, *mtime);
    *out = hasher_end(&hs);
    return !digest_is_zero(*out);
}

static u64 next_probe(u64 h) { return hash64(&h, sizeof(h)); }

static bool file_identity_impl(IdCtx* c, const char* path, bool force_content, Digest* out, u32* flags) {
    *out = {};
    if (flags) *flags = 0;
    const u32 n = path ? (u32)strlen(path) : 0;
    if (n == 0 || n >= PATH_CAP) return false;
    char norm[PATH_CAP], key[PATH_CAP];
    memcpy(norm, path, n + 1);
    path_normalize(norm);
    u32 klen = 0;
    for (;; klen++) {
        char ch = norm[klen];
        key[klen] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
        if (!ch) break;
    }

    const bool under_root = c->root && path_under(norm, c->root, nullptr);
    const bool use_content = force_content || under_root;
    // Memo key: lower-cased path, prefixed with '\x01' when content-hashing a path outside root
    // so it never collides with a stat-only entry for the same path.
    char mkey[PATH_CAP + 2];
    if (use_content && !under_root) {
        mkey[0] = '\x01';
        memcpy(mkey + 1, key, klen + 1);
    } else {
        memcpy(mkey, key, klen + 1);
    }

    // Memo: hash64(mkey) -> entry; on a collision with another path, probe the next derived key.
    u64 h = hash64_str(mkey);
    bool memo_ok = false;
    for (u32 probe = 0; probe < 16; probe++) {
        u32 idx;
        if (!hm_get(&c->memo, h, &idx)) {
            memo_ok = true;
            break;
        }
        if (idx < c->path_off.count && strcmp(strpool_get(&c->paths, c->path_off.data[idx]), mkey) == 0) {
            *out = c->ids.data[idx];
            if (flags) *flags = c->flags.data[idx];
            return c->ok.data[idx] != 0;
        }
        h = next_probe(h);
    }

    u32 fl = 0;
    u64 mtime = 0;
    bool ok = use_content ? identify_content(norm, out, &fl, &mtime) : identify_stat(norm, key, out, &mtime);
    if (ok && c->not_after && mtime >= c->not_after) fl |= ID_TOO_NEW;
    if (!ok) {
        *out = {};
        fl = 0;
    }
    if (flags) *flags = fl;

    if (memo_ok) {
        const u32 idx = c->ids.count;
        const u32 need = idx + 1;
        if (vec_reserve(&c->ids, need) && vec_reserve(&c->flags, need) && vec_reserve(&c->ok, need) &&
            vec_reserve(&c->path_off, need)) {
            const u32 off = strpool_add(&c->paths, mkey);
            if (off && hm_put(&c->memo, h, idx)) {
                vec_push(&c->ids, *out);
                vec_push(&c->flags, fl);
                vec_push(&c->ok, (u8)(ok ? 1 : 0));
                vec_push(&c->path_off, off);
            }
        }
    }
    return ok;
}

bool file_identity(IdCtx* c, const char* path, Digest* out, u32* flags) {
    return file_identity_impl(c, path, false, out, flags);
}

bool file_identity_content(IdCtx* c, const char* path, Digest* out, u32* flags) {
    return file_identity_impl(c, path, true, out, flags);
}

}   // namespace sb
