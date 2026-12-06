// The executor (src/build/exec.h): graphs built with the graph.h API whose commands are small cmd.exe commands in
// scratch dirs, run through simpbuild.exe (SB_EXE) `run`. Stdout is captured to a file around every exec_build.
#include "build/exec.h"
#include "build/manifest.h"
#include "cache/store.h"
#include "os/os.h"
#include "zc/test.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

using namespace sb;

namespace {

constexpr u32 BUF = 2048;

void env_set(const char* name, const char* value) {
    wchar_t n[128], v[BUF];
    wide_from_utf8(n, 128, name);
    if (value) wide_from_utf8(v, BUF, value);
    SetEnvironmentVariableW(n, value ? v : nullptr);
}

// Saves an environment variable on construction, restores it on destruction.
struct EnvKeep {
    wchar_t name[128];
    wchar_t* value;
    explicit EnvKeep(const char* n) {
        wide_from_utf8(name, 128, n);
        DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
        value = len ? (wchar_t*)calloc(len, sizeof(wchar_t)) : nullptr;
        if (value) GetEnvironmentVariableW(name, value, len);
    }
    ~EnvKeep() {
        SetEnvironmentVariableW(name, value);
        free(value);
    }
};

// A scratch project: dir = source root = build dir = cwd of every command.
struct Proj {
    char dir[BUF];
    char cache[BUF];
    Graph g;
    Vec<char> out;      // stdout of the last build
    EnvKeep k1{"SIMPBUILD_DIR"}, k2{"SIMPBUILD_SLOT_NAME"}, k3{"SIMPBUILD_JOBS"}, k4{"SIMPBUILD_DISABLE"};

    explicit Proj(const char* name) {
        char tmp[BUF];
        test_temp_path8(name, tmp, BUF);
        dir_create_all(tmp);
        wchar_t w[BUF], lw[BUF];
        wide_from_utf8(w, BUF, tmp);
        DWORD n = GetLongPathNameW(w, lw, BUF);
        if (n && n < BUF) utf8_from_wide(dir, BUF, lw);
        else str_copy(dir, BUF, tmp);
        path_normalize(dir);
        snprintf(cache, BUF, "%s\\.cache", dir);
        env_set("SIMPBUILD_DIR", cache);
        char slot[64];
        snprintf(slot, sizeof(slot), "sbexec-%lu", GetCurrentProcessId());
        env_set("SIMPBUILD_SLOT_NAME", slot);
        env_set("SIMPBUILD_JOBS", "8");
        env_set("SIMPBUILD_DISABLE", nullptr);
        graph_init(&g);
        str_copy(g.root, sizeof(g.root), dir);
        str_copy(g.build_dir, sizeof(g.build_dir), dir);
        out = {};
    }
    ~Proj() {
        graph_free(&g);
        vec_free(&out);
    }

    void path(const char* rel, char* p) const { snprintf(p, BUF, "%s\\%s", dir, rel); }
    u32 node(const char* rel) {
        char p[BUF];
        path(rel, p);
        return graph_node(&g, p);
    }
    void write(const char* rel, const char* text) {
        char p[BUF];
        path(rel, p);
        CHECKF(file_write_atomic_ex(p, text, (u32)strlen(text), ATOMIC_CREATE_DIRS, nullptr, 0), "write %s", p);
    }
    // File content ("" when missing; *exists tells).
    bool read(const char* rel, Vec<char>* v) const {
        char p[BUF];
        path(rel, p);
        return file_read(p, v);
    }
    bool exists(const char* rel) const {
        char p[BUF];
        path(rel, p);
        u64 m, s;
        return file_stat(p, &m, &s);
    }
    u64 mtime(const char* rel) const {
        char p[BUF];
        path(rel, p);
        u64 m = 0, s;
        file_stat(p, &m, &s);
        return m;
    }
    void set_mtime(const char* rel, u64 ft) {
        char p[BUF];
        path(rel, p);
        wchar_t w[BUF];
        wide_from_utf8(w, BUF, p);
        HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                               nullptr);
        CHECKF(h != INVALID_HANDLE_VALUE, "open %s", p);
        if (h == INVALID_HANDLE_VALUE) return;
        FILETIME f = {(DWORD)ft, (DWORD)(ft >> 32)};
        CHECK(SetFileTime(h, nullptr, nullptr, &f));
        CloseHandle(h);
    }
    // An older mtime (going back in history must count as a change too).
    void touch_older(const char* rel) { set_mtime(rel, mtime(rel) - 3600ull * 10000000ull); }

    // Adds an edge; ins / outs / implicit / order-only are space-separated relative paths (may be null).
    u32 edge(u8 kind, const char* desc, const char* cmdline, const char* ins, const char* outs,
             const char* implicit = nullptr, const char* order_only = nullptr) {
        Edge* e = graph_add_edge(&g, kind);
        u32 idx = g.edges.count - 1;
        e->desc = strdup_or_null(desc);
        e->cmdline = strdup_or_null(cmdline);
        e->cwd = strdup_or_null(dir);
        add_list(idx, 0, ins);
        add_list(idx, 1, outs);
        add_list(idx, 2, implicit);
        add_list(idx, 3, order_only);
        char err[512];
        CHECKF(graph_link_outputs(&g, idx, err, sizeof(err)), "%s", err);
        return idx;
    }
    void set_depfile(u32 e, const char* rel) {
        char p[BUF];
        path(rel, p);
        g.edges.data[e].depfile = strdup_or_null(p);
    }
    void set_cmd(u32 e, const char* cmdline) {
        free(g.edges.data[e].cmdline);
        g.edges.data[e].cmdline = strdup_or_null(cmdline);
    }
    void def(const char* rel) { vec_push(&g.defaults, node(rel)); }

