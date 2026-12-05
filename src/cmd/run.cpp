// simpbuild run [--] <command...>: any command under one job slot (DESIGN.md §6; CMake RULE_LAUNCH_LINK).
#include "cmd/cmd.h"
#include "cmd/cmd_util.h"
#include "cache/store.h"
#include "os/os.h"

namespace sb {

int cmd_run(int argc, char** argv) {
    u64 t0 = now_ms();
    int first = (argc > 0 && strcmp(argv[0], "--") == 0) ? 1 : 0;
    if (first >= argc) {
        err_printf("usage: simpbuild run [--] <command...>\n");
        return 2;
    }
    Vec<char> cmdline = {};
    cmd_command_tail(argc, argv, first, &cmdline);
    if (!cmdline.data) return 2;

    i32 code = 1;
    char err[512] = "";
    bool ok;
    if (cmd_env_flag("SIMPBUILD_DISABLE")) {
        ok = run_inherit(cmdline.data, nullptr, &code, err, sizeof(err));
        if (!ok) err_printf("simpbuild: can't run %s: %s\n", argv[first], err);
        vec_free(&cmdline);
        return ok ? code : 1;
    }

    Slot slot = {};
    slot_acquire(&slot);
    ok = run_inherit(cmdline.data, nullptr, &code, err, sizeof(err));
    slot_release(&slot);
    vec_free(&cmdline);
    if (!ok) {
        err_printf("simpbuild: can't run %s: %s\n", argv[first], err);
        code = 1;
    }

    Store store;
    char serr[256];
    if (store_open(&store, nullptr, serr, sizeof(serr))) {
        const char* prog = argv[first];
        for (const char* p = prog; *p; p++)
            if (is_sep(*p)) prog = p + 1;
        u64 d = now_ms() - t0;
        store_log(&store, ok ? EV_RUN : EV_ERROR, d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)d, ok ? prog : err);
    }
    return code;
}

}   // namespace sb
