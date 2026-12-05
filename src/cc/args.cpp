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
constexpr u64 RSP_MAX_BYTES = 64 * MiB;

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
bool tokenize(const char* s, u32 n, Vec<char*>* out) {
    Vec<char> tok = {};
    bool in_tok = false, quoted = false, ok = true;
    auto put = [&](char c, u32 times) {
        for (u32 k = 0; k < times && ok; k++) ok = vec_push(&tok, c);
    };
    auto emit = [&]() {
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
                if (k & 1) {
                    put('"', 1);
                    i++;
                }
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

// Reads a response file as UTF-8 text (BOM handling: UTF-8 stripped, UTF-16 LE converted).
char* read_rsp(const char* name, const char* cwd, u32* len, char* err, u32 cap) {
    char path[PATH_CAP];
    const bool absolute = is_sep(name[0]) || (name[0] && name[1] == ':');
    int n;
    if (absolute || !cwd || !*cwd) {
        n = snprintf(path, sizeof(path), "%s", name);
    } else {
        const size_t cl = strlen(cwd);
        n = snprintf(path, sizeof(path), "%s%s%s", cwd, is_sep(cwd[cl - 1]) ? "" : "\\", name);
    }
    if (n < 0 || (u32)n >= sizeof(path)) {
        set_err(err, cap, "response file path too long: %s", name);
        return nullptr;
    }
    u32 flen = 0;
    char* raw = file_read_all(path, RSP_MAX_BYTES, &flen);
    if (!raw) {
        set_err(err, cap, "can't read response file %s", path);
        return nullptr;
    }
    if (flen >= 2 && (u8)raw[0] == 0xFF && (u8)raw[1] == 0xFE) {
        const u32 wn = (flen - 2) / 2;
        wchar_t* w = (wchar_t*)malloc(((size_t)wn + 1) * sizeof(wchar_t));
        char* u = nullptr;
        if (w) {
            memcpy(w, raw + 2, (size_t)wn * sizeof(wchar_t));
            w[wn] = 0;
            u = wn ? utf8_dup(w, wn) : dup_n("", 0);
            free(w);
        }
        free(raw);
        if (!u) {
            set_err(err, cap, "response file %s is not valid UTF-16", path);
            return nullptr;
        }
        *len = (u32)strlen(u);
        return u;
    }
    if (flen >= 3 && (u8)raw[0] == 0xEF && (u8)raw[1] == 0xBB && (u8)raw[2] == 0xBF) {
        memmove(raw, raw + 3, (size_t)flen - 3 + 1);
        flen -= 3;
    }
    *len = flen;
    return raw;
}

bool expand_arg(Vec<char*>* out, const char* arg, const char* cwd, u32 depth, char* err, u32 cap) {
    if (arg[0] != '@') {
        if (push_owned(out, dup_n(arg, (u32)strlen(arg)))) return true;
        set_err(err, cap, "out of memory");
        return false;
    }
    if (depth >= RSP_MAX_DEPTH) {
        set_err(err, cap, "response files nested deeper than %u (%s)", RSP_MAX_DEPTH, arg);
        return false;
    }
    u32 len = 0;
    char* text = read_rsp(arg + 1, cwd, &len, err, cap);
    if (!text) return false;
    Vec<char*> toks = {};
    bool ok = tokenize(text, len, &toks);
    free(text);
    if (!ok) set_err(err, cap, "out of memory");
    for (u32 i = 0; ok && i < toks.count; i++) ok = expand_arg(out, toks.data[i], cwd, depth + 1, err, cap);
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
    {"target", false},    {"resource-dir", false}, {"vfsoverlay", false},
    {"Xlinker", false},   {"Xclangas", false},  {"Xcuda-ptxas", false},
    {"G", false},         {"meabi", false},     {"mthread-model", false},
    {"darwin-target-variant", false},
};

const SepOpt* find_sep(const char* o, bool dash) {
    for (const SepOpt& s : SEP_OPTS)
        if ((s.cl || dash) && strcmp(o, s.name) == 0) return &s;
    return nullptr;
}

bool is_wrapped(const char* s) { return (s[0] == '/' || s[0] == '-') && strncmp(s + 1, "clang:", 6) == 0; }

enum : i8 { NO_LANG = -1 };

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

// cc1 options passed through -Xclang that write other files or change what is produced.
void check_xclang(Parse* p, const char* v) {
    static const char* const bad[] = {"-ftime-trace", "-dependency-file", "-emit-", "-o", "-fmodule", "-include-pch",
                                      "-fsyntax-only", "-dump", "-MT", "-MQ", "-header-include"};
    for (const char* b : bad)
        if (starts(v, b)) return nc(p, "-Xclang %s", v);
    if (!strcmp(v, "-E") || !strcmp(v, "-S")) nc(p, "-Xclang %s", v);
}

void set_x(Parse* p, const char* v) {
    if (!strcmp(v, "c")) p->cur_x = LANG_C;
    else if (!strcmp(v, "c++")) p->cur_x = LANG_CXX;
    else nc(p, "-x %s", v);
}

// `o` = option name after its '/' or '-' with the separate value v (at index vi).
void option_value(Parse* p, const char* o, const char* v, u32 oi, u32 vi) {
    if (!strcmp(v, "--")) return nc(p, "-%s --", o);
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
            p->n_mt++;
        }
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

// File name part of a path (after the last separator or drive colon).
const char* file_part(const char* path) {
    const char* f = path;
    for (const char* s = path; *s; s++)
        if (is_sep(*s) || (*s == ':' && s == path + 1)) f = s + 1;
    return f;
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
    if (!a->cacheable) return;
    strcpy_s(a->pch_path, path);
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

    if (p->md) {
        if (!p->mf) return nc(p, "-MD without -MF");
        if (p->n_mt > 1) return nc(p, "%u -MT / -MQ", p->n_mt);
        if (strlen(p->mf) >= sizeof(a->depfile) || (p->mt && strlen(p->mt) >= sizeof(a->dep_target)))
            return nc(p, "depfile path too long");
        if (!*p->mf) return nc(p, "empty -MF");
        strcpy_s(a->depfile, p->mf);
        if (p->mt) strcpy_s(a->dep_target, p->mt);
    }
    finish_pch(p);
    if (a->cacheable || a->pch == PCH_CREATE) a->src_index = p->src;
}

// The "--" right before the source, if any (after "--" everything is an input, so with exactly one source the
// separator can only be there).
i32 separator_index(const CcArgs* a) {
    const i32 s = a->src_index;
    return s > 1 && !strcmp(a->argv.data[s - 1], "--") ? s - 1 : -1;
}

void arg_joined(Vec<char>* cmd, Vec<char>* tmp, const char* a, const char* b, const char* c = "") {
    tmp->count = 0;
    vec_append_str(tmp, a);
    vec_append_str(tmp, b);
    vec_append_str(tmp, c);
    cmdline_arg(cmd, tmp->data ? tmp->data : "");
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
    bool ok = push_owned(&a->argv, dup_n(argv[0], (u32)strlen(argv[0])));
    if (!ok) set_err(err, cap, "out of memory");
    for (int i = 1; ok && i < argc; i++) ok = expand_arg(&a->argv, argv[i] ? argv[i] : "", cwd, 0, err, cap);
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
    bool inputs_only = false;
    const u32 n = a->argv.count;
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
// Returns the prefix length when s is such an option (== strlen(s): the value is the next argument), else 0.
static u32 path_option_prefix(const char* s) {
    static const char* const PREFIXES[] = {
        "/external:I", "-external:I", "-clang:-isystem", "/clang:-isystem", "-clang:-I", "/clang:-I",
        "-imsvc", "/imsvc", "-isystem", "-I", "/I", "/FI", "-FI", "/Fp:", "-Fp:", "/Fp", "-Fp", "/Yu", "-Yu",
        "/Yc", "-Yc",
    };
    for (const char* p : PREFIXES) {
        const u32 n = (u32)strlen(p);
        if (strncmp(s, p, n) == 0) return n;
    }
    return 0;
}

void cc_hash_args(const CcArgs* a, const char* root, Hasher* h) {
    const i32 sep = separator_index(a);
    const bool replace = root && *root;
    Vec<char> buf = {};
    bool value_is_path = false;     // previous argument was a path option without a joined value
    for (u32 i = 1; i < a->argv.count; i++) {
        const char* s = a->argv.data[i];
        const u32 len = (u32)strlen(s);
        const bool is_path = value_is_path || path_option_prefix(s) != 0;
        value_is_path = !value_is_path && path_option_prefix(s) == len;
        if ((i < a->skip.count && a->skip.data[i]) || (i32)i == a->src_index || (i32)i == sep) continue;
        if (!replace || !is_path) {
            hasher_str_n(h, s, len);
            continue;
        }
        buf.count = 0;
        text_replace_path(&buf, s, len, root, ROOT_TOKEN);
        if (!buf.data) {
            h->ok = false;      // out of memory: the key becomes all-zero (never valid)
            break;
        }
        hasher_str_n(h, buf.data, buf.count);
    }
    vec_free(&buf);
}

void cc_run_cmdline(const CcArgs* a, const RunSpec* rs, Vec<char>* cmdline) {
    if (!a->argv.count) return;
    cmdline_arg(cmdline, a->argv.data[0]);
    if (a->src_index < 0) {     // not cacheable (and not PCH_CREATE): everything as parsed
        for (u32 i = 1; i < a->argv.count; i++) cmdline_arg(cmdline, a->argv.data[i]);
        return;
    }
    const RunSpec none = {};
    if (!rs) rs = &none;        // the parsed outputs, no remap
    const i32 sep = separator_index(a);
    const i32 at = sep >= 0 ? sep : a->src_index;
    Vec<char> tmp = {};
    for (u32 i = 1; i < a->argv.count; i++) {
        if ((i32)i == at) {
            arg_joined(cmdline, &tmp, "/Fo", rs->obj ? rs->obj : a->obj);
            if (rs->object_name) {
                cmdline_arg(cmdline, "-Xclang");
                arg_joined(cmdline, &tmp, "-object-file-name=", rs->object_name);
            }
            const char* dep = rs->depfile ? rs->depfile : a->depfile;
            if (*dep) {
                cmdline_arg(cmdline, "-clang:-MD");
                arg_joined(cmdline, &tmp, "-clang:-MF", dep);
                const char* target = rs->dep_target ? rs->dep_target : a->dep_target;
                if (*target) arg_joined(cmdline, &tmp, "-clang:-MT", target);
            }
            if (rs->root && *rs->root) {
                char root[PATH_CAP];
                str_copy(root, sizeof(root), rs->root);
                u32 rl = (u32)strlen(root);
                while (rl > 0 && is_sep(root[rl - 1])) root[--rl] = 0;
                cmdline_arg(cmdline, "/Brepro");
                arg_joined(cmdline, &tmp, "-clang:-ffile-prefix-map=", root, "\\=");
                cmdline_arg(cmdline, "-clang:-gno-codeview-command-line");
                cmdline_arg(cmdline, "-clang:-fdebug-compilation-dir=.");
            }
        }
        if (i < a->skip.count && a->skip.data[i]) continue;
        cmdline_arg(cmdline, a->argv.data[i]);
    }
    vec_free(&tmp);
}

void str_list_free(Vec<char*>* v) {
    for (u32 i = 0; i < v->count; i++) free(v->data[i]);
    vec_free(v);
}

}   // namespace sb
