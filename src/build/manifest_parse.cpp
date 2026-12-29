// Manifest lexer and statement parser (DESIGN.md §10.2): logical lines, tokens, blocks, imports, packages.
#include "build/manifest_internal.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <stdarg.h>
#include <stdio.h>

namespace sb {

const char* mf_strndup(Mf* m, const char* s, u32 n) { return arena_strdup(&m->arena, s, n); }

const char* mf_strdup(Mf* m, const char* s) { return mf_strndup(m, s, (u32)strlen(s)); }

bool mf_fail(Mf* m, u32 line, const char* fmt, ...) {
    const MLine* l = &m->lines.data[line];
    int k = snprintf(m->err, m->cap, "%s:%u: ", m->files.data[l->file].path, l->line);
    if (k < 0 || (u32)k >= m->cap) return false;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->err + k, m->cap - k, fmt, ap);
    va_end(ap);
    return false;
}

bool mf_fail_plain(Mf* m, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->err, m->cap, fmt, ap);
    va_end(ap);
    return false;
}

i32 mf_find_target(const Mf* m, const char* name) {
    for (u32 i = 0; i < m->targets.count; i++)
        if (strcmp(m->targets.data[i].name, name) == 0) return (i32)i;
    return -1;
}

static void target_free(Target* t) {
    vec_free(&t->props);
    vec_free(&t->defines);
    vec_free(&t->include);
    vec_free(&t->sysinclude);
    vec_free(&t->cflags);
    vec_free(&t->ldflags);
    vec_free(&t->syslibs);
    vec_free(&t->uses);
    vec_free(&t->afters);
    vec_free(&t->srcs);
    vec_free(&t->rcdeps);
    vec_free(&t->pch);
    vec_free(&t->pch_exclude);
    vec_free(&t->ins);
    vec_free(&t->outs);
    vec_free(&t->run_args);
    vec_free(&t->runs);
}

void mf_free(Mf* m) {
    for (u32 i = 0; i < m->targets.count; i++) target_free(&m->targets.data[i]);
    for (u32 i = 0; i < m->configs.count; i++) target_free(&m->configs.data[i]);
    vec_free(&m->targets);
    vec_free(&m->configs);
    vec_free(&m->files);
    vec_free(&m->lines);
    vec_free(&m->toks);
    vec_free(&m->vars);
    vec_free(&m->pkgs);
    arena_free(&m->arena);
}

// ---- lexer -------------------------------------------------------------------------------------------------------

static bool is_space(char c) { return c == ' ' || c == '\t'; }

static bool is_block_keyword(const char* s) {
    return !strcmp(s, "config") || !strcmp(s, "flags") || !strcmp(s, "lib") || !strcmp(s, "exe") ||
           !strcmp(s, "dll") || !strcmp(s, "command");
}

// Error at a physical line (no MLine yet).
static bool fail_phys(Mf* m, u32 file, u32 line, const char* msg) {
    snprintf(m->err, m->cap, "%s:%u: %s", m->files.data[file].path, line, msg);
    return false;
}

// Tokenizes one physical line [p, end) into m->toks. *count = tokens added.
static bool lex_line(Mf* m, u32 file, u32 lineno, const char* p, const char* end, u32* count) {
    *count = 0;
    Vec<char> buf = {};
    bool ok = true;
    while (ok) {
        while (p < end && is_space(*p)) p++;
        if (p >= end || *p == '#') break;
        buf.count = 0;
        u8 quoted = 0;
        if (*p == '"' || *p == '\'') {
            const char q = *p++;
            quoted = 1;
            bool closed = false;
            while (p < end) {
                char c = *p++;
                if (c == q) {
                    closed = true;
                    break;
                }
                if (q == '"' && c == '\\' && p < end && (*p == '"' || *p == '\\')) c = *p++;
                if (!vec_push(&buf, c)) {
                    ok = fail_phys(m, file, lineno, "out of memory");
                    break;
                }
            }
            if (!ok) break;
            if (!closed) {
                ok = fail_phys(m, file, lineno, "unterminated quote");
                break;
            }
            if (p < end && !is_space(*p) && *p != '#') {
                ok = fail_phys(m, file, lineno, "text right after a closing quote (separate tokens with spaces)");
                break;
            }
        } else {
            while (p < end && !is_space(*p) && *p != '#') {
                if (!vec_push(&buf, *p++)) {
                    ok = fail_phys(m, file, lineno, "out of memory");
                    break;
                }
            }
            if (!ok) break;
        }
        MTok* t = vec_push(&m->toks);
        const char* s = t ? mf_strndup(m, buf.data ? buf.data : "", buf.count) : nullptr;
        if (!s) {
            if (t) m->toks.count--;
            ok = fail_phys(m, file, lineno, "out of memory");
            break;
        }
        t->s = s;
        t->quoted = quoted;
        (*count)++;
    }
    vec_free(&buf);
    return ok;
}