    // Runs exec_build with stdout captured into `out`.
    bool build(ExecResult* r, u32 jobs = 4, bool keep_going = false, bool dry_run = false,
               const u32* targets = nullptr, u32 target_count = 0) {
        char cap_path[BUF];
        snprintf(cap_path, BUF, "%s\\.stdout.txt", dir);
        wchar_t w[BUF];
        wide_from_utf8(w, BUF, cap_path);
        SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
        HANDLE f = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
        HANDLE old = GetStdHandle(STD_OUTPUT_HANDLE), old_err = GetStdHandle(STD_ERROR_HANDLE);
        SetStdHandle(STD_OUTPUT_HANDLE, f);
        SetStdHandle(STD_ERROR_HANDLE, f);
        ExecOpts o = {};
        o.self_exe = SB_EXE;
        o.jobs = jobs;
        o.keep_going = keep_going;
        o.dry_run = dry_run;
        o.targets = targets;
        o.target_count = target_count;
        char err[1024] = "";
        bool ok = exec_build(&g, &o, r, err, sizeof(err));
        SetStdHandle(STD_OUTPUT_HANDLE, old);
        SetStdHandle(STD_ERROR_HANDLE, old_err);
        CloseHandle(f);
        file_read(cap_path, &out);
        if (g_verbose && err[0]) printf("    exec_build: %s\n", err);
        return ok;
    }
    bool said(const char* text) const { return out.data && strstr(out.data, text); }

  private:
    static char* strdup_or_null(const char* s) {
        if (!s) return nullptr;
        size_t n = strlen(s) + 1;
        char* p = (char*)malloc(n);
        memcpy(p, s, n);
        return p;
    }
    void add_list(u32 idx, int which, const char* list) {
        if (!list) return;
        char tok[BUF];
        for (const char* s = list; *s;) {
            while (*s == ' ') s++;
            u32 n = 0;
            while (*s && *s != ' ' && n + 1 < BUF) tok[n++] = *s++;
            tok[n] = 0;
            if (!n) break;
            u32 id = node(tok);
            Edge* e = &g.edges.data[idx];
            Vec<u32>* v = which == 0 ? &e->ins : which == 1 ? &e->outs : which == 2 ? &e->implicit : &e->order_only;
            vec_push(v, id);
        }
    }
};

bool content_is(const Proj& p, const char* rel, const char* want) {
    Vec<char> v = {};
    bool ok = p.read(rel, &v) && v.count == strlen(want) && memcmp(v.data, want, v.count) == 0;
    if (!ok && g_verbose) printf("    %s: [%s] want [%s]\n", rel, v.data ? v.data : "(missing)", want);
    vec_free(&v);
    return ok;
}

// a.txt -> b.txt -> c.txt, a.txt -> d.txt
void chain(Proj* p) {
    p->write("a.txt", "A\r\n");
    p->edge(EDGE_CMD, "B", "cmd.exe /c type a.txt > b.txt", "a.txt", "b.txt");
    p->edge(EDGE_CMD, "C", "cmd.exe /c type b.txt > c.txt", "b.txt", "c.txt");
    p->edge(EDGE_CMD, "D", "cmd.exe /c type a.txt > d.txt", "a.txt", "d.txt");
    p->def("c.txt");
    p->def("d.txt");
}

}   // namespace

TEST(test_exec_full_and_noop, "exec: full build, then nothing to do") {
    Proj p("ex-full");
    chain(&p);
    ExecResult r;
    CHECK(p.build(&r));
    CHECKF(r.total == 3 && r.ran == 3 && r.failed == 0, "total %u ran %u failed %u", r.total, r.ran, r.failed);
    CHECK(content_is(p, "c.txt", "A\r\n"));
    CHECK(content_is(p, "d.txt", "A\r\n"));
    CHECK(p.said("[3/3]"));
    CHECK(p.exists(".sb_log"));
    CHECK(p.exists("compile_commands.json"));
    u64 c_mtime = p.mtime("c.txt");
    CHECK(p.build(&r));
    CHECKF(r.total == 0 && r.ran == 0, "total %u ran %u", r.total, r.ran);
    CHECK(p.said("simpbuild: no work to do."));
    CHECK(p.mtime("c.txt") == c_mtime);
}

TEST(test_exec_touch, "exec: a changed input (older mtime too) rebuilds exactly its dependents") {
    Proj p("ex-touch");
    p.write("s1.txt", "1");
    p.write("s2.txt", "2");
    p.edge(EDGE_CMD, "O1", "cmd.exe /c type s1.txt > o1.txt", "s1.txt", "o1.txt");
    p.edge(EDGE_CMD, "O2", "cmd.exe /c type s2.txt > o2.txt", "s2.txt", "o2.txt");
    p.edge(EDGE_CMD, "LINK", "cmd.exe /c copy /b o1.txt+o2.txt out.txt >nul", "o1.txt o2.txt", "out.txt");
    p.def("out.txt");
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 3);
    CHECK(content_is(p, "out.txt", "12"));
    u64 o1 = p.mtime("o1.txt");

    p.touch_older("s2.txt");
    CHECK(p.build(&r));
    CHECKF(r.total == 2 && r.ran == 2, "total %u ran %u", r.total, r.ran);
    CHECK(p.said("O2") && p.said("LINK") && !p.said("O1"));
    CHECK(p.mtime("o1.txt") == o1);

    p.write("s1.txt", "x");
    CHECK(p.build(&r) && r.ran == 2);
    CHECK(content_is(p, "out.txt", "x2"));
    CHECK(p.build(&r) && r.total == 0);
}

TEST(test_exec_command_change, "exec: a changed command reruns it and its dependents") {
    Proj p("ex-cmd");
    chain(&p);
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 3);
    p.set_cmd(0, "cmd.exe /c (echo new)> b.txt");
    CHECK(p.build(&r));
    CHECKF(r.total == 2 && r.ran == 2, "total %u ran %u", r.total, r.ran);
    CHECK(content_is(p, "c.txt", "new\r\n"));
    CHECK(p.build(&r) && r.total == 0);
}

TEST(test_exec_missing_output, "exec: a missing output reruns its edge and the dependents") {
    Proj p("ex-missing");
    chain(&p);
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 3);
    char b[BUF];
    p.path("b.txt", b);
    DeleteFileA(b);
    CHECK(p.build(&r));
    CHECKF(r.total == 2 && r.ran == 2, "total %u ran %u", r.total, r.ran);
    CHECK(p.exists("b.txt"));
    p.path("d.txt", b);
    DeleteFileA(b);
    CHECK(p.build(&r) && r.ran == 1 && p.exists("d.txt"));
}

TEST(test_exec_missing_source, "exec: a missing source with no command is an error") {
    Proj p("ex-nosrc");
    p.edge(EDGE_CMD, "B", "cmd.exe /c type a.txt > b.txt", "a.txt", "b.txt");
    p.def("b.txt");
    ExecResult r;
    CHECK(!p.build(&r));
    CHECK(r.ran == 0);
}

