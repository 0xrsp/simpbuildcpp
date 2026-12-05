// simpbuild entry point: UTF-8 argv (CommandLineToArgvW rules, so the raw-tail helpers split the same way) and
// command dispatch.
#include "cmd/cmd.h"
#include "cmd/cmd_util.h"
#include "os/os.h"
#include "zc/harden.h"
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

bool cmd_env_vec(const char* name, Vec<char>* out, bool* is_set) {
    if (is_set) *is_set = false;
    wchar_t wname[128];
    if (!wide_from_utf8(wname, ARRAY_COUNT(wname), name)) return false;
    SetLastError(0);
    DWORD n = GetEnvironmentVariableW(wname, nullptr, 0);
    if (n == 0) {
        if (GetLastError() == ERROR_ENVVAR_NOT_FOUND) return true;
        if (is_set) *is_set = true;
        return vec_append(out, "", 0);
    }
    if (n > 1024 * 1024) return false;
    wchar_t* wbuf = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!wbuf) return false;
    DWORD got = GetEnvironmentVariableW(wname, wbuf, n);
    if (got == 0 || got >= n) {
        free(wbuf);
        return false;
    }
    char* u = utf8_dup(wbuf);
    free(wbuf);
    if (!u) return false;
    bool ok = vec_append_str(out, u);
    free(u);
    if (ok && is_set) *is_set = true;
    return ok;
}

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
        static const char v[] = "simpbuild 0.2.0\n";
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
    harden_dll_search();
    harden_process(HARDEN_DEFAULT);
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
        if (wargv[i][0] == 0) {
            argv[i] = (char*)calloc(1, 1);
        } else {
            argv[i] = utf8_dup(wargv[i]);
        }
        if (!argv[i]) {
            err_printf("simpbuild: invalid UTF-16 argument or out of memory\n");
            return 2;
        }
    }
    LocalFree(wargv);
    g_cmdline = utf8_dup(wcl);
    return dispatch(argc, argv);
}
