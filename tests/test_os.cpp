#include "os/disk.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include "zc/test.h"
#include "test_util.h"
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace sb;
static constexpr u32 CAP = sb::PATH_CAP;

namespace sb {
extern u32 g_tc_runs;
}

// ---- helpers ---------------------------------------------------------------------------------------------------

static void mkdirs(const char* dir) { CHECKF(dir_create_all(dir), "mkdir %s", dir); }

static void write_file(const char* path, const char* text) {
    CHECKF(file_write_atomic_ex(path, text, strlen(text), ATOMIC_CREATE_DIRS, nullptr, 0), "write %s", path);
}

// ---- paths / root ----------------------------------------------------------------------------------------------

// "\x\y" from K:\w: the same drive. Linux has one root.
#ifdef _WIN32
#define ROOTED "K:\\x\\y"
#else
#define ROOTED "/x/y"
#endif

TEST(test_os_path_absolute, "os: path_absolute") {
    char out[CAP];
    path_absolute("src/../a.cpp", np("K:\\w"), out, sizeof(out));
    CHECKF(!strcmp(out, np("K:\\w\\a.cpp")), "%s", out);
    path_absolute(np("C:/x/./y"), np("K:\\w"), out, sizeof(out));
    CHECKF(!strcmp(out, np("C:\\x\\y")), "%s", out);
    path_absolute(np("\\x\\y"), np("K:\\w"), out, sizeof(out));
    CHECKF(!strcmp(out, ROOTED), "%s", out);
    path_absolute("", np("K:\\w\\"), out, sizeof(out));
    CHECKF(!strcmp(out, np("K:\\w")), "%s", out);
    char small[8];
    path_absolute("abcdef", np("K:\\w"), small, sizeof(small));
    CHECKF(small[0] == 0, "%s", small);
}

TEST(test_os_cwd_path_long, "os: cwd_get, path_long") {
    char cwd[CAP], lng[CAP];
    CHECK(cwd_get(cwd, sizeof(cwd)));
    CHECK(path_is_absolute(cwd));
    CHECK(path_long(".", lng, sizeof(lng)));
    CHECKF(path_same(lng, cwd), "%s vs %s", lng, cwd);
    char base[CAP], dir[CAP];
    test_temp_path8("pl", base, sizeof(base));
    snprintf(dir, sizeof(dir), "%s" SB_SEP "Some Long Directory Name", base);
    mkdirs(dir);
    char in[CAP];
    snprintf(in, sizeof(in), "%s/Some Long Directory Name/./", base);
    CHECK(path_long(in, lng, sizeof(lng)));
    char want[CAP];
    CHECK(path_long(dir, want, sizeof(want)));
    CHECKF(!strcmp(lng, want), "%s vs %s", lng, want);
    CHECK(strstr(lng, "~") == nullptr);
    snprintf(in, sizeof(in), "%s" SB_SEP "missing", base);
    CHECK(!path_long(in, lng, sizeof(lng)));
    // A path longer than MAX_PATH.
    char deep[CAP];
    str_copy(deep, sizeof(deep), base);
    for (int i = 0; i < 12; i++) str_append(deep, sizeof(deep), SB_SEP "abcdefghijklmnopqrstuvwxyz");
    CHECK(dir_create_all(deep));
    CHECK(strlen(deep) > 260);
    CHECK(path_long(deep, lng, sizeof(lng)));
    char deep_long[CAP];
    CHECK(path_long(base, deep_long, sizeof(deep_long)));
    CHECKF(path_under(lng, deep_long, nullptr) && strlen(lng) > 260 && path_is_absolute(lng), "%s", lng);
}

