// clang-cl command lines (args.h): response files, classification, key material, the command actually run.
// Option forms below were checked against clang-cl 23.1.5 (`clang-cl -### ...`):
//   - joined only: /Fo<x> /Fd<x> (a separate "-Fo x" makes x an input), /FA /Fa /Fe /Fi /Fp /Fm /Yc /Yu ("/Yc x"
//     = /Yc without a header (#pragma hdrstop mode) + input x; "/Fp x" = empty /Fp + input x).
//   - joined or separate: /D /U /I /FI /imsvc /external:I /o /Tc /Tp /Fo: /Fe: /Fa: /Fi: /Fp: /winsysroot
//     /vctoolsdir /vctoolsversion /winsdkdir /winsdkversion /diasdkdir /sourceDependencies, -x; separate: -Xclang
//     -mllvm -target -resource-dir -vfsoverlay -Xlinker.
//   - unknown to clang-cl (ignored with a warning, their value becomes an input): -include -isystem -imacros -MF
//     -MMD --config. They are not consumed here either, so the value counts as a second source (passthrough).
//   - /MD /MT /MDd /MTd -MD -MT -MTd are the CRT; depfile options exist only as /clang:-MD, /clang:-MMD,
//     /clang:-MF<f> / /clang:-MF /clang:<f>, /clang:-MT..., /clang:-MQ... ("/clang:-MF f" unwrapped is an error).
//   - /Fo and -o: last one wins; a value ending in a separator is a directory (+ "<stem>.obj"); a file name without
//     an extension gets ".obj" ("/Fozz" -> zz.obj, even when zz is an existing directory); "" = "<stem>.obj".
//   - /TC /TP: any extension compiles as C / C++; -x c / -x c++ before the source beats them. Without either the
//     extension decides, case-sensitively (.c = C; .C .cc .CC .cp .cpp .CPP .cxx .CXX .c++ .C++ = C++; .Cpp is a
//     linker input).
//   - PCH: /Fp<x> /Fp:<x> /Fp: <x>, last one wins, ".pch" appended when the file name has no extension (a value
//     ending in a separator gives "<dir>\.pch"). /Yc beats /Yu when both are given; /Y- turns both off.
//   - @file: relative to the cwd (nested ones too), expanded anywhere (also after "--"); a missing one is left as
//     a literal input by clang-cl (we report an error instead: passthrough).
#include "cc/args.h"
#include "zc/fileio.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace sb {

