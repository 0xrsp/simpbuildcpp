// simpbuild serve: the pipe protocol (unit) and end-to-end runs of simpbuild.exe (SB_EXE): a daemon started as a
// child with its own cache dir (so its pipe never meets the user's daemon), compiles recorded through `simpbuild cc`,
// header edits prewarmed, `cc --prewarm` alone, status / stop / detach, malformed pipe messages.
#include "serve/serve.h"
#include "serve/proto.h"
#include "zc/test.h"
#include "zc/pipe.h"
#include "zc/proc.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>

namespace {

constexpr u32 BUF = 2048;

// ---- unit: protocol --------------------------------------------------------------------------------------------

TEST(test_serve_proto_roundtrip, "serve: record encode / decode") {
    const char* argv[] = {"clang-cl", "-DX=\"a\tb%c\"", "-c", "--", "K:\\w\\src\\a.cpp"};
    const char* deps[] = {"K:\\w\\src\\a.cpp", "K:\\w\\src\\inc\\h.h", "C:\\Program Files\\x.h"};
    const char* env[] = {"PATH=C:\\bin;C:\\x", "CL"};
    sb::CompileRecord r = {};
    r.cwd = "K:\\w\\build";
    r.root = "K:\\w";
    r.obj = "obj\\a.cpp.obj";
    r.argc = 5;
    r.argv = argv;
    r.dep_count = 3;
    r.deps = deps;
    Vec<char> line = {};
    sb::serve_encode_record(&line, &r, 2, env);
    CHECK(line.count > 0 && line.data[line.count - 1] == '\n' && !memchr(line.data, '\n', line.count - 1));
    sb::RecordMsg m;
    CHECK(sb::serve_decode_record(line.data, line.count - 1, &m));
    CHECK(m.cwd && strcmp(m.cwd, r.cwd) == 0 && strcmp(m.root, r.root) == 0 && strcmp(m.obj, r.obj) == 0);
    CHECK(m.argc == 5 && m.envc == 2 && m.depc == 3);
    if (m.argc == 5) CHECKF(strcmp(m.argv[1], argv[1]) == 0, "%s", m.argv[1]);
    if (m.envc == 2) CHECK(strcmp(m.env[0], env[0]) == 0 && strcmp(m.env[1], "CL") == 0);
    if (m.depc == 3) CHECK(strcmp(m.deps[2], deps[2]) == 0);
    sb::record_msg_free(&m);

    // Every truncation is malformed (or, cut inside the last field, a shorter valid path at most).
    for (u32 n = 0; n + 1 < line.count; n++) {
        if (sb::serve_decode_record(line.data, n, &m)) {
            CHECKF(m.depc == 3, "truncated at %u decoded with %u deps", n, m.depc);
            sb::record_msg_free(&m);
        }
    }
    // No root, no deps.
    r.root = "";
    r.dep_count = 0;
    line.count = 0;
    sb::serve_encode_record(&line, &r, 0, nullptr);
    CHECK(sb::serve_decode_record(line.data, line.count - 1, &m) && m.root[0] == 0 && m.depc == 0);
    sb::record_msg_free(&m);

    const char* bad[] = {
        "",
        "rec",
        "rec\t2\tK:\\w\tK:\\w\to.obj\t1\tcl\t0\t0",               // version
        "rec\t1\trelative\tK:\\w\to.obj\t1\tcl\t0\t0",            // cwd not absolute
        "rec\t1\tK:\\w\tx\to.obj\t1\tcl\t0\t0",                    // root not absolute
        "rec\t1\tK:\\w\tK:\\w\t\t1\tcl\t0\t0",                     // no object
        "rec\t1\tK:\\w\tK:\\w\to.obj\t0\t0\t0",                    // no compiler
        "rec\t1\tK:\\w\tK:\\w\to.obj\t2\tcl\t0\t0",                // argc too large
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tcl\t0\t1",                // depc too large
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tcl\t0\t1\tdep",           // dep not absolute
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tcl\t0\t0\textra",         // extra field
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tc%41l\t0\t0",             // unknown escape
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tcl%2\t0\t0",              // short escape
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tcl\t1\t=x\t0",            // env without a name
        "rec\t1\tK:\\w\tK:\\w\to.obj\t99999999999\tcl\t0\t0",      // huge count
        "rec\t1\tK:\\w\tK:\\w\to.obj\t-1\tcl\t0\t0",
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tc\rl\t0\t0",              // raw CR
        "status",
    };
    for (const char* b : bad) {
        bool ok = sb::serve_decode_record(b, (u32)strlen(b), &m);
        CHECKF(!ok, "decoded: %s", b);
        if (ok) sb::record_msg_free(&m);
    }
    // An embedded NUL.
    const char nul[] = "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tc\0l\t0\t0";
    CHECK(!sb::serve_decode_record(nul, sizeof(nul) - 1, &m));
    vec_free(&line);
}

TEST(test_serve_record_no_daemon, "serve: serve_record without a daemon is cheap and silent") {
    char cache[BUF];
    test_temp_path8("serve-nodaemon-cache", cache, BUF);
    CHECK(dir_create_all(cache));
    const char* argv[] = {"clang-cl", "-c", "a.cpp"};
    const char* deps[] = {"C:\\x\\a.cpp"};
    sb::CompileRecord r = {};
    r.cwd = "C:\\x";
    r.root = "C:\\x";
    r.obj = "a.obj";
    r.argc = 3;
    r.argv = argv;
    r.dep_count = 1;
    r.deps = deps;
    sb::serve_record(cache, &r);    // warm up (crypto provider, ...)
    const u32 n = 200;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (u32 i = 0; i < n; i++) sb::serve_record(cache, &r);
    QueryPerformanceCounter(&t1);
    double us = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)f.QuadPart / n;
    if (g_verbose) printf("    serve_record without a daemon: %.1f us\n", us);
    CHECKF(us < 1000.0, "serve_record without a daemon took %.1f us", us);
    Vec<char> text = {};
    CHECK(!sb::serve_status(cache, &text));
    CHECK(!sb::serve_stop(cache));
    vec_free(&text);
}

