#include "cache/blob.h"
#include "os/os.h"
#include "test_util.h"
#include "zc/fileio.h"
#include "zc/test.h"
#include "zc/str.h"
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <thread>
#ifdef __linux__
#include <sys/stat.h>
#include <unistd.h>

using namespace sb;

static Digest id(u32 i) { return digest_of(&i, sizeof(i)); }

static bool open_mode(Store* s, const char* name, bool link) {
    char p[sb::PATH_CAP], err[256];
    test_temp_path8(name, p, sizeof(p));
    if (!store_open(s, p, err, sizeof(err))) return false;
    s->may_link = link;
    CHECK(s->blobs);
    return true;
}

static Vec<char> make(u32 seed, u32 size) {
    Vec<char> v = {};
    vec_reserve(&v, size + 1);
    u32 x = seed * 2654435761u + 1;
    for (u32 i = 0; i < size; i++) {
        if (i % 7 == 0) x = x * 1664525u + 1013904223u;
        v.data[i] = (char)(x >> 24);
    }
    v.count = size;
    return v;
}

static void file_at(char* out, const char* tag, u32 i) {
    char n[96];
    snprintf(n, sizeof(n), "%s" SB_SEP "f%u.o", tag, i);
    test_temp_path8(n, out, sb::PATH_CAP);
}

static void put_file(const char* path, const Vec<char>& v) {
    char dir[sb::PATH_CAP];
    path_dir_of(dir, sizeof(dir), path);
    dir_create_all(dir);
    disk_delete(path);
    CHECK(disk_write_atomic(path, v.data, v.count, nullptr, 0));
}

static bool holds(const char* path, const Vec<char>& v) {
    u32 n = 0;
    char* d = test_read_file(path, &n);
    const bool ok = d && n == v.count && memcmp(d, v.data, n) == 0;
    free(d);
    return ok;
}

static u64 inode(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 ? (u64)st.st_ino : 0;
}

static void count_file(void* user, const char*, const char*, const DiskEntry* e) {
    u32* n = (u32*)user;
    if (name_ends_with(e->name, ".obj")) n[0]++;
    if (name_ends_with(e->name, ".zst")) n[1]++;
    if (name_ends_with(e->name, ".tmp")) n[2]++;
}
static void count_blobs(Store* s, u32* n) {
    char p[sb::PATH_CAP];
    n[0] = n[1] = n[2] = 0;
    store_path(s, p, sizeof(p), "o");
    walk_two_levels(p, count_file, n);
}

static void pack_idle(Store* s, u32* packed) { blob_freeze(s, 0, 0, packed); }

TEST(test_blob_roundtrip, "blob: put, get, share, pack, unpack and trim") {
    for (u32 link = 0; link < 2; link++) {
        char tag[64], a[sb::PATH_CAP], a2[sb::PATH_CAP], b[sb::PATH_CAP], c[sb::PATH_CAP], err[256] = "";
        snprintf(tag, sizeof(tag), "blob%u", link);
        Store s;
        CHECK(open_mode(&s, tag, link));
        snprintf(tag, sizeof(tag), "blobw%u", link);
        file_at(a, tag, 1);
        file_at(b, tag, 2);
        file_at(c, tag, 3);
        file_at(a2, tag, 4);
        Vec<char> v = make(link + 1, 200000), out = {};
        const char* text = "the compiler's words, the compiler's words, the compiler's words";
        put_file(a, v);
        put_file(a2, v);
        CHECKF(!store_result_get(&s, id(1), b, &out, err, sizeof(err)) && !err[0], "%s", err);
        CHECKF(store_result_put(&s, id(1), a, text, (u32)strlen(text), err, sizeof(err)), "%s", err);
        CHECKF(store_result_put(&s, id(2), a2, text, (u32)strlen(text), err, sizeof(err)), "%s", err);
        CHECKF(store_result_get(&s, id(1), b, &out, err, sizeof(err)), "%s", err);
        CHECK(holds(a, v) && holds(a2, v) && holds(b, v));
        CHECK(out.count == strlen(text) && !strcmp(out.data, text));
        CHECK(store_result_get(&s, id(1), b, &out, err, sizeof(err)) && holds(b, v));
        u32 n[3];
        count_blobs(&s, n);
        CHECKF(n[0] == 1 && n[1] == 0 && n[2] == 0, "%u %u %u", n[0], n[1], n[2]);
        CHECK((inode(a) == inode(b)) == (link == 1) && (inode(a2) == inode(b)) == (link == 1));
        struct stat st;
        CHECK(stat(b, &st) == 0 && !(st.st_mode & 0222) == (link == 1));
        Stats stats;
        CHECK(store_stats(&s, &stats) && stats.objects == 1 && stats.linked == link);
        CHECK(link ? stats.total_bytes < v.count && stats.linked_bytes == v.count : stats.total_bytes > v.count);

        u32 packed = 0;
        pack_idle(&s, &packed);
        CHECKF(packed == (link ? 0u : 1u), "%u", packed);
        disk_delete(a);
        disk_delete(a2);
        disk_delete(b);
        pack_idle(&s, &packed);
        count_blobs(&s, n);
        CHECKF(n[0] == 0 && n[1] == 1, "%u %u", n[0], n[1]);
        CHECKF(store_result_get(&s, id(1), b, &out, err, sizeof(err)) && holds(b, v), "%s", err);
        CHECKF(store_result_get(&s, id(2), c, &out, err, sizeof(err)) && holds(c, v), "%s", err);

        store_trim(&s, 0);
        CHECK(holds(b, v) && holds(c, v));
        disk_delete(b);
        disk_delete(c);
        store_trim(&s, 0);
        CHECKF(!store_result_get(&s, id(1), b, &out, err, sizeof(err)) && !err[0], "%s", err);
        count_blobs(&s, n);
        CHECKF(!n[0] && !n[1] && !n[2], "%u %u %u", n[0], n[1], n[2]);
        vec_free(&v);
        vec_free(&out);
    }
}