TEST(test_os_root_detect, "os: root_detect") {
    EnvKeep keep("SIMPBUILD_ROOT");
    env_set("SIMPBUILD_ROOT", nullptr);
    char base[CAP], t[CAP], p[CAP], out[CAP];
    test_temp_path8("root", t, sizeof(t));
    mkdirs(t);
    CHECK(path_long(t, base, sizeof(base)));

    // .git directory, found from a subdirectory.
    char repo[CAP], sub[CAP];
    snprintf(repo, sizeof(repo), "%s" SB_SEP "repository", base);
    snprintf(p, sizeof(p), "%s" SB_SEP ".git", repo);
    mkdirs(p);
    snprintf(sub, sizeof(sub), "%s" SB_SEP "longsubdirectoryname" SB_SEP "deeper", repo);
    mkdirs(sub);
    CHECK(root_detect(nullptr, sub, out, sizeof(out)));
    CHECKF(!strcmp(out, repo), "%s vs %s", out, repo);
    CHECK(root_detect("", repo, out, sizeof(out)) && !strcmp(out, repo));

    // Nested worktree with a .git file: the nearest wins.
    char wt[CAP], wsub[CAP];
    snprintf(wt, sizeof(wt), "%s" SB_SEP ".overseer" SB_SEP "worktrees" SB_SEP "w1", repo);
    snprintf(p, sizeof(p), "%s" SB_SEP ".git", wt);
    write_file(p, "gitdir: ../../../.git/worktrees/w1\n");
    snprintf(wsub, sizeof(wsub), "%s" SB_SEP "src", wt);
    mkdirs(wsub);
    CHECK(root_detect(nullptr, wsub, out, sizeof(out)));
    CHECKF(!strcmp(out, wt), "%s vs %s", out, wt);
    CHECK(root_detect(nullptr, wt, out, sizeof(out)) && !strcmp(out, wt));

    // Explicit, then env.
    CHECK(root_detect(sub, wsub, out, sizeof(out)) && !strcmp(out, sub));
    env_set("SIMPBUILD_ROOT", sub);
    CHECK(root_detect(nullptr, wsub, out, sizeof(out)) && !strcmp(out, sub));
    CHECK(root_detect(wt, wsub, out, sizeof(out)) && !strcmp(out, wt));
    env_set("SIMPBUILD_ROOT", nullptr);

    // None below the temp dir (an ancestor of %TEMP% could have one: then it's not ours).
    char none[CAP];
    snprintf(none, sizeof(none), "%s" SB_SEP "none" SB_SEP "x", base);
    mkdirs(none);
    bool found = root_detect(nullptr, none, out, sizeof(out));
    CHECKF(!found || !path_under(out, base, nullptr), "%s", out);
    snprintf(p, sizeof(p), "%s" SB_SEP "missing", base);
    CHECK(!root_detect(nullptr, p, out, sizeof(out)));

#ifdef _WIN32
    // 8.3 input -> long output.
    wchar_t wsubw[CAP], shortw[CAP];
    wide_from_utf8(wsubw, CAP, sub);
    DWORD n = GetShortPathNameW(wsubw, shortw, CAP);
    char short8[CAP];
    utf8_from_wide(short8, sizeof(short8), shortw);
    if (n && n < CAP && strcmp(short8, sub) != 0) {
        CHECK(root_detect(nullptr, short8, out, sizeof(out)));
        CHECKF(!strcmp(out, repo), "%s from %s", out, short8);
        CHECK(root_detect(short8, nullptr, out, sizeof(out)) && !strcmp(out, sub));
    } else if (g_verbose) {
        printf("    (no 8.3 names on this volume: short path check skipped)\n");
    }
#endif
}

// ---- file identity ---------------------------------------------------------------------------------------------

TEST(test_os_identity, "os: file identity") {
    char t[CAP], base[CAP];
    test_temp_path8("id", t, sizeof(t));
    mkdirs(t);
    CHECK(path_long(t, base, sizeof(base)));
    char r1[CAP], r2[CAP], a1[CAP], a2[CAP], out1[CAP], tm[CAP], miss[CAP];
    snprintf(r1, sizeof(r1), "%s" SB_SEP "w1", base);
    snprintf(r2, sizeof(r2), "%s" SB_SEP "w2", base);
    snprintf(a1, sizeof(a1), "%s" SB_SEP "src" SB_SEP "a.h", r1);
    snprintf(a2, sizeof(a2), "%s" SB_SEP "src" SB_SEP "a.h", r2);
    snprintf(out1, sizeof(out1), "%s" SB_SEP "outside.h", base);
    snprintf(tm, sizeof(tm), "%s" SB_SEP "time.h", r1);
    snprintf(miss, sizeof(miss), "%s" SB_SEP "missing.h", r1);
    write_file(a1, "int a;\n");
    write_file(a2, "int a;\n");
    write_file(out1, "int o;\n");
    write_file(tm, "const char* t = __TIMESTAMP__;\n");
    const u64 old = now_filetime() - 10ull * 60 * 10000000;     // 10 minutes ago
    set_mtime(a1, old);
    set_mtime(a2, old - 12345);
    set_mtime(out1, old);
    set_mtime(tm, old);

    IdCtx c1, c2;
    id_init(&c1, r1, now_filetime() - 2ull * 10000000);
    id_init(&c2, r2, 0);
    Digest d1, d2, d;
    u32 f1 = 0, f2 = 0, f = 0;
    CHECK(file_identity(&c1, a1, &d1, &f1));
    CHECK(file_identity(&c2, a2, &d2, &f2));
    CHECK(digest_eq(d1, d2));                                   // content: same in both worktrees
    CHECKF(f1 == ID_CONTENT && f2 == ID_CONTENT, "%u %u", f1, f2);

    // Outside the root: stat identity (no read; differs from the content one).
    // On Linux the inode change time counts too, and that can't be set: the file was "modified" just now.
    CHECK(file_identity(&c1, out1, &d, &f));
#ifdef _WIN32
    CHECKF(f == 0, "%u", f);
#else
    CHECKF(f == ID_TOO_NEW, "%u", f);
#endif
    Digest o1 = d;
    IdCtx c3;
    id_init(&c3, nullptr, 0);
    CHECK(file_identity(&c3, a1, &d, &f) && f == 0 && !digest_eq(d, d1));
    // Same size + mtime, different content: the stat identity doesn't change (Linux: it does).
    sleep_ms(20);
    write_file(out1, "int p;\n");
    set_mtime(out1, old);
#ifdef _WIN32
    CHECK(file_identity(&c3, out1, &d, &f) && digest_eq(d, o1));
#else
    CHECK(file_identity(&c3, out1, &d, &f) && !digest_eq(d, o1));
#endif
    // Different mtime: changes.
    set_mtime(out1, old + 1);
    IdCtx c4;
    id_init(&c4, nullptr, 0);
    CHECK(file_identity(&c4, out1, &d, &f) && !digest_eq(d, o1));
    id_free(&c4);

    // Time macros.
    CHECK(file_identity(&c1, tm, &d, &f));
    CHECKF(f == (ID_CONTENT | ID_TIME_MACRO), "%u", f);

    // Memo: a changed file keeps its first identity within the context; case / separators don't matter.
    write_file(a1, "int b;\n");
    set_mtime(a1, old);
    char upper[CAP];
    str_copy(upper, sizeof(upper), a1);
#ifdef _WIN32
    for (char* q = upper; *q; q++) {
        if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 32);
        if (*q == '\\') *q = '/';
    }
