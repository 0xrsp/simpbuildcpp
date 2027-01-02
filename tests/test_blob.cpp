#include "cache/blob.h"
#include "os/os.h"
#include "test_util.h"
#include "zc/fileio.h"
#include "zc/test.h"
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <thread>
#ifdef __linux__
#include <sys/stat.h>
#include <unistd.h>

using namespace sb;

static const char* const MODES[] = {"dedupe", "link", "dedupe+link", "symlink", "dedupe+zall+ztext", "link+zidle",
                                    "dedupe+link+zidle", "dedupe+link+zidle+ztext"};

static Digest id(u32 i) { return digest_of(&i, sizeof(i)); }

static bool open_mode(Store* s, const char* name, const char* mode) {
    char p[sb::PATH_CAP], err[256];
    test_temp_path8(name, p, sizeof(p));
    if (!store_open(s, p, err, sizeof(err))) return false;
    s->modes = store_modes_parse(mode);
    s->may_link = true;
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
static void blobs(Store* s, u32* n) {
    char p[sb::PATH_CAP];
    n[0] = n[1] = n[2] = 0;
    store_path(s, p, sizeof(p), "o");
    walk_two_levels(p, count_file, n);
}

TEST(test_blob_modes, "blob: every mode gives back what was put, also edited, frozen and trimmed") {
    for (u32 m = 0; m < ARRAY_COUNT(MODES); m++) {
        char tag[64], a[sb::PATH_CAP], a2[sb::PATH_CAP], b[sb::PATH_CAP], c[sb::PATH_CAP],
            err[256] = "";
        snprintf(tag, sizeof(tag), "blob%u", m);
        Store s;
        CHECK(open_mode(&s, tag, MODES[m]));
        snprintf(tag, sizeof(tag), "blobw%u", m);
        file_at(a, tag, 1);
        file_at(b, tag, 2);
        file_at(c, tag, 3);
        file_at(a2, tag, 4);
        Vec<char> v = make(m + 1, 200000), out = {};
        const char* text = "the compiler's words, the compiler's words, the compiler's words";
        put_file(a, v);
        put_file(a2, v);
        CHECKF(store_result_put(&s, id(1), a, text, (u32)strlen(text), err, sizeof(err)), "%s %s", MODES[m], err);
        CHECKF(store_result_put(&s, id(2), a2, text, (u32)strlen(text), err, sizeof(err)), "%s %s", MODES[m], err);
        CHECKF(holds(a, v), "%s", MODES[m]);
        CHECKF(store_result_get(&s, id(1), b, &out, err, sizeof(err)), "%s %s", MODES[m], err);
        CHECKF(holds(b, v) && out.count == strlen(text) && !strcmp(out.data, text), "%s", MODES[m]);
        CHECK(store_result_get(&s, id(1), b, &out, err, sizeof(err)) && holds(b, v));
        u32 n[3];
        blobs(&s, n);
        CHECKF(n[0] + n[1] == ((s.modes & SM_DEDUPE) ? 1u : 2u) && !n[2], "%s %u %u %u", MODES[m], n[0], n[1], n[2]);
        CHECKF(((s.modes & (SM_LINK | SM_SYMLINK)) && (s.modes & SM_DEDUPE)) == (inode(a) == inode(b)) ||
                   !(s.modes & SM_DEDUPE), "%s", MODES[m]);
        if (s.modes & SM_LINK) CHECKF(access(b, W_OK) != 0 || geteuid() == 0, "%s", MODES[m]);

        u32 packed = 0;
        store_freeze(&s, 0, &packed);
        if (s.modes & SM_DEDUPE) CHECKF(packed == 0, "%s froze a linked object", MODES[m]);
        store_before_compile(&s, a);
        store_before_compile(&s, b);
        disk_delete(a);
        disk_delete(a2);
        disk_delete(b);
        store_freeze(&s, 0, &packed);
        blobs(&s, n);
        if (s.modes & SM_ZIDLE) CHECKF(n[0] == 0 && n[1] > 0, "%s %u %u", MODES[m], n[0], n[1]);
        CHECKF(store_result_get(&s, id(1), b, &out, err, sizeof(err)) && holds(b, v), "%s %s", MODES[m], err);
        CHECKF(store_result_get(&s, id(1), c, &out, err, sizeof(err)) && holds(c, v), "%s %s", MODES[m], err);

        store_trim(&s, 0);
        if (!(s.modes & SM_SYMLINK)) CHECKF(holds(b, v) && holds(c, v), "%s: trim hurt a worktree", MODES[m]);
        disk_delete(b);
        disk_delete(c);
        store_trim(&s, 0);
        CHECKF(!store_result_get(&s, id(1), b, &out, err, sizeof(err)) && !err[0], "%s %s", MODES[m], err);
        blobs(&s, n);
        CHECKF(!n[0] && !n[1] && !n[2], "%s %u %u %u", MODES[m], n[0], n[1], n[2]);
        vec_free(&v);
        vec_free(&out);
    }
}

TEST(test_blob_damage, "blob: a damaged object is a miss") {
    for (u32 m = 0; m < ARRAY_COUNT(MODES); m++) {
        char tag[64], a[sb::PATH_CAP], b[sb::PATH_CAP], err[256] = "", hex[65], sub[96], p[sb::PATH_CAP];
        snprintf(tag, sizeof(tag), "blobd%u", m);
        Store s;
        CHECK(open_mode(&s, tag, MODES[m]));
        snprintf(tag, sizeof(tag), "blobdw%u", m);
        file_at(a, tag, 1);
        file_at(b, tag, 2);
        Vec<char> v = make(m + 50, 50000), out = {};
        put_file(a, v);
        CHECK(store_result_put(&s, id(1), a, "t", 1, err, sizeof(err)));
        disk_delete(a);
        store_freeze(&s, 0, nullptr);
        digest_hex((s.modes & SM_DEDUPE) ? digest_of(v.data, v.count) : id(1), hex);
        u32 hit = 0;
        for (const char* ext : {".obj", ".zst"}) {
            snprintf(sub, sizeof(sub), "o" SB_SEP "%.2s" SB_SEP "%s%s", hex, hex, ext);
            store_path(&s, p, sizeof(p), sub);
            u32 n = 0;
            char* d = test_read_file(p, &n);
            if (!d) continue;
            d[n / 2] ^= 1;
            CHECK(disk_write_atomic(p, d, n, nullptr, 0));
            free(d);
            hit++;
        }
        CHECKF(hit == 1, "%s %u", MODES[m], hit);
        CHECKF(!store_result_get(&s, id(1), b, &out, err, sizeof(err)) && !path_is_file(b), "%s", MODES[m]);
        put_file(a, v);
        CHECK(store_result_put(&s, id(1), a, "t", 1, err, sizeof(err)));
        vec_free(&v);
        vec_free(&out);
    }
}

TEST(test_blob_old_cache, "blob: a cache of the version before is taken over") {
    Store s;
    CHECK(open_mode(&s, "blobold", ""));
    char a[sb::PATH_CAP], b[sb::PATH_CAP], err[256] = "";
    file_at(a, "blobow", 1);
    file_at(b, "blobow", 2);
    Vec<char> v = make(7, 9000), out = {};
    put_file(a, v);
    CHECK(store_result_put(&s, id(1), a, "old", 3, err, sizeof(err)));
    s.modes = store_modes_parse("dedupe+link+zidle+ztext");
    CHECKF(store_result_get(&s, id(1), b, &out, err, sizeof(err)) && holds(b, v) && !strcmp(out.data, "old"), "%s", err);
    u32 n[3];
    blobs(&s, n);
    CHECK(n[0] == 1);
    vec_free(&v);
    vec_free(&out);
}

TEST(test_blob_race, "blob: puts, gets, freezes and trims at once never give a wrong object") {
    for (const char* mode : {"dedupe+link+zidle+ztext", "link+zidle", "dedupe+zall"}) {
        Store s;
        char tag[64];
        snprintf(tag, sizeof(tag), "blobrace%u", (u32)(mode[0] + mode[7]));
        CHECK(open_mode(&s, tag, mode));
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
                store_freeze(&s, 0, nullptr);
                if (i % 8 == 0) store_trim(&s, 40000);
            }
        });
        for (auto& x : t) x.join();
        stop = true;
        z.join();
        CHECKF(wrong == 0 && good > 0, "%s: %u wrong, %u good, %u puts failed", mode, wrong.load(), good.load(), failed.load());
        printf("    %s: %u good, %u puts failed\n", mode, good.load(), failed.load());
        for (auto& x : v) vec_free(&x);
    }
}
#endif
