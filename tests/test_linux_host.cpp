// What is different when simpbuild itself runs on Linux: compiler names, GNU response files, what counts as a program,
// symlinks, private folders, lock files, and compiles with clang++ through symlinks and response files. (ELF builds in
// general: test_linux_cross.cpp, on both systems.)
#ifndef _WIN32
#include "cc/args.h"
#include "cache/store.h"
#include "os/disk.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/test.h"
#include "test_util.h"
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace sb;

namespace {

constexpr u32 CAP = sb::PATH_CAP;

void put(const char* dir, const char* rel, const char* text, u32 mode = 0644) {
    char p[CAP];
    snprintf(p, sizeof(p), "%s/%s", dir, rel);
    CHECKF(file_write_atomic_ex(p, text, strlen(text), ATOMIC_CREATE_DIRS, nullptr, 0), "write %s", p);
    chmod(p, mode);
}

const char* in(const char* dir, const char* rel) {
    static char ring[8][CAP];
    static u32 at = 0;
    char* p = ring[at++ % 8];
    snprintf(p, CAP, "%s/%s", dir, rel);
    return p;
}

}   // namespace

// ---- arguments -----------------------------------------------------------------------------------------------------

TEST(test_host_compiler_names, "linux: which names are clang") {
    struct Name {
        const char* argv0;
        bool clang;
    };
    const Name names[] = {
        {"clang", true}, {"clang++", true}, {"/usr/bin/clang++", true}, {"clang-19", true}, {"clang++-19", true},
        {"clang-19.1", true}, {"x86_64-linux-gnu-clang++-19", true}, {"aarch64-linux-gnu-clang", true},
        {"gcc", false}, {"g++", false}, {"cc", false}, {"c++", false}, {"x86_64-linux-gnu-gcc-14", false},
        {"notclang", false}, {"clang-tidy", false}, {"clang.exe", false}, {"clang++x", false}, {"ccache", false},
    };
    for (const Name& n : names) {
        const char* argv[] = {n.argv0, "-c", "a.cpp"};
        CcArgs a;
        char err[256] = "";
        CHECK(cc_parse(&a, 3, argv, "/w", err, sizeof(err)));
        CHECKF(a.cacheable == n.clang, "%s: cacheable %d (%s)", n.argv0, a.cacheable, a.why);
        if (n.clang) CHECK(a.flavor == CC_GNU);
        cc_free(&a);
    }
}

TEST(test_host_rsp_gnu, "linux: response files by GNU rules") {
    char d[CAP], err[256] = "";
    if (!test_dir("host-rsp", d, sizeof(d))) return;
    put(d, "a.rsp",
        "-DA=1 \"-DB=x y\" '-DC=\"q\"'\t-DD=a\\ b\r\n-DE=c:\\\\dir \"-DF=\\\"\\\\\"\n@sub/b.rsp -c 'a b.cpp'\n");
    put(d, "sub/b.rsp", "-DG=\"1\"'2'3 \\-DH");
    const char* argv[] = {"clang++", "@a.rsp", "-O2"};
    CcArgs a;
    CHECKF(cc_parse(&a, 3, argv, d, err, sizeof(err)), "%s", err);
    const char* const want[] = {"clang++", "-DA=1", "-DB=x y", "-DC=\"q\"", "-DD=a b", "-DE=c:\\dir", "-DF=\"\\",
                                "-DG=123", "-DH", "-c", "a b.cpp", "-O2"};
    CHECKF(a.argv.count == ARRAY_COUNT(want), "%u args", a.argv.count);
    for (u32 i = 0; i < ARRAY_COUNT(want) && i < a.argv.count; i++)
        CHECKF(!strcmp(a.argv.data[i], want[i]), "%u: [%s] want [%s]", i, a.argv.data[i], want[i]);
    CHECKF(a.cacheable && !strcmp(a.obj, "a b.o"), "%s %s", a.why, a.obj);
    cc_free(&a);

    // What LLVM versions read differently is refused (the driver then runs the command as it is).
    const char* const unsure[] = {"-DA \"\" a.cpp", "-DA 'open", "-DA \"open\n", "-DA\v-DB", "-DA\f"};
    for (const char* text : unsure) {
        put(d, "u.rsp", text);
        const char* av[] = {"clang++", "-c", "@u.rsp"};
        err[0] = 0;
        CHECKF(!cc_parse(&a, 3, av, d, err, sizeof(err)) && err[0], "accepted [%s]", text);
        cc_free(&a);
    }
}

