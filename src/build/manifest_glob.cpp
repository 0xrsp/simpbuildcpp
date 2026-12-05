// Globs for `src` / `pch-exclude` (DESIGN.md §10.2): `*` and `?` within a name, `**` = any depth, sorted results.
#include "build/manifest_internal.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

bool glob_has_wild(const char* s) { return strpbrk(s, "*?") != nullptr; }

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

// One segment: `*` = any run of characters, `?` = one character (both within the segment).
static bool seg_match(const char* p, u32 pn, const char* s, u32 sn) {
    u32 pi = 0, si = 0, star_p = ~0u, star_s = 0;
    while (si < sn) {
        if (pi < pn && (p[pi] == '?' || lower(p[pi]) == lower(s[si]))) {
            pi++, si++;
        } else if (pi < pn && p[pi] == '*') {
            star_p = pi++;
            star_s = si;
        } else if (star_p != ~0u) {
            pi = star_p + 1;
            si = ++star_s;
        } else {
            return false;
        }
    }
    while (pi < pn && p[pi] == '*') pi++;
    return pi == pn;
}

struct Seg {
    const char* s;
    u32 n;
};

static bool is_dstar(const Seg& s) { return s.n == 2 && s.s[0] == '*' && s.s[1] == '*'; }

static u32 split(const char* p, Seg* out, u32 cap) {
    u32 n = 0;
    while (*p) {
        while (*p == '\\') p++;
        if (!*p) break;
        const char* s = p;
        while (*p && *p != '\\') p++;
        const Seg seg = {s, (u32)(p - s)};
        if (n > 0 && is_dstar(seg) && is_dstar(out[n - 1])) continue;   // collapse adjacent **
        if (n == cap) return ~0u;
        out[n++] = seg;
    }
    return n;
}

// Iterative two-pointer segment matcher: O(np * ns) worst case, zero catastrophic backtracking on repeated `**`.
static bool match_segs(const Seg* p, u32 np, const Seg* s, u32 ns) {
    u32 pi = 0, si = 0, star_p = ~0u, star_s = 0;
    while (si < ns) {
        if (pi < np && is_dstar(p[pi])) {
            star_p = pi++;
            star_s = si;
        } else if (pi < np && seg_match(p[pi].s, p[pi].n, s[si].s, s[si].n)) {
            pi++, si++;
        } else if (star_p != ~0u) {
            pi = star_p + 1;
            si = ++star_s;
        } else {
            return false;
        }
    }
    while (pi < np && is_dstar(p[pi])) pi++;
    return pi == np;
}

constexpr u32 MAX_SEGS = 256;

bool glob_match(const char* pat, const char* path) {
    Seg* ps = (Seg*)malloc(sizeof(Seg) * MAX_SEGS * 2);
    if (!ps) return false;
    Seg* ss = ps + MAX_SEGS;
    const u32 np = split(pat, ps, MAX_SEGS), ns = split(path, ss, MAX_SEGS);
    const bool r = np != ~0u && ns != ~0u && match_segs(ps, np, ss, ns);
    free(ps);
    return r;
}

constexpr u32 MAX_WALK_DEPTH = 64;

struct VisitKey {
    const char* dir;
    u32 seg;
};

struct Walk {
    Arena* a;
    const Seg* segs;
    u32 nseg;
    Vec<const char*>* out;
    HashMap visited;
    Vec<VisitKey> visits;
    char* err;
    u32 cap;
    bool ok;
};

static u64 visit_hash(const char* dir, u32 seg) {
    char buf[PATH_CAP + 8];
    u32 i = 0;
    for (; dir[i] && i < PATH_CAP - 1; i++) buf[i] = lower(dir[i]);
    buf[i++] = 0;
    memcpy(buf + i, &seg, sizeof(seg));
    return hash64(buf, i + sizeof(seg));
}

// True when (dir, seg) was already visited; otherwise records it. Prevents exponential visits on repeated `**`.
static bool mark_visited(Walk* w, const char* dir, u32 seg) {
    const u64 h = visit_hash(dir, seg);
    for (u64 k = h;; k++) {
        if (k == HM_EMPTY) continue;
        u32 idx;
        if (!hm_get(&w->visited, k, &idx)) {
            const char* dup = arena_strdup(w->a, dir, strlen(dir));
            VisitKey* vk = dup ? vec_push(&w->visits) : nullptr;
            if (!vk || !hm_put(&w->visited, k, w->visits.count - 1)) {
                if (vk) w->visits.count--;
                snprintf(w->err, w->cap, "out of memory");
                w->ok = false;
                return true;
            }
            vk->dir = dup;
            vk->seg = seg;
            return false;
        }
        if (w->visits.data[idx].seg == seg && str_ieq(w->visits.data[idx].dir, dir)) return true;
    }
}

static bool join(Walk* w, char* out, const char* dir, const char* name, u32 n) {
    const u32 dl = (u32)strlen(dir);
    const bool sep = dl && dir[dl - 1] != '\\';
    if (dl + (sep ? 1 : 0) + n + 1 > PATH_CAP) {
        snprintf(w->err, w->cap, "path too long under %s", dir);
        w->ok = false;
        return false;
    }
    memcpy(out, dir, dl);
    u32 k = dl;
    if (sep) out[k++] = '\\';
    memcpy(out + k, name, n);
    out[k + n] = 0;
    return true;
}

static void add(Walk* w, const char* path) {
    const char* s = arena_strdup(w->a, path, strlen(path));
    if (!s || !vec_push(w->out, s)) {
        snprintf(w->err, w->cap, "out of memory");
        w->ok = false;
    }
}

