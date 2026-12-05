#pragma once
// Internal helpers of the cmd area, header-only so the unit tests (which don't link src/cmd) can use them:
// raw command-line splitting (CommandLineToArgvW rules), the stored result blob, the depfile written on a hit.
#include "sb/base.h"
#include "cc/args.h"
#include <stdio.h>

namespace sb {

// ---- raw command line ------------------------------------------------------------------------------------------
// One argument of a Windows command line, parsed like CommandLineToArgvW (shell32): `first` = argv[0] rules (a
// leading '"' quotes up to the next '"', no escapes; else up to a space / tab). Other arguments: leading spaces /
// tabs skipped, 2n backslashes + '"' = n backslashes + quote toggle, 2n+1 backslashes + '"' = n backslashes + '"',
// a run of quotes counts every third as a literal '"'. The value is appended to *value (may be null), NUL-terminated.
// Returns the position right after the argument, or null when no argument is left (never for `first`).
inline const char* cmdline_next_arg(const char* s, bool first, Vec<char>* value) {
    auto put = [&](char ch) {
        if (value) vec_append(value, &ch, 1);
    };
    if (value) vec_append(value, "", 0);
    if (first) {
        if (*s == '"') {
            s++;
            while (*s && *s != '"') put(*s++);
            if (*s == '"') s++;
        } else {
            while (*s && *s != ' ' && *s != '\t') put(*s++);
        }
        return s;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return nullptr;
    u32 bcount = 0;     // backslashes just before
    u32 qcount = 0;     // quote state: 0 = outside quotes
    while (*s) {
        if ((*s == ' ' || *s == '\t') && qcount == 0) break;
        if (*s == '\\') {
            put('\\');
            bcount++;
            s++;
        } else if (*s == '"') {
            if (value) value->count -= (bcount & 1) ? bcount / 2 + 1 : bcount / 2;
            if (bcount & 1)
                put('"');
            else
                qcount++;
            if (value) value->data[value->count] = 0;
            s++;
            bcount = 0;
            while (*s == '"') {
                if (++qcount == 3) {
                    put('"');
                    qcount = 0;
                }
                s++;
            }
            if (qcount == 2) qcount = 0;
        } else {
            put(*s);
            bcount = 0;
            s++;
        }
    }
    return s;
}

// The rest of a full command line after its first `skip` arguments (argv[0] included in the count), with the
// whitespace before it removed: exactly the text the user wrote, never re-quoted. "" when nothing is left.
inline const char* cmdline_tail(const char* cmdline, u32 skip) {
    const char* s = cmdline;
    for (u32 i = 0; i < skip; i++) {
        const char* next = cmdline_next_arg(s, i == 0, nullptr);
        if (!next) {
            s += strlen(s);
            break;
        }
        s = next;
    }
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

// True when `tail` splits (CommandLineToArgvW rules, none of them argv[0]) into exactly args[0..n).
inline bool cmdline_tail_matches(const char* tail, int n, const char* const* args) {
    Vec<char> v = {};
    const char* s = tail;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        v.count = 0;
        s = cmdline_next_arg(s, false, &v);
        ok = s && v.data && strcmp(v.data, args[i]) == 0;
    }
    if (ok) ok = cmdline_next_arg(s, false, nullptr) == nullptr;
    vec_free(&v);
    return ok;
}

// ---- result blob ---------------------------------------------------------------------------------------------
// The text stored next to a cached object (store_result_put's opaque `text`):
//     simpbuild-result 1\n
//     output <n>\n<n bytes>          the compiler's output, the root replaced by ROOT_TOKEN
//     deps <n>\n<n bytes>            the depfile's dependencies as the compiler wrote them, one per line ("\n"),
//                                    unescaped, the root replaced by ROOT_TOKEN
// Lengths are decimal; anything else (missing / extra bytes, a length past the end) is malformed.
constexpr char BLOB_MAGIC[] = "simpbuild-result 1\n";

struct ResultBlob {
    const char* output;
    u32 output_len;
    const char* deps;
    u32 deps_len;
};

inline void blob_encode(Vec<char>* out, const char* output, u32 output_len, const char* deps, u32 deps_len) {
    char line[64];
    vec_append_str(out, BLOB_MAGIC);
    int n = snprintf(line, sizeof(line), "output %u\n", output_len);
    vec_append(out, line, (u32)n);
    vec_append(out, output, output_len);
    n = snprintf(line, sizeof(line), "deps %u\n", deps_len);
    vec_append(out, line, (u32)n);
    vec_append(out, deps, deps_len);
}

// "<name> <decimal>\n" at text[*pos], then the section's bytes. False when malformed.
inline bool blob_section(const char* text, u32 len, u32* pos, const char* name, const char** data, u32* n) {
    u32 p = *pos;
    u32 nl = (u32)strlen(name);
    if (len - p < nl + 1 || memcmp(text + p, name, nl) != 0 || text[p + nl] != ' ') return false;
    p += nl + 1;
    u64 v = 0;
    u32 digits = 0;
    while (p < len && text[p] >= '0' && text[p] <= '9') {
        if (++digits > 10) return false;
        v = v * 10 + (u64)(text[p] - '0');
        p++;
    }
    if (!digits || p >= len || text[p] != '\n') return false;
    p++;
    if (v > len - p) return false;
    *data = text + p;
    *n = (u32)v;
    *pos = p + (u32)v;
    return true;
}

inline bool blob_decode(const char* text, u32 len, ResultBlob* b) {
    *b = {};
    u32 ml = (u32)strlen(BLOB_MAGIC);
    if (!text || len < ml || memcmp(text, BLOB_MAGIC, ml) != 0) return false;
    u32 pos = ml;
    if (!blob_section(text, len, &pos, "output", &b->output, &b->output_len)) return false;
    if (!blob_section(text, len, &pos, "deps", &b->deps, &b->deps_len)) return false;
    if (pos != len) return false;
    if (b->deps_len && b->deps[b->deps_len - 1] != '\n') return false;
    return true;
}

// The depfile written on a hit: "<target>: <dep> \<newline>  <dep>...\n" with ROOT_TOKEN in each dependency
// replaced by `root` and the result escaped (depfile_escape). The target is written as given, as clang writes an -MT
// value. False when a dependency names ROOT_TOKEN and there is no root, or a line is empty.
inline bool depfile_from_deps(Vec<char>* out, const char* target, const char* deps, u32 deps_len, const char* root) {
    Vec<char> path = {};
    bool ok = true;
    vec_append_str(out, target);
    vec_append_str(out, ":");
    u32 count = 0;
    for (u32 p = 0; p < deps_len && ok;) {
        const char* nl = (const char*)memchr(deps + p, '\n', deps_len - p);
        u32 e = nl ? (u32)(nl - deps) : deps_len;
        u32 n = e - p;
        path.count = 0;
        if (n == 0) {
            ok = false;
        } else if (root) {
            text_replace_path(&path, deps + p, n, ROOT_TOKEN, root);
        } else {
            vec_append(&path, deps + p, n);
            ok = !strstr(path.data, ROOT_TOKEN);
        }
        if (ok) {
            vec_append_str(out, count++ ? " \\\n  " : " ");
            depfile_escape(out, path.data);
        }
        p = e + 1;
    }
    vec_append_str(out, "\n");
    vec_free(&path);
    return ok && count > 0;
}

// ---- exe-only (main.cpp) ---------------------------------------------------------------------------------------
// The whole UTF-8 command line of this process (GetCommandLineW); null before wmain set it.
extern const char* g_cmdline;
// Command line for argv[first..argc) of a command (argv as passed to cmd_*, i.e. after the command name): the raw
// tail of g_cmdline when it splits into exactly those arguments, else re-quoted from argv.
void cmd_command_tail(int argc, char** argv, int first, Vec<char>* out);
// Environment variable as UTF-8. False when unset (out = "").
bool cmd_env(const char* name, char* out, u32 cap);
// True when the variable is set to something other than "" / "0".
bool cmd_env_flag(const char* name);

}   // namespace sb
