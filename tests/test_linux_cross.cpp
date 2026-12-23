// Linux ELF compilation (from Windows: cross-compilation): GNU clang arg parsing, toolchain fingerprinting, manifest target /
// sysroot / `when` conditionals / ELF lowering, and real end-to-end ELF compilation + cross-worktree caching.
#include "build/exec.h"
#include "build/manifest.h"
#include "cache/store.h"
#include "cc/args.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/proc.h"
#include "zc/str.h"
#include "zc/test.h"
#include "test_util.h"
#include <stdio.h>

using namespace sb;
namespace sb { extern u32 g_tc_runs; }

namespace {

constexpr u32 CAP = sb::PATH_CAP;
const char* const FAKE_CLANG = "C:\\llvm\\bin\\clang" SB_EXE_EXT;       // np() of it

// build\sb-[<target>-]<config>: the host's own target has no name in it.
#if !defined(_WIN32) && defined(__x86_64__)
#define SB_X64 "sb-"
#else
#define SB_X64 "sb-linux-x64-"
#endif
#ifdef _WIN32
#define AR "llvm-ar.exe"
#define AR_QUOTING "--rsp-quoting=windows "     // of response files; Linux: what ar does by itself
#define EXE ".exe"
#else
#define AR "ar"                                 // llvm-ar isn't where FAKE_CLANG is: the one on PATH
#define AR_QUOTING ""
#define EXE ""
#endif

void put_file(const char* dir, const char* rel, const char* text) {
    char p[CAP];
    snprintf(p, sizeof(p), "%s" SB_SEP "%s", dir, rel);
    path_normalize(p);
    CHECKF(file_write_atomic_ex(p, text, (u32)strlen(text), ATOMIC_CREATE_DIRS, nullptr, 0), "write %s", p);
}

void mk_temp_long(const char* tag, char* out, u32 cap) {
    test_dir(tag, out, cap);
    path_normalize(out);
}

bool parse_line(CcArgs* a, const char* line, const char* cwd = "K:\\proj") {
    char buf[4096];
    str_copy(buf, sizeof(buf), np(line));
    const char* argv[128];
    int argc = 0;
    for (char* p = buf; *p;) {
        while (*p == ' ') p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
    }
#ifndef _WIN32
    // Compilers have no ".exe" here.
    const size_t n = argc ? strlen(argv[0]) : 0;
    if (n > 4 && !strcmp(argv[0] + n - 4, ".exe")) buf[argv[0] + n - 4 - buf] = 0;
#endif
    char err[256] = "";
    return cc_parse(a, argc, argv, np(cwd), err, sizeof(err));
}

Digest key_of(const char* line, const char* root) {
    CcArgs a;
    parse_line(&a, line);
    Hasher h;
    hasher_begin(&h);
    cc_hash_args(&a, np(root), &h);
    cc_free(&a);
    return hasher_end(&h);
}

const Edge* find_edge(const Graph* g, const char* desc) {
    for (u32 i = 0; i < g->edges.count; i++)
        if (g->edges.data[i].desc && strcmp(g->edges.data[i].desc, desc) == 0) return &g->edges.data[i];
    return nullptr;
}

bool edge_has(const Edge* e, const char* needle) { return e && e->cmdline && strstr(e->cmdline, np(needle)) != nullptr; }

bool has_elf_magic(const char* path) {
    Vec<char> b = {};
    const bool ok = file_read(path, &b) && b.count >= 64 && (u8)b.data[0] == 0x7F && b.data[1] == 'E' &&
                    b.data[2] == 'L' && b.data[3] == 'F' && (u8)b.data[4] == 2 && (u8)b.data[5] == 1;
    vec_free(&b);
    return ok;
}

bool files_identical(const char* a, const char* b) {
    Vec<char> va = {}, vb = {};
    const bool ok = file_read(a, &va) && file_read(b, &vb) && va.count > 0 && va.count == vb.count &&
                    memcmp(va.data, vb.data, va.count) == 0;
    vec_free(&va);
    vec_free(&vb);
    return ok;
}

}   // namespace

// ---- GNU clang argument parsing ------------------------------------------------------------------------------------

