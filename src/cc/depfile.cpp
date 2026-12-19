// Make-style depfiles as clang writes them on Windows (args.h). Verified on clang-cl 23.1.5 (-clang:-MD -clang:-MF):
//   y.obj: y.cpp h.h a\ b\h\#1.h a\ b\d$$x.h a\ b\p%w.h \
//     C:\Program\ Files\ (x86)\Windows\ Kits\10\Include\10.0.26100.0\um\windows.h \
// CRLF line ends, two-space indent, '/' in include names written as '\', '%' not escaped, -MT target written raw
// (-MQ escaped). Unescaping follows ninja's depfile parser (what consumes these files): 2N+1 backslashes + space =
// N backslashes + space, 2N backslashes + space = 2N backslashes and the end of the name, N backslashes + '#' = N-1
// backslashes + '#', "$$" = '$', backslash + line break = blank. A name ending in an unescaped ':' ends the targets
// (a drive colon is never last: "C:\x").
#include "cc/args.h"
#include <stdlib.h>
#include <string.h>

namespace sb {

namespace {

bool is_blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

struct DepRef {
    const char* s;
    u32 idx;
};

int dep_cmp(const void* x, const void* y) {
    const DepRef* a = (const DepRef*)x;
    const DepRef* b = (const DepRef*)y;
    const int c = strcmp(a->s, b->s);
    if (c) return c;
    return a->idx < b->idx ? -1 : a->idx > b->idx;
}

// Moves `found` to *deps in order, dropping later duplicates.
bool append_unique(Vec<char*>* found, Vec<char*>* deps) {
    const u32 n = found->count;
    DepRef* refs = n ? (DepRef*)malloc((size_t)n * sizeof(DepRef)) : nullptr;
    if (n && !refs) {
        str_list_free(found);
        return false;
    }
    for (u32 i = 0; i < n; i++) refs[i] = {found->data[i], i};
    if (n) qsort(refs, n, sizeof(DepRef), dep_cmp);
    for (u32 i = 1; i < n; i++)     // sorted by (text, position): the first of each run is the one kept
        if (!strcmp(refs[i].s, refs[i - 1].s)) found->data[refs[i].idx] = nullptr;
    for (u32 i = 0; i < n; i++)
        if (!found->data[refs[i].idx]) free((void*)refs[i].s);
    free(refs);
    bool ok = (n <= 0xFFFFFFFFu - deps->count) && vec_reserve(deps, deps->count + n);
    for (u32 i = 0; i < n; i++) {
        char* d = found->data[i];
        if (!d) continue;
        if (ok) vec_push(deps, d);
        else free(d);
    }
    vec_free(found);
    return ok;
}

}   // namespace

bool depfile_parse(const char* text, u32 len, Vec<char*>* deps) {
    Vec<char*> found = {};
    char tok[PATH_CAP];
    bool ok = true, in_deps = false, rule_targets = false, any_rule = false;
    u32 i = 0;
    while (ok) {
        // Blanks, escaped line breaks, rule ends.
        while (i < len) {
            const char c = text[i];
            if (c == ' ' || c == '\t' || (c == '\r' && !(i + 1 < len && text[i + 1] == '\n'))) {
                i++;
            } else if (c == '\\' && i + 1 < len && text[i + 1] == '\n') {
                i += 2;
            } else if (c == '\\' && i + 2 < len && text[i + 1] == '\r' && text[i + 2] == '\n') {
                i += 3;
            } else if (c == '\n' || c == '\r') {
                i += c == '\r' ? 2 : 1;
                if (!in_deps && rule_targets) ok = false;   // targets without ':'
                in_deps = rule_targets = false;
            } else {
                break;
            }
        }
        if (!ok || i >= len) break;

        // One name.
        const u32 start = i;
        u32 tl = 0;
        bool trailing_colon = false;
        auto put = [&](char ch, u32 times, bool unescaped_colon = false) {
            for (u32 k = 0; k < times && ok; k++) {
                if (tl + 1 >= PATH_CAP) ok = false;     // longer than any path we handle: not a usable depfile
                else tok[tl++] = ch;
            }
            if (times > 0) trailing_colon = unescaped_colon;
        };
        while (i < len && ok) {
            const char c = text[i];
            if (is_blank(c)) break;
            if (c == 0) {
                ok = false;
                break;
            }
            if (c == '\\') {
                u32 k = 0;
                while (i + k < len && text[i + k] == '\\') k++;
                const bool more = i + k < len;
                const char nx = more ? text[i + k] : 0;
                if (more && nx == ' ') {
                    if (k & 1) {
                        put('\\', k / 2);
                        put(' ', 1);
                        i += k + 1;
                        continue;
                    }
                    put('\\', k);
                    i += k;
                    break;
                }
                if (more && nx == '#') {
                    put('\\', k - 1);
                    put('#', 1);
                    i += k + 1;
                    continue;
                }
                if (more && nx == ':') {
                    const bool end = i + k + 1 >= len || is_blank(text[i + k + 1]);
                    put('\\', end ? k : k - 1);
                    put(':', 1);
                    i += k + 1;
                    continue;
                }
                if (more && (nx == '\n' || (nx == '\r' && i + k + 1 < len && text[i + k + 1] == '\n'))) {
                    put('\\', k - 1);   // the last one escapes the line break: left to the blank loop
                    i += k - 1;
                    break;
                }
                put('\\', k);
                i += k;
                continue;
            }
            if (c == '$' && i + 1 < len && text[i + 1] == '$') {
                put('$', 1);
                i += 2;
                continue;
            }
            put(c, 1, c == ':');
            i++;
        }
        if (!ok) break;
        if (i == start) {   // no progress (can't happen: defensive)
            ok = false;
            break;
        }
        if (!tl) continue;
        tok[tl] = 0;
        if (!in_deps) {
            if (trailing_colon) {
                in_deps = any_rule = true;
                rule_targets = false;
            } else {
                rule_targets = true;
            }
            continue;
        }
        char* d = (char*)malloc(tl + 1);
        if (!d || !vec_push(&found, d)) {
            free(d);
            ok = false;
            break;
        }
        memcpy(d, tok, tl + 1);
    }
    if (ok && ((!in_deps && rule_targets) || !any_rule)) ok = false;
    if (!ok) {
        str_list_free(&found);
        return false;
    }
    return append_unique(&found, deps);
}

void depfile_escape(Vec<char>* out, const char* path) {
    u32 bs = 0;     // backslashes right before the current character
    for (const char* p = path; *p; p++) {
        const char c = *p;
        if (c == ' ') {
            // As clang: the backslashes before a space are doubled, then "\ " (2N+1 backslashes + space).
            for (u32 k = 0; k <= bs; k++) vec_append(out, "\\", 1);
            vec_append(out, " ", 1);
        } else if (c == '#') {
            vec_append(out, "\\#", 2);
        } else if (c == '$') {
            vec_append(out, "$$", 2);
        } else {
            vec_append(out, p, 1);
        }
        bs = c == '\\' ? bs + 1 : 0;
    }
    if (!out->data) vec_append(out, "", 0);
}

}   // namespace sb