// Reads a response file with clang itself and with cc_parse: the same arguments.
TEST(test_host_rsp_like_clang, "linux: response files are read like clang reads them") {
    char clang[CAP], d[CAP], err[256] = "";
    if (!find_program("clang++", clang, sizeof(clang)) || !test_dir("host-rsp-clang", d, sizeof(d))) return;
    const char* const texts[] = {
        "-DA=a\\ b", "\"-DA=a\\\\b\"", "'-DA=a\\b'", "-DA=\\\"x\\\"", "-DA=\"a\"'b'c", "\"-DA=a\nb\"", "-DA=a\\\nb",
        "-DA=$HOME", "-DA=a#b", "-DA=a\\\\\\ b", "-DA=a\t-DB=b\r\n-DC=c", "-DA=a\\",
    };
    for (const char* text : texts) {
        put(d, "x.rsp", text);
        const char* av[] = {clang, "@x.rsp"};
        CcArgs a;
        CHECKF(cc_parse(&a, 2, av, d, err, sizeof(err)), "[%s]: %s", text, err);
        // clang -### prints every -D as `"-D" "<value>"`, quoted with '\\' before '"', '\\' and '$'.
        char line[CAP + 64];
        snprintf(line, sizeof(line), "\"%s\" -### -x c++ -c @x.rsp /dev/null", clang);
        RunResult r = {};
        CHECKF(run_capture(line, d, &r, err, sizeof(err)) && r.exit_code == 0, "%s", err);
        for (u32 i = 1; i < a.argv.count; i++) {
            Vec<char> want = {};
            vec_append_str(&want, "\"-D\" \"");
            for (const char* p = a.argv.data[i] + 2; *p; p++) {
                if (strchr("\"\\$", *p)) vec_append(&want, "\\", 1);
                vec_append(&want, p, 1);
            }
            vec_append_str(&want, "\"");
            CHECKF(r.output.data && strstr(r.output.data, want.data), "[%s]: no %s in\n%s", text, want.data,
                   r.output.data ? r.output.data : "");
            vec_free(&want);
        }
        run_result_free(&r);
        cc_free(&a);
    }
}

// ---- programs ------------------------------------------------------------------------------------------------------

TEST(test_host_programs, "linux: programs are binaries with execute permission, never from the current directory") {
    char d[CAP], out[CAP], err[512] = "";
    if (!test_dir("host-prog", d, sizeof(d))) return;
    put(d, "script", "#!/bin/sh\nexit 42\n", 0755);
    put(d, "noexec", "\x7f" "ELF", 0644);
    put(d, "dir/x", "");
    char real[CAP];
    CHECK(find_program("true", real, sizeof(real)));
    CHECK(symlink(real, in(d, "sb-cwd-only-test")) == 0);
    CHECK(find_program(in(d, "sb-cwd-only-test"), out, sizeof(out)));       // by its path: fine
    const char* const refused[] = {"script", "noexec", "dir", "missing"};
    for (const char* name : refused) {
        CHECKF(!find_program(in(d, name), out, sizeof(out)) && !out[0], "%s", name);
        char line[CAP + 8];
        snprintf(line, sizeof(line), "\"%s\"", in(d, name));
        i32 code = 0;
        RunResult r = {};
        err[0] = 0;
        CHECKF(!run_inherit(line, nullptr, &code, err, sizeof(err)) && err[0], "%s ran", name);
        CHECKF(!run_capture(line, nullptr, &r, err, sizeof(err)), "%s ran", name);
        run_result_free(&r);
    }
    CHECK(!find_program("/dev/null", out, sizeof(out)));

    // Empty and relative PATH entries mean the current directory to a shell; not to us.
    EnvKeep keep("PATH");
    char old[CAP];
    CHECK(getcwd(old, sizeof(old)) != nullptr);
    if (chdir(d) == 0) {
        const char* const paths[] = {":/usr/bin", "/usr/bin:", ".:/usr/bin", "/usr/bin::/bin", "dir/..:/usr/bin"};
        for (const char* p : paths) {
            env_set("PATH", p);
            CHECKF(!find_program("sb-cwd-only-test", out, sizeof(out)), "PATH=%s: %s", p, out);
            i32 code = 0;
            CHECK(!run_inherit("sb-cwd-only-test", nullptr, &code, err, sizeof(err)));
            CHECKF(find_program("true", out, sizeof(out)), "PATH=%s", p);
        }
        CHECK(chdir(old) == 0);
    }
}