TEST(test_linux_cc_args_basic, "cc args: GNU clang / clang++ detection, options, run cmdline") {
    CcArgs a;
    CHECK(parse_line(&a,
                     "C:\\llvm\\bin\\clang++.exe --target=x86_64-linux-gnu --sysroot=C:\\sr "
                     "-stdlib=libc++ -O2 -g -Isrc -isystem C:\\sr\\usr\\include "
                     "-MD -MT obj\\a.o -MF obj\\a.o.d -o obj\\a.o -c -- src\\a.cpp"));
    CHECK(a.flavor == CC_GNU);
    CHECK(a.cacheable);
    CHECK(a.lang == LANG_CXX);
    CHECK(strcmp(a.target, "x86_64-linux-gnu") == 0);
    CHECK(strcmp(a.sysroot, np("C:\\sr")) == 0);
    CHECK(strcmp(a.stdlib, "libc++") == 0);
    CHECK(strcmp(a.obj, np("obj\\a.o")) == 0);
    CHECK(strcmp(a.depfile, np("obj\\a.o.d")) == 0);
    CHECK(strcmp(a.dep_target, np("obj\\a.o")) == 0);
    CHECK(!a.dep_quote);

    Vec<char> cmd = {};
    RunSpec rs = {np("obj\\a.o"), np("obj\\a.o.d"), np("obj\\a.o"), np("K:\\wt1"), false};
    cc_run_cmdline(&a, &rs, &cmd);
    CHECK(cmd.data != nullptr);
    CHECK(strstr(cmd.data, np("-o obj\\a.o")) != nullptr);
    CHECK(strstr(cmd.data, np("-MD -MF obj\\a.o.d -MT obj\\a.o")) != nullptr);
    CHECK(strstr(cmd.data, np("-ffile-prefix-map=K:\\wt1\\=")) != nullptr);
#ifdef _WIN32
    CHECK(strstr(cmd.data, "-ffile-prefix-map=K:/wt1/=") != nullptr);
#endif
    CHECK(strstr(cmd.data, "-fdebug-compilation-dir=.") != nullptr);
    CHECK(strstr(cmd.data, "-gno-record-gcc-switches") != nullptr);
    CHECK(strstr(cmd.data, "/Fo") == nullptr);
    CHECK(strstr(cmd.data, "/Brepro") == nullptr);
    CHECK(strstr(cmd.data, "-clang:") == nullptr);
    vec_free(&cmd);
    cc_free(&a);

    // Default object name without -o is <stem>.o; -o without extension stays verbatim.
    CHECK(parse_line(&a, "clang -c foo.c"));
    CHECK(a.flavor == CC_GNU && a.cacheable && a.lang == LANG_C);
    CHECK(strcmp(a.obj, "foo.o") == 0);
    cc_free(&a);

    CHECK(parse_line(&a, "x86_64-linux-gnu-clang++ -c -o outbin foo.cpp"));
    CHECK(a.flavor == CC_GNU && a.cacheable && a.lang == LANG_CXX);
    CHECK(strcmp(a.obj, "outbin") == 0);
    cc_free(&a);

    // clang-cl remains CC_CL.
    CHECK(parse_line(&a, "C:\\llvm\\bin\\clang-cl.exe /c foo.cpp"));
    CHECK(a.flavor == CC_CL && a.cacheable);
    CHECK(strcmp(a.obj, "foo.obj") == 0);
    cc_free(&a);
}

TEST(test_linux_cc_args_passthrough_and_pch, "cc args: GNU passthrough flags, PCH, root normalization") {
    static const char* const NC[] = {
        "clang++ -E foo.cpp",
        "clang++ -S -c foo.cpp",
        "clang++ -fsyntax-only -c foo.cpp",
        "clang++ -c -MD foo.cpp",
        "clang++ -c -M foo.cpp",
        "clang++ -c -MM foo.cpp",
        "clang++ -c -save-temps foo.cpp",
        "clang++ -c -ftime-trace foo.cpp",
        "clang++ -c -ffile-prefix-map=a=b foo.cpp",
        "clang++ -c -grecord-gcc-switches foo.cpp",
        "clang++ -c -Xpreprocessor -Dfoo foo.cpp",
        "clang++ -x c++-header pch.h",
    };
    for (const char* line : NC) {
        CcArgs a;
        CHECK(parse_line(&a, line));
        CHECKF(!a.cacheable && a.pch == PCH_NONE, "expected passthrough: %s", line);
        cc_free(&a);
    }

    // GNU PCH create (-x c++-header -o <pch>) and use (-include-pch <pch>).
    CcArgs a;
    CHECK(parse_line(&a, "clang++ --target=x86_64-linux-gnu -x c++-header -MD -MT t.pch -MF t.pch.d -o t.pch pch.h"));
    CHECK(a.flavor == CC_GNU);
    CHECK(!a.cacheable);
    CHECK(a.pch == PCH_CREATE);
    CHECK(a.src_index >= 0);
    CHECK(strcmp(a.pch_path, "t.pch") == 0);
    cc_free(&a);

    CHECK(parse_line(&a, "clang++ --target=x86_64-linux-gnu -include-pch t.pch -c -o a.o a.cpp"));
    CHECK(a.flavor == CC_GNU);
    CHECK(a.cacheable);
    CHECK(a.pch == PCH_USE);
    CHECK(strcmp(a.pch_path, "t.pch") == 0);
    cc_free(&a);

    // Path options normalize <root>; -D does not.
    const Digest k1 = key_of("clang++ -IK:\\wt1\\inc -isystem K:\\wt1\\sys -include-pch K:\\wt1\\b\\t.pch -c a.cpp",
                             "K:\\wt1");
    const Digest k2 = key_of("clang++ -IK:\\wt2\\inc -isystem K:\\wt2\\sys -include-pch K:\\wt2\\b\\t.pch -c a.cpp",
                             "K:\\wt2");
    CHECK(digest_eq(k1, k2));

    const Digest d1 = key_of("clang++ -DPATH=\"K:\\wt1\\x\" -c a.cpp", "K:\\wt1");
    const Digest d2 = key_of("clang++ -DPATH=\"K:\\wt2\\x\" -c a.cpp", "K:\\wt2");
    CHECK(!digest_eq(d1, d2));
}

