// simpbuild cc: CLI entry point for the compiler launcher (DESIGN.md §2, §3).
#include "cmd/cmd.h"
#include "cmd/cmd_util.h"
#include "cc/args.h"
#include <stdlib.h>
#include <string.h>

namespace sb {

int cmd_cc(int argc, char** argv) {
    const char* root_opt = nullptr;
    bool prewarm = false;
    int i = 0;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else if (strncmp(argv[i], "--root=", 7) == 0) {
            root_opt = argv[i] + 7;
        } else if (strcmp(argv[i], "--prewarm") == 0) {
            prewarm = true;
        } else {
            break;
        }
    }
    if (i >= argc) {
        err_printf("usage: simpbuild cc [--root=<dir>] [--prewarm] [--] <compiler> <args...>\n");
        return 2;
    }

    Vec<char> raw = {};
    cmd_command_tail(argc, argv, i, &raw);
    if (!raw.data) return 2;

    CcExecReq req = {};
    req.root_opt = root_opt;
    req.argc = argc - i;
    req.argv = argv + i;
    req.raw_cmdline = raw.data;
    req.prewarm = prewarm;
    int code = cc_exec(nullptr, &req, nullptr);
    vec_free(&raw);
    return code;
}

}   // namespace sb
