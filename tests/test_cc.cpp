// simpbuild cc / run: unit tests of the cmd helpers (raw command-line tail, result blob, depfile on a hit) and
// end-to-end runs of simpbuild (SB_EXE) with clang-cl (Linux: clang++) from PATH, a scratch cache and scratch "worktrees".
#include "cmd/cmd_util.h"
#include "zc/test.h"
#include "zc/proc.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include "os/os.h"
#include "test_util.h"
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")
#endif

namespace {

constexpr u32 BUF = 2048;

// ---- unit: raw command line ----------------------------------------------------------------------------------

const char* const SPLIT_CASES[] = {
    "x.exe a b c",
    "\"C:\\a b\\simpbuild.exe\" cc --root=K:\\w cmd.exe /C \"a && b\"",
    "x a\\\\\"b c\" d",
    "x a\\\"b c",
    "x \"a\"\"b\" c",
    "x \"a\"\"\"b\" c",
    "x \"\"\"\"\"\" y",
    "x a\"\"b",
    "x \"a b\"\"c d\" e",
    "x\t\ta  ",
    "x \"\" \"\"",
    "x \\\\\\\\\" a",
    "x a\\\\b\\ c",
    "\"x\"y z",
    "x \"unterminated",
    "x \"\"\"a\"\"\" b",
    "x a\"\"\"\"b c",
    "x \"a\\\"b\" \"c\\\\\" d",
    "x \"a\\\\\"\"b\" c",
    "x \"\"\"\" c",
    "x \"a\"\"\"\"b\" c",
    "x -clang:-MFobj\\a.d \"-IC:\\Program Files\\x\" -- \"K:\\my src\\a.cpp\"",
};

#ifdef _WIN32
TEST(test_cmdline_split_like_shell32, "cmd: command line splits like CommandLineToArgvW") {
    for (const char* line : SPLIT_CASES) {
        wchar_t w[512];
        CHECK(wide_from_utf8(w, 512, line) > 0);
        int n = 0;
        wchar_t** av = CommandLineToArgvW(w, &n);
        CHECK(av != nullptr);
        if (!av) continue;
        const char* s = line;
        Vec<char> v = {};
        int k = 0;
        for (;; k++) {
            v.count = 0;
            const char* next = sb::cmdline_next_arg(s, k == 0, &v);
            if (!next) break;
            char ref[512] = "";
            if (k < n) utf8_from_wide(ref, 512, av[k]);
            CHECKF(k < n && strcmp(ref, v.data) == 0, "[%s] arg %d: got [%s] want [%s]", line, k, v.data, ref);
            s = next;
        }
        CHECKF(k == n, "[%s]: %d args, CommandLineToArgvW %d", line, k, n);
        vec_free(&v);
        LocalFree(av);
    }
}
#endif

// On Windows a command line starts with a program path, where '\' and '"' work differently.
#ifdef _WIN32
constexpr bool FIRST_IS_A_PATH = true;
#else
constexpr bool FIRST_IS_A_PATH = false;
#endif

// The two splitters agree: cmdline_split (what runs a command) and cmdline_next_arg (what cuts our own line).
TEST(test_cmdline_split_same, "cmd: cmdline_split and cmdline_next_arg agree") {
    for (const char* line : SPLIT_CASES) {
        Vec<char*> all = {};
        CHECK(sb::cmdline_split(line, &all));
        const char* s = line;
        Vec<char> v = {};
        u32 k = 0;
        for (;; k++) {
            v.count = 0;
            const char* next = sb::cmdline_next_arg(s, FIRST_IS_A_PATH && k == 0, &v);
            if (!next) break;
            CHECKF(k < all.count && !strcmp(all.data[k], v.data), "[%s] arg %u: [%s] / [%s]", line, k, v.data,
                   k < all.count ? all.data[k] : "(none)");
            s = next;
        }
        CHECKF(k == all.count, "[%s]: %u / %u args", line, k, all.count);
        vec_free(&v);
        sb::str_list_free(&all);
    }
}

TEST(test_cmdline_tail_verbatim, "cmd: raw command tail is verbatim") {
    const char* line = "\"C:\\a b\\simpbuild.exe\" run -- cmd.exe /C \"cd . && lld-link /OUT:\"x y.exe\" a.obj\"";
    const char* tail = sb::cmdline_tail(line, 3);
    CHECKF(strcmp(tail, "cmd.exe /C \"cd . && lld-link /OUT:\"x y.exe\" a.obj\"") == 0, "%s", tail);
    CHECKF(strcmp(sb::cmdline_tail(line, 2), "-- cmd.exe /C \"cd . && lld-link /OUT:\"x y.exe\" a.obj\"") == 0, "%s",
           sb::cmdline_tail(line, 2));
    CHECK(strcmp(sb::cmdline_tail(line, 40), "") == 0);
    CHECK(strcmp(sb::cmdline_tail("simpbuild.exe   cc\t  clang-cl  -c  a.cpp", 2), "clang-cl  -c  a.cpp") == 0);

    const char* cc = "simpbuild cc --root=K:\\w clang-cl \"-IK:\\my dir\" -c -- K:\\w\\a.cpp";
    const char* args[] = {"clang-cl", "-IK:\\my dir", "-c", "--", "K:\\w\\a.cpp"};
    CHECK(sb::cmdline_tail_matches(sb::cmdline_tail(cc, 3), 5, args));
    CHECK(!sb::cmdline_tail_matches(sb::cmdline_tail(cc, 3), 4, args));     // one argument left over
    CHECK(!sb::cmdline_tail_matches(sb::cmdline_tail(cc, 2), 5, args));     // shifted
    const char* other[] = {"clang-cl", "-IK:\\my", "dir", "-c", "--"};
    CHECK(!sb::cmdline_tail_matches(sb::cmdline_tail(cc, 3), 5, other));
}

// ---- unit: result blob -----------------------------------------------------------------------------------------

TEST(test_blob_roundtrip, "cmd: result blob encode / decode") {
    const char out[] = "<root>\\src\\a.cpp(3,2): warning: x\r\nsecond line\n\0binary";
    const u32 out_len = sizeof(out) - 1;
    const char deps[] = "<root>\\src\\a.cpp\n<root>\\src\\inc\\h.h\nC:\\sdk\\x.h\n";
    Vec<char> blob = {};
    sb::blob_encode(&blob, out, out_len, deps, (u32)strlen(deps));
    sb::ResultBlob b;
    CHECK(sb::blob_decode(blob.data, blob.count, &b));
    CHECK(b.output_len == out_len && memcmp(b.output, out, out_len) == 0);
    CHECK(b.deps_len == strlen(deps) && memcmp(b.deps, deps, b.deps_len) == 0);

    // Every truncation, and one extra byte, is malformed.
    for (u32 n = 0; n < blob.count; n++) CHECKF(!sb::blob_decode(blob.data, n, &b), "truncated at %u decoded", n);
    Vec<char> longer = {};
    sb::vec_append(&longer, blob.data, blob.count);
    sb::vec_append_str(&longer, "x");
    CHECK(!sb::blob_decode(longer.data, longer.count, &b));

    // Empty sections are fine.
    Vec<char> empty = {};
    sb::blob_encode(&empty, "", 0, "", 0);
    CHECK(sb::blob_decode(empty.data, empty.count, &b) && b.output_len == 0 && b.deps_len == 0);

    const char* bad[] = {
        "simpbuild-result 2\noutput 0\ndeps 0\n",
        "simpbuild-result 1\noutput 99999999999\ndeps 0\n",
        "simpbuild-result 1\noutput 4294967295\nx",
        "simpbuild-result 1\noutput -1\ndeps 0\n",
        "simpbuild-result 1\noutput 0\ndeps 3\nabc",          // dependency list not ending with a newline
        "simpbuild-result 1\noutput 0\ndepfile 0\n",
        "simpbuild-result 1\noutput 0 \ndeps 0\n",
        "simpbuild-result 1\ndeps 0\noutput 0\n",
        "",
    };
    for (const char* t : bad) CHECKF(!sb::blob_decode(t, (u32)strlen(t), &b), "decoded: %s", t);
    vec_free(&blob);
    vec_free(&longer);
    vec_free(&empty);
}

TEST(test_depfile_from_deps, "cmd: depfile written on a hit") {
    const char* deps = np("<root>\\src\\a.cpp\n<root>\\src\\inc\\h.h\nC:\\Program Files\\sdk\\x.h\n");
    Vec<char> d = {};
    CHECK(sb::depfile_from_deps(&d, np("obj\\a.cpp.obj"), deps, (u32)strlen(deps), np("K:\\my wt")));
    const char* want = np("obj\\a.cpp.obj: K:\\my\\ wt\\src\\a.cpp \\\n  K:\\my\\ wt\\src\\inc\\h.h \\\n"
                       "  C:\\Program\\ Files\\sdk\\x.h\n");
    CHECKF(d.data && strcmp(d.data, want) == 0, "%s", d.data ? d.data : "(null)");

    // It parses back to the expanded paths.
    Vec<char*> parsed = {};
    CHECK(sb::depfile_parse(d.data, d.count, &parsed));
    CHECKF(parsed.count == 3, "%u deps", parsed.count);
    if (parsed.count == 3) {
        CHECK(strcmp(parsed.data[0], np("K:\\my wt\\src\\a.cpp")) == 0);
        CHECK(strcmp(parsed.data[1], np("K:\\my wt\\src\\inc\\h.h")) == 0);
        CHECK(strcmp(parsed.data[2], np("C:\\Program Files\\sdk\\x.h")) == 0);
    }
    sb::str_list_free(&parsed);

    // <root> without a root, an empty line, no dependency at all: refused.
    d.count = 0;
    CHECK(!sb::depfile_from_deps(&d, "a.obj", deps, (u32)strlen(deps), nullptr));
    d.count = 0;
    CHECK(sb::depfile_from_deps(&d, "a.obj", np("C:\\x.h\n"), 7, nullptr));
    d.count = 0;
    CHECK(!sb::depfile_from_deps(&d, "a.obj", np("C:\\x.h\n\n"), 8, nullptr));
    d.count = 0;
    CHECK(!sb::depfile_from_deps(&d, "a.obj", "", 0, np("K:\\w")));
    vec_free(&d);
}

// ---- end to end ----------------------------------------------------------------------------------------------

struct Ctx {
    char base[BUF];             // scratch dir of this test (long path form)
    char cache[BUF];
    char slot_env[64];
    char cache_env[BUF + 32];
};

bool ctx_init(Ctx* c, const char* name) {
    *c = {};
    if (!test_dir(name, c->base, BUF)) return false;
    snprintf(c->cache, BUF, "%s" SB_SEP "cache", c->base);
    snprintf(c->cache_env, sizeof(c->cache_env), "SIMPBUILD_DIR=%s", c->cache);
    snprintf(c->slot_env, sizeof(c->slot_env), "SIMPBUILD_SLOT_NAME=sbtest-%u", test_pid());
    return true;
}

// Runs simpbuild.exe (args, or a raw command line when `raw` is set) in cwd with the test's cache. Output merged.
bool sb_run(const Ctx* c, const char* cwd, const char* const* args, u32 n, ProcResult* r,
            const char* extra_env = nullptr, const char* raw = nullptr) {
    const char* env[] = {c->cache_env,        c->slot_env,   "SIMPBUILD_ROOT=", "SIMPBUILD_DISABLE=",
                         "SIMPBUILD_REMAP=",  "SIMPBUILD_MAX_SIZE=", "SIMPBUILD_JOBS=4", "CL=", "_CL_=",
                         "CCC_OVERRIDE_OPTIONS=", "CPATH=", "CPLUS_INCLUDE_PATH=", "DEPENDENCIES_OUTPUT=",
                         "SUNPRO_DEPENDENCIES=", "COMPILER_PATH=", extra_env ? extra_env : "SIMPBUILD_DISABLE="};
    ProcOpts o = {};
    o.exe = SB_EXE;
    o.args = args;
    o.arg_count = n;
    o.cmdline = raw;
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

// Writes a file and dates it a minute back (older than simpbuild's 2 s "being edited" window).
bool put(const char* path, const char* text) {
    char dir[BUF];
    path_dir_of(dir, BUF, path);
    if (!dir[0] || !dir_create_all(dir)) return false;
    if (!file_write_atomic(path, text, (u32)strlen(text))) return false;
    return file_set_mtime_ms(path, unix_ms_now() - 60000);
}

// Last event of the cache's log ("hit", "miss", ...), its detail, and the number of lines.
u32 last_event(const Ctx* c, char* ev, u32 ev_cap, char* detail = nullptr, u32 detail_cap = 0) {
    char path[BUF];
    snprintf(path, BUF, "%s" SB_SEP "log" SB_SEP "events.log", c->cache);
    ev[0] = 0;
    if (detail) detail[0] = 0;
    u32 len = 0;
    char* t = test_read_file(path, &len);
    if (!t) return 0;
    u32 lines = 0;
    const char* last = nullptr;
    for (char* p = t; *p;) {
        char* nl = strchr(p, '\n');
        if (nl) *nl = 0;
        if (*p) {
            last = p;
            lines++;
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (last) {
        // "<unix ms> <event> <duration ms> <detail>"
        const char* s = strchr(last, ' ');
        if (s) {
            s++;
            const char* e = strchr(s, ' ');
            u32 n = e ? (u32)(e - s) : (u32)strlen(s);
            str_copy_n(ev, ev_cap, s, n);
            if (e && detail) {
                const char* d = strchr(e + 1, ' ');
                if (d) str_copy(detail, detail_cap, d + 1);
            }
        }
    }
    free(t);
    return lines;
}

bool event_is(const Ctx* c, const char* want) {
    char ev[32], detail[512];
    last_event(c, ev, sizeof(ev), detail, sizeof(detail));
    if (strcmp(ev, want) == 0) return true;
    check_failed(__FILE__, __LINE__, "last event '%s' (%s), want '%s'", ev, detail, want);
    return false;
}

// path_same of some part of hay.
bool has_path(const char* hay, const char* needle) {
    if (!hay) return false;
    size_t n = strlen(needle);
    for (const char* s = hay; *s; s++) {
        if (strlen(s) < n) return false;
        if (sb::path_same_n(s, needle, (u32)n)) return true;
    }
    return false;
}

// A scratch worktree: <base>\<name>\{.git, src\a.cpp, src\inc\h.h, build\obj\}. git_file: ".git" is a file.
bool make_tree(const Ctx* c, const char* name, bool git_file, const char* header, char* wt) {
    snprintf(wt, BUF, "%s" SB_SEP "%s", c->base, name);
    char p[BUF];
    snprintf(p, BUF, "%s" SB_SEP ".git", wt);
    bool ok = git_file ? put(p, "gitdir: x\n") : dir_create_all(p);
    snprintf(p, BUF, "%s" SB_SEP "src" SB_SEP "a.cpp", wt);
    ok = ok && put(p, "#include \"h.h\"\nint f() { return H_VALUE; }\n");
    snprintf(p, BUF, "%s" SB_SEP "src" SB_SEP "inc" SB_SEP "h.h", wt);
    ok = ok && put(p, header);
    snprintf(p, BUF, "%s" SB_SEP "src" SB_SEP "warn.cpp", wt);
    ok = ok && put(p, "#warning simpbuild-test-warning\nint w() { return 0; }\n");
    snprintf(p, BUF, "%s" SB_SEP "src" SB_SEP "bad.cpp", wt);
    ok = ok && put(p, "int b( { return 0; }\n");
    snprintf(p, BUF, "%s" SB_SEP "src" SB_SEP "date.cpp", wt);
    ok = ok && put(p, "const char* d() { return __DATE__; }\n");
    snprintf(p, BUF, "%s" SB_SEP "build" SB_SEP "obj", wt);
    ok = ok && dir_create_all(p);
    if (!ok) check_failed(__FILE__, __LINE__, "can't create %s", wt);
    return ok;
}

// The compiler of the end-to-end tests and its options.
#ifdef _WIN32
#define COMPILER "clang-cl"
#define CC_START COMPILER, "/nologo", "-TP"
#define DEBUG_INFO "/Z7"
#define MD "-clang:-MD"
#define MT "-clang:-MT"
#define MF "-clang:-MF"
#define FO "/Fo"
#define PREPROCESS "/E"
const char* const ENV_CASES[] = {"CL=/nologo", "_CL_=/nologo", "CCC_OVERRIDE_OPTIONS=+-w"};
#else
#define COMPILER "clang++"
#define CC_START COMPILER, "-Wall"
#define DEBUG_INFO "-g"
#define MD "-MD"
#define MT "-MT"
#define MF "-MF"
#define FO "-o"
#define PREPROCESS "-E"
const char* const ENV_CASES[] = {"CCC_OVERRIDE_OPTIONS=+-w", "CPATH=/nowhere", "CPLUS_INCLUDE_PATH=/nowhere",
                                 "DEPENDENCIES_OUTPUT=all.d", "SUNPRO_DEPENDENCIES=all.d", "COMPILER_PATH=/nowhere"};
#endif

// A CMake-style compile of <wt>\src\<src> to obj\<src>.obj, in <wt>\build.
struct Compile {
    char cwd[BUF], inc[BUF], mt[BUF], mf[BUF], fo[BUF], src[BUF], obj_abs[BUF], dep_abs[BUF];
    const char* args[16];
    u32 n;
};

void compile_init(Compile* k, const char* wt, const char* src, const char* root_opt = nullptr) {
    *k = {};
    snprintf(k->cwd, BUF, "%s" SB_SEP "build", wt);
    snprintf(k->inc, BUF, "-I%s" SB_SEP "src" SB_SEP "inc", wt);
    snprintf(k->mt, BUF, MT "obj" SB_SEP "%s.obj", src);
    snprintf(k->mf, BUF, MF "obj" SB_SEP "%s.obj.d", src);
    snprintf(k->fo, BUF, FO "obj" SB_SEP "%s.obj", src);
    snprintf(k->src, BUF, "%s" SB_SEP "src" SB_SEP "%s", wt, src);
    snprintf(k->obj_abs, BUF, "%s" SB_SEP "obj" SB_SEP "%s.obj", k->cwd, src);
    snprintf(k->dep_abs, BUF, "%s" SB_SEP "obj" SB_SEP "%s.obj.d", k->cwd, src);
    k->args[k->n++] = "cc";
    if (root_opt) k->args[k->n++] = root_opt;
    const char* rest[] = {CC_START, k->inc, DEBUG_INFO, MD, k->mt, k->mf, k->fo,
                          "-c", "--", k->src};
    for (const char* a : rest) k->args[k->n++] = a;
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

bool run_ok(const Ctx* c, const Compile* k, ProcResult* r, const char* extra_env = nullptr) {
    if (!sb_run(c, k->cwd, k->args, k->n, r, extra_env)) return false;
    CHECKF(r->exit_code == 0, "exit %u: %s", r->exit_code, r->out.data ? r->out.data : "");
    return r->exit_code == 0;
}

TEST(test_cc_e2e_hit_across_worktrees, "cc e2e: miss, hit, copied worktree, header edit, link") {
    Ctx c;
    CHECK(ctx_init(&c, "cc-e2e"));
    char wt1[BUF], wt2[BUF];
    if (!make_tree(&c, "wt1", false, "#define H_VALUE 1\n", wt1)) return;
    Compile k;
    compile_init(&k, wt1, "a.cpp");
    ProcResult r;

    // First run: miss.
    if (!run_ok(&c, &k, &r)) return;
    proc_result_free(&r);
    CHECK(event_is(&c, "miss"));
    u32 obj_len = 0;
    char* obj1 = read_all(k.obj_abs, &obj_len);
    CHECK(obj1 && obj_len > 0);
    u32 dlen = 0;
    char* dep1 = read_all(k.dep_abs, &dlen);
    char h1[BUF];
    snprintf(h1, BUF, "%s" SB_SEP "src" SB_SEP "inc" SB_SEP "h.h", wt1);
    CHECKF(has_path(dep1, h1), "miss depfile: %s", dep1 ? dep1 : "(none)");
    free(dep1);

    // Second run: hit, same object, depfile rewritten.
    file_delete(k.obj_abs);
    file_delete(k.dep_abs);
    if (!run_ok(&c, &k, &r)) return;
    proc_result_free(&r);
    CHECK(event_is(&c, "hit"));
    CHECK(same_file(k.obj_abs, obj1, obj_len));
    dep1 = read_all(k.dep_abs, &dlen);
    CHECKF(has_path(dep1, h1), "hit depfile: %s", dep1 ? dep1 : "(none)");
    free(dep1);

    // A copy of the tree (".git" a file): hit, identical object, depfile naming wt2.
    if (!make_tree(&c, "wt2", true, "#define H_VALUE 1\n", wt2)) return;
    Compile k2;
    compile_init(&k2, wt2, "a.cpp");
    if (!run_ok(&c, &k2, &r)) return;
    proc_result_free(&r);
    CHECK(event_is(&c, "hit"));
    CHECK(same_file(k2.obj_abs, obj1, obj_len));
    char* dep2 = read_all(k2.dep_abs, &dlen);
    char h2[BUF], a2[BUF];
    snprintf(h2, BUF, "%s" SB_SEP "src" SB_SEP "inc" SB_SEP "h.h", wt2);
    snprintf(a2, BUF, "%s" SB_SEP "src" SB_SEP "a.cpp", wt2);
    Vec<char> h2e = {};
    sb::depfile_escape(&h2e, h2);
    CHECKF(dep2 && has_path(dep2, h2e.data) && !has_path(dep2, SB_SEP "wt1" SB_SEP), "wt2 depfile: %s", dep2 ? dep2 : "(none)");
    vec_free(&h2e);
    free(dep2);

#ifdef _WIN32
    // Link the hit object: /PDBSOURCEPATH resolves the root-relative source names under wt2.
    {
        char out[BUF], pdb[BUF], psp[BUF];
        snprintf(out, BUF, "/OUT:%s" SB_SEP "a.dll", k2.cwd);
        snprintf(pdb, BUF, "/PDB:%s" SB_SEP "a.pdb", k2.cwd);
        snprintf(psp, BUF, "/PDBSOURCEPATH:%s", wt2);
        const char* largs[] = {"/nologo", "/DLL", "/NOENTRY", "/NODEFAULTLIB", "/DEBUG", psp, out, pdb, k2.obj_abs};
        ProcOpts o = {};
        o.exe = "lld-link";
        o.args = largs;
        o.arg_count = ARRAY_COUNT(largs);
        o.cwd = k2.cwd;
        o.flags = PROC_STDERR_MERGED;
        o.timeout_ms = 60000;
        ProcResult lr = {};
        bool linked = proc_run(&o, &lr);
        CHECKF(linked, "lld-link: %s %s", lr.error, lr.out.data ? lr.out.data : "");
        proc_result_free(&lr);
        if (linked) {
            char pdb_path[BUF];
            snprintf(pdb_path, BUF, "%s" SB_SEP "a.pdb", k2.cwd);
            const char* pargs[] = {"dump", "-files", pdb_path};
            ProcOpts po = {};
            po.exe = "llvm-pdbutil";
            po.args = pargs;
            po.arg_count = ARRAY_COUNT(pargs);
            po.flags = PROC_STDERR_MERGED;
            po.timeout_ms = 60000;
            ProcResult pr = {};
            CHECKF(proc_run(&po, &pr), "llvm-pdbutil: %s", pr.error);
            CHECKF(has_path(pr.out.data, a2) && !has_path(pr.out.data, SB_SEP "wt1" SB_SEP), "pdb files:\n%s",
                   pr.out.data ? pr.out.data : "");
            proc_result_free(&pr);
        }
    }
#else
    // Nothing of wt1 in the object, its debug info included.
    CHECK(!memmem(obj1, obj_len, "/wt1", 4));
#endif

    // Header edit in wt1: miss, then hit again.
    char hp[BUF];
    snprintf(hp, BUF, "%s" SB_SEP "src" SB_SEP "inc" SB_SEP "h.h", wt1);
    CHECK(put(hp, "#define H_VALUE 2\n"));
    if (!run_ok(&c, &k, &r)) return;
    proc_result_free(&r);
    CHECK(event_is(&c, "miss"));
    CHECK(!same_file(k.obj_abs, obj1, obj_len));
    if (!run_ok(&c, &k, &r)) return;
    proc_result_free(&r);
    CHECK(event_is(&c, "hit"));
    // wt2 still has the old header: still its own (old) result.
    if (!run_ok(&c, &k2, &r)) return;
    proc_result_free(&r);
    CHECK(event_is(&c, "hit"));
    CHECK(same_file(k2.obj_abs, obj1, obj_len));

    // An explicit --root behaves the same.
    Compile k3;
    char root_opt[BUF];
    snprintf(root_opt, BUF, "--root=%s", wt2);
    compile_init(&k3, wt2, "a.cpp", root_opt);
    if (!run_ok(&c, &k3, &r)) return;
    proc_result_free(&r);
    CHECK(event_is(&c, "hit"));

    // stats sees the hits.
    const char* sargs[] = {"stats"};
    if (sb_run(&c, wt1, sargs, 1, &r)) {
        CHECKF(r.exit_code == 0 && r.out.data && strstr(r.out.data, "hits"), "stats: %s", r.out.data);
        proc_result_free(&r);
    }
    free(obj1);
}

TEST(test_cc_e2e_errors_not_cached, "cc e2e: compile errors are printed, not cached") {
    Ctx c;
    CHECK(ctx_init(&c, "cc-err"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", false, "#define H_VALUE 1\n", wt)) return;
    Compile k;
    compile_init(&k, wt, "bad.cpp");
    for (int round = 0; round < 2; round++) {
        ProcResult r;
        if (!sb_run(&c, k.cwd, k.args, k.n, &r)) return;
        CHECKF(r.exit_code != 0, "round %d: exit 0", round);
        CHECKF(r.out.data && strstr(r.out.data, "error") && strstr(r.out.data, "bad.cpp"), "round %d: %s", round,
               r.out.data ? r.out.data : "");
        proc_result_free(&r);
        char ev[32], detail[512];
        last_event(&c, ev, sizeof(ev), detail, sizeof(detail));
        CHECKF(strcmp(ev, "miss") == 0 && strstr(detail, "failed"), "round %d: %s %s", round, ev, detail);
    }
}

TEST(test_cc_e2e_warning_replayed, "cc e2e: warnings are replayed on a hit, with this worktree's paths") {
    Ctx c;
    CHECK(ctx_init(&c, "cc-warn"));
    char wt1[BUF], wt2[BUF];
    if (!make_tree(&c, "wt1", false, "#define H_VALUE 1\n", wt1)) return;
    if (!make_tree(&c, "wt2", true, "#define H_VALUE 1\n", wt2)) return;
    Compile k1, k2;
    compile_init(&k1, wt1, "warn.cpp");
    compile_init(&k2, wt2, "warn.cpp");
    ProcResult r;
    if (!run_ok(&c, &k1, &r)) return;
    CHECKF(r.out.data && strstr(r.out.data, "simpbuild-test-warning") && has_path(r.out.data, k1.src), "miss: %s",
           r.out.data ? r.out.data : "");
    proc_result_free(&r);
    CHECK(event_is(&c, "miss"));
    if (!run_ok(&c, &k1, &r)) return;
    CHECKF(r.out.data && strstr(r.out.data, "simpbuild-test-warning") && has_path(r.out.data, k1.src), "hit: %s",
           r.out.data ? r.out.data : "");
    proc_result_free(&r);
    CHECK(event_is(&c, "hit"));
    if (!run_ok(&c, &k2, &r)) return;
    CHECKF(r.out.data && strstr(r.out.data, "simpbuild-test-warning") && has_path(r.out.data, k2.src) &&
               !has_path(r.out.data, SB_SEP "wt1" SB_SEP),
           "wt2 hit: %s", r.out.data ? r.out.data : "");
    proc_result_free(&r);
    CHECK(event_is(&c, "hit"));
}

TEST(test_cc_e2e_passthrough_nostore_disable, "cc e2e: /E passthrough, __DATE__ not stored, SIMPBUILD_DISABLE") {
    Ctx c;
    CHECK(ctx_init(&c, "cc-misc"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", false, "#define H_VALUE 1\n", wt)) return;
    ProcResult r;

    // /E: preprocessed output on stdout, logged as a passthrough.
    Compile k;
    compile_init(&k, wt, "a.cpp");
    const char* eargs[] = {"cc", CC_START, k.inc, PREPROCESS, k.src};
    if (sb_run(&c, k.cwd, eargs, ARRAY_COUNT(eargs), &r)) {
        CHECKF(r.exit_code == 0 && r.out.data && strstr(r.out.data, "int f()") && !strstr(r.out.data, "H_VALUE"),
               "exit %u: %s", r.exit_code, r.out.data ? r.out.data : "");
        proc_result_free(&r);
        CHECK(event_is(&c, "passthrough"));
    }

    // __DATE__: compiled every time, never stored.
    Compile kd;
    compile_init(&kd, wt, "date.cpp");
    for (int round = 0; round < 2; round++) {
        if (!run_ok(&c, &kd, &r)) return;
        proc_result_free(&r);
        CHECK(event_is(&c, "nostore"));
    }

    // SIMPBUILD_DISABLE=1: compiles, logs nothing.
    char ev[32];
    u32 before = last_event(&c, ev, sizeof(ev));
    file_delete(k.obj_abs);
    if (!run_ok(&c, &k, &r, "SIMPBUILD_DISABLE=1")) return;
    proc_result_free(&r);
    CHECK(path_is_file(k.obj_abs));
    CHECK(last_event(&c, ev, sizeof(ev)) == before);

    // Missing compiler: usage error.
    const char* none[] = {"cc"};
    if (sb_run(&c, k.cwd, none, 1, &r)) {
        CHECK(r.exit_code == 2);
        proc_result_free(&r);
    }
}

TEST(test_cc_e2e_security_regressions, "cc e2e: SIMPBUILD_REMAP=0 __DATE__, CL/_CL_/CCC_OVERRIDE_OPTIONS, --") {
    Ctx c;
    CHECK(ctx_init(&c, "cc-sec"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", false, "#define H_VALUE 1\n", wt)) return;
    ProcResult r;

    // 1. SIMPBUILD_REMAP=0 still catches __DATE__ in the primary source (never cached!).
    Compile kd;
    compile_init(&kd, wt, "date.cpp");
    for (int round = 0; round < 2; round++) {
        if (!run_ok(&c, &kd, &r, "SIMPBUILD_REMAP=0")) return;
        proc_result_free(&r);
        CHECK(event_is(&c, "nostore"));
    }

    // 2. CL, _CL_, and CCC_OVERRIDE_OPTIONS non-empty force passthrough (never cached!).
    // Omit `--` before k.src so clang-cl parses `_CL_=/nologo` (appended after argv) as an option, not a filename.
    Compile k;
    compile_init(&k, wt, "a.cpp");
    const char* env_args[] = {"cc", CC_START, k.inc, DEBUG_INFO, MD, k.mt, k.mf, k.fo,
                              "-c", k.src};
    for (const char* ev : ENV_CASES) {
        if (!sb_run(&c, k.cwd, env_args, ARRAY_COUNT(env_args), &r, ev)) return;
        CHECKF(r.exit_code == 0, "env %s exit %u: %s", ev, r.exit_code, r.out.data ? r.out.data : "");
        proc_result_free(&r);
        CHECK(event_is(&c, "passthrough"));
    }

    // 3. "--" end-of-options separator works in simpbuild cc.
    const char* dd_args[] = {"cc", "--", CC_START, k.inc, DEBUG_INFO, MD, k.mt, k.mf, k.fo,
                             "-c", "--", k.src};
    if (sb_run(&c, k.cwd, dd_args, ARRAY_COUNT(dd_args), &r)) {
        CHECKF(r.exit_code == 0, "exit %u: %s", r.exit_code, r.out.data ? r.out.data : "");
        proc_result_free(&r);
        CHECK(event_is(&c, "miss"));
    }
    if (sb_run(&c, k.cwd, dd_args, ARRAY_COUNT(dd_args), &r)) {
        CHECKF(r.exit_code == 0, "exit %u: %s", r.exit_code, r.out.data ? r.out.data : "");
        proc_result_free(&r);
        CHECK(event_is(&c, "hit"));
    }
}

TEST(test_run_raw_tail, "run e2e: the command runs verbatim under a slot") {
    Ctx c;
    CHECK(ctx_init(&c, "run"));
    char line[BUF];
#ifdef _WIN32
    // cmd.exe re-parses its own line: re-quoting the arguments would turn this into `"echo a" b`.
    snprintf(line, BUF, "\"%s\" run -- cmd.exe /C \"echo \"a  b\"&& exit 3\"", SB_EXE);
#else
    snprintf(line, BUF, "\"%s\" run -- /bin/sh -c \"echo '\\\"a  b\\\"'; exit 3\"", SB_EXE);
#endif
    ProcResult r;
    if (!sb_run(&c, c.base, nullptr, 0, &r, nullptr, line)) return;
    CHECKF(r.exit_code == 3, "exit %u", r.exit_code);
    CHECKF(r.out.data && strstr(r.out.data, "\"a  b\""), "output: %s", r.out.data ? r.out.data : "");
    proc_result_free(&r);
    CHECK(event_is(&c, "run"));

    const char* version[] = {"version"};
    if (sb_run(&c, c.base, version, 1, &r)) {
        CHECKF(r.exit_code == 0 && r.out.data && strstr(r.out.data, "simpbuild 0.3.1"), "%s", r.out.data);
        proc_result_free(&r);
    }
}

}   // namespace