// ---- toolchain fingerprinting --------------------------------------------------------------------------------------

TEST(test_linux_toolchain_fingerprint, "os: GNU cross-target toolchain fingerprint and cache") {
    char clangxx[CAP];
    if (!find_program("clang++", clangxx, sizeof(clangxx))) return;
    char dir[CAP];
    mk_temp_long("tc-linux", dir, sizeof(dir));
    char err[512] = "";

    ToolchainSpec sx64 = {true, LANG_CXX, "x86_64-linux-gnu", "", "", ""};
    ToolchainSpec sarm = {true, LANG_CXX, "aarch64-linux-gnu", "", "", ""};
    ToolchainSpec ssr = {true, LANG_CXX, "x86_64-linux-gnu", np("C:\\fake-linux-sysroot"), "", ""};

    Digest dx64 = {}, dx64_2 = {}, darm = {}, dsr = {}, dcl = {};
    const u32 before = g_tc_runs;
    CHECKF(toolchain_fingerprint_ex(dir, clangxx, &sx64, &dx64, err, sizeof(err)), "%s", err);
    CHECK(!digest_is_zero(dx64));
    CHECK(g_tc_runs == before + 1);

    // Second call hits the disk cache without running -### again.
    CHECKF(toolchain_fingerprint_ex(dir, clangxx, &sx64, &dx64_2, err, sizeof(err)), "%s", err);
    CHECK(digest_eq(dx64, dx64_2));
    CHECK(g_tc_runs == before + 1);

    // Different target, sysroot, and clang-cl all produce distinct fingerprints.
    CHECKF(toolchain_fingerprint_ex(dir, clangxx, &sarm, &darm, err, sizeof(err)), "%s", err);
    CHECKF(toolchain_fingerprint_ex(dir, clangxx, &ssr, &dsr, err, sizeof(err)), "%s", err);
    char clangcl[CAP];
    if (find_program("clang-cl", clangcl, sizeof(clangcl)))
        CHECKF(toolchain_fingerprint(dir, clangcl, &dcl, err, sizeof(err)), "%s", err);
    CHECK(!digest_eq(dx64, darm));
    CHECK(!digest_eq(dx64, dsr));
    CHECK(!digest_eq(dx64, dcl));
}

// ---- manifest target, sysroot, `when`, and ELF lowering ------------------------------------------------------------

