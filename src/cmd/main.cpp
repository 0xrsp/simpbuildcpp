// simpbuild entry point: UTF-8 argv (CommandLineToArgvW rules, so the raw-tail helpers split the same way) and
// command dispatch.
#include "cmd/cmd.h"
#include "cmd/cmd_util.h"
#include "os/os.h"
#include "zc/str.h"
#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>

#pragma comment(lib, "shell32.lib")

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

bool cmd_env(const char* name, char* out, u32 cap) {
    out[0] = 0;
    wchar_t wname[128];
    if (!wide_from_utf8(wname, ARRAY_COUNT(wname), name)) return false;
    wchar_t buf[4096];
    SetLastError(0);
    DWORD n = GetEnvironmentVariableW(wname, buf, ARRAY_COUNT(buf));
    if (n == 0) return GetLastError() != ERROR_ENVVAR_NOT_FOUND;    // set but empty
    if (n >= ARRAY_COUNT(buf)) return false;                       // too long for us: treated as unset
    return utf8_from_wide(out, cap, buf) > 0;
}

bool cmd_env_flag(const char* name) {
    char v[64];
    return cmd_env(name, v, sizeof(v)) && v[0] && strcmp(v, "0") != 0;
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
    "  serve [--detach|--stop|--status]         compile-on-save daemon (warms the cache while you edit)\n"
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
    if (strcmp(c, "serve") == 0) return cmd_serve(n, a);
    if (strcmp(c, "build") == 0) return cmd_build(n, a);
    if (strcmp(c, "version") == 0 || strcmp(c, "--version") == 0) {
        static const char v[] = "simpbuild 0.1.0\n";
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

int wmain(int, wchar_t**) {
    using namespace sb;
    const wchar_t* wcl = GetCommandLineW();
    int argc = 0;
    wchar_t** wargv = CommandLineToArgvW(wcl, &argc);
    if (!wargv || argc < 1) {
        err_printf("simpbuild: can't read the command line\n");
        return 2;
    }
    char** argv = (char**)calloc((size_t)argc + 1, sizeof(char*));
    if (!argv) return 2;
    for (int i = 0; i < argc; i++) {
        argv[i] = utf8_dup(wargv[i]);
        if (!argv[i]) argv[i] = (char*)calloc(1, 1);     // an empty argument (utf8_dup fails on "")
        if (!argv[i]) return 2;
    }
    LocalFree(wargv);
    g_cmdline = utf8_dup(wcl);
    return dispatch(argc, argv);
}