TEST(test_host_exit_codes, "linux: exit codes and a child's file descriptors") {
    char err[512] = "";
    RunResult r = {};
    CHECK(run_capture("/bin/sh -c \"kill -TERM $$\"", nullptr, &r, err, sizeof(err)) && r.exit_code == 128 + 15);
    run_result_free(&r);
    CHECK(run_capture("/bin/sh -c \"exit 200\"", nullptr, &r, err, sizeof(err)) && r.exit_code == 200);
    run_result_free(&r);
    // Nothing of ours is inherited: stdin, stdout, stderr and what `ls` opens itself.
    CHECK(run_capture("ls /proc/self/fd", nullptr, &r, err, sizeof(err)));
    CHECKF(r.output.data && !strcmp(r.output.data, "0\n1\n2\n3\n"), "%s", r.output.data);
    run_result_free(&r);
}

// ---- paths ---------------------------------------------------------------------------------------------------------

TEST(test_host_path_dep, "linux: '..' after a symlink in a depfile path") {
    char d[CAP], out[CAP];
    if (!test_dir("host-dep", d, sizeof(d)) || !path_real(d, d, sizeof(d))) return;
    put(d, "real/deep/inc/x.h", "");
    put(d, "real/deep/y.h", "");
    put(d, "src/y.h", "");
    CHECK(symlink(in(d, "real/deep/inc"), in(d, "src/inc")) == 0);
    bool link = true;
    path_dep("src/inc/x.h", d, out, sizeof(out), &link);
    CHECKF(!link && !strcmp(out, in(d, "src/inc/x.h")), "%s", out);             // through a link, no "..": as written
    path_dep("real/deep/../deep/y.h", d, out, sizeof(out), &link);
    CHECKF(!link && !strcmp(out, in(d, "real/deep/y.h")), "%s", out);
    path_dep("src/inc/../y.h", d, out, sizeof(out), &link);                     // not src/y.h
    CHECKF(link && !strcmp(out, in(d, "real/deep/y.h")), "%s", out);

    // path_long keeps links (the root is compared with paths as the build writes them), path_real resolves them.
    CHECK(path_long(in(d, "src/inc"), out, sizeof(out)) && !strcmp(out, in(d, "src/inc")));
    CHECK(path_real(in(d, "src/inc"), out, sizeof(out)) && !strcmp(out, in(d, "real/deep/inc")));
}

TEST(test_host_cache_dir, "linux: the default cache folder") {
    EnvKeep k1("SIMPBUILD_DIR"), k2("XDG_CACHE_HOME"), k3("HOME");
    char d[CAP], err[256] = "";
    if (!test_dir("host-cache", d, sizeof(d))) return;
    env_set("SIMPBUILD_DIR", nullptr);
    env_set("HOME", in(d, "home"));
    env_set("XDG_CACHE_HOME", in(d, "xdg"));
    Store s;
    CHECKF(store_open(&s, nullptr, err, sizeof(err)), "%s", err);
    CHECKF(!strcmp(s.dir, in(d, "xdg/simpbuild")), "%s", s.dir);
    struct stat st;
    CHECK(stat(s.dir, &st) == 0 && (st.st_mode & 07777) == 0700);               // sources of others may be in there
    env_set("XDG_CACHE_HOME", "relative");                                      // to be ignored, says the standard
    CHECKF(store_open(&s, nullptr, err, sizeof(err)) && !strcmp(s.dir, in(d, "home/.cache/simpbuild")), "%s", s.dir);
    env_set("XDG_CACHE_HOME", nullptr);
    CHECKF(store_open(&s, nullptr, err, sizeof(err)) && !strcmp(s.dir, in(d, "home/.cache/simpbuild")), "%s", s.dir);
}

// ---- files ---------------------------------------------------------------------------------------------------------