TEST(test_linux_manifest_lowering, "manifest: Linux target, sysroot, when conditionals, ELF lowering") {
    char d[CAP];
    mk_temp_long("mf-linux", d, sizeof(d));
    put_file(d, "common.c", "int c_fn(void) { return 1; }\n");
    put_file(d, "win.cpp", "int plat(void) { return 2; }\n");
    put_file(d, "lin.cpp", "int plat(void) { return 3; }\n");
    put_file(d, "sh.cpp", "int sh_fn(void) { return 4; }\n");
    put_file(d, "capp.c", "int main(void) { return 0; }\n");
    put_file(d, "app.rc", "");
    put_file(d, "simpbuild.sb",
             "project crossdemo\n"
             "cstd 17\n"
             "cxxstd 20\n"
             "when windows flags plat_flags\n"
             "    cflags /W4\n"
             "    defines PLAT_WIN=1\n"
             "when linux flags plat_flags\n"
             "    cflags -Wall -Wextra\n"
             "    defines PLAT_LINUX=1 OS_NAME=$(os) ARCH_NAME=$(arch) TRIPLE=$(target) SR=$(sysroot)\n"
             "    syslibs pthread dl\n"
             "lib core\n"
             "    src common.c\n"
             "    when windows src win.cpp\n"
             "    when linux src lin.cpp\n"
             "    when !windows defines NOT_WIN=1\n"
             "    public use plat_flags\n"
             "lib fatcore fat\n"
             "    src common.c\n"
             "dll plugin\n"
             "    src sh.cpp\n"
             "exe capp\n"
             "    src capp.c\n"
             "exe app\n"
             "    when windows src app.rc\n"
             "    src lin.cpp\n"
             "    use core plugin\n");

    char mf[CAP];
    snprintf(mf, sizeof(mf), "%s" SB_SEP "simpbuild.sb", d);

    // Load for linux-x64 with explicit sysroot and default build dir.
    Graph g;
    graph_init(&g);
    ManifestOpts mo = {mf, d, nullptr, "release", np(FAKE_CLANG), "linux-x64", np("C:\\sysroots\\linux-x64")};
    char err[1024] = "";
    CHECKF(manifest_load(&mo, &g, err, sizeof(err)), "load failed: %s", err);

    // Default build dir separates target and config.
    CHECKF(strstr(g.build_dir, np("\\build\\" SB_X64 "release")) != nullptr, "%s", g.build_dir);

    // C compile edge uses clang.exe, --target, --sysroot, -O2 -DNDEBUG, -std=c17, .o output.
    const Edge* ec = find_edge(&g, "CC common.c");
    CHECK(ec != nullptr);
    CHECK(edge_has(ec, "clang" EXE " "));
    CHECK(!edge_has(ec, "clang++" EXE " "));
    CHECK(edge_has(ec, "--target=x86_64-linux-gnu"));
    CHECK(edge_has(ec, "--sysroot=C:\\sysroots\\linux-x64"));
    CHECK(edge_has(ec, "-x c "));
    CHECK(edge_has(ec, "-std=c17"));
    CHECK(edge_has(ec, "-O2 -DNDEBUG"));
    CHECK(edge_has(ec, "-DPLAT_LINUX=1"));
    CHECK(edge_has(ec, "-DOS_NAME=linux"));
    CHECK(edge_has(ec, "-DARCH_NAME=x64"));
    CHECK(edge_has(ec, "-DTRIPLE=x86_64-linux-gnu"));
    CHECK(edge_has(ec, "-DSR=C:/sysroots/linux-x64"));
    CHECK(edge_has(ec, "-DNOT_WIN=1"));
    CHECK(!edge_has(ec, "PLAT_WIN"));
    CHECK(edge_has(ec, "-o obj\\core\\common.c.o -c"));

    // Windows-only source and .rc were excluded by `when windows`.
    CHECK(find_edge(&g, "CC win.cpp") == nullptr);
    CHECK(find_edge(&g, "RC app.rc") == nullptr);

    // Static libs: thin (default) vs fat, lib<name>.a, llvm-ar.
    const Edge* elib = find_edge(&g, "LIB libcore.a");
    CHECK(elib != nullptr);
    CHECK(edge_has(elib, AR " "));
    CHECK(edge_has(elib, "rcsD --thin " AR_QUOTING "libcore.a"));

    const Edge* efat = find_edge(&g, "LIB libfatcore.a");
    CHECK(efat != nullptr);
    CHECK(edge_has(efat, "rcsD " AR_QUOTING "libfatcore.a"));
    CHECK(!edge_has(efat, "--thin"));

    // Shared library: -fPIC on compile, -shared on link, libplugin.so.
    const Edge* eshc = find_edge(&g, "CC sh.cpp");
    CHECK(edge_has(eshc, "-fPIC"));
    const Edge* eshl = find_edge(&g, "LINK libplugin.so");
    CHECK(eshl != nullptr);
    CHECK(edge_has(eshl, "clang++" EXE " "));
#ifdef _WIN32
    const bool lld = true;
#else
    char lld_path[CAP];
    const bool lld = find_program("ld.lld", lld_path, sizeof(lld_path));        // else the compiler's default linker
#endif
    CHECK(edge_has(eshl, "-fuse-ld=lld") == lld);
    CHECK(edge_has(eshl, "-shared -Wl,-soname,libplugin.so -o libplugin.so"));

    // Pure-C exe links with clang.exe (not clang++.exe), no .exe suffix, no kernel32.lib.
    const Edge* ecapp = find_edge(&g, "LINK capp");
    CHECK(ecapp != nullptr);
    CHECK(edge_has(ecapp, "clang" EXE " "));
    CHECK(!edge_has(ecapp, "clang++" EXE " "));
    CHECK(!edge_has(ecapp, "kernel32"));

    // C++ exe links with clang++.exe, links ./libcore.a and ./libplugin.so, adds -rpath,$ORIGIN and -lpthread -ldl.
    const Edge* eapp = find_edge(&g, "LINK app");
    CHECK(eapp != nullptr);
    CHECK(edge_has(eapp, "clang++" EXE " "));
    CHECK(edge_has(eapp, "-Wl,-rpath,$ORIGIN"));
    CHECK(edge_has(eapp, "./libcore.a"));
    CHECK(edge_has(eapp, "./libplugin.so"));
    CHECK(edge_has(eapp, "-lpthread"));
    CHECK(edge_has(eapp, "-ldl"));
    CHECK(!edge_has(eapp, "kernel32"));
    graph_free(&g);

    // Loading the same manifest for native Windows builds win.cpp and app.rc, and rejects nothing.
    graph_init(&g);
    ManifestOpts mow = {mf, d, nullptr, "debug", np("C:\\llvm\\bin\\clang-cl" SB_EXE_EXT), "windows-x64", nullptr};
    CHECKF(manifest_load(&mow, &g, err, sizeof(err)), "win load failed: %s", err);
#ifdef _WIN32
    CHECKF(strstr(g.build_dir, "\\build\\sb-debug") != nullptr, "%s", g.build_dir);
#else
    CHECKF(strstr(g.build_dir, "/build/sb-windows-x64-debug") != nullptr, "%s", g.build_dir);
#endif
    CHECK(find_edge(&g, "CC win.cpp") != nullptr);
    CHECK(find_edge(&g, "RC app.rc") != nullptr);
    CHECK(find_edge(&g, "LIB core.lib") != nullptr);
    CHECK(find_edge(&g, "LINK app.exe") != nullptr);
    graph_free(&g);

    // Unsupported target is rejected clearly.
    graph_init(&g);
    ManifestOpts mobad = {mf, d, nullptr, "debug", np(FAKE_CLANG), "plan9-vax", nullptr};
    CHECK(!manifest_load(&mobad, &g, err, sizeof(err)));
    CHECK(strstr(err, "unsupported target") != nullptr);
    graph_free(&g);
}

