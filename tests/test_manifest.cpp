#include "build/manifest.h"
#include "build/manifest_internal.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include "zc/test.h"
#include <stdio.h>
#include <string.h>
#include <windows.h>

using namespace sb;
static constexpr u32 CAP = sb::PATH_CAP;
static const char* const CLANG = "C:\\llvm\\bin\\clang-cl.exe";

// ---- helpers ---------------------------------------------------------------------------------------------------

static void put(const char* dir, const char* rel, const char* text) {
    char p[CAP];
    snprintf(p, sizeof(p), "%s\\%s", dir, rel);
    path_normalize(p);
    CHECKF(file_write_atomic_ex(p, text, strlen(text), ATOMIC_CREATE_DIRS, nullptr, 0), "write %s", p);
}

// A fresh project dir under the test temp dir.
static const char* proj(const char* name, char* buf) {
    test_temp_path8(name, buf, CAP);
    dir_create_all(buf);
    return buf;
}

struct Loaded {
    Graph g;
    bool ok;
    char err[1024];
};

static void load(Loaded* l, const char* dir, const char* config = "debug", const char* file = "simpbuild.sb") {
    char mf[CAP], build[CAP];
    snprintf(mf, sizeof(mf), "%s\\%s", dir, file);
    snprintf(build, sizeof(build), "%s\\build", dir);
    ManifestOpts o = {mf, dir, build, config, CLANG};
    graph_init(&l->g);
    l->ok = manifest_load(&o, &l->g, l->err, sizeof(l->err));
}

static const Edge* edge(const Loaded* l, const char* desc) {
    for (u32 i = 0; i < l->g.edges.count; i++)
        if (l->g.edges.data[i].desc && !strcmp(l->g.edges.data[i].desc, desc)) return &l->g.edges.data[i];
    return nullptr;
}

static bool has(const Edge* e, const char* needle) { return e && e->cmdline && strstr(e->cmdline, needle); }

// True when the edge's node list holds a node whose path ends with `suffix`.
static bool lists(const Loaded* l, const Vec<u32>* v, const char* suffix) {
    const u32 n = (u32)strlen(suffix);
    for (u32 i = 0; i < v->count; i++) {
        const char* p = l->g.nodes.data[v->data[i]].path;
        const u32 pn = (u32)strlen(p);
        if (pn >= n && str_ieq(p + pn - n, suffix)) return true;
    }
    return false;
}

#define LOAD_OK(l)                                                                  \
    do {                                                                            \
        CHECKF((l).ok, "load failed: %s", (l).err);                                 \
        if (!(l).ok) {                                                              \
            graph_free(&(l).g);                                                     \
            return;                                                                 \
        }                                                                           \
    } while (0)

// ---- parser ------------------------------------------------------------------------------------------------------