// Calls fn(name, is_dir) for every entry of dir (no "." / ".."; directories that are reparse points are reported
// as files so `**` never follows a junction loop).
template <class F> static void list_dir(const char* dir, F fn) {
    char pat8[PATH_CAP];
    if (snprintf(pat8, sizeof(pat8), "%s\\*", dir) >= (int)sizeof(pat8)) return;
    wchar_t wpat[PATH_CAP + 16];
    if (!path_wide_long(pat8, wpat, ARRAY_COUNT(wpat))) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(wpat, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const wchar_t* n = fd.cFileName;
        if (n[0] == '.' && (n[1] == 0 || (n[1] == '.' && n[2] == 0))) continue;
        char name[PATH_CAP];
        if (!utf8_from_wide(name, sizeof(name), n)) continue;
        const DWORD at = fd.dwFileAttributes;
        const bool is_dir = (at & FILE_ATTRIBUTE_DIRECTORY) && !(at & FILE_ATTRIBUTE_REPARSE_POINT);
        if ((at & FILE_ATTRIBUTE_DIRECTORY) && !is_dir) continue;   // junction / symlinked dir: skipped
        fn(name, is_dir);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void walk(Walk* w, const char* dir, u32 i, u32 depth) {
    if (!w->ok || i >= w->nseg || depth > MAX_WALK_DEPTH) return;
    if (mark_visited(w, dir, i)) return;
    const Seg& seg = w->segs[i];
    const bool last = i + 1 == w->nseg;
    char sub[PATH_CAP];
    if (is_dstar(seg)) {
        if (last) {         // trailing `**`: every file below
            list_dir(dir, [&](const char* name, bool is_dir) {
                if (!w->ok || !join(w, sub, dir, name, (u32)strlen(name))) return;
                if (is_dir)
                    walk(w, sub, i, depth + 1);
                else
                    add(w, sub);
            });
            return;
        }
        walk(w, dir, i + 1, depth + 1);    // zero directories
        list_dir(dir, [&](const char* name, bool is_dir) {
            if (w->ok && is_dir && join(w, sub, dir, name, (u32)strlen(name))) walk(w, sub, i, depth + 1);
        });
        return;
    }
    bool wild = false;
    for (u32 k = 0; k < seg.n; k++)
        if (seg.s[k] == '*' || seg.s[k] == '?') wild = true;
    if (wild) {
        list_dir(dir, [&](const char* name, bool is_dir) {
            if (!w->ok || !seg_match(seg.s, seg.n, name, (u32)strlen(name))) return;
            if (!join(w, sub, dir, name, (u32)strlen(name))) return;
            if (last && !is_dir) add(w, sub);
            if (!last && is_dir) walk(w, sub, i + 1, depth + 1);
        });
        return;
    }
    if (!join(w, sub, dir, seg.s, seg.n)) return;
    if (last) {
        if (path_is_file(sub)) add(w, sub);
    } else if (path_is_dir(sub)) {
        walk(w, sub, i + 1, depth + 1);
    }
}

static int cmp_str(const void* a, const void* b) { return strcmp(*(const char* const*)a, *(const char* const*)b); }

bool glob_expand(Arena* a, const char* pat, Vec<const char*>* out, char* err, u32 cap) {
    Seg* segs = (Seg*)malloc(sizeof(Seg) * MAX_SEGS);
    if (!segs) return snprintf(err, cap, "out of memory"), false;
    const u32 n = split(pat, segs, MAX_SEGS);
    if (n == ~0u || n == 0) {
        free(segs);
        snprintf(err, cap, "bad glob %s", pat);
        return false;
    }
    // The literal prefix: "C:" / "\\srv\share" + the segments before the first wild one.
    u32 first_wild = 0;
    while (first_wild < n) {
        bool wild = false;
        for (u32 k = 0; k < segs[first_wild].n; k++)
            if (segs[first_wild].s[k] == '*' || segs[first_wild].s[k] == '?') wild = true;
        if (wild) break;
        first_wild++;
    }
    if (first_wild == 0 || first_wild == n) {     // no wildcard (or a pattern without a fixed root)
        free(segs);
        if (first_wild == n && path_is_file(pat)) {
            const char* s = arena_strdup(a, pat, strlen(pat));
            if (!s || !vec_push(out, s)) {
                snprintf(err, cap, "out of memory");
                return false;
            }
        }
        return true;
    }
    char dir[PATH_CAP];
    const u32 plen = (u32)(segs[first_wild].s - pat);
    if (plen >= sizeof(dir)) {
        free(segs);
        return snprintf(err, cap, "path too long: %s", pat), false;
    }
    memcpy(dir, pat, plen);
    dir[plen] = 0;
    if (plen > 3 && dir[plen - 1] == '\\') dir[plen - 1] = 0;     // keep "C:\"
    if (pat[0] == '\\' && pat[1] == '\\' && first_wild < 2) {         // "\\srv\*": no listable root
        free(segs);
        return true;
    }
    const u32 before = out->count;
    Walk w = {a, segs + first_wild, n - first_wild, out, {}, {}, err, cap, true};
    if (path_is_dir(dir)) walk(&w, dir, 0, 0);
    hm_free(&w.visited);
    vec_free(&w.visits);
    free(segs);
    if (!w.ok) return false;
    // Sorted and unique (`**/**` can find a file twice).
    const u32 cnt = out->count - before;
    qsort(out->data + before, cnt, sizeof(const char*), cmp_str);
    u32 k = before;
    for (u32 i = before; i < out->count; i++)
        if (k == before || strcmp(out->data[k - 1], out->data[i]) != 0) out->data[k++] = out->data[i];
    out->count = k;
    return true;
}

}   // namespace sb
