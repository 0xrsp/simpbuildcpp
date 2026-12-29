// Building for macOS (DESIGN.md §14): targets and `when`, what the compile, library and link commands look like, and real
// Mach-O objects shared between two worktrees. All but the last test run on every system.
#include "build/exec.h"
#include "build/manifest.h"
#include "cache/store.h"
#include "os/os.h"
#include "os/sync.h"
#include "zc/fileio.h"
#include "zc/proc.h"
#include "zc/str.h"
#include "zc/test.h"
#include "test_util.h"
#include <stdio.h>
#include <stdlib.h>

using namespace sb;

namespace {

constexpr u32 CAP = sb::PATH_CAP;

void put(const char* dir, const char* rel, const char* text) {
    char p[CAP];
    snprintf(p, sizeof(p), "%s" SB_SEP "%s", dir, rel);
    path_normalize(p);
    CHECKF(file_write_atomic_ex(p, text, (u32)strlen(text), ATOMIC_CREATE_DIRS, nullptr, 0), "write %s", p);
}

const char* cmd_of(const Graph* g, const char* desc) {
    for (u32 i = 0; i < g->edges.count; i++)
        if (!strcmp(g->edges.data[i].desc, desc)) return g->edges.data[i].cmdline;
    CHECKF(false, "no %s", desc);
    return "";
}

bool load(Graph* g, const char* dir, const char* target, const char* sysroot, char* err, u32 cap) {
    char mf[CAP], clang[CAP];
    snprintf(mf, sizeof(mf), "%s" SB_SEP "simpbuild.sb", dir);
    if (!find_program("clang", clang, sizeof(clang))) str_copy(clang, sizeof(clang), np("C:\\llvm\\bin\\clang" SB_EXE_EXT));
    graph_init(g);
    const ManifestOpts o = {mf, dir, nullptr, "debug", clang, target, sysroot};
    return manifest_load(&o, g, err, cap);
}

}   // namespace

TEST(test_macos_targets, "manifest: macOS targets, their triples and `when`") {
    char d[CAP], err[1024] = "";
    test_dir("mac-targets", d, sizeof(d));
    put(d, "a.c", "int a;\n");
    put(d, "simpbuild.sb",
        "exe app\n    src a.c\n    defines OS_$(os) ARCH_$(arch)\n"
        "    when macos defines IS_MAC\n    when !windows defines IS_UNIX\n    when linux defines IS_LINUX\n"
        "    when macos-arm64 defines IS_MAC_ARM\n    when macos-x64 defines IS_MAC_X64\n    when arm64 defines IS_ARM\n");
    struct Case {
        const char* target;
        const char* triple;
        bool arm;
    };
    const Case cases[] = {
        {"macos-arm64", "--target=arm64-apple-macos11.0 ", true}, {"macos-x64", "--target=x86_64-apple-macos11.0 ", false},
        {"arm64-apple-macos14.2", "--target=arm64-apple-macos14.2 ", true},
        {"aarch64-apple-macos", "--target=arm64-apple-macos11.0 ", true},
        {"x86_64-apple-macosx12", "--target=x86_64-apple-macos12 ", false},
    };
    for (const Case& c : cases) {
        Graph g;
        CHECKF(load(&g, d, c.target, d, err, sizeof(err)), "%s: %s", c.target, err);
        const char* cc = cmd_of(&g, "CC a.c");
        CHECKF(strstr(cc, c.triple) != nullptr, "%s: %s", c.target, cc);
        CHECK(strstr(cc, "-DOS_macos") && strstr(cc, "-DIS_MAC ") && strstr(cc, "-DIS_UNIX") && !strstr(cc, "IS_LINUX"));
        CHECKF((strstr(cc, "-DIS_MAC_ARM") != nullptr) == c.arm && (strstr(cc, "-DIS_MAC_X64") == nullptr) == c.arm &&
               (strstr(cc, "-DIS_ARM") != nullptr) == c.arm && (strstr(cc, "-DARCH_arm64") != nullptr) == c.arm, "%s: %s", c.target, cc);
        graph_free(&g);
    }
    static const char* const BAD[] = {"macos-riscv", "ppc-apple-macos", "arm64-apple-ios17", "arm64-apple-macos13;x",
                                      "arm64-apple-macos.1"};
    for (const char* bad : BAD) {
        Graph g;
        CHECKF(!load(&g, d, bad, d, err, sizeof(err)), "%s", bad);
        CHECKF(strstr(err, "unsupported target") != nullptr, "%s: %s", bad, err);
        graph_free(&g);
    }
}

