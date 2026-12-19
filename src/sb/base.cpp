#include "sb/base.h"
#include <stdarg.h>
#include <stdio.h>

namespace sb {

// ---- digests -------------------------------------------------------------------------------------------------

void hasher_begin(Hasher* h) { h->ok = bcr_hash_begin(&h->h, BCR_SHA256); }

void hasher_bytes(Hasher* h, const void* p, u64 n) {
    if (h->ok && n) h->ok = bcr_hash_update(&h->h, p, n);
}

void hasher_u64(Hasher* h, u64 v) { hasher_bytes(h, &v, sizeof(v)); }

void hasher_str_n(Hasher* h, const char* s, u32 len) {
    hasher_u64(h, len);
    hasher_bytes(h, s, len);
}

void hasher_str(Hasher* h, const char* s) { hasher_str_n(h, s ? s : "", s ? (u32)strlen(s) : 0); }

void hasher_digest(Hasher* h, const Digest& d) { hasher_bytes(h, d.b, sizeof(d.b)); }

Digest hasher_end(Hasher* h) {
    Digest d = {};
    if (h->ok) {
        if (!bcr_hash_end(&h->h, d.b)) memset(&d, 0, sizeof(d));
    } else {
        bcr_hash_abort(&h->h);
    }
    h->ok = false;
    return d;
}

bool digest_is_zero(const Digest& d) {
    for (u8 b : d.b)
        if (b) return false;
    return true;
}

Digest digest_of(const void* p, u64 n) {
    Hasher h;
    hasher_begin(&h);
    hasher_bytes(&h, p, n);
    return hasher_end(&h);
}

void digest_hex(const Digest& d, char out[65]) { bcr_hex(d.b, 32, out); }

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool digest_parse(const char* hex, Digest* out) {
    for (u32 i = 0; i < 32; i++) {
        int hi = hexval(hex[2 * i]);
        if (hi < 0) return false;
        int lo = hexval(hex[2 * i + 1]);
        if (lo < 0) return false;
        out->b[i] = (u8)(hi << 4 | lo);
    }
    return hex[64] == 0 || hex[64] == ' ' || hex[64] == '\n' || hex[64] == '\r' || hex[64] == '.';
}

// ---- paths -------------------------------------------------------------------------------------------------------

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static bool path_char_eq(char a, char b) {
    if (is_sep(a) && is_sep(b)) return true;
    return path_fold(a) == path_fold(b);
}

bool path_same(const char* a, const char* b) {
    for (; *a && *b; a++, b++)
        if (!path_char_eq(*a, *b)) return false;
    return *a == *b;
}

bool path_same_n(const char* a, const char* b, u32 n) {
    for (u32 i = 0; i < n; i++) {
        if (!path_char_eq(a[i], b[i])) return false;
        if (!a[i]) break;
    }
    return true;
}

bool path_under(const char* path, const char* dir, u32* rest_off) {
    u32 n = (u32)strlen(dir);
    while (n > 0 && is_sep(dir[n - 1])) n--;
    if (n == 0) return false;
    for (u32 i = 0; i < n; i++)
        if (!path[i] || !path_char_eq(path[i], dir[i])) return false;
    if (path[n] == 0) {
        if (rest_off) *rest_off = n;
        return true;
    }
    if (!is_sep(path[n])) return false;
    u32 r = n;
    while (is_sep(path[r])) r++;
    if (rest_off) *rest_off = r;
    return true;
}

void path_normalize(char* p) {
    u32 len = (u32)strlen(p);
    if (!len) return;
    // Prefix that is never touched by segment processing: "C:\", "\\server\share\" (UNC) or "\"; "/" on Linux.
    u32 pre = 0;
#ifdef _WIN32
    for (u32 i = 0; i < len; i++)
        if (p[i] == '/') p[i] = '\\';
    if (len >= 2 && p[1] == ':') {
        if (p[0] >= 'a' && p[0] <= 'z') p[0] = (char)(p[0] - 32);
        pre = (len >= 3 && p[2] == '\\') ? 3 : 2;
    } else if (len >= 2 && p[0] == '\\' && p[1] == '\\') {
        // UNC: preserve "\\server\share" (and following '\' if present) so ".." can never escape the share.
        u32 q = 2;
        while (q < len && p[q] != '\\') q++;       // server
        if (q < len && p[q] == '\\') {
            q++;
            while (q < len && p[q] != '\\') q++;   // share
            if (q < len && p[q] == '\\') q++;
        }
        pre = q;
    } else if (p[0] == '\\') {
        pre = 1;
    }
    bool absolute = pre > 0 && (pre != 2 || p[1] != ':');
#else
    if (p[0] == SEP) pre = 1;
    const bool absolute = pre > 0;
#endif
    // Split the rest into segments and rebuild (backward scan for ".." handles any depth without a fixed array).
    char* out = p + pre;
    u32 w = 0;                        // write offset in out
    u32 r = pre;
    while (r < len) {
        while (r < len && p[r] == SEP) r++;
        if (r >= len) break;
        u32 s = r;
        while (r < len && p[r] != SEP) r++;
        u32 sl = r - s;
        if (sl == 1 && p[s] == '.') continue;
        if (sl == 2 && p[s] == '.' && p[s + 1] == '.') {
            if (w > 0) {
                u32 last = w;
                while (last > 0 && out[last - 1] != SEP) last--;
                bool prev_is_dotdot = (w - last == 2 && out[last] == '.' && out[last + 1] == '.');
                if (!prev_is_dotdot) {
                    w = last > 0 ? last - 1 : 0;   // drop the separator before it
                    continue;
                }
            }
            if (absolute) continue;   // "C:\.." == "C:\"
        }
        if (w > 0) out[w++] = SEP;
        memmove(out + w, p + s, sl);
        w += sl;
    }
    out[w] = 0;
    if (pre == 0 && w == 0) {
        p[0] = '.';
        p[1] = 0;
    }
}

bool vec_append(Vec<char>* out, const char* s, u32 len) {
    if (len >= 0xFFFFFFFFu - out->count) return false;
    if (!vec_reserve(out, out->count + len + 1)) return false;
    if (len) memcpy(out->data + out->count, s, len);
    out->count += len;
    out->data[out->count] = 0;
    return true;
}

bool vec_append_str(Vec<char>* out, const char* s) { return vec_append(out, s, (u32)strlen(s)); }

bool path_is_device(const char* p) {
    if (!p) return false;
#ifdef _WIN32
    if (is_sep(p[0]) && is_sep(p[1]) && (p[2] == '.' || p[2] == '?') && is_sep(p[3])) return true;
    if (is_sep(p[0]) && p[1] == '?' && p[2] == '?' && is_sep(p[3])) return true;
    return false;
#else
    // What's in there can't be identified by its content (/dev/stdin, /dev/fd/63 are gone once read).
    if (path_under(p, "/dev", nullptr)) return !path_under(p, "/dev/shm", nullptr);
    return path_under(p, "/proc", nullptr) || path_under(p, "/sys", nullptr);
#endif
}

bool path_has_ctrl(const char* s) {
    if (!s) return false;
    for (const u8* p = (const u8*)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f) return true;
    return false;
}

bool path_is_reserved_name(const char* name) {
    if (!name || !name[0]) return false;
    // Base name before the first '.' (Windows treats "NUL.obj", "CON.txt", "NUL .txt" as device names).
    u32 n = 0;
    while (name[n] && name[n] != '.') n++;
    while (n > 0 && name[n - 1] == ' ') n--;
    if (n == 3) {
        char a = lower(name[0]), b = lower(name[1]), c = lower(name[2]);
        if ((a == 'c' && b == 'o' && c == 'n') || (a == 'p' && b == 'r' && c == 'n') ||
            (a == 'a' && b == 'u' && c == 'x') || (a == 'n' && b == 'u' && c == 'l'))
            return true;
    } else if (n == 4) {
        char a = lower(name[0]), b = lower(name[1]), c = lower(name[2]), d = name[3];
        if (((a == 'c' && b == 'o' && c == 'm') || (a == 'l' && b == 'p' && c == 't')) && d >= '1' && d <= '9')
            return true;
    }
    return false;
}

bool path_has_reserved_component(const char* p) {
    if (!p) return false;
#ifndef _WIN32
    return false;
#else
    const char* s = p;
    if (s[0] && s[1] == ':') s += 2;
    while (*s) {
        while (is_sep(*s)) s++;
        if (!*s) break;
        const char* e = s;
        while (*e && !is_sep(*e)) e++;
        char seg[64];
        u32 n = (u32)(e - s);
        if (n < sizeof(seg)) {
            memcpy(seg, s, n);
            seg[n] = 0;
            if (path_is_reserved_name(seg)) return true;
        }
        s = e;
    }
    return false;
#endif
}

bool vec_append_sanitized(Vec<char>* out, const char* s, u32 len) {
    if (len >= 0xFFFFFFFFu - out->count) return false;
    if (!vec_reserve(out, out->count + len + 1)) return false;
    for (u32 i = 0; i < len; i++) {
        u8 c = (u8)s[i];
        out->data[out->count++] = (c < 0x20 && c != '\n' && c != '\t') || c == 0x7f ? '?' : (char)c;
    }
    out->data[out->count] = 0;
    return true;
}

static bool is_ident_start(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '$';
}

static bool is_ident_body(char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

// Next character after C/C++ phase-2 backslash-newline splicing; 0 at end of buffer.
static char next_logical(const char* p, u32 n, u32 pos, u32* after) {
    while (pos < n && p[pos] == '\\') {
        if (pos + 1 < n && p[pos + 1] == '\n') {
            pos += 2;
        } else if (pos + 2 < n && p[pos + 1] == '\r' && p[pos + 2] == '\n') {
            pos += 3;
        } else {
            break;
        }
    }
    if (pos >= n) {
        *after = n;
        return 0;
    }
    *after = pos + 1;
    return p[pos];
}

// True if `p[q..n)` starts with `"` and forms a valid C++11 raw string literal `R"delim(...)delim"`; sets *after.
static bool skip_raw_string(const char* p, u32 n, u32 q, u32* after) {
    if (q >= n || p[q] != '"') return false;
    u32 d0 = q + 1;
    u32 d = d0;
    while (d < n && p[d] != '(') {
        char c = p[d];
        if (d - d0 >= 16 || c == ' ' || c == ')' || c == '\\' || c == '\t' || c == '\v' || c == '\f' || c == '\r' ||
            c == '\n')
            return false;
        d++;
    }
    if (d >= n) return false;
    u32 dlen = d - d0;
    u32 i = d + 1;
    while (i < n) {
        const char* rp = (const char*)memchr(p + i, ')', n - i);
        if (!rp) return false;
        u32 rpos = (u32)(rp - p);
        if (rpos + 1 + dlen < n && (dlen == 0 || memcmp(p + rpos + 1, p + d0, dlen) == 0) && p[rpos + 1 + dlen] == '"') {
            *after = rpos + 2 + dlen;
            return true;
        }
        i = rpos + 1;
    }
    return false;
}

static bool raw_has_time_candidate(const char* p, u32 n) {
    const char* cur = p;
    const char* end = p + n;
    while (cur < end) {
        const char* u = (const char*)memchr(cur, '_', (size_t)(end - cur));
        if (!u) break;
        u32 rest = (u32)(end - u);
        if (rest >= 8 && u[1] == '_' &&
            (!memcmp(u + 2, "DATE__", 6) || !memcmp(u + 2, "TIME__", 6) ||
             (rest >= 13 && !memcmp(u + 2, "TIMESTAMP__", 11))))
            return true;
        // Also run the full lexer if a backslash-newline splice occurs near '_'.
        u32 win = rest < 16 ? rest : 16;
        for (u32 k = 1; k + 1 < win; k++) {
            if (u[k] == '\\' && (u[k + 1] == '\n' || u[k + 1] == '\r')) return true;
        }
        cur = u + 1;
    }
    // Also check for `##` token pasting when `_` is present anywhere in the file.
    if (memchr(p, '_', n) != nullptr) {
        cur = p;
        while (cur + 1 < end) {
            const char* h = (const char*)memchr(cur, '#', (size_t)(end - cur - 1));
            if (!h) break;
            if (h[1] == '#') return true;
            cur = h + 1;
        }
    }
    return false;
}

bool has_time_macro(const char* p, u32 n) {
    if (!p || n < 8 || !raw_has_time_candidate(p, n)) return false;
    u32 pos = 0;
    bool after_paste = false;
    while (pos < n) {
        u32 next = 0;
        char c = next_logical(p, n, pos, &next);
        if (!c) break;
        pos = next;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') continue;

        if (c == '/') {
            u32 n2 = 0;
            char c2 = next_logical(p, n, pos, &n2);
            if (c2 == '/') {
                pos = n2;
                while (pos < n) {
                    char lc = next_logical(p, n, pos, &pos);
                    if (!lc || lc == '\n') break;
                }
                after_paste = false;
                continue;
            }
            if (c2 == '*') {
                pos = n2;
                char prev = 0;
                while (pos < n) {
                    char bc = next_logical(p, n, pos, &pos);
                    if (!bc || (prev == '*' && bc == '/')) break;
                    prev = bc;
                }
                continue;
            }
            after_paste = false;
            continue;
        }

        if (c == '"' || c == '\'') {
            char quote = c;
            while (pos < n) {
                char sc = next_logical(p, n, pos, &pos);
                if (!sc || sc == '\n' || sc == quote) break;
                if (sc == '\\') {
                    u32 esc_next = 0;
                    char ec = next_logical(p, n, pos, &esc_next);
                    if (ec && ec != '\n') pos = esc_next;
                }
            }
            after_paste = false;
            continue;
        }

        // pp-number: consumes C++14 digit separators (1'000, 0xFF'FF) so '\'' isn't mistaken for a char literal.
        bool start_num = (c >= '0' && c <= '9');
        if (!start_num && c == '.') {
            u32 n2 = 0;
            char c2 = next_logical(p, n, pos, &n2);
            start_num = (c2 >= '0' && c2 <= '9');
        }
        if (start_num) {
            while (pos < n) {
                u32 n2 = 0;
                char c2 = next_logical(p, n, pos, &n2);
                if (c2 == '\'') {
                    u32 n3 = 0;
                    char c3 = next_logical(p, n, n2, &n3);
                    if (is_ident_body(c3)) {
                        pos = n3;
                        continue;
                    }
                    break;
                }
                if (c2 == 'e' || c2 == 'E' || c2 == 'p' || c2 == 'P') {
                    pos = n2;
                    u32 n3 = 0;
                    char c3 = next_logical(p, n, pos, &n3);
                    if (c3 == '+' || c3 == '-') pos = n3;
                    continue;
                }
                if (is_ident_body(c2) || c2 == '.') {
                    pos = n2;
                    continue;
                }
                break;
            }
            after_paste = false;
            continue;
        }

        if (c == '#') {
            u32 n2 = 0;
            if (next_logical(p, n, pos, &n2) == '#') {
                pos = n2;
                after_paste = true;
                continue;
            }
            after_paste = false;
            continue;
        }

        if (is_ident_start(c)) {
            char ident[32];
            ident[0] = c;
            u32 ilen = 1;
            while (pos < n) {
                u32 n2 = 0;
                char c2 = next_logical(p, n, pos, &n2);
                if (!is_ident_body(c2)) break;
                if (ilen < sizeof(ident) - 1) ident[ilen] = c2;
                ilen++;
                pos = n2;
            }
            ident[ilen < sizeof(ident) ? ilen : sizeof(ident) - 1] = 0;

            bool is_raw_prefix = (ilen == 1 && ident[0] == 'R') ||
                                 (ilen == 2 && (ident[0] == 'L' || ident[0] == 'u' || ident[0] == 'U') && ident[1] == 'R') ||
                                 (ilen == 3 && ident[0] == 'u' && ident[1] == '8' && ident[2] == 'R');
            if (is_raw_prefix && pos < n && p[pos] == '"') {
                u32 raw_after = 0;
                if (skip_raw_string(p, n, pos, &raw_after)) {
                    pos = raw_after;
                    after_paste = false;
                    continue;
                }
            }

            if ((ilen == 8 && (!memcmp(ident, "__DATE__", 8) || !memcmp(ident, "__TIME__", 8))) ||
                (ilen == 13 && !memcmp(ident, "__TIMESTAMP__", 13)))
                return true;

            // Check if followed by `##` token paste; conservatively flag pasted fragments naming DATE / TIME.
            u32 p2 = pos;
            bool next_paste = false;
            while (p2 < n) {
                u32 p3 = 0;
                char ws = next_logical(p, n, p2, &p3);
                if (ws == ' ' || ws == '\t' || ws == '\v' || ws == '\f') {
                    p2 = p3;
                    continue;
                }
                if (ws == '#') {
                    u32 p4 = 0;
                    if (next_logical(p, n, p3, &p4) == '#') next_paste = true;
                }
                break;
            }
            if ((after_paste || next_paste) && ilen < sizeof(ident) &&
                (strstr(ident, "DATE") != nullptr || strstr(ident, "TIME") != nullptr))
                return true;

            after_paste = false;
            continue;
        }

        after_paste = false;
    }
    return false;
}

static bool is_path_char(char c) {
    return c && !is_sep(c) && c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '"' && c != '\'' &&
           c != ':' && c != '(' && c != ')' && c != ',' && c != ';' && c != '<' && c != '>' && c != '|';
}

// Length of the match of `from` at text[i..] (0 = none). `escaped`: spaces in `from` appear as "\ " in text.
static u32 match_path_at(const char* text, u32 len, u32 i, const char* from, u32 flen, bool escaped) {
    u32 t = i;
    for (u32 k = 0; k < flen; k++) {
        if (escaped && from[k] == ' ') {
            if (t + 1 >= len || text[t] != '\\' || text[t + 1] != ' ') return 0;
            t += 2;
            continue;
        }
        if (t >= len || !path_char_eq(text[t], from[k])) return 0;
        t++;
    }
    if (t < len && is_path_char(text[t]) && !is_sep(text[t])) return 0;
    return t - i;
}

// A Windows path starts with a drive or "\\", which can't be in the middle of one. "/a/b" can: not after a character that
// looks like the end of a longer path.
static bool may_start_at(const char* text, u32 i) {
#ifdef _WIN32
    (void)text;
    (void)i;
    return true;
#else
    if (i == 0 || text[i] != '/') return true;      // replacing ROOT_TOKEN back
    const char c = text[i - 1];
    return !(is_path_char(c) || c == '/') || c == '=' || c == '[' || c == '`' || c == '{';
#endif
}

bool text_replace_path(Vec<char>* out, const char* text, u32 len, const char* from, const char* to) {
    u32 flen = (u32)strlen(from);
#ifdef _WIN32
    // Keep the trailing separator on a bare drive root ("K:\") so it never matches words like "check:".
    while (flen > 0 && is_sep(from[flen - 1]) && !(flen == 3 && from[1] == ':')) flen--;
#else
    while (flen > 1 && is_sep(from[flen - 1])) flen--;
    if (!strcmp(to, ROOT_TOKEN) && len && memmem(text, len, ROOT_TOKEN, sizeof(ROOT_TOKEN) - 1)) return false;
#endif
    bool has_space = memchr(from, ' ', flen) != nullptr;
    u32 tlen = (u32)strlen(to);
    if (len < 0xFFFFFFFFu - out->count) (void)vec_reserve(out, out->count + len + 1);
    u32 start = 0;
    for (u32 i = 0; i < len;) {
        u32 m = 0;
        if (flen && path_char_eq(text[i], from[0]) && may_start_at(text, i)) {
            m = match_path_at(text, len, i, from, flen, false);
            if (!m && has_space) m = match_path_at(text, len, i, from, flen, true);
        }
        if (m) {
            if (!vec_append(out, text + start, i - start) || !vec_append(out, to, tlen)) return false;
            i += m;
            start = i;
        } else {
            i++;
        }
    }
    return vec_append(out, text + start, len - start);
}

// ---- output ------------------------------------------------------------------------------------------------------
// out_write, err_write, now_ms, now_filetime: src/os/console.cpp.

void err_printf(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    err_write(buf, (u32)n);
}

}   // namespace sb