TEST(test_host_disk, "linux: links, pipes and folders where files should be") {
    char d[CAP];
    if (!test_dir("host-disk", d, sizeof(d))) return;
    put(d, "file", "text");
    put(d, "keep/precious", "text");
    put(d, "tree/a/b", "x");
    CHECK(symlink(in(d, "file"), in(d, "link")) == 0 && symlink(in(d, "keep"), in(d, "tree/dirlink")) == 0);
    CHECK(mkfifo(in(d, "pipe"), 0600) == 0);
    CHECK(disk_kind(in(d, "file")) == DK_FILE && disk_kind(in(d, "keep")) == DK_DIR);
    CHECK(disk_kind(in(d, "link")) == DK_LINK && disk_kind(in(d, "none")) == DK_MISSING);

    // Nothing of these is opened; a pipe without a writer must not hang us.
    const char* const refused[] = {"link", "pipe", "keep"};
    for (const char* name : refused) {
        u32 code = 0;
        void* h = disk_open_shared(in(d, name), DISK_READ, &code);
        CHECKF(h == DISK_NONE && code != 0, "%s opened", name);
        if (h != DISK_NONE) disk_close(h);
        u32 len = 0;
        char* all = disk_read_all(in(d, name), 1000, &len);
        CHECKF(!all, "%s read", name);
        free(all);
    }

    // Writing to a link replaces the link, not what it points to.
    char err[256] = "";
    CHECKF(disk_write_atomic(in(d, "link"), "new", 3, err, sizeof(err)), "%s", err);
    u32 len = 0;
    char* t = disk_read_all(in(d, "file"), 1000, &len);
    CHECK(t && !strcmp(t, "text") && disk_kind(in(d, "link")) == DK_FILE);
    free(t);

    // Deleting a tree takes the link, not the folder behind it.
    CHECK(disk_delete_tree(in(d, "tree"), true) && disk_kind(in(d, "tree")) == DK_MISSING);
    CHECK(disk_kind(in(d, "keep/precious")) == DK_FILE);
    CHECK(symlink(in(d, "keep"), in(d, "link2")) == 0);
    CHECK(!disk_delete_tree(in(d, "link2"), true) && disk_kind(in(d, "keep/precious")) == DK_FILE);

    // Private folders: ours, 0700, not writable by others.
    struct stat st;
    CHECK(disk_create_private_dir(in(d, "p/q")) && stat(in(d, "p/q"), &st) == 0 && (st.st_mode & 0777) == 0700);
    CHECK(mkdir(in(d, "open"), 0700) == 0 && chmod(in(d, "open"), 0777) == 0);
    CHECK(!disk_create_private_dir(in(d, "open")));
    CHECK(!disk_create_private_dir(in(d, "link2")) && !disk_create_private_dir(in(d, "file")));
}

TEST(test_host_named_lock, "linux: named locks are files in a folder of ours") {
    EnvKeep keep("XDG_RUNTIME_DIR");
    char d[CAP];
    if (!test_dir("host-lock", d, sizeof(d))) return;
    env_set("XDG_RUNTIME_DIR", d);
    void* a = named_lock("sb-test", 0);
    CHECK(a && disk_kind(in(d, "simpbuild/sb-test.lock")) == DK_FILE);
    const u64 t0 = now_ms();
    CHECK(!named_lock("sb-test", 60) && now_ms() - t0 >= 50);
    void* b = named_lock("sb-other", 0);
    CHECK(b != nullptr);
    named_unlock(a);
    a = named_lock("sb-test", 0);
    CHECK(a != nullptr);
    named_unlock(a);
    named_unlock(b);
    // A folder others can write to is not used (the next choice is).
    CHECK(chmod(in(d, "simpbuild"), 0777) == 0 && unlink(in(d, "simpbuild/sb-test.lock")) == 0);
    a = named_lock("sb-test", 0);
    CHECK(a && disk_kind(in(d, "simpbuild/sb-test.lock")) == DK_MISSING);
    named_unlock(a);
}

// ---- end to end ----------------------------------------------------------------------------------------------------

