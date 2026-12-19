// PCH-aware caching (DESIGN.md §9.2) and the object path in the key (§9.1): classification of /Yc /Yu /Fp, then
// end-to-end runs of simpbuild (SB_EXE) with clang-cl (Linux: clang++) from PATH, a scratch cache and scratch "worktrees".
#include "cc/args.h"
#include "zc/test.h"
#include "zc/proc.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include "os/os.h"
#include "test_util.h"
#include <stdio.h>

namespace {

constexpr u32 BUF = 2048;

// ---- unit: classification ----------------------------------------------------------------------------------------

struct Parsed {
    sb::CcArgs a;
    bool ok;
};

// Splits on spaces (no quoting) and parses.
void parse_line(Parsed* p, const char* line) {
    static char buf[4096];
    const char* argv[64];
    int argc = 0;
    str_copy(buf, sizeof(buf), np(line));
    for (char* s = buf; *s && argc < 64;) {
        while (*s == ' ') *s++ = 0;
        if (!*s) break;
        argv[argc++] = s;
        while (*s && *s != ' ') s++;
    }
#ifndef _WIN32
    if (argc && !strcmp(argv[0], "cl")) argv[0] = "clang-cl";      // "cl" is taken for clang-cl on Windows only
#endif
    char err[256];
    p->ok = sb::cc_parse(&p->a, argc, argv, nullptr, err, sizeof(err));
}

sb::Digest key_of(const char* line, const char* root) {
    Parsed p;
    parse_line(&p, line);
    sb::Hasher h;
    sb::hasher_begin(&h);
    sb::cc_hash_args(&p.a, root ? np(root) : nullptr, &h);
    sb::cc_free(&p.a);
    return sb::hasher_end(&h);
}

TEST(test_pch_args_classify, "pch args: /Yc /Yu /Fp classification") {
    struct Case {
        const char* line;
        u8 pch;
        bool cacheable;
        const char* path;       // pch_path
    };
    const Case cases[] = {
        {"cl -c x.cpp /Ycpch.h /Fpx.pch", sb::PCH_CREATE, false, "x.pch"},
        {"cl -c x.cpp /Yupch.h /Fpx.pch", sb::PCH_USE, true, "x.pch"},
        {"cl -c x.cpp -Yupch.h -Fpx.pch", sb::PCH_USE, true, "x.pch"},
        {"cl -c x.cpp /Yupch.h /Fp:d\\x.pch", sb::PCH_USE, true, "d\\x.pch"},
        {"cl -c x.cpp /Yupch.h /Fp: d\\x.pch", sb::PCH_USE, true, "d\\x.pch"},
        {"cl -c x.cpp /Yupch.h /Fpd\\x", sb::PCH_USE, true, "d\\x.pch"},          // no extension: .pch added
        {"cl -c x.cpp /Yupch.h /Fpx.foo", sb::PCH_USE, true, "x.foo"},
        {"cl -c x.cpp /Yu /Fpx.pch", sb::PCH_USE, true, "x.pch"},                 // #pragma hdrstop mode
        {"cl -c x.cpp /Yc /Fpx.pch", sb::PCH_CREATE, false, "x.pch"},
        {"cl -c /Fpa.pch /Fpb.pch /Yupch.h -- x.cpp", sb::PCH_USE, true, "b.pch"}, // last /Fp wins
        {"cl -c x.cpp /Ycpch.h", sb::PCH_NONE, false, ""},                        // no /Fp
        {"cl -c x.cpp /Yupch.h", sb::PCH_NONE, false, ""},
        {"cl -c x.cpp /Fpx.pch", sb::PCH_NONE, false, ""},                        // /Fp alone
        {"cl -c x.cpp /Fp: x.pch", sb::PCH_NONE, false, ""},
        {"cl -c x.cpp /Y- /Yupch.h /Fpx.pch", sb::PCH_NONE, false, ""},
        {"cl -c x.cpp /Y-", sb::PCH_NONE, false, ""},
        {"cl -c x.cpp /Ycpch.h /Yupch.h /Fpx.pch", sb::PCH_NONE, false, ""},
        {"cl -c x.cpp /Yupch.h /Yupch.h /Fpx.pch", sb::PCH_NONE, false, ""},
        {"cl -c x.cpp /Yupch.h /Fpdir\\", sb::PCH_NONE, false, ""},
        {"cl -c x.cpp /Yc pch.h /Fpx.pch", sb::PCH_NONE, false, ""},             // pch.h is a second input
        {"cl -c x.cpp /Fp x.pch /Yupch.h", sb::PCH_NONE, false, ""},             // x.pch is a second input
        {"cl x.cpp /Ycpch.h /Fpx.pch", sb::PCH_NONE, false, ""},                 // no -c
        {"cl -c x.cpp /E /Ycpch.h /Fpx.pch", sb::PCH_NONE, false, ""},
    };
    for (const Case& k : cases) {
        Parsed p;
        parse_line(&p, k.line);
        CHECK(p.ok);
        const sb::CcArgs& a = p.a;
        CHECKF(a.pch == k.pch && a.cacheable == k.cacheable && !strcmp(a.pch_path, np(k.path)),
               "[%s]: pch %u cacheable %d path [%s] why [%s]", k.line, a.pch, a.cacheable, a.pch_path, a.why);
        // /Yc: not cacheable, but parsed like a cacheable command (the driver compiles it).
        const bool has_src = k.cacheable || k.pch == sb::PCH_CREATE;
        CHECKF(has_src == (a.src_index >= 0), "[%s]: src_index %d", k.line, a.src_index);
        if (k.pch == sb::PCH_CREATE) CHECKF(!strcmp(a.why, "/Yc (PCH create)"), "[%s]: why %s", k.line, a.why);
        sb::cc_free(&p.a);
    }
}

TEST(test_pch_args_key_and_run, "pch args: /Fp /Yc /Yu are path options; kept in the command run") {
    // The root is replaced in /Fp (joined and separate), /Yc, /Yu...
    CHECK(sb::digest_eq(key_of("cl -c /YuK:\\w1\\g\\pch.h /FpK:\\w1\\b\\x.pch /FIK:\\w1\\g\\pch.h -- K:\\w1\\x.cpp",
                               "K:\\w1"),
                        key_of("cl -c /YuK:\\w2\\g\\pch.h /FpK:\\w2\\b\\x.pch /FIK:\\w2\\g\\pch.h -- K:\\w2\\x.cpp",
                               "K:\\w2")));
    CHECK(sb::digest_eq(key_of("cl -c /Yupch.h /Fp: K:\\w1\\x.pch -- K:\\w1\\x.cpp", "K:\\w1"),
                        key_of("cl -c /Yupch.h /Fp: K:\\w2\\x.pch -- K:\\w2\\x.cpp", "K:\\w2")));
    CHECK(sb::digest_eq(key_of("cl -c /YcK:\\w1\\pch.h /Fp:K:\\w1\\x.pch -- K:\\w1\\x.cpp", "K:\\w1"),
                        key_of("cl -c /YcK:\\w2\\pch.h /Fp:K:\\w2\\x.pch -- K:\\w2\\x.cpp", "K:\\w2")));
    // ...and they are part of the key.
    CHECK(!sb::digest_eq(key_of("cl -c /Yupch.h /Fpa.pch x.cpp", nullptr), key_of("cl -c /Yupch.h /Fpb.pch x.cpp",
                                                                                   nullptr)));
    CHECK(!sb::digest_eq(key_of("cl -c /Yupch.h /Fpa.pch x.cpp", nullptr), key_of("cl -c x.cpp", nullptr)));

    // /Yc: the command run keeps the PCH options and gets the usual outputs + remap flags before the source.
    Parsed p;
    parse_line(&p, "cl /nologo /Ycpch.h /Fpt.pch /FIpch.h /Foo\\pch.obj -c -- K:\\w\\g\\pch.cpp");
    CHECK(p.a.pch == sb::PCH_CREATE);
    Vec<char> cmd = {};
    sb::RunSpec rs = {np("o\\pch.obj"), np("o\\pch.d"), np("o\\pch.obj"), np("K:\\w")};
    sb::cc_run_cmdline(&p.a, &rs, &cmd);
#ifdef _WIN32
#define CL "cl"
#define MAP "-clang:-ffile-prefix-map=K:\\w\\= -clang:-ffile-prefix-map=K:/w/= "
#else
#define CL "clang-cl"
#define MAP "-clang:-ffile-prefix-map=/K/w/= "
#endif
    const char* want = CL " /nologo /Ycpch.h /Fpt.pch /FIpch.h -c /Foo\\pch.obj -clang:-MD -clang:-MFo\\pch.d "
                       "-clang:-MTo\\pch.obj /Brepro " MAP
                       "-clang:-gno-codeview-command-line -clang:-fdebug-compilation-dir=. -- K:\\w\\g\\pch.cpp";
    CHECKF(cmd.data && !strcmp(cmd.data, np(want)), "\n got %s\nwant %s", cmd.data, np(want));
    vec_free(&cmd);
    sb::cc_free(&p.a);
}

// ---- end to end ----------------------------------------------------------------------------------------------
// Helpers follow test_cc.cpp.

struct Ctx {
    char base[BUF];
    char cache[BUF];
    char slot_env[64];
    char cache_env[BUF + 32];
};

bool ctx_init(Ctx* c, const char* name) {
    *c = {};
    if (!test_dir(name, c->base, BUF)) return false;
    snprintf(c->cache, BUF, "%s" SB_SEP "cache", c->base);
    snprintf(c->cache_env, sizeof(c->cache_env), "SIMPBUILD_DIR=%s", c->cache);
    snprintf(c->slot_env, sizeof(c->slot_env), "SIMPBUILD_SLOT_NAME=sbtest-pch-%u", test_pid());
    return true;
}

bool sb_run(const Ctx* c, const char* cwd, const char* const* args, u32 n, ProcResult* r,
            const char* extra_env = nullptr) {
    const char* env[] = {c->cache_env,        c->slot_env,   "SIMPBUILD_ROOT=", "SIMPBUILD_DISABLE=",
                         "SIMPBUILD_REMAP=",  "SIMPBUILD_MAX_SIZE=", "SIMPBUILD_JOBS=4", "CL=", "_CL_=",
                         "CCC_OVERRIDE_OPTIONS=", extra_env ? extra_env : "SIMPBUILD_DISABLE="};
    ProcOpts o = {};
    o.exe = SB_EXE;
    o.args = args;
    o.arg_count = n;
    o.cwd = cwd;
    o.env = env;
    o.env_count = ARRAY_COUNT(env);
    o.flags = PROC_STDERR_MERGED;
    o.timeout_ms = 120000;
    *r = {};
    proc_run(&o, r);
    if (!r->started) check_failed(__FILE__, __LINE__, "simpbuild didn't start: %s", r->error);
    return r->started;
}

// Writes a file dated `age_s` seconds back (older than simpbuild's 2 s "being edited" window).
bool put(const char* path, const char* text, u32 age_s = 60) {
    char dir[BUF];
    path_dir_of(dir, BUF, path);
    if (!dir[0] || !dir_create_all(dir)) return false;
    if (!file_write_atomic(path, text, (u32)strlen(text))) return false;
    return file_set_mtime_ms(path, unix_ms_now() - (u64)age_s * 1000);
}

// Last event of the cache's log and its detail.
void last_event(const Ctx* c, char* ev, u32 ev_cap, char* detail, u32 detail_cap) {
    char path[BUF];
    snprintf(path, BUF, "%s" SB_SEP "log" SB_SEP "events.log", c->cache);
    ev[0] = 0;
    detail[0] = 0;
    u32 len = 0;
    char* t = test_read_file(path, &len);
    if (!t) return;
    const char* last = nullptr;
    for (char* p = t; *p;) {
        char* nl = strchr(p, '\n');
        if (nl) *nl = 0;
        if (*p) last = p;
        if (!nl) break;
        p = nl + 1;
    }
    // "<unix ms> <event> <duration ms> <detail>"
    const char* s = last ? strchr(last, ' ') : nullptr;
    if (s) {
        s++;
        const char* e = strchr(s, ' ');
        str_copy_n(ev, ev_cap, s, e ? (u32)(e - s) : (u32)strlen(s));
        const char* d = e ? strchr(e + 1, ' ') : nullptr;
        if (d) str_copy(detail, detail_cap, d + 1);
    }
    free(t);
}

// Last event is `want` and its detail starts with `detail_prefix` (when given).
bool event_is(const Ctx* c, const char* want, const char* detail_prefix = nullptr) {
    char ev[32], detail[512];
    last_event(c, ev, sizeof(ev), detail, sizeof(detail));
    if (!strcmp(ev, want) && (!detail_prefix || !strncmp(detail, detail_prefix, strlen(detail_prefix)))) return true;
    check_failed(__FILE__, __LINE__, "last event '%s' (%s), want '%s' (%s)", ev, detail, want,
                 detail_prefix ? detail_prefix : "");
    return false;
}

// A scratch worktree laid out like simpbuild build's PCH lowering (DESIGN.md §10.4):
//   <wt>\.git, <wt>\src\inc\h.h, <wt>\src\a.cpp, <wt>\build\gen\t\{pch.h, pch.cpp}, <wt>\build\obj
bool make_tree(const Ctx* c, const char* name, const char* h_value, char* wt) {
    snprintf(wt, BUF, "%s" SB_SEP "%s", c->base, name);
    char p[BUF];
    snprintf(p, BUF, "%s" SB_SEP ".git", wt);
    bool ok = dir_create_all(p);
    char hdr[256];
    snprintf(hdr, sizeof(hdr), "#pragma once\n#define H_VALUE %s\ninline int hv() { return H_VALUE; }\n", h_value);
    snprintf(p, BUF, "%s" SB_SEP "src" SB_SEP "inc" SB_SEP "h.h", wt);
    ok = ok && put(p, hdr);
    snprintf(p, BUF, "%s" SB_SEP "src" SB_SEP "a.cpp", wt);
    ok = ok && put(p, "int f() { return hv() + (int)sizeof(size_t); }\nconst char* g() { return __FILE__; }\n");
    snprintf(p, BUF, "%s" SB_SEP "build" SB_SEP "gen" SB_SEP "t" SB_SEP "pch.h", wt);
    ok = ok && put(p, "#include <stddef.h>\n#include \"h.h\"\n");
    snprintf(p, BUF, "%s" SB_SEP "build" SB_SEP "gen" SB_SEP "t" SB_SEP "pch.cpp", wt);
    ok = ok && put(p, "#include \"pch.h\"\n");
    snprintf(p, BUF, "%s" SB_SEP "build" SB_SEP "obj", wt);
    ok = ok && dir_create_all(p);
    if (!ok) check_failed(__FILE__, __LINE__, "can't create %s", wt);
    return ok;
}

#ifdef _WIN32
#define MF "-clang:-MF"
#define FO "/Fo"
#else
#define MF ""
#define FO ""
#endif

// A compile in <wt>\build: /Yc of gen\t\pch.cpp (create) or /Yu of src\<src> (use), object obj\<obj>.
struct Compile {
    char cwd[BUF], inc[BUF], gen[BUF], mt[BUF], mf[BUF], fo[BUF], src[BUF], obj_abs[BUF], pch[BUF], key[BUF];
    const char* args[24];
    u32 n;
};

void compile_init(Compile* k, const char* wt, bool create, const char* src, const char* obj) {
    *k = {};
    snprintf(k->cwd, BUF, "%s" SB_SEP "build", wt);
    snprintf(k->inc, BUF, "-I%s" SB_SEP "src" SB_SEP "inc", wt);
    snprintf(k->gen, BUF, "-I%s" SB_SEP "build" SB_SEP "gen" SB_SEP "t", wt);
    snprintf(k->mt, BUF, "-clang:-MTobj" SB_SEP "%s", obj);
    snprintf(k->mf, BUF, MF "obj" SB_SEP "%s.d", obj);
    snprintf(k->fo, BUF, FO "obj" SB_SEP "%s", obj);
    if (create)
        snprintf(k->src, BUF, "%s" SB_SEP "build" SB_SEP "gen" SB_SEP "t" SB_SEP "pch.cpp", wt);
    else
        snprintf(k->src, BUF, "%s" SB_SEP "src" SB_SEP "%s", wt, src);
    snprintf(k->obj_abs, BUF, "%s" SB_SEP "obj" SB_SEP "%s", k->cwd, obj);
    snprintf(k->pch, BUF, "%s" SB_SEP "t.pch", k->cwd);
    snprintf(k->key, BUF, "%s" SB_SEP "t.pch.sbkey", k->cwd);
#ifdef _WIN32
    const char* rest[] = {"cc", "clang-cl", "/nologo", "-TP", k->inc, k->gen, "/Z7", create ? "/Ycpch.h" : "/Yupch.h",
                          "/Fpt.pch", "/FIpch.h", "-clang:-MD", k->mt, k->mf, k->fo, "-c", "--", k->src};
    for (const char* a : rest) k->args[k->n++] = a;
#else
    // The PCH is the one thing a create writes: the header itself compiled to t.pch.
    snprintf(k->mt, BUF, "%s", create ? "t.pch" : k->fo);
    const char* rest[] = {"cc", "clang++", k->inc, k->gen, "-g", "-MD", "-MT", k->mt, "-MF", k->mf, "-o", k->mt};
    for (const char* a : rest) k->args[k->n++] = a;
    const char* make[] = {"-x", "c++-header", "--", k->src};
    const char* use[] = {"-include-pch", "t.pch", "-c", "--", k->src};
    if (create)
        for (const char* a : make) k->args[k->n++] = a;
    else
        for (const char* a : use) k->args[k->n++] = a;
    if (create) snprintf(k->src, BUF, "%s/build/gen/t/pch.h", wt);
#endif
}

char* read_all(const char* path, u32* len) {
    *len = 0;
    return test_read_file(path, len);
}

bool same_file(const char* path, const char* want, u32 want_len) {
    u32 len = 0;
    char* got = read_all(path, &len);
    bool ok = got && want && len == want_len && memcmp(got, want, len) == 0;
    free(got);
    return ok;
}

bool run_ok(const Ctx* c, const Compile* k, const char* extra_env = nullptr) {
    ProcResult r;
    if (!sb_run(c, k->cwd, k->args, k->n, &r, extra_env)) return false;
    const bool ok = r.exit_code == 0;
    CHECKF(ok, "exit %u: %s", r.exit_code, r.out.data ? r.out.data : "");
    proc_result_free(&r);
    return ok;
}

// The sidecar: "<64hex> <size> <mtime>\n". "" when missing / not that shape.
void read_key(const Compile* k, char* out) {
    out[0] = 0;
    u32 len = 0;
    char* t = read_all(k->key, &len);
    if (t && len >= 69 && t[64] == ' ' && t[len - 1] == '\n') {
        const char* sp = strchr(t + 65, ' ');
        if (sp && sp > t + 65 && sp + 1 < t + len - 1) str_copy_n(out, 65, t, 64);
    }
    free(t);
}

TEST(test_pch_e2e_create_use_worktrees, "pch e2e: /Yc key, /Yu miss + hit, second worktree, header change") {
    Ctx c;
    CHECK(ctx_init(&c, "pch-e2e"));
    char wt1[BUF], wt2[BUF];
    if (!make_tree(&c, "wt1", "1", wt1)) return;
    Compile yc1, yu1;
    compile_init(&yc1, wt1, true, nullptr, "pch.cpp.obj");
    compile_init(&yu1, wt1, false, "a.cpp", "a.cpp.obj");

    // /Yc: compiled (not cached), the .pch and its key written.
    if (!run_ok(&c, &yc1)) return;
    CHECK(event_is(&c, "passthrough", "/Yc: PCH key written"));
    CHECK(path_is_file(yc1.pch));
#ifdef _WIN32
    CHECK(path_is_file(yc1.obj_abs));
#endif
    char key1[65];
    read_key(&yc1, key1);
    CHECKF(strlen(key1) == 64, "sidecar: [%s]", key1);
    u64 pch_ms = 0, key_ms = 0;
    CHECK(file_mtime_ms(yc1.pch, &pch_ms) && file_mtime_ms(yc1.key, &key_ms) && key_ms >= pch_ms);
    // A second /Yc gives the same key (it names what the PCH is built from, not the .pch bytes).
    if (!run_ok(&c, &yc1)) return;
    char again[65];
    read_key(&yc1, again);
    CHECKF(!strcmp(key1, again), "%s / %s", key1, again);

    // /Yu: miss, then hit with the same object.
    if (!run_ok(&c, &yu1)) return;
    CHECK(event_is(&c, "miss"));
    u32 obj_len = 0;
    char* obj1 = read_all(yu1.obj_abs, &obj_len);
    CHECK(obj1 && obj_len > 0);
    file_delete(yu1.obj_abs);
    if (!run_ok(&c, &yu1)) return;
    CHECK(event_is(&c, "hit"));
    CHECK(same_file(yu1.obj_abs, obj1, obj_len));

    // Second worktree: its own /Yc gives the same key; its /Yu hits with a byte-identical object.
    if (!make_tree(&c, "wt2", "1", wt2)) return;
    Compile yc2, yu2;
    compile_init(&yc2, wt2, true, nullptr, "pch.cpp.obj");
    compile_init(&yu2, wt2, false, "a.cpp", "a.cpp.obj");
    if (!run_ok(&c, &yc2)) return;
    CHECK(event_is(&c, "passthrough", "/Yc: PCH key written"));
    char key2[65];
    read_key(&yc2, key2);
    CHECKF(!strcmp(key1, key2), "wt1 %s / wt2 %s", key1, key2);
    if (!run_ok(&c, &yu2)) return;
    CHECK(event_is(&c, "hit"));
    CHECK(same_file(yu2.obj_abs, obj1, obj_len));

    // The object compiled for real in wt2 (no cache) is the same too: the hit is what clang would have produced.
    {
        char cache2[BUF + 32];
        snprintf(cache2, sizeof(cache2), "SIMPBUILD_DIR=%s" SB_SEP "cache-other", c.base);
        Ctx c2 = c;
        str_copy(c2.cache_env, sizeof(c2.cache_env), cache2);
        snprintf(c2.cache, BUF, "%s" SB_SEP "cache-other", c.base);
        file_delete(yu2.obj_abs);
        if (!run_ok(&c2, &yc2) || !run_ok(&c2, &yu2)) return;
        CHECK(event_is(&c2, "miss"));
        CHECK(same_file(yu2.obj_abs, obj1, obj_len));
    }

    // A header inside the PCH changes in wt1: /Yc writes another key, /Yu misses and gives another object.
    char hp[BUF];
    snprintf(hp, BUF, "%s" SB_SEP "src" SB_SEP "inc" SB_SEP "h.h", wt1);
    CHECK(put(hp, "#pragma once\n#define H_VALUE 2\ninline int hv() { return H_VALUE; }\n", 30));
    if (!run_ok(&c, &yc1)) return;
    char key3[65];
    read_key(&yc1, key3);
    CHECKF(strlen(key3) == 64 && strcmp(key3, key1) != 0, "key after the header change: %s (was %s)", key3, key1);
    if (!run_ok(&c, &yu1)) return;
    CHECK(event_is(&c, "miss"));
    CHECK(!same_file(yu1.obj_abs, obj1, obj_len));
    if (!run_ok(&c, &yu1)) return;
    CHECK(event_is(&c, "hit"));
    // wt2 (old header, old PCH) still hits its own result.
    if (!run_ok(&c, &yu2)) return;
    CHECK(event_is(&c, "hit"));
    CHECK(same_file(yu2.obj_abs, obj1, obj_len));
    free(obj1);
}

TEST(test_pch_e2e_no_key, "pch e2e: /Yu without a usable key passes through; failed /Yc leaves no key") {
    Ctx c;
    CHECK(ctx_init(&c, "pch-nokey"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", "1", wt)) return;
    Compile yc, yu;
    compile_init(&yc, wt, true, nullptr, "pch.cpp.obj");
    compile_init(&yu, wt, false, "a.cpp", "a.cpp.obj");

    // A .pch built without simpbuild: no key, /Yu compiles as given.
    if (!run_ok(&c, &yc, "SIMPBUILD_DISABLE=1")) return;
    CHECK(path_is_file(yc.pch) && !path_is_file(yc.key));
    file_delete(yu.obj_abs);
    if (!run_ok(&c, &yu)) return;
    CHECK(event_is(&c, "passthrough", "pch without simpbuild key"));
    CHECK(path_is_file(yu.obj_abs));

    // With a key: cacheable.
    if (!run_ok(&c, &yc)) return;
    if (!run_ok(&c, &yu)) return;
    CHECK(event_is(&c, "miss"));
    if (!run_ok(&c, &yu)) return;
    CHECK(event_is(&c, "hit"));

    // A key older than the .pch (the .pch was rebuilt without simpbuild): passthrough.
    u64 pch_ms = 0;
    CHECK(file_mtime_ms(yc.pch, &pch_ms));
    CHECK(file_set_mtime_ms(yc.key, pch_ms - 5000));
    if (!run_ok(&c, &yu)) return;
    CHECK(event_is(&c, "passthrough", "pch without simpbuild key"));

    // Malformed keys (including old 65-byte format and embedded NUL): passthrough.
    const char* const bad[] = {"", "abc\n", "zz34567890123456789012345678901234567890123456789012345678901234\n",
                               "1234567890123456789012345678901234567890123456789012345678901234\n",
                               "1234567890123456789012345678901234567890123456789012345678901234 x\n",
                               "1234567890123456789012345678901234567890123456789012345678901234 1 2 extra\n"};
    for (const char* b : bad) {
        CHECK(file_write_atomic(yc.key, b, (u32)strlen(b)));
        if (!run_ok(&c, &yu)) return;
        CHECK(event_is(&c, "passthrough", "pch without simpbuild key"));
    }
    // Embedded NUL in .sbkey: passthrough.
    {
        char nul_key[80];
        memcpy(nul_key, "1234567890123456789012345678901234567890123456789012345678901234 1 2\n\0x", 71);
        CHECK(file_write_atomic(yc.key, nul_key, 71));
        if (!run_ok(&c, &yu)) return;
        CHECK(event_is(&c, "passthrough", "pch without simpbuild key"));
    }

    // Stale PCH: changing the .pch's mtime (even backwards) invalidates the exact-match .sbkey!
    if (!run_ok(&c, &yc)) return;
    CHECK(path_is_file(yc.key));
    CHECK(file_mtime_ms(yc.pch, &pch_ms));
    CHECK(file_set_mtime_ms(yc.pch, pch_ms - 5000));
    if (!run_ok(&c, &yu)) return;
    CHECK(event_is(&c, "passthrough", "pch without simpbuild key"));

    // A failing /Yc removes the old key: later /Yu compiles can't use it with whatever .pch is left.
    if (!run_ok(&c, &yc)) return;
    CHECK(path_is_file(yc.key));
    char pp[BUF];
    snprintf(pp, BUF, "%s" SB_SEP "build" SB_SEP "gen" SB_SEP "t" SB_SEP "pch.h", wt);
    CHECK(put(pp, "#include \"h.h\"\nint broken( {\n"));
    ProcResult r;
    if (sb_run(&c, yc.cwd, yc.args, yc.n, &r)) {
        CHECKF(r.exit_code != 0, "broken /Yc exit 0: %s", r.out.data ? r.out.data : "");
        proc_result_free(&r);
    }
    CHECK(!path_is_file(yc.key));

    // No .pch at all: passthrough (the compiler reports the error).
    file_delete(yc.pch);
    if (sb_run(&c, yu.cwd, yu.args, yu.n, &r)) {
        CHECK(r.exit_code != 0);
        proc_result_free(&r);
    }
    CHECK(event_is(&c, "passthrough", "PCH not found"));
}

TEST(test_pch_e2e_object_path_in_key, "cc e2e: the object path is part of the key") {
    Ctx c;
    CHECK(ctx_init(&c, "pch-objpath"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", "1", wt)) return;
    // A plain compile (no PCH) of src\a.cpp to two object paths.
    char cwd[BUF], inc[BUF], src[BUF];
    snprintf(cwd, BUF, "%s" SB_SEP "build", wt);
    snprintf(inc, BUF, "-I%s" SB_SEP "src" SB_SEP "inc", wt);
    snprintf(src, BUF, "%s" SB_SEP "src" SB_SEP "a.cpp", wt);
#ifdef _WIN32
    const char* a1[] = {"cc", "clang-cl", "/nologo", "-TP", inc, "/Z7", "/FIh.h", "/Foobj" SB_SEP "one.obj", "-c", "--", src};
    const char* a2[] = {"cc", "clang-cl", "/nologo", "-TP", inc, "/Z7", "/FIh.h", "/Foobj" SB_SEP "two.obj", "-c", "--", src};
#else
    const char* a1[] = {"cc", "clang++", inc, "-g", "-include", "stddef.h", "-include", "h.h", "-o", "obj/one.obj", "-c", "--", src};
    const char* a2[] = {"cc", "clang++", inc, "-g", "-include", "stddef.h", "-include", "h.h", "-o", "obj/two.obj", "-c", "--", src};
#endif
    ProcResult r;
    for (int round = 0; round < 2; round++) {
        if (!sb_run(&c, cwd, a1, ARRAY_COUNT(a1), &r)) return;
        CHECKF(r.exit_code == 0, "%s", r.out.data ? r.out.data : "");
        proc_result_free(&r);
        CHECK(event_is(&c, round ? "hit" : "miss"));
    }
    if (!sb_run(&c, cwd, a2, ARRAY_COUNT(a2), &r)) return;
    CHECKF(r.exit_code == 0, "%s", r.out.data ? r.out.data : "");
    proc_result_free(&r);
    CHECK(event_is(&c, "miss"));
#ifdef _WIN32
    // The objects differ only by the name written into them (S_OBJNAME).
    char o1[BUF], o2[BUF];
    snprintf(o1, BUF, "%s" SB_SEP "obj" SB_SEP "one.obj", cwd);
    snprintf(o2, BUF, "%s" SB_SEP "obj" SB_SEP "two.obj", cwd);
    u32 l1 = 0, l2 = 0;
    char* b1 = read_all(o1, &l1);
    char* b2 = read_all(o2, &l2);
    CHECK(b1 && b2 && (l1 != l2 || memcmp(b1, b2, l1) != 0));
    free(b1);
    free(b2);
#endif
}

}   // namespace