namespace {

constexpr u32 RSP_MAX_DEPTH = 8;
constexpr u32 RSP_MAX_FILES = 64;
constexpr u32 RSP_MAX_ARGS = 65536;
constexpr u64 RSP_MAX_BYTES = 64 * MiB;

struct RspState {
    bool gnu;               // GNU quoting rules, else Windows ones
    u32 files_read;
    u64 total_bytes;
    char active[RSP_MAX_DEPTH][PATH_CAP];
    u32 depth;
};

char* dup_n(const char* s, u32 n) {
    char* p = (char*)malloc((size_t)n + 1);
    if (!p) return nullptr;
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

bool push_owned(Vec<char*>* v, char* p) {
    if (!p) return false;
    if (!vec_push(v, p)) {
        free(p);
        return false;
    }
    return true;
}

void set_err(char* err, u32 cap, const char* fmt, ...) PRINTF_FMT(3, 4);
void set_err(char* err, u32 cap, const char* fmt, ...) {
    if (!err || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

bool starts(const char* s, const char* prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }

// ---- response files ----------------------------------------------------------------------------------------------

// Windows command line rules as clang-cl applies them to response files (llvm TokenizeWindowsCommandLine): blanks and
// line breaks separate; backslashes are literal unless they precede a quote (2n + '"' = n + quote toggles, 2n+1 + '"'
// = n + literal quote); inside quotes "" is a literal quote.
bool tokenize(const char* s, u32 n, Vec<char*>* out, u32 max_args, u64 max_bytes, bool* limit_hit) {
    Vec<char> tok = {};
    u64 tok_bytes = 0;
    bool in_tok = false, quoted = false, ok = true;
    auto put = [&](char c, u32 times) {
        if (times > max_bytes || tok_bytes > max_bytes - times) {
            if (limit_hit) *limit_hit = true;
            ok = false;
            return;
        }
        tok_bytes += times;
        for (u32 k = 0; k < times && ok; k++) ok = vec_push(&tok, c);
    };
    auto emit = [&]() {
        if (ok && out->count >= max_args) {
            if (limit_hit) *limit_hit = true;
            ok = false;
        }
        if (ok) ok = push_owned(out, dup_n(tok.data ? tok.data : "", tok.count));
        tok.count = 0;
        in_tok = false;
    };
    for (u32 i = 0; i < n && ok;) {
        const char c = s[i];
        if (!quoted && (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == 0)) {
            if (in_tok) emit();
            i++;
            continue;
        }
        in_tok = true;
        if (c == '\\') {
            u32 k = 0;
            while (i < n && s[i] == '\\') {
                k++;
                i++;
            }
            if (i < n && s[i] == '"') {
                put('\\', k / 2);
                if (k & 1)
                    put('"', 1);
                else
                    quoted = !quoted;
                i++;
            } else {
                put('\\', k);
            }
            continue;
        }
        if (c == '"') {
            if (quoted && i + 1 < n && s[i + 1] == '"') {
                put('"', 1);
                i += 2;
                continue;
            }
            quoted = !quoted;
            i++;
            continue;
        }
        put(c, 1);
        i++;
    }
    if (in_tok) emit();
    vec_free(&tok);
    return ok;
}

// GNU rules as clang applies them (llvm TokenizeGNUCommandLine): blanks and line breaks separate, a backslash takes the
// next character literally, also inside '...' and "...". *unsure: an empty argument ("") or a quote that isn't closed,
// which LLVM versions treat differently.
bool tokenize_gnu(const char* s, u32 n, Vec<char*>* out, u32 max_args, bool* limit_hit, bool* unsure) {
    Vec<char> tok = {};
    bool in_tok = false, ok = true;
    char quote = 0;
    for (u32 i = 0; i <= n && ok; i++) {
        const char c = i < n ? s[i] : '\n';
        if (i == n && quote) {
            *unsure = true;
            ok = false;
        } else if (c == '\\' && i + 1 < n) {
            in_tok = true;
            ok = vec_push(&tok, s[++i]);
        } else if (quote) {
            if (c == quote) quote = 0;
            else ok = vec_push(&tok, c);
        } else if (c == '"' || c == '\'') {
            quote = c;
            in_tok = true;
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!in_tok) continue;
            if (!tok.count) {
                *unsure = true;
                ok = false;
            } else if (out->count >= max_args) {
                *limit_hit = true;
                ok = false;
            } else {
                ok = push_owned(out, dup_n(tok.data, tok.count));
            }
            tok.count = 0;
            in_tok = false;
        } else {
            if (c == '\v' || c == '\f') *unsure = true;
            in_tok = true;
            ok = !*unsure && vec_push(&tok, c);
        }
    }
    vec_free(&tok);
    return ok;
}

// UTF-16 LE code units -> malloc'd UTF-8. False when a surrogate stands alone; null *out = out of memory.
bool utf8_from_utf16le(const char* raw, u32 units, char** out, u32* len) {
    *out = (char*)malloc((size_t)units * 3 + 1);
    if (!*out) return true;
    u8* o = (u8*)*out;
    auto unit = [&](u32 k) { return (u32)(u8)raw[2 * (size_t)k] | (u32)(u8)raw[2 * (size_t)k + 1] << 8; };
    for (u32 k = 0; k < units; k++) {
        u32 c = unit(k);
        if (c >= 0xD800 && c < 0xE000) {
            const u32 lo = c < 0xDC00 && k + 1 < units ? unit(k + 1) : 0;
            if (lo < 0xDC00 || lo >= 0xE000) {
                free(*out);
                *out = nullptr;
                return false;
            }
            c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
            k++;
            *o++ = (u8)(0xF0 | c >> 18);
            *o++ = (u8)(0x80 | (c >> 12 & 0x3F));
            *o++ = (u8)(0x80 | (c >> 6 & 0x3F));
            *o++ = (u8)(0x80 | (c & 0x3F));
        } else if (c >= 0x800) {
            *o++ = (u8)(0xE0 | c >> 12);
            *o++ = (u8)(0x80 | (c >> 6 & 0x3F));
            *o++ = (u8)(0x80 | (c & 0x3F));
        } else if (c >= 0x80) {
            *o++ = (u8)(0xC0 | c >> 6);
            *o++ = (u8)(0x80 | (c & 0x3F));
        } else {
            *o++ = (u8)c;
        }
    }
    *o = 0;
    *len = (u32)(o - (u8*)*out);
    return true;
}

bool resolve_rsp_path(const char* name, const char* cwd, char* path, u32 path_cap, char* canon, u32 canon_cap,
                      char* err, u32 cap) {
    if (!name || !*name) {
        set_err(err, cap, "empty response file name");
        return false;
    }
    if (path_is_device(name) || path_is_network(name) || path_has_ctrl(name)) {
        set_err(err, cap, "refused response file path: %s", name);
        return false;
    }
#ifdef _WIN32
    const bool absolute = is_sep(name[0]) || (name[0] && name[1] == ':');
#else
    const bool absolute = is_sep(name[0]);
#endif
    int n;
    if (absolute || !cwd || !*cwd) {
        n = snprintf(path, path_cap, "%s", name);
    } else {
        const size_t cl = strlen(cwd);
        n = snprintf(path, path_cap, "%s%s%s", cwd, is_sep(cwd[cl - 1]) ? "" : SB_SEP, name);
    }
    if (n < 0 || (u32)n >= path_cap) {
        set_err(err, cap, "response file path too long: %s", name);
        return false;
    }
    if (path_is_device(path) || path_is_network(path) || path_has_ctrl(path) || path_has_reserved_component(path)) {
        set_err(err, cap, "refused response file path: %s", path);
        return false;
    }
    if (!path_long(path, canon, canon_cap) && !path_full(path, canon, canon_cap)) {
        set_err(err, cap, "invalid or too long response file path: %s", path);
        return false;
    }
    if (path_is_device(canon) || path_is_network(canon)) {
        set_err(err, cap, "refused response file path: %s", path);
        return false;
    }
    return true;
}

// Reads a response file as UTF-8 text (BOM handling: UTF-8 stripped, UTF-16 LE converted; UTF-16 BE, odd-length
// UTF-16 LE, invalid surrogates and embedded NUL bytes rejected).
char* read_rsp(const char* path, u32* len, char* err, u32 cap) {
    u32 flen = 0;
    char* raw = file_read_all(path, RSP_MAX_BYTES, &flen);
    if (!raw) {
        set_err(err, cap, "can't read response file %s", path);
        return nullptr;
    }
    if (flen >= 2 && (u8)raw[0] == 0xFE && (u8)raw[1] == 0xFF) {
        free(raw);
        set_err(err, cap, "response file %s is UTF-16 BE (unsupported)", path);
        return nullptr;
    }
    if (flen >= 2 && (u8)raw[0] == 0xFF && (u8)raw[1] == 0xFE) {
        if ((flen - 2) & 1) {
            free(raw);
            set_err(err, cap, "response file %s has odd UTF-16 length", path);
            return nullptr;
        }
        const u32 wn = (flen - 2) / 2;
        if (wn == 0) {
            free(raw);
            *len = 0;
            char* empty = dup_n("", 0);
            if (!empty) set_err(err, cap, "out of memory");
            return empty;
        }
        for (u32 k = 0; k < wn; k++) {
            if (!raw[2 + 2 * (size_t)k] && !raw[3 + 2 * (size_t)k]) {
                free(raw);
                set_err(err, cap, "response file %s contains NUL", path);
                return nullptr;
            }
        }
        char* u = nullptr;
        const bool valid = utf8_from_utf16le(raw + 2, wn, &u, len);
        free(raw);
        if (!valid) set_err(err, cap, "response file %s is not valid UTF-16", path);
        else if (!u) set_err(err, cap, "out of memory");
        return u;
    }
    if (flen >= 3 && (u8)raw[0] == 0xEF && (u8)raw[1] == 0xBB && (u8)raw[2] == 0xBF) {
        memmove(raw, raw + 3, (size_t)flen - 3 + 1);
        flen -= 3;
    }
    if (flen > 0 && memchr(raw, 0, flen) != nullptr) {
        free(raw);
        set_err(err, cap, "response file %s contains NUL", path);
        return nullptr;
    }
    *len = flen;
    return raw;
}

bool expand_arg(Vec<char*>* out, const char* arg, const char* cwd, RspState* st, char* err, u32 cap) {
    if (arg[0] != '@') {
        if (out->count >= RSP_MAX_ARGS) {
            set_err(err, cap, "too many expanded arguments (>%u)", RSP_MAX_ARGS);
            return false;
        }
        const u32 alen = (u32)strlen(arg);
        if (alen > RSP_MAX_BYTES || st->total_bytes > RSP_MAX_BYTES - alen) {
            set_err(err, cap, "expanded arguments exceed %llu bytes", (unsigned long long)RSP_MAX_BYTES);
            return false;
        }
        if (!push_owned(out, dup_n(arg, alen))) {
            set_err(err, cap, "out of memory");
            return false;
        }
        st->total_bytes += alen;
        return true;
    }
    if (st->depth >= RSP_MAX_DEPTH) {
        set_err(err, cap, "response files nested deeper than %u (%s)", RSP_MAX_DEPTH, arg);
        return false;
    }
    char path[PATH_CAP], canon[PATH_CAP];
    if (!resolve_rsp_path(arg + 1, cwd, path, sizeof(path), canon, sizeof(canon), err, cap)) return false;
    for (u32 k = 0; k < st->depth; k++) {
        if (path_same(st->active[k], canon)) {
            set_err(err, cap, "response file cycle: %s", path);
            return false;
        }
    }
    if (st->files_read >= RSP_MAX_FILES) {
        set_err(err, cap, "too many response files (>%u)", RSP_MAX_FILES);
        return false;
    }
    st->files_read++;
    u32 len = 0;
    char* text = read_rsp(path, &len, err, cap);
    if (!text) return false;
    Vec<char*> toks = {};
    bool limit_hit = false, unsure = false;
    bool ok = st->gnu ? tokenize_gnu(text, len, &toks, RSP_MAX_ARGS, &limit_hit, &unsure)
                      : tokenize(text, len, &toks, RSP_MAX_ARGS, RSP_MAX_BYTES, &limit_hit);
    free(text);
    if (!ok && unsure) set_err(err, cap, "response file %s has an empty argument or an open quote", path);
    else if (!ok) set_err(err, cap, "%s", limit_hit ? "response file expansion limit exceeded" : "out of memory");
    if (ok) {
        str_copy(st->active[st->depth], sizeof(st->active[0]), canon);
        st->depth++;
        for (u32 i = 0; ok && i < toks.count; i++) ok = expand_arg(out, toks.data[i], cwd, st, err, cap);
        st->depth--;
    }
    str_list_free(&toks);
    return ok;
}

// ---- classification ----------------------------------------------------------------------------------------------

struct SepOpt {
    const char* name;
    bool cl;            // CL option: '/' or '-' prefix; else '-' only
};
// Options whose value may be the next argument (exact name match). Only forms verified to take a separate value are
// listed: consuming a value clang-cl doesn't would hide an input.
const SepOpt SEP_OPTS[] = {
    {"D", true},          {"U", true},          {"I", true},
    {"FI", true},         {"imsvc", true},      {"external:I", true},
    {"o", true},          {"Tc", true},         {"Tp", true},
    {"Fo:", true},        {"Fe:", true},        {"Fa:", true},
    {"Fi:", true},        {"Fp:", true},        {"winsysroot", true},
    {"vctoolsdir", true}, {"vctoolsversion", true}, {"winsdkdir", true},
    {"winsdkversion", true}, {"diasdkdir", true}, {"sourceDependencies", true},
    {"sourceDependencies:directives", true},
    {"Xclang", false},    {"mllvm", false},     {"x", false},
    {"target", false},    {"resource-dir", false},
    {"Xlinker", false},   {"Xclangas", false},  {"Xcuda-ptxas", false},
    {"G", false},         {"meabi", false},     {"mthread-model", false},
    {"darwin-target-variant", false},
};

const SepOpt* find_sep(const char* o, bool dash) {
    for (const SepOpt& s : SEP_OPTS)
        if ((s.cl || dash) && strcmp(o, s.name) == 0) return &s;
    return nullptr;
}

// GNU clang/clang++ options taking a separate next argument (after stripping one leading '-').
const char* const SEP_OPTS_GNU[] = {
    "D", "U", "I", "isystem", "iquote", "idirafter", "iprefix", "iwithprefix", "iwithprefixbefore",
    "isysroot", "-sysroot", "include", "imacros", "include-pch", "o", "x",
    "MF", "MT", "MQ", "Xclang", "Xpreprocessor", "Xassembler", "Xlinker", "mllvm",
    "target", "-target", "resource-dir", "gcc-toolchain", "-gcc-toolchain", "stdlib",
    "B", "L", "l", "F", "iframework", "G", "meabi", "mthread-model", "darwin-target-variant",
    "-config", "vfsoverlay", "ivfsoverlay", "serialize-diagnostics", "-serialize-diagnostics",
    "MJ", "fplugin", "fpass-plugin", "fsanitize-ignorelist", "fsanitize-blacklist",
};

bool is_sep_gnu(const char* o) {
    for (const char* s : SEP_OPTS_GNU)
        if (strcmp(o, s) == 0) return true;
    return false;
}

// File name part of a path (after the last separator or, on Windows, the drive colon).
const char* file_part(const char* path) {
    const char* f = path;
    for (const char* s = path; *s; s++) {
#ifdef _WIN32
        if (*s == ':' && s == path + 1) f = s + 1;
#endif
        if (is_sep(*s)) f = s + 1;
    }
    return f;
}

#ifndef _WIN32

// "clang", "clang++", "clang-cl", with a target in front ("x86_64-linux-gnu-") and / or a version behind ("-19").
// *known = false for every other name: "gcc" isn't clang, and "cc" / "c++" can be either.
u8 detect_flavor(const char* argv0, bool* known) {
    const char* base = file_part(argv0 ? argv0 : "");
    u32 len = (u32)strlen(base), v = len;
    while (v && ((base[v - 1] >= '0' && base[v - 1] <= '9') || base[v - 1] == '.')) v--;
    if (v && v < len && base[v - 1] == '-') len = v - 1;
    auto ends = [&](const char* name) {
        const u32 n = (u32)strlen(name);
        return len >= n && memcmp(base + len - n, name, n) == 0 && (len == n || base[len - n - 1] == '-');
    };
    *known = true;
    if (ends("clang-cl")) return CC_CL;
    *known = ends("clang") || ends("clang++");
    return CC_GNU;
}

#else

u8 detect_flavor(const char* argv0, bool* known) {
    *known = true;
    if (!argv0 || !*argv0) return CC_CL;
    const char* base = file_part(argv0);
    size_t len = strlen(base);
    if (len > 4 && _stricmp(base + len - 4, ".exe") == 0) len -= 4;
    if ((len == 5 && _strnicmp(base, "clang", 5) == 0) ||
        (len == 7 && _strnicmp(base, "clang++", 7) == 0))
        return CC_GNU;
    if ((len > 6 && _strnicmp(base + len - 6, "-clang", 6) == 0) ||
        (len > 8 && _strnicmp(base + len - 8, "-clang++", 8) == 0))
        return CC_GNU;
    return CC_CL;
}

#endif

bool is_wrapped(const char* s) { return (s[0] == '/' || s[0] == '-') && strncmp(s + 1, "clang:", 6) == 0; }

enum : i8 { NO_LANG = -1, LANG_C_HDR = 2, LANG_CXX_HDR = 3 };

struct Parse {
    CcArgs* a;
    bool compile;
    bool stop;              // /link: the rest belongs to the linker
    u32 nsrc;
    i32 src;
    i8 src_x;               // -x in effect for the source
    i8 cur_x;               // -x in effect now
    i8 force;               // /TC /TP
    bool obj_set;
    const char* obj;        // last /Fo / -o value
    bool md;
    const char* mf;
    const char* mt;
    bool mq;
    u32 n_mt;
    u32 n_yc, n_yu;         // /Yc[hdr] /Yu[hdr]
    bool y_minus;           // /Y-
    const char* fp;         // last /Fp value (null = none)
};

void nc(Parse* p, const char* fmt, ...) PRINTF_FMT(2, 3);
void nc(Parse* p, const char* fmt, ...) {
    p->a->cacheable = false;
    if (p->a->why[0]) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->a->why, sizeof(p->a->why), fmt, ap);
    va_end(ap);
}

void skip(Parse* p, u32 i) { p->a->skip.data[i] = 1; }

void add_input(Parse* p, u32 i) {
    if (p->nsrc++ == 0) {
        p->src = (i32)i;
        p->src_x = p->cur_x;
    }
}

void set_obj(Parse* p, const char* v, u32 oi, u32 vi) {
    p->obj_set = true;
    p->obj = v;
    skip(p, oi);
    skip(p, vi);
}

bool has_time_macro_text(const char* s) {
    return s && has_time_macro(s, (u32)strlen(s));
}

// Driver options (with one leading '/' or '-' stripped) that read untracked inputs, write sidecars, or conflict
// with simpbuild's injected remap flags anywhere in argv.
bool is_disallowed_opt(const char* o) {
    if (!strcmp(o, "Brepro-")) return true;
    static const char* const bad[] = {
        "gcodeview-command-line",
        "fdebug-compilation-dir",
        "ffile-prefix-map",
        "vfsoverlay",
        "ivfsoverlay",
        "include-pch",
        "-config",
        "fprofile-use",
        "fprofile-instr-use",
        "fprofile-sample-use",
        "fsanitize-ignorelist",
        "fsanitize-blacklist",
        "-coverage",
        "ftest-coverage",
        "gsplit-dwarf",
        "fsave-optimization-record",
        "foptimization-record-file",
        "MJ",
        "-serialize-diagnostics",
        "serialize-diagnostics",
        "fplugin",
        "fpass-plugin",
    };
    for (const char* b : bad)
        if (starts(o, b)) return true;
    return false;
}

// cc1 options passed through -Xclang that write other files, load plugins, read untracked inputs, or override remap.
void check_xclang(Parse* p, const char* v) {
    if (!strcmp(v, "--")) return nc(p, "-Xclang --");
    static const char* const bad[] = {
        "-ftime-trace", "-dependency-file", "-emit-", "-o", "-fmodule", "-include-pch",
        "-fsyntax-only", "-dump", "-MT", "-MQ", "-header-include",
        "-load", "-add-plugin", "-plugin", "-fplugin", "-fpass-plugin",
        "-vfsoverlay", "-ivfsoverlay",
        "-fprofile-use", "-fprofile-instr-use", "-fprofile-instrument-use", "-fprofile-sample-use",
        "-fsanitize-ignorelist", "-fsanitize-blacklist",
        "-ftest-coverage", "-coverage", "-gsplit-dwarf", "-split-dwarf",
        "-fsave-optimization-record", "-foptimization-record-file", "-opt-record-file",
        "-serialize-diagnostic", "-MJ",
        "-gcodeview-command-line", "-fdebug-compilation-dir", "-ffile-prefix-map",
    };
    for (const char* b : bad)
        if (starts(v, b)) return nc(p, "-Xclang %s", v);
    if (!strcmp(v, "-E") || !strcmp(v, "-S")) return nc(p, "-Xclang %s", v);
    if (has_time_macro_text(v)) p->a->has_time_macro_define = true;
}

// GNU driver options (after one leading '-') that read untracked inputs, write sidecars, or conflict with remap.
bool is_disallowed_opt_gnu(const char* o) {
    static const char* const bad[] = {
        "grecord-gcc-switches",
        "fdebug-compilation-dir",
        "ffile-prefix-map",
        "fmacro-prefix-map",
        "fdebug-prefix-map",
        "fcoverage-prefix-map",
        "vfsoverlay",
        "ivfsoverlay",
        "-config",
        "fprofile-use",
        "fprofile-instr-use",
        "fprofile-sample-use",
        "fsanitize-ignorelist",
        "fsanitize-blacklist",
        "-coverage",
        "ftest-coverage",
        "gsplit-dwarf",
        "fsave-optimization-record",
        "foptimization-record-file",
        "MJ",
        "-serialize-diagnostics",
        "serialize-diagnostics",
        "fplugin",
        "fpass-plugin",
        "ftime-trace",
        "fmodule",
        "save-temps",
        "fcrash-diagnostics-dir",
        "emit-ast",
        "emit-llvm",
        "-analyze",
#ifndef _WIN32
        "-rsp-quoting",         // response files are read above by the default rules
#endif
    };
    for (const char* b : bad)
        if (starts(o, b)) return true;
    return false;
}

void copy_tc_field(Parse* p, char* dst, u32 cap, const char* v, const char* opt) {
    if (strlen(v) >= cap) return nc(p, "%s value too long", opt);
    str_copy(dst, cap, v);
}

void set_x_gnu(Parse* p, const char* v) {
    if (!strcmp(v, "c")) p->cur_x = LANG_C;
    else if (!strcmp(v, "c++")) p->cur_x = LANG_CXX;
    else if (!strcmp(v, "c-header")) p->cur_x = LANG_C_HDR;
    else if (!strcmp(v, "c++-header")) p->cur_x = LANG_CXX_HDR;
    else if (!strcmp(v, "none")) p->cur_x = NO_LANG;
    else nc(p, "-x %s", v);
}

void option_value_gnu(Parse* p, const char* o, const char* v, u32 oi, u32 vi) {
    if (!strcmp(v, "--")) return nc(p, "-%s --", o);
    if (!strcmp(o, "D")) {
        if (has_time_macro_text(v)) p->a->has_time_macro_define = true;
        return;
    }
    if (!strcmp(o, "o")) return set_obj(p, v, oi, vi);
    if (!strcmp(o, "x")) return set_x_gnu(p, v);
    if (!strcmp(o, "MF")) {
        p->mf = v;
        skip(p, oi);
        skip(p, vi);
        return;
    }
    if (!strcmp(o, "MT") || !strcmp(o, "MQ")) {
        p->mt = v;
        p->mq = (o[1] == 'Q');
        p->n_mt++;
        skip(p, oi);
        skip(p, vi);
        return;
    }
    if (!strcmp(o, "target") || !strcmp(o, "-target"))
        return copy_tc_field(p, p->a->target, sizeof(p->a->target), v, o);
    if (!strcmp(o, "-sysroot") || !strcmp(o, "isysroot"))
        return copy_tc_field(p, p->a->sysroot, sizeof(p->a->sysroot), v, o);
    if (!strcmp(o, "stdlib"))
        return copy_tc_field(p, p->a->stdlib, sizeof(p->a->stdlib), v, o);
    if (!strcmp(o, "gcc-toolchain") || !strcmp(o, "-gcc-toolchain"))
        return copy_tc_field(p, p->a->gcc_toolchain, sizeof(p->a->gcc_toolchain), v, o);
    if (!strcmp(o, "include-pch")) {
        p->n_yu++;
        p->fp = v;
        return;
    }
    if (!strcmp(o, "Xclang")) return check_xclang(p, v);
    if (!strcmp(o, "Xpreprocessor")) return nc(p, "-Xpreprocessor");
    if (is_disallowed_opt_gnu(o)) return nc(p, "-%s", o);
}

void option_joined_gnu(Parse* p, const char* o, u32 i) {
    if (is_disallowed_opt_gnu(o)) {
        nc(p, "-%s", o);
        return;
    }
    if (!strcmp(o, "c")) {
        p->compile = true;
    } else if (!strcmp(o, "MD") || !strcmp(o, "MMD")) {
        p->md = true;
        skip(p, i);
    } else if (starts(o, "MF")) {
        p->mf = o + 2;
        skip(p, i);
    } else if (starts(o, "MT") || starts(o, "MQ")) {
        p->mt = o + 2;
        p->mq = (o[1] == 'Q');
        p->n_mt++;
        skip(p, i);
    } else if (!strcmp(o, "M") || !strcmp(o, "MM") || !strcmp(o, "MG")) {
        nc(p, "-%s (dependencies only)", o);
    } else if (!strcmp(o, "E") || !strcmp(o, "S") || !strcmp(o, "fsyntax-only") || !strcmp(o, "###") ||
               !strcmp(o, "fdriver-only")) {
        nc(p, "-%s", o);
    } else if (o[0] == 'o' && o[1] && !starts(o, "objcmt")) {
        set_obj(p, o + 1, i, i);
    } else if (o[0] == 'x' && o[1]) {
        set_x_gnu(p, o + 1);
    } else if (starts(o, "-target=")) {
        copy_tc_field(p, p->a->target, sizeof(p->a->target), o + 8, "--target");
    } else if (starts(o, "-sysroot=")) {
        copy_tc_field(p, p->a->sysroot, sizeof(p->a->sysroot), o + 9, "--sysroot");
    } else if (starts(o, "isysroot") && o[8]) {
        copy_tc_field(p, p->a->sysroot, sizeof(p->a->sysroot), o + 8, "-isysroot");
    } else if (starts(o, "stdlib=")) {
        copy_tc_field(p, p->a->stdlib, sizeof(p->a->stdlib), o + 7, "-stdlib");
    } else if (starts(o, "-gcc-toolchain=")) {
        copy_tc_field(p, p->a->gcc_toolchain, sizeof(p->a->gcc_toolchain), o + 15, "--gcc-toolchain");
    } else if (starts(o, "include-pch") && o[11]) {
        p->n_yu++;
        p->fp = o + 11;
    } else if (o[0] == 'D' && o[1]) {
        if (has_time_macro_text(o + 1)) p->a->has_time_macro_define = true;
    }
}

void set_x(Parse* p, const char* v) {
    if (!strcmp(v, "c")) p->cur_x = LANG_C;
    else if (!strcmp(v, "c++")) p->cur_x = LANG_CXX;
    else nc(p, "-x %s", v);
}

// `o` = option name after its '/' or '-' with the separate value v (at index vi).
void option_value(Parse* p, const char* o, const char* v, u32 oi, u32 vi) {
    if (!strcmp(v, "--")) return nc(p, "-%s --", o);
    if (!strcmp(o, "D")) {
        if (has_time_macro_text(v)) p->a->has_time_macro_define = true;
        return;
    }
    if (!strcmp(o, "o") || !strcmp(o, "Fo:")) return set_obj(p, v, oi, vi);
    if (!strcmp(o, "Tc") || !strcmp(o, "Tp")) return nc(p, "/%s<file>", o);
    if (!strcmp(o, "x")) return set_x(p, v);
    if (!strcmp(o, "Fp:")) {
        p->fp = v;
        return;
    }
    if (!strcmp(o, "Fe:") || !strcmp(o, "Fa:") || !strcmp(o, "Fi:")) return nc(p, "/%s", o);
    if (starts(o, "sourceDependencies")) return nc(p, "/%s", o);
    if (!strcmp(o, "Xclang")) return check_xclang(p, v);
}

// Joined options (o = after the '/' or '-').
void option_joined(Parse* p, const char* o, u32 i) {
    if (is_disallowed_opt(o)) {
        nc(p, "-%s", o);
        return;
    }
    if (!strcmp(o, "c")) {
        p->compile = true;
    } else if (!strcmp(o, "TC")) {
        p->force = LANG_C;
    } else if (!strcmp(o, "TP")) {
        p->force = LANG_CXX;
    } else if (starts(o, "Tc") || starts(o, "Tp")) {
        nc(p, "/%.2s<file>", o);
    } else if (starts(o, "Fo:")) {
        set_obj(p, o + 3, i, i);
    } else if (starts(o, "Fo")) {
        set_obj(p, o + 2, i, i);
    } else if (starts(o, "Fd")) {
        skip(p, i);
    } else if (o[0] == 'o' && !starts(o, "openmp") && !starts(o, "object-file-name")) {
        set_obj(p, o + 1, i, i);
    } else if (starts(o, "x")) {
        set_x(p, o + 1);
    } else if (starts(o, "Fp")) {
        p->fp = o + (starts(o, "Fp:") ? 3 : 2);
    } else if (starts(o, "FA") || starts(o, "Fa") || starts(o, "Fe") || starts(o, "Fm") || starts(o, "Fi")) {
        nc(p, "/%.2s", o);
    } else if (starts(o, "Yc")) {
        p->n_yc++;
    } else if (starts(o, "Yu")) {
        p->n_yu++;
    } else if (!strcmp(o, "Y-")) {
        p->y_minus = true;
    } else if (!strcmp(o, "E") || !strcmp(o, "EP") || !strcmp(o, "P") || !strcmp(o, "Zs") ||
               !strcmp(o, "fsyntax-only") || !strcmp(o, "emit-ast") || !strcmp(o, "###") ||
               !strcmp(o, "fdriver-only")) {
        nc(p, "/%s", o);
    } else if ((starts(o, "analyze") && strcmp(o, "analyze-")) || starts(o, "-analyze")) {
        nc(p, "/%s", o);
    } else if (starts(o, "ftime-trace") || starts(o, "fmodule") || starts(o, "save-") ||
               starts(o, "fcrash-diagnostics-dir")) {
        nc(p, "-%s", o);
    } else if (starts(o, "link")) {
        nc(p, "/link");
        p->stop = true;
    } else if (starts(o, "doc") || starts(o, "sourceDependencies")) {
        nc(p, "/%s", o);
    } else if (starts(o, "showIncludes")) {
        p->a->show_includes = true;
    } else if (o[0] == 'D' && o[1]) {
        if (has_time_macro_text(o + 1)) p->a->has_time_macro_define = true;
    }
}

// /clang:<w> at index i; returns the last index consumed.
u32 option_wrapped(Parse* p, const char* w, u32 i) {
    CcArgs* a = p->a;
    if (!strcmp(w, "-MD") || !strcmp(w, "-MMD")) {
        p->md = true;
        skip(p, i);
        return i;
    }
    if (starts(w, "-MF") || starts(w, "-MT") || starts(w, "-MQ")) {
        skip(p, i);
        const char* v = w + 3;
        if (!*v) {
            if (i + 1 >= a->argv.count || !is_wrapped(a->argv.data[i + 1])) {
                nc(p, "/clang:%s without a value", w);
                return i;
            }
            skip(p, ++i);
            v = a->argv.data[i] + 7;
        }
        if (w[2] == 'F') {
            p->mf = v;
        } else {
            p->mt = v;
            p->mq = (w[2] == 'Q');
            p->n_mt++;
        }
        return i;
    }
    if (!strcmp(w, "-Xclang")) {
        if (i + 1 >= a->argv.count || !is_wrapped(a->argv.data[i + 1])) {
            nc(p, "/clang:-Xclang without a value");
            return i;
        }
        check_xclang(p, a->argv.data[++i] + 7);
        return i;
    }
    if (starts(w, "-Xclang")) {
        check_xclang(p, w + 7);
        return i;
    }
    if (!strcmp(w, "-D")) {
        if (i + 1 < a->argv.count && is_wrapped(a->argv.data[i + 1])) {
            if (has_time_macro_text(a->argv.data[++i] + 7)) p->a->has_time_macro_define = true;
        }
        return i;
    }
    if (starts(w, "-D")) {
        if (has_time_macro_text(w + 2)) p->a->has_time_macro_define = true;
        return i;
    }
    if ((w[0] == '-' || w[0] == '/') && is_disallowed_opt(w + 1)) {
        nc(p, "/clang:%s", w);
        return i;
    }
    if (!strcmp(w, "-M") || !strcmp(w, "-MM")) {
        nc(p, "/clang:%s (dependencies only)", w);
    } else if (!strcmp(w, "-c")) {
        p->compile = true;
    } else if (!strcmp(w, "-E") || !strcmp(w, "-S") || !strcmp(w, "-###") || starts(w, "-o") || starts(w, "-x") ||
               starts(w, "-fsyntax-only") || starts(w, "-emit-") || starts(w, "-save-") ||
               starts(w, "-ftime-trace") || starts(w, "-fmodule") || starts(w, "--analyze") ||
               starts(w, "-fcrash-diagnostics-dir") || starts(w, "-fdriver-only")) {
        nc(p, "/clang:%s", w);
    }
    return i;
}

bool ext_is(const char* ext, const char* const* list, u32 n) {
    for (u32 i = 0; i < n; i++)
        if (!strcmp(ext, list[i])) return true;
    return false;
}

// PCH classification (DESIGN.md §9.2), after everything else: sets a->pch only when the command is otherwise
// cacheable.
void finish_pch(Parse* p) {
    CcArgs* a = p->a;
    if (p->y_minus) return nc(p, "/Y- (PCH)");
    if (!p->n_yc && !p->n_yu && !p->fp) return;
    if (p->n_yc && p->n_yu) return nc(p, "/Yc with /Yu");
    if (p->n_yc + p->n_yu > 1) return nc(p, "%u /Yc / /Yu", p->n_yc + p->n_yu);
    if (!p->n_yc && !p->n_yu) return nc(p, "/Fp without /Yc or /Yu");
    if (!p->fp) return nc(p, "%s without /Fp", p->n_yc ? "/Yc" : "/Yu");
    const char* fp = p->fp;
    const char* name = file_part(fp);
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return nc(p, "/Fp%s", fp);
    char path[PATH_CAP];
    const int n = snprintf(path, sizeof(path), strchr(name, '.') ? "%s" : "%s.pch", fp);
    if (n < 0 || (u32)n >= sizeof(path)) return nc(p, "PCH path too long");
    if (path_has_reserved_component(path) || path_is_device(path) || path_has_ctrl(path))
        return nc(p, "reserved PCH path: %s", path);
    if (!a->cacheable) return;
    str_copy(a->pch_path, sizeof(a->pch_path), path);
    a->pch = p->n_yu ? PCH_USE : PCH_CREATE;
    if (a->pch == PCH_CREATE) nc(p, "/Yc (PCH create)");
}

void finish(Parse* p) {
    CcArgs* a = p->a;
    if (p->stop) return;
    if (!p->compile) nc(p, "no -c");
    if (p->nsrc == 0) return nc(p, "no source");
    if (p->nsrc > 1) return nc(p, "%u sources", p->nsrc);
    const char* src = a->argv.data[p->src];
    if (!strcmp(src, "-")) return nc(p, "source from stdin");
    if (strlen(src) >= PATH_CAP) return nc(p, "source path too long");
    if (path_has_reserved_component(src) || path_is_device(src) || path_has_ctrl(src))
        return nc(p, "reserved source path: %s", src);

    const char* name = file_part(src);
    const char* dot = strrchr(name, '.');
    const char* ext = dot ? dot + 1 : "";
    static const char* const c_ext[] = {"c"};
    static const char* const cxx_ext[] = {"C", "cc", "CC", "cp", "cpp", "CPP", "cxx", "CXX", "c++", "C++"};
    static const char* const forced_ext[] = {"h", "H", "hh", "hpp", "hxx", "inl", "ipp", "inc"};
    const bool known_c = dot && ext_is(ext, c_ext, ARRAY_COUNT(c_ext));
    const bool known_cxx = dot && ext_is(ext, cxx_ext, ARRAY_COUNT(cxx_ext));
    const i8 forced = p->src_x != NO_LANG ? p->src_x : p->force;
    if (forced != NO_LANG) {
        if (!known_c && !known_cxx && dot && !ext_is(ext, forced_ext, ARRAY_COUNT(forced_ext)))
            return nc(p, "source extension .%s", ext);
        a->lang = (u8)forced;
    } else if (known_c) {
        a->lang = LANG_C;
    } else if (known_cxx) {
        a->lang = LANG_CXX;
    } else {
        return dot ? nc(p, "source extension .%s", ext) : nc(p, "source without extension");
    }

    // Object: "<stem>.obj" derived from the source name, in the cwd or the /Fo directory.
    const u32 stem_len = dot ? (u32)(dot - name) : (u32)strlen(name);
    int n;
    const char* o = p->obj_set ? p->obj : "";
    if (!*o) {
        n = snprintf(a->obj, sizeof(a->obj), "%.*s.obj", (int)stem_len, name);
    } else if (is_sep(o[strlen(o) - 1])) {
        n = snprintf(a->obj, sizeof(a->obj), "%s%.*s.obj", o, (int)stem_len, name);
    } else {
        const char* of = file_part(o);
        if (!*of || !strcmp(of, ".") || !strcmp(of, "..")) return nc(p, "/Fo%s", o);
        n = snprintf(a->obj, sizeof(a->obj), strchr(of, '.') ? "%s" : "%s.obj", o);
    }
    if (n < 0 || (u32)n >= sizeof(a->obj)) return nc(p, "object path too long");
    if (path_has_reserved_component(a->obj) || path_is_device(a->obj) || path_has_ctrl(a->obj))
        return nc(p, "reserved object path: %s", a->obj);

    if (p->md) {
        if (!p->mf) return nc(p, "-MD without -MF");
        if (p->n_mt > 1) return nc(p, "%u -MT / -MQ", p->n_mt);
        if (strlen(p->mf) >= sizeof(a->depfile) || (p->mt && strlen(p->mt) >= sizeof(a->dep_target)))
            return nc(p, "depfile path too long");
        if (!*p->mf) return nc(p, "empty -MF");
        if (path_has_reserved_component(p->mf) || path_is_device(p->mf) || path_has_ctrl(p->mf))
            return nc(p, "reserved depfile path: %s", p->mf);
        str_copy(a->depfile, sizeof(a->depfile), p->mf);
        if (p->mt) {
            str_copy(a->dep_target, sizeof(a->dep_target), p->mt);
            a->dep_quote = p->mq;
        }
    }
    finish_pch(p);
    if (a->cacheable || a->pch == PCH_CREATE) a->src_index = p->src;
}

void finish_gnu(Parse* p) {
    CcArgs* a = p->a;
    const bool is_hdr = p->src_x == LANG_C_HDR || p->src_x == LANG_CXX_HDR;
    if (!p->compile && !is_hdr) nc(p, "no -c");
    if (p->nsrc == 0) return nc(p, "no source");
    if (p->nsrc > 1) return nc(p, "%u sources", p->nsrc);
    const char* src = a->argv.data[p->src];
    if (!strcmp(src, "-")) return nc(p, "source from stdin");
    if (strlen(src) >= PATH_CAP) return nc(p, "source path too long");
    if (path_has_reserved_component(src) || path_is_device(src) || path_has_ctrl(src))
        return nc(p, "reserved source path: %s", src);

    const char* name = file_part(src);
    const char* dot = strrchr(name, '.');
    const char* ext = dot ? dot + 1 : "";
    static const char* const c_ext[] = {"c"};
    static const char* const cxx_ext[] = {"C", "cc", "CC", "cp", "cpp", "CPP", "cxx", "CXX", "c++", "C++"};
    static const char* const forced_ext[] = {"h", "H", "hh", "hpp", "hxx", "inl", "ipp", "inc"};
    const bool known_c = dot && ext_is(ext, c_ext, ARRAY_COUNT(c_ext));
    const bool known_cxx = dot && ext_is(ext, cxx_ext, ARRAY_COUNT(cxx_ext));
    if (is_hdr) {
        a->lang = p->src_x == LANG_C_HDR ? LANG_C : LANG_CXX;
    } else if (p->src_x != NO_LANG) {
        if (!known_c && !known_cxx && dot && !ext_is(ext, forced_ext, ARRAY_COUNT(forced_ext)))
            return nc(p, "source extension .%s", ext);
        a->lang = (u8)p->src_x;
    } else if (known_c) {
        a->lang = LANG_C;
    } else if (known_cxx) {
        a->lang = LANG_CXX;
    } else {
        return dot ? nc(p, "source extension .%s", ext) : nc(p, "source without extension");
    }

    // Object: "-o <file>" verbatim (GNU clang does not append an extension), else "<stem>.o".
    const u32 stem_len = dot ? (u32)(dot - name) : (u32)strlen(name);
    int n;
    if (!p->obj_set) {
        if (is_hdr) return nc(p, "-x header without -o");
        n = snprintf(a->obj, sizeof(a->obj), "%.*s.o", (int)stem_len, name);
    } else {
        const char* o = p->obj ? p->obj : "";
        if (!*o || !strcmp(o, "-") || is_sep(o[strlen(o) - 1])) return nc(p, "-o %s", o);
        const char* of = file_part(o);
        if (!*of || !strcmp(of, ".") || !strcmp(of, "..")) return nc(p, "-o %s", o);
        n = snprintf(a->obj, sizeof(a->obj), "%s", o);
    }
    if (n < 0 || (u32)n >= sizeof(a->obj)) return nc(p, "object path too long");
    if (path_has_reserved_component(a->obj) || path_is_device(a->obj) || path_has_ctrl(a->obj))
        return nc(p, "reserved object path: %s", a->obj);

    if (p->md) {
        if (!p->mf) return nc(p, "-MD without -MF");
        if (p->n_mt > 1) return nc(p, "%u -MT / -MQ", p->n_mt);
        if (strlen(p->mf) >= sizeof(a->depfile) || (p->mt && strlen(p->mt) >= sizeof(a->dep_target)))
            return nc(p, "depfile path too long");
        if (!*p->mf) return nc(p, "empty -MF");
        if (path_has_reserved_component(p->mf) || path_is_device(p->mf) || path_has_ctrl(p->mf))
            return nc(p, "reserved depfile path: %s", p->mf);
        str_copy(a->depfile, sizeof(a->depfile), p->mf);
        if (p->mt) {
            str_copy(a->dep_target, sizeof(a->dep_target), p->mt);
            a->dep_quote = p->mq;
        }
    }

    if (is_hdr) {
        if (p->n_yu > 0) return nc(p, "-x header with -include-pch");
        if (a->cacheable) {
            str_copy(a->pch_path, sizeof(a->pch_path), a->obj);
            a->pch = PCH_CREATE;
            nc(p, "-x header (PCH create)");
        }
    } else if (p->n_yu > 0) {
        if (p->n_yu > 1) return nc(p, "%u -include-pch", p->n_yu);
        const char* fp = p->fp ? p->fp : "";
        const char* fn = file_part(fp);
        if (!*fn || !strcmp(fn, ".") || !strcmp(fn, "..")) return nc(p, "-include-pch %s", fp);
        if (strlen(fp) >= sizeof(a->pch_path)) return nc(p, "PCH path too long");
        if (path_has_reserved_component(fp) || path_is_device(fp) || path_has_ctrl(fp))
            return nc(p, "reserved PCH path: %s", fp);
        if (a->cacheable) {
            str_copy(a->pch_path, sizeof(a->pch_path), fp);
            a->pch = PCH_USE;
        }
    }
    if (a->cacheable || a->pch == PCH_CREATE) a->src_index = p->src;
}

// The "--" right before the source, if any (after "--" everything is an input, so with exactly one source the
// separator can only be there).
i32 separator_index(const CcArgs* a) {
    const i32 s = a->src_index;
    return s > 1 && !strcmp(a->argv.data[s - 1], "--") ? s - 1 : -1;
}

bool push_cmd_arg(Vec<char>* cmd, const char* arg) {
    const u32 before = cmd->count;
    cmdline_arg(cmd, arg);
    return cmd->data != nullptr && cmd->count > before;
}

bool arg_joined(Vec<char>* cmd, Vec<char>* tmp, const char* a, const char* b, const char* c = "") {
    tmp->count = 0;
    if (!vec_append_str(tmp, a) || !vec_append_str(tmp, b) || !vec_append_str(tmp, c) || !tmp->data)
        return false;
    return push_cmd_arg(cmd, tmp->data);
}

// <opt><root>\= for both spellings of the root's separators, the root's own first (Linux: there is only '/').
bool push_prefix_maps(Vec<char>* cmdline, Vec<char>* tmp, const char* opt, const char* root) {
#ifdef _WIN32
    const bool fwd = strchr(root, '/') != nullptr && strchr(root, '\\') == nullptr;
    char other[PATH_CAP];
    str_copy(other, sizeof(other), root);
    for (char* p = other; *p; p++)
        if (*p == (fwd ? '/' : '\\')) *p = fwd ? '\\' : '/';
    return arg_joined(cmdline, tmp, opt, root, fwd ? "/=" : "\\=") &&
           arg_joined(cmdline, tmp, opt, other, fwd ? "\\=" : "/=");
#else
    return arg_joined(cmdline, tmp, opt, root, "/=");
#endif
}

}   // namespace

bool cc_parse(CcArgs* a, int argc, const char* const* argv, const char* cwd, char* err, u32 cap) {
    memset(a, 0, sizeof(*a));
    a->src_index = -1;
    if (err && cap) err[0] = 0;
    if (argc < 1 || !argv || !argv[0]) {
        snprintf(a->why, sizeof(a->why), "no compiler");
        return true;
    }
    bool known_compiler;
    a->flavor = detect_flavor(argv[0], &known_compiler);
    RspState st = {};
#ifndef _WIN32
    st.gnu = a->flavor == CC_GNU;
#endif
    const u32 a0_len = (u32)strlen(argv[0]);
    bool ok = push_owned(&a->argv, dup_n(argv[0], a0_len));
    if (!ok) set_err(err, cap, "out of memory");
    else st.total_bytes = a0_len;
    for (int i = 1; ok && i < argc; i++) ok = expand_arg(&a->argv, argv[i] ? argv[i] : "", cwd, &st, err, cap);
    if (ok && !vec_reserve(&a->skip, a->argv.count)) {
        set_err(err, cap, "out of memory");
        ok = false;
    }
    if (!ok) {
        cc_free(a);
        return false;
    }
    a->skip.count = a->argv.count;
    memset(a->skip.data, 0, a->skip.count);

    a->cacheable = true;
    Parse p = {};
    p.a = a;
    p.src = -1;
    p.src_x = p.cur_x = p.force = NO_LANG;
    if (!known_compiler) nc(&p, "not clang: %.100s", file_part(argv[0]));
    bool inputs_only = false;
    const u32 n = a->argv.count;
    if (a->flavor == CC_GNU) {
        for (u32 i = 1; i < n; i++) {
            const char* s = a->argv.data[i];
            if (inputs_only) {
                add_input(&p, i);
                continue;
            }
            if (!strcmp(s, "--")) {
                inputs_only = true;
                continue;
            }
            if (s[0] != '-' || !s[1]) {
                add_input(&p, i);
                continue;
            }
            const char* o = s + 1;
            if (is_sep_gnu(o)) {
                if (i + 1 >= n) {
                    nc(&p, "%s without a value", s);
                    continue;
                }
                option_value_gnu(&p, o, a->argv.data[i + 1], i, i + 1);
                i++;
                continue;
            }
            option_joined_gnu(&p, o, i);
        }
        finish_gnu(&p);
    } else {
        for (u32 i = 1; i < n && !p.stop; i++) {
            const char* s = a->argv.data[i];
            if (inputs_only) {
                add_input(&p, i);
                continue;
            }
            if (!strcmp(s, "--")) {
                inputs_only = true;
                continue;
            }
            if ((s[0] != '-' && s[0] != '/') || !s[1]) {
                add_input(&p, i);
                continue;
            }
            const char* o = s + 1;
            if (starts(o, "clang:")) {
                i = option_wrapped(&p, o + 6, i);
                continue;
            }
            if (find_sep(o, s[0] == '-')) {
                if (i + 1 >= n) {
                    nc(&p, "%s without a value", s);
                    continue;
                }
                option_value(&p, o, a->argv.data[i + 1], i, i + 1);
                i++;
                continue;
            }
            option_joined(&p, o, i);
        }
        finish(&p);
    }
    if (!a->cacheable && a->pch != PCH_CREATE) a->src_index = -1;
    return true;
}

void cc_free(CcArgs* a) {
    str_list_free(&a->argv);
    vec_free(&a->skip);
}

// Options whose value is only a path clang looks files up through (include dirs, forced includes, the PCH): the
// root in them never reaches the object (file names are remapped, contents are identified separately), so it is
// replaced by ROOT_TOKEN in the key. Every other argument is hashed verbatim: a root inside a -D value or another
// flag can end up in the object as text (e.g. -DTEST_EXE="K:/wt1/build/x.exe"), so it must keep worktrees apart.
// Joined-only options (/Yu, /Yc, /Fp) never mark the next argument as a path.
struct PathOpt {
    const char* prefix;
    bool takes_sep;
};

// *value_off = where the value starts in s (the length of the option's name).
static bool match_path_option(u8 flavor, const char* s, u32 len, bool* next_is_path, u32* value_off) {
    static const PathOpt OPTS_CL[] = {
        {"/external:I", true},     {"-external:I", true},
        {"-clang:-isystem", true}, {"/clang:-isystem", true},
        {"-clang:-I", true},       {"/clang:-I", true},
        {"-imsvc", true},          {"/imsvc", true},
        {"-isystem", true},        {"-I", true},           {"/I", true},
        {"/FI", true},             {"-FI", true},
        {"/Fp:", true},            {"-Fp:", true},
        {"/Fp", false},            {"-Fp", false},
        {"/Yu", false},            {"-Yu", false},
        {"/Yc", false},            {"-Yc", false},
    };
    static const PathOpt OPTS_GNU[] = {
        {"--sysroot=", false},     {"--sysroot", true},    {"-isysroot", true},
        {"-include-pch", true},    {"-include", true},     {"-isystem", true},
        {"-iquote", true},         {"-idirafter", true},   {"-I", true},
    };
    const PathOpt* opts = flavor == CC_GNU ? OPTS_GNU : OPTS_CL;
    const u32 count = flavor == CC_GNU ? (u32)ARRAY_COUNT(OPTS_GNU) : (u32)ARRAY_COUNT(OPTS_CL);
    for (u32 i = 0; i < count; i++) {
        const PathOpt& o = opts[i];
        const u32 n = (u32)strlen(o.prefix);
        if (strncmp(s, o.prefix, n) == 0) {
            *next_is_path = o.takes_sep && n == len;
            *value_off = n;
            return true;
        }
    }
    *next_is_path = false;
    return false;
}

void cc_hash_args(const CcArgs* a, const char* root, Hasher* h) {
    const i32 sep = separator_index(a);
    const bool replace = root && *root;
    Vec<char> buf = {};
    bool value_is_path = false;     // previous argument was a separate-value path option without a joined value
    for (u32 i = 1; i < a->argv.count; i++) {
        const char* s = a->argv.data[i];
        const u32 len = (u32)strlen(s);
        bool next_is_path = false;
        u32 off = 0;
        const bool opt_is_path = !value_is_path && match_path_option(a->flavor, s, len, &next_is_path, &off);
        const bool is_path = value_is_path || opt_is_path;
        value_is_path = next_is_path;
        if ((i < a->skip.count && a->skip.data[i]) || (i32)i == a->src_index || (i32)i == sep) continue;
        if (!replace || !is_path) {
            hasher_str_n(h, s, len);
            continue;
        }
        buf.count = 0;
        // The name apart: on Linux "-I/wt" would look like a path "I/wt" that only ends in the root's name.
        if (!vec_append(&buf, s, off) || !text_replace_path(&buf, s + off, len - off, root, ROOT_TOKEN) || !buf.data) {
            h->ok = false;      // out of memory, or (Linux) ROOT_TOKEN in it: the key becomes all-zero (never valid)
            break;
        }
        hasher_str_n(h, buf.data, buf.count);
    }
    vec_free(&buf);
}

void cc_run_cmdline(const CcArgs* a, const RunSpec* rs, Vec<char>* cmdline) {
    if (!a->argv.count) return;
    bool ok = push_cmd_arg(cmdline, a->argv.data[0]);
    if (a->src_index < 0) {     // not cacheable (and not PCH_CREATE): everything as parsed
        for (u32 i = 1; ok && i < a->argv.count; i++) ok = push_cmd_arg(cmdline, a->argv.data[i]);
        if (!ok) vec_free(cmdline);
        return;
    }
    const RunSpec none = {};
    if (!rs) rs = &none;        // the parsed outputs, no remap
    const i32 sep = separator_index(a);
    const i32 at = sep >= 0 ? sep : a->src_index;
    Vec<char> tmp = {};
    for (u32 i = 1; ok && i < a->argv.count; i++) {
        if ((i32)i == at) {
            const char* obj = rs->obj ? rs->obj : a->obj;
            const char* dep = rs->depfile ? rs->depfile : a->depfile;
            const char* target = rs->dep_target ? rs->dep_target : a->dep_target;
            const bool quote = rs->dep_target ? rs->dep_quote : a->dep_quote;
            if (a->flavor == CC_GNU) {
                ok = ok && push_cmd_arg(cmdline, "-o") && push_cmd_arg(cmdline, obj);
                if (ok && *dep) {
                    ok = push_cmd_arg(cmdline, "-MD") && push_cmd_arg(cmdline, "-MF") && push_cmd_arg(cmdline, dep);
                    if (ok && *target) {
                        ok = push_cmd_arg(cmdline, quote ? "-MQ" : "-MT") && push_cmd_arg(cmdline, target);
                    }
                }
                if (ok && rs->root && *rs->root && !strchr(rs->root, '=')) {
                    char root[PATH_CAP];
                    str_copy(root, sizeof(root), rs->root);
                    u32 rl = (u32)strlen(root);
                    while (rl > 0 && is_sep(root[rl - 1])) root[--rl] = 0;
                    if (rl > 0) {
                        ok = ok && push_prefix_maps(cmdline, &tmp, "-ffile-prefix-map=", root);
                        ok = ok && push_cmd_arg(cmdline, "-fdebug-compilation-dir=.") &&
                             push_cmd_arg(cmdline, "-gno-record-gcc-switches");
                    }
                }
            } else {
                ok = ok && arg_joined(cmdline, &tmp, "/Fo", obj);
                if (ok && *dep) {
                    ok = push_cmd_arg(cmdline, "-clang:-MD") && arg_joined(cmdline, &tmp, "-clang:-MF", dep);
                    if (ok && *target) {
                        ok = arg_joined(cmdline, &tmp, quote ? "-clang:-MQ" : "-clang:-MT", target);
                    }
                }
                if (ok && rs->root && *rs->root && !strchr(rs->root, '=')) {
                    char root[PATH_CAP];
                    str_copy(root, sizeof(root), rs->root);
                    u32 rl = (u32)strlen(root);
                    while (rl > 0 && is_sep(root[rl - 1])) root[--rl] = 0;
                    if (rl > 0) {
                        ok = push_cmd_arg(cmdline, "/Brepro");
                        ok = ok && push_prefix_maps(cmdline, &tmp, "-clang:-ffile-prefix-map=", root);
                        ok = ok && push_cmd_arg(cmdline, "-clang:-gno-codeview-command-line") &&
                             push_cmd_arg(cmdline, "-clang:-fdebug-compilation-dir=.");
                    }
                }
            }
        }
        if (i < a->skip.count && a->skip.data[i]) continue;
        ok = ok && push_cmd_arg(cmdline, a->argv.data[i]);
    }
    vec_free(&tmp);
    if (!ok) vec_free(cmdline);
}

void str_list_free(Vec<char*>* v) {
    for (u32 i = 0; i < v->count; i++) free(v->data[i]);
    vec_free(v);
}

}   // namespace sb