TEST(test_exec_depfile, "exec: dependencies discovered through a depfile trigger rebuilds") {
    Proj p("ex-dep");
    p.write("src.txt", "S");
    p.write("inc\\hdr.h", "H");
    p.write("other.h", "O");
    // Writes the output and a Make-style depfile naming hdr.h (relative to the cwd) and other.h (absolute).
    char cmd[BUF], other[BUF];
    p.path("other.h", other);
    snprintf(cmd, BUF, "cmd.exe /c type src.txt > out.txt & (echo out.txt: src.txt inc\\hdr.h \\& echo   %s)> out.d",
             other);
    u32 e = p.edge(EDGE_CMD, "DEP", cmd, "src.txt", "out.txt");
    p.set_depfile(e, "out.d");
    p.def("out.txt");
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 1);
    CHECK(!p.exists("out.d"));      // folded into the log and deleted
    CHECK(p.build(&r) && r.total == 0);
    p.touch_older("inc\\hdr.h");
    CHECK(p.build(&r) && r.ran == 1);
    CHECK(p.build(&r) && r.total == 0);
    p.touch_older("other.h");
    CHECK(p.build(&r) && r.ran == 1);
    // A depfile dependency that disappears makes it dirty too.
    char h[BUF];
    p.path("other.h", h);
    DeleteFileA(h);
    CHECK(p.build(&r) && r.ran == 1);
}

TEST(test_exec_depfile_missing, "exec: a command that doesn't write its depfile fails") {
    Proj p("ex-nodep");
    p.write("src.txt", "S");
    u32 e = p.edge(EDGE_CMD, "NODEP", "cmd.exe /c type src.txt > out.txt", "src.txt", "out.txt");
    p.set_depfile(e, "out.d");
    p.def("out.txt");
    ExecResult r;
    CHECK(!p.build(&r));
    CHECK(r.failed == 1 && p.said("FAILED: NODEP") && p.said("depfile"));
    CHECK(!p.build(&r) && r.ran == 1);     // never recorded: runs again
}

TEST(test_exec_implicit_order_only, "exec: implicit inputs rebuild, order-only inputs only order") {
    Proj p("ex-io");
    p.write("src.txt", "S");
    p.write("imp.txt", "I");
    p.write("gen.in", "G");
    // gen.txt must exist before OUT runs (order-only), but changes to it don't rebuild OUT.
    p.edge(EDGE_CMD, "GEN", "cmd.exe /c ping -n 1 127.0.0.1 >nul & type gen.in > gen.txt", "gen.in", "gen.txt");
    p.edge(EDGE_CMD, "OUT", "cmd.exe /c type src.txt gen.txt > out.txt 2>nul", "src.txt", "out.txt", "imp.txt",
           "gen.txt");
    p.def("out.txt");
    ExecResult r;
    CHECK(p.build(&r, 4) && r.ran == 2);
    CHECK(content_is(p, "out.txt", "SG"));
    p.touch_older("gen.in");
    CHECK(p.build(&r));
    CHECKF(r.total == 1 && r.ran == 1 && p.said("GEN") && !p.said("OUT"), "total %u ran %u", r.total, r.ran);
    p.touch_older("imp.txt");
    CHECK(p.build(&r));
    CHECKF(r.total == 1 && p.said("OUT") && !p.said("GEN"), "total %u", r.total);
    CHECK(p.build(&r) && r.total == 0);
}

TEST(test_exec_failure_stops, "exec: a failure stops starting edges (exit status, later edges not run)") {
    Proj p("ex-fail");
    p.write("a.txt", "A");
    p.edge(EDGE_CMD, "BAD", "cmd.exe /c echo broken& exit 3", "a.txt", "bad.txt");
    p.edge(EDGE_CMD, "AFTER", "cmd.exe /c type bad.txt > after.txt", "bad.txt", "after.txt");
    p.edge(EDGE_CMD, "OTHER", "cmd.exe /c type a.txt > other.txt", "a.txt", "other.txt");
    p.def("after.txt");
    p.def("other.txt");
    ExecResult r;
    CHECK(!p.build(&r, 1));
    CHECKF(r.failed == 1 && r.ran == 1 && r.total == 3, "failed %u ran %u total %u", r.failed, r.ran, r.total);
    CHECK(p.said("FAILED: BAD") && p.said("cmd.exe /c echo broken& exit 3") && p.said("broken"));
    CHECK(!p.exists("after.txt") && !p.exists("other.txt"));

    // -k: independent work still runs; dependents of the failure don't.
    CHECK(!p.build(&r, 1, true));
    CHECKF(r.failed == 1 && r.ran == 2, "failed %u ran %u", r.failed, r.ran);
    CHECK(p.exists("other.txt") && !p.exists("after.txt"));

    p.set_cmd(0, "cmd.exe /c type a.txt > bad.txt");
    CHECK(p.build(&r, 1));
    CHECKF(r.ran == 2 && r.failed == 0, "ran %u", r.ran);
    CHECK(content_is(p, "after.txt", "A"));
}

TEST(test_exec_failed_output_left, "exec: an edge that failed leaving its output runs again") {
    Proj p("ex-partial");
    p.write("a.txt", "A");
    p.edge(EDGE_CMD, "P", "cmd.exe /c type a.txt > p.txt & if exist fail.flag exit 1", "a.txt", "p.txt");
    p.def("p.txt");
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 1);
    // Dirty only because the output is missing; this run writes it and fails. The old record (same command, same
    // input mtimes) must not make the edge look clean afterwards.
    char path[BUF];
    p.path("p.txt", path);
    DeleteFileA(path);
    p.write("fail.flag", "1");
    CHECK(!p.build(&r) && r.failed == 1);
    CHECK(p.exists("p.txt"));
    p.path("fail.flag", path);
    DeleteFileA(path);
    CHECK(p.build(&r) && r.ran == 1);
    CHECK(p.build(&r) && r.total == 0);
}

TEST(test_exec_output_printed, "exec: command output is printed after its line") {
    Proj p("ex-print");
    p.write("a.txt", "A");
    p.edge(EDGE_CMD, "WARN", "cmd.exe /c echo warning: careful& type a.txt > w.txt", "a.txt", "w.txt");
    p.def("w.txt");
    ExecResult r;
    CHECK(p.build(&r));
    const char* line = p.out.data ? strstr(p.out.data, "[1/1] WARN") : nullptr;
    CHECK(line && strstr(line, "warning: careful"));
}

