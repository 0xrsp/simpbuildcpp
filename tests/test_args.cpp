#include "cc/args.h"
#include "zc/fileio.h"
#include "zc/proc.h"
#include "zc/str.h"
#include "zc/test.h"
#include "test_util.h"
#include <stdio.h>

using namespace sb;

namespace {

// clang-cl by a name that says so everywhere ("cl" is taken for clang-cl on Windows only).
#ifdef _WIN32
#define CL "cl"
#define MAP_KW "-clang:-ffile-prefix-map=K:\\w\\= -clang:-ffile-prefix-map=K:/w/= "
#define MAP_MY_ROOT "\"-clang:-ffile-prefix-map=K:\\my root\\=\" \"-clang:-ffile-prefix-map=K:/my root/=\" "
#else
#define CL "clang-cl"
#define MAP_KW "-clang:-ffile-prefix-map=/K/w/= "
#define MAP_MY_ROOT "\"-clang:-ffile-prefix-map=/K/my root/=\" "
#endif

// Splits a line on spaces (no quoting) and parses it; np() of it, and a compiler "cl" as CL.
struct Line {
    char buf[4096];
    const char* argv[128];
    int argc;
};

void split(Line* l, const char* line) {
    str_copy(l->buf, sizeof(l->buf), np(line));
    l->argc = 0;
    for (char* s = l->buf; *s;) {
        while (*s == ' ') *s++ = 0;
        if (!*s) break;
        l->argv[l->argc++] = s;
        while (*s && *s != ' ') s++;
        if (s[-1] == '\\') s[-1] = SEP;         // np() took it for an escaped space
    }
    if (l->argc && !strcmp(l->argv[0], "cl")) l->argv[0] = CL;
#ifndef _WIN32
    // Compilers have no ".exe" here.
    const size_t n = l->argc ? strlen(l->argv[0]) : 0;
    if (n > 4 && !strcmp(l->argv[0] + n - 4, ".exe")) l->buf[l->argv[0] + n - 4 - l->buf] = 0;
#endif
}

bool parse(CcArgs* a, const char* line, const char* cwd = nullptr) {
    Line l;
    split(&l, line);
    char err[256];
    return cc_parse(a, l.argc, l.argv, cwd, err, sizeof(err));
}

i32 find_arg(const CcArgs* a, const char* s) {
    s = np(s);
    for (u32 i = 0; i < a->argv.count; i++)
        if (!strcmp(a->argv.data[i], s)) return (i32)i;
    return -1;
}

bool skipped(const CcArgs* a, const char* s) {
    const i32 i = find_arg(a, s);
    return i >= 0 && a->skip.data[i];
}

Digest key_of(const char* line, const char* root) {
    CcArgs a;
    parse(&a, line);
    Hasher h;
    hasher_begin(&h);
    cc_hash_args(&a, root ? np(root) : nullptr, &h);
    cc_free(&a);
    return hasher_end(&h);
}

const char* const CMAKE_LINE =
    "C:\\software\\clang+llvm-23.1.5-x86_64-pc-windows-msvc\\bin\\clang-cl.exe /nologo -TP -DCEF_API_VERSION=15800 "
    "-DNOMINMAX -IK:\\source\\multi-acc-ade\\src -imsvcK:\\source\\multi-acc-ade\\third_party\\imgui /DWIN32 "
    "/D_WINDOWS /Ob0 /Od /RTC1 -std:c++20 -MTd -Zi /EHs-c- /GR- /clang:-march=x86-64-v2 /clang:-mtune=generic "
    "/utf-8 /Zc:__cplusplus /guard:cf /W4 -Wno-missing-field-initializers -clang:-MD "
    "-clang:-MTCMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj "
    "-clang:-MFCMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj.d "
    "/FoCMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj /FdCMakeFiles\\ade.dir\\ -c -- "
    "K:\\source\\multi-acc-ade\\src\\app\\cef_render.cpp";

}   // namespace

TEST(test_args_cmake_line, "args: real CMake + Ninja command") {
    CcArgs a;
    CHECK(parse(&a, CMAKE_LINE));
    CHECKF(a.cacheable, "why: %s", a.why);
    CHECK(a.src_index == (i32)a.argv.count - 1);
    CHECK(a.src_index >= 0 && !strcmp(a.argv.data[a.src_index], np("K:\\source\\multi-acc-ade\\src\\app\\cef_render.cpp")));
    CHECK(a.lang == LANG_CXX);
    CHECKF(!strcmp(a.obj, np("CMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj")), "%s", a.obj);
    CHECKF(!strcmp(a.depfile, np("CMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj.d")), "%s", a.depfile);
    CHECKF(!strcmp(a.dep_target, np("CMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj")), "%s", a.dep_target);
    CHECK(!a.show_includes);
    CHECK(skipped(&a, "-clang:-MD"));
    CHECK(skipped(&a, "-clang:-MTCMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj"));
    CHECK(skipped(&a, "-clang:-MFCMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj.d"));
    CHECK(skipped(&a, "/FoCMakeFiles\\ade.dir\\src\\app\\cef_render.cpp.obj"));
    CHECK(skipped(&a, "/FdCMakeFiles\\ade.dir\\"));
    // CRT and everything else stays.
    CHECK(!skipped(&a, "-MTd"));
    CHECK(!skipped(&a, "-imsvcK:\\source\\multi-acc-ade\\third_party\\imgui"));
    CHECK(!skipped(&a, "-c"));
    CHECK(!skipped(&a, "--"));
    u32 n = 0;
    for (u32 i = 0; i < a.skip.count; i++) n += a.skip.data[i];
    CHECKF(n == 5, "%u skipped", n);
    cc_free(&a);
}

TEST(test_args_crt_vs_dep, "args: CRT flags vs depfile flags") {
    CcArgs a;
    // Unwrapped -MD / -MT / /MDd ... are the CRT: kept, no depfile.
    static const char* const crts[] = {"/MD", "/MT", "/MDd", "/MTd", "-MD", "-MT", "-MTd", "-MDd"};
    for (const char* crt : crts) {
        char line[256];
        snprintf(line, sizeof(line), "cl -c %s x.cpp", crt);
        parse(&a, line);
        CHECKF(a.cacheable, "%s: %s", crt, a.why);
        CHECKF(!skipped(&a, crt), "%s", crt);
        CHECKF(!a.depfile[0] && !a.dep_target[0], "%s", crt);
        cc_free(&a);
    }
    CHECK(!digest_eq(key_of("cl -c /MD x.cpp", nullptr), key_of("cl -c /MT x.cpp", nullptr)));
    CHECK(!digest_eq(key_of("cl -c -MD x.cpp", nullptr), key_of("cl -c -MDd x.cpp", nullptr)));

    // Wrapped depfile options, joined and with the value in the next wrapped argument.
    parse(&a, "cl -c /clang:-MMD /clang:-MF /clang:dir\\x.d -clang:-MT -clang:x.obj -MT x.cpp");
    CHECKF(a.cacheable, "%s", a.why);
    CHECK(!strcmp(a.depfile, np("dir\\x.d")) && !strcmp(a.dep_target, "x.obj"));
    CHECK(skipped(&a, "/clang:-MMD") && skipped(&a, "/clang:-MF") && skipped(&a, "/clang:dir\\x.d"));
    CHECK(skipped(&a, "-clang:-MT") && skipped(&a, "-clang:x.obj"));
    CHECK(!skipped(&a, "-MT"));
    cc_free(&a);

    parse(&a, "cl -c -clang:-MD -clang:-MFx.d -clang:-MQx$.obj x.cpp");
    CHECK(a.cacheable && !strcmp(a.dep_target, "x$.obj") && a.dep_quote);
    cc_free(&a);

    // -MF / -MT without -MD: the caller asked for no depfile (clang ignores them); still not part of the command.
    parse(&a, "cl -c -clang:-MFx.d -clang:-MTt x.cpp");
    CHECK(a.cacheable && !a.depfile[0] && !a.dep_target[0]);
    CHECK(skipped(&a, "-clang:-MFx.d") && skipped(&a, "-clang:-MTt"));
    cc_free(&a);

    // The key ignores the depfile options entirely.
    CHECK(digest_eq(key_of("cl -c -clang:-MD -clang:-MFa.d -clang:-MTa.obj x.cpp", nullptr),
                    key_of("cl -c x.cpp", nullptr)));

    struct Bad {
        const char* line;
        const char* why;
    };
    const Bad bad[] = {
        {"cl -c -clang:-MD x.cpp", "-MD without -MF"},
        {"cl -c /clang:-MMD x.cpp", "-MD without -MF"},
        {"cl -c -clang:-MD -clang:-MF x.d x.cpp", "without a value"},        // unwrapped value: clang error
        {"cl -c -clang:-MD -clang:-MF", "without a value"},
        {"cl -c -clang:-M x.cpp", "dependencies only"},
        {"cl -c -clang:-MM x.cpp", "dependencies only"},
        {"cl -c -clang:-MD -clang:-MFx.d -clang:-MTa -clang:-MTb x.cpp", "-MT"},
    };
    for (const Bad& b : bad) {
        parse(&a, b.line);
        CHECKF(!a.cacheable && a.src_index == -1 && strstr(a.why, b.why), "%s -> '%s'", b.line, a.why);
        cc_free(&a);
    }
}

