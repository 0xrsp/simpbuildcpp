#pragma once
// Running a graph (DESIGN.md §10.5): dirty checking against the log, parallel scheduling, output.
#include "build/graph.h"

namespace sb {

struct ExecOpts {
    const char* self_exe;       // simpbuild.exe (compile edges run as `<self> cc --root=<root> ...`, others as
                                // `<self> run -- ...`)
    u32 jobs;                   // parallel commands (0 = slots_count() + 2)
    bool keep_going;            // -k: don't stop at the first failure
    bool no_cache;              // compile edges run `<self> run -- <cmdline>` instead of `<self> cc ...`
    bool verbose;               // print every command line
    bool dry_run;               // report what would run, run nothing (tests / -n)
    const u32* targets;         // nodes to build; null = g->defaults
    u32 target_count;
};

struct ExecResult {
    u32 total;                  // edges that were dirty
    u32 ran;                    // edges run
    u32 failed;
    bool interrupted;           // Ctrl-C
};

// Brings the requested nodes up to date. Writes / updates <build dir>\.sb_log and compile_commands.json. False when
// something failed (messages already printed) or the graph is unusable (err filled).
bool exec_build(Graph* g, const ExecOpts* o, ExecResult* r, char* err, u32 cap);
// Deletes every edge output and the log (--clean).
bool exec_clean(Graph* g, char* err, u32 cap);
// Writes <build dir>\compile_commands.json (graph_compdb) when its content changed (--compdb; exec_build does it too).
bool exec_compdb(const Graph* g, char* err, u32 cap);
// What Ctrl-C does, for tests: a running exec_build starts nothing more, waits for the running commands (they keep
// running: only a real Ctrl-C reaches them), records the ones that succeed and returns false with interrupted set.
void exec_request_stop();

}   // namespace sb