#endif
    CHECK(file_identity(&c1, upper, &d, &f) && digest_eq(d, d1) && f == ID_CONTENT);
    CHECKF(c1.ids.count == 3, "%u", c1.ids.count);
    // A fresh context sees the new content.
    IdCtx c5;
    id_init(&c5, r1, 0);
    CHECK(file_identity(&c5, a1, &d, &f) && !digest_eq(d, d1));
    id_free(&c5);

    // Missing file: false, memoized.
    CHECK(!file_identity(&c1, miss, &d, &f));
    CHECK(digest_is_zero(d) && f == 0);
    write_file(miss, "x");
    CHECK(!file_identity(&c1, miss, &d, &f));
    // A directory isn't a file.
    CHECK(!file_identity(&c3, base, &d, &f));

    // Too new: written now, not_after = now - 2 s.
    char fresh[CAP];
    snprintf(fresh, sizeof(fresh), "%s" SB_SEP "fresh.h", r1);
    write_file(fresh, "int f;\n");
    CHECK(file_identity(&c1, fresh, &d, &f));
    CHECKF(f == (ID_CONTENT | ID_TOO_NEW), "%u", f);
    snprintf(fresh, sizeof(fresh), "%s" SB_SEP "fresh.h", base);
    write_file(fresh, "int f;\n");
    CHECK(file_identity(&c1, fresh, &d, &f));
    CHECKF(f == ID_TOO_NEW, "%u", f);

    // A hash64 collision (simulated: another path's key points at a1's entry) never returns a1's identity.
    char lower_out[CAP];
    snprintf(lower_out, sizeof(lower_out), "%s" SB_SEP "w2" SB_SEP "src" SB_SEP "a.h", base);
    for (char* q = lower_out; *q; q++) *q = path_fold(*q);
    IdCtx c6;
    id_init(&c6, nullptr, 0);
    CHECK(file_identity(&c6, out1, &o1, &f));
    CHECK(hm_put(&c6.memo, hash64_str(lower_out), 0));         // lower_out's key -> out1's entry
    CHECK(file_identity(&c6, a2, &d, &f));
    CHECK(!digest_eq(d, o1));
    Digest d_again;
    CHECK(file_identity(&c6, a2, &d_again, &f) && digest_eq(d, d_again));
    CHECK(file_identity(&c6, out1, &d_again, &f) && digest_eq(o1, d_again));
    CHECKF(c6.ids.count == 2, "%u", c6.ids.count);
    id_free(&c6);

    id_free(&c1);
    id_free(&c2);
    id_free(&c3);
}

// ---- toolchain -------------------------------------------------------------------------------------------------

#ifdef _WIN32
#define SHELL "cmd"
#define A_FOLDER "C:\\Windows"
#define COMPILER "clang-cl"
#define INCLUDE_VAR "INCLUDE"
#else
#define SHELL "sh"
#define A_FOLDER "/usr"
#define COMPILER "clang++"
#define INCLUDE_VAR "CPLUS_INCLUDE_PATH"
#endif

// The compiler's fingerprint as the driver asks for it.
static bool fingerprint(const char* store, const char* compiler, Digest* out, char* err, u32 cap) {
#ifdef _WIN32
    return toolchain_fingerprint(store, compiler, out, err, cap);
#else
    const ToolchainSpec spec = {true, 1, "", "", "", ""};
    return toolchain_fingerprint_ex(store, compiler, &spec, out, err, cap);
#endif
}

TEST(test_os_find_program, "os: find_program") {
    char out[CAP];
    CHECK(find_program(SHELL, out, sizeof(out)));
    const char* base = strrchr(out, SEP);
    CHECKF(path_is_absolute(out) && base && path_same(base + 1, SHELL SB_EXE_EXT), "%s", out);
    char again[CAP];
    CHECK(find_program(out, again, sizeof(again)) && !strcmp(out, again));
    CHECK(!find_program("simpbuild-no-such-program", out, sizeof(out)));
    CHECK(!find_program(np("C:\\no\\such\\program.exe"), out, sizeof(out)));
    CHECK(!find_program(A_FOLDER, out, sizeof(out)));
}