TEST(test_blob_damage, "blob: a damaged object is a miss, and the next put repairs it") {
    for (u32 k = 0; k < 4; k++) {
        const bool link = k & 1, pack = k & 2;
        char tag[64], a[sb::PATH_CAP], b[sb::PATH_CAP], err[256] = "", hex[65], sub[96], p[sb::PATH_CAP];
        snprintf(tag, sizeof(tag), "blobd%u", k);
        Store s;
        CHECK(open_mode(&s, tag, link));
        snprintf(tag, sizeof(tag), "blobdw%u", k);
        file_at(a, tag, 1);
        file_at(b, tag, 2);
        Vec<char> v = make(k + 50, 50000), out = {};
        put_file(a, v);
        CHECK(store_result_put(&s, id(1), a, "t", 1, err, sizeof(err)));
        disk_delete(a);
        if (pack) pack_idle(&s, nullptr);
        digest_hex(digest_of(v.data, v.count), hex);
        snprintf(sub, sizeof(sub), "o" SB_SEP "%.2s" SB_SEP "%s%s", hex, hex, pack ? ".zst" : ".obj");
        store_path(&s, p, sizeof(p), sub);
        u32 n = 0;
        char* d = test_read_file(p, &n);
        CHECK(d && n > 100);
        if (!d) continue;
        d[n / 2] ^= 1;
        CHECK(disk_write_atomic(p, d, n, nullptr, 0));
        CHECK(!store_result_get(&s, id(1), b, &out, err, sizeof(err)) && !path_is_file(b));
        CHECK(disk_write_atomic(p, d, n / 3, nullptr, 0));
        CHECK(!store_result_get(&s, id(1), b, &out, err, sizeof(err)) && !path_is_file(b));
        free(d);
        put_file(a, v);
        CHECK(store_result_put(&s, id(1), a, "t", 1, err, sizeof(err)));
        CHECK(store_result_get(&s, id(1), b, &out, err, sizeof(err)) && holds(b, v));
        vec_free(&v);
        vec_free(&out);
    }
}

