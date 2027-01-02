// Manifests: m\<hh>\<key1 hex>, text (format in store.h). Bounded parsing; anything off is a miss.
#include "cache/blob.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {
constexpr u32 MANIFEST_MAX_BYTES = 4 * 1024 * 1024;
constexpr u32 MANIFEST_MAX_ENTRIES = 16;
constexpr u32 MANIFEST_MAX_DEPS = 20000;
constexpr char MANIFEST_HEADER[] = "simpbuild-manifest 1";
}   // namespace

static bool manifest_path(const Store* s, const Digest& key1, char* out) {
    char hex[65], sub[80];
    digest_hex(key1, hex);
    snprintf(sub, sizeof(sub), "m" SB_SEP "%.2s" SB_SEP "%s", hex, hex);
    store_path(s, out, PATH_CAP, sub);
    return out[0] != 0;
}

void manifest_free(Manifest* m) {
    for (u32 i = 0; i < m->entries.count; i++) {
        ManifestEntry* e = &m->entries.data[i];
        for (u32 k = 0; k < e->deps.count; k++) free(e->deps.data[k].path);
        vec_free(&e->deps);
    }
    vec_free(&m->entries);
}

// ---- parsing -----------------------------------------------------------------------------------------------------

struct Cursor {
    const char* p;
    const char* end;
};

// Next '\n'-terminated line (without the '\n' and a trailing '\r'). An unterminated last line = truncated = false.
static bool next_line(Cursor* c, const char** line, u32* len) {
    if (c->p >= c->end) return false;
    const char* nl = (const char*)memchr(c->p, '\n', (size_t)(c->end - c->p));
    if (!nl) return false;
    *line = c->p;
    *len = (u32)(nl - c->p);
    if (*len && (*line)[*len - 1] == '\r') (*len)--;
    c->p = nl + 1;
    return true;
}

// Decimal u32 filling exactly [p, p + len).
static bool parse_u32(const char* p, u32 len, u32* out) {
    if (len == 0 || len > 9) return false;
    u32 v = 0;
    for (u32 i = 0; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') return false;
        v = v * 10 + (u32)(p[i] - '0');
    }
    *out = v;
    return true;
}

static bool parse_manifest(const char* data, u32 size, Manifest* m) {
    Cursor c = { data, data + size };
    const char* line;
    u32 len;
    if (!next_line(&c, &line, &len) || len != sizeof(MANIFEST_HEADER) - 1 || memcmp(line, MANIFEST_HEADER, len) != 0)
        return false;
    while (c.p < c.end && m->entries.count < MANIFEST_MAX_ENTRIES) {
        // "entry <64 hex> <count>"
        if (!next_line(&c, &line, &len) || len < 6 + 64 + 2 || memcmp(line, "entry ", 6) != 0 || line[70] != ' ')
            return false;
        Digest result;
        u32 ndeps = 0;
        if (!digest_parse(line + 6, &result) || digest_is_zero(result) || !parse_u32(line + 71, len - 71, &ndeps) ||
            ndeps > MANIFEST_MAX_DEPS)
            return false;
        ManifestEntry* e = vec_push(&m->entries);
        if (!e) return false;
        e->result = result;
        const u32 max_possible = (u32)((size_t)(c.end - c.p) / 67);
        const u32 reserve_n = ndeps < max_possible ? ndeps : max_possible;
        if (reserve_n && !vec_reserve(&e->deps, reserve_n)) return false;
        for (u32 i = 0; i < ndeps; i++) {
            // "<64 hex> <path>"
            if (!next_line(&c, &line, &len) || len < 66 || len - 65 >= PATH_CAP || line[64] != ' ') return false;
            const char* path = line + 65;
            u32 plen = len - 65;
            if (memchr(path, 0, plen)) return false;
            DepRec d;
            if (!digest_parse(line, &d.id) || digest_is_zero(d.id)) return false;
            d.path = (char*)malloc(plen + 1);
            if (!d.path) return false;
            memcpy(d.path, path, plen);
            d.path[plen] = 0;
            if (path_is_network(d.path) || path_is_device(d.path) || path_has_ctrl(d.path)) {
                free(d.path);
                return false;
            }
            if (!vec_push(&e->deps, d)) {
                free(d.path);
                return false;
            }
        }
    }
    return m->entries.count > 0 && c.p == c.end;
}