TEST(test_exec_truncated_log, "exec: a truncated / garbage log line makes only those edges dirty") {
    Proj p("ex-trunc");
    p.write("a.txt", "A");
    for (int i = 0; i < 4; i++) {
        char cmd[128], out[32], desc[16];
        snprintf(cmd, sizeof(cmd), "cmd.exe /c type a.txt > o%d.txt", i);
        snprintf(out, sizeof(out), "o%d.txt", i);
        snprintf(desc, sizeof(desc), "O%d", i);
        p.edge(EDGE_CMD, desc, cmd, "a.txt", out);
        p.def(out);
    }
    ExecResult r;
    CHECK(p.build(&r, 1) && r.ran == 4);
    // Cut the last record in the middle (as a crash during the write would).
    Vec<char> log = {};
    CHECK(p.read(".sb_log", &log));
    CHECK(log.count > 10);
    char lp[BUF];
    p.path(".sb_log", lp);
    CHECK(file_write_atomic_ex(lp, log.data, log.count - 5, 0, nullptr, 0));
    CHECK(p.build(&r, 1));
    CHECKF(r.ran == 1 && p.said("O3"), "ran %u", r.ran);
    CHECK(p.build(&r, 1) && r.total == 0);

    // Garbage in the middle: what follows it is ignored (dirty), what precedes it is kept.
    log.count = 0;
    CHECK(p.read(".sb_log", &log));
    const char* e2 = strstr(log.data, "\ne ");          // the first record
    CHECK(e2 != nullptr);
    if (e2) {
        u32 cut = (u32)(strchr(e2 + 1, '\n') - log.data) + 1;
        Vec<char> bad = {};
        vec_append(&bad, log.data, cut);
        vec_append_str(&bad, "e 99999 zz\n");
        vec_append(&bad, log.data + cut, log.count - cut);
        CHECK(file_write_atomic_ex(lp, bad.data, bad.count, 0, nullptr, 0));
        vec_free(&bad);
    }
    CHECK(p.build(&r, 1));
    CHECKF(r.ran == 3 && !p.said("O0"), "ran %u", r.ran);
    CHECK(p.build(&r, 1) && r.total == 0);

    // Another format version: everything is dirty, the log is rewritten.
    CHECK(file_write_atomic_ex(lp, "# simpbuild log 999\n", 20, 0, nullptr, 0));
    CHECK(p.build(&r, 1) && r.ran == 4);
    CHECK(p.build(&r, 1) && r.total == 0);
    vec_free(&log);
}

TEST(test_exec_log_compaction, "exec: the log is compacted when it grows past twice its live size") {
    Proj p("ex-compact");
    p.write("a.txt", "A");
    u32 e = p.edge(EDGE_CMD, "O", "cmd.exe /c type a.txt > o.txt", "a.txt", "o.txt");
    p.def("o.txt");
    ExecResult r;
    u64 max = 0;
    for (int i = 0; i < 16; i++) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "cmd.exe /c type a.txt > o.txt & rem %d", i);
        p.set_cmd(e, cmd);
        CHECK(p.build(&r) && r.ran == 1);
        Vec<char> log = {};
        p.read(".sb_log", &log);
        if (log.count > max) max = log.count;
        vec_free(&log);
    }
    // A record is ~90 bytes (+ ~200 for its path lines once); without compaction 16 runs would be ~1.7 KB.
    CHECKF(max < 1000, "log grew to %llu bytes", (unsigned long long)max);
    CHECK(p.build(&r) && r.total == 0);
}

TEST(test_exec_rsp, "exec: response files are written before running, only when changed") {
    Proj p("ex-rsp");
    p.write("a.txt", "A");
    u32 e = p.edge(EDGE_CMD, "RSP", "cmd.exe /c type rsp\\x.rsp > out.txt", "a.txt", "out.txt");
    char rsp[BUF];
    p.path("rsp\\x.rsp", rsp);
    p.g.edges.data[e].rspfile = _strdup(rsp);
    p.g.edges.data[e].rsp = _strdup("one two");
    p.def("out.txt");
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 1);
    CHECK(content_is(p, "out.txt", "one two"));
    CHECK(p.build(&r) && r.total == 0);
    u64 t = p.mtime("rsp\\x.rsp");
    p.touch_older("a.txt");
    CHECK(p.build(&r) && r.ran == 1);
    CHECK(p.mtime("rsp\\x.rsp") == t);      // same content: not rewritten
    free(p.g.edges.data[e].rsp);
    p.g.edges.data[e].rsp = _strdup("three");
    CHECK(p.build(&r) && r.ran == 1);       // the rsp content is part of the command hash
    CHECK(content_is(p, "out.txt", "three"));
}

TEST(test_exec_parallel, "exec: independent edges run in parallel") {
    Proj p("ex-par");
    p.write("a.txt", "A");
    for (int i = 0; i < 4; i++) {
        char cmd[128], out[32], desc[16];
        snprintf(cmd, sizeof(cmd), "cmd.exe /c ping -n 2 127.0.0.1 >nul & type a.txt > s%d.txt", i);
        snprintf(out, sizeof(out), "s%d.txt", i);
        snprintf(desc, sizeof(desc), "S%d", i);
        p.edge(EDGE_CMD, desc, cmd, "a.txt", out);
        p.def(out);
    }
    ExecResult r;
    u64 t0 = now_ms();
    CHECK(p.build(&r, 4) && r.ran == 4);
    u64 ms = now_ms() - t0;
    // Each sleeps ~1 s: ~1 s in parallel, ~4 s in sequence.
    CHECKF(ms < 2500, "4 x 1 s took %llu ms", (unsigned long long)ms);
    if (g_verbose) printf("    4 x ping 1 s with -j4: %llu ms\n", (unsigned long long)ms);
}

TEST(test_exec_clean, "exec: clean deletes outputs and the log") {
    Proj p("ex-clean");
    chain(&p);
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 3);
    char err[512];
    CHECK(exec_clean(&p.g, err, sizeof(err)));
    CHECK(!p.exists("b.txt") && !p.exists("c.txt") && !p.exists("d.txt") && !p.exists(".sb_log"));
    CHECK(p.exists("a.txt"));
    CHECK(p.build(&r) && r.ran == 3);
}