// ---- end to end ----------------------------------------------------------------------------------------------

struct Ctx {
    char base[BUF];
    char cache[BUF];
    char cache2[BUF];           // a second cache: fresh (non-cached) compiles to compare objects with
    char slot_env[64];
    char cache_env[BUF + 32];
    char cache2_env[BUF + 32];
};

bool ctx_init(Ctx* c, const char* name) {
    *c = {};
    char tmp[BUF];
    test_temp_path8(name, tmp, BUF);
    if (!tmp[0] || !dir_create_all(tmp)) return false;
    wchar_t w[BUF], lw[BUF];
    if (!wide_from_utf8(w, BUF, tmp)) return false;
    DWORD n = GetLongPathNameW(w, lw, BUF);
    if (n == 0 || n >= BUF || !utf8_from_wide(c->base, BUF, lw)) return false;
    snprintf(c->cache, BUF, "%s\\cache", c->base);
    snprintf(c->cache2, BUF, "%s\\cache2", c->base);
    snprintf(c->cache_env, sizeof(c->cache_env), "SIMPBUILD_DIR=%s", c->cache);
    snprintf(c->cache2_env, sizeof(c->cache2_env), "SIMPBUILD_DIR=%s", c->cache2);
    snprintf(c->slot_env, sizeof(c->slot_env), "SIMPBUILD_SLOT_NAME=sbtest-serve-%lu", GetCurrentProcessId());
    return dir_create_all(c->cache);
}

