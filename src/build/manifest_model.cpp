// Manifest model (DESIGN.md §10.2): $(...) expansion, target properties, usage requirements and link closures.
#include "build/manifest_internal.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <stdio.h>

namespace sb {

bool push_unique(Vec<const char*>* v, const char* s) {
    for (u32 i = 0; i < v->count; i++)
        if (strcmp(v->data[i], s) == 0) return true;
    return vec_push(v, s);
}

// ---- expansion ---------------------------------------------------------------------------------------------------

constexpr u32 MAX_EXPAND_TOKENS = 65536;
constexpr u32 MAX_EXPAND_BYTES = 8u * 1024 * 1024;
constexpr u32 MAX_USE_DEPTH = 256;

static bool expand_tok(Mf* m, u32 line, const MTok* t, Vec<const char*>* out, u32 depth);

// The last `set` of the name, else its last `default`.
static const Var* find_var(const Mf* m, const char* name, u32 n) {
    const Var* dflt = nullptr;
    for (u32 i = m->vars.count; i-- > 0;) {
        const Var* v = &m->vars.data[i];
        if (strlen(v->name) != n || memcmp(v->name, name, n) != 0) continue;
        if (!v->dflt) return v;
        if (!dflt) dflt = v;
    }
    return dflt;
}

static bool append_char(Mf* m, u32 line, Vec<char>* b, char c) {
    if (m->expand_bytes >= MAX_EXPAND_BYTES)
        return mf_fail(m, line, "variable expansion size limit exceeded");
    m->expand_bytes++;
    if (!vec_push(b, c)) return mf_fail(m, line, "out of memory");
    return true;
}

static bool append_fwd(Mf* m, u32 line, Vec<char>* b, const char* s) {
    for (; *s; s++)
        if (!append_char(m, line, b, is_sep(*s) ? '/' : *s)) return false;
    return true;
}

static bool out_path(Mf* m, u32 t, u32 line);

static bool expand_str(Mf* m, u32 line, const char* s, Vec<char>* b, u32 depth) {
    if (depth > 16) return mf_fail(m, line, "variables nested too deep (a `set` refers to itself?)");
    while (*s) {
        if (s[0] == '$' && s[1] == '$') {
            if (!append_char(m, line, b, '$')) return false;
            s += 2;
            continue;
        }
        if (!(s[0] == '$' && s[1] == '(')) {
            if (!append_char(m, line, b, *s++)) return false;
            continue;
        }
        const char* name = s + 2;
        const char* close = strchr(name, ')');
        if (!close) return mf_fail(m, line, "unterminated $(");
        const u32 n = (u32)(close - name);
        s = close + 1;
        auto is = [&](const char* k) { return strlen(k) == n && memcmp(name, k, n) == 0; };
        if (is("root")) {
            if (!append_fwd(m, line, b, m->root)) return false;
        } else if (is("build")) {
            if (!append_fwd(m, line, b, m->build)) return false;
        } else if (is("config")) {
            if (!append_fwd(m, line, b, m->config)) return false;
        } else if (is("dir")) {
            if (!append_fwd(m, line, b, m->files.data[m->lines.data[line].file].dir)) return false;
        } else if (is("target")) {
            if (!append_fwd(m, line, b, m->target_triple)) return false;
        } else if (is("os")) {
            if (!append_fwd(m, line, b, m->target_os)) return false;
        } else if (is("arch")) {
            if (!append_fwd(m, line, b, m->target_arch)) return false;
        } else if (is("sysroot")) {
            if (!append_fwd(m, line, b, m->sysroot)) return false;
        } else if (n > 4 && memcmp(name, "out:", 4) == 0) {
            char tn[256];
            if (n - 4 >= sizeof(tn)) return mf_fail(m, line, "unknown target in $(%.*s)", (int)n, name);
            memcpy(tn, name + 4, n - 4);
            tn[n - 4] = 0;
            if (m->in_import) return mf_fail(m, line, "$(out:...) can't be used in an import");
            const i32 t = mf_find_target(m, tn);
            if (t < 0) return mf_fail(m, line, "unknown target '%s' in $(out:%s)", tn, tn);
            if (!out_path(m, (u32)t, line)) return false;
            if (!append_fwd(m, line, b, m->targets.data[t].out_path)) return false;
        } else {
            const Var* v = find_var(m, name, n);
            if (!v) return mf_fail(m, line, "unknown variable $(%.*s)", (int)n, name);
            if (++m->expand_tokens > MAX_EXPAND_TOKENS)
                return mf_fail(m, line, "variable expansion limit exceeded");
            Vec<const char*> vals = {};
            bool ok = true;
            for (u32 i = 0; i < v->count && ok; i++) ok = expand_tok(m, v->line, &m->toks.data[v->first + i], &vals, depth + 1);
            for (u32 i = 0; ok && i < vals.count; i++) {
                if (i && !append_char(m, line, b, ' ')) {
                    ok = false;
                    break;
                }
                for (const char* c = vals.data[i]; *c && ok; c++)
                    if (!append_char(m, line, b, *c)) ok = false;
            }
            vec_free(&vals);
            if (!ok) return false;
        }
    }
    return true;
}

static bool expand_tok(Mf* m, u32 line, const MTok* t, Vec<const char*>* out, u32 depth) {
    if (++m->expand_tokens > MAX_EXPAND_TOKENS)
        return mf_fail(m, line, "variable expansion limit exceeded");
    const char* s = t->s;
    const u32 len = (u32)strlen(s);
    // A whole unquoted `$(var)` token gives one value per value of the variable.
    if (!t->quoted && len > 3 && s[0] == '$' && s[1] == '(' && s[len - 1] == ')' && !memchr(s + 2, ')', len - 3)) {
        const Var* v = find_var(m, s + 2, len - 3);
        if (v) {
            if (depth > 16) return mf_fail(m, line, "variables nested too deep (a `set` refers to itself?)");
            for (u32 i = 0; i < v->count; i++)
                if (!expand_tok(m, v->line, &m->toks.data[v->first + i], out, depth + 1)) return false;
            return true;
        }
    }
    Vec<char> b = {};
    bool ok = expand_str(m, line, s, &b, depth);
    if (ok) {
        const char* dup = mf_strndup(m, b.data ? b.data : "", b.count);
        if (!dup || !vec_push(out, dup)) ok = mf_fail(m, line, "out of memory");
    }
    vec_free(&b);
    return ok;
}

bool mf_expand(Mf* m, u32 line, u32 first, u32 count, Vec<const char*>* out) {
    for (u32 i = 0; i < count; i++)
        if (!expand_tok(m, line, &m->toks.data[first + i], out, 0)) return false;
    return true;
}

bool mf_path(Mf* m, u32 line, const char* s, char* out, u32 cap) {
    if (!s || !*s) return mf_fail(m, line, "empty path");
    if (path_has_ctrl(s)) return mf_fail(m, line, "control character in path");
    if (path_is_network(s) || path_is_device(s))
        return mf_fail(m, line, "network or device paths are not allowed: %s", s);
    path_absolute(s, m->files.data[m->lines.data[line].file].base, out, cap);
    if (!out[0]) return mf_fail(m, line, "path too long: %s", s);
    if (path_is_network(out) || path_is_device(out))
        return mf_fail(m, line, "network or device paths are not allowed: %s", s);
    return true;
}

// Values of a property line (tokens after the keyword).
static bool prop_values(Mf* m, const MProp* p, Vec<const char*>* out) {
    const MLine* l = &m->lines.data[p->line];
    return mf_expand(m, p->line, p->first, l->tok + l->ntok - p->first, out);
}

static bool single_value(Mf* m, const MProp* p, const char* what, const char** out) {
    Vec<const char*> v = {};
    bool ok = prop_values(m, p, &v);
    if (ok && v.count != 1) ok = mf_fail(m, p->line, "%s takes one value", what);
    if (ok) *out = v.data[0];
    vec_free(&v);
    return ok;
}

// ---- output paths --------------------------------------------------------------------------------------------------

static bool valid_out_name(const char* name) {
    if (!name || !*name) return false;
    if (path_has_ctrl(name)) return false;
    if (strpbrk(name, "\\/:*?\"<>|")) return false;
    const u32 len = (u32)strlen(name);
    if (name[0] == '@' || name[0] == '-' || name[0] == '/' || name[0] == '.') return false;
    if (name[len - 1] == '.' || name[len - 1] == ' ') return false;
    if (path_is_reserved_name(name)) return false;
    return true;
}

static bool resolve_out_path(Mf* m, u32 line, const char* raw, char* out, u32 cap) {
    if (!raw || !*raw) return mf_fail(m, line, "empty `out` path");
    if (path_has_ctrl(raw)) return mf_fail(m, line, "control character in `out` path");
    if (path_is_network(raw) || path_is_device(raw))
        return mf_fail(m, line, "`out` path must not be a network or device path: %s", raw);
    path_absolute(raw, m->build, out, cap);
    if (!out[0]) return mf_fail(m, line, "path too long: %s", raw);
    if (path_is_network(out) || path_is_device(out))
        return mf_fail(m, line, "`out` path must not be a network or device path: %s", raw);
    if (path_has_ctrl(out) || path_has_reserved_component(out))
        return mf_fail(m, line, "invalid `out` path: %s", raw);
    u32 off = 0;
    if (!path_under(out, m->build, &off) || off >= strlen(out))
        return mf_fail(m, line, "`out` path escapes the build directory: %s", raw);
    return true;
}

static bool out_path(Mf* m, u32 ti, u32 line) {
    Target* t = &m->targets.data[ti];
    if (t->out_state == 2) return true;
    if (t->out_state == 1) return mf_fail(m, line, "$(out:%s) depends on itself", t->name);
    if (t->kind == TK_FLAGS) return mf_fail(m, line, "'%s' is a flag set: it has no output", t->name);
    t->out_state = 1;
    char path[PATH_CAP];
    if (t->kind == TK_CMD) {
        const MProp* first_out = nullptr;
        for (u32 i = 0; i < t->props.count && !first_out; i++)
            if (t->props.data[i].kind == P_OUT) first_out = &t->props.data[i];
        if (!first_out) return mf_fail(m, t->decl, "command '%s' has no `out`", t->name);
        Vec<const char*> v = {};
        bool ok = prop_values(m, first_out, &v);
        t = &m->targets.data[ti];
        if (ok && !v.count) ok = mf_fail(m, first_out->line, "`out` without files");
        if (ok) ok = resolve_out_path(m, first_out->line, v.data[0], path, sizeof(path));
        vec_free(&v);
        if (!ok) return false;
    } else {
        const char* name = t->name;
        for (u32 i = 0; i < t->props.count; i++) {
            const MProp p = t->props.data[i];
            if (p.kind != P_NAME) continue;
            if (!single_value(m, &p, "name", &name)) return false;
            if (!valid_out_name(name)) return mf_fail(m, p.line, "bad output name '%s'", name);
        }
        t = &m->targets.data[ti];
        t->out_name = name;
        if (m->target_is_linux) {
            const int kn = t->kind == TK_LIB ? snprintf(path, sizeof(path), "%s" SB_SEP "lib%s.a", m->build, name)
                         : t->kind == TK_DLL ? snprintf(path, sizeof(path), "%s" SB_SEP "lib%s%s", m->build, name,
                                                      mf_for_macos(m) ? ".dylib" : ".so")
                                             : snprintf(path, sizeof(path), "%s" SB_SEP "%s", m->build, name);
            if (kn < 0 || (u32)kn >= sizeof(path)) return mf_fail(m, t->decl, "path too long: %s", name);
        } else {
            const char* ext = t->kind == TK_LIB ? ".lib" : t->kind == TK_EXE ? ".exe" : ".dll";
            if (snprintf(path, sizeof(path), "%s" SB_SEP "%s%s", m->build, name, ext) >= (int)sizeof(path))
                return mf_fail(m, t->decl, "path too long: %s", name);
        }
    }
    t->out_path = mf_strdup(m, path);
    if (!t->out_path) return mf_fail(m, line, "out of memory");
    t->out_state = 2;
    return true;
}

// ---- properties ----------------------------------------------------------------------------------------------------

static u8 lang_of(const char* path) {
    const char* dot = strrchr(path, '.');
    if (!dot || strchr(dot, SEP)) return LANG_NONE;
    if (str_ieq(dot, ".c")) return LANG_C;
    if (str_ieq(dot, ".cpp") || str_ieq(dot, ".cc") || str_ieq(dot, ".cxx")) return LANG_CXX;
    if (str_ieq(dot, ".rc")) return LANG_RC;
    if (str_ieq(dot, ".mm")) return LANG_OBJCXX;
    return LANG_NONE;
}

// True when `path` is an output of a command target (a generated source / input).
static bool is_generated(const Mf* m, const char* path) {
    for (u32 i = 0; i < m->targets.count; i++) {
        const Target* t = &m->targets.data[i];
        if (t->kind != TK_CMD) continue;
        for (u32 k = 0; k < t->outs.count; k++)
            if (path_same(t->outs.data[k], path)) return true;
    }
    return false;
}

static bool add_src(Mf* m, u32 ti, u32 line, const char* path) {
    const u8 lang = lang_of(path);
    if (lang == LANG_NONE) return true;     // headers and other files in a source list are ignored (like CMake)
    Target* t = &m->targets.data[ti];
    for (u32 i = 0; i < t->srcs.count; i++)
        if (path_same(t->srcs.data[i].path, path)) return true;
    Src* s = vec_push(&t->srcs);
    if (!s) return mf_fail(m, line, "out of memory");
    s->path = path;
    s->lang = lang;
    return true;
}

static bool resolve_target(Mf* m, Vec<Target>* list, u32 ti) {
    char path[PATH_CAP];
    Vec<const char*> v = {};
    Vec<const char*> excludes = {};
    Vec<const char*> found = {};
    bool ok = true;
    const u32 nprops = (*list).data[ti].props.count;
    for (u32 pi = 0; pi < nprops && ok; pi++) {
        const MProp p = (*list).data[ti].props.data[pi];
        v.count = 0;
        if (p.kind == P_NAME) continue;     // done by out_path
        if (!prop_values(m, &p, &v)) {
            ok = false;
            break;
        }
        Target* t = &(*list).data[ti];
        auto items = [&](Vec<Item>* dst, bool is_path) {
            for (u32 i = 0; i < v.count && ok; i++) {
                const char* s = v.data[i];
                if (is_path) {
                    if (!mf_path(m, p.line, s, path, sizeof(path))) {
                        ok = false;
                        break;
                    }
                    s = mf_strdup(m, path);
                    if (!s) {
                        ok = mf_fail(m, p.line, "out of memory");
                        break;
                    }
                }
                Item* it = vec_push(dst);
                if (!it) {
                    ok = mf_fail(m, p.line, "out of memory");
                    break;
                }
                it->s = s;
                it->pub = p.pub;
            }
        };
        switch (p.kind) {
        case P_SRC:
            for (u32 i = 0; i < v.count && ok; i++) {
                const char* s = v.data[i];
                const bool excl = s[0] == '!';
                if (!mf_path(m, p.line, excl ? s + 1 : s, path, sizeof(path))) {
                    ok = false;
                    break;
                }
                if (excl) {
                    const char* dup = mf_strdup(m, path);
                    if (!dup || !vec_push(&excludes, dup)) ok = mf_fail(m, p.line, "out of memory");
                } else if (glob_has_wild(path)) {
                    found.count = 0;
                    if (!glob_expand(&m->arena, path, &found, m->err, m->cap)) {
                        char msg[512];
                        str_copy(msg, sizeof(msg), m->err);
                        ok = mf_fail(m, p.line, "%s", msg);
                        break;
                    }
                    for (u32 k = 0; k < found.count && ok; k++) ok = add_src(m, ti, p.line, found.data[k]);
                } else {
                    if (!path_is_file(path) && !is_generated(m, path)) {
                        ok = mf_fail(m, p.line, "source not found: %s", path);
                        break;
                    }
                    const char* dup = mf_strdup(m, path);
                    if (!dup) ok = mf_fail(m, p.line, "out of memory");
                    else ok = add_src(m, ti, p.line, dup);
                }
            }
            break;
        case P_INCLUDE: items(&t->include, true); break;
        case P_SYSINCLUDE: items(&t->sysinclude, true); break;
        case P_DEFINES: items(&t->defines, false); break;
        case P_CFLAGS: items(&t->cflags, false); break;
        case P_LDFLAGS: items(&t->ldflags, false); break;
        case P_SYSLIBS:
            for (u32 i = 0; i < v.count && ok; i++) {
                const char* s = v.data[i];
                const u32 n = (u32)strlen(s);
                if (n == 0) {
                    ok = mf_fail(m, p.line, "empty syslib name");
                    break;
                }
                if (!m->target_is_linux && !(n > 4 && str_ieq(s + n - 4, ".lib"))) {
                    char lib[256];
                    if (snprintf(lib, sizeof(lib), "%s.lib", s) >= (int)sizeof(lib)) {
                        ok = mf_fail(m, p.line, "syslib name too long: %s", s);
                        break;
                    }
                    s = mf_strdup(m, lib);
                    if (!s) {
                        ok = mf_fail(m, p.line, "out of memory");
                        break;
                    }
                }
                Item* it = vec_push(&t->syslibs);
                if (!it) {
                    ok = mf_fail(m, p.line, "out of memory");
                    break;
                }
                it->s = s;
                it->pub = p.pub;
            }
            break;
        case P_USE:
        case P_AFTER:
        case P_LINK_AFTER:
            for (u32 i = 0; i < v.count && ok; i++) {
                const i32 u = mf_find_target(m, v.data[i]);
                if (u < 0) {
                    ok = mf_fail(m, p.line, "unknown target '%s'", v.data[i]);
                    break;
                }
                const u8 uk = m->targets.data[u].kind;
                if (p.kind == P_USE && (uk == TK_EXE || uk == TK_CMD)) {
                    ok = mf_fail(m, p.line, "'%s' is %s: only flag sets, libs and dlls can be used (`after` orders "
                                 "builds)", v.data[i], uk == TK_EXE ? "an exe" : "a command");
                    break;
                }
                if ((p.kind == P_AFTER || p.kind == P_LINK_AFTER) && uk == TK_FLAGS) {
                    ok = mf_fail(m, p.line, "'%s' is a flag set: nothing to build first", v.data[i]);
                    break;
                }
                if (&m->targets == list && (u32)u == ti) {
                    ok = mf_fail(m, p.line, "'%s' refers to itself", v.data[i]);
                    break;
                }
                Use* us = vec_push(p.kind == P_USE ? &t->uses : &t->afters);
                if (!us) {
                    ok = mf_fail(m, p.line, "out of memory");
                    break;
                }
                // On `afters`, `pub` records `link-after` (only `use` accepts `public`).
                *us = {(u32)u, (u8)(p.kind == P_USE ? p.pub : (p.kind == P_LINK_AFTER ? 1 : 0)), p.line};
            }
            break;
        case P_RCDEPS:
            for (u32 i = 0; i < v.count && ok; i++) {
                if (!mf_path(m, p.line, v.data[i], path, sizeof(path))) {
                    ok = false;
                    break;
                }
                if (!path_is_file(path) && !is_generated(m, path)) {
                    ok = mf_fail(m, p.line, "file not found: %s", path);
                    break;
                }
                const char* dup = mf_strdup(m, path);
                if (!dup || !vec_push(&t->rcdeps, dup)) ok = mf_fail(m, p.line, "out of memory");
            }
            break;
        case P_IN:
            for (u32 i = 0; i < v.count && ok; i++) {
                const char* s = v.data[i];
                const bool excl = s[0] == '!';
                if (!mf_path(m, p.line, excl ? s + 1 : s, path, sizeof(path))) {
                    ok = false;
                    break;
                }
                if (excl) {
                    const char* dup = mf_strdup(m, path);
                    if (!dup || !vec_push(&excludes, dup)) ok = mf_fail(m, p.line, "out of memory");
                } else if (glob_has_wild(path)) {
                    found.count = 0;
                    if (!glob_expand(&m->arena, path, &found, m->err, m->cap)) {
                        char msg[512];
                        str_copy(msg, sizeof(msg), m->err);
                        ok = mf_fail(m, p.line, "%s", msg);
                        break;
                    }
                    for (u32 k = 0; k < found.count && ok; k++) {
                        bool dup = false;
                        for (u32 j = 0; j < t->ins.count && !dup; j++) dup = path_same(t->ins.data[j], found.data[k]);
                        if (!dup && !vec_push(&t->ins, found.data[k])) ok = mf_fail(m, p.line, "out of memory");
                    }
                } else {
                    const char* dup_s = mf_strdup(m, path);
                    if (!dup_s) {
                        ok = mf_fail(m, p.line, "out of memory");
                        break;
                    }
                    bool dup = false;
                    for (u32 j = 0; j < t->ins.count && !dup; j++) dup = path_same(t->ins.data[j], dup_s);
                    if (!dup && !vec_push(&t->ins, dup_s)) ok = mf_fail(m, p.line, "out of memory");
                }
            }
            break;
        case P_MANUAL:
            if (v.count != 0) {
                ok = mf_fail(m, p.line, "`manual` takes no arguments");
                break;
            }
            t->manual = 1;
            break;
        case P_OUT:
            if (!v.count) {
                ok = mf_fail(m, p.line, "`out` without files");
                break;
            }
            for (u32 i = 0; i < v.count && ok; i++) {
                if (!resolve_out_path(m, p.line, v.data[i], path, sizeof(path))) {
                    ok = false;
                    break;
                }
                const char* dup = mf_strdup(m, path);
                if (!dup || !vec_push(&t->outs, dup)) ok = mf_fail(m, p.line, "out of memory");
            }
            break;
        case P_RUN: {
            if (!v.count) {
                ok = mf_fail(m, p.line, "`run` without a command");
                break;
            }
            RunCmd* r = vec_push(&t->runs);
            if (!r) {
                ok = mf_fail(m, p.line, "out of memory");
                break;
            }
            r->first = t->run_args.count;
            r->count = v.count;
            for (u32 i = 0; i < v.count && ok; i++)
                if (!vec_push(&t->run_args, v.data[i])) ok = mf_fail(m, p.line, "out of memory");
            break;
        }
        case P_CWD:
            if (v.count != 1) {
                ok = mf_fail(m, p.line, "cwd takes one value");
                break;
            }
            if (!mf_path(m, p.line, v.data[0], path, sizeof(path))) {
                ok = false;
                break;
            }
            t->cwd = mf_strdup(m, path);
            if (!t->cwd) ok = mf_fail(m, p.line, "out of memory");
            break;
        case P_PCH:
            for (u32 i = 0; i < v.count && ok; i++)
                if (!vec_push(&t->pch, v.data[i])) ok = mf_fail(m, p.line, "out of memory");
            break;
        case P_PCH_EXCLUDE:
            for (u32 i = 0; i < v.count && ok; i++) {
                if (!mf_path(m, p.line, v.data[i], path, sizeof(path))) {
                    ok = false;
                    break;
                }
                const char* dup = mf_strdup(m, path);
                if (!dup || !vec_push(&t->pch_exclude, dup)) ok = mf_fail(m, p.line, "out of memory");
            }
            break;
        default: break;
        }
    }
    if (ok && excludes.count) {
        Target* t = &(*list).data[ti];
        u32 k = 0;
        for (u32 i = 0; i < t->srcs.count; i++) {
            bool drop = false;
            for (u32 e = 0; e < excludes.count && !drop; e++) drop = glob_match(excludes.data[e], t->srcs.data[i].path);
            if (!drop) t->srcs.data[k++] = t->srcs.data[i];
        }
        t->srcs.count = k;
        u32 ki = 0;
        for (u32 i = 0; i < t->ins.count; i++) {
            bool drop = false;
            for (u32 e = 0; e < excludes.count && !drop; e++) drop = glob_match(excludes.data[e], t->ins.data[i]);
            if (!drop) t->ins.data[ki++] = t->ins.data[i];
        }
        t->ins.count = ki;
    }
    vec_free(&v);
    vec_free(&excludes);
    vec_free(&found);
    if (ok) (*list).data[ti].resolved = 1;
    return ok;
}

// ---- liveness (packages) -----------------------------------------------------------------------------------------

struct Live {
    Mf* m;
    Vec<u32> work;              // live targets whose references aren't scanned yet
    Vec<u8> var_seen;           // per Mf::vars index
    bool oom;
};

static void make_live(Live* L, u32 t) {
    if (L->oom || L->m->targets.data[t].live) return;
    L->m->targets.data[t].live = 1;
    if (!vec_push(&L->work, t)) L->oom = true;
}

static void scan_text(Live* L, const char* s, u32 depth);

// Every definition of a variable (not just the one that wins: over-approximating is safe).
static void scan_var(Live* L, const char* name, u32 n, u32 depth) {
    Mf* m = L->m;
    if (depth > 16) return;
    for (u32 i = 0; i < m->vars.count; i++) {
        const Var* v = &m->vars.data[i];
        if (L->var_seen.data[i] || strlen(v->name) != n || memcmp(v->name, name, n) != 0) continue;
        L->var_seen.data[i] = 1;
        for (u32 k = 0; k < v->count; k++) scan_text(L, m->toks.data[v->first + k].s, depth + 1);
    }
}

// $(out:x) references in a token, directly or through variables.
static void scan_text(Live* L, const char* s, u32 depth) {
    while ((s = strstr(s, "$(")) != nullptr) {
        const char* name = s + 2;
        const char* close = strchr(name, ')');
        if (!close) return;
        const u32 n = (u32)(close - name);
        if (n > 4 && memcmp(name, "out:", 4) == 0) {
            char tn[256];
            if (n - 4 < sizeof(tn)) {
                memcpy(tn, name + 4, n - 4);
                tn[n - 4] = 0;
                const i32 t = mf_find_target(L->m, tn);
                if (t >= 0) make_live(L, (u32)t);
            }
        } else {
            scan_var(L, name, n, depth);
        }
        s = close + 1;
    }
}

static bool scan_props(Live* L, const Vec<MProp>* props) {
    Mf* m = L->m;
    Vec<const char*> v = {};
    bool ok = true;
    for (u32 pi = 0; pi < props->count && ok; pi++) {
        const MProp p = props->data[pi];
        const MLine* l = &m->lines.data[p.line];
        for (u32 k = p.first; k < l->tok + l->ntok; k++) scan_text(L, m->toks.data[k].s, 0);
        if (p.kind != P_USE && p.kind != P_AFTER && p.kind != P_LINK_AFTER) continue;
        v.count = 0;
        ok = prop_values(m, &p, &v);
        for (u32 i = 0; ok && i < v.count; i++) {
            const i32 t = mf_find_target(m, v.data[i]);
            if (t >= 0) make_live(L, (u32)t);      // unknown names: reported by resolve_target
        }
    }
    vec_free(&v);
    return ok;
}

bool mf_mark_live(Mf* m) {
    Live L = {m, {}, {}, false};
    for (u32 i = 0; i < m->vars.count; i++) {
        if (!vec_push(&L.var_seen, (u8)0)) {
            vec_free(&L.var_seen);
            return mf_fail_plain(m, "out of memory");
        }
    }
    for (u32 i = 0; i < m->targets.count; i++)
        if (!m->targets.data[i].pkg) make_live(&L, i);
    bool ok = !L.oom;
    if (L.oom) mf_fail_plain(m, "out of memory");
    for (u32 i = 0; ok && i < m->configs.count; i++)
        if (!strcmp(m->configs.data[i].name, m->config)) ok = scan_props(&L, &m->configs.data[i].props);
    while (ok && !L.oom && L.work.count) {
        const u32 t = L.work.data[--L.work.count];
        ok = scan_props(&L, &m->targets.data[t].props);
    }
    if (ok && L.oom) ok = mf_fail_plain(m, "out of memory");
    vec_free(&L.work);
    vec_free(&L.var_seen);
    return ok;
}

bool mf_resolve(Mf* m) {
    // Output paths first ($(out:x) anywhere), then commands (their outputs are valid sources), then the rest. Targets
    // that aren't live (a package's, nothing uses them) are skipped: they're not part of this build.
    for (u32 i = 0; i < m->targets.count; i++)
        if (m->targets.data[i].live && m->targets.data[i].kind != TK_FLAGS && !out_path(m, i, m->targets.data[i].decl))
            return false;
    for (u32 i = 0; i < m->targets.count; i++) {
        Target* t = &m->targets.data[i];
        if (t->kind != TK_CMD || !t->live) continue;
        if (!resolve_target(m, &m->targets, i)) return false;
        t = &m->targets.data[i];
        if (!t->runs.count) return mf_fail(m, t->decl, "command '%s' has no `run`", t->name);
    }
    for (u32 i = 0; i < m->targets.count; i++)
        if (m->targets.data[i].live && m->targets.data[i].kind != TK_CMD && !resolve_target(m, &m->targets, i))
            return false;
    for (u32 i = 0; i < m->configs.count; i++)
        if (!strcmp(m->configs.data[i].name, m->config) && !resolve_target(m, &m->configs, i)) return false;
    return true;
}

// ---- usage requirements ------------------------------------------------------------------------------------------

static bool add_items(Vec<const char*>* dst, const Vec<Item>* src, bool pub_only) {
    for (u32 i = 0; i < src->count; i++)
        if (!pub_only || src->data[i].pub)
            if (!push_unique(dst, src->data[i].s)) return false;
    return true;
}

// Public compile requirements of `x` and, through its public uses, of everything it passes on.
static bool add_interface(Mf* m, u32 x, u8* seen, CompileReqs* r, Vec<const char*>* use_cflags, u32 depth) {
    if (seen[x]) return true;
    if (depth > MAX_USE_DEPTH)
        return mf_fail(m, m->targets.data[x].decl, "`use` dependency chain too deep");
    seen[x] = 1;
    const Target* t = &m->targets.data[x];
    if (!add_items(&r->defines, &t->defines, true) || !add_items(&r->include, &t->include, true) ||
        !add_items(&r->sysinclude, &t->sysinclude, true) || !add_items(use_cflags, &t->cflags, true))
        return mf_fail(m, t->decl, "out of memory");
    for (u32 i = 0; i < t->uses.count; i++)
        if (t->uses.data[i].pub && !add_interface(m, t->uses.data[i].target, seen, r, use_cflags, depth + 1))
            return false;
    return true;
}

bool mf_compile_reqs(Mf* m, u32 ti, CompileReqs* r) {
    *r = {};
    u8* seen = (u8*)calloc(m->targets.count + 1, 1);
    if (!seen) return mf_fail(m, m->targets.data[ti].decl, "out of memory");
    seen[ti] = 1;
    const Target* t = &m->targets.data[ti];
    Vec<const char*> use_cflags = {};
    bool ok = add_items(&r->defines, &t->defines, false) && add_items(&r->include, &t->include, false) &&
              add_items(&r->sysinclude, &t->sysinclude, false);
    if (!ok) mf_fail(m, t->decl, "out of memory");
    for (u32 i = 0; ok && i < t->uses.count; i++)
        ok = add_interface(m, t->uses.data[i].target, seen, r, &use_cflags, 1);
    for (u32 i = 0; ok && i < use_cflags.count; i++)
        if (!push_unique(&r->cflags, use_cflags.data[i])) ok = mf_fail(m, t->decl, "out of memory");
    if (ok && !add_items(&r->cflags, &t->cflags, false)) ok = mf_fail(m, t->decl, "out of memory");
    vec_free(&use_cflags);
    free(seen);
    if (!ok) compile_reqs_free(r);
    return ok;
}

void compile_reqs_free(CompileReqs* r) {
    vec_free(&r->defines);
    vec_free(&r->include);
    vec_free(&r->sysinclude);
    vec_free(&r->cflags);
}

// Link closure: every lib reached through uses (private ones too: a static lib's dependencies are linked by its
// user), flag sets passed through, dlls contribute their import lib and their public uses only. Collects the public
// ldflags (CMake CMP0099: link options are transitive over private deps of static libs) and every syslib.
static bool link_visit(Mf* m, u32 x, u8* seen, Vec<u32>* post, LinkReqs* r, u32 depth) {
    if (seen[x]) return true;
    if (depth > MAX_USE_DEPTH)
        return mf_fail(m, m->targets.data[x].decl, "`use` dependency chain too deep");
    seen[x] = 1;
    const Target* t = &m->targets.data[x];
    if (!add_items(&r->ldflags, &t->ldflags, t->kind != TK_FLAGS) || !add_items(&r->syslibs, &t->syslibs, false))
        return mf_fail(m, t->decl, "out of memory");
    for (u32 i = 0; i < t->uses.count; i++) {
        const Use u = t->uses.data[i];
        if (t->kind == TK_DLL && !u.pub) continue;
        if (!link_visit(m, u.target, seen, post, r, depth + 1)) return false;
        t = &m->targets.data[x];
    }
    if ((t->kind == TK_LIB || t->kind == TK_DLL) && !vec_push(post, x))
        return mf_fail(m, t->decl, "out of memory");
    return true;
}

bool mf_link_reqs(Mf* m, u32 ti, LinkReqs* r) {
    *r = {};
    u8* seen = (u8*)calloc(m->targets.count + 1, 1);
    if (!seen) return mf_fail(m, m->targets.data[ti].decl, "out of memory");
    seen[ti] = 1;
    const Target* t = &m->targets.data[ti];
    bool ok = add_items(&r->ldflags, &t->ldflags, false) && add_items(&r->syslibs, &t->syslibs, false);
    if (!ok) mf_fail(m, t->decl, "out of memory");
    Vec<u32> post = {};
    for (u32 i = 0; ok && i < t->uses.count; i++)
        ok = link_visit(m, t->uses.data[i].target, seen, &post, r, 1);
    for (u32 i = post.count; ok && i-- > 0;)
        if (!vec_push(&r->libs, post.data[i])) ok = mf_fail(m, t->decl, "out of memory");
    vec_free(&post);
    free(seen);
    if (!ok) link_reqs_free(r);
    return ok;
}

void link_reqs_free(LinkReqs* r) {
    vec_free(&r->libs);
    vec_free(&r->ldflags);
    vec_free(&r->syslibs);
}

}   // namespace sb