TEST(test_exec_dry_run, "exec: a dry run reports and runs nothing") {
    Proj p("ex-dry");
    chain(&p);
    ExecResult r;
    CHECK(p.build(&r, 4, false, true));
    CHECKF(r.total == 3 && r.ran == 0, "total %u ran %u", r.total, r.ran);
    CHECK(p.said("[1/3] B") && p.said("[2/3] C") && p.said("[3/3] D"));
    CHECK(!p.exists("b.txt") && !p.exists(".sb_log"));
    CHECK(p.build(&r) && r.ran == 3);
    p.touch_older("b.txt");
    CHECK(p.build(&r, 4, false, true) && r.total == 1 && p.said("C"));
    CHECK(p.build(&r) && r.ran == 1);
}

TEST(test_exec_targets_phony, "exec: named targets build only what they need; phony groups") {
    Proj p("ex-targets");
    chain(&p);
    u32 ph = p.edge(EDGE_PHONY, "all", nullptr, "c.txt d.txt", "all");
    (void)ph;
    u32 t = p.node("b.txt");
    ExecResult r;
    CHECK(p.build(&r, 4, false, false, &t, 1));
    CHECKF(r.total == 1 && r.ran == 1 && p.exists("b.txt") && !p.exists("c.txt"), "total %u", r.total);
    u32 all = p.node("all");
    CHECK(p.build(&r, 4, false, false, &all, 1));
    CHECKF(r.total == 2 && r.ran == 2, "total %u ran %u", r.total, r.ran);
    CHECK(p.build(&r, 4, false, false, &all, 1) && r.total == 0);
}

TEST(test_exec_cycle, "exec: a cycle is reported before anything runs") {
    Proj p("ex-cycle");
    p.edge(EDGE_CMD, "X", "cmd.exe /c type y.txt > x.txt", "y.txt", "x.txt");
    p.edge(EDGE_CMD, "Y", "cmd.exe /c type x.txt > y.txt", "x.txt", "y.txt");
    p.def("x.txt");
    ExecResult r;
    CHECK(!p.build(&r));
    CHECK(r.ran == 0);
}

static DWORD WINAPI stop_later(void*) {
    Sleep(300);
    exec_request_stop();
    return 0;
}

TEST(test_exec_interrupt, "exec: an interrupted build records what finished, the rest runs next time") {
    Proj p("ex-int");
    p.write("a.txt", "A");
    p.edge(EDGE_CMD, "SLOW", "cmd.exe /c ping -n 2 127.0.0.1 >nul & type a.txt > slow.txt", "a.txt", "slow.txt");
    p.edge(EDGE_CMD, "NEXT", "cmd.exe /c type slow.txt > next.txt", "slow.txt", "next.txt");
    p.def("next.txt");
    ExecResult r;
    HANDLE th = CreateThread(nullptr, 0, stop_later, nullptr, 0, nullptr);
    CHECK(!p.build(&r, 1));
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    CHECKF(r.interrupted && r.ran == 1 && r.failed == 0, "interrupted %d ran %u", r.interrupted, r.ran);
    CHECK(p.said("simpbuild: interrupted"));
    CHECK(p.exists("slow.txt") && !p.exists("next.txt"));
    CHECK(p.build(&r) && r.ran == 1 && p.said("NEXT"));
}

TEST(test_exec_compdb, "exec: compile_commands.json is written only when it changes") {
    Proj p("ex-compdb");
    p.write("a.c", "int a;");
    u32 e = p.edge(EDGE_CC, "CC a.c", "clang-cl /c a.c", "a.c", "a.obj");
    char src[BUF];
    p.path("a.c", src);
    p.g.edges.data[e].source = _strdup(src);
    char err[512];
    CHECK(exec_compdb(&p.g, err, sizeof(err)));
    Vec<char> v = {};
    CHECK(p.read("compile_commands.json", &v) && strstr(v.data, "clang-cl /c a.c"));
    vec_free(&v);
    p.set_mtime("compile_commands.json", p.mtime("compile_commands.json") - 10000000ull);
    u64 t = p.mtime("compile_commands.json");
    CHECK(exec_compdb(&p.g, err, sizeof(err)));
    CHECK(p.mtime("compile_commands.json") == t);
    p.set_cmd(e, "clang-cl /c /O2 a.c");
    CHECK(exec_compdb(&p.g, err, sizeof(err)));
    CHECK(p.mtime("compile_commands.json") != t);
}