namespace {

struct Cached {
    EnvKeep k1{"SIMPBUILD_DIR"}, k2{"SIMPBUILD_SLOT_NAME"}, k3{"SIMPBUILD_DISABLE"}, k4{"SIMPBUILD_REMAP"};
    char dir[CAP];
    Store st;
    bool ok;
    explicit Cached(const char* name) {
        char slot[64], err[256] = "";
        ok = test_dir(name, dir, sizeof(dir)) && store_open(&st, in(dir, "cache"), err, sizeof(err));
        snprintf(slot, sizeof(slot), "sbhost-%u", test_pid());
        env_set("SIMPBUILD_DIR", in(dir, "cache"));
        env_set("SIMPBUILD_SLOT_NAME", slot);
        env_set("SIMPBUILD_DISABLE", nullptr);
        env_set("SIMPBUILD_REMAP", nullptr);
        put(dir, "w/.git", "gitdir: x\n");
    }
    // Runs `simpbuild cc <args>` in w; the event it logged (EV_COUNT: none or several).
    u32 cc(const char* args, bool want_ok = true) {
        Stats s0 = {}, s1 = {};
        store_stats(&st, &s0);
        char line[CAP * 2], err[256] = "";
        snprintf(line, sizeof(line), "\"" SB_EXE "\" cc %s", args);
        RunResult r = {};
        const bool ran = run_capture(line, in(dir, "w"), &r, err, sizeof(err));
        CHECKF(ran && (r.exit_code == 0) == want_ok, "cc %s: exit %d %s%s", args, r.exit_code, err,
               r.output.data ? r.output.data : "");
        run_result_free(&r);
        store_stats(&st, &s1);
        u32 ev = EV_COUNT, n = 0;
        for (u32 i = 0; i < EV_COUNT; i++)
            if (s1.count[i] != s0.count[i]) {
                ev = i;
                n += (u32)(s1.count[i] - s0.count[i]);
            }
        return n == 1 ? ev : (u32)EV_COUNT;
    }
    void old(const char* rel) { set_mtime(in(dir, rel), now_filetime() - 600000000ull); }
};

}   // namespace

TEST(test_host_cc, "linux cc e2e: response file, other compilers, scripts, symlinked folders") {
    char clang[CAP];
    if (!find_program("clang++", clang, sizeof(clang))) return;
    Cached c("host-cc");
    if (!c.ok) return;
    put(c.dir, "w/a b.cpp", "#ifndef V\n#error\n#endif\n#include \"x.h\"\nint f() { return V + X; }\n");
    put(c.dir, "w/inc/x.h", "#define X 1\n");
    put(c.dir, "w/args.rsp", "-Iinc '-DV=1' -o 'a b.o' -c \"a b.cpp\"\n");
    c.old("w/a b.cpp");
    c.old("w/inc/x.h");
    CHECK(c.cc("clang++ @args.rsp") == EV_MISS);
    CHECK(unlink(in(c.dir, "w/a b.o")) == 0);
    CHECK(c.cc("clang++ @args.rsp") == EV_HIT && path_is_file(in(c.dir, "w/a b.o")));

    // Arguments that can't be read for sure: run as they are.
    put(c.dir, "w/bad.rsp", "-Iinc -DV=1 -c \"a b.cpp\" -o c.o -DE=a\fb");
    CHECK(c.cc("clang++ @bad.rsp") == EV_PASSTHROUGH && path_is_file(in(c.dir, "w/c.o")));

    // Not clang, or not known to be: run, not cached.
    char other[CAP];
    if (find_program("g++", other, sizeof(other))) {
        CHECK(c.cc("g++ -Iinc -DV=1 -c \"a b.cpp\" -o g.o") == EV_PASSTHROUGH && path_is_file(in(c.dir, "w/g.o")));
        CHECK(c.cc("g++ -Iinc -DV=1 -c \"a b.cpp\" -o g.o") == EV_PASSTHROUGH);
    }

    // "link/.." isn't the folder above: the header found that way is right, the result isn't stored.
    put(c.dir, "w/other/deep/d.h", "#include \"../u.h\"\n");
    put(c.dir, "w/other/u.h", "#define U 1\n");
    put(c.dir, "w/b.cpp", "#include \"lnk/d.h\"\nint g() { return U; }\n");
    CHECK(symlink("other/deep", in(c.dir, "w/lnk")) == 0);
    c.old("w/other/deep/d.h");
    c.old("w/other/u.h");
    c.old("w/b.cpp");
    const u32 first = c.cc("clang++ -c b.cpp -o b.o");
    CHECKF(first == EV_NOSTORE, "event %u", first);
    put(c.dir, "w/other/u.h", "#define U 2\n");
    c.old("w/other/u.h");
    CHECK(c.cc("clang++ -c b.cpp -o b.o") != EV_HIT);
}
#endif