TEST(test_linux_manifest_rc_rejected, "manifest: unguarded .rc fails on Linux target") {
    char d[CAP];
    mk_temp_long("mf-lin-rc", d, sizeof(d));
    put_file(d, "a.cpp", "");
    put_file(d, "r.rc", "");
    put_file(d, "simpbuild.sb", "exe app\n    src a.cpp r.rc\n");
    char mf[CAP], err[1024] = "";
    snprintf(mf, sizeof(mf), "%s" SB_SEP "simpbuild.sb", d);
    Graph g;
    graph_init(&g);
    ManifestOpts mo = {mf, d, nullptr, "debug", np(FAKE_CLANG), "linux-x64", nullptr};
    CHECK(!manifest_load(&mo, &g, err, sizeof(err)));
    CHECK(strstr(err, "not supported on Linux") != nullptr);
    graph_free(&g);
}

TEST(test_android_manifest_lowering, "manifest: Android targets, `when`, API level, -fPIC") {
    char d[CAP], mf[CAP], err[1024];
    mk_temp_long("mf-android", d, sizeof(d));
    put_file(d, "a.cpp", "int a() { return 1; }\n");
    put_file(d, "simpbuild.sb",
             "lib core\n"
             "    src a.cpp\n"
             "    defines OS_NAME=$(os) ARCH_NAME=$(arch)\n"
             "    when android defines ON_ANDROID\n"
             "    when linux defines ON_LINUX\n"
             "    when windows defines ON_WINDOWS\n"
             "    when gnu defines ON_GNU\n"
             "    when android-arm64 defines ANY_ARM64\n"
             "    when android-x64 defines ANY_X64\n"
             "    when aarch64-linux-android33 defines ONLY_33\n"
             "    when linux-arm64 defines LINUX_ARM64\n"
             "dll app\n"
             "    src a.cpp\n"
             "    use core\n");
    snprintf(mf, sizeof(mf), "%s" SB_SEP "simpbuild.sb", d);
    const struct { const char *target, *triple, *arch; bool arm64, only33; } T[] = {
        {"android-arm64", "aarch64-linux-android28", "arm64", true, false},
        {"aarch64-linux-android", "aarch64-linux-android28", "arm64", true, false},
        {"aarch64-linux-android33", "aarch64-linux-android33", "arm64", true, true},
        {"android-x64", "x86_64-linux-android28", "x64", false, false},
    };
    for (const auto& t : T) {
        Graph g;
        graph_init(&g);
        ManifestOpts mo = {mf, d, nullptr, "debug", np(FAKE_CLANG), t.target, nullptr};
        err[0] = 0;
        CHECKF(manifest_load(&mo, &g, err, sizeof(err)), "%s: %s", t.target, err);
        char want[CAP], flag[96];
        snprintf(want, sizeof(want), SB_SEP "build" SB_SEP "sb-%s-debug", t.target);
        CHECKF(strstr(g.build_dir, want) != nullptr, "%s", g.build_dir);
        const Edge* e = find_edge(&g, "LIB libcore.a");
        CHECK(e != nullptr);
        const Edge* c = nullptr;
        for (u32 i = 0; i < g.edges.count; i++)
            if (g.edges.data[i].kind == EDGE_CC && edge_has(&g.edges.data[i], "OS_NAME")) c = &g.edges.data[i];
        CHECK(c != nullptr);
        snprintf(flag, sizeof(flag), "--target=%s ", t.triple);
        CHECKF(edge_has(c, flag), "%s", t.target);
        CHECK(edge_has(c, "-fPIC"));                        // a static library, but it goes into the .so
        CHECK(edge_has(c, "-DOS_NAME=android"));
        snprintf(flag, sizeof(flag), "-DARCH_NAME=%s ", t.arch);
        CHECK(edge_has(c, flag));
        CHECK(edge_has(c, "-DON_ANDROID"));
        CHECK(!edge_has(c, "-DON_LINUX") && !edge_has(c, "-DON_WINDOWS") && !edge_has(c, "-DON_GNU"));
        CHECK(!edge_has(c, "-DLINUX_ARM64"));
        CHECK(edge_has(c, "-DANY_ARM64") == t.arm64);
        CHECK(edge_has(c, "-DANY_X64") == !t.arm64);
        CHECK(edge_has(c, "-DONLY_33") == t.only33);
        const Edge* l = find_edge(&g, "LINK libapp.so");
        CHECK(l != nullptr && edge_has(l, "-shared"));
        CHECK(manifest_target_is_android(t.target));
        graph_free(&g);
    }
    const char* const BAD[] = {"armv7a-linux-androideabi28", "aarch64-linux-androidx", "aarch64-linux-android0", "android"};
    for (const char* bad : BAD) {
        Graph g;
        graph_init(&g);
        ManifestOpts mo = {mf, d, nullptr, "debug", np(FAKE_CLANG), bad, nullptr};
        CHECKF(!manifest_load(&mo, &g, err, sizeof(err)), "%s", bad);
        CHECK(!manifest_target_is_android(bad));
        graph_free(&g);
    }
    CHECK(!manifest_target_is_android(nullptr) && !manifest_target_is_android("linux-x64"));
}