TEST(test_os_toolchain, "os: toolchain fingerprint (compiler on PATH)") {
    char cl[CAP];
    if (!find_program(COMPILER, cl, sizeof(cl))) {
        printf("    " COMPILER " not on PATH: skipped\n");
        return;
    }
    char store[CAP], err[512];
    test_temp_path8("tcstore", store, sizeof(store));
    const u32 runs0 = g_tc_runs;
    const u64 t0 = now_ms();
    Digest a, b;
    CHECKF(fingerprint(store, cl, &a, err, sizeof(err)), "%s", err);
    const u64 t1 = now_ms();
    CHECK(g_tc_runs == runs0 + 1);
    CHECKF(fingerprint(store, cl, &b, err, sizeof(err)), "%s", err);
    const u64 t2 = now_ms();
    CHECK(g_tc_runs == runs0 + 1);
    CHECK(digest_eq(a, b) && !digest_is_zero(a));
    if (g_verbose) printf("    uncached %llu ms, cached %llu ms\n", (unsigned long long)(t1 - t0),
                          (unsigned long long)(t2 - t1));

    // The cache file: digest line, then "<mtime> <dir>" lines.
    char tc[CAP], file[CAP];
    snprintf(tc, sizeof(tc), "%s" SB_SEP "tc", store);
    any_file_in(tc, file, sizeof(file));
    CHECK(file[0] != 0);
    Vec<char> text = {};
    CHECK(file_read(file, &text));
    char hex[65];
    digest_hex(a, hex);
    CHECK(text.count > 66 && !memcmp(text.data, hex, 64) && text.data[64] == '\n');
    if (g_verbose && text.data) printf("%s", text.data);
    CHECKF(text.data && (strstr(text.data, "Include") || strstr(text.data, "include")), "%s", text.data);

    // A parent dir's mtime changed (simulated in the file): -### runs again, same fingerprint, file rewritten.
    if (text.count > 66) {
        char* line = text.data + 65;
        line[0] = line[0] == '1' ? '2' : '1';
        CHECK(file_write_atomic_ex(file, text.data, text.count, 0, nullptr, 0));
        CHECKF(fingerprint(store, cl, &b, err, sizeof(err)), "%s", err);
        CHECK(g_tc_runs == runs0 + 2 && digest_eq(a, b));
        CHECKF(fingerprint(store, cl, &b, err, sizeof(err)), "%s", err);
        CHECK(g_tc_runs == runs0 + 2 && digest_eq(a, b));
    }
    // Truncated / garbage file: rerun.
    CHECK(file_write_atomic_ex(file, hex, 64, 0, nullptr, 0));
    CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b) && g_tc_runs == runs0 + 3);
    vec_free(&text);

    // Environment is part of it.
    {
        EnvKeep keep(INCLUDE_VAR);
        env_set(INCLUDE_VAR, np("C:\\simpbuild-test-include"));
        CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && !digest_eq(a, b));
    }
    CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b));

    CHECK(!fingerprint(store, np("C:\\no\\such\\clang-cl.exe"), &b, err, sizeof(err)) && err[0]);
}

// ---- slots -----------------------------------------------------------------------------------------------------

struct Flag {
    Mutex m;
    CondVar cv;
    bool set;
};

static void flag_set(Flag* f) {
    mutex_lock(&f->m);
    f->set = true;
    cond_wake_all(&f->cv);
    mutex_unlock(&f->m);
}

static void flag_wait(Flag* f) {        // at most 10 s
    const u64 t0 = now_ms();
    mutex_lock(&f->m);
    while (!f->set && now_ms() - t0 < 10000) cond_wait(&f->cv, &f->m, 1000);
    mutex_unlock(&f->m);
}

struct SlotThread {
    Flag got, go;               // slot acquired / may release
    bool wait_go;
    bool ok;
    bool release;               // false: exit holding it (abandoned)
};

static void slot_thread(void* p) {
    SlotThread* t = (SlotThread*)p;
    Slot s;
    t->ok = slot_acquire(&s, 2000);
    flag_set(&t->got);
    if (t->wait_go) flag_wait(&t->go);
    if (t->release) {
        slot_release(&s);
        return;
    }
#ifdef _WIN32
    if (s.h) CloseHandle((HANDLE)s.h);              // handle gone, mutex still owned by this (exiting) thread
#else
    // A process that dies with the slot: the system frees it.
    slot_release(&s);
    const pid_t child = fork();
    if (child == 0) {
        Slot mine;
        _exit(slot_acquire(&mine, 2000) ? 0 : 1);
    }
    int status = 1;
    t->ok = t->ok && child > 0 && waitpid(child, &status, 0) == child && status == 0;
#endif
}

static void* start_slot_thread(SlotThread* t, bool release, bool wait_go) {
    *t = {};
    t->wait_go = wait_go;
    t->release = release;
    void* h = thread_start(slot_thread, t, 0);
    CHECK(h != nullptr);
    flag_wait(&t->got);
    return h;
}

static void end_slot_thread(SlotThread* t, void* th) {
    flag_set(&t->go);
    if (th) thread_join(th);
}