bool store_manifest_load(Store* s, const Digest& key1, Manifest* m) {
    *m = {};
    char path[PATH_CAP];
    if (!manifest_path(s, key1, path)) return false;
    u32 size = 0;
    char* data = disk_read_all(path, MANIFEST_MAX_BYTES, &size);
    if (data && text_is_packed(data, size)) {
        char* plain = text_unpack(data, size, MANIFEST_MAX_BYTES, &size);
        free(data);
        data = plain;
    }
    if (!data) return false;
    bool ok = parse_manifest(data, size, m);
    free(data);
    if (!ok) manifest_free(m);
    return ok;
}

// ---- writing -------------------------------------------------------------------------------------------------

static bool append(Vec<char>* v, const char* s, u32 n) { return vec_append(v, s, n); }

static bool append_entry(Vec<char>* v, const ManifestEntry& e) {
    char line[96], hex[65];
    digest_hex(e.result, hex);
    int n = snprintf(line, sizeof(line), "entry %s %u\n", hex, e.deps.count);
    if (n <= 0 || (u32)n >= sizeof(line) || !append(v, line, (u32)n)) return false;
    for (u32 i = 0; i < e.deps.count; i++) {
        const DepRec& d = e.deps.data[i];
        digest_hex(d.id, hex);
        hex[64] = ' ';
        if (!append(v, hex, 65) || !append(v, d.path, (u32)strlen(d.path)) || !append(v, "\n", 1)) return false;
    }
    return true;
}

static bool entry_valid(const ManifestEntry& e) {
    if (digest_is_zero(e.result) || e.deps.count > MANIFEST_MAX_DEPS) return false;
    for (u32 i = 0; i < e.deps.count; i++) {
        if (digest_is_zero(e.deps.data[i].id)) return false;
        const char* p = e.deps.data[i].path;
        if (!p || !*p) return false;
        size_t n = strlen(p);
        if (n >= PATH_CAP || path_is_network(p) || path_is_device(p) || path_has_ctrl(p)) return false;
    }
    return true;
}

bool store_manifest_add(Store* s, const Digest& key1, const ManifestEntry& e) {
    char path[PATH_CAP];
    if (!entry_valid(e) || !manifest_path(s, key1, path)) return false;
    Manifest old = {};
    store_manifest_load(s, key1, &old);     // missing / malformed: start over
    Vec<char> text = {};
    bool ok = append(&text, MANIFEST_HEADER, sizeof(MANIFEST_HEADER) - 1) && append(&text, "\n", 1) &&
              append_entry(&text, e) && text.count <= MANIFEST_MAX_BYTES;
    u32 kept = 1;
    for (u32 i = 0; ok && i < old.entries.count && kept < MANIFEST_MAX_ENTRIES; i++) {
        const ManifestEntry& o = old.entries.data[i];
        if (digest_eq(o.result, e.result)) continue;
        u32 mark = text.count;
        if (!append_entry(&text, o) || text.count > MANIFEST_MAX_BYTES) {
            text.count = mark;              // too big (or out of memory): drop this and the older ones
            break;
        }
        kept++;
    }
    manifest_free(&old);
    Vec<char> packed = {};
    if (ok && (s->modes & SM_ZTEXT) && text_pack(text.data, text.count, s->zlevel, &packed))
        ok = disk_write_atomic(path, packed.data, packed.count, nullptr, 0);
    else if (ok)
        ok = disk_write_atomic(path, text.data, text.count, nullptr, 0);
    vec_free(&packed);
    vec_free(&text);
    return ok;
}

}   // namespace sb