// Splits a file's text into logical lines (MLines appended to m->lines). Column 0 = statement; an indented line is a
// property of the block above, or a continuation: of a non-block statement (any indent), or of the previous property
// line when indented deeper than the block's first property line.
static bool lex_file(Mf* m, u32 file, const char* text, u32 len) {
    const char* p = text;
    const char* end = text + len;
    if (len >= 3 && (u8)p[0] == 0xEF && (u8)p[1] == 0xBB && (u8)p[2] == 0xBF) p += 3;    // UTF-8 BOM
    u32 lineno = 0;
    i32 cur = -1;               // current MLine (the one a continuation extends)
    bool in_block = false;      // the current statement opens a block
    u32 prop_indent = 0;        // indent of the block's first property line (0 = none yet)
    while (p < end) {
        lineno++;
        const char* e = p;
        while (e < end && *e != '\n') e++;
        const char* next = e < end ? e + 1 : e;
        if (e < end && e > p && e[-1] == '\r') e--;
        for (const char* q = p; q < e; q++) {
            const u8 c = (u8)*q;
            if (c == '\r') return fail_phys(m, file, lineno, "bare carriage return in manifest");
            if ((c < 0x20 && c != '\t') || c == 0x7F)
                return fail_phys(m, file, lineno, "control character in manifest");
        }
        u32 indent = 0;
        while (p + indent < e && is_space(p[indent])) indent++;
        const u32 first = m->toks.count;
        u32 n;
        if (!lex_line(m, file, lineno, p, e, &n)) return false;
        p = next;
        if (!n) continue;       // blank / comment only
        if (indent == 0) {
            MLine* l = vec_push(&m->lines);
            if (!l) return fail_phys(m, file, lineno, "out of memory");
            *l = {file, lineno, first, n, 0};
            cur = (i32)m->lines.count - 1;
            const bool kw0 = !m->toks.data[first].quoted && is_block_keyword(m->toks.data[first].s);
            const bool kw_when = !m->toks.data[first].quoted && !strcmp(m->toks.data[first].s, "when") && n >= 3 &&
                                 !m->toks.data[first + 2].quoted && is_block_keyword(m->toks.data[first + 2].s);
            in_block = kw0 || kw_when;
            prop_indent = 0;
            continue;
        }
        if (cur < 0) return fail_phys(m, file, lineno, "indented line without a statement above");
        if (in_block && (prop_indent == 0 || indent <= prop_indent)) {
            if (prop_indent == 0) prop_indent = indent;
            MLine* l = vec_push(&m->lines);
            if (!l) return fail_phys(m, file, lineno, "out of memory");
            *l = {file, lineno, first, n, 1};
            cur = (i32)m->lines.count - 1;
            continue;
        }
        // Continuation: tokens are contiguous (the current line is always the last one).
        m->lines.data[cur].ntok += n;
    }
    return true;
}

// ---- statements ----------------------------------------------------------------------------------------------------