TEST(test_os_slots, "os: job slots") {
    EnvKeep k1("SIMPBUILD_SLOT_NAME"), k2("SIMPBUILD_JOBS");
    char name[64];
    snprintf(name, sizeof(name), "simpbuild-test-%u-%llu", test_pid(), (unsigned long long)now_ms());
    env_set("SIMPBUILD_SLOT_NAME", name);
    env_set("SIMPBUILD_JOBS", "2");
    CHECK(slots_count() == 2);

    // Two holders (mutex ownership is per thread: each on its own thread), the third times out.
    SlotThread a, b;
    void* ta = start_slot_thread(&a, true, true);
    void* tb = start_slot_thread(&b, true, true);
    CHECK(a.ok && b.ok);
    Slot s;
    const u64 t0 = now_ms();
    CHECK(!slot_acquire(&s, 100));
    CHECK(s.h == nullptr);
    CHECK(now_ms() - t0 >= 90);
    slot_release(&s);                               // safe on a slot not held
    end_slot_thread(&a, ta);
    CHECK(slot_acquire(&s, 1000));
    CHECK(s.h != nullptr);
    slot_release(&s);
    CHECK(s.h == nullptr);
    end_slot_thread(&b, tb);

    // Abandoned (holder exited without releasing): acquired.
    env_set("SIMPBUILD_JOBS", "1");
    snprintf(name, sizeof(name), "simpbuild-test-ab-%u-%llu", test_pid(), (unsigned long long)now_ms());
    env_set("SIMPBUILD_SLOT_NAME", name);
    SlotThread c;
    void* tc = start_slot_thread(&c, false, false);
    end_slot_thread(&c, tc);
    CHECK(c.ok);
    CHECK(slot_acquire(&s, 1000));
    slot_release(&s);

#ifdef _WIN32
    const u32 cores = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#else
    const u32 cores = (u32)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    u32 want = cores > 2 ? cores - 2 : 1u;
    if (want > 64) want = 64;
    env_set("SIMPBUILD_JOBS", nullptr);
    CHECK(slots_count() == want);
    env_set("SIMPBUILD_JOBS", "0");
    u32 n = slots_count();
    CHECK(n == want);
    env_set("SIMPBUILD_JOBS", "65");
    CHECK(slots_count() == n);
    env_set("SIMPBUILD_JOBS", "64");
    CHECK(slots_count() == 64);
}

// ---- processes -------------------------------------------------------------------------------------------------

TEST(test_os_cmdline_roundtrip, "os: cmdline_from_argv round trip") {
    const char* argv[] = {
        "C:\\Program Files\\x\\clang-cl.exe", "plain", "with space", "", "quote\"inside", "trail\\", "trail space\\",
        "\\\\server\\share\\", "a\\\\\"b", "tab\there", "-DX=\"y z\"", "/Fo:C:\\out dir\\",
    };
    const int n = (int)(sizeof(argv) / sizeof(argv[0]));
    Vec<char> cmd = {};
    cmdline_from_argv(&cmd, n, argv);
    Vec<char*> back = {};
    CHECK(cmdline_split(cmd.data, &back));
    CHECKF((int)back.count == n, "%u: %s", back.count, cmd.data);
    for (u32 i = 0; i < back.count; i++) {
        if ((int)i < n) CHECKF(!strcmp(back.data[i], argv[i]), "%u: '%s' vs '%s'", i, back.data[i], argv[i]);
        free(back.data[i]);
    }
    vec_free(&back);
#ifdef _WIN32
    wchar_t* w = wide_dup(cmd.data);
    int argc = 0;
    wchar_t** sys = CommandLineToArgvW(w, &argc);
    CHECKF(argc == n, "%d: %s", argc, cmd.data);
    for (int i = 0; sys && i < argc && i < n; i++) {
        char a8[256];
        utf8_from_wide(a8, sizeof(a8), sys[i]);
        if (!sys[i][0]) a8[0] = 0;
        CHECKF(!strcmp(a8, argv[i]), "%d: '%s' vs '%s'", i, a8, argv[i]);
    }
    LocalFree(sys);
    free(w);
#endif
    vec_free(&cmd);
    Vec<char> empty = {};
    cmdline_from_argv(&empty, 0, nullptr);
    CHECK(empty.data && empty.count == 0 && empty.data[0] == 0);
    vec_free(&empty);
}