TEST(test_blob_old_cache, "blob: an older version's cache is used as it is, and converted") {
    Store s;
    CHECK(open_mode(&s, "blobold", true));
    char a[sb::PATH_CAP], b[sb::PATH_CAP], err[256] = "";
    file_at(a, "blobow", 1);
    file_at(b, "blobow", 2);
    Vec<char> v[3], out = {};
    s.blobs = s.may_link = false;
    for (u32 i = 0; i < 3; i++) {
        v[i] = make(7 + (i == 2 ? 1 : i), 90000);
        disk_delete(a);
        put_file(a, v[i]);
        CHECK(store_result_put(&s, id(i), a, "old", 3, err, sizeof(err)));
    }
    ManifestEntry e = {};
    e.result = id(0);
    DepRec* d = vec_push(&e.deps);
    d->path = strdup("<root>/a.h");
    d->id = id(5);
    CHECK(store_manifest_add(&s, id(9), e));
    free(e.deps.data[0].path);
    vec_free(&e.deps);

    s.blobs = s.may_link = true;
    CHECK(store_has_old(&s));
    CHECKF(store_result_get(&s, id(0), b, &out, err, sizeof(err)) && holds(b, v[0]) && !strcmp(out.data, "old"), "%s", err);
    store_convert(&s);
    CHECK(!store_has_old(&s));
    u32 n[3];
    count_blobs(&s, n);
    CHECKF(n[0] == 1 && n[1] == 1, "%u %u", n[0], n[1]);
    for (u32 i = 0; i < 3; i++)
        CHECK(store_result_get(&s, id(i), b, &out, err, sizeof(err)) && holds(b, v[i]) && !strcmp(out.data, "old"));
    Manifest m;
    CHECK(store_manifest_load(&s, id(9), &m) && m.entries.count == 1 && digest_eq(m.entries.data[0].result, id(0)));
    manifest_free(&m);
    store_convert(&s);
    CHECK(store_result_get(&s, id(1), b, &out, err, sizeof(err)) && holds(b, v[1]));
    for (auto& x : v) vec_free(&x);
    vec_free(&out);
}

TEST(test_blob_trim, "blob: trim drops the least recently used, an object only with its last result") {
    Store s;
    CHECK(open_mode(&s, "blobtrim", false));
    char a[sb::PATH_CAP], b[sb::PATH_CAP], p[sb::PATH_CAP], err[256] = "", hex[65], sub[96];
    file_at(a, "blobtw", 1);
    file_at(b, "blobtw", 2);
    Vec<char> v[4], out = {};
    for (u32 i = 0; i < 4; i++) {
        v[i] = make(70 + (i == 3 ? 0 : i), 100000);
        disk_delete(a);
        put_file(a, v[i]);
        CHECK(store_result_put(&s, id(i), a, "t", 1, err, sizeof(err)));
        digest_hex(id(i), hex);
        snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s.out", hex, hex);
        store_path(&s, p, sizeof(p), sub);
        set_mtime(p, now_filetime() - (10 - i) * 36000000000ull);
    }
    const u32 saved = g_trim_one_in;
    g_trim_one_in = 1;
    s.max_bytes = 1000000;
    store_maybe_trim(&s);
    Stats st;
    CHECK(store_stats(&s, &st) && st.objects == 3);
    s.max_bytes = 230000;
    store_maybe_trim(&s);
    g_trim_one_in = saved;
    CHECK(store_stats(&s, &st) && st.total_bytes <= 207000 && st.objects == 2);
    CHECK(!store_result_get(&s, id(0), b, &out, err, sizeof(err)));
    CHECK(!store_result_get(&s, id(1), b, &out, err, sizeof(err)));
    CHECK(store_result_get(&s, id(2), b, &out, err, sizeof(err)) && holds(b, v[2]));
    CHECK(store_result_get(&s, id(3), b, &out, err, sizeof(err)) && holds(b, v[3]));
    for (auto& x : v) vec_free(&x);
    vec_free(&out);
}

TEST(test_blob_race, "blob: puts, gets, packs and trims at once never give a wrong object") {
    for (u32 link = 0; link < 2; link++) {
        Store s;
        char tag[64];
        snprintf(tag, sizeof(tag), "blobrace%u", link);
        CHECK(open_mode(&s, tag, link));
        std::atomic<u32> wrong{0}, good{0}, failed{0};
        std::atomic<bool> stop{false};
        Vec<char> v[4];
        for (u32 i = 0; i < 4; i++) v[i] = make(900 + i, 30000 + i * 5000);
        std::thread t[6];
        for (u32 k = 0; k < 6; k++)
            t[k] = std::thread([&, k] {
                char p[sb::PATH_CAP], tg[64], err[256];
                snprintf(tg, sizeof(tg), "%sw%u", tag, k);
                Vec<char> out = {};
                for (u32 i = 0; i < 300; i++) {
                    const u32 w = (i + k) % 4;
                    file_at(p, tg, w);
                    if (store_result_get(&s, id(w), p, &out, err, sizeof(err))) {
                        if (holds(p, v[w])) good++;
                        else wrong++;
                    } else {
                        disk_delete(p);
                        disk_write_atomic(p, v[w].data, v[w].count, nullptr, 0);
                        if (!store_result_put(&s, id(w), p, "x", 1, err, sizeof(err))) failed++;
                        if (!holds(p, v[w])) wrong++;
                    }
                    if (i % 3 == 0) disk_delete(p);
                }
                vec_free(&out);
            });
        std::thread z([&] {
            for (u32 i = 0; !stop; i++) {
                pack_idle(&s, nullptr);
                if (i % 8 == 0) store_trim(&s, 40000);
            }
        });
        for (auto& x : t) x.join();
        stop = true;
        z.join();
        CHECKF(wrong == 0 && good > 0, "%u wrong, %u good, %u puts failed", wrong.load(), good.load(), failed.load());
        for (auto& x : v) vec_free(&x);
    }
}