// ---- end-to-end real ELF cross-compilation, PCH, and cross-worktree cache sharing ----------------------------------

TEST(test_linux_e2e_elf_and_cache, "e2e: real Linux ELF build, PCH, byte-identical cross-worktree cache hits") {
    char clang[CAP];
    if (!find_program("clang", clang, sizeof(clang))) return;

    EnvKeep k1("SIMPBUILD_DIR"), k2("SIMPBUILD_SLOT_NAME"), k3("SIMPBUILD_JOBS"), k4("SIMPBUILD_DISABLE"),
        k5("SIMPBUILD_REMAP");

    char root[CAP], cache[CAP], wt1[CAP], wt2[CAP];
    mk_temp_long("e2e-linux", root, sizeof(root));
    snprintf(cache, sizeof(cache), "%s" SB_SEP "cache", root);
    snprintf(wt1, sizeof(wt1), "%s" SB_SEP "wt1", root);
    snprintf(wt2, sizeof(wt2), "%s" SB_SEP "wt2", root);
    dir_create_all(wt1);
    dir_create_all(wt2);

    env_set("SIMPBUILD_DIR", cache);
    char slot[64];
    snprintf(slot, sizeof(slot), "sblin-%u", test_pid());
    env_set("SIMPBUILD_SLOT_NAME", slot);
    env_set("SIMPBUILD_JOBS", "4");
    env_set("SIMPBUILD_DISABLE", nullptr);
    env_set("SIMPBUILD_REMAP", nullptr);

    const char* sb =
        "project elftest\n"
        "lib mathlib\n"
        "    include inc\n"
        "    pch common.h\n"
        "    src src/add.c src/mul.cpp src/use_pch.cpp\n"
        "    cflags -ffreestanding -fno-exceptions -fno-rtti\n"
        "exe elfapp\n"
        "    src src/start.c\n"
        "    cflags -ffreestanding\n"
        "    ldflags -nostdlib -static -Wl,-e,_start\n"
        "    use mathlib\n";
    const char* hdr = "#pragma once\ninline int helper_val(int x) { return x + 7; }\n";
    const char* add_c = "int add_i(int a, int b) { return a + b; }\n";
    const char* mul_cpp = "extern \"C\" int mul_i(int a, int b) { return a * b + helper_val(a); }\n";
    const char* use_cpp = "extern \"C\" int use_i(int x) { return helper_val(x) * 3; }\n";
    const char* start_c =
        "int add_i(int, int);\n"
        "int mul_i(int, int);\n"
        "int use_i(int);\n"
        "void _start(void) {\n"
        "    volatile int r = add_i(1, 2) + mul_i(3, 4) + use_i(5);\n"
        "    (void)r;\n"
        "    for (;;) {}\n"
        "}\n";

    const char* wts[2] = {wt1, wt2};
    for (u32 wi = 0; wi < 2; wi++) {
        const char* wt = wts[wi];
        put_file(wt, ".git", "gitdir: fake\n");
        put_file(wt, "simpbuild.sb", sb);
        put_file(wt, "inc/common.h", hdr);
        put_file(wt, "src/add.c", add_c);
        put_file(wt, "src/mul.cpp", mul_cpp);
        put_file(wt, "src/use_pch.cpp", use_cpp);
        put_file(wt, "src/start.c", start_c);
    }

    // Wait >100 ms so files are not flagged ID_TOO_NEW (DESIGN.md §2).
    sleep_ms(150);

    // Build wt1 via simpbuild.exe CLI (`simpbuild build -t linux-x64`).
    auto run_sb = [&](const char* cwd, const char* extra_args) -> i32 {
        Vec<char> cmd = {};
        cmdline_arg(&cmd, SB_EXE);
        vec_append_str(&cmd, " ");
        vec_append_str(&cmd, extra_args);
        RunResult rr = {};
        char err[512] = "";
        const bool started = run_capture(cmd.data, cwd, &rr, err, sizeof(err));
        vec_free(&cmd);
        CHECKF(started, "spawn failed: %s", err);
        const i32 ec = rr.exit_code;
        if (ec != 0 && rr.output.count) CHECKF(false, "sb failed (%d): %s", ec, rr.output.data);
        run_result_free(&rr);
        return ec;
    };

    CHECK(run_sb(wt1, "build -t linux-x64") == 0);

    // Check ELF magic on compiled .o files, thin archive header on libmathlib.a, and linked ELF64 exe elfapp.
    char o1_c[CAP], o1_cpp[CAP], o1_use[CAP], a1[CAP], exe1[CAP];
    snprintf(o1_c, sizeof(o1_c), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "obj" SB_SEP "mathlib" SB_SEP "src" SB_SEP "add.c.o", wt1);
    snprintf(o1_cpp, sizeof(o1_cpp), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "obj" SB_SEP "mathlib" SB_SEP "src" SB_SEP "mul.cpp.o", wt1);
    snprintf(o1_use, sizeof(o1_use), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "obj" SB_SEP "mathlib" SB_SEP "src" SB_SEP "use_pch.cpp.o", wt1);
    snprintf(a1, sizeof(a1), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "libmathlib.a", wt1);
    snprintf(exe1, sizeof(exe1), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "elfapp", wt1);
    CHECK(has_elf_magic(o1_c));
    CHECK(has_elf_magic(o1_cpp));
    CHECK(has_elf_magic(o1_use));
    CHECK(has_elf_magic(exe1));
    Vec<char> ar = {};
    CHECK(file_read(a1, &ar) && ar.count >= 8 && memcmp(ar.data, "!<thin>\n", 8) == 0);
    vec_free(&ar);
    // Verify ELF e_type == ET_EXEC (2) and e_machine == EM_X86_64 (62).
    Vec<char> exeb = {};
    CHECK(file_read(exe1, &exeb) && exeb.count >= 64 && (u8)exeb.data[16] == 2 && (u8)exeb.data[17] == 0 &&
          (u8)exeb.data[18] == 62 && (u8)exeb.data[19] == 0);
    vec_free(&exeb);

    // Verify cache stats after wt1: 4 misses (add.c, mul.cpp, use_pch.cpp, start.c), 0 hits (PCH create is passthrough).
    Store st;
    char st_err[256] = "";
    CHECKF(store_open(&st, cache, st_err, sizeof(st_err)), "%s", st_err);
    Stats s1 = {};
    CHECK(store_stats(&st, &s1));
    CHECKF(s1.count[EV_MISS] == 4 && s1.count[EV_HIT] == 0, "wt1 stats: hits=%llu misses=%llu",
           (unsigned long long)s1.count[EV_HIT], (unsigned long long)s1.count[EV_MISS]);

    // Build wt2: every C and PCH-using C++ TU must hit the cache populated by wt1, and link elfapp!
    CHECK(run_sb(wt2, "build -t linux-x64") == 0);
    Stats s2 = {};
    CHECK(store_stats(&st, &s2));
    CHECKF(s2.count[EV_HIT] == 4 && s2.count[EV_MISS] == 4, "wt2 stats: hits=%llu misses=%llu",
           (unsigned long long)s2.count[EV_HIT], (unsigned long long)s2.count[EV_MISS]);

    // ELF .o files from wt1 and wt2 must be byte-identical; wt2 elfapp is also valid ELF64.
    char o2_c[CAP], o2_cpp[CAP], o2_use[CAP], exe2[CAP];
    snprintf(o2_c, sizeof(o2_c), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "obj" SB_SEP "mathlib" SB_SEP "src" SB_SEP "add.c.o", wt2);
    snprintf(o2_cpp, sizeof(o2_cpp), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "obj" SB_SEP "mathlib" SB_SEP "src" SB_SEP "mul.cpp.o", wt2);
    snprintf(o2_use, sizeof(o2_use), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "obj" SB_SEP "mathlib" SB_SEP "src" SB_SEP "use_pch.cpp.o", wt2);
    snprintf(exe2, sizeof(exe2), "%s" SB_SEP "build" SB_SEP SB_X64 "debug" SB_SEP "elfapp", wt2);
    CHECK(files_identical(o1_c, o2_c));
    CHECK(files_identical(o1_cpp, o2_cpp));
    CHECK(files_identical(o1_use, o2_use));
    CHECK(has_elf_magic(exe2));

    // Incremental no-op rebuild succeeds without extra compiles.
    CHECK(run_sb(wt2, "build -t linux-x64") == 0);
    Stats s_noop = {};
    CHECK(store_stats(&st, &s_noop));
    CHECK(s_noop.count[EV_HIT] == 4 && s_noop.count[EV_MISS] == 4);

    // Standalone `simpbuild cc clang --target=x86_64-linux-gnu ...` miss then hit.
    char cc_args[CAP * 2];
    snprintf(cc_args, sizeof(cc_args),
             "cc \"%s\" --target=x86_64-linux-gnu -ffreestanding -O2 -g -c -o cc_test.o src/add.c", clang);
    CHECK(run_sb(wt1, cc_args) == 0);
    Stats s3 = {};
    CHECK(store_stats(&st, &s3));
    CHECKF(s3.count[EV_MISS] == 5 && s3.count[EV_HIT] == 4, "cc miss stats: hits=%llu misses=%llu",
           (unsigned long long)s3.count[EV_HIT], (unsigned long long)s3.count[EV_MISS]);
    CHECK(run_sb(wt2, cc_args) == 0);
    Stats s4 = {};
    CHECK(store_stats(&st, &s4));
    CHECKF(s4.count[EV_HIT] == 5 && s4.count[EV_MISS] == 5, "cc hit stats: hits=%llu misses=%llu",
           (unsigned long long)s4.count[EV_HIT], (unsigned long long)s4.count[EV_MISS]);
}