TEST(test_args_not_cacheable, "args: not cacheable") {
    const char* const lines[] = {
        "cl x.cpp",                                 // no -c
        "cl -c",                                    // no source
        "cl -c x.cpp y.cpp",
        "cl -c x.cpp /E",
        "cl -c x.cpp /EP",
        "cl -c x.cpp /P",
        "cl -c x.cpp /Zs",
        "cl -c x.cpp -fsyntax-only",
        "cl -c x.cpp /Ycpch.h",
        "cl -c x.cpp /Yupch.h",
        "cl -c x.cpp /Fppch.pch",
        "cl -c x.cpp /Fp: pch.pch",
        "cl -c x.cpp /Y-",
        "cl -c x.cpp /FA",
        "cl -c x.cpp /FAcs",
        "cl -c x.cpp /Fax.asm",
        "cl -c x.cpp /Fa: x.asm",
        "cl -c x.cpp /Fex.exe",
        "cl -c x.cpp /Fe: x.exe",
        "cl -c x.cpp /Fmx.map",
        "cl -c x.cpp /Fix.i",
        "cl -c x.cpp /Fi: x.i",
        "cl -c x.cpp /sourceDependencies x.json",
        "cl -c x.cpp /sourceDependencies:directives x.json",
        "cl -c x.cpp /doc",
        "cl -c x.cpp /analyze",
        "cl -c x.cpp /analyze:only",
        "cl -c x.cpp --analyze",
        "cl -c x.cpp -ftime-trace",
        "cl -c x.cpp -ftime-trace=t.json",
        "cl -c x.cpp -ftime-trace-granularity=10",
        "cl -c x.cpp /clang:-ftime-trace",
        "cl -c x.cpp -Xclang -ftime-trace=t.json",
        "cl -c x.cpp -save-temps",
        "cl -c x.cpp /clang:-save-temps=obj",
        "cl -c x.cpp -fmodules",
        "cl -c x.cpp -fmodules-cache-path=x",
        "cl -c x.cpp -fmodule-file=a.pcm",
        "cl -c x.cpp /link /DEBUG",
        "cl -c /Tcx.c",
        "cl -c /Tc x.c",
        "cl -c /Tpx.cpp",
        "cl -c /Tp x.cpp",
        "cl -c x.foo",
        "cl -c x.Cpp",                              // case-sensitive: clang-cl treats .Cpp as a linker input
        "cl -c x.h",
        "cl -c x",
        "cl -c -TP -",
        "cl -c x.cpp -x assembler",
        "cl -c -xassembler x.cpp",
        "cl -c x.cpp /clang:-o /clang:y.obj",
        "cl -c x.cpp /clang:-E",
        "cl -c x.cpp /clang:-S",
        "cl -c x.cpp /clang:-emit-llvm",
        "cl -c x.cpp -fcrash-diagnostics-dir=d",
        "cl -c x.cpp -###",
        "cl -c x.cpp /Fo:",                         // missing value
        "cl -c x.cpp -Xclang",
        "cl -c -include h.h x.cpp",                 // unknown to clang-cl: h.h is an input
        "cl -c -isystem inc x.cpp",
        "cl -c /Fd pdb x.cpp",                      // /Fd is joined only
        "cl -c -Fo x.obj x.cpp",                    // /Fo is joined only
        "cl -c -Xclang -- x.cpp",
    };
    for (const char* line : lines) {
        CcArgs a;
        CHECK(parse(&a, line));
        CHECKF(!a.cacheable && a.why[0] && a.src_index == -1, "'%s' cacheable (%s)", line, a.why);
        cc_free(&a);
    }
    // Not cacheable means passthrough: the command runs exactly as parsed.
    CcArgs a;
    parse(&a, "cl /c x.cpp /E /Fo:x.obj");
    Vec<char> cmd = {};
    RunSpec rs = {"t.obj", "t.d", "t.obj", np("K:\\w")};
    cc_run_cmdline(&a, &rs, &cmd);
    CHECKF(cmd.data && !strcmp(cmd.data, CL " /c x.cpp /E /Fo:x.obj"), "%s", cmd.data);
    vec_free(&cmd);
    cc_free(&a);

    // ... and these are fine.
    const char* const ok_lines[] = {
        "cl -c x.cpp /analyze-",
        "cl /c x.c",
        "cl -c x.cpp /showIncludes",
        "cl -c x.cpp /showIncludes:user",
        "cl -c x.cpp -clang:-c",
        "cl -c x.cpp -openmp /openmp:experimental",
        "cl -c x.cpp -Xclang -fno-pch-timestamp -mllvm -x86-asm-syntax=intel",
        "cl -c x.cpp /Fo",
        "cl -c x.cpp -fno-modules-ts",
        "cl -c x.cpp /clang:-MP",
    };
    for (const char* line : ok_lines) {
        CHECK(parse(&a, line));
        CHECKF(a.cacheable && a.src_index >= 0, "'%s' not cacheable: %s", line, a.why);
        cc_free(&a);
    }
    parse(&a, "cl -c x.cpp /showIncludes");
    CHECK(a.show_includes && !skipped(&a, "/showIncludes"));
    cc_free(&a);
}

