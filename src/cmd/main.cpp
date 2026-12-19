// simpbuild entry point: UTF-8 argv (CommandLineToArgvW rules, so the raw-tail helpers split the same way) and
// command dispatch.
#include "cmd/cmd.h"
#include "cmd/cmd_util.h"
#include "os/os.h"
#include "zc/harden.h"
#include "zc/str.h"
#include <stdlib.h>

namespace sb {

const char* g_cmdline = nullptr;

void cmd_command_tail(int argc, char** argv, int first, Vec<char>* out) {
    if (first > argc) first = argc;
    if (g_cmdline) {
        // argv starts after the command name: the exe and the command come first in the full line.
        const char* tail = cmdline_tail(g_cmdline, 2 + (u32)first);
        if (cmdline_tail_matches(tail, argc - first, argv + first)) {
            vec_append_str(out, tail);
            return;
        }
    }
    cmdline_from_argv(out, argc - first, argv + first);
}

bool cmd_env_vec(const char* name, Vec<char>* out, bool* is_set) { return env_read(name, out, is_set); }

bool cmd_env(const char* name, char* out, u32 cap) {
    out[0] = 0;
    Vec<char> v = {};
    bool is_set = false;
    bool ok = cmd_env_vec(name, &v, &is_set);
    if (!ok || !is_set) {
        vec_free(&v);
        return false;
    }
    if (v.count >= cap) {
        vec_free(&v);
        return false;
    }
    if (v.count) memcpy(out, v.data, v.count);
    out[v.count] = 0;
    vec_free(&v);
    return true;
}

bool cmd_env_flag(const char* name) {
    Vec<char> v = {};
    bool is_set = false;
    bool ok = cmd_env_vec(name, &v, &is_set);
    bool on = ok && is_set && v.count > 0 && strcmp(v.data, "0") != 0;
    vec_free(&v);
    return on;
}

static const char USAGE[] =
    "usage: simpbuild <command> [args]\n"
    "\n"
    "  cc [--root=<dir>] <compiler> <args...>   compile through the cache (CMAKE_<LANG>_COMPILER_LAUNCHER)\n"
    "  run [--] <command...>                    run a command under a job slot (RULE_LAUNCH_LINK)\n"
    "  stats                                    cache size, hits / misses, time saved\n"
    "  clear                                    delete every cached object and manifest\n"
    "  trim [--max-size <size>]                 shrink the cache to <size> (default: the size limit)\n"
    "  config                                   cache dir, limits, root of the cwd, toolchain\n"
    "  build [-f <sb>] [-c <config>] [targets]  build a project from its manifest (replaces CMake + Ninja)\n"
    "  version                                  print the version\n"
    "  help                                     this text\n"
    "\n"
    "environment: SIMPBUILD_DIR, SIMPBUILD_MAX_SIZE, SIMPBUILD_JOBS, SIMPBUILD_SLOT_NAME, SIMPBUILD_ROOT,\n"
    "             SIMPBUILD_REMAP=0, SIMPBUILD_DISABLE=1 (see README.md)\n";

static int dispatch(int argc, char** argv) {
    if (argc < 2) {
        err_write(USAGE, (u32)strlen(USAGE));
        return 2;
    }
    const char* c = argv[1];
    int n = argc - 2;
    char** a = argv + 2;
    if (strcmp(c, "cc") == 0) return cmd_cc(n, a);
    if (strcmp(c, "run") == 0) return cmd_run(n, a);
    if (strcmp(c, "stats") == 0) return cmd_stats(n, a);
    if (strcmp(c, "clear") == 0) return cmd_clear(n, a);
    if (strcmp(c, "trim") == 0) return cmd_trim(n, a);
    if (strcmp(c, "config") == 0) return cmd_config(n, a);
    if (strcmp(c, "build") == 0) return cmd_build(n, a);
    if (strcmp(c, "version") == 0 || strcmp(c, "--version") == 0) {
        static const char v[] = "simpbuild 0.3.1\n";
        out_write(v, sizeof(v) - 1);
        return 0;
    }
    if (strcmp(c, "help") == 0 || strcmp(c, "--help") == 0 || strcmp(c, "-h") == 0 || strcmp(c, "/?") == 0) {
        out_write(USAGE, (u32)strlen(USAGE));
        return 0;
    }
    err_printf("simpbuild: unknown command '%s'\n\n", c);
    err_write(USAGE, (u32)strlen(USAGE));
    return 2;
}

}   // namespace sb

#ifdef _WIN32

int wmain(int, wchar_t**) {
    using namespace sb;
    harden_dll_search();
    harden_process(HARDEN_DEFAULT);
    int argc = 0;
    char** argv = nullptr;
    char* cmdline = nullptr;
    const char* err = args_get(&argc, &argv, &cmdline);
    if (err) {
        err_printf("simpbuild: %s\n", err);
        return 2;
    }
    g_cmdline = cmdline;
    return dispatch(argc, argv);
}

#else

int main(int argc, char** argv) {
    harden_process(HARDEN_DEFAULT);
    return sb::dispatch(argc, argv);
}

#endif