TEST(test_os_run_capture, "os: run_capture") {
    char t[CAP], big[CAP], err[512];
    test_temp_path8("run", t, sizeof(t));
    mkdirs(t);
    snprintf(big, sizeof(big), "%s" SB_SEP "big.txt", t);
    // ~1.5 MB of distinct lines.
    Vec<char> data = {};
    for (u32 i = 0; i < 40000; i++) {
        char line[64];
        int k = snprintf(line, sizeof(line), "line %06u warning: something something\r\n", i);
        vec_append(&data, line, (u32)k);
    }
    CHECK(file_write_atomic_ex(big, data.data, data.count, 0, nullptr, 0));
    Vec<char> cmd = {};
#ifdef _WIN32
    const char* argv[] = { "cmd.exe", "/c", "type", big };
#else
    const char* argv[] = { "cat", big };
#endif
    cmdline_from_argv(&cmd, (int)ARRAY_COUNT(argv), argv);
    RunResult r;
    CHECKF(run_capture(cmd.data, nullptr, &r, err, sizeof(err)), "%s", err);
    CHECK(r.exit_code == 0);
    CHECKF(r.output.count == data.count && !memcmp(r.output.data, data.data, data.count), "%u vs %u",
           r.output.count, data.count);
    CHECK(r.output.data[r.output.count] == 0);
    run_result_free(&r);
    vec_free(&cmd);
    vec_free(&data);

    CHECK(run_capture(SH("exit 3", "exit 3"), nullptr, &r, err, sizeof(err)) && r.exit_code == 3);
    run_result_free(&r);
    // A crash: the exception code / 128 + signal.
    CHECK(run_capture(SH("exit -1073741819", "kill -SEGV $$"), nullptr, &r, err, sizeof(err)));
#ifdef _WIN32
    CHECKF(r.exit_code == (i32)0xC0000005, "%d", r.exit_code);
#else
    CHECKF(r.exit_code == 128 + 11, "%d", r.exit_code);
#endif
    run_result_free(&r);

    // stdout and stderr merged in order.
    CHECK(run_capture(SH("\"echo one& echo two 1>&2& echo three\"", "echo one; echo 'two ' 1>&2; echo three"), nullptr, &r, err, sizeof(err)));
    CHECKF(r.output.data && !strcmp(r.output.data, "one" EOL "two " EOL "three" EOL), "[%s]", r.output.data);
    run_result_free(&r);

    // cwd.
    char want[CAP];
    CHECK(path_long(t, want, sizeof(want)));
    CHECK(run_capture(SH("cd", "pwd"), want, &r, err, sizeof(err)));
    CHECKF(r.output.data && !strncmp(r.output.data, want, strlen(want)), "[%s] vs %s", r.output.data, want);
    run_result_free(&r);

    // Absolute program path, quoted.
    char cmdexe[CAP], line[CAP + 32];
    CHECK(find_program(SHELL, cmdexe, sizeof(cmdexe)));
#ifdef _WIN32
    snprintf(line, sizeof(line), "\"%s\" /c exit 5", cmdexe);
#else
    snprintf(line, sizeof(line), "\"%s\" -c \"exit 5\"", cmdexe);
#endif
    CHECK(run_capture(line, nullptr, &r, err, sizeof(err)) && r.exit_code == 5);
    run_result_free(&r);

    // Can't start.
    CHECK(!run_capture("simpbuild-no-such-program.exe /x", nullptr, &r, err, sizeof(err)) && err[0]);
    run_result_free(&r);
    CHECK(!run_capture(np("C:\\no\\such\\prog.exe /x"), nullptr, &r, err, sizeof(err)) && err[0]);
    run_result_free(&r);
}

TEST(test_os_run_inherit, "os: run_inherit") {
    char err[512];
    i32 code = 0;
    CHECKF(run_inherit(SH("exit 7", "exit 7"), nullptr, &code, err, sizeof(err)), "%s", err);
    CHECK(code == 7);
    CHECK(!run_inherit("simpbuild-no-such-program.exe", nullptr, &code, err, sizeof(err)) && err[0]);

    // Our stdout goes to the child: point it at a file for the duration.
    char t[CAP], f[CAP];
    test_temp_path8("inherit", t, sizeof(t));
    mkdirs(t);
    snprintf(f, sizeof(f), "%s" SB_SEP "out.txt", t);
    StdoutTo redirected = {};
    CHECK(stdout_to(&redirected, f));
    const bool ok = run_inherit(SH("\"echo inherited\"", "echo inherited"), t, &code, err, sizeof(err));
    stdout_back(&redirected);
    CHECKF(ok && code == 0, "%s", err);
    Vec<char> text = {};
    CHECK(file_read(f, &text));
    CHECKF(text.data && !strcmp(text.data, "inherited" EOL), "[%s]", text.data);
    vec_free(&text);
}

// ---- files -----------------------------------------------------------------------------------------------------

TEST(test_os_files, "os: temp_path, file_read, file_stat") {
    char t[CAP], a[CAP], b[CAP];
    test_temp_path8("files", t, sizeof(t));
    mkdirs(t);
    temp_path(a, sizeof(a), t, "obj");
    temp_path(b, sizeof(b), t, "obj");
    CHECK(a[0] && b[0] && strcmp(a, b) != 0);
    CHECK(path_under(a, t, nullptr) && strstr(a, SB_SEP "obj.") && !strcmp(a + strlen(a) - 4, ".tmp"));
    char small[16];
    temp_path(small, sizeof(small), t, "obj");
    CHECK(small[0] == 0);

    Vec<char> v = {};
    CHECK(!file_read(a, &v));
    u64 m = 0, s = 0;
    CHECK(!file_stat(a, &m, &s));
    write_file(a, "hello");
    CHECK(file_read(a, &v) && v.count == 5 && !strcmp(v.data, "hello"));
    CHECK(file_stat(a, &m, &s) && s == 5 && m > 0 && m <= now_filetime());
    CHECK(!file_stat(t, &m, &s));                   // a directory
    write_file(b, "");
    CHECK(file_read(b, &v) && v.count == 0 && v.data && v.data[0] == 0);
    // file_read_capped enforces max_bytes before reading.
    write_file(a, "0123456789");
    CHECK(file_read_capped(a, 10, &v) && v.count == 10 && !strcmp(v.data, "0123456789"));
    CHECK(!file_read_capped(a, 9, &v) && v.count == 0);
    vec_free(&v);

#ifdef _WIN32
    char sid[128];
    CHECK(os_user_sid(sid, sizeof(sid)) && strncmp(sid, "S-1-", 4) == 0);
#endif
}