TEST(test_args_values, "args: joined and separate option values") {
    CcArgs a;
    // Every value below would be a source if it weren't consumed.
    parse(&a, "cl -c -I inc.cpp /I inc2.c -D A.cpp /D B.c -U C.cpp /U D.c /FI f.h -imsvc K:\\i.cpp /imsvc m.c "
              "/external:I e.cpp -Xclang x.cpp -mllvm m.cpp -o o.obj -target t.c /winsysroot w.c /vctoolsdir v.c "
              "/winsdkdir s.c /vctoolsversion 14 /winsdkversion 10 /diasdkdir d.c -resource-dir r.c "
              "x.cpp -Ijoined.cpp -imsvcK:\\joined -DX=1 /external:Iz.c");
    CHECKF(a.cacheable, "%s", a.why);
    CHECK(a.src_index >= 0 && !strcmp(a.argv.data[a.src_index], "x.cpp"));
    CHECK(a.argv.data[a.src_index - 1] == a.argv.data[find_arg(&a, "r.c")]);
    CHECKF(!strcmp(a.obj, "o.obj"), "%s", a.obj);
    CHECK(skipped(&a, "-o") && skipped(&a, "o.obj"));
    cc_free(&a);

    // -x c / -x c++ / -xc / -TC / -TP
    struct L {
        const char* line;
        u8 lang;
    };
    const L langs[] = {
        {"cl -c x.c", LANG_C},           {"cl -c x.cpp", LANG_CXX},          {"cl -c x.C", LANG_CXX},
        {"cl -c x.cc", LANG_CXX},        {"cl -c x.CPP", LANG_CXX},          {"cl -c x.cxx", LANG_CXX},
        {"cl -c x.c++", LANG_CXX},       {"cl -c x.cp", LANG_CXX},           {"cl -c -TC x.cpp", LANG_C},
        {"cl -c /TC x.cpp", LANG_C},     {"cl -c -TP x.c", LANG_CXX},        {"cl -c x.c /TP", LANG_CXX},
        {"cl -c -x c x.cpp", LANG_C},    {"cl -c -xc++ x.c", LANG_CXX},      {"cl -c -x c x.cpp -TP", LANG_C},
        {"cl -c -TP -x c x.cpp", LANG_C}, {"cl -c /TP x.h", LANG_CXX},       {"cl -c /TC x", LANG_C},
        {"cl -c x.c -x c++", LANG_C},    // -x after the input has no effect
    };
    for (const L& l : langs) {
        parse(&a, l.line);
        CHECKF(a.cacheable && a.lang == l.lang, "'%s': %s lang %u", l.line, a.why, a.lang);
        cc_free(&a);
    }
}