static bool resolve_target_fields(const char* raw, char* slug, u32 scap, char* triple, u32 tcap, char* os, u32 ocap,
                                  char* arch, u32 acap, char* abi, u32 abicap, bool* is_linux) {
    if (!raw || !*raw) raw = HOST_TARGET;
    const u32 len = (u32)strlen(raw);
    if (len >= 120 || raw[0] == '.' || raw[0] == '-' || raw[len - 1] == '.' || raw[len - 1] == '-') return false;
    char low[128];
    for (u32 i = 0; i < len; i++) {
        char c = raw[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.'))
            return false;
        if (c == '.' && i + 1 < len && raw[i + 1] == '.') return false;
        low[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    low[len] = 0;
    if (path_is_reserved_name(low)) return false;

    if (!strcmp(low, "windows") || !strcmp(low, "windows-x64") || !strcmp(low, "win64") ||
        !strcmp(low, "x86_64-pc-windows-msvc") || !strcmp(low, "x86_64-windows-msvc")) {
        str_copy(slug, scap, "windows-x64");
        str_copy(triple, tcap, "x86_64-pc-windows-msvc");
        str_copy(os, ocap, "windows");
        str_copy(arch, acap, "x64");
        str_copy(abi, abicap, "msvc");
        *is_linux = false;
        return true;
    }
    if (!strcmp(low, "linux") || !strcmp(low, "linux-x64") || !strcmp(low, "x86_64-linux-gnu")) {
        str_copy(slug, scap, low);
        str_copy(triple, tcap, "x86_64-linux-gnu");
        str_copy(os, ocap, "linux");
        str_copy(arch, acap, "x64");
        str_copy(abi, abicap, "gnu");
        *is_linux = true;
        return true;
    }
    if (!strcmp(low, "linux-x64-musl") || !strcmp(low, "x86_64-linux-musl")) {
        str_copy(slug, scap, low);
        str_copy(triple, tcap, "x86_64-linux-musl");
        str_copy(os, ocap, "linux");
        str_copy(arch, acap, "x64");
        str_copy(abi, abicap, "musl");
        *is_linux = true;
        return true;
    }
    if (!strcmp(low, "linux-arm64") || !strcmp(low, "aarch64-linux-gnu")) {
        str_copy(slug, scap, low);
        str_copy(triple, tcap, "aarch64-linux-gnu");
        str_copy(os, ocap, "linux");
        str_copy(arch, acap, "arm64");
        str_copy(abi, abicap, "gnu");
        *is_linux = true;
        return true;
    }
    if (!strcmp(low, "linux-arm64-musl") || !strcmp(low, "aarch64-linux-musl")) {
        str_copy(slug, scap, low);
        str_copy(triple, tcap, "aarch64-linux-musl");
        str_copy(os, ocap, "linux");
        str_copy(arch, acap, "arm64");
        str_copy(abi, abicap, "musl");
        *is_linux = true;
        return true;
    }
    // Android: Bionic, not glibc, so it is a system of its own and `when linux` leaves it out. Clang reads the lowest API
    // level the program runs on from the end of the triple; without one it is ANDROID_API.
    const char* android = strstr(low, "-linux-android");
    if (!strcmp(low, "android-arm64") || !strcmp(low, "android-x64") || (android && android > low)) {
        const bool arm64 = !strcmp(low, "android-arm64") || str_starts_with(low, "aarch64-");
        const bool x64 = !strcmp(low, "android-x64") || str_starts_with(low, "x86_64-");
        const char* level = android ? android + 14 : "";
        if (!arm64 && !x64) return false;
        for (const char* s = level; *s; s++)
            if (*s < '0' || *s > '9') return false;
        if (*level == '0' || strlen(level) > 3) return false;
        str_copy(slug, scap, low);
        snprintf(triple, tcap, "%s-linux-android%s", arm64 ? "aarch64" : "x86_64", *level ? level : ANDROID_API);
        str_copy(os, ocap, "android");
        str_copy(arch, acap, arm64 ? "arm64" : "x64");
        str_copy(abi, abicap, "bionic");
        *is_linux = true;
        return true;
    }
    // macOS: clang reads the oldest version the program runs on from the end of the triple; without one, MACOS_MIN.
    const char* apple = strstr(low, "-apple-macos");
    if (!strcmp(low, "macos") || !strcmp(low, "macos-arm64") || !strcmp(low, "macos-x64") || apple) {
        bool arm64 = !strcmp(low, "macos-arm64") || str_starts_with(low, "arm64-apple-") || str_starts_with(low, "aarch64-apple-");
        const bool x64 = !strcmp(low, "macos-x64") || str_starts_with(low, "x86_64-apple-");
        if (!strcmp(low, "macos")) arm64 = strcmp(HOST_TARGET, "macos-x64") != 0;
        const char* version = apple ? apple + 12 : "";
        if (*version == 'x') version++;                     // "macosx": its old name
        for (const char* s = version; *s; s++)
            if ((*s < '0' || *s > '9') && *s != '.') return false;
        if (*version == '.' || (apple && !arm64 && !x64)) return false;
        str_copy(slug, scap, low);
        snprintf(triple, tcap, "%s-apple-macos%s", arm64 ? "arm64" : "x86_64", *version ? version : MACOS_MIN);
        str_copy(os, ocap, "macos");
        str_copy(arch, acap, arm64 ? "arm64" : "x64");
        str_copy(abi, abicap, "");
        *is_linux = true;
        return true;
    }
    const char* lin = strstr(low, "-linux");
    if (lin && lin > low && (lin[6] == 0 || lin[6] == '-')) {
        const char* dash = strchr(low, '-');
        char raw_arch[32] = "";
        if (dash && (u32)(dash - low) < sizeof(raw_arch)) {
            memcpy(raw_arch, low, (size_t)(dash - low));
            raw_arch[dash - low] = 0;
        }
        const char* mapped_arch = raw_arch;
        if (!strcmp(raw_arch, "x86_64") || !strcmp(raw_arch, "amd64")) mapped_arch = "x64";
        else if (!strcmp(raw_arch, "aarch64") || !strcmp(raw_arch, "arm64")) mapped_arch = "arm64";
        const char* mapped_abi = "";
        if (strstr(lin, "musl")) mapped_abi = "musl";
        else if (strstr(lin, "gnu")) mapped_abi = "gnu";
        str_copy(slug, scap, low);
        str_copy(triple, tcap, low);
        str_copy(os, ocap, "linux");
        str_copy(arch, acap, mapped_arch);
        str_copy(abi, abicap, mapped_abi);
        *is_linux = true;
        return true;
    }
    return false;
}

bool manifest_target_is_android(const char* target) {
    char slug[128], triple[128], os[32], arch[32], abi[32];
    bool is_linux = false;
    return resolve_target_fields(target, slug, sizeof(slug), triple, sizeof(triple), os, sizeof(os), arch, sizeof(arch),
                                 abi, sizeof(abi), &is_linux) &&
           !strcmp(os, "android");
}

bool mf_init_target(Mf* m, const char* raw_target) {
    if (!resolve_target_fields(raw_target, m->target_slug, sizeof(m->target_slug), m->target_triple,
                               sizeof(m->target_triple), m->target_os, sizeof(m->target_os), m->target_arch,
                               sizeof(m->target_arch), m->target_abi, sizeof(m->target_abi), &m->target_is_linux)) {
        return mf_fail_plain(m,
                             "unsupported target '%s' (expected windows-x64, linux-x64, linux-x64-musl, linux-arm64, "
                             "linux-arm64-musl, android-arm64, android-x64, macos-arm64, macos-x64, or a *-linux-* / "
                             "*-apple-macos* triple)",
                             raw_target ? raw_target : "");
    }
    return true;
}

bool mf_eval_when(const Mf* m, const char* cond, bool* valid) {
    *valid = false;
    if (!cond || !*cond) return false;
    bool neg = false;
    if (cond[0] == '!') {
        neg = true;
        cond++;
        if (!*cond) return false;
    }
    const u32 len = (u32)strlen(cond);
    if (len >= 120) return false;
    char low[128];
    for (u32 i = 0; i < len; i++) {
        char c = cond[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.'))
            return false;
        low[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    low[len] = 0;
    *valid = true;

    bool match = false;
    if (!strcmp(low, m->target_os) || !strcmp(low, m->target_arch) ||
        (m->target_abi[0] && !strcmp(low, m->target_abi)) || !strcmp(low, m->target_triple) ||
        !strcmp(low, m->target_slug)) {
        match = true;
    } else if ((!strcmp(low, "x86_64") || !strcmp(low, "amd64")) && !strcmp(m->target_arch, "x64")) {
        match = true;
    } else if (!strcmp(low, "aarch64") && !strcmp(m->target_arch, "arm64")) {
        match = true;
    } else {
        char sl[128], tr[128], os[32], ar[32], ab[32];
        bool is_lin = false;
        if (resolve_target_fields(low, sl, sizeof(sl), tr, sizeof(tr), os, sizeof(os), ar, sizeof(ar), ab, sizeof(ab),
                                  &is_lin)) {
            // android-arm64 and macos-arm64 name every API level and version; a triple with one names that one.
            const u32 n = (u32)strlen(low);
            const bool triple = strstr(low, "-linux-") || strstr(low, "-apple-");
            const bool any = (!strcmp(os, "android") && !(triple && low[n - 1] >= '0' && low[n - 1] <= '9')) || (!strcmp(os, "macos") && !triple);
            match = any ? !strcmp(os, m->target_os) && !strcmp(ar, m->target_arch) : !strcmp(tr, m->target_triple);
        }
    }
    return neg ? !match : match;
}

bool mf_valid_name(const char* s) {
    if (!s || !*s) return false;
    const u32 len = (u32)strlen(s);
    if (s[0] == '.' || s[0] == '-' || s[0] == '@' || s[0] == '/') return false;
    if (s[len - 1] == '.' || s[len - 1] == '-') return false;
    for (u32 i = 0; i < len; i++) {
        const char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.' || c == '+'))
            return false;
        if (c == '.' && i + 1 < len && s[i + 1] == '.') return false;
    }
    if (path_is_reserved_name(s)) return false;
    return true;
}

struct PropName {
    const char* name;
    u8 kind;
};
static const PropName PROPS[] = {
    {"src", P_SRC},         {"include", P_INCLUDE}, {"sysinclude", P_SYSINCLUDE}, {"defines", P_DEFINES},
    {"cflags", P_CFLAGS},   {"ldflags", P_LDFLAGS}, {"syslibs", P_SYSLIBS},       {"use", P_USE},
    {"after", P_AFTER},     {"link-after", P_LINK_AFTER}, {"rcdeps", P_RCDEPS},   {"name", P_NAME},
    {"pch", P_PCH},         {"pch-exclude", P_PCH_EXCLUDE}, {"in", P_IN},         {"out", P_OUT},
    {"run", P_RUN},         {"cwd", P_CWD},         {"manual", P_MANUAL},
};

// Which properties a kind of block accepts, and which may be `public`.
static bool prop_allowed(u8 tkind, u8 prop) {
    switch (tkind) {
    case TK_CONFIG:
        return prop == P_INCLUDE || prop == P_SYSINCLUDE || prop == P_DEFINES || prop == P_CFLAGS ||
               prop == P_LDFLAGS || prop == P_SYSLIBS;
    case TK_FLAGS:
        return prop == P_INCLUDE || prop == P_SYSINCLUDE || prop == P_DEFINES || prop == P_CFLAGS ||
               prop == P_LDFLAGS || prop == P_SYSLIBS || prop == P_USE;
    case TK_CMD:
        return prop == P_IN || prop == P_OUT || prop == P_RUN || prop == P_CWD || prop == P_AFTER || prop == P_MANUAL;
    default: return prop != P_IN && prop != P_OUT && prop != P_RUN && prop != P_CWD;
    }
}

static bool prop_can_be_public(u8 prop) {
    return prop == P_INCLUDE || prop == P_SYSINCLUDE || prop == P_DEFINES || prop == P_CFLAGS || prop == P_LDFLAGS ||
           prop == P_SYSLIBS || prop == P_USE;
}

static const char* kind_text(u8 k) {
    switch (k) {
    case TK_FLAGS: return "a flag set";
    case TK_LIB: return "a lib";
    case TK_EXE: return "an exe";
    case TK_DLL: return "a dll";
    case TK_CMD: return "a command";
    default: return "a config block";
    }
}

static bool parse_import(Mf* m, u32 li, u32 stmt_tok, u32 stmt_ntok) {
    const MLine* l = &m->lines.data[li];
    Vec<const char*> v = {};
    m->in_import = true;
    bool ok = mf_expand(m, li, stmt_tok + 1, stmt_ntok - 1, &v);
    m->in_import = false;
    if (!ok) {
        vec_free(&v);
        return false;
    }
    if (!(v.count == 1 || (v.count == 3 && !strcmp(v.data[1], "base")))) {
        vec_free(&v);
        return mf_fail(m, li, "usage: import <file.sb> [base <dir>]");
    }
    const MFile* f = &m->files.data[l->file];
    if (!v.data[0][0] || (v.count == 3 && !v.data[2][0])) {
        vec_free(&v);
        return mf_fail(m, li, "import: empty path");
    }
    if (path_is_network(v.data[0]) || path_is_device(v.data[0]) ||
        (v.count == 3 && (path_is_network(v.data[2]) || path_is_device(v.data[2])))) {
        vec_free(&v);
        return mf_fail(m, li, "import: network or device paths are not allowed");
    }
    char path[PATH_CAP], base[PATH_CAP];
    path_absolute(v.data[0], f->dir, path, sizeof(path));
    if (v.count == 3)
        path_absolute(v.data[2], f->base, base, sizeof(base));
    else
        path_dir_of(base, sizeof(base), path);
    vec_free(&v);
    if (!path[0] || !base[0]) return mf_fail(m, li, "import: path too long");
    if (path_is_network(path) || path_is_device(path) || path_is_network(base) || path_is_device(base))
        return mf_fail(m, li, "import: network or device paths are not allowed");
    // Imported already (diamond): fine with the same base, an error with another one (names would clash).
    for (u32 i = 0; i < m->files.count; i++) {
        if (!path_same(m->files.data[i].path, path)) continue;
        if (path_same(m->files.data[i].base, base)) return true;
        return mf_fail(m, li, "%s is imported again with another base dir", path);
    }
    if (m->import_depth >= 32) return mf_fail(m, li, "imports nested too deep");
    m->import_depth++;
    ok = mf_parse_file(m, path, base, li, f->pkg);
    m->import_depth--;
    return ok;
}

// ---- packages ----------------------------------------------------------------------------------------------------

static i32 find_pkg(const Mf* m, const char* name) {
    for (u32 i = 0; i < m->pkgs.count; i++)
        if (!strcmp(m->pkgs.data[i].name, name)) return (i32)i;
    return -1;
}

// `require <name> <dir>`: the name (a literal) and the package's absolute dir (relative to the file's base dir).
static bool require_args(Mf* m, u32 li, u32 stmt_tok, u32 stmt_ntok, const char** name, char* dir) {
    const MLine* l = &m->lines.data[li];
    if (stmt_ntok != 3 || m->toks.data[stmt_tok + 1].quoted || !mf_valid_name(m->toks.data[stmt_tok + 1].s))
        return mf_fail(m, li, "usage: require <name> <dir>   (loads <dir>/<name>.sb)");
    *name = m->toks.data[stmt_tok + 1].s;
    Vec<const char*> v = {};
    m->in_import = true;
    bool ok = mf_expand(m, li, stmt_tok + 2, 1, &v);
    m->in_import = false;
    if (ok && v.count != 1) ok = mf_fail(m, li, "require: one dir expected");
    if (ok) {
        if (!v.data[0][0]) {
            ok = mf_fail(m, li, "require: empty dir");
        } else if (path_is_network(v.data[0]) || path_is_device(v.data[0])) {
            ok = mf_fail(m, li, "require: network or device paths are not allowed");
        } else {
            path_absolute(v.data[0], m->files.data[l->file].base, dir, PATH_CAP);
            if (!dir[0])
                ok = mf_fail(m, li, "require: path too long");
            else if (path_is_network(dir) || path_is_device(dir))
                ok = mf_fail(m, li, "require: network or device paths are not allowed");
        }
    }
    vec_free(&v);
    return ok;
}

// Registers every `require` of the file's lines [from, to) whose name isn't registered yet (an outer manifest's
// registration wins). Two requires of one name with different dirs in the same file are an error.
static bool register_requires(Mf* m, u32 file, u32 from, u32 to) {
    for (u32 li = from; li < to; li++) {
        const MLine* l = &m->lines.data[li];
        if (l->is_prop) continue;
        u32 stmt_tok = l->tok;
        u32 stmt_ntok = l->ntok;
        if (!m->toks.data[stmt_tok].quoted && !strcmp(m->toks.data[stmt_tok].s, "when")) {
            if (stmt_ntok < 3 || m->toks.data[stmt_tok + 1].quoted) continue;
            bool valid = false;
            const bool active = mf_eval_when(m, m->toks.data[stmt_tok + 1].s, &valid);
            if (!valid || !active) continue;
            stmt_tok += 2;
            stmt_ntok -= 2;
        }
        if (strcmp(m->toks.data[stmt_tok].s, "require") || m->toks.data[stmt_tok].quoted) continue;
        const char* name;
        char dir[PATH_CAP];
        if (!require_args(m, li, stmt_tok, stmt_ntok, &name, dir)) return false;
        const i32 k = find_pkg(m, name);
        if (k >= 0) {
            const Pkg* p = &m->pkgs.data[k];
            if (p->file_idx == file && !path_same(p->dir, dir))
                return mf_fail(m, li, "package '%s' is already required from %s", name, p->dir);
            continue;
        }
        char path[PATH_CAP];
        const u32 dlen = (u32)strlen(dir);
        const char* sep = (dlen > 0 && is_sep(dir[dlen - 1])) ? "" : SB_SEP;
        if (snprintf(path, sizeof(path), "%s%s%s.sb", dir, sep, name) >= (int)sizeof(path))
            return mf_fail(m, li, "require: path too long");
        const char* ddup = mf_strdup(m, dir);
        const char* pdup = mf_strdup(m, path);
        Pkg* p = (ddup && pdup) ? vec_push(&m->pkgs) : nullptr;
        if (!p) return mf_fail(m, li, "out of memory");
        *p = {name, ddup, pdup, file, li, 0};
    }
    return true;
}

// A `require` statement: loads the package (once, from its registered dir).
static bool parse_require(Mf* m, u32 li, u32 stmt_tok, u32 stmt_ntok) {
    const char* name;
    char dir[PATH_CAP];
    if (!require_args(m, li, stmt_tok, stmt_ntok, &name, dir)) return false;
    const i32 k = find_pkg(m, name);
    if (k < 0) return mf_fail(m, li, "package '%s' isn't registered", name);     // can't happen
    if (m->pkgs.data[k].loaded) return true;
    m->pkgs.data[k].loaded = 1;
    const Pkg p = m->pkgs.data[k];
    // Imported by path already: the same file with the same base is the same package.
    for (u32 i = 0; i < m->files.count; i++) {
        if (!path_same(m->files.data[i].path, p.file)) continue;
        if (path_same(m->files.data[i].base, p.dir)) return true;
        return mf_fail(m, li, "%s is imported with another base dir", p.file);
    }
    if (!path_is_file(p.file)) {
        const MLine* reg = &m->lines.data[p.line];
        return mf_fail(m, li, "package '%s': %s not found (required at %s:%u; a git submodule not checked out? "
                       "git submodule update --init)", name, p.file, m->files.data[reg->file].path, reg->line);
    }
    if (m->import_depth >= 32) return mf_fail(m, li, "imports nested too deep");
    m->import_depth++;
    const bool ok = mf_parse_file(m, p.file, p.dir, li, 1);
    m->import_depth--;
    return ok;
}

static Target* new_target(Mf* m, Vec<Target>* list) {
    Target* t = vec_push(list);
    return t;
}

// Walks the logical lines [from, to) of one file.
static bool parse_statements(Mf* m, u32 from, u32 to) {
    Target* blk = nullptr;      // re-fetched by index: imports grow m->targets
    i32 blk_idx = -1;
    bool blk_is_config = false;
    bool blk_skip = false;
    for (u32 li = from; li < to; li++) {
        const MLine l = m->lines.data[li];
        const char* kw = m->toks.data[l.tok].s;
        if (l.is_prop) {
            if (blk_skip) continue;
            if (blk_idx < 0) return mf_fail(m, li, "property line outside a block");
            blk = blk_is_config ? &m->configs.data[blk_idx] : &m->targets.data[blk_idx];
            u32 at = l.tok;
            if (!strcmp(kw, "when") && !m->toks.data[at].quoted) {
                if (at + 2 >= l.tok + l.ntok || m->toks.data[at + 1].quoted)
                    return mf_fail(m, li, "usage: when <target|os|arch> [public] <property> ...");
                bool valid = false;
                const bool active = mf_eval_when(m, m->toks.data[at + 1].s, &valid);
                if (!valid) return mf_fail(m, li, "bad `when` condition '%s'", m->toks.data[at + 1].s);
                if (!active) continue;
                at += 2;
                kw = m->toks.data[at].s;
            }
            u8 pub = 0;
            if (!strcmp(kw, "public") && !m->toks.data[at].quoted) {
                pub = 1;
                at++;
                if (at >= l.tok + l.ntok) return mf_fail(m, li, "`public` without a property");
            }
            const char* pn = m->toks.data[at].s;
            if (m->toks.data[at].quoted) return mf_fail(m, li, "unknown property '%s'", pn);
            i32 kind = -1;
            for (const PropName& p : PROPS)
                if (!strcmp(p.name, pn)) kind = p.kind;
            if (kind < 0) return mf_fail(m, li, "unknown property '%s'", pn);
            if (!prop_allowed(blk->kind, (u8)kind))
                return mf_fail(m, li, "'%s' is not allowed in %s", pn, kind_text(blk->kind));
            if (pub && !prop_can_be_public((u8)kind)) return mf_fail(m, li, "'%s' can't be public", pn);
            if (blk->kind == TK_FLAGS) pub = 1;
            MProp* p = vec_push(&blk->props);
            if (!p) return mf_fail(m, li, "out of memory");
            p->kind = (u8)kind;
            p->pub = pub;
            p->line = li;
            p->first = at + 1;
            continue;
        }
        blk_idx = -1;
        blk_skip = false;
        u32 stmt_tok = l.tok;
        u32 stmt_ntok = l.ntok;
        if (m->toks.data[stmt_tok].quoted) return mf_fail(m, li, "unknown statement '%s'", kw);
        if (!strcmp(kw, "when")) {
            if (stmt_ntok < 3 || m->toks.data[stmt_tok + 1].quoted)
                return mf_fail(m, li, "usage: when <target|os|arch> <statement ...>");
            bool valid = false;
            const bool active = mf_eval_when(m, m->toks.data[stmt_tok + 1].s, &valid);
            if (!valid) return mf_fail(m, li, "bad `when` condition '%s'", m->toks.data[stmt_tok + 1].s);
            if (!active) {
                if (!m->toks.data[stmt_tok + 2].quoted && is_block_keyword(m->toks.data[stmt_tok + 2].s))
                    blk_skip = true;
                continue;
            }
            stmt_tok += 2;
            stmt_ntok -= 2;
            kw = m->toks.data[stmt_tok].s;
            if (m->toks.data[stmt_tok].quoted) return mf_fail(m, li, "unknown statement '%s'", kw);
        }
        const u32 nargs = stmt_ntok - 1;
        const MTok* a = &m->toks.data[stmt_tok + 1];
        if (!strcmp(kw, "project")) {
            if (nargs != 1) return mf_fail(m, li, "usage: project <name>");
        } else if (!strcmp(kw, "set") || !strcmp(kw, "default")) {
            if (nargs < 1) return mf_fail(m, li, "usage: %s <var> <value...>", kw);
            const char* name = a[0].s;
            if (!mf_valid_name(name) || strchr(name, ':'))
                return mf_fail(m, li, "bad variable name '%s'", name);
            if (!strcmp(name, "root") || !strcmp(name, "build") || !strcmp(name, "config") || !strcmp(name, "dir") ||
                !strcmp(name, "target") || !strcmp(name, "os") || !strcmp(name, "arch") || !strcmp(name, "sysroot"))
                return mf_fail(m, li, "$(%s) is built in", name);
            Var* v = vec_push(&m->vars);
            if (!v) return mf_fail(m, li, "out of memory");
            *v = {name, li, stmt_tok + 2, nargs - 1, (u8)(kw[0] == 'd')};
        } else if (!strcmp(kw, "cstd") || !strcmp(kw, "cxxstd")) {
            const bool c = kw[1] == 's';
            if (m->files.data[l.file].pkg)
                return mf_fail(m, li, "%s belongs in the project's manifest, not in a package", kw);
            if (nargs != 1) return mf_fail(m, li, "usage: %s <version>", kw);
            const char* s = a[0].s;
            u32 val = (u32)atoi(s);
            const bool ok = c ? (!strcmp(s, "11") || !strcmp(s, "17"))
                              : (!strcmp(s, "17") || !strcmp(s, "20") || !strcmp(s, "23"));
            if (!ok) return mf_fail(m, li, "%s %s isn't supported (%s)", kw, s, c ? "11, 17" : "17, 20, 23");
            (c ? m->cstd : m->cxxstd) = val;
        } else if (!strcmp(kw, "import")) {
            if (!parse_import(m, li, stmt_tok, stmt_ntok)) return false;
        } else if (!strcmp(kw, "require")) {
            if (!parse_require(m, li, stmt_tok, stmt_ntok)) return false;
        } else if (!strcmp(kw, "config")) {
            if (nargs != 1 || !mf_valid_name(a[0].s)) return mf_fail(m, li, "usage: config <name>");
            i32 found = -1;
            for (u32 i = 0; i < m->configs.count; i++)
                if (!strcmp(m->configs.data[i].name, a[0].s)) found = (i32)i;
            if (found < 0) {
                Target* t = new_target(m, &m->configs);
                if (!t) return mf_fail(m, li, "out of memory");
                t->name = a[0].s;
                t->kind = TK_CONFIG;
                t->decl = li;
                found = (i32)m->configs.count - 1;
            }
            blk_idx = found;
            blk_is_config = true;
        } else if (!strcmp(kw, "flags") || !strcmp(kw, "lib") || !strcmp(kw, "exe") || !strcmp(kw, "dll") ||
                   !strcmp(kw, "command")) {
            const u8 kind = kw[0] == 'f' ? TK_FLAGS : kw[0] == 'l' ? TK_LIB : kw[0] == 'e' ? TK_EXE
                          : kw[0] == 'd' ? TK_DLL : TK_CMD;
            u8 windows = 0, fat = 0;
            if (kind == TK_EXE) {
                if (nargs == 2 && !a[1].quoted && !strcmp(a[1].s, "windows"))
                    windows = 1;
                else if (!(nargs == 1 || (nargs == 2 && !a[1].quoted && !strcmp(a[1].s, "console"))))
                    return mf_fail(m, li, "usage: exe <name> [console|windows]");
            } else if (kind == TK_LIB) {
                if (nargs == 2 && !a[1].quoted && !strcmp(a[1].s, "fat"))
                    fat = 1;
                else if (!(nargs == 1 || (nargs == 2 && !a[1].quoted && !strcmp(a[1].s, "thin"))))
                    return mf_fail(m, li, "usage: lib <name> [thin|fat]");
            } else if (nargs != 1) {
                return mf_fail(m, li, "usage: %s <name>", kw);
            }
            if (!mf_valid_name(a[0].s)) return mf_fail(m, li, "bad target name '%s'", a[0].s);
            i32 dup = -1;
            for (u32 i = 0; i < m->targets.count; i++) {
                if (str_ieq(m->targets.data[i].name, a[0].s)) {
                    dup = (i32)i;
                    break;
                }
            }
            if (dup >= 0) {
                const MLine* d = &m->lines.data[m->targets.data[dup].decl];
                return mf_fail(m, li, "target '%s' is already defined at %s:%u", a[0].s,
                               m->files.data[d->file].path, d->line);
            }
            Target* t = new_target(m, &m->targets);
            if (!t) return mf_fail(m, li, "out of memory");
            t->name = a[0].s;
            t->kind = kind;
            t->windows = windows;
            t->fat = fat;
            t->pkg = m->files.data[l.file].pkg;
            t->decl = li;
            blk_idx = (i32)m->targets.count - 1;
            blk_is_config = false;
        } else {
            return mf_fail(m, li, "unknown statement '%s'", kw);
        }
    }
    return true;
}

bool mf_parse_file(Mf* m, const char* path, const char* base, u32 from_line, u8 pkg) {
    Vec<char> text = {};
    if (!file_read(path, &text)) {
        vec_free(&text);
        if (from_line != ~0u) return mf_fail(m, from_line, "can't read %s", path);
        return mf_fail_plain(m, "%s: can't read the manifest", path);
    }
    char dir[PATH_CAP];
    path_dir_of(dir, sizeof(dir), path);
    const char* pdup = mf_strdup(m, path);
    const char* ddup = mf_strdup(m, dir);
    const char* bdup = mf_strdup(m, base);
    MFile* f = (pdup && ddup && bdup) ? vec_push(&m->files) : nullptr;
    if (!f) {
        vec_free(&text);
        if (from_line != ~0u) return mf_fail(m, from_line, "out of memory");
        return mf_fail_plain(m, "out of memory");
    }
    f->path = pdup;
    f->dir = ddup;
    f->base = bdup;
    f->pkg = pkg;
    const u32 file = m->files.count - 1;
    const u32 first = m->lines.count;
    bool ok = lex_file(m, file, text.data ? text.data : "", text.count);
    vec_free(&text);
    const u32 end = m->lines.count;
    return ok && register_requires(m, file, first, end) && parse_statements(m, first, end);
}

}   // namespace sb
