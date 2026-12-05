#pragma once
// simpbuild serve (DESIGN.md §9.3): the compile-on-save daemon and the client side `simpbuild cc` uses.
#include "sb/base.h"

namespace sb {

// Pipe name for this user + cache dir: \\.\pipe\simpbuild-<user>-<16 hex of H(cache dir lower-cased)>.
void serve_pipe_name(const char* cache_dir, char* out, u32 cap);

struct CompileRecord {
    const char* cwd;            // absolute
    const char* root;           // absolute, or null / "" (no remap): such records are kept but never watched
    const char* obj;            // the object path as the command gives it (identifies the record with cwd)
    int argc;                   // the compiler command: argv[0] = compiler (what follows `simpbuild cc [--root=..]`)
    const char* const* argv;
    u32 dep_count;              // dependencies (absolute paths), the source included
    const char* const* deps;
};
// Client: sends the record to the daemon when one runs (connect timeout ~50 ms; silently nothing otherwise).
void serve_record(const char* cache_dir, const CompileRecord* r);

// Daemon entry points (cmd_serve parses the command line).
int serve_run(const char* cache_dir, const char* self_exe);         // foreground; returns at --stop / Ctrl-C
bool serve_detach(const char* cache_dir, const char* self_exe);     // start one detached (no-op if running)
bool serve_stop(const char* cache_dir);                             // ask a running one to exit; false if none
bool serve_status(const char* cache_dir, Vec<char>* text);          // false if none runs; text = records, roots,
                                                                    // prewarms done / running / queued

}   // namespace sb
