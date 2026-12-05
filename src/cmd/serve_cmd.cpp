// simpbuild serve [--detach | --stop | --status]: the compile-on-save daemon (DESIGN.md §9.3, src/serve).
#include "cmd/cmd.h"
#include "cache/store.h"
#include "serve/serve.h"
#include "zc/str.h"
#include <windows.h>

namespace sb {

int cmd_serve(int argc, char** argv) {
    const char* mode = argc == 1 ? argv[0] : nullptr;
    if (argc > 1 || (mode && strcmp(mode, "--detach") != 0 && strcmp(mode, "--stop") != 0 &&
                     strcmp(mode, "--status") != 0)) {
        err_printf("usage: simpbuild serve [--detach | --stop | --status]\n");
        return 2;
    }
    Store s;
    char err[512];
    if (!store_open(&s, nullptr, err, sizeof(err))) {
        err_printf("simpbuild: cache: %s\n", err);
        return 1;
    }
    wchar_t wself[PATH_CAP];
    char self[PATH_CAP];
    DWORD n = GetModuleFileNameW(nullptr, wself, ARRAY_COUNT(wself));
    if (n == 0 || n >= ARRAY_COUNT(wself) || !utf8_from_wide(self, sizeof(self), wself)) {
        err_printf("simpbuild: can't find my own exe\n");
        return 1;
    }

    if (!mode) return serve_run(s.dir, self);
    if (strcmp(mode, "--stop") == 0) {
        if (serve_stop(s.dir)) {
            err_printf("simpbuild serve: stopped\n");
            return 0;
        }
        err_printf("simpbuild serve: not running\n");
        return 1;
    }
    if (strcmp(mode, "--status") == 0) {
        Vec<char> text = {};
        bool ok = serve_status(s.dir, &text);
        if (ok && text.count) {
            Vec<char> clean = {};
            if (vec_append_sanitized(&clean, text.data, text.count)) out_write(clean.data, clean.count);
            vec_free(&clean);
        }
        vec_free(&text);
        if (!ok) {
            err_printf("simpbuild serve: not running (cache %s)\n", s.dir);
            return 1;
        }
        return 0;
    }
    if (serve_detach(s.dir, self)) {
        err_printf("simpbuild serve: running (cache %s)\n", s.dir);
        return 0;
    }
    err_printf("simpbuild serve: couldn't start\n");
    return 1;
}

}   // namespace sb