TEST(test_mf_quoting, "manifest: quoting, comments, escapes") {
    char d[CAP];
    proj("mf-quote", d);
    put(d, "a.cpp", "");
    put(d, "simpbuild.sb",
        "# a comment line\n"
        "lib q   # trailing comment\n"
        "    src a.cpp\n"
        "    defines \"SP=a b\" 'BS=c\\d' Q=\"x\" \"ESC=\\\"y\\\\\" '#H' NO#comment\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* e = edge(&l, "CC a.cpp");
    CHECK(e);
    CHECKF(has(e, "\"-DSP=a b\""), "%s", e ? e->cmdline : "");
    CHECK(has(e, " -DBS=c\\d "));
    CHECK(has(e, "\"-DQ=\\\"x\\\"\""));         // a quote inside a token is literal
    CHECK(has(e, "\"-DESC=\\\"y\\\\\""));       // "\"" and "\\" escapes
    CHECK(has(e, " -D#H "));
    CHECK(has(e, " -DNO "));
    CHECK(!has(e, "comment"));
    graph_free(&l.g);
}

TEST(test_mf_continuation, "manifest: blocks and continuation by indentation") {
    char d[CAP];
    proj("mf-cont", d);
    put(d, "a.cpp", "");
    put(d, "b.cpp", "");
    put(d, "simpbuild.sb",
        "set defs ONE\n"
        "    TWO\n"                         // continues the `set`
        "lib x\n"
        "  src a.cpp\n"
        "      b.cpp\n"                     // deeper: continues `src`
        "  defines $(defs)\n"
        "\n"
        "  cflags /W4\n");                  // blank lines don't end a block
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* a = edge(&l, "CC a.cpp");
    CHECK(edge(&l, "CC b.cpp"));
    CHECK(has(a, " -DONE -DTWO "));
    CHECK(has(a, " /W4 "));
    graph_free(&l.g);
}

TEST(test_mf_variables, "manifest: variables, built-ins, $(out:x), name") {
    char d[CAP];
    proj("mf-vars", d);
    put(d, "src\\m.cpp", "");
    put(d, "simpbuild.sb",
        "set where src\n"
        "set files $(where)/m.cpp\n"
        "set two A B\n"
        "set late OLD\n"
        "exe app\n"
        "    src $(files)\n"
        "    defines $(two) JOINED=\"$(two)\" CFG=$(config) DOLLAR=$$(x) LATE=$(late)\n"
        "    defines ROOT=\"$(root)\" BUILD=\"$(build)\" DIR=\"$(dir)\" OUT=\"$(out:tool)\"\n"
        "exe tool\n"
        "    name renamed\n"
        "    src src/m.cpp\n"
        "set late NEW\n");                  // later `set` wins
    Loaded l;
    load(&l, d, "release");
    LOAD_OK(l);
    const Edge* e = edge(&l, "CC src/m.cpp");
    CHECK(e);
    CHECK(has(e, " -DA -DB "));
    CHECK(has(e, "\"-DJOINED=\\\"A B\\\"\""));
    CHECK(has(e, " -DCFG=release "));
    CHECK(has(e, " -DDOLLAR=$(x) "));
    CHECK(has(e, " -DLATE=NEW "));
    char fwd[CAP], want[CAP + 32];
    str_copy(fwd, sizeof(fwd), d);
    for (char* p = fwd; *p; p++)
        if (*p == '\\') *p = '/';
    snprintf(want, sizeof(want), "-DROOT=\\\"%s\\\"", fwd);
    CHECKF(has(e, want), "%s", e ? e->cmdline : "");
    snprintf(want, sizeof(want), "-DBUILD=\\\"%s/build\\\"", fwd);
    CHECK(has(e, want));
    snprintf(want, sizeof(want), "-DDIR=\\\"%s\\\"", fwd);
    CHECK(has(e, want));
    snprintf(want, sizeof(want), "-DOUT=\\\"%s/build/renamed.exe\\\"", fwd);
    CHECK(has(e, want));
    CHECK(edge(&l, "LINK renamed.exe"));
    CHECK(graph_find_target(&l.g, "tool") >= 0);
    graph_free(&l.g);
}

// ---- globs -------------------------------------------------------------------------------------------------------

TEST(test_mf_glob_match, "manifest: glob matching") {
    CHECK(glob_match("C:\\p\\*.cpp", "C:\\p\\a.cpp"));
    CHECK(glob_match("C:\\p\\*.cpp", "c:\\P\\A.CPP"));
    CHECK(!glob_match("C:\\p\\*.cpp", "C:\\p\\sub\\a.cpp"));
    CHECK(glob_match("C:\\p\\**\\*.cpp", "C:\\p\\a.cpp"));
    CHECK(glob_match("C:\\p\\**\\*.cpp", "C:\\p\\x\\y\\a.cpp"));
    CHECK(glob_match("C:\\p\\a?.c", "C:\\p\\ab.c"));
    CHECK(!glob_match("C:\\p\\a?.c", "C:\\p\\a.c"));
    CHECK(glob_match("C:\\p\\**\\test_*.cpp", "C:\\p\\t\\test_x.cpp"));
    CHECK(!glob_match("C:\\p\\**\\test_*.cpp", "C:\\p\\t\\xtest_x.cpp"));
    CHECK(glob_match("C:\\p\\**", "C:\\p\\t\\u"));
}

TEST(test_mf_globs, "manifest: src globs, excludes, sorting, empty match") {
    char d[CAP];
    proj("mf-glob", d);
    put(d, "src\\b.cpp", "");
    put(d, "src\\a.cpp", "");
    put(d, "src\\a.h", "");
    put(d, "src\\skip.cpp", "");
    put(d, "src\\sub\\c.cpp", "");
    put(d, "src\\sub\\deep\\d.c", "");
    put(d, "src\\sub\\deep\\e1.cpp", "");
    put(d, "simpbuild.sb",
        "lib one\n"
        "    src src/*.cpp\n"
        "lib all\n"
        "    src src/**/*.cpp src/**/*.c !src/skip.cpp !**/deep/e?.cpp\n"
        "lib none\n"
        "    src nothing/*.cpp\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* one = edge(&l, "LIB one.lib");
    const Edge* all = edge(&l, "LIB all.lib");
    CHECK(one && all && edge(&l, "LIB none.lib"));
    if (one && all) {
        CHECKF(!strcmp(one->rsp, "obj\\one\\src\\a.cpp.obj\nobj\\one\\src\\b.cpp.obj\nobj\\one\\src\\skip.cpp.obj\n"),
               "%s", one->rsp);
        CHECKF(!strcmp(all->rsp, "obj\\all\\src\\a.cpp.obj\nobj\\all\\src\\b.cpp.obj\nobj\\all\\src\\sub\\c.cpp.obj\n"
                                 "obj\\all\\src\\sub\\deep\\d.c.obj\n"), "%s", all->rsp);
    }
    CHECK(has(edge(&l, "CC src/sub/deep/d.c"), " -TC "));
    CHECK(has(edge(&l, "CC src/sub/deep/d.c"), " -std:c11 "));
    graph_free(&l.g);
}

// ---- usage requirements ----------------------------------------------------------------------------------------

TEST(test_mf_usage, "manifest: public / private usage requirements and the link closure") {
    char d[CAP];
    proj("mf-usage", d);
    put(d, "a.cpp", "");
    put(d, "b.cpp", "");
    put(d, "c.cpp", "");
    put(d, "e.cpp", "");
    put(d, "simpbuild.sb",
        "flags F\n"
        "    defines F1\n"
        "    cflags /fF\n"
        "    ldflags /lF\n"
        "    syslibs fsys\n"
        "lib A\n"
        "    src a.cpp\n"
        "    public defines PA\n"
        "    defines PRIVA\n"
        "    public include inc_a\n"
        "    include priv_a\n"
        "    use F C\n"
        "    public use B\n"
        "    public ldflags /lA\n"
        "    ldflags /lAprivate\n"
        "lib B\n"
        "    src b.cpp\n"
        "    public defines PB\n"
        "    public cflags /fB\n"
        "    syslibs bsys\n"
        "lib C\n"
        "    src c.cpp\n"
        "    public defines PC\n"
        "    syslibs csys.lib\n"
        "exe E windows\n"
        "    src e.cpp\n"
        "    use A\n"
        "    cflags /fE\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* ce = edge(&l, "CC e.cpp");
    CHECK(has(ce, " -DPA -DPB "));
    CHECK(!has(ce, "PRIVA") && !has(ce, "-DF1") && !has(ce, "-DPC") && !has(ce, "/fF"));
    CHECK(has(ce, "\\inc_a ") && !has(ce, "priv_a"));
    CHECK(has(ce, " /fB /fE "));               // uses' cflags, then own
    const Edge* ca = edge(&l, "CC a.cpp");
    CHECK(has(ca, " -DPA -DPRIVA -DF1 -DPC -DPB "));
    CHECK(has(ca, " /fF /fB "));
    const Edge* link = edge(&l, "LINK E.exe");
    CHECK(link);
    if (link) {
        CHECK(has(link, " /subsystem:windows "));
        CHECK(has(link, " /lF") && has(link, " /lA ") && !has(link, "/lAprivate"));
        const char* a = strstr(link->cmdline, " A.lib");
        const char* b = strstr(link->cmdline, " B.lib");
        const char* c = strstr(link->cmdline, " C.lib");      // private use of a static lib: still linked
        CHECKF(a && b && c && a < b && a < c, "%s", link->cmdline);
        CHECK(has(link, " fsys.lib") && has(link, " bsys.lib") && has(link, " csys.lib "));
        CHECK(has(link, " kernel32.lib user32.lib gdi32.lib"));
        CHECK(lists(&l, &link->implicit, "\\build\\A.lib") && lists(&l, &link->implicit, "\\build\\C.lib"));
        CHECK(lists(&l, &link->ins, "\\build\\obj\\E\\e.cpp.obj"));
    }
    graph_free(&l.g);
}

// ---- lowering ------------------------------------------------------------------------------------------------------

TEST(test_mf_lower_cc, "manifest: compile edges (debug / release, C / C++)") {
    char d[CAP];
    proj("mf-cc", d);
    put(d, "src\\m.cpp", "");
    put(d, "src\\c.c", "");
    put(d, "simpbuild.sb",
        "cxxstd 23\n"
        "cstd 17\n"
        "lib x\n"
        "    src src/m.cpp src/c.c\n"
        "    sysinclude sys\n"
        "    include inc\n");
    for (int rel = 0; rel < 2; rel++) {
        Loaded l;
        load(&l, d, rel ? "release" : "debug");
        LOAD_OK(l);
        const Edge* e = edge(&l, "CC src/m.cpp");
        CHECK(e && e->kind == EDGE_CC);
        if (!e) {
            graph_free(&l.g);
            return;
        }
        CHECK(!strncmp(e->cmdline, "C:\\llvm\\bin\\clang-cl.exe /nologo -TP ", 37));
        char want[CAP * 2];
        snprintf(want, sizeof(want), " -I%s\\inc -imsvc%s\\sys /DWIN32 /D_WINDOWS ", d, d);
        CHECKF(has(e, want), "%s", e->cmdline);
        CHECK(has(e, rel ? " /O2 /Ob2 /DNDEBUG -std:c++23 -MT " : " /Ob0 /Od /RTC1 -std:c++23 -MTd -Zi "));
        CHECK(has(e, " -clang:-MD -clang:-MTobj\\x\\src\\m.cpp.obj -clang:-MFobj\\x\\src\\m.cpp.obj.d "
                     "/Foobj\\x\\src\\m.cpp.obj -c -- "));
        snprintf(want, sizeof(want), "%s\\build", d);
        CHECK(!strcmp(e->cwd, want));
        snprintf(want, sizeof(want), "%s\\build\\obj\\x\\src\\m.cpp.obj.d", d);
        CHECK(e->depfile && !strcmp(e->depfile, want));
        snprintf(want, sizeof(want), "%s\\src\\m.cpp", d);
        CHECK(e->source && !strcmp(e->source, want));
        CHECK(lists(&l, &e->outs, "\\build\\obj\\x\\src\\m.cpp.obj"));
        CHECK(has(edge(&l, "CC src/c.c"), " -TC ") && has(edge(&l, "CC src/c.c"), " -std:c17 "));
        CHECK(l.g.config[0] == (rel ? 'r' : 'd'));
        graph_free(&l.g);
    }
}

TEST(test_mf_lower_link, "manifest: rc, lib, link, dll edges") {
    char d[CAP];
    proj("mf-link", d);
    put(d, "app\\main.cpp", "");
    put(d, "app\\app.rc", "");
    put(d, "app\\icon.ico", "");
    put(d, "d.cpp", "");
    put(d, "simpbuild.sb",
        "dll plug\n"
        "    src d.cpp\n"
        "    public defines PLUG\n"
        "exe app\n"
        "    src app/main.cpp app/app.rc\n"
        "    defines X=1\n"
        "    sysinclude sys\n"
        "    rcdeps app/icon.ico\n"
        "    use plug\n"
        "    ldflags /MANIFEST:NO\n"
        "exe plain\n"
        "    src d.cpp\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* rc = edge(&l, "RC app/app.rc");
    CHECK(rc && rc->kind == EDGE_RC);
    if (rc) {
        const char* start = "C:\\llvm\\bin\\llvm-rc.exe /nologo -DX=1 -DPLUG -DWIN32 -D_DEBUG ";
        CHECKF(!strncmp(rc->cmdline, start, strlen(start)), "%s", rc->cmdline);
        char want[CAP * 2];
        snprintf(want, sizeof(want), " -I%s\\sys /FO obj\\app\\app\\app.rc.res %s\\app\\app.rc", d, d);
        CHECKF(has(rc, want), "%s", rc->cmdline);
        CHECK(lists(&l, &rc->implicit, "\\app\\icon.ico"));
        CHECK(!rc->depfile);
    }
    const Edge* link = edge(&l, "LINK app.exe");
    CHECK(link && link->kind == EDGE_LINK);
    if (link) {
        char want[CAP * 2];
        snprintf(want, sizeof(want), "C:\\llvm\\bin\\lld-link.exe /nologo @%s\\build\\rsp\\app.exe.rsp /out:app.exe "
                 "/pdb:app.pdb /subsystem:console /PDBSOURCEPATH:%s /machine:x64 /debug /INCREMENTAL /MANIFEST:NO "
                 "plug.lib kernel32.lib", d, d);
        CHECKF(!strncmp(link->cmdline, want, strlen(want)), "%s", link->cmdline);
        snprintf(want, sizeof(want), "%s\\build\\rsp\\app.exe.rsp", d);
        CHECK(link->rspfile && !strcmp(link->rspfile, want));
        CHECK(link->rsp && !strcmp(link->rsp, "obj\\app\\app\\main.cpp.obj\nobj\\app\\app\\app.rc.res\n"));
        CHECK(lists(&l, &link->implicit, "\\build\\plug.lib"));
        CHECK(!has(link, "EMBED"));
    }
    CHECK(has(edge(&l, "LINK plain.exe"), " /MANIFEST:EMBED "));    // CMake embeds the default manifest
    const Edge* dll = edge(&l, "LINK plug.dll");
    CHECK(has(dll, " /dll /implib:plug.lib "));
    CHECK(dll && lists(&l, &dll->outs, "\\build\\plug.dll") && lists(&l, &dll->outs, "\\build\\plug.lib"));
    Loaded r;
    load(&r, d, "release");
    LOAD_OK(r);
    CHECK(has(edge(&r, "LINK app.exe"), " /machine:x64 /INCREMENTAL:NO ") && !has(edge(&r, "LINK app.exe"), "/debug"));
    CHECK(has(edge(&r, "RC app/app.rc"), " -DWIN32 -I") && !has(edge(&r, "RC app/app.rc"), "_DEBUG"));
    graph_free(&r.g);
    // Defaults: every exe / dll / lib / command output; targets named.
    CHECK(l.g.defaults.count == 3);
    CHECK(graph_find_target(&l.g, "app") >= 0 && graph_find_target(&l.g, "plug") >= 0);
    graph_free(&l.g);
}

TEST(test_mf_lower_lib, "manifest: static lib edge and response file") {
    char d[CAP];
    proj("mf-lib", d);
    put(d, "a b.cpp", "");
    put(d, "simpbuild.sb", "lib core\n    src \"a b.cpp\"\n    name zcore\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* e = edge(&l, "LIB zcore.lib");
    CHECK(e && e->kind == EDGE_LIB);
    if (e) {
        char want[CAP * 2];
        snprintf(want, sizeof(want),
                 "C:\\llvm\\bin\\llvm-lib.exe /nologo /machine:x64 /out:zcore.lib @%s\\build\\rsp\\zcore.lib.rsp", d);
        CHECKF(!strcmp(e->cmdline, want), "%s", e->cmdline);
        CHECKF(!strcmp(e->rsp, "\"obj\\core\\a b.cpp.obj\"\n"), "%s", e->rsp);
        CHECK(lists(&l, &e->outs, "\\build\\zcore.lib"));
    }
    graph_free(&l.g);
}

TEST(test_mf_lower_cmd, "manifest: custom commands, generated sources, after") {
    char d[CAP];
    proj("mf-cmd", d);
    put(d, "gen.txt", "");
    char cmd[CAP];
    CHECK(find_program("cmd.exe", cmd, sizeof(cmd)));
    put(d, "simpbuild.sb",
        "command gen\n"
        "    in gen.txt\n"
        "    out gen/g.cpp gen/g.h\n"
        "    run cmd.exe /c echo x\n"
        "command two\n"
        "    out two.txt\n"
        "    run cmd.exe /c echo a\n"
        "    run cmd.exe /c echo b\n"
        "exe app\n"
        "    src $(build)/gen/g.cpp\n"
        "    after two\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* g = edge(&l, "CMD gen");
    CHECK(g && g->kind == EDGE_CMD);
    if (g) {
        CHECKF(!strncmp(g->cmdline, cmd, strlen(cmd)) && has(g, " /c echo x"), "%s", g->cmdline);
        CHECK(lists(&l, &g->ins, "\\gen.txt"));
        CHECK(lists(&l, &g->outs, "\\build\\gen\\g.cpp") && lists(&l, &g->outs, "\\build\\gen\\g.h"));
    }
    CHECK(has(edge(&l, "CMD two"), " /S /C \"cmd.exe /c echo a && cmd.exe /c echo b\""));
    const Edge* cc = edge(&l, "CC build/gen/g.cpp");
    CHECK(cc && lists(&l, &cc->order_only, "\\build\\two.txt"));
    const Edge* link = edge(&l, "LINK app.exe");
    CHECK(link && lists(&l, &link->order_only, "\\build\\two.txt"));
    CHECK(l.g.defaults.count == 4);
    graph_free(&l.g);
}

TEST(test_mf_object_paths, "manifest: object paths outside the root") {
    char d[CAP], other[CAP];
    proj("mf-obj\\root", d);
    proj("mf-obj\\other", other);
    put(other, "x.cpp", "");
    put(other, "ext.sb", "lib ext\n    src x.cpp\n");
    put(d, "simpbuild.sb", "import ../other/ext.sb\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    const Edge* e = edge(&l, "CC ../other/x.cpp");
    CHECK(has(e, " /Foobj\\ext\\__\\other\\x.cpp.obj "));
    graph_free(&l.g);
}

// ---- PCH ---------------------------------------------------------------------------------------------------------

TEST(test_mf_pch, "manifest: precompiled headers") {
    char d[CAP];
    proj("mf-pch", d);
    put(d, "a.cpp", "");
    put(d, "b.cpp", "");
    put(d, "odd.cpp", "");
    put(d, "c.c", "");
    put(d, "simpbuild.sb",
        "lib t\n"
        "    src a.cpp b.cpp odd.cpp c.c\n"
        "    pch <windows.h> imgui.h\n"
        "    pch-exclude od?.cpp\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    char h[CAP], want[CAP * 2];
    snprintf(h, sizeof(h), "%s\\build\\gen\\t\\pch.h", d);
    u32 len = 0;
    char* text = test_read_file(h, &len);
    CHECKF(text && strstr(text, "#include <windows.h>\n#include \"imgui.h\"\n"), "%s", text ? text : "(none)");
    CHECK(text && !strstr(text, d));                // no absolute paths (content-hashed, shared across worktrees)
    free(text);
    const Edge* p = edge(&l, "PCH t");
    CHECK(p && p->kind == EDGE_PCH);
    if (p) {
        snprintf(want, sizeof(want), " /Yc%s /Fpobj\\t\\t.pch /FI%s ", h, h);
        CHECKF(has(p, want), "%s", p->cmdline);
        CHECK(lists(&l, &p->outs, "\\build\\obj\\t\\t.pch") && lists(&l, &p->outs, "\\build\\obj\\t\\pch.cpp.obj"));
        CHECK(p->source && strstr(p->source, "\\gen\\t\\pch.cpp"));
    }
    const Edge* a = edge(&l, "CC a.cpp");
    snprintf(want, sizeof(want), " /Yu%s /Fpobj\\t\\t.pch /FI%s ", h, h);
    CHECK(has(a, want));
    CHECK(a && lists(&l, &a->implicit, "\\build\\obj\\t\\t.pch") && lists(&l, &a->order_only, "\\build\\obj\\t\\t.pch"));
    CHECK(!has(edge(&l, "CC odd.cpp"), "/Yu") && !has(edge(&l, "CC c.c"), "/Yu"));
    const Edge* lib = edge(&l, "LIB t.lib");
    CHECK(lib && strstr(lib->rsp, "obj\\t\\pch.cpp.obj"));
    graph_free(&l.g);
    // Loading again leaves the generated files alone (stable mtimes).
    u64 m1 = 0, m2 = 0, sz;
    file_stat(h, &m1, &sz);
    Sleep(20);
    load(&l, d);
    LOAD_OK(l);
    file_stat(h, &m2, &sz);
    CHECK(m1 && m1 == m2);
    graph_free(&l.g);
}

// ---- imports -----------------------------------------------------------------------------------------------------

TEST(test_mf_imports, "manifest: imports with base dirs, global names") {
    char d[CAP];
    proj("mf-import", d);
    put(d, "third\\zc\\src\\z.cpp", "");
    put(d, "third\\zc\\include\\zc.h", "");
    put(d, "main.cpp", "");
    put(d, "manifests\\zc.sb",
        "set zcdir $(dir)\n"
        "lib zc\n"
        "    src src/*.cpp\n"
        "    public include include\n"
        "    public use host_flags\n"                   // a target of the importer
        "    defines ZCDIR=\"$(zcdir)\"\n");
    put(d, "manifests\\top.sb",
        "flags host_flags\n"
        "    defines HOST\n"
        "import zc.sb base third/zc\n"                   // file: next to this manifest; base: under the root
        "import zc.sb base third/zc\n"                   // the same import twice: once
        "exe app\n"
        "    src main.cpp\n"
        "    use zc\n");
    char mf[CAP], build[CAP];
    snprintf(mf, sizeof(mf), "%s\\manifests\\top.sb", d);
    snprintf(build, sizeof(build), "%s\\build", d);
    ManifestOpts o = {mf, d, build, "debug", CLANG};
    Loaded l;
    graph_init(&l.g);
    l.ok = manifest_load(&o, &l.g, l.err, sizeof(l.err));
    LOAD_OK(l);
    const Edge* z = edge(&l, "CC third/zc/src/z.cpp");
    CHECK(z && has(z, " -DHOST"));
    char want[CAP * 2];
    snprintf(want, sizeof(want), " -I%s\\third\\zc\\include ", d);
    CHECK(has(edge(&l, "CC main.cpp"), want));
    CHECK(has(z, "/manifests\\\""));                // $(dir) = the imported manifest's own directory
    CHECK(l.g.manifest_files.count == 2);
    graph_free(&l.g);
}

// ---- packages ----------------------------------------------------------------------------------------------------

static bool named(const Loaded* l, const char* name) {
    for (u32 i = 0; i < l->g.target_names.count; i++)
        if (!strcmp(l->g.target_names.data[i], name)) return true;
    return false;
}

// A package `libz` at <d>/<dir>: lib z (public define $(zflag), default ZDEFAULT), lib zui (needs the host's `gui`),
// exe ztool.
static void put_libz(const char* d, const char* dir) {
    char f[CAP];
    snprintf(f, sizeof(f), "%s/src/z.cpp", dir);
    put(d, f, "");
    snprintf(f, sizeof(f), "%s/src/ui.cpp", dir);
    put(d, f, "");
    snprintf(f, sizeof(f), "%s/libz.sb", dir);
    put(d, f,
        "default zflag ZDEFAULT\n"
        "lib z\n"
        "    src src/z.cpp\n"
        "    public defines $(zflag)\n"
        "lib zui\n"
        "    src src/ui.cpp\n"
        "    public use z gui\n"
        "exe ztool\n"
        "    src src/z.cpp\n");
}

TEST(test_mf_require, "manifest: require (outermost dir wins, once per name, on-demand targets, default)") {
    char d[CAP];
    proj("mf-require", d);
    // libz: the app's copy at third/libz, plus a nested copy inside third/liby (a submodule of a submodule).
    put_libz(d, "third/libz");
    put_libz(d, "third/liby/third/libz");
    put(d, "third/liby/src/y.cpp", "");
    put(d, "third/liby/liby.sb",
        "require libz third/libz\n"                     // its own submodule: overridden by the app's
        "lib y\n"
        "    src src/y.cpp\n"
        "    public use z\n"
        "    after ztool\n");                           // an exe of a package, reached by `after`
    put(d, "main.cpp", "");
    put(d, "simpbuild.sb",
        "require liby third/liby\n"                     // before libz: the app's registration of libz still wins
        "require libz third/libz\n"
        "require libz third/libz\n"                     // again: a no-op
        "set zflag ZAPP\n"
        "exe app\n"
        "    src main.cpp\n"
        "    use y\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    CHECK(edge(&l, "CC third/libz/src/z.cpp") != nullptr);
    CHECK(edge(&l, "CC third/liby/third/libz/src/z.cpp") == nullptr);
    CHECK(has(edge(&l, "CC main.cpp"), " -DZAPP"));      // `set` beats the package's `default`
    CHECK(!has(edge(&l, "CC main.cpp"), "ZDEFAULT"));
    CHECK(edge(&l, "CC third/libz/src/ui.cpp") == nullptr);     // zui: not used, not built, `gui` not needed
    CHECK(named(&l, "app") && named(&l, "y") && named(&l, "z") && named(&l, "ztool") && !named(&l, "zui"));
    CHECK(edge(&l, "LINK ztool.exe") != nullptr);
    CHECK(l.g.manifest_files.count == 3);
    graph_free(&l.g);

    // Without the app's registration, liby's own nested copy is used; the default applies.
    put(d, "simpbuild.sb",
        "require liby third/liby\n"
        "exe app\n"
        "    src main.cpp\n"
        "    use y\n");
    load(&l, d);
    LOAD_OK(l);
    CHECK(edge(&l, "CC third/liby/third/libz/src/z.cpp") != nullptr);
    CHECK(edge(&l, "CC third/libz/src/z.cpp") == nullptr);
    CHECK(has(edge(&l, "CC main.cpp"), " -DZDEFAULT"));
    graph_free(&l.g);

    // Using zui without a `gui` target: the error points into the package.
    put(d, "simpbuild.sb",
        "require libz third/libz\n"
        "exe app\n"
        "    src main.cpp\n"
        "    use zui\n");
    load(&l, d);
    CHECKF(!l.ok && strstr(l.err, "libz.sb:7: unknown target 'gui'"), "%s", l.err);
    graph_free(&l.g);

    // A package that isn't there (submodule not checked out).
    put(d, "simpbuild.sb", "require libq third/libq\n");
    load(&l, d);
    CHECKF(!l.ok && strstr(l.err, "simpbuild.sb:1: package 'libq'") && strstr(l.err, "not found"), "%s", l.err);
    graph_free(&l.g);

    // Two dirs for one name in the same file.
    put(d, "simpbuild.sb", "require libz third/libz\nrequire libz third/liby/third/libz\n");
    load(&l, d);
    CHECKF(!l.ok && strstr(l.err, "simpbuild.sb:2: package 'libz' is already required"), "%s", l.err);
    graph_free(&l.g);

    // A package can't set the project's language standards.
    put(d, "third/libq/libq.sb", "cxxstd 17\n");
    put(d, "simpbuild.sb", "require libq third/libq\n");
    load(&l, d);
    CHECKF(!l.ok && strstr(l.err, "libq.sb:1: cxxstd belongs in the project's manifest"), "%s", l.err);
    graph_free(&l.g);
}

// ---- errors ------------------------------------------------------------------------------------------------------

static void expect_error(const char* name, const char* text, const char* want_line, const char* want_msg) {
    char d[CAP];
    proj(name, d);
    put(d, "a.cpp", "");
    put(d, "simpbuild.sb", text);
    Loaded l;
    load(&l, d);
    char pos[CAP + 16];
    snprintf(pos, sizeof(pos), "%s\\simpbuild.sb:%s: ", d, want_line);
    CHECKF(!l.ok && strstr(l.err, pos) == l.err && strstr(l.err, want_msg), "%s: got '%s'", name, l.err);
    graph_free(&l.g);
}

TEST(test_mf_errors, "manifest: errors name file:line") {
    expect_error("mf-e1", "lib x\n    src a.cpp\n    bogus 1\n", "3", "unknown property 'bogus'");
    expect_error("mf-e2", "lib x\n    src a.cpp\n    use nope\n", "3", "unknown target 'nope'");
    expect_error("mf-e3", "lib x\n    src a.cpp\nlib x\n", "3", "already defined");
    expect_error("mf-e4", "lib x\n    src a.cpp missing.cpp\n", "2", "source not found");
    expect_error("mf-e5", "lib x\n    defines $(nope)\n", "2", "unknown variable $(nope)");
    expect_error("mf-e6", "lib x\n    defines \"open\n", "2", "unterminated quote");
    expect_error("mf-e8", "frob x\n", "1", "unknown statement 'frob'");
    expect_error("mf-e9", "flags f\n    src a.cpp\n", "2", "not allowed in a flag set");
    expect_error("mf-e10", "lib x\n    public src a.cpp\n", "2", "can't be public");
    expect_error("mf-e11", "exe x\n    src a.cpp\nlib y\n    use x\n", "4", "only flag sets, libs and dlls");
    expect_error("mf-e12", "lib x\n    defines D=$(out:x)\n    name $(out:x)\n", "3", "depends on itself");
    expect_error("mf-e13", "    src a.cpp\n", "1", "indented line without a statement");
    expect_error("mf-e14", "command c\n    run x\n", "1", "has no `out`");
    // In an imported file: its own path and line.
    char d[CAP];
    proj("mf-e-imp", d);
    put(d, "sub\\x.sb", "\nlib y\n    use missing\n");
    put(d, "simpbuild.sb", "import sub/x.sb\n");
    Loaded l;
    load(&l, d);
    char pos[CAP + 16];
    snprintf(pos, sizeof(pos), "%s\\sub\\x.sb:3: unknown target 'missing'", d);
    CHECKF(!l.ok && !strcmp(l.err, pos), "%s", l.err);
    graph_free(&l.g);
    // Unknown config.
    proj("mf-e-cfg", d);
    put(d, "simpbuild.sb", "config fast\n    cflags /O1\n");
    load(&l, d, "slow");
    CHECK(!l.ok && strstr(l.err, "unknown config 'slow'"));
    graph_free(&l.g);
}

TEST(test_mf_config_block, "manifest: config blocks") {
    char d[CAP];
    proj("mf-config", d);
    put(d, "a.cpp", "");
    put(d, "simpbuild.sb",
        "config release\n"
        "    cflags /GL\n"
        "    ldflags /LTCG\n"
        "config fast\n"
        "    defines FAST\n"
        "    cflags /O1\n"
        "exe x\n"
        "    src a.cpp\n"
        "    cflags /own\n");
    Loaded l;
    load(&l, d, "release");
    LOAD_OK(l);
    CHECK(has(edge(&l, "CC a.cpp"), " -MT /GL /own "));
    CHECK(has(edge(&l, "LINK x.exe"), " /LTCG "));
    graph_free(&l.g);
    load(&l, d, "fast");
    LOAD_OK(l);
    const Edge* e = edge(&l, "CC a.cpp");
    CHECK(has(e, " -DFAST ") && has(e, " /O1 ") && !has(e, "/GL") && !has(e, " -MT "));
    graph_free(&l.g);
}

TEST(test_mf_manual_and_cmd_globs, "manifest: manual targets and command input globs") {
    char d[CAP];
    proj("mf-manual", d);
    put(d, "a.cpp", "");
    put(d, "b.cpp", "");
    put(d, "data\\keep.txt", "1");
    put(d, "data\\sub\\also.txt", "2");
    put(d, "data\\skip.txt", "3");
    put(d, "simpbuild.sb",
        "exe app\n"
        "    src a.cpp\n"
        "exe extra\n"
        "    src b.cpp\n"
        "    manual\n"
        "command pack\n"
        "    in data/** !data/skip.txt\n"
        "    out pack.stamp\n"
        "    run cmd.exe /c echo ok\n"
        "    manual\n");
    Loaded l;
    load(&l, d);
    LOAD_OK(l);
    // Only `app` is in defaults; `extra` and `pack` are manual but still named targets.
    CHECK(l.g.defaults.count == 1);
    CHECK(lists(&l, &l.g.defaults, "\\build\\app.exe"));
    CHECK(!lists(&l, &l.g.defaults, "\\build\\extra.exe"));
    CHECK(!lists(&l, &l.g.defaults, "\\build\\pack.stamp"));
    bool found_extra = false, found_pack = false;
    for (u32 i = 0; i < l.g.target_names.count; i++) {
        if (!strcmp(l.g.target_names.data[i], "extra")) found_extra = true;
        if (!strcmp(l.g.target_names.data[i], "pack")) found_pack = true;
    }
    CHECK(found_extra && found_pack);
    const Edge* pk = edge(&l, "CMD pack");
    CHECK(pk && pk->ins.count == 2);
    CHECK(pk && lists(&l, &pk->ins, "\\data\\keep.txt") && lists(&l, &pk->ins, "\\data\\sub\\also.txt"));
    CHECK(pk && !lists(&l, &pk->ins, "\\data\\skip.txt"));
    graph_free(&l.g);
    expect_error("mf-e-man1", "exe x\n    src a.cpp\n    manual yes\n", "3", "`manual` takes no arguments");
    expect_error("mf-e-man2", "flags f\n    manual\n", "2", "not allowed in a flag set");
}