TEST(test_args_obj, "args: object output") {
    struct O {
        const char* line;
        const char* obj;
    };
    const O objs[] = {
#ifdef _WIN32
        {"cl -c K:\\a\\b\\x.y.cpp", "x.y.obj"},
#else
        {"cl -c -- /a/b/x.y.cpp", "x.y.obj"},      // without "--" it looks like an option
#endif
        {"cl -c src/x.cpp", "x.obj"},
        {"cl -c x", "x.obj"},           // patched below with /TP
        {"cl -c x.cpp /Foout.obj", "out.obj"},
        {"cl -c x.cpp -Foout.obj", "out.obj"},
        {"cl -c x.cpp /Fo:out.obj", "out.obj"},
        {"cl -c x.cpp /Fo: out.obj", "out.obj"},
        {"cl -c x.cpp -o out.obj", "out.obj"},
        {"cl -c x.cpp -oout.obj", "out.obj"},
        {"cl -c x.cpp /o out.obj", "out.obj"},
        {"cl -c x.cpp /Foout\\", "out\\x.obj"},
        {"cl -c x.cpp /Fo:out/", "out/x.obj"},
        {"cl -c x.cpp /Fo: K:\\o\\", "K:\\o\\x.obj"},
        {"cl -c x.cpp -o out/", "out/x.obj"},
        {"cl -c x.cpp /Fozz", "zz.obj"},
        {"cl -c x.cpp /Fo.\\zz", ".\\zz.obj"},
        {"cl -c x.cpp /Fozz.", "zz."},
        {"cl -c x.cpp /Fozz.o", "zz.o"},
        {"cl -c x.cpp /Fo", "x.obj"},
        {"cl -c x.cpp /Foa.obj /Fob.obj", "b.obj"},
        {"cl -c x.cpp /Foa.obj -o b.obj", "b.obj"},
        {"cl -c x.cpp -o b.obj /Foa.obj", "a.obj"},
        {"cl -c -- dir\\x.cpp", "x.obj"},
    };
    for (const O& o : objs) {
        CcArgs a;
        char line[256];
        snprintf(line, sizeof(line), "%s%s", o.line, !strcmp(o.line, "cl -c x") ? " /TP" : "");
        parse(&a, line);
        CHECKF(a.cacheable && !strcmp(a.obj, np(o.obj)), "'%s': %s (%s)", line, a.obj, a.why);
        for (u32 i = 1; i < a.argv.count; i++) {
            const char* s = a.argv.data[i];
            const bool out = !strncmp(s, "/Fo", 3) || !strncmp(s, "-Fo", 3) || !strncmp(s, "-o", 2) ||
                             !strncmp(s, "/o", 2) || (i > 1 && (!strcmp(a.argv.data[i - 1], "-o") ||
                                                                !strcmp(a.argv.data[i - 1], "/o") ||
                                                                !strcmp(a.argv.data[i - 1], "/Fo:")));
            CHECKF(a.skip.data[i] == (out ? 1 : 0), "'%s': arg %s skip %u", line, s, a.skip.data[i]);
        }
        cc_free(&a);
    }

    // Bounded: a path that doesn't fit is a passthrough, never a truncation.
    char line[3 * sb::PATH_CAP];
    char longname[sb::PATH_CAP + 16];
    memset(longname, 'a', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = 0;
    memcpy(longname + sizeof(longname) - 5, ".cpp", 5);
    snprintf(line, sizeof(line), "cl -c %s", longname);
    CcArgs a;
    parse(&a, line);
    CHECK(!a.cacheable);
    cc_free(&a);
    snprintf(line, sizeof(line), "cl -c x.cpp /Fo%s", longname);
    parse(&a, line);
    CHECK(!a.cacheable);
    cc_free(&a);
    snprintf(line, sizeof(line), "cl -c x.cpp -clang:-MD -clang:-MF%s", longname);
    parse(&a, line);
    CHECK(!a.cacheable);
    cc_free(&a);
}

TEST(test_args_rsp, "args: response files") {
    char dir[sb::PATH_CAP], path[sb::PATH_CAP], sub[sb::PATH_CAP];
    test_temp_path8("rsp", dir, sizeof(dir));
    CHECK(dir_create_all(dir));
    snprintf(sub, sizeof(sub), "%s" SB_SEP "sub", dir);
    CHECK(dir_create_all(sub));

    // UTF-8, Windows quoting, CRLF, a nested file (relative to the cwd, not to the including file).
    const char main_rsp[] =
        "/DA=1 \"/DB=x y\" /DC=\\\"q\\\" \"/DD=a\"\"b\"\r\n/DE=c:\\dir\\ \"/DP=a\\\\\\\\\" /DQ=a\\\\b "
        "\"/DR=x\\\\\\\"y\" @sub" SB_SEP "n.rsp\n-c\tx.cpp";
    snprintf(path, sizeof(path), "%s" SB_SEP "a.rsp", dir);
    CHECK(file_write_atomic(path, main_rsp, (u32)strlen(main_rsp)));
    snprintf(path, sizeof(path), "%s" SB_SEP "sub" SB_SEP "n.rsp", dir);
    CHECK(file_write_atomic(path, "/DN=1 \"\" @n2.rsp", 16));
    snprintf(path, sizeof(path), "%s" SB_SEP "n2.rsp", dir);
    CHECK(file_write_atomic(path, "/DN2=cwd", 8));

    CcArgs a;
    const char* argv1[] = {CL, "/nologo", "@a.rsp", "/W4"};
    char err[256] = "";
    CHECKF(cc_parse(&a, 4, argv1, dir, err, sizeof(err)), "%s", err);
    const char* const want[] = {CL, "/nologo", "/DA=1", "/DB=x y", "/DC=\"q\"", "/DD=a\"b",
                                "/DE=c:\\dir\\", "/DP=a\\\\", "/DQ=a\\\\b", "/DR=x\\\"y", "/DN=1", "",
                                "/DN2=cwd", "-c", "x.cpp", "/W4"};
    CHECKF(a.argv.count == ARRAY_COUNT(want), "%u args", a.argv.count);
    for (u32 i = 0; i < ARRAY_COUNT(want) && i < a.argv.count; i++)
        CHECKF(!strcmp(a.argv.data[i], want[i]), "arg %u: '%s' want '%s'", i, a.argv.data[i], want[i]);
    CHECK(a.skip.count == a.argv.count);
    CHECKF(a.cacheable == false, "an empty argument is a source: %s", a.why);   // "" is an input
    cc_free(&a);

    // UTF-16 LE with BOM (non-ASCII too), UTF-8 with BOM; absolute path.
    const char16_t w[] = u"\xFEFF-c \"K:\\d\x00E9j\x00E0 vu\\x.cpp\" /DU=1";
    snprintf(path, sizeof(path), "%s" SB_SEP "u16.rsp", dir);
    CHECK(file_write_atomic(path, w, (u32)(sizeof(w) - sizeof(w[0]))));
    char at[sb::PATH_CAP + 1];
    snprintf(at, sizeof(at), "@%s", path);
    const char* argv2[] = {CL, at};
    CHECK(cc_parse(&a, 2, argv2, nullptr, err, sizeof(err)));
    CHECKF(a.cacheable && a.argv.count == 4, "%s %u", a.why, a.argv.count);
    CHECK(a.src_index == 2 && !strcmp(a.argv.data[2], "K:\\d\xC3\xA9j\xC3\xA0 vu\\x.cpp"));
    CHECK(!strcmp(a.argv.data[3], "/DU=1"));
    cc_free(&a);

    snprintf(path, sizeof(path), "%s" SB_SEP "u8.rsp", dir);
    CHECK(file_write_atomic(path, "\xEF\xBB\xBF-c x.cpp", 11));
    const char* argv3[] = {CL, "@u8.rsp"};
    CHECK(cc_parse(&a, 2, argv3, dir, err, sizeof(err)));
    CHECKF(a.cacheable && a.argv.count == 3 && !strcmp(a.argv.data[1], "-c"), "%s", a.argv.data[1]);
    cc_free(&a);

    // Missing: false + message; the CcArgs is left empty.
    const char* argv4[] = {CL, "-c", "@missing.rsp", "x.cpp"};
    err[0] = 0;
    CHECK(!cc_parse(&a, 4, argv4, dir, err, sizeof(err)));
    CHECKF(strstr(err, "missing.rsp"), "%s", err);
    CHECK(a.argv.count == 0 && !a.cacheable);
    cc_free(&a);

    // Nesting: 8 levels fine, 9 refused (also catches a file including itself).
    for (int i = 1; i <= 9; i++) {
        char text[64];
        snprintf(path, sizeof(path), "%s" SB_SEP "d%d.rsp", dir, i);
        if (i < 9) snprintf(text, sizeof(text), "/DL%d @d%d.rsp", i, i + 1);
        else snprintf(text, sizeof(text), "-c x.cpp");
        CHECK(file_write_atomic(path, text, (u32)strlen(text)));
    }
    const char* argv5[] = {CL, "@d2.rsp"};       // d2..d9 = 8 files
    CHECKF(cc_parse(&a, 2, argv5, dir, err, sizeof(err)), "%s", err);
    CHECKF(a.cacheable, "%s", a.why);
    cc_free(&a);
    const char* argv6[] = {CL, "@d1.rsp"};       // 9 files
    CHECK(!cc_parse(&a, 2, argv6, dir, err, sizeof(err)));
    CHECKF(strstr(err, "nested"), "%s", err);
    snprintf(path, sizeof(path), "%s" SB_SEP "self.rsp", dir);
    CHECK(file_write_atomic(path, "-c @self.rsp", 12));
    const char* argv7[] = {CL, "@self.rsp"};
    CHECK(!cc_parse(&a, 2, argv7, dir, err, sizeof(err)));
    CHECKF(strstr(err, "cycle"), "%s", err);

    // Expanded after "--" too (as clang-cl does).
    snprintf(path, sizeof(path), "%s" SB_SEP "src.rsp", dir);
    CHECK(file_write_atomic(path, "x.cpp", 5));
    const char* argv8[] = {CL, "-c", "--", "@src.rsp"};
    CHECK(cc_parse(&a, 4, argv8, dir, err, sizeof(err)));
    CHECK(a.cacheable && !strcmp(a.argv.data[a.src_index], "x.cpp"));
    cc_free(&a);
}

// The second worktree as somebody else spells it.
#ifdef _WIN32
#define WT2 "k:/WT/two"
#else
#define WT2 "/K/wt/two"
#endif

TEST(test_args_key, "args: key across roots") {
    const char* const l1 =
        "K:\\llvm\\clang-cl.exe /nologo -TP -IK:\\wt\\one\\src -imsvcK:\\wt\\one\\third_party\\imgui /W4 "
        "-clang:-MD -clang:-MTCMakeFiles\\x.dir\\a.cpp.obj -clang:-MFCMakeFiles\\x.dir\\a.cpp.obj.d "
        "/FoCMakeFiles\\x.dir\\a.cpp.obj /FdCMakeFiles\\x.dir\\ -c -- K:\\wt\\one\\src\\a.cpp";
    const char* const l2 =
        "K:\\llvm\\clang-cl.exe /nologo -TP -I" WT2 "\\src -imsvcK:\\wt\\two\\third_party\\imgui /W4 "
        "-clang:-MD -clang:-MTo\\a.obj -clang:-MFo\\a.obj.d "
        "/Foo\\a.obj /Fdo\\ -c -- K:\\wt\\two\\src\\a.cpp";
    const Digest k1 = key_of(l1, "K:\\wt\\one");
    const Digest k2 = key_of(l2, "K:\\wt\\two\\");
    CHECK(!digest_is_zero(k1));
    CHECK(digest_eq(k1, k2));
    // Without replacement the roots differ.
    CHECK(!digest_eq(key_of(l1, nullptr), key_of(l2, nullptr)));
    // A changed flag changes the key.
    char l3[1024];
    str_copy(l3, sizeof(l3), l1);
    memcpy(strstr(l3, "/W4"), "/W3", 3);
    CHECK(!digest_eq(k1, key_of(l3, "K:\\wt\\one")));
    // The root must match on a path boundary: K:\wt\one does not replace K:\wt\one2.
    CHECK(digest_eq(key_of("cl -c -IK:\\wt\\one2\\i x.cpp", "K:\\wt\\one"),
                    key_of("cl -c -IK:\\wt\\one2\\i x.cpp", nullptr)));
    CHECK(!digest_eq(key_of("cl -c -IK:\\wt\\one\\i x.cpp", "K:\\wt\\one"),
                     key_of("cl -c -IK:\\wt\\one\\i x.cpp", nullptr)));
    // /showIncludes is part of the key; the source and "--" are not.
    CHECK(!digest_eq(key_of("cl -c x.cpp", nullptr), key_of("cl -c /showIncludes x.cpp", nullptr)));
    CHECK(digest_eq(key_of("cl -c x.cpp", nullptr), key_of("cl -c -- y.cpp", nullptr)));
    // Order matters; argv[0] does not (the compiler is fingerprinted separately).
    CHECK(!digest_eq(key_of("cl -c /DA /DB x.cpp", nullptr), key_of("cl -c /DB /DA x.cpp", nullptr)));
    CHECK(digest_eq(key_of("a.exe -c x.cpp", nullptr), key_of("b.exe -c x.cpp", nullptr)));
}

TEST(test_args_run_cmdline, "args: command line actually run") {
    CcArgs a;
    parse(&a, "C:\\llvm\\clang-cl.exe /nologo -TP -IK:\\w\\src -MTd -clang:-MD -clang:-MTo\\a.obj "
              "-clang:-MFo\\a.obj.d /Foo\\a.obj /Fdo\\ -c -- K:\\w\\src\\a.cpp");
    CHECK(a.cacheable);
    Vec<char> cmd = {};
    RunSpec rs = {np("o\\a.obj.tmp"), np("o\\a.d.tmp"), np("o\\a.obj"), np("K:\\w")};
    cc_run_cmdline(&a, &rs, &cmd);
    const char* want =
        "C:\\llvm\\clang-cl" SB_EXE_EXT " /nologo -TP -IK:\\w\\src -MTd -c /Foo\\a.obj.tmp -clang:-MD -clang:-MFo\\a.d.tmp "
        "-clang:-MTo\\a.obj /Brepro " MAP_KW
        "-clang:-gno-codeview-command-line -clang:-fdebug-compilation-dir=. -- K:\\w\\src\\a.cpp";
    CHECKF(cmd.data && !strcmp(cmd.data, np(want)), "\n got %s\nwant %s", cmd.data, np(want));

    // No root: no remap flags; no -MT when no target; a root with a trailing separator and a space.
    cmd.count = 0;
    rs = {"a.obj", "a.d", "", nullptr};
    cc_run_cmdline(&a, &rs, &cmd);
    CHECKF(!strcmp(cmd.data, np("C:\\llvm\\clang-cl" SB_EXE_EXT " /nologo -TP -IK:\\w\\src -MTd -c /Foa.obj -clang:-MD "
                                "-clang:-MFa.d -- K:\\w\\src\\a.cpp")),
           "%s", cmd.data);
    cmd.count = 0;
    rs = {np("o b\\a.obj"), np("o b\\a.d"), np("o b\\a.obj"), np("K:\\my root\\")};
    cc_run_cmdline(&a, &rs, &cmd);
    CHECKF(!strcmp(cmd.data, np("C:\\llvm\\clang-cl" SB_EXE_EXT " /nologo -TP -IK:\\w\\src -MTd -c \"/Foo b\\a.obj\" -clang:-MD "
                             "\"-clang:-MFo b\\a.d\" \"-clang:-MTo b\\a.obj\" /Brepro "
                             MAP_MY_ROOT
                             "-clang:-gno-codeview-command-line -clang:-fdebug-compilation-dir=. -- "
                             "K:\\w\\src\\a.cpp")),
           "%s", cmd.data);
    vec_free(&cmd);
    cc_free(&a);

    // No "--": inserted right before the source, wherever it is; arguments with spaces quoted.
    const char* argv[] = {CL, "-c", np("dir a\\x.cpp"), "/W4", "/Foold.obj"};
    char err[64];
    CHECK(cc_parse(&a, 5, argv, nullptr, err, sizeof(err)));
    rs = {"n.obj", "n.d", "n.obj", nullptr};
    cc_run_cmdline(&a, &rs, &cmd);
    CHECKF(!strcmp(cmd.data, np(CL " -c /Fon.obj -clang:-MD -clang:-MFn.d -clang:-MTn.obj \"dir a\\x.cpp\" /W4")), "%s",
           cmd.data);
    vec_free(&cmd);
    cc_free(&a);
}

TEST(test_depfile_parse_real, "args: depfile from clang (verbatim)") {
    // clang-cl 23.1.5: -clang:-MD "-clang:-MFsp ace\z.d" "-clang:-MTK:/.../sp ace/z.obj" -clang:-MP (abridged paths)
    const char text[] =
        "K:/w/build/exp/sp ace/z.obj: \\\r\n"
        "  z.cpp a\\ b\\h\\#1.h a\\ b\\d$$x.h a\\ b\\p%w.h \\\r\n"
        "  C:\\Program\\ Files\\ (x86)\\Windows\\ Kits\\10\\Include\\10.0.26100.0\\ucrt\\stdio.h \\\r\n"
        "  C:\\Program\\ Files\\ (x86)\\Windows\\ Kits\\10\\Include\\10.0.26100.0\\ucrt\\corecrt.h \\\r\n"
        "  C:\\Program\\ Files\\Microsoft\\ Visual\\ Studio\\18\\Community\\VC\\Tools\\MSVC\\14.52.37025\\include\\"
        "vcruntime.h \\\r\n"
        "  C:\\software\\clang+llvm-23.1.5-x86_64-pc-windows-msvc\\lib\\clang\\23\\include\\vadefs.h \\\r\n"
        "  C:\\Program\\ Files\\ (x86)\\Windows\\ Kits\\10\\Include\\10.0.26100.0\\ucrt\\corecrt_stdio_config.h\r\n"
        "a\\ b\\h\\#1.h:\r\n"
        "a\\ b\\d$$x.h:\r\n"
        "a\\ b\\p%w.h:\r\n"
        "C:\\Program\\ Files\\ (x86)\\Windows\\ Kits\\10\\Include\\10.0.26100.0\\ucrt\\stdio.h:\r\n";
    Vec<char*> deps = {};
    CHECK(depfile_parse(text, (u32)strlen(text), &deps));
    const char* const want[] = {
        "z.cpp",
        "a b\\h#1.h",
        "a b\\d$x.h",
        "a b\\p%w.h",
        "C:\\Program Files (x86)\\Windows Kits\\10\\Include\\10.0.26100.0\\ucrt\\stdio.h",
        "C:\\Program Files (x86)\\Windows Kits\\10\\Include\\10.0.26100.0\\ucrt\\corecrt.h",
        "C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\VC\\Tools\\MSVC\\14.52.37025\\include\\vcruntime.h",
        "C:\\software\\clang+llvm-23.1.5-x86_64-pc-windows-msvc\\lib\\clang\\23\\include\\vadefs.h",
        "C:\\Program Files (x86)\\Windows Kits\\10\\Include\\10.0.26100.0\\ucrt\\corecrt_stdio_config.h",
    };
    CHECKF(deps.count == ARRAY_COUNT(want), "%u deps", deps.count);
    for (u32 i = 0; i < ARRAY_COUNT(want) && i < deps.count; i++)
        CHECKF(!strcmp(deps.data[i], want[i]), "dep %u: '%s'", i, deps.data[i]);
    str_list_free(&deps);
    CHECK(deps.count == 0 && !deps.data);
}

TEST(test_depfile_parse_rules, "args: depfile syntax") {
    struct Case {
        const char* text;
        bool ok;
        const char* deps;       // '|'-separated
    };
    const Case cases[] = {
        {"x.obj: a.h b.h\n", true, "a.h|b.h"},
        {"x.obj: a.h \\\n b.h \\\n  c.h", true, "a.h|b.h|c.h"},
        {"K:\\o\\x.obj: C:\\i\\a.h", true, "C:\\i\\a.h"},       // drive colons are not the rule colon
        {"x.obj : a.h", true, "a.h"},
        {"a b c.obj: d.h", true, "d.h"},                       // raw -MT with spaces: several targets
        {"x.obj: a.h b.h a.h\nb.h:\na.h:\ny.obj: c.h a.h\n", true, "a.h|b.h|c.h"},   // dups, -MP, two rules
        {"x.obj: a\\\\\\ b.h", true, "a\\ b.h"},                 // 3 backslashes + space = 1 + space
        {"x.obj: a\\\\ b.h", true, "a\\\\|b.h"},                // 2 + space = 2 and the end
        {"x.obj: a\\\\#b.h", true, "a\\#b.h"},
        {"x.obj: a$b $$c", true, "a$b|$c"},
        {"x.obj: a\\b.h c\\", true, "a\\b.h|c\\"},
        {"x.obj: a\\:b", true, "a:b"},
        {"x.obj:\r\n", true, ""},
        {"x.obj: a.h\r\r\n", true, "a.h"},
        {"x.obj: a\\\r.h", true, "a\\|.h"},
        {"", false, ""},
        {"   \r\n", false, ""},
        {"just some words", false, ""},
        {"x.obj: a.h\nstray words\n", false, ""},
        {"a.h b.h\nx.obj: c.h", false, ""},
    };
    for (const Case& c : cases) {
        Vec<char*> deps = {};
        const bool ok = depfile_parse(c.text, (u32)strlen(c.text), &deps);
        Vec<char> got = {};
        vec_append(&got, "", 0);
        for (u32 i = 0; i < deps.count; i++) {
            if (i) vec_append(&got, "|", 1);
            vec_append_str(&got, deps.data[i]);
        }
        CHECKF(ok == c.ok && (!ok || !strcmp(got.data, c.deps)), "'%s': ok %d deps '%s'", c.text, ok, got.data);
        CHECK(ok || deps.count == 0);
        vec_free(&got);
        str_list_free(&deps);
    }
    // Appends to what is there; NUL inside = not a depfile; a name longer than sb::PATH_CAP = not usable.
    Vec<char*> deps = {};
    CHECK(depfile_parse("a: b", 4, &deps) && depfile_parse("c: d", 4, &deps));
    CHECK(deps.count == 2 && !strcmp(deps.data[1], "d"));
    CHECK(!depfile_parse("a: b\0c", 6, &deps) && deps.count == 2);
    str_list_free(&deps);
    char* big = (char*)malloc(sb::PATH_CAP + 16);
    memset(big, 'x', sb::PATH_CAP + 15);
    big[sb::PATH_CAP + 15] = 0;
    memcpy(big, "t: ", 3);
    CHECK(!depfile_parse(big, sb::PATH_CAP + 15, &deps) && deps.count == 0);
    free(big);
}

TEST(test_depfile_escape, "args: depfile escape round trip") {
    const char* const paths[] = {
        "C:\\Program Files (x86)\\Windows Kits\\10\\a.h", "a b\\h#1.h", "d$x.h", "p%w.h", "dir\\ lead.h",
        "dir\\\\ two.h", "plain.h",
    };
    Vec<char> text = {};
    vec_append_str(&text, "x.obj:");
    for (const char* p : paths) {
        vec_append(&text, " ", 1);
        depfile_escape(&text, p);
    }
    Vec<char*> deps = {};
    CHECKF(depfile_parse(text.data, text.count, &deps), "%s", text.data);
    CHECK(deps.count == ARRAY_COUNT(paths));
    for (u32 i = 0; i < deps.count && i < ARRAY_COUNT(paths); i++)
        CHECKF(!strcmp(deps.data[i], paths[i]), "'%s' -> '%s'", paths[i], deps.data[i]);
    str_list_free(&deps);
    text.count = 0;
    depfile_escape(&text, "C:\\a b\\h#1$.h");
    CHECKF(!strcmp(text.data, "C:\\a\\ b\\h\\#1$$.h"), "%s", text.data);     // what clang writes
    vec_free(&text);
}

// End to end with the real compiler (skipped when it isn't on PATH): the command from cc_run_cmdline runs,
// writes the object and a depfile depfile_parse understands, and two roots give byte-identical objects.
TEST(test_args_clang_live, "args: the compiler end to end") {
    char clang[sb::PATH_CAP];
#ifdef _WIN32
    const char* const name = "clang-cl.exe";
#else
    const char* const name = "clang++";
#endif
    if (!proc_find_exe(name, nullptr, clang, sizeof(clang))) {
        if (g_verbose) printf("  (%s not on PATH: skipped)\n", name);
        return;
    }
    u8* objs[2] = {};
    u32 obj_len[2] = {};
    for (int r = 0; r < 2; r++) {
        char root[sb::PATH_CAP], p[sb::PATH_CAP], build[sb::PATH_CAP];
        test_temp_path8(r ? "live two" SB_SEP "wt" : "live one" SB_SEP "wt", root, sizeof(root));
        snprintf(p, sizeof(p), "%s" SB_SEP "inc dir", root);
        CHECK(dir_create_all(p));
        snprintf(p, sizeof(p), "%s" SB_SEP "src", root);
        CHECK(dir_create_all(p));
        snprintf(build, sizeof(build), "%s" SB_SEP "build", root);
        snprintf(p, sizeof(p), "%s" SB_SEP "o", build);
        CHECK(dir_create_all(p));
        const char hdr[] = "#define Y 2\n";
        snprintf(p, sizeof(p), "%s" SB_SEP "inc dir" SB_SEP "h#1.h", root);
        CHECK(file_write_atomic(p, hdr, (u32)strlen(hdr)));
        const char src[] = "#include <stdio.h>\n#include \"h#1.h\"\nconst char* f() { return __FILE__; }\n"
                           "int g() { return Y; }\n";
        snprintf(p, sizeof(p), "%s" SB_SEP "src" SB_SEP "a.cpp", root);
        CHECK(file_write_atomic(p, src, (u32)strlen(src)));

        char inc[sb::PATH_CAP], source[sb::PATH_CAP];
        snprintf(inc, sizeof(inc), "-I%s" SB_SEP "inc dir", root);
        snprintf(source, sizeof(source), "%s" SB_SEP "src" SB_SEP "a.cpp", root);
#ifdef _WIN32
        const char* argv[] = {clang, "/nologo", "-TP", inc, "-MTd", "-Zi", "/W4", "-clang:-MD", "-clang:-MTo\\a.obj",
                              "-clang:-MFo\\a.obj.d", "/Foo\\a.obj", "/Fdo\\", "-c", "--", source};
#else
        const char* argv[] = {clang, inc, "-g", "-Wall", "-MD", "-MT", "o/a.obj", "-MF", "o/a.obj.d",
                              "-o", "o/a.obj", "-c", "--", source};
#endif
        CcArgs a;
        char err[256];
        CHECK(cc_parse(&a, (int)ARRAY_COUNT(argv), argv, build, err, sizeof(err)));
        CHECKF(a.cacheable, "%s", a.why);
        Vec<char> cmd = {};
        RunSpec rs = {"o" SB_SEP "a.tmp.obj", "o" SB_SEP "a.tmp.d", "o" SB_SEP "a.obj", root};
        cc_run_cmdline(&a, &rs, &cmd);
        ProcOpts o = {};
        o.cmdline = cmd.data;
        o.cwd = build;
        ProcResult res = {};
        const bool ran = proc_run(&o, &res);
        CHECKF(ran, "%s\n%s%s", cmd.data, res.out.data ? res.out.data : "", res.err.data ? res.err.data : "");
        proc_result_free(&res);
        vec_free(&cmd);
        cc_free(&a);

        snprintf(p, sizeof(p), "%s" SB_SEP "o" SB_SEP "a.tmp.d", build);
        u32 dlen = 0;
        char* dtext = test_read_file(p, &dlen);
        CHECK(dtext);
        if (dtext) {
            CHECKF(!strncmp(dtext, "o" SB_SEP "a.obj:", 8), "%.40s", dtext);
            Vec<char*> deps = {};
            CHECK(depfile_parse(dtext, dlen, &deps));
            char want[sb::PATH_CAP];
            snprintf(want, sizeof(want), "%s" SB_SEP "inc dir" SB_SEP "h#1.h", root);
            bool src_seen = false, hdr_seen = false, stdio_seen = false;
            for (u32 i = 0; i < deps.count; i++) {
                src_seen |= path_same(deps.data[i], source);
                hdr_seen |= path_same(deps.data[i], want);
                const size_t l = strlen(deps.data[i]);
                stdio_seen |= l > 8 && path_same(deps.data[i] + l - 8, SB_SEP "stdio.h") && path_is_file(deps.data[i]);
            }
            CHECKF(src_seen && hdr_seen && stdio_seen, "src %d hdr %d stdio %d\n%s", src_seen, hdr_seen, stdio_seen,
                   dtext);
            str_list_free(&deps);
            free(dtext);
        }
        snprintf(p, sizeof(p), "%s" SB_SEP "o" SB_SEP "a.tmp.obj", build);
        objs[r] = (u8*)test_read_file(p, &obj_len[r]);
        CHECK(objs[r] && obj_len[r] > 0);
    }
    CHECKF(objs[0] && objs[1] && obj_len[0] == obj_len[1] && !memcmp(objs[0], objs[1], obj_len[0]),
           "objects differ across roots (%u / %u bytes)", obj_len[0], obj_len[1]);
    free(objs[0]);
    free(objs[1]);
}

TEST(test_args_key_root_only_in_paths, "args: root replaced in path options only, never in -D values") {
    // Include dirs (joined and separate) may differ by worktree root and still share a key...
    Digest a = key_of("clang-cl -c -IK:/w1/src /I K:/w1/inc -imsvcK:/w1/tp /FIK:/w1/pch.h -- K:/w1/a.cpp", "K:/w1");
    Digest b = key_of("clang-cl -c -IK:/w2/src /I K:/w2/inc -imsvcK:/w2/tp /FIK:/w2/pch.h -- K:/w2/a.cpp", "K:/w2");
    CHECK(digest_eq(a, b));
    // ...but a root inside a define ends up in the object as text: different worktrees, different keys.
    Digest c = key_of("clang-cl -c \"-DEXE=\\\"K:/w1/build/x.exe\\\"\" -- K:/w1/a.cpp", "K:/w1");
    Digest d = key_of("clang-cl -c \"-DEXE=\\\"K:/w2/build/x.exe\\\"\" -- K:/w2/a.cpp", "K:/w2");
    CHECK(!digest_eq(c, d));
    Digest e = key_of("clang-cl -c /D \"EXE=K:/w1/x\" -- K:/w1/a.cpp", "K:/w1");
    Digest f = key_of("clang-cl -c /D \"EXE=K:/w2/x\" -- K:/w2/a.cpp", "K:/w2");
    CHECK(!digest_eq(e, f));
}

TEST(test_args_security_flag_rejections, "args: /clang:-Xclang, sidecar/untracked, remap-conflicting, reserved paths") {
    const char* const bad[] = {
        // /clang:-Xclang bypass & cc1 plugin/sidecar flags
        "cl -c x.cpp /clang:-Xclang /clang:-include-pch /clang:-Xclang /clang:a.pch",
        "cl -c x.cpp -clang:-Xclang -clang:-include-pch",
        "cl -c x.cpp /clang:-Xclang /clang:-load /clang:-Xclang /clang:p.dll",
        "cl -c x.cpp -Xclang -load -Xclang p.dll",
        "cl -c x.cpp -Xclang -add-plugin -Xclang myplug",
        "cl -c x.cpp -Xclang -fplugin=p.dll",
        "cl -c x.cpp /clang:-Xclang /clang:-emit-llvm",
        "cl -c x.cpp /clang:-Xclang /clang:-emit-llvm-bc",
        "cl -c x.cpp /clang:-Xclang /clang:-dependency-file",
        "cl -c x.cpp /clang:-Xclang -load",                                 // unwrapped next arg
        // Untracked input & sidecar-writing flags (unwrapped and /clang: wrapped)
        "cl -c x.cpp -vfsoverlay v.yaml",
        "cl -c x.cpp /clang:-vfsoverlay /clang:v.yaml",
        "cl -c x.cpp -ivfsoverlay v.yaml",
        "cl -c x.cpp /clang:-ivfsoverlay=v.yaml",
        "cl -c x.cpp -include-pch a.pch",
        "cl -c x.cpp /clang:-include-pch /clang:a.pch",
        "cl -c x.cpp --config=my.cfg",
        "cl -c x.cpp /clang:--config=my.cfg",
        "cl -c x.cpp -fprofile-use=p.profdata",
        "cl -c x.cpp /clang:-fprofile-use=p.profdata",
        "cl -c x.cpp -fprofile-instr-use=p.profdata",
        "cl -c x.cpp -fprofile-sample-use=p.prof",
        "cl -c x.cpp -fsanitize-ignorelist=i.txt",
        "cl -c x.cpp -fsanitize-blacklist=b.txt",
        "cl -c x.cpp --coverage",
        "cl -c x.cpp /clang:--coverage",
        "cl -c x.cpp -ftest-coverage",
        "cl -c x.cpp -gsplit-dwarf",
        "cl -c x.cpp /clang:-gsplit-dwarf=single",
        "cl -c x.cpp -fsave-optimization-record",
        "cl -c x.cpp -foptimization-record-file=opt.yaml",
        "cl -c x.cpp -MJout.json",
        "cl -c x.cpp --serialize-diagnostics d.dia",
        "cl -c x.cpp -serialize-diagnostics d.dia",
        // Remap-conflicting flags anywhere in argv (including post-source)
        "cl -c x.cpp /Brepro-",
        "cl -c x.cpp -Brepro-",
        "cl -c x.cpp /clang:-Brepro-",
        "cl -c x.cpp -gcodeview-command-line",
        "cl -c x.cpp /clang:-gcodeview-command-line",
        "cl -c x.cpp -fdebug-compilation-dir=/tmp",
        "cl -c x.cpp /clang:-fdebug-compilation-dir=/tmp",
        "cl -c x.cpp -ffile-prefix-map=a=b",
        "cl -c x.cpp /clang:-ffile-prefix-map=a=b",
#ifdef _WIN32
        // Windows reserved device names in /Fo, /Fp, -MF
        "cl -c x.cpp /FoNUL",
        "cl -c x.cpp /FoCON.obj",
        "cl -c x.cpp /Fodir\\AUX\\x.obj",
        "cl -c x.cpp /Fo\\\\.\\NUL",
        "cl -c x.cpp /Yupch.h /FpNUL.pch",
        "cl -c x.cpp -clang:-MD -clang:-MFPRN.d",
        "cl -c x.cpp -clang:-MD -clang:-MFCOM1",
#else
        "cl -c x.cpp /Fo/dev/null",
        "cl -c x.cpp -clang:-MD -clang:-MF/dev/stdout",
#endif
    };
    for (const char* line : bad) {
        CcArgs a;
        CHECK(parse(&a, line));
        CHECKF(!a.cacheable && a.src_index == -1, "'%s' should not be cacheable (why='%s')", line, a.why);
        cc_free(&a);
    }

    // -D defines mentioning time macros set has_time_macro_define.
    const char* const time_defs[] = {
        "cl -c -DFOO=__DATE__ x.cpp",
        "cl -c /D BAR=__TIME__ x.cpp",
        "cl -c /clang:-DBAZ=__TIMESTAMP__ x.cpp",
        "cl -c /clang:-D /clang:QUX=__DATE__ x.cpp",
    };
    for (const char* line : time_defs) {
        CcArgs a;
        CHECK(parse(&a, line));
        CHECKF(a.cacheable && a.has_time_macro_define, "'%s' time macro define not detected", line);
        cc_free(&a);
    }

    // -MQ preserved in cc_run_cmdline, and root with '=' disables remap.
    CcArgs a;
    CHECK(parse(&a, "cl -c -clang:-MD -clang:-MFx.d -clang:-MQa$b.obj x.cpp"));
    CHECK(a.cacheable && a.dep_quote);
    Vec<char> cmd = {};
    RunSpec rs = {nullptr, nullptr, nullptr, np("K:\\a=b")};
    cc_run_cmdline(&a, &rs, &cmd);
    CHECKF(cmd.data && strstr(cmd.data, "-clang:-MQa$b.obj") && !strstr(cmd.data, "-ffile-prefix-map"), "%s",
           cmd.data ? cmd.data : "(null)");
    vec_free(&cmd);
    cc_free(&a);
}

TEST(test_args_bare_yu_does_not_normalize_next_arg, "args: bare /Yu /Yc /Fp do not treat next arg as path") {
    // Bare /Yu (#pragma hdrstop mode) followed by -DFOO=K:\wt1 must NOT normalize -DFOO across worktrees.
    Digest a = key_of("clang-cl -c /Yu -DFOO=K:\\wt1 /FpK:\\wt1\\x.pch -- K:\\wt1\\a.cpp", "K:\\wt1");
    Digest b = key_of("clang-cl -c /Yu -DFOO=K:\\wt2 /FpK:\\wt2\\x.pch -- K:\\wt2\\a.cpp", "K:\\wt2");
    CHECK(!digest_eq(a, b));
    Digest c = key_of("clang-cl -c /Yc -DFOO=K:\\wt1 /FpK:\\wt1\\x.pch -- K:\\wt1\\a.cpp", "K:\\wt1");
    Digest d = key_of("clang-cl -c /Yc -DFOO=K:\\wt2 /FpK:\\wt2\\x.pch -- K:\\wt2\\a.cpp", "K:\\wt2");
    CHECK(!digest_eq(c, d));
    Digest e = key_of("clang-cl -c /Fp -DFOO=K:\\wt1 -- K:\\wt1\\a.cpp", "K:\\wt1");
    Digest f = key_of("clang-cl -c /Fp -DFOO=K:\\wt2 -- K:\\wt2\\a.cpp", "K:\\wt2");
    CHECK(!digest_eq(e, f));
    // /Fp: with separate value STILL normalizes its value.
    Digest g = key_of("clang-cl -c /Yu /Fp: K:\\wt1\\x.pch -- K:\\wt1\\a.cpp", "K:\\wt1");
    Digest h = key_of("clang-cl -c /Yu /Fp: K:\\wt2\\x.pch -- K:\\wt2\\a.cpp", "K:\\wt2");
    CHECK(digest_eq(g, h));
}

TEST(test_args_rsp_hardening, "args: @rsp cycles, expansion bomb, encoding/NUL, \\\\\"\" tokenization") {
    char dir[sb::PATH_CAP], path[sb::PATH_CAP];
    test_temp_path8("rsp-sec", dir, sizeof(dir));
    CHECK(dir_create_all(dir));
    char err[256] = "";
    CcArgs a;

    // 1. Indirect cycle (a -> b -> a) caught immediately.
    snprintf(path, sizeof(path), "%s" SB_SEP "cyc_a.rsp", dir);
    CHECK(file_write_atomic(path, "@cyc_b.rsp", 10));
    snprintf(path, sizeof(path), "%s" SB_SEP "cyc_b.rsp", dir);
    CHECK(file_write_atomic(path, "@cyc_a.rsp", 10));
    const char* cyc[] = {CL, "@cyc_a.rsp"};
    CHECK(!cc_parse(&a, 2, cyc, dir, err, sizeof(err)));
    CHECKF(strstr(err, "cycle"), "%s", err);
    cc_free(&a);

    // 2. Expansion bomb: DAG of 6 levels with 2x fanout = 2^6 - 1 = 63 + root = 64; 7 levels > 64 files cap!
    for (int lv = 0; lv < 7; lv++) {
        char body[64];
        snprintf(path, sizeof(path), "%s" SB_SEP "bomb%d.rsp", dir, lv);
        if (lv < 6) snprintf(body, sizeof(body), "@bomb%d.rsp @bomb%d.rsp", lv + 1, lv + 1);
        else snprintf(body, sizeof(body), "/DA=1");
        CHECK(file_write_atomic(path, body, (u32)strlen(body)));
    }
    const char* bomb[] = {CL, "-c", "@bomb0.rsp", "x.cpp"};
    err[0] = 0;
    CHECK(!cc_parse(&a, 4, bomb, dir, err, sizeof(err)));
    CHECKF(strstr(err, "too many response files"), "%s", err);
    cc_free(&a);

    // 3. Embedded NUL in UTF-8 rsp rejected.
    const char nul_u8[] = {'-', 'c', ' ', 'x', '.', 'c', 'p', 'p', '\0', '/', 'E'};
    snprintf(path, sizeof(path), "%s" SB_SEP "nul8.rsp", dir);
    CHECK(file_write_atomic(path, nul_u8, sizeof(nul_u8)));
    const char* av_nul8[] = {CL, "@nul8.rsp"};
    CHECK(!cc_parse(&a, 2, av_nul8, dir, err, sizeof(err)));
    CHECKF(strstr(err, "NUL"), "%s", err);
    cc_free(&a);

    // 4. UTF-16 BE BOM rejected.
    const u8 u16be[] = {0xFE, 0xFF, 0x00, '-', 0x00, 'c'};
    snprintf(path, sizeof(path), "%s" SB_SEP "u16be.rsp", dir);
    CHECK(file_write_atomic(path, u16be, sizeof(u16be)));
    const char* av_be[] = {CL, "@u16be.rsp"};
    CHECK(!cc_parse(&a, 2, av_be, dir, err, sizeof(err)));
    CHECKF(strstr(err, "UTF-16 BE"), "%s", err);
    cc_free(&a);

    // 5. Odd-length UTF-16 LE rejected.
    const u8 u16odd[] = {0xFF, 0xFE, '-', 0x00, 'c'};
    snprintf(path, sizeof(path), "%s" SB_SEP "u16odd.rsp", dir);
    CHECK(file_write_atomic(path, u16odd, sizeof(u16odd)));
    const char* av_odd[] = {CL, "@u16odd.rsp"};
    CHECK(!cc_parse(&a, 2, av_odd, dir, err, sizeof(err)));
    CHECKF(strstr(err, "odd"), "%s", err);
    cc_free(&a);

    // 6. Embedded U+0000 in UTF-16 LE rejected.
    const u8 u16nul[] = {0xFF, 0xFE, '-', 0x00, 'c', 0x00, 0x00, 0x00, 'x', 0x00};
    snprintf(path, sizeof(path), "%s" SB_SEP "u16nul.rsp", dir);
    CHECK(file_write_atomic(path, u16nul, sizeof(u16nul)));
    const char* av_u16nul[] = {CL, "@u16nul.rsp"};
    CHECK(!cc_parse(&a, 2, av_u16nul, dir, err, sizeof(err)));
    CHECKF(strstr(err, "NUL"), "%s", err);
    cc_free(&a);

    // 7. Device & network paths rejected for @rsp.
    const char* av_dev[] = {CL, "@" DEVICE_PATH};
    CHECK(!cc_parse(&a, 2, av_dev, dir, err, sizeof(err)));
    cc_free(&a);
    const char* av_unc[] = {CL, "@" NETWORK_PATH};
    CHECK(!cc_parse(&a, 2, av_unc, dir, err, sizeof(err)));
    cc_free(&a);

    // 8. \\"" inside quotes toggles quoting directly (matches MSVC/clang rsp tokenization).
    const char qtext[] = "\"/DA=a\\\\\"\"b\" -c x.cpp";
    snprintf(path, sizeof(path), "%s" SB_SEP "quotes.rsp", dir);
    CHECK(file_write_atomic(path, qtext, (u32)strlen(qtext)));
    const char* av_q[] = {CL, "@quotes.rsp"};
    CHECKF(cc_parse(&a, 2, av_q, dir, err, sizeof(err)), "%s", err);
    CHECKF(a.argv.count == 4 && !strcmp(a.argv.data[1], "/DA=a\\b") && !strcmp(a.argv.data[2], "-c") &&
               !strcmp(a.argv.data[3], "x.cpp"),
           "got %u: '%s'", a.argv.count, a.argv.count > 1 ? a.argv.data[1] : "");
    cc_free(&a);
}

TEST(test_depfile_escaped_colon_target, "args: depfile escaped colon in target does not switch to deps") {
    Vec<char*> deps = {};
    // "a\:" has an escaped trailing colon, so "b:" is still a target, and only "c.h" is a dependency.
    CHECK(depfile_parse("a\\: b: c.h\n", 11, &deps));
    CHECKF(deps.count == 1 && !strcmp(deps.data[0], "c.h"), "count=%u first='%s'", deps.count,
           deps.count ? deps.data[0] : "");
    str_list_free(&deps);

    // Only an escaped colon with no unescaped rule colon is malformed.
    CHECK(!depfile_parse("a\\: b.h\n", 8, &deps));
    CHECK(deps.count == 0);
}