TEST(test_macos_lowering, "manifest: macOS commands: SDK, dylib, rpath, frameworks, fat libraries") {
    char d[CAP], err[1024] = "", sdk[CAP + 32];
    test_dir("mac-lower", d, sizeof(d));
    put(d, "core.cpp", "");
    put(d, "sh.cpp", "");
    put(d, "app.cpp", "");
    put(d, "win.mm", "");
    put(d, "simpbuild.sb",
        "lib core\n    src core.cpp\n"
        "dll plugin\n    src sh.cpp\n"
        "exe app\n    src app.cpp win.mm\n    use core plugin\n"
        "    syslibs Cocoa.framework AudioToolbox.framework m /opt/x/liby.dylib\n");
    Graph g;
    CHECKF(load(&g, d, "macos-arm64", d, err, sizeof(err)), "%s", err);
    CHECK(strstr(g.build_dir, "sb-") != nullptr);
    snprintf(sdk, sizeof(sdk), "-isysroot %s ", d);
    CHECKF(strstr(cmd_of(&g, "CC core.cpp"), sdk) != nullptr, "%s", cmd_of(&g, "CC core.cpp"));
    CHECK(!strstr(cmd_of(&g, "CC core.cpp"), "--sysroot"));
    CHECKF(strstr(cmd_of(&g, "CC win.mm"), " -x objective-c++ ") != nullptr, "%s", cmd_of(&g, "CC win.mm"));
    const char* lib = cmd_of(&g, "LIB libcore.a");
    CHECKF(!strstr(lib, "--thin"), "%s", lib);
#ifdef __APPLE__
    CHECKF(strstr(lib, "libtool -static -D ") && strstr(lib, " -o libcore.a -filelist "), "%s", lib);
#else
    CHECKF(strstr(lib, " rcsD --format=darwin ") != nullptr, "%s", lib);
#endif
    const char* so = cmd_of(&g, "LINK libplugin.dylib");
    CHECKF(strstr(so, sdk) && strstr(so, "-dynamiclib -Wl,-install_name,@rpath/libplugin.dylib -o libplugin.dylib"), "%s", so);
    const char* app = cmd_of(&g, "LINK app");
    CHECKF(strstr(app, sdk) && strstr(app, "-Wl,-rpath,@loader_path ") && strstr(app, " ./libplugin.dylib"), "%s", app);
    CHECKF(strstr(app, "-framework Cocoa -framework AudioToolbox -lm /opt/x/liby.dylib") != nullptr, "%s", app);
    CHECK(!strstr(app, "$ORIGIN") && !strstr(app, "-soname"));
    graph_free(&g);
    CHECK(!load(&g, d, "linux-x64", nullptr, err, sizeof(err)));
    CHECKF(strstr(err, "win.mm' is only for macOS targets") != nullptr, "%s", err);
    graph_free(&g);
}

TEST(test_macos_objects, "macOS: Mach-O objects and a library, the second worktree's from the cache") {
    char clang[CAP], tmp[CAP], cache[CAP], wt[2][CAP], err[512] = "";
    if (!find_program("clang", clang, sizeof(clang))) return;
    test_dir("mac-e2e", tmp, sizeof(tmp));
    snprintf(cache, sizeof(cache), "%s" SB_SEP "cache", tmp);
    EnvKeep k1("SIMPBUILD_DIR"), k2("SIMPBUILD_DISABLE"), k3("SIMPBUILD_REMAP");
    env_set("SIMPBUILD_DIR", cache);
    env_set("SIMPBUILD_DISABLE", nullptr);
    env_set("SIMPBUILD_REMAP", nullptr);
    for (u32 i = 0; i < 2; i++) {
        snprintf(wt[i], sizeof(wt[i]), "%s" SB_SEP "wt%u", tmp, i);
        put(wt[i], ".git", "gitdir: fake\n");
        put(wt[i], "simpbuild.sb", "lib m\n    src a.c b.cpp o.mm\n    cflags -ffreestanding\n");
        put(wt[i], "a.c", "int add(int a, int b) { return a + b; }\n");
        put(wt[i], "o.mm", "@interface O\n+ (int)n;\n@end\nint n() { return [O n]; }\n");
        put(wt[i], "b.cpp", "extern \"C\" const char* where() { return __FILE__; }\n");
    }
    sleep_ms(150);          // or the sources count as too new (DESIGN.md §2)
    Vec<char> obj[2] = {};
    for (u32 i = 0; i < 2; i++) {
        Vec<char> cmd = {};
        cmdline_arg(&cmd, SB_EXE);
        vec_append_str(&cmd, " build -t arm64-apple-macos12.0");
        RunResult r = {};
        CHECKF(run_capture(cmd.data, wt[i], &r, err, sizeof(err)) && r.exit_code == 0, "%s %s", err, r.output.data);
        run_result_free(&r);
        vec_free(&cmd);
        char p[CAP];
        snprintf(p, sizeof(p), "%s" SB_SEP "build" SB_SEP "sb-arm64-apple-macos12.0-debug" SB_SEP "obj" SB_SEP "m" SB_SEP "b.cpp.o", wt[i]);
        CHECK(file_read(p, &obj[i]) && obj[i].count > 32 && !memcmp(obj[i].data, "\xCF\xFA\xED\xFE\x0C\x00\x00\x01", 8));    // arm64
        Vec<char> ar = {};
        snprintf(p, sizeof(p), "%s" SB_SEP "build" SB_SEP "sb-arm64-apple-macos12.0-debug" SB_SEP "libm.a", wt[i]);
        CHECK(file_read(p, &ar) && ar.count > 8 && !memcmp(ar.data, "!<arch>\n", 8));
        vec_free(&ar);
    }
    CHECK(obj[0].count == obj[1].count && !memcmp(obj[0].data, obj[1].data, obj[0].count));
    vec_free(&obj[0]);
    vec_free(&obj[1]);
    Store st;
    Stats s = {};
    CHECK(store_open(&st, cache, err, sizeof(err)) && store_stats(&st, &s));
    CHECKF(s.count[EV_MISS] == 2 && s.count[EV_HIT] == 2, "%llu misses, %llu hits", (unsigned long long)s.count[EV_MISS],
           (unsigned long long)s.count[EV_HIT]);
}

