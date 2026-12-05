// simpbuild build (DESIGN.md §10.1): read the manifest, lower it to a graph, run what is out of date.
#include "cmd/cmd.h"
#include "build/exec.h"
#include "build/manifest.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

static const char BUILD_USAGE[] =
    "usage: simpbuild build [options] [targets...]\n"
    "\n"
    "  -f <manifest>      default simpbuild.sb in the current directory\n"
    "  -S <source root>   default: the manifest's directory\n"
    "  -B <build dir>     default <source root>\\build\\sb-<config>\n"
    "  -c <config>        debug (default), release or a manifest config\n"
    "  -j <N>             parallel commands (default: job slots + 2)\n"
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
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            out_write(BUILD_USAGE, (u32)strlen(BUILD_USAGE));
            vec_free(&names);
            return 0;
        } else if (a[1] == 'f' || a[1] == 'S' || a[1] == 'B' || a[1] == 'c' || a[1] == 'j') {
            v = opt_value(argc, argv, &i, 2);
            if (!v || !v[0]) {
                vec_free(&names);
                return usage_error("simpbuild: %s needs a value\n", a);
            }
            if (a[1] == 'f') file = v;
            if (a[1] == 'S') src = v;
            if (a[1] == 'B') bdir = v;
            if (a[1] == 'c') config = v;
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

    char cwd[PATH_CAP], file_abs[PATH_CAP], src_abs[PATH_CAP] = "", bdir_abs[PATH_CAP] = "", clang[PATH_CAP];
    if (!cwd_get(cwd, sizeof(cwd))) {
        err_printf("simpbuild: can't read the current directory\n");
        vec_free(&names);
        return 1;
    }
    path_absolute(file, cwd, file_abs, sizeof(file_abs));
    if (src) path_absolute(src, cwd, src_abs, sizeof(src_abs));
    if (bdir) path_absolute(bdir, cwd, bdir_abs, sizeof(bdir_abs));
    if (!file_abs[0] || (src && !src_abs[0]) || (bdir && !bdir_abs[0])) {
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
    if (!find_program("clang-cl", clang, sizeof(clang))) {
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

        wchar_t wself[PATH_CAP];
        char self[PATH_CAP];
        DWORD wn = GetModuleFileNameW(nullptr, wself, PATH_CAP);
        if (wn == 0 || wn >= PATH_CAP || !utf8_from_wide(self, sizeof(self), wself)) {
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
