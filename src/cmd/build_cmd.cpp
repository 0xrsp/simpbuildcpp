// simpbuild build (DESIGN.md §10.1): read the manifest, lower it to a graph, run what is out of date.
#include "cmd/cmd.h"
#include "build/exec.h"
#include "build/manifest.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

#ifdef _WIN32
constexpr bool HOST_LINUX = false;
#else
constexpr bool HOST_LINUX = true;
#endif

#define NDK_BIN "toolchains" SB_SEP "llvm" SB_SEP "prebuilt" SB_SEP
#ifdef _WIN32
#define NDK_CLANG NDK_BIN "windows-x86_64" SB_SEP "bin" SB_SEP "clang.exe"
#elif defined(__APPLE__)
#define NDK_CLANG NDK_BIN "darwin-x86_64" SB_SEP "bin" SB_SEP "clang"          // for both of Apple's processors
#else
#define NDK_CLANG NDK_BIN "linux-x86_64" SB_SEP "bin" SB_SEP "clang"
#endif

static const char BUILD_USAGE[] =
    "usage: simpbuild build [options] [targets...]\n"
    "\n"
    "  -f <manifest>      default simpbuild.sb in the current directory\n"
    "  -S <source root>   default: the manifest's directory\n"
    "  -B <build dir>     default <source root>" SB_SEP "build" SB_SEP "sb-[<target>-]<config>\n"
    "  -c <config>        debug (default), release or a manifest config\n"
    "  -t, --target <t>   target (default: this machine's; e.g. linux-x64, linux-x64-musl,\n"
    "                     linux-arm64, x86_64-linux-gnu, android-arm64, android-x64,\n"
    "                     macos-arm64, macos-x64)\n"
    "  --sysroot <dir>    Linux sysroot directory, or macOS SDK (or env SIMPBUILD_SYSROOT)\n"
    "  -j <N>             parallel commands (default: job slots)\n"
    "  -k                 keep going after failures\n"
    "  -v                 print command lines\n"
    "  -n                 dry run: print what would run\n"
    "  --no-cache         compile without the cache (still under job slots)\n"
    "  --clean            delete every output and the build log, then stop\n"
    "  --compdb           write compile_commands.json, then stop\n";

static int usage_error(const char* fmt, const char* arg) {
    err_printf(fmt, arg);
    err_write(BUILD_USAGE, (u32)strlen(BUILD_USAGE));
    return 2;
}

// Value of an option given as "-x value" or "-xvalue"; null (usage printed) when missing.
static const char* opt_value(int argc, char** argv, int* i, u32 name_len) {
    const char* a = argv[*i];
    if (a[name_len]) return a + name_len;
    if (*i + 1 >= argc) return nullptr;
    return argv[++*i];
}