TEST(test_os_identity_content, "os: file_identity_content hashes content even without root") {
    char t[CAP], base[CAP], p[CAP];
    test_temp_path8("idc", t, sizeof(t));
    mkdirs(t);
    CHECK(path_long(t, base, sizeof(base)));
    snprintf(p, sizeof(p), "%s" SB_SEP "main.cpp", base);
    write_file(p, "const char* d = __DATE__;\n");
    const u64 old = now_filetime() - 10ull * 60 * 10000000;
    set_mtime(p, old);

    IdCtx c;
    id_init(&c, nullptr, 0);
    Digest ds = {}, dc = {}, ds2 = {}, dc2 = {};
    u32 fs = 0, fc = 0, fs2 = 0, fc2 = 0;
    CHECK(file_identity(&c, p, &ds, &fs) && fs == 0);
    CHECK(file_identity_content(&c, p, &dc, &fc));
    CHECKF(fc == (ID_CONTENT | ID_TIME_MACRO), "%u", fc);
    CHECK(!digest_eq(ds, dc));
    // Stat and content memos stay separate and do not clobber each other.
    CHECK(file_identity(&c, p, &ds2, &fs2) && fs2 == 0 && digest_eq(ds, ds2));
    CHECK(file_identity_content(&c, p, &dc2, &fc2) && fc2 == fc && digest_eq(dc, dc2));
    id_free(&c);
}

#ifdef _WIN32
TEST(test_os_exec_hardening, "os: find_program and run_inherit reject scripts and CWD hijacking") {
    char t[CAP], base[CAP], bat[CAP], cmdf[CAP], out[CAP], err[512];
    test_temp_path8("exechard", t, sizeof(t));
    mkdirs(t);
    CHECK(path_long(t, base, sizeof(base)));
    snprintf(bat, sizeof(bat), "%s\\evil.bat", base);
    snprintf(cmdf, sizeof(cmdf), "%s\\evil.cmd", base);
    write_file(bat, "@echo PWNED\r\n@exit /b 42\r\n");
    write_file(cmdf, "@echo PWNED\r\n@exit /b 42\r\n");

    char bat_dot[CAP], cmd_sp[CAP];
    snprintf(bat_dot, sizeof(bat_dot), "%s.", bat);
    snprintf(cmd_sp, sizeof(cmd_sp), "%s ", cmdf);

    // find_program rejects scripts, trailing dots/spaces, UNC, and device paths.
    CHECK(!find_program(bat, out, sizeof(out)));
    CHECK(!find_program(cmdf, out, sizeof(out)));
    CHECK(!find_program(bat_dot, out, sizeof(out)));
    CHECK(!find_program(cmd_sp, out, sizeof(out)));
    CHECK(!find_program("\\\\localhost\\c$\\Windows\\System32\\cmd.exe", out, sizeof(out)));
    CHECK(!find_program("\\\\.\\C:\\Windows\\System32\\cmd.exe", out, sizeof(out)));

    // run_inherit and run_capture reject scripts, trailing dots/spaces, UNC, and device paths.
    i32 code = 0;
    RunResult r = {};
    char line[CAP + 32];
    snprintf(line, sizeof(line), "\"%s\"", bat);
    CHECK(!run_inherit(line, nullptr, &code, err, sizeof(err)) && err[0]);
    CHECK(!run_capture(line, nullptr, &r, err, sizeof(err)) && err[0]);
    run_result_free(&r);
    snprintf(line, sizeof(line), "\"%s\"", cmdf);
    CHECK(!run_inherit(line, nullptr, &code, err, sizeof(err)) && err[0]);
    snprintf(line, sizeof(line), "\"%s\"", bat_dot);
    CHECK(!run_inherit(line, nullptr, &code, err, sizeof(err)) && err[0]);
    snprintf(line, sizeof(line), "\"%s\"", cmd_sp);
    CHECK(!run_inherit(line, nullptr, &code, err, sizeof(err)) && err[0]);
    CHECK(!run_inherit(".\\evil.bat", base, &code, err, sizeof(err)) && err[0]);
    CHECK(!run_inherit("\\\\localhost\\c$\\Windows\\System32\\cmd.exe /c exit 0", nullptr, &code, err, sizeof(err)));
    CHECK(!run_inherit("\\\\.\\C:\\Windows\\System32\\cmd.exe /c exit 0", nullptr, &code, err, sizeof(err)));

    // CWD hijacking: a planted cmd.exe or bare exe in the process CWD must never be executed.
    char fake_cmd[CAP], fake_bare[CAP];
    snprintf(fake_cmd, sizeof(fake_cmd), "%s\\cmd.exe", base);
    snprintf(fake_bare, sizeof(fake_bare), "%s\\sb-cwd-only-test.exe", base);
    write_file(fake_cmd, "not a valid PE");
    write_file(fake_bare, "not a valid PE");
    wchar_t old_cwd[CAP], wbase[CAP];
    const DWORD old_n = GetCurrentDirectoryW(CAP, old_cwd);
    if (old_n > 0 && old_n < CAP && wide_from_utf8(wbase, CAP, base) && SetCurrentDirectoryW(wbase)) {
        CHECKF(run_inherit("cmd.exe /c exit 9", nullptr, &code, err, sizeof(err)) && code == 9, "%s (%d)", err, code);
        CHECK(!run_inherit("sb-cwd-only-test.exe", nullptr, &code, err, sizeof(err)) && err[0]);
        SetCurrentDirectoryW(old_cwd);
    }
}
#endif