TEST(test_android_e2e, "e2e: a real Android library from the NDK, for both architectures (with ANDROID_NDK_HOME)") {
    char ndk[CAP];
    if (!env_get("ANDROID_NDK_HOME", ndk, sizeof(ndk)) || !ndk[0]) return;
    EnvKeep k1("SIMPBUILD_DIR"), k2("SIMPBUILD_SLOT_NAME"), k3("ANDROID_NDK_HOME"), k4("SIMPBUILD_SYSROOT");
    char d[CAP], cache[CAP], out[CAP], slot[64];
    mk_temp_long("e2e-android", d, sizeof(d));
    snprintf(cache, sizeof(cache), "%s" SB_SEP "cache", d);
    snprintf(slot, sizeof(slot), "sband-%u", test_pid());
    env_set("SIMPBUILD_DIR", cache);
    env_set("SIMPBUILD_SLOT_NAME", slot);
    env_set("SIMPBUILD_SYSROOT", d);                        // a Linux one: must not reach the NDK's clang
    put_file(d, "lib.cpp", "#include <android/log.h>\nint shared = 3;\nint twice() { return shared * 2; }\n"
                           "void say() { __android_log_print(4, \"t\", \"%d\", twice()); }\n");
    put_file(d, "app.cpp", "void say();\nextern \"C\" void entry() { say(); }\n");
    put_file(d, "simpbuild.sb", "lib core\n    src lib.cpp\ndll app\n    src app.cpp\n    use core\n    syslibs log\n"
                                "    ldflags -nostdlib++ -Wl,-z,defs\n");
    auto run = [&](const char* args) -> i32 {
        Vec<char> cmd = {};
        cmdline_arg(&cmd, SB_EXE);
        vec_append_str(&cmd, " ");
        vec_append_str(&cmd, args);
        RunResult rr = {};
        char err[512] = "";
        const bool started = run_capture(cmd.data, d, &rr, err, sizeof(err));
        vec_free(&cmd);
        CHECKF(started, "spawn failed: %s", err);
        const i32 ec = rr.exit_code;
        if (ec && rr.output.count) printf("%s\n", rr.output.data);
        run_result_free(&rr);
        return ec;
    };
    const struct { const char* target; u8 machine; } T[] = {{"android-arm64", 183}, {"android-x64", 62}};
    for (const auto& t : T) {
        char args[128];
        snprintf(args, sizeof(args), "build -t %s", t.target);
        CHECK(run(args) == 0);
        snprintf(out, sizeof(out), "%s" SB_SEP "build" SB_SEP "sb-%s-debug" SB_SEP "libapp.so", d, t.target);
        u8 head[20] = {};
        CHECKF(file_read_head(out, (char*)head, sizeof(head)) >= 19, "%s", out);
        CHECK(!memcmp(head, "\x7f" "ELF", 4) && head[16] == 3 && head[18] == t.machine);       // ET_DYN
    }
    env_set("ANDROID_NDK_HOME", nullptr);
    CHECK(run("build -t android-x64") != 0);
}