int cmd_build(int argc, char** argv) {
    const u64 t0 = now_ms();
    const char* file = "simpbuild.sb";
    const char* src = nullptr;
    const char* bdir = nullptr;
    const char* config = "debug";
    const char* target = nullptr;
    const char* sysroot = nullptr;
    u32 jobs = 0;
    bool keep_going = false, verbose = false, dry_run = false, no_cache = false, clean = false, compdb = false;
    Vec<const char*> names = {};
    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (a[0] != '-' || !a[1]) {
            vec_push(&names, a);
            continue;
        }
        if (strcmp(a, "--") == 0) {
            for (i++; i < argc; i++) vec_push(&names, (const char*)argv[i]);
            break;
        }
        const char* v = nullptr;
        if (strcmp(a, "-k") == 0) {
            keep_going = true;
        } else if (strcmp(a, "-v") == 0) {
            verbose = true;
        } else if (strcmp(a, "-n") == 0) {
            dry_run = true;
        } else if (strcmp(a, "--no-cache") == 0) {
            no_cache = true;
        } else if (strcmp(a, "--clean") == 0) {
            clean = true;
        } else if (strcmp(a, "--compdb") == 0) {
            compdb = true;
        } else if (strcmp(a, "--target") == 0) {
            if (i + 1 >= argc || !argv[i + 1][0]) {
                vec_free(&names);
                return usage_error("simpbuild: %s needs a value\n", a);
            }
            target = argv[++i];
        } else if (str_starts_with(a, "--target=")) {
            target = a + 9;
            if (!target[0]) {
                vec_free(&names);
                return usage_error("simpbuild: %s needs a value\n", "--target");
            }
        } else if (strcmp(a, "--sysroot") == 0) {
            if (i + 1 >= argc || !argv[i + 1][0]) {
                vec_free(&names);
                return usage_error("simpbuild: %s needs a value\n", a);
            }
            sysroot = argv[++i];
        } else if (str_starts_with(a, "--sysroot=")) {
            sysroot = a + 10;
            if (!sysroot[0]) {
                vec_free(&names);
                return usage_error("simpbuild: %s needs a value\n", "--sysroot");
            }
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            out_write(BUILD_USAGE, (u32)strlen(BUILD_USAGE));
            vec_free(&names);
            return 0;
        } else if (a[1] == 'f' || a[1] == 'S' || a[1] == 'B' || a[1] == 'c' || a[1] == 'j' || a[1] == 't') {
            v = opt_value(argc, argv, &i, 2);
            if (!v || !v[0]) {
                vec_free(&names);
                return usage_error("simpbuild: %s needs a value\n", a);
            }
            if (a[1] == 'f') file = v;
            if (a[1] == 'S') src = v;
            if (a[1] == 'B') bdir = v;
            if (a[1] == 'c') config = v;
            if (a[1] == 't') target = v;
            if (a[1] == 'j') {
                char* end = nullptr;
                unsigned long n = strtoul(v, &end, 10);
                if (!end || *end || n > 1000) {
                    vec_free(&names);
                    return usage_error("simpbuild: bad -j value '%s'\n", v);
                }
                jobs = (u32)n;
            }
        } else {
            vec_free(&names);
            return usage_error("simpbuild: unknown option '%s'\n", a);
        }
    }

    char cwd[PATH_CAP], file_abs[PATH_CAP], src_abs[PATH_CAP] = "", bdir_abs[PATH_CAP] = "",
         sysroot_abs[PATH_CAP] = "", env_sysroot[PATH_CAP] = "", clang[PATH_CAP];
    if (!cwd_get(cwd, sizeof(cwd))) {
        err_printf("simpbuild: can't read the current directory\n");
        vec_free(&names);
        return 1;
    }
    const bool wants_windows = target && (str_ieq(target, "windows") || str_ieq(target, "windows-x64") ||
                                          str_ieq(target, "win64") || str_ieq(target, "x86_64-pc-windows-msvc") ||
                                          str_ieq(target, "x86_64-windows-msvc"));
    const bool wants_linux = target && target[0] ? !wants_windows : HOST_LINUX;
    if (HOST_LINUX && wants_windows) {
        err_printf("simpbuild: programs for Windows can only be built on Windows\n");
        vec_free(&names);
        return 1;
    }
    const bool wants_android = target && manifest_target_is_android(target);     // its NDK has the sysroot
    if (!sysroot && wants_linux && !wants_android && env_get("SIMPBUILD_SYSROOT", env_sysroot, sizeof(env_sysroot)) && env_sysroot[0])
        sysroot = env_sysroot;
    path_absolute(file, cwd, file_abs, sizeof(file_abs));
    if (src) path_absolute(src, cwd, src_abs, sizeof(src_abs));
    if (bdir) path_absolute(bdir, cwd, bdir_abs, sizeof(bdir_abs));
    if (sysroot) path_absolute(sysroot, cwd, sysroot_abs, sizeof(sysroot_abs));
    if (!file_abs[0] || (src && !src_abs[0]) || (bdir && !bdir_abs[0]) || (sysroot && !sysroot_abs[0])) {
        err_printf("simpbuild: path too long\n");
        vec_free(&names);
        return 1;
    }
    if (bdir) {
        char eff_src[PATH_CAP];
        if (src)
            str_copy(eff_src, sizeof(eff_src), src_abs);
        else
            path_dir_of(eff_src, sizeof(eff_src), file_abs);
        if (eff_src[0] && path_under(eff_src, bdir_abs, nullptr)) {
            err_printf("simpbuild: build dir (%s) must not be equal to or an ancestor of the source root (%s)\n",
                       bdir_abs, eff_src);
            vec_free(&names);
            return 1;
        }
    }
    if (wants_android) {
        char ndk[PATH_CAP], ndk_abs[PATH_CAP] = "";
        if (!env_get("ANDROID_NDK_HOME", ndk, sizeof(ndk)) || !ndk[0]) {
            err_printf("simpbuild: building for Android needs ANDROID_NDK_HOME, the folder of the Android NDK\n");
            vec_free(&names);
            return 1;
        }
        path_absolute(ndk, cwd, ndk_abs, sizeof(ndk_abs));
        if (!ndk_abs[0] || !path_join(clang, sizeof(clang), ndk_abs, NDK_CLANG) || !path_is_file(clang)) {
            err_printf("simpbuild: ANDROID_NDK_HOME (%s) has no " NDK_CLANG "\n", ndk);
            vec_free(&names);
            return 1;
        }
    } else if (wants_linux) {
        if (!find_program("clang", clang, sizeof(clang))) {
            err_printf("simpbuild: clang not found on PATH\n");
            vec_free(&names);
            return 1;
        }
    } else if (!find_program("clang-cl", clang, sizeof(clang))) {
        err_printf("simpbuild: clang-cl not found on PATH\n");
        vec_free(&names);
        return 1;
    }

    Graph g;
    graph_init(&g);
    ManifestOpts mo = {};
    mo.file = file_abs;
    mo.source_root = src ? src_abs : nullptr;
    mo.build_dir = bdir ? bdir_abs : nullptr;
    mo.config = config;
    mo.clang_cl = clang;
    mo.target = target;
    mo.sysroot = sysroot ? sysroot_abs : nullptr;
    char err[2048] = "";
    int code = 0;
    Vec<u32> targets = {};
    do {
        if (!manifest_load(&mo, &g, err, sizeof(err)) || !graph_check(&g, err, sizeof(err))) {
            err_printf("simpbuild: %s\n", err);
            code = 1;
            break;
        }
        // Targets: manifest target names, else an output path (relative to the cwd).
        for (u32 i = 0; i < names.count && code == 0; i++) {
            i32 n = graph_find_target(&g, names.data[i]);
            if (n < 0) {
                char p[PATH_CAP];
                path_absolute(names.data[i], cwd, p, sizeof(p));
                const u32 before = g.nodes.count;
                if (p[0]) {
                    u32 id = graph_node(&g, p);
                    if (id != ~0u && g.nodes.count == before && g.nodes.data[id].producer >= 0) n = (i32)id;
                }
            }
            if (n < 0) {
                Vec<char> known = {};
                vec_append(&known, "", 0);
                for (u32 k = 0; k < g.target_names.count; k++) {
                    vec_append_str(&known, k ? ", " : "");
                    vec_append_str(&known, g.target_names.data[k]);
                }
                err_printf("simpbuild: unknown target '%s' (targets: %s)\n", names.data[i],
                           known.count ? known.data : "none");
                vec_free(&known);
                code = 1;
                break;
            }
            vec_push(&targets, (u32)n);
        }
        if (code) break;

        if (clean) {
            if (!exec_clean(&g, err, sizeof(err))) {
                err_printf("simpbuild: %s\n", err);
                code = 1;
            } else {
                char msg[PATH_CAP + 32];
                int k = snprintf(msg, sizeof(msg), "simpbuild: cleaned %s\n", g.build_dir);
                out_write(msg, k > 0 ? (u32)k : 0);
            }
            break;
        }
        if (compdb) {
            if (!exec_compdb(&g, err, sizeof(err))) {
                err_printf("simpbuild: %s\n", err);
                code = 1;
            }
            break;
        }

        char self[PATH_CAP];
        if (!exe_path(self, sizeof(self))) {
            err_printf("simpbuild: can't find its own exe\n");
            code = 1;
            break;
        }
        ExecOpts eo = {};
        eo.self_exe = self;
        eo.jobs = jobs;
        eo.keep_going = keep_going;
        eo.no_cache = no_cache;
        eo.verbose = verbose;
        eo.dry_run = dry_run;
        eo.targets = names.count ? targets.data : nullptr;
        eo.target_count = targets.count;
        ExecResult r = {};
        bool ok = exec_build(&g, &eo, &r, err, sizeof(err));
        if (err[0]) err_printf("simpbuild: %s\n", err);
        if (r.total && !dry_run) {
            const u64 ms = now_ms() - t0;
            char msg[256];
            int k = snprintf(msg, sizeof(msg), "simpbuild: %u of %u commands run, %u failed%s, %llu.%02llu s\n", r.ran,
                             r.total, r.failed, r.interrupted ? ", interrupted" : "",
                             (unsigned long long)(ms / 1000), (unsigned long long)(ms % 1000 / 10));
            out_write(msg, k > 0 ? (u32)k : 0);
        }
        code = ok ? 0 : 1;
    } while (false);
    vec_free(&targets);
    vec_free(&names);
    graph_free(&g);
    return code;
}

}   // namespace sb
