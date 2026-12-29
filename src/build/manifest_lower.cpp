// Manifest lowering (DESIGN.md §10.3–10.4): targets -> graph edges with CMake-equivalent command lines, and
// manifest_load (the area's entry point).
#include "build/manifest_internal.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <stdarg.h>
#include <stdio.h>

namespace sb {

static char* heap_dup(const char* s) {
    if (!s) return nullptr;
    const size_t n = strlen(s);
    char* p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static const char* const DEFAULT_SYSLIBS[] = {"kernel32.lib", "user32.lib", "gdi32.lib",    "winspool.lib",
                                              "shell32.lib",  "ole32.lib",  "oleaut32.lib", "uuid.lib",
                                              "comdlg32.lib", "advapi32.lib"};

static bool is_debug(const Mf* m) { return !strcmp(m->config, "debug"); }
static bool is_release(const Mf* m) { return !strcmp(m->config, "release"); }

// The active config block (or null).
static const Target* config_block(const Mf* m) {
    for (u32 i = 0; i < m->configs.count; i++)
        if (!strcmp(m->configs.data[i].name, m->config)) return &m->configs.data[i];
    return nullptr;
}

// `path` relative to `base` (both absolute, normalized): "a\b", "..\x\y"; another drive: "_<drive>\rest".
static bool rel_path(const char* path, const char* base, char* out, u32 cap) {
    u32 off;
    if (path_under(path, base, &off)) {
        str_copy(out, cap, path + off);
        return true;
    }
    // Common leading segments.
    u32 i = 0, last_sep = 0;
    while (path[i] && base[i]) {
        if (path_fold(path[i]) != path_fold(base[i])) break;
        if (path[i] == SEP) last_sep = i;
        i++;
    }
    out[0] = 0;
    if (!base[i] && path[i] == SEP) last_sep = i;
#ifdef _WIN32
    if (last_sep == 0 || (path[1] == ':' && base[1] == ':' && (path[0] | 32) != (base[0] | 32))) {
        // Nothing in common (another drive / share).
        const int k = path[1] == ':' ? snprintf(out, cap, "_%c%s", path[0], path + 2)
                                     : snprintf(out, cap, "_unc%s", path + 1);
        return k > 0 && (u32)k < cap;
    }
#endif
    u32 ups = 0;
    for (const char* p = base + last_sep; *p; p++)
        if (*p == SEP) ups++;
    u32 k = 0;
    for (u32 u = 0; u < ups; u++) {
        if (k + 3 >= cap) return false;
        memcpy(out + k, ".." SB_SEP, 3);
        k += 3;
    }
    const char* rest = path + last_sep + 1;
    const u32 rl = (u32)strlen(rest);
    if (k + rl + 1 > cap) return false;
    memcpy(out + k, rest, rl + 1);
    return true;
}

// Object-path form of a relative path: ".." segments become "__".
static void dotdot_to_underscores(char* p) {
    for (char* s = p; *s;) {
        if (s[0] == '.' && s[1] == '.' && (s[2] == SEP || !s[2]) && (s == p || s[-1] == SEP)) s[0] = s[1] = '_';
        while (*s && *s != SEP) s++;
        if (*s) s++;
    }
}

static void fwd(char* p) {
    for (; *p; p++)
        if (is_sep(*p)) *p = '/';
}

struct Cmd {
    Vec<char> v;
    bool overflow;
    bool oom;
};

static void arg(Cmd* c, const char* a) {
    if (c->overflow || c->oom) return;
    const u32 before = c->v.count;
    cmdline_arg(&c->v, a);
    if (!c->v.data || (a[0] && c->v.count == before)) c->oom = true;
}

static void argf(Cmd* c, const char* fmt, ...) PRINTF_FMT(2, 3);
static void argf(Cmd* c, const char* fmt, ...) {
    if (c->overflow || c->oom) return;
    char buf[PATH_CAP * 2 + 64];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0 || (u32)n >= sizeof(buf)) {
        c->overflow = true;
        return;
    }
    arg(c, buf);
}

#ifdef _WIN32
constexpr const char* RSP_QUOTING = "--rsp-quoting=windows";
#else
constexpr const char* RSP_QUOTING = nullptr;
#endif

struct Lower {
    Mf* m;
    Graph* g;
    bool lld;                   // Linux, macOS targets: link with lld (else with what the compiler picks, the system's ld)
    char clang_cl[PATH_CAP], lld_link[PATH_CAP], llvm_lib[PATH_CAP], llvm_rc[PATH_CAP];
    char clang[PATH_CAP], clangxx[PATH_CAP], llvm_ar[PATH_CAP];
    char libtool[PATH_CAP];     // macOS on a Mac: makes the static libraries, instead of llvm-ar ("" elsewhere)
};

static bool cmd_check(Lower* L, const Cmd* c) {
    if (c->overflow) return mf_fail_plain(L->m, "command argument too long");
    if (c->oom) return mf_fail_plain(L->m, "out of memory");
    return true;
}

// Adds the edge (outputs linked); false + err on a duplicate output.
static bool finish_edge(Lower* L, u32 e) { return graph_link_outputs(L->g, e, L->m->err, L->m->cap); }

static bool abs_in_build(Lower* L, const char* rel, char* out) {
    if (snprintf(out, PATH_CAP, "%s" SB_SEP "%s", L->m->build, rel) >= (int)PATH_CAP)
        return mf_fail_plain(L->m, "path too long: %s" SB_SEP "%s", L->m->build, rel);
    return true;
}

static bool add_gen_file(Lower* L, const char* path, const char* content) {
    char* p = heap_dup(path);
    char* c = heap_dup(content);
    GenFile* gf = (p && c) ? vec_push(&L->g->gen_files) : nullptr;
    if (!gf) {
        free(p);
        free(c);
        return mf_fail_plain(L->m, "out of memory");
    }
    gf->path = p;
    gf->content = c;
    return true;
}

static bool is_batch_ext(const char* path) {
    if (!path) return false;
    u32 len = (u32)strlen(path);
    while (len > 0 && (path[len - 1] == '.' || path[len - 1] == ' ')) len--;
    u32 dot = len;
    while (dot > 0 && path[dot - 1] != '.' && !is_sep(path[dot - 1])) dot--;
    if (dot == 0 || path[dot - 1] != '.') return false;
    const u32 elen = len - dot;
    if (elen != 3) return false;
    char e[4] = {path[dot], path[dot + 1], path[dot + 2], 0};
    return str_ieq(e, "bat") || str_ieq(e, "cmd");
}

static bool valid_pch_header(const char* hdr) {
    if (!hdr || !*hdr || path_has_ctrl(hdr)) return false;
    const u32 len = (u32)strlen(hdr);
    const bool angled = hdr[0] == '<';
    const char* inner = hdr;
    u32 ilen = len;
    if (angled) {
        if (len < 3 || hdr[len - 1] != '>') return false;
        inner = hdr + 1;
        ilen = len - 2;
    }
    if (ilen == 0) return false;
    for (u32 i = 0; i < ilen; i++) {
        const char c = inner[i];
        if (c == '<' || c == '>' || c == '"') return false;
        if (angled && c == '\\') return false;
        if (c == '/' && i + 1 < ilen && (inner[i + 1] == '*' || inner[i + 1] == '/')) return false;
    }
    if (!angled && inner[ilen - 1] == '\\') return false;
    return true;
}

static bool lower_run_cmd(Lower* L, u32 line, const char* target_name, const Target* t, const RunCmd& r, Cmd* out) {
    Mf* m = L->m;
    const char* prog = t->run_args.data[r.first];
    if (!prog || !*prog) return mf_fail(m, line, "command '%s': empty program", target_name);
    if (is_batch_ext(prog))
        return mf_fail(m, line, "command '%s': batch scripts (.bat/.cmd) are not allowed in `run`: %s", target_name,
                       prog);
    char exe[PATH_CAP];
#ifdef _WIN32
    const bool is_path = strpbrk(prog, "\\/:") != nullptr;
#else
    const bool is_path = strchr(prog, '/') != nullptr;
#endif
    if (is_path) {
        if (!mf_path(m, line, prog, exe, sizeof(exe))) return false;
    } else if (!find_program(prog, exe, sizeof(exe))) {
        return mf_fail(m, line, "command '%s': program '%s' not found on PATH", target_name, prog);
    }
    if (is_batch_ext(exe))
        return mf_fail(m, line, "command '%s': batch scripts (.bat/.cmd) are not allowed in `run`: %s", target_name,
                       prog);
    arg(out, exe);
    for (u32 i = 1; i < r.count; i++) arg(out, t->run_args.data[r.first + i]);
    return cmd_check(L, out);
}

// What the machine to build for is called and where its headers and libraries are.
static void target_flags(const Mf* m, Cmd* c) {
    argf(c, "--target=%s", m->target_triple);
    if (!m->sysroot[0]) return;
    if (mf_for_macos(m)) {
        arg(c, "-isysroot");
        arg(c, m->sysroot);
    } else {
        argf(c, "--sysroot=%s", m->sysroot);
    }
}

// Compile flags shared by every TU of a target (everything before the per-source / PCH flags).
static void compile_flags(Lower* L, u32 ti, const CompileReqs* r, u8 lang, u8 kind, Cmd* c) {
    Mf* m = L->m;
    const Target* cfg = config_block(m);
    if (m->target_is_linux) {
        arg(c, lang == LANG_C ? L->clang : L->clangxx);
        target_flags(m, c);
        arg(c, "-x");
        if (kind == EDGE_PCH)
            arg(c, lang == LANG_C ? "c-header" : "c++-header");
        else
            arg(c, lang == LANG_C ? "c" : lang == LANG_OBJCXX ? "objective-c++" : "c++");
        if (cfg)
            for (u32 i = 0; i < cfg->defines.count; i++) argf(c, "-D%s", cfg->defines.data[i].s);
        for (u32 i = 0; i < r->defines.count; i++) argf(c, "-D%s", r->defines.data[i]);
        if (cfg)
            for (u32 i = 0; i < cfg->include.count; i++) argf(c, "-I%s", cfg->include.data[i].s);
        for (u32 i = 0; i < r->include.count; i++) argf(c, "-I%s", r->include.data[i]);
        if (cfg) {
            for (u32 i = 0; i < cfg->sysinclude.count; i++) {
                arg(c, "-isystem");
                arg(c, cfg->sysinclude.data[i].s);
            }
        }
        for (u32 i = 0; i < r->sysinclude.count; i++) {
            arg(c, "-isystem");
            arg(c, r->sysinclude.data[i]);
        }
        if (is_debug(m)) {
            arg(c, "-O0");
            arg(c, "-g");
        } else if (is_release(m)) {
            arg(c, "-O2");
            arg(c, "-DNDEBUG");
        }
        if (lang == LANG_C)
            argf(c, "-std=c%u", m->cstd);
        else
            argf(c, "-std=c++%u", m->cxxstd);
        // On Android an app is a shared library, and the static libraries go into it.
        if (m->targets.data[ti].kind == TK_DLL || !strcmp(m->target_os, "android")) arg(c, "-fPIC");
        if (cfg)
            for (u32 i = 0; i < cfg->cflags.count; i++) arg(c, cfg->cflags.data[i].s);
        for (u32 i = 0; i < r->cflags.count; i++) arg(c, r->cflags.data[i]);
        return;
    }

    arg(c, L->clang_cl);
    arg(c, "/nologo");
    arg(c, lang == LANG_C ? "-TC" : "-TP");
    if (cfg)
        for (u32 i = 0; i < cfg->defines.count; i++) argf(c, "-D%s", cfg->defines.data[i].s);
    for (u32 i = 0; i < r->defines.count; i++) argf(c, "-D%s", r->defines.data[i]);
    if (cfg)
        for (u32 i = 0; i < cfg->include.count; i++) argf(c, "-I%s", cfg->include.data[i].s);
    for (u32 i = 0; i < r->include.count; i++) argf(c, "-I%s", r->include.data[i]);
    if (cfg)
        for (u32 i = 0; i < cfg->sysinclude.count; i++) argf(c, "-imsvc%s", cfg->sysinclude.data[i].s);
    for (u32 i = 0; i < r->sysinclude.count; i++) argf(c, "-imsvc%s", r->sysinclude.data[i]);
    arg(c, "/DWIN32");
    arg(c, "/D_WINDOWS");
    if (is_debug(m)) {
        arg(c, "/Ob0");
        arg(c, "/Od");
        arg(c, "/RTC1");
    } else if (is_release(m)) {
        arg(c, "/O2");
        arg(c, "/Ob2");
        arg(c, "/DNDEBUG");
    }
    if (lang == LANG_C)
        argf(c, "-std:c%u", m->cstd);
    else
        argf(c, "-std:c++%u", m->cxxstd);
    if (is_debug(m)) {
        arg(c, "-MTd");
        arg(c, "-Zi");
    } else if (is_release(m)) {
        arg(c, "-MT");
    }
    if (cfg)
        for (u32 i = 0; i < cfg->cflags.count; i++) arg(c, cfg->cflags.data[i].s);
    for (u32 i = 0; i < r->cflags.count; i++) arg(c, r->cflags.data[i]);
}

// One compile edge: obj = path relative to the build dir (for Linux EDGE_PCH, obj == pch_path).
static bool compile_edge(Lower* L, u32 ti, const char* source, const char* obj, const CompileReqs* r, u8 lang, u8 kind, i32 pch_edge_node, const char* pch_path,
                         const char* pch_header, const Vec<u32>* order) {
    Mf* m = L->m;
    char obj_abs[PATH_CAP], dep_abs[PATH_CAP], dep_rel[PATH_CAP];
    if (snprintf(dep_rel, sizeof(dep_rel), "%s.d", obj) >= (int)sizeof(dep_rel))
        return mf_fail_plain(m, "path too long: %s", obj);
    if (!abs_in_build(L, obj, obj_abs) || !abs_in_build(L, dep_rel, dep_abs)) return false;
    Cmd c = {};
    compile_flags(L, ti, r, lang, kind, &c);
    if (m->target_is_linux) {
        if (pch_header && kind != EDGE_PCH) {
            arg(&c, "-include-pch");
            arg(&c, pch_path);
        }
        arg(&c, "-MD");
        arg(&c, "-MT");
        arg(&c, obj);
        arg(&c, "-MF");
        arg(&c, dep_rel);
        arg(&c, "-o");
        arg(&c, obj);
        if (kind != EDGE_PCH) arg(&c, "-c");
        arg(&c, "--");
        arg(&c, source);
    } else {
        if (pch_header) {
            if (kind == EDGE_PCH)
                argf(&c, "/Yc%s", pch_header);
            else
                argf(&c, "/Yu%s", pch_header);
            argf(&c, "/Fp%s", pch_path);
            argf(&c, "/FI%s", pch_header);
        }
        argf(&c, "-clang:-MD");
        argf(&c, "-clang:-MT%s", obj);
        argf(&c, "-clang:-MF%s", dep_rel);
        argf(&c, "/Fo%s", obj);
        arg(&c, "-c");
        arg(&c, "--");
        arg(&c, source);
    }
    if (!cmd_check(L, &c)) {
        vec_free(&c.v);
        return false;
    }

    char desc[PATH_CAP + 32], rel[PATH_CAP];
    if (kind == EDGE_PCH) {
        snprintf(desc, sizeof(desc), "PCH %s", m->targets.data[ti].name);
    } else {
        if (!rel_path(source, m->root, rel, sizeof(rel))) str_copy(rel, sizeof(rel), source);
        fwd(rel);
        snprintf(desc, sizeof(desc), "CC %s", rel);
    }
    Graph* g = L->g;
    const u32 in = graph_node(g, source);
    const u32 out = graph_node(g, obj_abs);
    u32 pch_node = 0;
    if (pch_header) {
        char pch_abs[PATH_CAP];
        if (!abs_in_build(L, pch_path, pch_abs)) {
            vec_free(&c.v);
            return false;
        }
        pch_node = graph_node(g, pch_abs);
    }
    if (in == ~0u || out == ~0u || (pch_header && pch_node == ~0u)) {
        vec_free(&c.v);
        return mf_fail_plain(m, "out of memory");
    }
    Edge* e = graph_add_edge(g, kind);
    if (!e) {
        vec_free(&c.v);
        return mf_fail_plain(m, "out of memory");
    }
    const u32 ei = g->edges.count - 1;
    e->desc = heap_dup(desc);
    e->cmdline = heap_dup(c.v.data);
    e->cwd = heap_dup(m->build);
    e->source = heap_dup(source);
    e->depfile = heap_dup(dep_abs);
    bool ok = e->desc && e->cmdline && e->cwd && e->source && e->depfile && vec_push(&e->ins, in) &&
              vec_push(&e->outs, out);
    if (ok && pch_header && kind == EDGE_PCH && !m->target_is_linux) ok = vec_push(&e->outs, pch_node);
    if (ok && pch_header && kind != EDGE_PCH) {
        ok = vec_push(&e->implicit, pch_node);
        if (ok && pch_edge_node >= 0) ok = vec_push(&e->order_only, (u32)pch_edge_node);
    }
    for (u32 i = 0; ok && i < order->count; i++) ok = vec_push(&e->order_only, order->data[i]);
    vec_free(&c.v);
    if (!ok) return mf_fail_plain(m, "out of memory");
    return finish_edge(L, ei);
}

static bool rc_edge(Lower* L, u32 ti, const char* source, const char* res, const CompileReqs* r,
                    const Vec<u32>* order) {
    Mf* m = L->m;
    const Target* cfg = config_block(m);
    char res_abs[PATH_CAP];
    if (!abs_in_build(L, res, res_abs)) return false;
    Cmd c = {};
    arg(&c, L->llvm_rc);
    arg(&c, "/nologo");
    if (cfg)
        for (u32 i = 0; i < cfg->defines.count; i++) argf(&c, "-D%s", cfg->defines.data[i].s);
    for (u32 i = 0; i < r->defines.count; i++) argf(&c, "-D%s", r->defines.data[i]);
    arg(&c, "-DWIN32");
    if (is_debug(m)) arg(&c, "-D_DEBUG");
    if (cfg) {
        for (u32 i = 0; i < cfg->include.count; i++) argf(&c, "-I%s", cfg->include.data[i].s);
    }
    for (u32 i = 0; i < r->include.count; i++) argf(&c, "-I%s", r->include.data[i]);
    if (cfg)
        for (u32 i = 0; i < cfg->sysinclude.count; i++) argf(&c, "-I%s", cfg->sysinclude.data[i].s);
    for (u32 i = 0; i < r->sysinclude.count; i++) argf(&c, "-I%s", r->sysinclude.data[i]);
    arg(&c, "/FO");
    arg(&c, res);
    arg(&c, source);
    if (!cmd_check(L, &c)) {
        vec_free(&c.v);
        return false;
    }

    char desc[PATH_CAP + 8], rel[PATH_CAP];
    if (!rel_path(source, m->root, rel, sizeof(rel))) str_copy(rel, sizeof(rel), source);
    fwd(rel);
    snprintf(desc, sizeof(desc), "RC %s", rel);
    Graph* g = L->g;
    const u32 in = graph_node(g, source);
    const u32 out = graph_node(g, res_abs);
    Vec<u32> deps = {};
    const Target* t = &m->targets.data[ti];
    bool ok = in != ~0u && out != ~0u;
    for (u32 i = 0; ok && i < t->rcdeps.count; i++) {
        const u32 dn = graph_node(g, t->rcdeps.data[i]);
        ok = dn != ~0u && vec_push(&deps, dn);
    }
    Edge* e = ok ? graph_add_edge(g, EDGE_RC) : nullptr;
    if (!e) {
        vec_free(&deps);
        vec_free(&c.v);
        return mf_fail_plain(m, "out of memory");
    }
    const u32 ei = g->edges.count - 1;
    e->desc = heap_dup(desc);
    e->cmdline = heap_dup(c.v.data);
    e->cwd = heap_dup(m->build);
    ok = e->desc && e->cmdline && e->cwd && vec_push(&e->ins, in) && vec_push(&e->outs, out);
    for (u32 i = 0; ok && i < deps.count; i++) ok = vec_push(&e->implicit, deps.data[i]);
    for (u32 i = 0; ok && i < order->count; i++) ok = vec_push(&e->order_only, order->data[i]);
    vec_free(&deps);
    vec_free(&c.v);
    if (!ok) return mf_fail_plain(m, "out of memory");
    return finish_edge(L, ei);
}

// Response file line: one path, quoted when needed: by Windows rules (like the command line; the tools are told with
// --rsp-quoting=windows), on Linux by GNU ones, the only ones the system's ar and ld know.
static bool rsp_line(Vec<char>* rsp, const char* path) {
    Vec<char> q = {};
#ifdef _WIN32
    cmdline_arg(&q, path);
#else
    if (!path[0] || strpbrk(path, " \t\"'\\")) {
        bool put = vec_append(&q, "\"", 1);
        for (const char* p = path; put && *p; p++)
            put = ((*p != '"' && *p != '\\') || vec_append(&q, "\\", 1)) && vec_append(&q, p, 1);
        if (!put || !vec_append(&q, "\"", 1)) {
            vec_free(&q);
            return false;
        }
    } else if (!vec_append_str(&q, path)) {
        return false;
    }
#endif
    bool ok = q.data && vec_append(rsp, q.data, q.count) && vec_append(rsp, "\n", 1);
    vec_free(&q);
    return ok;
}

static bool target_has_cxx(const Target* t) {
    for (u32 i = 0; i < t->srcs.count; i++)
        if (t->srcs.data[i].lang == LANG_CXX || t->srcs.data[i].lang == LANG_OBJCXX) return true;
    return false;
}

static bool is_linux_raw_lib(const char* s) {
    if (!s || !*s) return false;
    if (s[0] == '-') return true;
    const u32 n = (u32)strlen(s);
    if (n > 2 && strcmp(s + n - 2, ".a") == 0) return true;
    if (n > 3 && strcmp(s + n - 3, ".so") == 0) return true;
    if (strstr(s, ".so.") != nullptr) return true;
    if (n > 6 && strcmp(s + n - 6, ".dylib") == 0) return true;
    if (n > 4 && strcmp(s + n - 4, ".tbd") == 0) return true;
    return false;
}

static bool has_manifest_flag(const Vec<const char*>* ldflags) {
    for (u32 i = 0; i < ldflags->count; i++) {
        const char* f = ldflags->data[i];
        if (f[0] != '/' && f[0] != '-') continue;
        char low[16] = {};
        for (u32 k = 0; k < 15 && f[1 + k]; k++) low[k] = (char)((f[1 + k] >= 'A' && f[1 + k] <= 'Z') ? f[1 + k] + 32 : f[1 + k]);
        if (!strcmp(low, "manifest") || !strncmp(low, "manifest:", 9)) return true;
    }
    return false;
}

static bool lower_target(Lower* L, u32 ti) {
    Mf* m = L->m;
    Graph* g = L->g;
    const Target* t = &m->targets.data[ti];
    const char* name = t->name;

    // Order-only inputs: custom commands in `after` may generate headers/sources, so compile/rc edges wait for them;
    // binary targets (exe / dll / lib) and `link-after` entries only produce runtime/archive outputs, so only the
    // target's final edge (lib / link / cmd) waits for them, allowing sources to compile in parallel.
    Vec<u32> compile_order = {}, final_order = {};
    for (u32 i = 0; i < t->afters.count; i++) {
        const Use& af = t->afters.data[i];
        const Target* dep = &m->targets.data[af.target];
        const u32 an = graph_node(g, dep->out_path);
        const bool need_for_compile = !af.pub && dep->kind == TK_CMD;
        if (an == ~0u || !vec_push(&final_order, an) || (need_for_compile && !vec_push(&compile_order, an))) {
            vec_free(&compile_order);
            vec_free(&final_order);
            return mf_fail_plain(m, "out of memory");
        }
    }

    bool ok = true;
    if (t->kind == TK_CMD) {
        Cmd c = {};
        Vec<char*> extra = {};
        ok = lower_run_cmd(L, t->decl, name, t, t->runs.data[0], &c);
        for (u32 k = 1; ok && k < t->runs.count; k++) {
            Cmd ck = {};
            ok = lower_run_cmd(L, t->decl, name, t, t->runs.data[k], &ck);
            if (ok) {
                char* dup = heap_dup(ck.v.data);
                if (!dup || !vec_push(&extra, dup)) {
                    free(dup);
                    ok = mf_fail_plain(m, "out of memory");
                }
            }
            vec_free(&ck.v);
        }
        if (ok) {
            Vec<u32> ins = {}, outs = {};
            for (u32 i = 0; ok && i < t->ins.count; i++) {
                const u32 id = graph_node(g, t->ins.data[i]);
                if (id == ~0u || !vec_push(&ins, id)) ok = mf_fail_plain(m, "out of memory");
            }
            for (u32 i = 0; ok && i < t->outs.count; i++) {
                const u32 id = graph_node(g, t->outs.data[i]);
                if (id == ~0u || !vec_push(&outs, id)) ok = mf_fail_plain(m, "out of memory");
            }
            Edge* e = ok ? graph_add_edge(g, EDGE_CMD) : nullptr;
            if (!e) {
                if (ok) ok = mf_fail_plain(m, "out of memory");
                vec_free(&ins);
                vec_free(&outs);
                for (u32 i = 0; i < extra.count; i++) free(extra.data[i]);
                vec_free(&extra);
            } else {
                const u32 ei = g->edges.count - 1;
                char desc[300];
                snprintf(desc, sizeof(desc), "CMD %s", name);
                e->desc = heap_dup(desc);
                e->cmdline = heap_dup(c.v.data);
                e->extra_cmds = extra;
                e->cwd = heap_dup(t->cwd ? t->cwd : m->build);
                e->ins = ins;
                e->outs = outs;
                ok = e->desc && e->cmdline && e->cwd;
                for (u32 i = 0; ok && i < final_order.count; i++) ok = vec_push(&e->order_only, final_order.data[i]);
                if (!ok) {
                    mf_fail_plain(m, "out of memory");
                } else {
                    ok = finish_edge(L, ei);
                    if (ok && !t->manual) {
                        for (u32 i = 0; ok && i < g->edges.data[ei].outs.count; i++)
                            if (!vec_push(&g->defaults, g->edges.data[ei].outs.data[i]))
                                ok = mf_fail_plain(m, "out of memory");
                    }
                }
            }
        } else {
            for (u32 i = 0; i < extra.count; i++) free(extra.data[i]);
            vec_free(&extra);
        }
        vec_free(&c.v);
        vec_free(&compile_order);
        vec_free(&final_order);
        return ok;
    }

    for (u32 i = 0; i < t->pch.count; i++) {
        if (!valid_pch_header(t->pch.data[i])) {
            vec_free(&compile_order);
            vec_free(&final_order);
            return mf_fail(m, t->decl, "invalid `pch` header '%s'", t->pch.data[i]);
        }
    }

    CompileReqs reqs;
    if (!mf_compile_reqs(m, ti, &reqs)) {
        vec_free(&compile_order);
        vec_free(&final_order);
        return false;
    }
    t = &m->targets.data[ti];

    // Objects: obj\<target>\<source relative to root>.obj ("..": "__").
    Vec<const char*> objs = {};     // relative to the build dir, in source order (arena)
    bool any_cxx_pch = false;
    if (t->pch.count) {
        for (u32 i = 0; i < t->srcs.count; i++) {
            if (t->srcs.data[i].lang != LANG_CXX) continue;
            bool excl = false;
            for (u32 k = 0; k < t->pch_exclude.count && !excl; k++) excl = glob_match(t->pch_exclude.data[k], t->srcs.data[i].path);
            if (!excl) any_cxx_pch = true;
        }
    }
    char pch_h[PATH_CAP] = {}, pch_rel[PATH_CAP] = {};
    i32 pch_out_node = -1;
    if (any_cxx_pch) {
        // gen\<target>\pch.h + pch.cpp (deferred to exec_build so manifest_load / -n / --clean never write to disk).
        // No absolute paths inside (they're content-hashed dependencies, shared across worktrees).
        char dir[PATH_CAP], pch_cpp[PATH_CAP];
        Vec<char> h = {};
        bool hok = vec_append_str(&h, "// Generated by simpbuild: the precompiled header of this target (manifest `pch`).\n"
                                      "#pragma once\n");
        for (u32 i = 0; hok && i < t->pch.count; i++) {
            const char* hdr = t->pch.data[i];
            hok = vec_append_str(&h, "#include ");
            if (hok) {
                if (hdr[0] == '<') {
                    hok = vec_append_str(&h, hdr);
                } else {
                    hok = vec_append_str(&h, "\"") && vec_append_str(&h, hdr) && vec_append_str(&h, "\"");
                }
            }
            if (hok) hok = vec_append_str(&h, "\n");
        }
        if (!hok) {
            vec_free(&h);
            ok = mf_fail_plain(m, "out of memory");
        } else if (snprintf(dir, sizeof(dir), "%s" SB_SEP "gen" SB_SEP "%s", m->build, name) >= (int)sizeof(dir) ||
                   snprintf(pch_h, sizeof(pch_h), "%s" SB_SEP "pch.h", dir) >= (int)sizeof(pch_h) ||
                   snprintf(pch_cpp, sizeof(pch_cpp), "%s" SB_SEP "pch.cpp", dir) >= (int)sizeof(pch_cpp) ||
                   snprintf(pch_rel, sizeof(pch_rel), "obj" SB_SEP "%s" SB_SEP "%s.pch", name, name) >= (int)sizeof(pch_rel)) {
            vec_free(&h);
            ok = mf_fail_plain(m, "path too long: %s", dir);
        } else {
            ok = add_gen_file(L, pch_h, h.data ? h.data : "");
            if (ok && !m->target_is_linux)
                ok = add_gen_file(L, pch_cpp, "// Generated by simpbuild.\n#include \"pch.h\"\n");
            vec_free(&h);
            if (m->target_is_linux) {
                if (ok)
                    ok = compile_edge(L, ti, pch_h, pch_rel, &reqs, LANG_CXX, EDGE_PCH, -1, pch_rel, pch_h,
                                      &compile_order);
                if (ok) {
                    char pch_abs[PATH_CAP];
                    if (!abs_in_build(L, pch_rel, pch_abs)) {
                        ok = false;
                    } else {
                        const u32 pn = graph_node(g, pch_abs);
                        if (pn == ~0u) ok = mf_fail_plain(m, "out of memory");
                        else pch_out_node = (i32)pn;
                    }
                }
            } else {
                char obj[PATH_CAP];
                if (ok && snprintf(obj, sizeof(obj), "obj" SB_SEP "%s" SB_SEP "pch.cpp.obj", name) >= (int)sizeof(obj))
                    ok = mf_fail_plain(m, "path too long: %s", name);
                if (ok)
                    ok = compile_edge(L, ti, pch_cpp, obj, &reqs, LANG_CXX, EDGE_PCH, -1, pch_rel, pch_h,
                                      &compile_order);
                if (ok) {
                    const char* obj_dup = mf_strdup(m, obj);
                    char pch_abs[PATH_CAP];
                    if (!obj_dup || !vec_push(&objs, obj_dup)) {
                        ok = mf_fail_plain(m, "out of memory");
                    } else if (!abs_in_build(L, pch_rel, pch_abs)) {
                        ok = false;
                    } else {
                        const u32 pn = graph_node(g, pch_abs);
                        if (pn == ~0u) ok = mf_fail_plain(m, "out of memory");
                        else pch_out_node = (i32)pn;
                    }
                }
            }
        }
        t = &m->targets.data[ti];
    }
    for (u32 i = 0; i < t->srcs.count && ok; i++) {
        const Src s = t->srcs.data[i];
        char rel[PATH_CAP], obj[PATH_CAP];
        if (!rel_path(s.path, m->root, rel, sizeof(rel))) {
            ok = mf_fail_plain(m, "path too long: %s", s.path);
            break;
        }
        dotdot_to_underscores(rel);
        const char* oext = s.lang == LANG_RC ? "res" : (m->target_is_linux ? "o" : "obj");
        if (snprintf(obj, sizeof(obj), "obj" SB_SEP "%s" SB_SEP "%s.%s", name, rel, oext) >= (int)sizeof(obj)) {
            ok = mf_fail_plain(m, "path too long: %s", s.path);
            break;
        }
        if (s.lang == LANG_OBJCXX && !mf_for_macos(m)) {
            ok = mf_fail(m, t->decl, "Objective-C++ source '%s' is only for macOS targets", s.path);
            break;
        }
        if (s.lang == LANG_RC) {
            if (m->target_is_linux) {
                ok = mf_fail(m, t->decl, "Windows resource file '%s' is not supported on Linux and macOS targets", s.path);
                break;
            }
            ok = rc_edge(L, ti, s.path, obj, &reqs, &compile_order);
        } else {
            bool use_pch = s.lang == LANG_CXX && any_cxx_pch;
            for (u32 k = 0; use_pch && k < t->pch_exclude.count; k++)
                if (glob_match(t->pch_exclude.data[k], s.path)) use_pch = false;
            ok = compile_edge(L, ti, s.path, obj, &reqs, s.lang, EDGE_CC, pch_out_node, pch_rel,
                              use_pch ? pch_h : nullptr, &compile_order);
        }
        t = &m->targets.data[ti];
        if (ok) {
            const char* obj_dup = mf_strdup(m, obj);
            if (!obj_dup || !vec_push(&objs, obj_dup)) ok = mf_fail_plain(m, "out of memory");
        }
    }
    compile_reqs_free(&reqs);
    if (!ok) {
        vec_free(&objs);
        vec_free(&compile_order);
        vec_free(&final_order);
        return false;
    }

    // lib / link.
    const char* out_path = t->out_path;
    char out_file[PATH_CAP], rsp_path[PATH_CAP], desc[300] = "";
    const char* slash = strrchr(out_path, SEP);
    str_copy(out_file, sizeof(out_file), slash ? slash + 1 : out_path);
    if (snprintf(rsp_path, sizeof(rsp_path), "%s" SB_SEP "rsp" SB_SEP "%s.rsp", m->build, out_file) >= (int)sizeof(rsp_path)) {
        vec_free(&objs);
        vec_free(&compile_order);
        vec_free(&final_order);
        return mf_fail_plain(m, "path too long: %s", out_file);
    }
    Vec<char> rsp = {};
    ok = vec_append(&rsp, "", 0);
    // libtool's file list has one plain path per line, no quotes; the rest of the line after a comma would be a folder.
    const bool filelist = t->kind == TK_LIB && L->libtool[0];
    if (filelist && strchr(rsp_path, ',')) {
        vec_free(&rsp);
        vec_free(&objs);
        vec_free(&compile_order);
        vec_free(&final_order);
        return mf_fail_plain(m, "the build dir can't have a comma in its path: %s", m->build);
    }
    for (u32 i = 0; ok && i < objs.count; i++)
        ok = filelist ? vec_append_str(&rsp, objs.data[i]) && vec_append(&rsp, "\n", 1) : rsp_line(&rsp, objs.data[i]);
    const bool hollow = filelist && !objs.count;           // libtool refuses to make a library of nothing
    if (ok && hollow) ok = vec_append_str(&rsp, "!<arch>\n");
    if (!ok) mf_fail_plain(m, "out of memory");
    Cmd c = {};
    Vec<u32> ins = {}, implicit = {}, outs = {};
    for (u32 i = 0; ok && i < objs.count; i++) {
        char a[PATH_CAP];
        if (!abs_in_build(L, objs.data[i], a)) {
            ok = false;
            break;
        }
        const u32 id = graph_node(g, a);
        if (id == ~0u || !vec_push(&ins, id)) ok = mf_fail_plain(m, "out of memory");
    }
    if (ok) {
        const u32 on = graph_node(g, out_path);
        if (on == ~0u || !vec_push(&outs, on)) ok = mf_fail_plain(m, "out of memory");
    }
    u8 kind = EDGE_LIB;
    if (ok && t->kind == TK_LIB) {
        kind = EDGE_LIB;
        if (hollow) {
            arg(&c, "/bin/cp");
            arg(&c, rsp_path);
            arg(&c, out_file);
        } else if (filelist) {
            arg(&c, L->libtool);
            arg(&c, "-static");
            arg(&c, "-D");                          // no dates or users in it
            arg(&c, "-no_warning_for_no_symbols");
            arg(&c, "-o");
            arg(&c, out_file);
            arg(&c, "-filelist");
            arg(&c, rsp_path);
        } else if (m->target_is_linux) {
            arg(&c, L->llvm_ar);
            arg(&c, "rcsD");
            if (mf_for_macos(m)) arg(&c, "--format=darwin");
            else if (!t->fat) arg(&c, "--thin");    // Apple's linker takes no thin ones
            if (RSP_QUOTING) arg(&c, RSP_QUOTING);
            arg(&c, out_file);
            argf(&c, "@%s", rsp_path);
        } else {
            arg(&c, L->llvm_lib);
            arg(&c, "/nologo");
            arg(&c, "/machine:x64");
            if (!t->fat) {
                arg(&c, "/llvmlibthin");
                arg(&c, "/llvmlibempty");
            }
            argf(&c, "/out:%s", out_file);
            argf(&c, "@%s", rsp_path);
        }
        snprintf(desc, sizeof(desc), "LIB %s", out_file);
        ok = cmd_check(L, &c);
    } else if (ok) {
        kind = EDGE_LINK;
        LinkReqs lr;
        ok = mf_link_reqs(m, ti, &lr);
        if (ok) {
            t = &m->targets.data[ti];
            const Target* cfg = config_block(m);
            if (m->target_is_linux) {
                bool need_cxx = target_has_cxx(t);
                bool has_shared_dep = false;
                for (u32 i = 0; i < lr.libs.count; i++) {
                    const Target* lib = &m->targets.data[lr.libs.data[i]];
                    if (lib->kind == TK_LIB && target_has_cxx(lib)) need_cxx = true;
                    if (lib->kind == TK_DLL) has_shared_dep = true;
                }
                arg(&c, need_cxx ? L->clangxx : L->clang);
                const bool mac = mf_for_macos(m);
                target_flags(m, &c);
                if (L->lld) arg(&c, "-fuse-ld=lld");
                if (RSP_QUOTING) arg(&c, RSP_QUOTING);
                if (t->kind == TK_DLL) {
                    arg(&c, mac ? "-dynamiclib" : "-shared");
                    argf(&c, mac ? "-Wl,-install_name,@rpath/%s" : "-Wl,-soname,%s", out_file);
                }
                arg(&c, "-o");
                arg(&c, out_file);
                argf(&c, "@%s", rsp_path);
                if (has_shared_dep) arg(&c, mac ? "-Wl,-rpath,@loader_path" : "-Wl,-rpath,$ORIGIN");
                Vec<const char*> ldflags = {};
                if (cfg)
                    for (u32 i = 0; ok && i < cfg->ldflags.count; i++)
                        if (!push_unique(&ldflags, cfg->ldflags.data[i].s)) ok = mf_fail_plain(m, "out of memory");
                for (u32 i = 0; ok && i < lr.ldflags.count; i++)
                    if (!push_unique(&ldflags, lr.ldflags.data[i])) ok = mf_fail_plain(m, "out of memory");
                for (u32 i = 0; ok && i < ldflags.count; i++) arg(&c, ldflags.data[i]);
                for (u32 i = 0; ok && i < lr.libs.count; i++) {
                    const Target* lib = &m->targets.data[lr.libs.data[i]];
                    char lib_rel[PATH_CAP];
                    if (!rel_path(lib->out_path, m->build, lib_rel, sizeof(lib_rel)))
                        str_copy(lib_rel, sizeof(lib_rel), lib->out_path);
                    fwd(lib_rel);
                    if (!path_is_absolute(lib_rel) && !str_starts_with(lib_rel, "./") &&
                        !str_starts_with(lib_rel, "../"))
                        argf(&c, "./%s", lib_rel);
                    else
                        arg(&c, lib_rel);
                    const u32 ln = graph_node(g, lib->out_path);
                    if (ln == ~0u || !vec_push(&implicit, ln)) ok = mf_fail_plain(m, "out of memory");
                }
                Vec<const char*> syslibs = {};
                for (u32 i = 0; ok && i < lr.syslibs.count; i++)
                    if (!push_unique(&syslibs, lr.syslibs.data[i])) ok = mf_fail_plain(m, "out of memory");
                if (cfg)
                    for (u32 i = 0; ok && i < cfg->syslibs.count; i++)
                        if (!push_unique(&syslibs, cfg->syslibs.data[i].s)) ok = mf_fail_plain(m, "out of memory");
                for (u32 i = 0; ok && i < syslibs.count; i++) {
                    const u32 n = (u32)strlen(syslibs.data[i]);
                    if (mac && n > 10 && !strcmp(syslibs.data[i] + n - 10, ".framework")) {
                        arg(&c, "-framework");
                        argf(&c, "%.*s", (int)(n - 10), syslibs.data[i]);
                    } else if (is_linux_raw_lib(syslibs.data[i])) arg(&c, syslibs.data[i]);
                    else argf(&c, "-l%s", syslibs.data[i]);
                }
                vec_free(&ldflags);
                vec_free(&syslibs);
            } else {
                char base[PATH_CAP];
                str_copy(base, sizeof(base), out_file);
                char* dot = strrchr(base, '.');
                if (dot) *dot = 0;
                arg(&c, L->lld_link);
                arg(&c, "/nologo");
                argf(&c, "@%s", rsp_path);
                argf(&c, "/out:%s", out_file);
                argf(&c, "/pdb:%s.pdb", base);
                if (t->kind == TK_DLL) {
                    arg(&c, "/dll");
                    argf(&c, "/implib:%s.lib", base);
                    char implib[PATH_CAP];
                    if (snprintf(implib, sizeof(implib), "%s" SB_SEP "%s.lib", m->build, base) >= (int)sizeof(implib)) {
                        ok = mf_fail_plain(m, "path too long: %s", base);
                    } else {
                        const u32 imp_node = graph_node(g, implib);
                        if (imp_node == ~0u || !vec_push(&outs, imp_node)) ok = mf_fail_plain(m, "out of memory");
                    }
                } else {
                    arg(&c, t->windows ? "/subsystem:windows" : "/subsystem:console");
                }
                argf(&c, "/PDBSOURCEPATH:%s", m->root);
                arg(&c, "/machine:x64");
                if (is_debug(m)) {
                    arg(&c, "/debug");
                    arg(&c, "/INCREMENTAL");
                } else if (is_release(m)) {
                    arg(&c, "/INCREMENTAL:NO");
                }
                Vec<const char*> ldflags = {};
                if (cfg)
                    for (u32 i = 0; ok && i < cfg->ldflags.count; i++)
                        if (!push_unique(&ldflags, cfg->ldflags.data[i].s)) ok = mf_fail_plain(m, "out of memory");
                for (u32 i = 0; ok && i < lr.ldflags.count; i++)
                    if (!push_unique(&ldflags, lr.ldflags.data[i])) ok = mf_fail_plain(m, "out of memory");
                // CMake (vs_link_exe) embeds the default manifest unless the target says /MANIFEST:NO.
                if (ok && !has_manifest_flag(&ldflags)) arg(&c, "/MANIFEST:EMBED");
                for (u32 i = 0; ok && i < ldflags.count; i++) arg(&c, ldflags.data[i]);
                for (u32 i = 0; ok && i < lr.libs.count; i++) {
                    const Target* lib = &m->targets.data[lr.libs.data[i]];
                    char lib_path[PATH_CAP], lib_rel[PATH_CAP];
                    if (lib->kind == TK_DLL) {
                        str_copy(lib_path, sizeof(lib_path), lib->out_path);
                        char* d = strrchr(lib_path, '.');
                        if (d) str_copy(d, (u32)(sizeof(lib_path) - (d - lib_path)), ".lib");
                    } else {
                        str_copy(lib_path, sizeof(lib_path), lib->out_path);
                    }
                    if (!rel_path(lib_path, m->build, lib_rel, sizeof(lib_rel))) str_copy(lib_rel, sizeof(lib_rel), lib_path);
                    // Prefix relative .lib paths with ".\" so lld-link never treats them as @rsp or -flags.
                    if (!path_is_absolute(lib_rel) && !str_starts_with(lib_rel, "." SB_SEP) &&
                        !str_starts_with(lib_rel, ".." SB_SEP))
                        argf(&c, "." SB_SEP "%s", lib_rel);
                    else
                        arg(&c, lib_rel);
                    const u32 ln = graph_node(g, lib_path);
                    if (ln == ~0u || !vec_push(&implicit, ln)) ok = mf_fail_plain(m, "out of memory");
                }
                Vec<const char*> syslibs = {};
                for (u32 i = 0; ok && i < lr.syslibs.count; i++)
                    if (!push_unique(&syslibs, lr.syslibs.data[i])) ok = mf_fail_plain(m, "out of memory");
                if (cfg)
                    for (u32 i = 0; ok && i < cfg->syslibs.count; i++)
                        if (!push_unique(&syslibs, cfg->syslibs.data[i].s)) ok = mf_fail_plain(m, "out of memory");
                for (const char* s : DEFAULT_SYSLIBS)
                    if (ok && !push_unique(&syslibs, s)) ok = mf_fail_plain(m, "out of memory");
                for (u32 i = 0; ok && i < syslibs.count; i++) arg(&c, syslibs.data[i]);
                vec_free(&ldflags);
                vec_free(&syslibs);
            }
            link_reqs_free(&lr);
            snprintf(desc, sizeof(desc), "LINK %s", out_file);
            if (ok) ok = cmd_check(L, &c);
        }
    }
    Edge* e = ok ? graph_add_edge(g, kind) : nullptr;
    if (!e) {
        if (ok) ok = mf_fail_plain(m, "out of memory");
        vec_free(&ins);
        vec_free(&implicit);
        vec_free(&outs);
    } else {
        const u32 ei = g->edges.count - 1;
        e->desc = heap_dup(desc);
        e->cmdline = heap_dup(c.v.data);
        e->cwd = heap_dup(m->build);
        e->rspfile = heap_dup(rsp_path);
        e->rsp = heap_dup(rsp.data);
        e->ins = ins;
        e->implicit = implicit;
        e->outs = outs;
        ok = e->desc && e->cmdline && e->cwd && e->rspfile && e->rsp;
        for (u32 i = 0; ok && i < final_order.count; i++) ok = vec_push(&e->order_only, final_order.data[i]);
        if (!ok) {
            mf_fail_plain(m, "out of memory");
        } else {
            ok = finish_edge(L, ei);
            if (ok && !t->manual && !vec_push(&g->defaults, g->edges.data[ei].outs.data[0]))
                ok = mf_fail_plain(m, "out of memory");
        }
    }
    vec_free(&c.v);
    vec_free(&rsp);
    vec_free(&objs);
    vec_free(&compile_order);
    vec_free(&final_order);
    return ok;
}

static bool tool_path(const Mf* m, const char* name, char* out) {
    return snprintf(out, PATH_CAP, "%s" SB_SEP "%s" SB_EXE_EXT, m->tools, name) < (int)PATH_CAP;
}

bool mf_lower(Mf* m, Graph* g) {
    Lower L = {};
    L.m = m;
    L.g = g;
    str_copy(L.clang_cl, sizeof(L.clang_cl), m->o->clang_cl);
    if (!tool_path(m, "lld-link", L.lld_link) || !tool_path(m, "llvm-lib", L.llvm_lib) ||
        !tool_path(m, "llvm-rc", L.llvm_rc) || !tool_path(m, "clang", L.clang) ||
        !tool_path(m, "clang++", L.clangxx) || !tool_path(m, "llvm-ar", L.llvm_ar))
        return mf_fail_plain(m, "path too long: %s", m->tools);
#ifdef _WIN32
    L.lld = true;
#else
    // Distributions package lld and the LLVM tools apart from clang: without them the system's ar and ld do.
    char lld[PATH_CAP], ar[PATH_CAP];
    const char* const ld = mf_for_macos(m) ? "ld64.lld" : "ld.lld";
    L.lld = (tool_path(m, ld, lld) && path_is_file(lld)) || find_program(ld, lld, sizeof(lld));
#ifdef __APPLE__
    if (mf_for_macos(m)) {          // Apple's own linker, and its libtool: the system's ar knows neither @file nor D
        L.lld = false;
        if (!(tool_path(m, "libtool", L.libtool) && path_is_file(L.libtool)) && !xcode_tool("libtool", L.libtool, sizeof(L.libtool)))
            return mf_fail_plain(m, "no libtool: install Xcode or the Command Line Tools (xcode-select --install)");
    }
#endif
    if (!path_is_file(L.llvm_ar) && find_program("ar", ar, sizeof(ar))) str_copy(L.llvm_ar, sizeof(L.llvm_ar), ar);
#endif
    for (u32 i = 0; i < m->targets.count; i++) {
        const Target* t = &m->targets.data[i];
        if (t->kind == TK_FLAGS || !t->live) continue;
        if (!lower_target(&L, i)) return false;
        t = &m->targets.data[i];
        char* ndup = heap_dup(t->name);
        const u32 tn = graph_node(g, t->out_path);
        if (!ndup || tn == ~0u || !vec_push(&g->target_names, ndup) || !vec_push(&g->target_nodes, tn)) {
            if (ndup && (!g->target_names.count || g->target_names.data[g->target_names.count - 1] != ndup)) free(ndup);
            return mf_fail_plain(m, "out of memory");
        }
    }
    return true;
}

// ---- entry point ---------------------------------------------------------------------------------------------------

// The active target is this machine's own (linux, linux-x64 and x86_64-linux-gnu are the same one).
static bool host_target(const Mf* m) {
    Mf host = {};
    return mf_init_target(&host, nullptr) && !strcmp(host.target_triple, m->target_triple);
}

bool manifest_load(const ManifestOpts* o, Graph* g, char* err, u32 cap) {
    if (cap) err[0] = 0;
    Mf m = {};
    m.o = o;
    m.err = err;
    m.cap = cap;
    m.cstd = 11;
    m.cxxstd = 20;
    if (!arena_init(&m.arena, 4ull * GiB)) return snprintf(err, cap, "out of memory"), false;
    bool ok = true;
    char file[PATH_CAP];
    path_absolute(o->file, nullptr, file, sizeof(file));
    if (!file[0] || !path_is_absolute(file)) ok = mf_fail_plain(&m, "%s: the manifest path must be absolute", o->file);
    const char* cfg = o->config && o->config[0] ? o->config : "debug";
    if (ok && str_copy(m.config, sizeof(m.config), cfg) != strlen(cfg)) ok = mf_fail_plain(&m, "config name too long");
    if (ok && !mf_valid_name(m.config)) ok = mf_fail_plain(&m, "bad config name '%s'", m.config);
    if (ok) ok = mf_init_target(&m, o->target);
    if (ok && o->sysroot && o->sysroot[0]) {
        if (path_has_ctrl(o->sysroot) || path_is_network(o->sysroot) || path_is_device(o->sysroot)) {
            ok = mf_fail_plain(&m, "invalid sysroot path: %s", o->sysroot);
        } else {
            path_absolute(o->sysroot, nullptr, m.sysroot, sizeof(m.sysroot));
            if (!m.sysroot[0] || path_is_network(m.sysroot) || path_is_device(m.sysroot))
                ok = mf_fail_plain(&m, "invalid sysroot path: %s", o->sysroot);
        }
    }
    if (ok) {
        if (o->source_root && o->source_root[0])
            path_absolute(o->source_root, nullptr, m.root, sizeof(m.root));
        else
            path_dir_of(m.root, sizeof(m.root), file);
        if (o->build_dir && o->build_dir[0]) {
            path_absolute(o->build_dir, nullptr, m.build, sizeof(m.build));
        } else if (!host_target(&m)) {
            if (snprintf(m.build, sizeof(m.build), "%s" SB_SEP "build" SB_SEP "sb-%s-%s", m.root, m.target_slug, m.config) <
                (int)sizeof(m.build))
                path_normalize(m.build);
            else
                m.build[0] = 0;
        } else if (snprintf(m.build, sizeof(m.build), "%s" SB_SEP "build" SB_SEP "sb-%s", m.root, m.config) <
                   (int)sizeof(m.build)) {
            path_normalize(m.build);
        } else {
            m.build[0] = 0;
        }
        path_dir_of(m.tools, sizeof(m.tools), o->clang_cl ? o->clang_cl : "");
#ifndef _WIN32
        // /usr/bin/clang is a link to /usr/lib/llvm-19/bin/clang: llvm-ar and the others are there.
        char real[PATH_CAP], dir[PATH_CAP], cxx[PATH_CAP];
        if (o->clang_cl && path_real(o->clang_cl, real, sizeof(real))) {
            path_dir_of(dir, sizeof(dir), real);
            if (path_join(cxx, sizeof(cxx), dir, "clang++") && path_is_file(cxx)) str_copy(m.tools, sizeof(m.tools), dir);
        }
#endif
#ifdef __APPLE__
        // /usr/bin/clang stands in for Xcode's: straight to that one, so a command line names the compiler that runs.
        // It has to be told where the SDK is, as any other clang has.
        if (o->clang_cl && xcode_is_shim(o->clang_cl) && xcode_tool("clang", real, sizeof(real)))
            path_dir_of(m.tools, sizeof(m.tools), real);
        if (ok && mf_for_macos(&m) && !m.sysroot[0] && !xcode_sdk(m.sysroot, sizeof(m.sysroot)))
            ok = mf_fail_plain(&m, "no macOS SDK: install Xcode or the Command Line Tools (xcode-select --install)");
#endif
        if (!m.root[0] || !m.build[0]) ok = mf_fail_plain(&m, "source root / build dir path too long");
        else if (!o->clang_cl || !m.tools[0]) ok = mf_fail_plain(&m, "no compiler path");
    }
    if (ok) ok = mf_parse_file(&m, file, m.root, ~0u, 0);
    if (ok) ok = mf_mark_live(&m);
    if (ok && strcmp(m.config, "debug") && strcmp(m.config, "release")) {
        bool known = false;
        for (u32 i = 0; i < m.configs.count; i++) known |= !strcmp(m.configs.data[i].name, m.config);
        if (!known) ok = mf_fail_plain(&m, "unknown config '%s' (debug, release or a `config` block)", m.config);
    }
    if (ok) ok = mf_resolve(&m);
    if (ok) {
        str_copy(g->root, sizeof(g->root), m.root);
        str_copy(g->build_dir, sizeof(g->build_dir), m.build);
        str_copy(g->config, sizeof(g->config), m.config);
        for (u32 i = 0; ok && i < m.files.count; i++) {
            char* fdup = heap_dup(m.files.data[i].path);
            if (!fdup || !vec_push(&g->manifest_files, fdup)) {
                free(fdup);
                ok = mf_fail_plain(&m, "out of memory");
            }
        }
        if (ok) ok = mf_lower(&m, g);
    }
    if (ok) ok = graph_check(g, err, cap);
    mf_free(&m);
    return ok;
}

}   // namespace sb