// No-op cost at the size of a real project: N edges sharing D discovered dependencies (SDK headers). The full build
// also gives the per-edge spawn cost (jobs = 1). SB_BENCH=1 runs 500 x 400; the default is a smaller graph.
TEST(test_exec_noop_scale, "exec: no-op build of a large graph with shared discovered deps") {
    Proj p("ex-scale");
    char bench[8] = "";
    GetEnvironmentVariableA("SB_BENCH", bench, sizeof(bench));
    const bool big = bench[0] == '1';
    const u32 N = big ? 500 : 60, D = big ? 400 : 100;
    Vec<char> dep = {};
    vec_append_str(&dep, "x:");
    for (u32 i = 0; i < D; i++) {
        char rel[64], abs[BUF];
        snprintf(rel, sizeof(rel), "sdk\\h%03u.h", i);
        p.write(rel, "h");
        p.path(rel, abs);
        vec_append_str(&dep, " \\\n  ");
        vec_append_str(&dep, abs);
    }
    vec_append_str(&dep, "\n");
    char dp[BUF];
    p.path("deps.tmpl", dp);
    CHECK(file_write_atomic_ex(dp, dep.data, dep.count, 0, nullptr, 0));
    vec_free(&dep);
    for (u32 i = 0; i < N; i++) {
        char rel[64], out[64], cmd[256], desc[32], d[64];
        snprintf(rel, sizeof(rel), "src\\s%03u.c", i);
        snprintf(out, sizeof(out), "obj\\s%03u.o", i);
        snprintf(d, sizeof(d), "obj\\s%03u.d", i);
        snprintf(desc, sizeof(desc), "CC s%03u", i);
        snprintf(cmd, sizeof(cmd), "cmd.exe /c copy /y deps.tmpl %s >nul & type %s > %s", d, rel, out);
        p.write(rel, "s");
        u32 e = p.edge(EDGE_CMD, desc, cmd, rel, out);
        p.set_depfile(e, d);
        p.def(out);
    }
    ExecResult r;
    u64 t0 = now_ms();
    CHECK(p.build(&r, 16) && r.ran == N);
    u64 full = now_ms() - t0;
    // No-op, several times (first one includes a log compaction check, later ones are steady state).
    u64 best = ~0ull;
    for (int k = 0; k < 5; k++) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        CHECK(p.build(&r, 16) && r.total == 0);
        QueryPerformanceCounter(&b);
        u64 us = (u64)((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
        if (us < best) best = us;
    }
    Vec<char> log = {};
    p.read(".sb_log", &log);
    if (g_verbose)
        printf("    %u edges x %u deps: full build -j16 %llu ms, no-op best %llu us, log %u bytes\n", N, D,
               (unsigned long long)full, (unsigned long long)best, log.count);
    vec_free(&log);
    // One header changed: every edge reruns.
    p.touch_older("sdk\\h007.h");
    CHECK(p.build(&r, 16) && r.ran == N);

    if (big) {
        // Per-edge cost of a trivial command through `simpbuild run`, sequentially, vs the command run directly.
        char cmd[BUF];
        snprintf(cmd, BUF, "cmd.exe /c type nul > %s\\direct.txt", p.dir);
        t0 = now_ms();
        for (int i = 0; i < 50; i++) {
            RunResult rr;
            char err[256];
            if (run_capture(cmd, p.dir, &rr, err, sizeof(err))) run_result_free(&rr);
        }
        u64 direct = now_ms() - t0;
        Proj q("ex-spawn");
        q.write("a.txt", "A");
        for (int i = 0; i < 50; i++) {
            char c2[128], out[32], desc[16];
            snprintf(c2, sizeof(c2), "cmd.exe /c type nul > t%d.txt", i);
            snprintf(out, sizeof(out), "t%d.txt", i);
            snprintf(desc, sizeof(desc), "T%d", i);
            q.edge(EDGE_CMD, desc, c2, "a.txt", out);
            q.def(out);
        }
        t0 = now_ms();
        CHECK(q.build(&r, 1) && r.ran == 50);
        u64 via = now_ms() - t0;
        printf("    spawn: cmd.exe direct %.1f ms/edge, through exec_build + simpbuild run (-j1) %.1f ms/edge\n",
               direct / 50.0, via / 50.0);
    }
}

TEST(test_exec_multi_run, "exec: multi-run extra_cmds execute sequentially, stop on error, and hash into dirty check") {
    Proj p("ex-multi");
    p.write("a.txt", "1");
    u32 e = p.edge(EDGE_CMD, "MULTI", "cmd.exe /c type a.txt > step1.txt", "a.txt", "out.txt");
    vec_push(&p.g.edges.data[e].extra_cmds, _strdup("cmd.exe /c (echo 2)> step2.txt"));
    vec_push(&p.g.edges.data[e].extra_cmds, _strdup("cmd.exe /c copy /b step1.txt+step2.txt out.txt >nul"));
    p.def("out.txt");
    ExecResult r;
    CHECK(p.build(&r) && r.ran == 1 && r.failed == 0);
    CHECK(content_is(p, "out.txt", "12\r\n"));
    CHECK(p.build(&r) && r.total == 0);

    // Changing an extra_cmds entry invalidates the edge hash and reruns it.
    free(p.g.edges.data[e].extra_cmds.data[0]);
    p.g.edges.data[e].extra_cmds.data[0] = _strdup("cmd.exe /c (echo 3)> step2.txt");
    CHECK(p.build(&r) && r.ran == 1 && r.failed == 0);
    CHECK(content_is(p, "out.txt", "13\r\n"));

    // Stopping on first non-zero exit: step 1 fails, step 2 never runs.
    free(p.g.edges.data[e].extra_cmds.data[0]);
    p.g.edges.data[e].extra_cmds.data[0] = _strdup("cmd.exe /c echo step-failed & exit 2");
    free(p.g.edges.data[e].extra_cmds.data[1]);
    p.g.edges.data[e].extra_cmds.data[1] = _strdup("cmd.exe /c echo nope > should_not_exist.txt");
    CHECK(!p.build(&r) && r.failed == 1);
    CHECK(p.said("step-failed"));
    CHECK(!p.exists("should_not_exist.txt"));
}

TEST(test_exec_gen_files, "exec: deferred gen_files are written by exec_build (not dry_run) with stable mtime") {
    Proj p("ex-gen");
    char gp[BUF];
    p.path("gen\\t\\pch.h", gp);
    GenFile* gf = vec_push(&p.g.gen_files);
    gf->path = _strdup(gp);
    gf->content = _strdup("#pragma once\n");
    p.edge(EDGE_CMD, "USEGEN", "cmd.exe /c type gen\\t\\pch.h > out.txt", "gen\\t\\pch.h", "out.txt");
    p.def("out.txt");
    // Dry run must NOT write gen_files to disk, and must not fail on the missing generated input.
    ExecResult r;
    CHECK(p.build(&r, 1, false, true));
    CHECK(!p.exists("gen\\t\\pch.h"));
    // Real build writes gen_files and runs the edge.
    CHECK(p.build(&r, 1));
    CHECKF(r.ran == 1 && r.failed == 0, "ran %u failed %u", r.ran, r.failed);
    CHECK(p.exists("gen\\t\\pch.h"));
    CHECK(content_is(p, "out.txt", "#pragma once\n"));
    // Second build leaves gen_files untouched (stable mtime) and is a no-op.
    u64 m1 = p.mtime("gen\\t\\pch.h");
    Sleep(20);
    CHECK(p.build(&r, 1) && r.total == 0);
    CHECK(p.mtime("gen\\t\\pch.h") == m1);
}

TEST(test_exec_clean_containment, "exec: exec_clean refuses outputs outside build_dir") {
    Proj p("ex-clean-sec");
    char outside[BUF];
    test_temp_path8("ex-clean-outside.txt", outside, sizeof(outside));
    CHECK(file_write_atomic_ex(outside, "precious", 8, ATOMIC_CREATE_DIRS, nullptr, 0));
    Edge* e = graph_add_edge(&p.g, EDGE_CMD);
    u32 idx = p.g.edges.count - 1;
    e->desc = _strdup("ESCAPE");
    e->cmdline = _strdup("cmd.exe /c echo x");
    e->cwd = _strdup(p.dir);
    vec_push(&e->outs, graph_node(&p.g, outside));
    char err[512] = "";
    CHECK(graph_link_outputs(&p.g, idx, err, sizeof(err)));
    CHECK(!exec_clean(&p.g, err, sizeof(err)));
    CHECKF(strstr(err, "outside build dir") != nullptr, "got '%s'", err);
    CHECK(path_is_file(outside));
    file_delete(outside);
}

TEST(test_exec_compdb_utf8, "exec: graph_compdb sanitizes invalid UTF-8 bytes") {
    Graph g;
    graph_init(&g);
    Edge* e = graph_add_edge(&g, EDGE_CC);
    e->cmdline = _strdup("clang-cl \xFF\xFE ok");
    e->cwd = _strdup("C:\\proj\\build");
    e->source = _strdup("C:\\proj\\a.cpp");
    Vec<char> json = {};
    graph_compdb(&g, &json);
    CHECKF(json.data && strstr(json.data, "clang-cl ?? ok") != nullptr, "%s", json.data ? json.data : "(null)");
    vec_free(&json);
    graph_free(&g);
}

TEST(test_exec_inproc_cc_and_pch, "exec: in-process cc misses, hits, PCH, and generated-header invalidation") {
    char clang[BUF];
    if (!find_program("clang-cl", clang, sizeof(clang))) return;

    Proj p("ex-inproc-cc");
    char bdir[BUF], mf_path[BUF], val_in[BUF];
    snprintf(bdir, sizeof(bdir), "%s\\build", p.dir);
    snprintf(mf_path, sizeof(mf_path), "%s\\simpbuild.sb", p.dir);
    snprintf(val_in, sizeof(val_in), "%s\\val.in", p.dir);

    p.write(".git", "gitdir: .\n");
    // Header mentions __TIME__ inside a comment and TOK___DATE__ as an identifier (must STILL be cached!).
    p.write("hdr.h",
            "#pragma once\n"
            "// comment mentioning __TIME__ and __DATE__\n"
            "enum { TOK___DATE__ = 7 };\n"
            "inline int base_val() { return 10; }\n");
    p.write("val.in", "#pragma once\n#define GEN_VAL 32\n");
    p.write("a.cpp", "#include \"hdr.h\"\n#include \"gen_val.h\"\nint fn_a() { return base_val() + GEN_VAL; }\n");
    p.write("main.cpp", "int fn_a();\nint main() { return fn_a() == 42 ? 0 : 1; }\n");
    p.write("simpbuild.sb",
            "command gen\n"
            "    in val.in\n"
            "    out gen/gen_val.h\n"
            "    run cmd.exe /c type ..\\val.in > gen\\gen_val.h\n"
            "exe app\n"
            "    src a.cpp main.cpp\n"
            "    include . $(build)/gen\n"
            "    after gen\n"
            "    pch <stddef.h>\n");

    // Backdate sources by 2 s so the 100 ms too-new guard stores results on the first build.
    const u64 past = now_filetime() - 20000000ull;
    p.set_mtime("hdr.h", past);
    p.set_mtime("val.in", past);
    p.set_mtime("a.cpp", past);
    p.set_mtime("main.cpp", past);

    auto load_mf = [&](Graph* g) -> bool {
        graph_init(g);
        ManifestOpts mo = {};
        mo.file = mf_path;
        mo.source_root = p.dir;
        mo.build_dir = bdir;
        mo.config = "debug";
        mo.clang_cl = clang;
        char err[1024] = "";
        bool ok = manifest_load(&mo, g, err, sizeof(err));
        CHECKF(ok, "manifest_load: %s", err);
        return ok;
    };

    auto run_mf = [&](Graph* g, ExecResult* r) -> bool {
        ExecOpts o = {};
        o.self_exe = SB_EXE;
        o.jobs = 4;
        char err[1024] = "";
        bool ok = exec_build(g, &o, r, err, sizeof(err));
        CHECKF(ok, "exec_build: %s", err);
        return ok;
    };

    // Note: command gen copies val.in at build time with a fresh mtime; backdating gen_val.h isn't possible before it
    // runs, so run once to build, then check clean rebuild hits for main.cpp (which doesn't include gen_val.h) and
    // rebuild again after 150 ms so a.cpp is also stored and hits.
    Graph g;
    if (!load_mf(&g)) return;
    ExecResult r = {};
    CHECK(run_mf(&g, &r) && r.failed == 0);
    // No temporary depfiles left behind.
    CHECK(!p.exists("build\\obj\\app\\a.cpp.obj.d") && !p.exists("build\\obj\\app\\main.cpp.obj.d"));

    char exe[BUF];
    snprintf(exe, sizeof(exe), "%s\\app.exe", bdir);
    i32 ec = -1;
    char rerr[256] = "";
    CHECK(run_inherit(exe, bdir, &ec, rerr, sizeof(rerr)) && ec == 0);

    // Wait > 120 ms so gen_val.h is older than the 100 ms margin, touch a.cpp (backdated), rebuild to store a.cpp, then
    // --clean and verify both a.cpp and main.cpp hit the cache in-process!
    Sleep(150);
    p.set_mtime("a.cpp", past - 10000000ull);
    graph_free(&g);
    if (!load_mf(&g)) return;
    CHECK(run_mf(&g, &r) && r.ran == 2);   // CC a.cpp + LINK app.exe

    Store st;
    CHECK(store_open(&st, p.cache, rerr, sizeof(rerr)));
    Stats s0 = {}, s1 = {};
    CHECK(store_stats(&st, &s0));
    CHECKF(s0.count[EV_NOSTORE] == 0 || s0.count[EV_MISS] >= 2, "misses=%llu nostore=%llu",
           (unsigned long long)s0.count[EV_MISS], (unsigned long long)s0.count[EV_NOSTORE]);

    CHECK(exec_clean(&g, rerr, sizeof(rerr)));
    graph_free(&g);
    if (!load_mf(&g)) return;
    Sleep(150);
    // Pre-seed gen_val.h age: after gen runs on clean build, gen_val.h gets a fresh mtime with identical content, so
    // a.cpp still hits by content hash!
    CHECK(run_mf(&g, &r) && r.failed == 0);
    CHECK(store_stats(&st, &s1));
    CHECKF(s1.count[EV_HIT] - s0.count[EV_HIT] == 2, "expected 2 in-process cache hits, got %llu",
           (unsigned long long)(s1.count[EV_HIT] - s0.count[EV_HIT]));
    CHECK(run_inherit(exe, bdir, &ec, rerr, sizeof(rerr)) && ec == 0);

    // Editing hdr.h must be detected via the in-memory recorded dependencies and trigger a rebuild!
    p.write("hdr.h", "#pragma once\ninline int base_val() { return 20; }\n");
    p.set_mtime("hdr.h", past - 20000000ull);
    graph_free(&g);
    if (!load_mf(&g)) return;
    CHECK(run_mf(&g, &r) && r.ran == 2);   // CC a.cpp + LINK app.exe (main.cpp doesn't include hdr.h)
    CHECK(run_inherit(exe, bdir, &ec, rerr, sizeof(rerr)) && ec == 1);   // 20 + 32 != 42
    graph_free(&g);
}

TEST(test_exec_thin_lib, "exec: thin static lib, wholearchive, empty lib, fat->thin transition, and incremental relink") {
    char clang[BUF];
    if (!find_program("clang-cl", clang, sizeof(clang))) return;

    Proj p("ex-thin-lib");
    char bdir[BUF], mf_path[BUF], exe[BUF];
    snprintf(bdir, sizeof(bdir), "%s\\build", p.dir);
    snprintf(mf_path, sizeof(mf_path), "%s\\simpbuild.sb", p.dir);
    snprintf(exe, sizeof(exe), "\"%s\\app.exe\"", bdir);

    p.write(".git", "gitdir: .\n");
    p.write("a b.cpp", "int foo() { return 41; }\n");
    p.write("reg.cpp",
            "extern int g_reg;\n"
            "namespace {\n"
            "struct Reg {\n"
            "    Reg() { g_reg = 99; }\n"
            "} s_reg;\n"
            "}\n");
    p.write("main.cpp",
            "int foo();\n"
            "int g_reg = 0;\n"
            "int main() { return (foo() == 41 && g_reg == 99) ? 0 : 1; }\n");
    p.write("simpbuild.sb",
            "lib core fat\n"
            "    src \"a b.cpp\" reg.cpp\n"
            "    public ldflags /WHOLEARCHIVE:$(out:core)\n"
            "lib empty\n"
            "    src nope/*.cpp\n"
            "exe app\n"
            "    src main.cpp\n"
            "    use core empty\n");

    const u64 past = now_filetime() - 20000000ull;
    p.set_mtime("a b.cpp", past);
    p.set_mtime("reg.cpp", past);
    p.set_mtime("main.cpp", past);

    auto load_mf = [&]() -> bool {
        graph_free(&p.g);
        graph_init(&p.g);
        ManifestOpts mo = {};
        mo.file = mf_path;
        mo.source_root = p.dir;
        mo.build_dir = bdir;
        mo.config = "debug";
        mo.clang_cl = clang;
        char err[1024] = "";
        bool ok = manifest_load(&mo, &p.g, err, sizeof(err));
        CHECKF(ok, "manifest_load: %s", err);
        return ok;
    };

    // 1. Fat archive build: core.lib does NOT start with !<thin>\n, app.exe exits 0.
    if (!load_mf()) return;
    ExecResult r = {};
    CHECKF(p.build(&r) && r.failed == 0 && r.ran == 6, "ran=%u failed=%u out=%s", r.ran, r.failed,
           p.out.data ? p.out.data : "");
    Vec<char> core_bytes = {};
    CHECK(p.read("build\\core.lib", &core_bytes));
    CHECKF(core_bytes.count > 8 && memcmp(core_bytes.data, "!<thin>\n", 8) != 0, "count=%u", core_bytes.count);
    const u32 fat_size = core_bytes.count;
    vec_free(&core_bytes);

    i32 ec = -1;
    char rerr[256] = "";
    CHECK(run_inherit(exe, bdir, &ec, rerr, sizeof(rerr)) && ec == 0);

    // 2. Switch to default thin (`lib core`): LIB core.lib and LINK app.exe re-run (edge_hash changed).
    p.write("simpbuild.sb",
            "lib core\n"
            "    src \"a b.cpp\" reg.cpp\n"
            "    public ldflags /WHOLEARCHIVE:$(out:core)\n"
            "lib empty\n"
            "    src nope/*.cpp\n"
            "exe app\n"
            "    src main.cpp\n"
            "    use core empty\n");
    if (!load_mf()) return;
    CHECKF(p.build(&r) && r.failed == 0 && r.total == 2 && r.ran == 2, "total=%u ran=%u failed=%u out=%s", r.total,
           r.ran, r.failed, p.out.data ? p.out.data : "");
    CHECK(p.said("LIB core.lib") && p.said("LINK app.exe"));

    core_bytes = {};
    CHECK(p.read("build\\core.lib", &core_bytes));
    CHECKF(core_bytes.count >= 8 && memcmp(core_bytes.data, "!<thin>\n", 8) == 0, "count=%u", core_bytes.count);
    CHECKF(core_bytes.count < fat_size, "thin=%u fat=%u", core_bytes.count, fat_size);
    vec_free(&core_bytes);

    Vec<char> empty_bytes = {};
    CHECK(p.read("build\\empty.lib", &empty_bytes));
    CHECKF(empty_bytes.count == 8 && memcmp(empty_bytes.data, "!<thin>\n", 8) == 0, "empty count=%u",
           empty_bytes.count);
    vec_free(&empty_bytes);

    CHECK(run_inherit(exe, bdir, &ec, rerr, sizeof(rerr)) && ec == 0);

    // 3. Edit "a b.cpp" to return 77: incremental rebuild + /INCREMENTAL debug relink updates app.exe (exits 1).
    p.write("a b.cpp", "int foo() { return 77; }\n");
    p.set_mtime("a b.cpp", past + 10000000ull);
    if (!load_mf()) return;
    CHECKF(p.build(&r) && r.failed == 0 && r.total == 3 && r.ran == 3, "total=%u ran=%u failed=%u out=%s", r.total,
           r.ran, r.failed, p.out.data ? p.out.data : "");
    CHECK(p.said("CC a b.cpp") && p.said("LIB core.lib") && p.said("LINK app.exe"));
    CHECK(run_inherit(exe, bdir, &ec, rerr, sizeof(rerr)) && ec == 1);

    // Steady-state no-op afterwards.
    if (!load_mf()) return;
    CHECK(p.build(&r) && r.total == 0 && r.ran == 0);
}