TEST(test_os_tc_load_hardening, "os: tc_load rejects m==0, UNC, device, zero digest, oversized") {
    char cl[CAP];
    if (!find_program(COMPILER, cl, sizeof(cl))) {
        printf("    " COMPILER " not on PATH: skipped\n");
        return;
    }
    char store[CAP], err[512];
    test_temp_path8("tchard", store, sizeof(store));
    Digest a = {}, b = {};
    CHECKF(fingerprint(store, cl, &a, err, sizeof(err)), "%s", err);

    // Find the cached tc file.
    char tc[CAP], file[CAP];
    snprintf(tc, sizeof(tc), "%s" SB_SEP "tc", store);
    any_file_in(tc, file, sizeof(file));
    CHECK(file[0] != 0);
    if (!file[0]) return;

    char hex[65], bad[512];
    digest_hex(a, hex);
    u32 expected_runs = g_tc_runs;

    // m == 0
    snprintf(bad, sizeof(bad), "%s\n0 " A_FOLDER "\n", hex);
    CHECK(file_write_atomic_ex(file, bad, strlen(bad), 0, nullptr, 0));
    CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b));
    CHECKF(g_tc_runs == ++expected_runs, "m==0 was accepted");

    // UNC directory
    snprintf(bad, sizeof(bad), "%s\n12345 " NETWORK_PATH "\n", hex);
    CHECK(file_write_atomic_ex(file, bad, strlen(bad), 0, nullptr, 0));
    CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b));
    CHECKF(g_tc_runs == ++expected_runs, "UNC dir was accepted");

    // Device path
    snprintf(bad, sizeof(bad), "%s\n12345 " DEVICE_PATH "\n", hex);
    CHECK(file_write_atomic_ex(file, bad, strlen(bad), 0, nullptr, 0));
    CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b));
    CHECKF(g_tc_runs == ++expected_runs, "device dir was accepted");

    // Zero digest
    u64 win_mtime = 0, win_size = 0;
    bool is_dir = false;
    CHECK(disk_stat(A_FOLDER, &win_mtime, &win_size, &is_dir) && is_dir);
    snprintf(bad, sizeof(bad), "0000000000000000000000000000000000000000000000000000000000000000\n%llu " A_FOLDER "\n",
             (unsigned long long)(win_mtime ? win_mtime : 1));
    CHECK(file_write_atomic_ex(file, bad, strlen(bad), 0, nullptr, 0));
    CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b));
    CHECKF(g_tc_runs == ++expected_runs, "zero digest was accepted");

    // Embedded NUL
    u32 n = (u32)snprintf(bad, sizeof(bad), "%s\n%llu " A_FOLDER "\n", hex,
                          (unsigned long long)(win_mtime ? win_mtime : 1));
    bad[n - 2] = 0;
    CHECK(file_write_atomic_ex(file, bad, n, 0, nullptr, 0));
    CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b));
    CHECKF(g_tc_runs == ++expected_runs, "embedded NUL was accepted");

    // Oversized (> 256 KiB)
    const u32 big_len = 260 * 1024;
    char* big = (char*)malloc(big_len);
    CHECK(big != nullptr);
    if (big) {
        memset(big, 'a', big_len);
        memcpy(big, hex, 64);
        big[64] = '\n';
        CHECK(file_write_atomic_ex(file, big, big_len, 0, nullptr, 0));
        free(big);
        CHECK(fingerprint(store, cl, &b, err, sizeof(err)) && digest_eq(a, b));
        CHECKF(g_tc_runs == ++expected_runs, "oversized tc file was accepted");
    }
}

TEST(test_os_slot_name_validation, "os: invalid SIMPBUILD_SLOT_NAME falls back safely") {
    EnvKeep k1("SIMPBUILD_SLOT_NAME"), k2("SIMPBUILD_JOBS");
    env_set("SIMPBUILD_JOBS", "1");
    env_set("SIMPBUILD_SLOT_NAME", "..\\Global\\evil");
    Slot s = {};
    CHECK(slot_acquire(&s, 2000));
    slot_release(&s);
    env_set("SIMPBUILD_SLOT_NAME", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    CHECK(slot_acquire(&s, 2000));
    slot_release(&s);
}