// Zeroed ones must work from the first use, by several threads at once (on macOS they are set up then).
namespace {
struct Shared {
    Mutex m;
    CondVar cv;
    RwLock rw;
    u32 n, ready;
};
void count_up(void* arg) {
    Shared* s = (Shared*)arg;
    for (u32 i = 0; i < 1000; i++) {
        rw_lock_shared(&s->rw);
        rw_unlock_shared(&s->rw);
        mutex_lock(&s->m);
        s->n++;
        mutex_unlock(&s->m);
    }
    mutex_lock(&s->m);
    s->ready++;
    cond_wake_all(&s->cv);
    mutex_unlock(&s->m);
}
}   // namespace

TEST(test_zeroed_locks, "os: calloc'ed locks and condition variables work at once, from every thread") {
    for (u32 round = 0; round < 50; round++) {
        Shared* s = (Shared*)calloc(1, sizeof(Shared));
        void* t[8];
        for (void*& h : t) h = thread_start(count_up, s, 0);
        mutex_lock(&s->m);
        while (s->ready < 8) cond_wait(&s->cv, &s->m, 1000);
        CHECK(s->n == 8000);
        const u64 t0 = now_ms();
        cond_wait(&s->cv, &s->m, 20);               // nobody left to wake it
        CHECK(now_ms() - t0 < 5000);
        mutex_unlock(&s->m);
        for (void* h : t) thread_join(h);
        free(s);
    }
}

#ifdef __APPLE__
TEST(test_macos_xcode, "macOS: the compiler behind /usr/bin/clang, the SDK, and a program built with them") {
    char p[CAP], tmp[CAP], err[512] = "";
    CHECK(xcode_is_shim("/usr/bin/clang") && !xcode_is_shim("/bin/sh"));
    CHECK(xcode_tool("clang", p, sizeof(p)) && !xcode_is_shim(p));
    CHECK(xcode_tool("libtool", p, sizeof(p)));
    CHECK(xcode_sdk(p, sizeof(p)) && strstr(p, ".sdk"));
    {
        EnvKeep other("TOOLCHAINS");
        env_set("TOOLCHAINS", "org.example.other");
        CHECK(!xcode_tool("clang", p, sizeof(p)));
    }
    test_dir("mac-run", tmp, sizeof(tmp));
    put(tmp, "simpbuild.sb", "lib l\n    src l.cpp\nlib none\n    src nope/*.cpp\ndll d\n    src d.cpp\nexe app\n    src app.cpp\n    use l none d\n    syslibs CoreFoundation.framework\n");
    put(tmp, "l.cpp", "int l() { return 40; }\n");
    put(tmp, "d.cpp", "int d() { return 2; }\n");
    put(tmp, "app.cpp", "#include <stdio.h>\nint l();\nint d();\nint main() { printf(\"%d\\n\", l() + d()); }\n");
    static const char* const LINES[] = {" build", nullptr};         // null: run what was built
    for (const char* line : LINES) {
        Vec<char> cmd = {};
        cmdline_arg(&cmd, line ? SB_EXE : "build/sb-debug/app");
        if (line) vec_append_str(&cmd, line);
        RunResult r = {};
        CHECKF(run_capture(cmd.data, tmp, &r, err, sizeof(err)) && r.exit_code == 0, "%s %s", err, r.output.data);
        if (!line) CHECKF(!strcmp(r.output.data, "42\n"), "%s", r.output.data);
        run_result_free(&r);
        vec_free(&cmd);
    }
}
#endif
