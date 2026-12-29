// File identity (DESIGN.md §2): content hash under the root, H(path, size, mtime) elsewhere; memoized and thread-safe.
#include "os/os.h"
#include "os/internal.h"
#include "os/disk.h"
#include "zc/posix.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sb {

static constexpr u32 ID_TORN = 8;   // internal: modified while being read (always maps to ID_TOO_NEW)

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

// Content identity: one open, one info query, one read (+ a last-write recheck after it).
static bool read_whole(const char* path, Vec<char>* data, u32* fl, u64* mtime);

static bool identify_content(const char* path, Digest* out, u32* fl, u64* mtime) {
    Vec<char> data = {};
    bool ok = read_whole(path, &data, fl, mtime);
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

#ifdef _WIN32

static u64 ft64(const FILETIME& f) { return (u64)f.dwHighDateTime << 32 | f.dwLowDateTime; }

static bool read_whole(const char* path, Vec<char>* data, u32* fl, u64* mtime) {
    wchar_t w[WPATH_CAP];
    if (!os_wide(path, w, WPATH_CAP)) return false;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    bool ok = GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
              handle_read_all(h, (u64)info.nFileSizeHigh << 32 | info.nFileSizeLow, data);
    if (ok) {
        *mtime = ft64(info.ftLastWriteTime);
        FILETIME after;
        // Written while we read: the content may be torn. Never store anything built from it.
        if (!GetFileTime(h, nullptr, nullptr, &after) || ft64(after) != *mtime) *fl |= ID_TORN;
    }
    CloseHandle(h);
    return ok;
}

// Size and last-write time of a file; adds to the hash what else the system knows about it (nothing here).
static bool stat_identity(const char* path, Hasher*, u64* size, u64* mtime) {
    bool dir = false;
    return disk_stat(path, mtime, size, &dir) && !dir;
}

#else

static bool read_whole(const char* path, Vec<char>* data, u32* fl, u64* mtime) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st, after;
    const bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                    handle_read_all((void*)(intptr_t)fd, (u64)st.st_size, data);
    if (ok) {
        *mtime = os_filetime(posix_mtime(st));
        // Written while we read: the content may be torn. Never store anything built from it.
        if (fstat(fd, &after) != 0 || os_filetime(posix_mtime(after)) != *mtime || after.st_size != st.st_size)
            *fl |= ID_TORN;
    }
    close(fd);
    return ok;
}

// Package managers and `cp -p` set any last-write time they like; the inode change time is the system's own. It goes
// into the hash, and the later one of the two is what "modified as the compile started" looks at.
static bool stat_identity(const char* path, Hasher* hs, u64* size, u64* mtime) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    const u64 m = os_filetime(posix_mtime(st)), c = os_filetime(posix_ctime(st));
    hasher_u64(hs, m);
    hasher_u64(hs, c);
    *size = (u64)st.st_size;
    *mtime = m > c ? m : c;
    return true;
}

#endif

static bool identify_stat(const char* path, const char* folded_path, Digest* out, u64* mtime) {
    u64 size = 0;
    Hasher hs;
    hasher_begin(&hs);
    hasher_bytes(&hs, "s", 1);
    const bool ok = stat_identity(path, &hs, &size, mtime);
    hasher_str(&hs, folded_path);
    hasher_u64(&hs, size);
    hasher_u64(&hs, *mtime);
    *out = hasher_end(&hs);
    return ok && !digest_is_zero(*out);
}

static u64 next_probe(u64 h) { return hash64(&h, sizeof(h)); }

static bool normalize_key(const char* path, char* norm, char* key, u32* out_klen) {
    const u32 n = path ? (u32)strlen(path) : 0;
    if (n == 0 || n >= PATH_CAP) return false;
    memcpy(norm, path, n + 1);
    path_normalize(norm);
    u32 klen = 0;
    for (;; klen++) {
        key[klen] = path_fold(norm[klen]);
        if (!norm[klen]) break;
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
    if (!c || !normalize_key(path, norm, key, &klen)) return;
    mkey[0] = '\x01';
    memcpy(mkey + 1, key, klen + 1);
    rw_lock(&c->lock);
    invalidate_mkey(c, key);
    invalidate_mkey(c, mkey);
    rw_unlock(&c->lock);
}

void id_invalidate_under(IdCtx* c, const char* dir) {
    if (!c || !dir || !dir[0]) return;
    rw_lock(&c->lock);
    for (u32 i = 0; i < c->valid.count; i++) {
        if (!c->valid.data[i]) continue;
        const char* mp = strpool_get(&c->paths, c->path_off.data[i]);
        if (mp && mp[0] == '\x01') mp++;
        if (mp && path_under(mp, dir, nullptr)) c->valid.data[i] = 0;
    }
    rw_unlock(&c->lock);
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
    if (!normalize_key(path, norm, key, &klen)) return false;

    const bool under_root = c->root && path_under(norm, c->root, nullptr);
    const bool use_content = force_content || under_root;
    // Memo key: folded path, prefixed with '\x01' when content-hashing a path outside root
    // so it never collides with a stat-only entry for the same path.
    char mkey[PATH_CAP + 2];
    if (use_content && !under_root) {
        mkey[0] = '\x01';
        memcpy(mkey + 1, key, klen + 1);
    } else {
        memcpy(mkey, key, klen + 1);
    }

    const u64 h0 = hash64_str(mkey);
    rw_lock_shared(&c->lock);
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
                rw_unlock_shared(&c->lock);
                return ok;
            }
            break;
        }
        h = next_probe(h);
    }
    rw_unlock_shared(&c->lock);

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

    rw_lock(&c->lock);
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
    rw_unlock(&c->lock);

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