void make_env(const Ctx* c, const char** env, u32* n, const char* extra, bool second_cache = false) {
    const char* e[] = {second_cache ? c->cache2_env : c->cache_env, c->slot_env, "SIMPBUILD_ROOT=",
                       "SIMPBUILD_DISABLE=", "SIMPBUILD_REMAP=", "SIMPBUILD_MAX_SIZE=", "SIMPBUILD_JOBS=4", "CL=",
                       "_CL_=", "CCC_OVERRIDE_OPTIONS="};
    *n = 0;
    for (const char* s : e) env[(*n)++] = s;
    if (extra) env[(*n)++] = extra;
}

bool sb_run(const Ctx* c, const char* cwd, const char* const* args, u32 n, ProcResult* r, const char* extra = nullptr,
            bool second_cache = false, u32 flags = 0) {
    const char* env[16];
    u32 envc = 0;
    make_env(c, env, &envc, extra, second_cache);
    ProcOpts o = {};
    o.exe = SB_EXE;
    o.args = args;
    o.arg_count = n;
    o.cwd = cwd;
    o.env = env;
    o.env_count = envc;
    o.flags = PROC_STDERR_MERGED | flags;
    o.timeout_ms = 120000;
    *r = {};
    proc_run(&o, r);
    if (!r->started) check_failed(__FILE__, __LINE__, "simpbuild didn't start: %s", r->error);
    return r->started;
}

u64 unix_ms_now() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    u64 t = (u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
    return (t - 116444736000000000ull) / 10000ull;
}

// Writes a file; old = dated a minute back (outside simpbuild's 2 s "being edited" window).
bool put(const char* path, const char* text, bool old = true) {
    char dir[BUF];
    path_dir_of(dir, BUF, path);
    if (!dir[0] || !dir_create_all(dir)) return false;
    if (!file_write_atomic(path, text, (u32)strlen(text))) return false;
    return !old || file_set_mtime_ms(path, unix_ms_now() - 60000);
}

