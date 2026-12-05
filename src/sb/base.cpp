#include "sb/base.h"
#include <windows.h>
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
    return lower(a) == lower(b);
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
    for (u32 i = 0; i < len; i++)
        if (p[i] == '/') p[i] = '\\';
    // Prefix that is never touched by segment processing: "C:\", "\\server\share\" (UNC) or "\".
    u32 pre = 0;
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
    // Split the rest into segments and rebuild (backward scan for ".." handles any depth without a fixed array).
    char* out = p + pre;
    u32 w = 0;                        // write offset in out
    u32 r = pre;
    while (r < len) {
        while (r < len && p[r] == '\\') r++;
        if (r >= len) break;
        u32 s = r;
        while (r < len && p[r] != '\\') r++;
        u32 sl = r - s;
        if (sl == 1 && p[s] == '.') continue;
        if (sl == 2 && p[s] == '.' && p[s + 1] == '.') {
            if (w > 0) {
                u32 last = w;
                while (last > 0 && out[last - 1] != '\\') last--;
                bool prev_is_dotdot = (w - last == 2 && out[last] == '.' && out[last + 1] == '.');
                if (!prev_is_dotdot) {
                    w = last > 0 ? last - 1 : 0;   // drop the separator before it
                    continue;
                }
            }
            if (absolute) continue;   // "C:\.." == "C:\"
        }
        if (w > 0) out[w++] = '\\';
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
    if (is_sep(p[0]) && is_sep(p[1]) && (p[2] == '.' || p[2] == '?') && is_sep(p[3])) return true;
    if (is_sep(p[0]) && p[1] == '?' && p[2] == '?' && is_sep(p[3])) return true;
    return false;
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

bool text_replace_path(Vec<char>* out, const char* text, u32 len, const char* from, const char* to) {
    u32 flen = (u32)strlen(from);
    // Keep the trailing separator on a bare drive root ("K:\") so it never matches words like "check:".
    while (flen > 0 && is_sep(from[flen - 1]) && !(flen == 3 && from[1] == ':')) flen--;
    bool has_space = memchr(from, ' ', flen) != nullptr;
    u32 tlen = (u32)strlen(to);
    if (len < 0xFFFFFFFFu - out->count) (void)vec_reserve(out, out->count + len + 1);
    u32 start = 0;
    for (u32 i = 0; i < len;) {
        u32 m = 0;
        if (flen && path_char_eq(text[i], from[0])) {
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

static void handle_write(DWORD which, const void* p, u32 n) {
    HANDLE h = GetStdHandle(which);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    const u8* b = (const u8*)p;
    while (n) {
        DWORD w = 0;
        if (!WriteFile(h, b, n, &w, nullptr) || w == 0) return;
        b += w;
        n -= w;
    }
}

void out_write(const void* p, u32 n) { handle_write(STD_OUTPUT_HANDLE, p, n); }
void err_write(const void* p, u32 n) { handle_write(STD_ERROR_HANDLE, p, n); }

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

u64 now_ms() { return GetTickCount64(); }

u64 now_filetime() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return (u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}

}   // namespace sb