static i32 run_build(const char* dir, const char* args, char* said, u32 cap) {
    char line[sb::PATH_CAP], err[256] = "";
    snprintf(line, sizeof(line), "\"" SB_EXE "\" build %s", args);
    RunResult r = {};
    const bool ran = run_capture(line, dir, &r, err, sizeof(err));
    str_copy(said, cap, r.output.data ? r.output.data : err);
    const i32 code = ran ? r.exit_code : -1;
    run_result_free(&r);
    return code;
}

static void source(const char* dir, const char* text) {
    char p[sb::PATH_CAP];
    snprintf(p, sizeof(p), "%s/a.cpp", dir);
    CHECK(disk_write_atomic(p, text, (u32)strlen(text), nullptr, 0));
    static u64 back = 6000000000ull;
    set_mtime(p, now_filetime() - (back -= 10000000ull));
}

TEST(test_blob_worktrees, "blob e2e: two worktrees share an object, an edit in one leaves the other alone") {
    char clang[sb::PATH_CAP];
    if (!find_program("clang++", clang, sizeof(clang))) return;
    EnvKeep k1("SIMPBUILD_DIR"), k2("SIMPBUILD_DISABLE"), k3("SIMPBUILD_LINKS"), k4("SIMPBUILD_SLOT_NAME");
    char dir[sb::PATH_CAP], w[2][sb::PATH_CAP], o[2][sb::PATH_CAP], p[sb::PATH_CAP], said[2000];
    CHECK(test_dir("blobe2e", dir, sizeof(dir)));
    snprintf(p, sizeof(p), "%s/cache", dir);
    env_set("SIMPBUILD_DIR", p);
    env_set("SIMPBUILD_DISABLE", nullptr);
    env_set("SIMPBUILD_LINKS", nullptr);
    snprintf(said, sizeof(said), "sbblob-%u", test_pid());
    env_set("SIMPBUILD_SLOT_NAME", said);
    for (u32 i = 0; i < 2; i++) {
        snprintf(w[i], sizeof(w[i]), "%s/w%u", dir, i);
        snprintf(o[i], sizeof(o[i]), "%s/build/sb-debug/obj/app/a.cpp.o", w[i]);
        snprintf(p, sizeof(p), "%s/.git", w[i]);
        CHECK(dir_create_all(p));
        snprintf(p, sizeof(p), "%s/simpbuild.sb", w[i]);
        const char* sb_text = "project app\nexe app\n    src a.cpp\n";
        CHECK(disk_write_atomic(p, sb_text, (u32)strlen(sb_text), nullptr, 0));
        source(w[i], "int main() { return 1; }\n");
        CHECKF(run_build(w[i], "", said, sizeof(said)) == 0, "%s", said);
    }
    CHECK(inode(o[0]) && inode(o[0]) == inode(o[1]));
    const u64 first = inode(o[1]);

    for (u32 round = 0; round < 3; round++) {
        char text[64];
        snprintf(text, sizeof(text), "int main() { return %u; }\n", round + 2);
        source(w[0], text);
        env_set("SIMPBUILD_DISABLE", round == 1 ? "1" : nullptr);
        env_set("SIMPBUILD_LINKS", round == 2 ? "0" : nullptr);
        CHECKF(run_build(w[0], "", said, sizeof(said)) == 0, "round %u: %s", round, said);
        CHECK(inode(o[0]) != first && inode(o[1]) == first);
        env_set("SIMPBUILD_DISABLE", nullptr);
        env_set("SIMPBUILD_LINKS", nullptr);
        CHECKF(run_build(w[1], "", said, sizeof(said)) == 0 && strstr(said, "no work to do"), "round %u: %s", round, said);
        source(w[0], "int main() { return 1; }\n");
        CHECKF(run_build(w[0], "", said, sizeof(said)) == 0, "round %u: %s", round, said);
        CHECKF(inode(o[0]) == first, "round %u: back, but not shared again", round);
    }
    CHECKF(run_build(w[0], "--clean", said, sizeof(said)) == 0 && !path_is_file(o[0]) && path_is_file(o[1]), "%s", said);
}
#endif
