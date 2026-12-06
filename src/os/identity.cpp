// File identity (DESIGN.md §2): content hash under the root, H(path, size, mtime) elsewhere; memoized and thread-safe.
#include "os/os.h"
#include "os/internal.h"
#include <windows.h>

namespace sb {

static_assert(sizeof(SRWLOCK) == sizeof(void*), "SRWLOCK must fit in IdCtx::lock");

static constexpr u32 ID_TORN = 8;   // internal: modified while being read (always maps to ID_TOO_NEW)

static SRWLOCK* id_lock(IdCtx* c) { return (SRWLOCK*)&c->lock; }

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
    vec_free(&c->mtimes);
    vec_free(&c->ok);
    vec_free(&c->valid);
    vec_free(&c->path_off);
    strpool_free(&c->paths);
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
        if (!GetFileTime(h, nullptr, nullptr, &after) || ft64(after) != *mtime) *fl |= ID_TORN;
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

static bool normalize_lower_key(const char* path, char* norm, char* key, u32* out_klen) {
    const u32 n = path ? (u32)strlen(path) : 0;
    if (n == 0 || n >= PATH_CAP) return false;
    memcpy(norm, path, n + 1);
    path_normalize(norm);
    u32 klen = 0;
    for (;; klen++) {
        char ch = norm[klen];
        key[klen] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
        if (!ch) break;
    }
    *out_klen = klen;
    return true;
}

static void invalidate_mkey(IdCtx* c, const char* mkey) {
    u64 h = hash64_str(mkey);
    for (u32 probe = 0; probe < 16; probe++) {
        u32 idx;
        if (!hm_get(&c->memo, h, &idx)) return;
        if (idx < c->path_off.count && strcmp(strpool_get(&c->paths, c->path_off.data[idx]), mkey) == 0) {
            c->valid.data[idx] = 0;
            return;
        }
        h = next_probe(h);
    }
}

void id_invalidate(IdCtx* c, const char* path) {
    char norm[PATH_CAP], key[PATH_CAP], mkey[PATH_CAP + 2];
    u32 klen = 0;
    if (!c || !normalize_lower_key(path, norm, key, &klen)) return;
    mkey[0] = '\x01';
    memcpy(mkey + 1, key, klen + 1);
    AcquireSRWLockExclusive(id_lock(c));
    invalidate_mkey(c, key);
    invalidate_mkey(c, mkey);
    ReleaseSRWLockExclusive(id_lock(c));
}

void id_invalidate_under(IdCtx* c, const char* dir) {
    if (!c || !dir || !dir[0]) return;
    AcquireSRWLockExclusive(id_lock(c));
    for (u32 i = 0; i < c->valid.count; i++) {
        if (!c->valid.data[i]) continue;
        const char* mp = strpool_get(&c->paths, c->path_off.data[i]);
        if (mp && mp[0] == '\x01') mp++;
        if (mp && path_under(mp, dir, nullptr)) c->valid.data[i] = 0;
    }
    ReleaseSRWLockExclusive(id_lock(c));
}

static u32 effective_flags(u32 base_fl, u64 mtime, u64 not_after) {
    u32 fl = base_fl & (ID_CONTENT | ID_TIME_MACRO);
    if ((base_fl & ID_TORN) || (not_after && mtime >= not_after)) fl |= ID_TOO_NEW;
    return fl;
}

bool file_identity_at(IdCtx* c, const char* path, bool force_content, u64 not_after, Digest* out, u32* flags) {
    *out = {};
    if (flags) *flags = 0;
    char norm[PATH_CAP], key[PATH_CAP];
    u32 klen = 0;
    if (!normalize_lower_key(path, norm, key, &klen)) return false;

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

    const u64 h0 = hash64_str(mkey);
    AcquireSRWLockShared(id_lock(c));
    u64 h = h0;
    for (u32 probe = 0; probe < 16; probe++) {
        u32 idx;
        if (!hm_get(&c->memo, h, &idx)) break;
        if (idx < c->path_off.count && strcmp(strpool_get(&c->paths, c->path_off.data[idx]), mkey) == 0) {
            if (c->valid.data[idx]) {
                bool ok = c->ok.data[idx] != 0;
                if (ok) {
                    *out = c->ids.data[idx];
                    if (flags) *flags = effective_flags(c->flags.data[idx], c->mtimes.data[idx], not_after);
                }
                ReleaseSRWLockShared(id_lock(c));
                return ok;
            }
            break;
        }
        h = next_probe(h);
    }
    ReleaseSRWLockShared(id_lock(c));

    // Perform file I/O and hashing without holding any lock so worker threads run in parallel.
    Digest d = {};
    u32 fl = 0;
    u64 mtime = 0;
    bool ok = use_content ? identify_content(norm, &d, &fl, &mtime) : identify_stat(norm, key, &d, &mtime);
    if (!ok) {
        d = {};
        fl = 0;
        mtime = 0;
    }

    AcquireSRWLockExclusive(id_lock(c));
    h = h0;
    for (u32 probe = 0; probe < 16; probe++) {
        u32 idx;
        if (!hm_get(&c->memo, h, &idx)) {
            const u32 new_idx = c->ids.count;
            const u32 need = new_idx + 1;
            if (vec_reserve(&c->ids, need) && vec_reserve(&c->flags, need) && vec_reserve(&c->mtimes, need) &&
                vec_reserve(&c->ok, need) && vec_reserve(&c->valid, need) && vec_reserve(&c->path_off, need)) {
                const u32 off = strpool_add(&c->paths, mkey);
                if (off != 0xFFFFFFFFu && hm_put(&c->memo, h, new_idx)) {
                    c->ids.data[new_idx] = d;
                    c->flags.data[new_idx] = fl;
                    c->mtimes.data[new_idx] = mtime;
                    c->ok.data[new_idx] = ok ? 1 : 0;
                    c->valid.data[new_idx] = 1;
                    c->path_off.data[new_idx] = off;
                    c->ids.count = c->flags.count = c->mtimes.count = c->ok.count = c->valid.count =
                        c->path_off.count = need;
                }
            }
            break;
        }
        if (idx < c->path_off.count && strcmp(strpool_get(&c->paths, c->path_off.data[idx]), mkey) == 0) {
            if (!c->valid.data[idx]) {
                c->ids.data[idx] = d;
                c->flags.data[idx] = fl;
                c->mtimes.data[idx] = mtime;
                c->ok.data[idx] = ok ? 1 : 0;
                c->valid.data[idx] = 1;
            } else {
                // Another worker populated this entry concurrently; use the stored identity for consistency.
                ok = c->ok.data[idx] != 0;
                d = c->ids.data[idx];
                fl = c->flags.data[idx];
                mtime = c->mtimes.data[idx];
            }
            break;
        }
        h = next_probe(h);
    }
    ReleaseSRWLockExclusive(id_lock(c));

    if (ok) {
        *out = d;
        if (flags) *flags = effective_flags(fl, mtime, not_after);
    }
    return ok;
}

bool file_identity(IdCtx* c, const char* path, Digest* out, u32* flags) {
    return file_identity_at(c, path, false, c->not_after, out, flags);
}

bool file_identity_content(IdCtx* c, const char* path, Digest* out, u32* flags) {
    return file_identity_at(c, path, true, c->not_after, out, flags);
}

}   // namespace sb