// Events of the cache's log named `ev` ("prewarm", "hit", ...); *last = the last event's name.
u32 count_events(const char* cache, const char* ev, char* last = nullptr, u32 last_cap = 0) {
    char path[BUF];
    snprintf(path, BUF, "%s\\log\\events.log", cache);
    if (last) last[0] = 0;
    u32 len = 0;
    char* t = test_read_file(path, &len);
    if (!t) return 0;
    u32 count = 0;
    for (char* p = t; *p;) {
        char* nl = strchr(p, '\n');
        if (nl) *nl = 0;
        const char* s = strchr(p, ' ');     // "<unix ms> <event> <ms> <detail>"
        if (s) {
            s++;
            const char* e = strchr(s, ' ');
            u32 n = e ? (u32)(e - s) : (u32)strlen(s);
            if (n == strlen(ev) && memcmp(s, ev, n) == 0) count++;
            if (last) str_copy_n(last, last_cap, s, n);
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(t);
    return count;
}

// A scratch worktree: .git, src\a.cpp (includes inc\h.h), src\inc\h.h, src\other.h (nobody includes it), build\obj.
bool make_tree(const Ctx* c, const char* name, char* wt) {
    snprintf(wt, BUF, "%s\\%s", c->base, name);
    char p[BUF];
    snprintf(p, BUF, "%s\\.git", wt);
    bool ok = dir_create_all(p);
    snprintf(p, BUF, "%s\\src\\a.cpp", wt);
    ok = ok && put(p, "#include \"h.h\"\nint f() { return H_VALUE; }\n");
    snprintf(p, BUF, "%s\\src\\inc\\h.h", wt);
    ok = ok && put(p, "#define H_VALUE 1\n");
    snprintf(p, BUF, "%s\\src\\other.h", wt);
    ok = ok && put(p, "#define OTHER 1\n");
    snprintf(p, BUF, "%s\\build\\obj", wt);
    ok = ok && dir_create_all(p);
    if (!ok) check_failed(__FILE__, __LINE__, "can't create %s", wt);
    return ok;
}

struct Compile {
    char cwd[BUF], inc[BUF], mt[BUF], mf[BUF], fo[BUF], src[BUF], obj_abs[BUF], dep_abs[BUF];
    const char* args[16];
    u32 n;
};

void compile_init(Compile* k, const char* wt, bool prewarm = false) {
    *k = {};
    snprintf(k->cwd, BUF, "%s\\build", wt);
    snprintf(k->inc, BUF, "-I%s\\src\\inc", wt);
    snprintf(k->mt, BUF, "-clang:-MTobj\\a.cpp.obj");
    snprintf(k->mf, BUF, "-clang:-MFobj\\a.cpp.obj.d");
    snprintf(k->fo, BUF, "/Foobj\\a.cpp.obj");
    snprintf(k->src, BUF, "%s\\src\\a.cpp", wt);
    snprintf(k->obj_abs, BUF, "%s\\obj\\a.cpp.obj", k->cwd);
    snprintf(k->dep_abs, BUF, "%s\\obj\\a.cpp.obj.d", k->cwd);
    k->args[k->n++] = "cc";
    if (prewarm) k->args[k->n++] = "--prewarm";
    const char* rest[] = {"clang-cl", "/nologo", "-TP", k->inc, "/Z7", "-clang:-MD", k->mt, k->mf, k->fo,
                          "-c", "--", k->src};
    for (const char* a : rest) k->args[k->n++] = a;
}

bool run_ok(const Ctx* c, const Compile* k, const char* extra = nullptr, bool second_cache = false) {
    ProcResult r;
    if (!sb_run(c, k->cwd, k->args, k->n, &r, extra, second_cache)) return false;
    bool ok = r.exit_code == 0;
    CHECKF(ok, "exit %u: %s", r.exit_code, r.out.data ? r.out.data : "");
    proc_result_free(&r);
    return ok;
}

char* read_all(const char* path, u32* len) {
    *len = 0;
    return test_read_file(path, len);
}

// The object a non-cached compile of k gives (a miss in the second, fresh cache).
char* fresh_object(const Ctx* c, const Compile* k, u32* len) {
    *len = 0;
    char second_cache_dir[BUF];
    snprintf(second_cache_dir, BUF, "%s\\m", c->cache2);
    if (path_is_dir(second_cache_dir)) {
        const char* clear[] = {"clear"};
        ProcResult r;
        if (sb_run(c, c->base, clear, 1, &r, nullptr, true)) proc_result_free(&r);
    }
    file_delete(k->obj_abs);
    if (!run_ok(c, k, nullptr, true)) return nullptr;
    char last[32];
    count_events(c->cache2, "miss", last, sizeof(last));
    CHECKF(strcmp(last, "miss") == 0, "fresh compile was a %s", last);
    return read_all(k->obj_abs, len);
}

// The daemon as a child of this test (its kill-on-close job ends it if the test dies).
struct Daemon {
    Proc p;
    bool started;
};

bool status_text(const Ctx* c, Vec<char>* text) {
    text->count = 0;
    return sb::serve_status(c->cache, text) && text->data;
}

bool daemon_start(const Ctx* c, Daemon* d, const char* extra_env = nullptr) {
    *d = {};
    const char* env[16];
    u32 envc = 0;
    make_env(c, env, &envc, extra_env);
    const char* args[] = {"serve"};
    ProcOpts o = {};
    o.exe = SB_EXE;
    o.args = args;
    o.arg_count = 1;
    o.cwd = c->base;
    o.env = env;
    o.env_count = envc;
    char err[256] = "";
    d->started = proc_spawn(&d->p, &o, err, sizeof(err));
    CHECKF(d->started, "serve didn't start: %s", err);
    if (!d->started) return false;
    Vec<char> text = {};
    bool up = false;
    for (u32 i = 0; i < 200 && !up; i++) {
        up = status_text(c, &text);
        if (!up) Sleep(25);
    }
    vec_free(&text);
    CHECKF(up, "serve doesn't answer");
    return up;
}

void daemon_end(const Ctx* c, Daemon* d) {
    if (!d->started) return;
    i32 code = -1;
    if (!proc_wait(&d->p, 0, &code)) {
        sb::serve_stop(c->cache);
        CHECKF(proc_wait(&d->p, 15000, &code), "serve still running after --stop");
    }
    proc_close(&d->p);
    d->started = false;
}

// Polls until the text of `serve --status` contains `want` (bounded).
bool wait_status(const Ctx* c, const char* want, u32 ms) {
    Vec<char> text = {};
    bool found = false;
    for (u32 t = 0; t < ms && !found; t += 50) {
        found = status_text(c, &text) && strstr(text.data, want);
        if (!found) Sleep(50);
    }
    if (!found) check_failed(__FILE__, __LINE__, "status never showed '%s':\n%s", want, text.data ? text.data : "");
    vec_free(&text);
    return found;
}

TEST(test_serve_e2e_prewarm, "serve e2e: record, header edit prewarmed, next build hits, status, stop") {
    Ctx c;
    CHECK(ctx_init(&c, "serve-e2e"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", wt)) return;
    Compile k;
    compile_init(&k, wt);
    Daemon d;
    if (!daemon_start(&c, &d)) return;

    // A compile through simpbuild cc is recorded (the record is acknowledged before cc exits).
    if (run_ok(&c, &k)) {
        CHECK(count_events(c.cache, "miss") == 1);
        wait_status(&c, "records          1 ", 5000);
        wait_status(&c, "watched roots    1 of 1", 5000);

        // Edit a header a.cpp includes: a prewarm compiles it with the new header.
        char hp[BUF];
        snprintf(hp, BUF, "%s\\src\\inc\\h.h", wt);
        u64 t0 = GetTickCount64();
        CHECK(put(hp, "#define H_VALUE 2\n", false));
        bool prewarmed = false;
        for (u32 i = 0; i < 600 && !prewarmed; i++) {
            prewarmed = count_events(c.cache, "prewarm") >= 1;
            if (!prewarmed) Sleep(50);
        }
        u64 latency = GetTickCount64() - t0;
        CHECKF(prewarmed, "no prewarm 30 s after the header edit");
        if (g_verbose) printf("    save -> prewarm stored: %llu ms\n", (unsigned long long)latency);
        wait_status(&c, "done 1, failed 0, running 0", 10000);

        // The build after the edit is a hit, with exactly the object a non-cached compile gives.
        char last[32];
        file_delete(k.obj_abs);
        if (run_ok(&c, &k)) {
            count_events(c.cache, "hit", last, sizeof(last));
            CHECKF(strcmp(last, "hit") == 0, "after the prewarm: %s", last);
            u32 hit_len = 0, fresh_len = 0;
            char* hit = read_all(k.obj_abs, &hit_len);
            char* fresh = fresh_object(&c, &k, &fresh_len);
            CHECKF(hit && fresh && hit_len == fresh_len && memcmp(hit, fresh, hit_len) == 0,
                   "prewarmed object differs from a fresh compile (%u vs %u bytes)", hit_len, fresh_len);
            free(hit);
            free(fresh);
        }

        // Files nobody depends on, outputs and build dirs: no prewarm.
        u32 before = count_events(c.cache, "prewarm");
        char p[BUF];
        snprintf(p, BUF, "%s\\src\\other.h", wt);
        CHECK(put(p, "#define OTHER 2\n", false));
        snprintf(p, BUF, "%s\\build\\inc\\h.h", wt);
        CHECK(put(p, "#define H_VALUE 3\n", false));
        snprintf(p, BUF, "%s\\src\\inc\\h.h.tmp", wt);
        CHECK(put(p, "x\n", false));
        Sleep(3500);
        CHECKF(count_events(c.cache, "prewarm") == before, "prewarm without a relevant change");
        wait_status(&c, "done 1, failed 0, running 0, queued 0, waiting 0", 1000);

        // serve_record with a daemon (from this process; the record has no root: never watched).
        const char* argv[] = {"clang-cl", "-c", "x.cpp"};
        const char* deps[] = {"C:\\x\\x.cpp"};
        sb::CompileRecord r = {};
        r.cwd = c.base;
        r.root = "";
        r.obj = "x.obj";
        r.argc = 3;
        r.argv = argv;
        r.dep_count = 1;
        r.deps = deps;
        const u32 n = 100;
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        for (u32 i = 0; i < n; i++) sb::serve_record(c.cache, &r);
        QueryPerformanceCounter(&b);
        double us = (double)(b.QuadPart - a.QuadPart) * 1e6 / (double)f.QuadPart / n;
        if (g_verbose) printf("    serve_record with a daemon: %.1f us\n", us);
        wait_status(&c, "records          2 ", 2000);
    }

    // --status / --stop through the command line.
    ProcResult pr;
    const char* st[] = {"serve", "--status"};
    if (sb_run(&c, c.base, st, 2, &pr)) {
        CHECKF(pr.exit_code == 0 && pr.out.data && strstr(pr.out.data, "records") && strstr(pr.out.data, "prewarms"),
               "status: %s", pr.out.data ? pr.out.data : "");
        proc_result_free(&pr);
    }
    const char* again[] = {"serve"};
    if (sb_run(&c, c.base, again, 1, &pr)) {     // a second daemon for the same cache refuses to start
        CHECKF(pr.exit_code == 1 && pr.out.data && strstr(pr.out.data, "already running"), "second serve: %u %s",
               pr.exit_code, pr.out.data ? pr.out.data : "");
        proc_result_free(&pr);
    }
    const char* stop[] = {"serve", "--stop"};
    if (sb_run(&c, c.base, stop, 2, &pr)) {
        CHECKF(pr.exit_code == 0, "stop: %u %s", pr.exit_code, pr.out.data ? pr.out.data : "");
        proc_result_free(&pr);
    }
    i32 code = -1;
    CHECKF(proc_wait(&d.p, 15000, &code) && code == 0, "daemon exit %d", code);
    if (sb_run(&c, c.base, st, 2, &pr)) {
        CHECKF(pr.exit_code == 1, "status after stop: %u", pr.exit_code);
        proc_result_free(&pr);
    }
    daemon_end(&c, &d);
}

// Suspends / resumes every thread of a process (the daemon: so its watch buffer overflows).
void process_suspend(u32 pid, bool suspend) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = {};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (suspend) SuspendThread(t);
        else ResumeThread(t);
        CloseHandle(t);
    }
    CloseHandle(snap);
}

TEST(test_serve_e2e_overflow, "serve e2e: a watch buffer overflow prewarms the root's records") {
    Ctx c;
    CHECK(ctx_init(&c, "serve-overflow"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", wt)) return;
    Compile k;
    compile_init(&k, wt);
    Daemon d;
    if (!daemon_start(&c, &d, "SIMPBUILD_SERVE_WATCH_BUF=1024")) return;
    if (run_ok(&c, &k) && wait_status(&c, "watched roots    1 of 1", 5000)) {
        // Many changes while the daemon can't read them: the 1 KB buffer overflows.
        process_suspend(d.p.pid, true);
        char p[BUF];
        for (u32 i = 0; i < 300; i++) {
            snprintf(p, BUF, "%s\\src\\flood\\a_file_with_a_long_name_to_fill_the_buffer_%u.h", wt, i);
            put(p, "x\n", false);
        }
        process_suspend(d.p.pid, false);
        wait_status(&c, ", overflows ", 5000);
        // Its record is prewarmed: nothing changed for it, so the prewarm finds the key cached and stores nothing.
        wait_status(&c, "done 1, failed 0, running 0", 15000);
        CHECK(count_events(c.cache, "prewarm") == 0);
    }
    daemon_end(&c, &d);
}

bool send_raw(const char* pipe, const char* data, u32 len, bool read_reply) {
    char err[256];
    void* h = pipe_connect(pipe, 0, err, sizeof(err));
    if (!h) return false;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool ok = pipe_write_all(h, data, len, ev, 5000);
    if (ok && read_reply) {
        char buf[64];
        u32 n = 0;
        ok = pipe_io(h, buf, sizeof(buf), false, ev, &n, 2000);
    }
    CloseHandle(ev);
    CloseHandle((HANDLE)h);
    return ok;
}

TEST(test_serve_e2e_malformed, "serve e2e: malformed pipe messages are dropped, the daemon keeps running") {
    Ctx c;
    CHECK(ctx_init(&c, "serve-bad"));
    Daemon d;
    if (!daemon_start(&c, &d)) return;
    char pipe[256];
    sb::serve_pipe_name(c.cache, pipe, sizeof(pipe));

    const char* lines[] = {
        "\n",
        "hello\n",
        "rec\n",
        "rec\tgarbage\n",
        "rec\t1\tK:\\w\tK:\\w\to.obj\t5\tcl\t0\t0\n",
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tcl\t0\t3\tK:\\a\n",
        "rec\t1\tK:\\w\t\\\\?\\\tC%zz\t1\tcl\t0\t0\n",
        "status extra\n",
        "rec\t1\tK:\\w\tK:\\w\to.obj\t1\tcl\t0\t0",          // unterminated, then the client leaves
    };
    for (const char* l : lines) CHECKF(send_raw(pipe, l, (u32)strlen(l), false), "send %s", l);
    // Binary junk, a line over the limit, many lines in one write.
    char junk[4096];
    for (u32 i = 0; i < sizeof(junk); i++) junk[i] = (char)(i * 7 + 3);
    CHECK(send_raw(pipe, junk, sizeof(junk), false));
    {
        Vec<char> big = {};
        sb::vec_append_str(&big, "rec\t1\t");
        for (u32 i = 0; i < (sb::SERVE_MAX_LINE + 1024) / 64; i++)
            sb::vec_append_str(&big, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        sb::vec_append_str(&big, "\nping\n");
        CHECK(send_raw(pipe, big.data, big.count, true));      // the overlong line is skipped, ping answered
        vec_free(&big);
    }
    {
        Vec<char> many = {};
        for (u32 i = 0; i < 2000; i++) sb::vec_append_str(&many, "rec\t1\tK:\\w\n");
        CHECK(send_raw(pipe, many.data, many.count, false));
        vec_free(&many);
    }
    // A record whose root doesn't exist: kept, never watched, nothing breaks.
    const char* argv[] = {"clang-cl", "-c", "x.cpp"};
    const char* deps[] = {"Q:\\nowhere\\x.cpp"};
    sb::CompileRecord r = {};
    r.cwd = "Q:\\nowhere";
    r.root = "Q:\\nowhere";
    r.obj = "x.obj";
    r.argc = 3;
    r.argv = argv;
    r.dep_count = 1;
    r.deps = deps;
    sb::serve_record(c.cache, &r);
    // Many clients at once.
    for (u32 i = 0; i < 100; i++) sb::serve_record(c.cache, &r);

    i32 code;
    CHECK(!proc_wait(&d.p, 0, &code));
    Vec<char> text = {};
    CHECK(status_text(&c, &text));
    CHECKF(text.data && strstr(text.data, "bad messages") && strstr(text.data, "records          1 "), "%s",
           text.data ? text.data : "");
    CHECKF(text.data && strstr(text.data, "not watched"), "%s", text.data ? text.data : "");
    vec_free(&text);
    daemon_end(&c, &d);
}

TEST(test_serve_cc_prewarm_alone, "serve e2e: cc --prewarm without a daemon stores, touches no outputs") {
    Ctx c;
    CHECK(ctx_init(&c, "serve-prewarm"));
    char wt[BUF];
    if (!make_tree(&c, "wt1", wt)) return;
    Compile kp, k;
    compile_init(&kp, wt, true);
    compile_init(&k, wt);

    ProcResult r;
    if (!sb_run(&c, kp.cwd, kp.args, kp.n, &r)) return;
    CHECKF(r.exit_code == 0 && r.out.count == 0, "prewarm: exit %u, output %s", r.exit_code,
           r.out.data ? r.out.data : "");
    proc_result_free(&r);
    CHECK(!path_is_file(k.obj_abs) && !path_is_file(k.dep_abs));
    CHECK(count_events(c.cache, "prewarm") == 1);
    // Nothing left behind in the object's folder.
    char pattern[BUF];
    snprintf(pattern, BUF, "%s\\obj\\*", k.cwd);
    wchar_t wp[BUF];
    wide_from_utf8(wp, BUF, pattern);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(wp, &fd);
    u32 files = 0;
    if (f != INVALID_HANDLE_VALUE) {
        do files += !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    CHECKF(files == 0, "%u files left in obj\\", files);

    // Already cached: a second prewarm does nothing.
    if (sb_run(&c, kp.cwd, kp.args, kp.n, &r)) {
        CHECK(r.exit_code == 0);
        proc_result_free(&r);
    }
    CHECK(count_events(c.cache, "prewarm") == 1);

    // The real compile hits, with the object a non-cached compile gives; cc works without a daemon.
    if (run_ok(&c, &k)) {
        char last[32];
        count_events(c.cache, "hit", last, sizeof(last));
        CHECKF(strcmp(last, "hit") == 0, "after cc --prewarm: %s", last);
        CHECK(path_is_file(k.dep_abs));
        u32 hit_len = 0, fresh_len = 0;
        char* hit = read_all(k.obj_abs, &hit_len);
        char* fresh = fresh_object(&c, &k, &fresh_len);
        CHECKF(hit && fresh && hit_len == fresh_len && memcmp(hit, fresh, hit_len) == 0,
               "prewarmed object differs from a fresh compile (%u vs %u bytes)", hit_len, fresh_len);
        free(hit);
        free(fresh);
    }

    // Not cacheable (/E): nothing at all, no output.
    const char* eargs[] = {"cc", "--prewarm", "clang-cl", "/nologo", "-TP", k.inc, "/E", k.src};
    if (sb_run(&c, k.cwd, eargs, ARRAY_COUNT(eargs), &r)) {
        CHECKF(r.exit_code == 0 && r.out.count == 0, "prewarm /E: exit %u, output %s", r.exit_code,
               r.out.data ? r.out.data : "");
        proc_result_free(&r);
    }
}

TEST(test_serve_e2e_detach, "serve e2e: --detach starts one daemon, a second --detach is a no-op") {
    Ctx c;
    CHECK(ctx_init(&c, "serve-detach"));
    ProcResult r;
    const char* det[] = {"serve", "--detach"};
    // PROC_BREAKAWAY_OK: the daemon leaves the job proc_run puts simpbuild in (as it would leave a shell's).
    if (!sb_run(&c, c.base, det, 2, &r, nullptr, false, PROC_BREAKAWAY_OK)) return;
    CHECKF(r.exit_code == 0, "detach: %u %s", r.exit_code, r.out.data ? r.out.data : "");
    proc_result_free(&r);
    Vec<char> t1 = {}, t2 = {};
    CHECK(status_text(&c, &t1));
    if (sb_run(&c, c.base, det, 2, &r, nullptr, false, PROC_BREAKAWAY_OK)) {
        CHECK(r.exit_code == 0);
        proc_result_free(&r);
    }
    CHECK(status_text(&c, &t2));
    // Same daemon (same pid line).
    const char* e1 = t1.data ? strchr(t1.data, ',') : nullptr;
    const char* e2 = t2.data ? strchr(t2.data, ',') : nullptr;
    CHECK(e1 && e2 && strncmp(e1, e2, 16) == 0);
    vec_free(&t1);
    vec_free(&t2);
    CHECK(sb::serve_stop(c.cache));
    CHECK(!status_text(&c, &t1));
    vec_free(&t1);
}

}   // namespace
