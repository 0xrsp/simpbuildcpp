#include "cache/store.h"
#include "cache/store_impl.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include "zc/test.h"
#include "test_util.h"
#include <atomic>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace sb;

static bool open_temp(Store* s, const char* name) {
    char p[sb::PATH_CAP], err[256];
    test_temp_path8(name, p, sizeof(p));
    bool ok = store_open(s, p, err, sizeof(err));
    if (!ok) check_failed(__FILE__, __LINE__, "store_open: %s", err);
    s->blobs = false;
    return ok;
}

static Digest dg(u32 i) { return digest_of(&i, sizeof(i)); }

static bool write_file(const char* path, const void* data, u32 len) {
    char dir[sb::PATH_CAP];
    path_dir_of(dir, sizeof(dir), path);
    if (dir[0]) dir_create_all(dir);
    return disk_write_atomic(path, data, len, nullptr, 0);     // the store's: POSIX rename + retries
}

static bool exists(const char* path) { return path_is_file(path); }

static void result_file(const Store* s, const Digest& r, const char* ext, char* out) {
    char hex[65], sub[96];
    digest_hex(r, hex);
    snprintf(sub, sizeof(sub), "r" SB_SEP "%.2s" SB_SEP "%s%s", hex, hex, ext);
    store_path(s, out, sb::PATH_CAP, sub);
}

static void manifest_file(const Store* s, const Digest& k, char* out) {
    char hex[65], sub[96];
    digest_hex(k, hex);
    snprintf(sub, sizeof(sub), "m" SB_SEP "%.2s" SB_SEP "%s", hex, hex);
    store_path(s, out, sb::PATH_CAP, sub);
}

// An entry whose deps are "<root>\dir with space\h<tag>_<i>.h" with id H(path); result = r.
static ManifestEntry make_entry(u32 tag, u32 ndeps, const Digest& r) {
    ManifestEntry e = {};
    e.result = r;
    for (u32 i = 0; i < ndeps; i++) {
        char p[128];
        snprintf(p, sizeof(p), "%s" SB_SEP "dir with space" SB_SEP "h%u_%u.h", ROOT_TOKEN, tag, i);
        DepRec* d = vec_push(&e.deps);
        d->path = _strdup(p);
        d->id = digest_of(p, (u32)strlen(p));
    }
    return e;
}

static void free_entry(ManifestEntry* e) {
    Manifest m = {};
    vec_push(&m.entries, *e);
    manifest_free(&m);
    *e = {};
}

static bool entry_consistent(const ManifestEntry& e) {
    for (u32 i = 0; i < e.deps.count; i++) {
        const char* p = e.deps.data[i].path;
        if (!digest_eq(e.deps.data[i].id, digest_of(p, (u32)strlen(p)))) return false;
    }
    return true;
}

static u64 file_size(const char* path) {
    u64 m = 0, size = 0;
    bool dir = false;
    return disk_stat(path, &m, &size, &dir) ? size : ~0ull;
}

// ---- open / sizes --------------------------------------------------------------------------------------------

TEST(test_store_open, "store: open creates and normalizes the dir") {
    char p[sb::PATH_CAP], err[256];
    test_temp_path8("open", p, sizeof(p));
    char messy[sb::PATH_CAP];
    snprintf(messy, sizeof(messy), "%s/./sub//cache/", p);
    Store s;
    CHECKF(store_open(&s, messy, err, sizeof(err)), "%s", err);
    char want[sb::PATH_CAP];
    snprintf(want, sizeof(want), "%s" SB_SEP "sub" SB_SEP "cache", p);
    path_normalize(want);
    CHECKF(strcmp(s.dir, want) == 0, "%s vs %s", s.dir, want);
    static const char* subs[] = { "m", "r", "tc", "log" };
    for (const char* sub : subs) {
        char d[sb::PATH_CAP];
        store_path(&s, d, sizeof(d), sub);
        CHECKF(path_is_dir(d), "%s", d);
    }
    CHECK(s.max_bytes > 0);
    char q[sb::PATH_CAP];
    store_path(&s, q, sizeof(q), "r" SB_SEP "ab" SB_SEP "x.obj");
    snprintf(want, sizeof(want), "%s" SB_SEP "r" SB_SEP "ab" SB_SEP "x.obj", s.dir);
    CHECK(strcmp(q, want) == 0);
}

TEST(test_parse_size, "store: parse_size / format_size") {
    u64 v = 0;
    CHECK(parse_size("123", &v) && v == 123);
    CHECK(parse_size("20G", &v) && v == 20 * GiB);
    CHECK(parse_size("20gb", &v) && v == 20 * GiB);
    CHECK(parse_size("20GiB", &v) && v == 20 * GiB);
    CHECK(parse_size("512M", &v) && v == 512 * MiB);
    CHECK(parse_size("64k", &v) && v == 64 * KiB);
    CHECK(parse_size("1.5G", &v) && v == 3 * GiB / 2);
    CHECK(parse_size("17B", &v) && v == 17);
    CHECK(parse_size(" 2 T ", &v) && v == 2048 * GiB);
    CHECK(!parse_size("", &v));
    CHECK(!parse_size("G", &v));
    CHECK(!parse_size("12X", &v));
    CHECK(!parse_size("12iB", &v));
    CHECK(!parse_size("12Gi", &v));
    CHECK(!parse_size("99999999999999999999", &v));
    CHECK(!parse_size("99999999999T", &v));
    char b[32];
    format_size(17, b, sizeof(b));
    CHECKF(strcmp(b, "17 B") == 0, "%s", b);
    format_size(312 * KiB, b, sizeof(b));
    CHECKF(strcmp(b, "312 KB") == 0, "%s", b);
    format_size(3 * GiB / 2, b, sizeof(b));
    CHECKF(strcmp(b, "1.5 GB") == 0, "%s", b);
    format_size(GiB, b, sizeof(b));
    CHECKF(strcmp(b, "1 GB") == 0, "%s", b);
    format_size(1023, b, sizeof(b));
    CHECKF(strcmp(b, "1023 B") == 0, "%s", b);
}

// ---- manifests ---------------------------------------------------------------------------------------------------

TEST(test_manifest_roundtrip, "store: manifest round trip, newest first, dedupe, cap") {
    Store s;
    if (!open_temp(&s, "man")) return;
    Digest key = dg(1);
    Manifest m = {};
    CHECK(!store_manifest_load(&s, key, &m) && m.entries.count == 0);

    ManifestEntry e1 = make_entry(1, 3, dg(101));
    ManifestEntry e2 = make_entry(2, 0, dg(102));
    ManifestEntry e3 = make_entry(3, 50, dg(103));
    // An absolute path too.
    free(e1.deps.data[2].path);
    e1.deps.data[2].path = _strdup("C:\\Program Files (x86)\\Windows Kits\\10\\Include\\um\\windows.h");
    e1.deps.data[2].id = dg(555);
    CHECK(store_manifest_add(&s, key, e1));
    CHECK(store_manifest_add(&s, key, e2));
    CHECK(store_manifest_add(&s, key, e3));
    CHECK(store_manifest_load(&s, key, &m));
    CHECKF(m.entries.count == 3, "%u", m.entries.count);
    if (m.entries.count == 3) {
        CHECK(digest_eq(m.entries.data[0].result, dg(103)) && m.entries.data[0].deps.count == 50);
        CHECK(digest_eq(m.entries.data[1].result, dg(102)) && m.entries.data[1].deps.count == 0);
        const ManifestEntry& a = m.entries.data[2];
        CHECK(digest_eq(a.result, dg(101)) && a.deps.count == 3);
        if (a.deps.count == 3) {
            CHECKF(strcmp(a.deps.data[0].path, "<root>" SB_SEP "dir with space" SB_SEP "h1_0.h") == 0, "%s", a.deps.data[0].path);
            CHECK(digest_eq(a.deps.data[0].id, e1.deps.data[0].id));
            CHECK(strcmp(a.deps.data[2].path, e1.deps.data[2].path) == 0);
            CHECK(digest_eq(a.deps.data[2].id, dg(555)));
        }
        CHECK(entry_consistent(m.entries.data[0]));
    }
    manifest_free(&m);

    // Same result again (different deps): moves to the front, no duplicate.
    ManifestEntry e1b = make_entry(9, 2, dg(101));
    CHECK(store_manifest_add(&s, key, e1b));
    CHECK(store_manifest_load(&s, key, &m));
    CHECK(m.entries.count == 3);
    if (m.entries.count == 3) {
        CHECK(digest_eq(m.entries.data[0].result, dg(101)) && m.entries.data[0].deps.count == 2);
        CHECK(digest_eq(m.entries.data[1].result, dg(103)));
        CHECK(digest_eq(m.entries.data[2].result, dg(102)));
    }
    manifest_free(&m);

    // Cap at 16, newest first.
    for (u32 i = 0; i < 20; i++) {
        ManifestEntry e = make_entry(100 + i, 1, dg(1000 + i));
        CHECK(store_manifest_add(&s, key, e));
        free_entry(&e);
    }
    CHECK(store_manifest_load(&s, key, &m));
    CHECKF(m.entries.count == 16, "%u", m.entries.count);
    for (u32 i = 0; i < m.entries.count; i++) CHECK(digest_eq(m.entries.data[i].result, dg(1019 - i)));
    manifest_free(&m);

    // Invalid entries are refused.
    ManifestEntry bad = make_entry(7, 1, dg(7));
    free(bad.deps.data[0].path);
    bad.deps.data[0].path = _strdup("a\nb");
    CHECK(!store_manifest_add(&s, dg(2), bad));
    free_entry(&bad);

    free_entry(&e1);
    free_entry(&e2);
    free_entry(&e3);
    free_entry(&e1b);
}

TEST(test_manifest_malformed, "store: malformed / truncated manifests are a miss") {
    Store s;
    if (!open_temp(&s, "manbad")) return;
    Digest key = dg(5);
    char path[sb::PATH_CAP];
    manifest_file(&s, key, path);
    // A valid file to cut up.
    ManifestEntry e = make_entry(1, 2, dg(77));
    CHECK(store_manifest_add(&s, key, e));
    free_entry(&e);
    u32 len = 0;
    char* good = test_read_file(path, &len);
    CHECK(good && len > 100);
    if (!good) return;
    Manifest m = {};
    CHECK(store_manifest_load(&s, key, &m));
    manifest_free(&m);

    char hex[65];
    digest_hex(dg(77), hex);
    char big[256];
    snprintf(big, sizeof(big), "simpbuild-manifest 1\nentry %s 999999\n", hex);
    char nopath[256];
    snprintf(nopath, sizeof(nopath), "simpbuild-manifest 1\nentry %s 1\n%s \n", hex, hex);
    char badhex[256];
    snprintf(badhex, sizeof(badhex), "simpbuild-manifest 1\nentry %.63sz 0\n", hex);
    char trailing[256];
    snprintf(trailing, sizeof(trailing), "simpbuild-manifest 1\nentry %s 0\ngarbage\n", hex);
    const char* cases[] = {
        "", "garbage", "simpbuild-manifest 1\n", "simpbuild-manifest 2\n", "simpbuild-manifest 1", big, nopath,
        badhex, trailing, "simpbuild-manifest 1\nentry \n",
    };
    for (u32 i = 0; i < ARRAY_COUNT(cases); i++) {
        CHECK(write_file(path, cases[i], (u32)strlen(cases[i])));
        m = {};
        CHECKF(!store_manifest_load(&s, key, &m) && m.entries.count == 0, "case %u", i);
        manifest_free(&m);
    }
    // Every truncation of the valid file that isn't on an entry boundary is a miss.
    for (u32 cut = 0; cut < len; cut++) {
        CHECK(write_file(path, good, cut));
        m = {};
        bool ok = store_manifest_load(&s, key, &m);
        CHECKF(!ok, "cut %u", cut);
        manifest_free(&m);
    }
    // NUL inside a path.
    char withnul[512];
    CHECK(len < sizeof(withnul));
    if (len >= sizeof(withnul)) return;
    memcpy(withnul, good, len);
    withnul[len - 3] = 0;
    CHECK(write_file(path, withnul, len));
    CHECK(!store_manifest_load(&s, key, &m));
    manifest_free(&m);
    // A malformed file is replaced by the next add.
    e = make_entry(2, 1, dg(78));
    CHECK(store_manifest_add(&s, key, e));
    free_entry(&e);
    CHECK(store_manifest_load(&s, key, &m) && m.entries.count == 1);
    manifest_free(&m);
    free(good);
}

// ---- results -----------------------------------------------------------------------------------------------------

static char* make_obj(const char* path, u32 size, u32 seed) {
    char* b = (char*)malloc(size ? size : 1);
    u32 x = seed * 2654435761u + 1;
    for (u32 i = 0; i < size; i++) {
        x = x * 1664525u + 1013904223u;
        b[i] = (char)(x >> 24);
    }
    write_file(path, b, size);
    return b;
}

static bool file_equals(const char* path, const char* data, u32 size) {
    u32 len = 0;
    char* f = test_read_file(path, &len);
    bool ok = f && len == size && memcmp(f, data, size) == 0;
    free(f);
    return ok;
}

TEST(test_result_roundtrip, "store: result put / get round trip") {
    Store s;
    if (!open_temp(&s, "res")) return;
    char src[sb::PATH_CAP], dest[sb::PATH_CAP], err[256];
    test_temp_path8("res-src" SB_SEP "a.obj", src, sizeof(src));
    test_temp_path8("res-dest" SB_SEP "deep er" SB_SEP "dir" SB_SEP "a.obj", dest, sizeof(dest));
    const u32 size = 3 * 1024 * 1024 + 17;     // more than one copy buffer
    char* obj = make_obj(src, size, 1);
    const char* text = "<root>" SB_SEP "src" SB_SEP "a.cpp(3): warning: x\nobj: <root>" SB_SEP "a.h\n";
    Digest r = dg(42);
    Vec<char> out = {};
    CHECK(!store_result_get(&s, r, dest, &out, err, sizeof(err)) && !err[0]);
    CHECKF(store_result_put(&s, r, src, text, (u32)strlen(text), err, sizeof(err)), "%s", err);
    CHECKF(store_result_get(&s, r, dest, &out, err, sizeof(err)), "%s", err);
    CHECK(file_equals(dest, obj, size));
    CHECK(out.data && out.count == strlen(text) && strcmp(out.data, text) == 0);
    // No temp files left next to the destination or in the store.
    char dir[sb::PATH_CAP];
    path_dir_of(dir, sizeof(dir), dest);
    u32 tmps = 0;
    auto count_tmp = [](void* user, const DiskEntry* e) {
        if (name_ends_with(e->name, ".tmp")) ++*(u32*)user;
        return true;
    };
    CHECK(disk_list(dir, DL_NAMES, count_tmp, &tmps) == DL_OK && tmps == 0);

    // Empty text and an empty object.
    char src2[sb::PATH_CAP];
    test_temp_path8("res-src" SB_SEP "empty.obj", src2, sizeof(src2));
    free(make_obj(src2, 0, 2));
    CHECK(store_result_put(&s, dg(43), src2, "", 0, err, sizeof(err)));
    CHECK(store_result_get(&s, dg(43), dest, &out, err, sizeof(err)));
    CHECK(out.count == 0 && out.data && out.data[0] == 0);
    CHECK(file_size(dest) == 0);

    // Put of a missing object fails with a message and stores nothing.
    char missing[sb::PATH_CAP];
    test_temp_path8("res-src" SB_SEP "nope.obj", missing, sizeof(missing));
    CHECK(!store_result_put(&s, dg(44), missing, "x", 1, err, sizeof(err)) && err[0]);
    char p[sb::PATH_CAP];
    result_file(&s, dg(44), ".obj", p);
    CHECK(!exists(p));
    result_file(&s, dg(44), ".out", p);
    CHECK(!exists(p));
    vec_free(&out);
    free(obj);
}

TEST(test_result_miss, "store: result miss when .obj / .out absent or corrupt") {
    Store s;
    if (!open_temp(&s, "resmiss")) return;
    char src[sb::PATH_CAP], dest[sb::PATH_CAP], err[256], p[sb::PATH_CAP];
    test_temp_path8("resmiss-src.obj", src, sizeof(src));
    test_temp_path8("resmiss-dest.obj", dest, sizeof(dest));
    free(make_obj(src, 5000, 3));
    Vec<char> out = {};
    Digest r = dg(1);

    CHECK(store_result_put(&s, r, src, "t", 1, err, sizeof(err)));
    result_file(&s, r, ".obj", p);
    CHECK(file_delete(p));
    CHECK(!store_result_get(&s, r, dest, &out, err, sizeof(err)) && !err[0]);
    CHECK(!exists(dest));

    CHECK(store_result_put(&s, r, src, "t", 1, err, sizeof(err)));
    result_file(&s, r, ".out", p);
    CHECK(file_delete(p));
    CHECK(!store_result_get(&s, r, dest, &out, err, sizeof(err)) && !err[0]);

    // Corrupt object (same size, one byte flipped) / truncated object / garbage .out: miss, dest untouched.
    CHECK(store_result_put(&s, r, src, "t", 1, err, sizeof(err)));
    result_file(&s, r, ".obj", p);
    u32 len = 0;
    char* o = test_read_file(p, &len);
    CHECK(o && len == 5000);
    if (o) {
        o[100] ^= 1;
        CHECK(write_file(p, o, len));
        CHECK(!store_result_get(&s, r, dest, &out, err, sizeof(err)) && !err[0]);
        o[100] ^= 1;
        CHECK(write_file(p, o, len - 1));
        CHECK(!store_result_get(&s, r, dest, &out, err, sizeof(err)) && !err[0]);
        CHECK(write_file(p, o, len));
        CHECK(store_result_get(&s, r, dest, &out, err, sizeof(err)));
        free(o);
    }
    CHECK(file_delete(dest));
    result_file(&s, r, ".out", p);
    CHECK(write_file(p, "t", 1));
    CHECK(!store_result_get(&s, r, dest, &out, err, sizeof(err)) && !err[0]);
    CHECK(!exists(dest));
    vec_free(&out);
}

TEST(test_result_lru, "store: result get touches the cached object") {
    Store s;
    if (!open_temp(&s, "lru")) return;
    char src[sb::PATH_CAP], dest[sb::PATH_CAP], err[256], p[sb::PATH_CAP];
    test_temp_path8("lru-src.obj", src, sizeof(src));
    test_temp_path8("lru-dest.obj", dest, sizeof(dest));
    free(make_obj(src, 100, 4));
    Digest r = dg(9);
    CHECK(store_result_put(&s, r, src, "", 0, err, sizeof(err)));
    result_file(&s, r, ".obj", p);
    u64 old_ms = 1000000000000ull;      // 2001
    CHECK(file_set_mtime_ms(p, old_ms));
    u64 t = 0;
    CHECK(file_mtime_ms(p, &t) && t == old_ms);
    Vec<char> out = {};
    CHECK(store_result_get(&s, r, dest, &out, err, sizeof(err)));
    u64 now_unix = (now_filetime() - FT_UNIX_EPOCH) / FT_PER_MS;
    CHECK(file_mtime_ms(p, &t) && t + 60000 > now_unix);
    // The destination is new too (Ninja compares it with its inputs).
    CHECK(file_mtime_ms(dest, &t) && t + 60000 > now_unix);
    vec_free(&out);
}

#ifdef _WIN32
static constexpr bool CLONES_VISIBLE = true;
#else
static constexpr bool CLONES_VISIBLE = false;
#endif

// Where a file's first block is on the volume. False where that can't be asked (Linux: the checks on what the files
// hold stay).
static bool first_extent_lcn(const char* path8, i64* out_lcn) {
#ifdef _WIN32
    wchar_t w[sb::PATH_CAP];
    if (!wide_from_utf8(w, sb::PATH_CAP, path8)) return false;
    HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    STARTING_VCN_INPUT_BUFFER vcn = {};
    alignas(RETRIEVAL_POINTERS_BUFFER) u8 buf[4096] = {};
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_GET_RETRIEVAL_POINTERS, &vcn, sizeof(vcn), buf, sizeof(buf), &ret, nullptr);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok && err != ERROR_MORE_DATA) return false;
    const RETRIEVAL_POINTERS_BUFFER* rp = (const RETRIEVAL_POINTERS_BUFFER*)buf;
    if (rp->ExtentCount < 1 || rp->Extents[0].Lcn.QuadPart == -1) return false;
    *out_lcn = rp->Extents[0].Lcn.QuadPart;
    return true;
#else
    (void)path8;
    (void)out_lcn;
    return false;
#endif
}

TEST(test_result_clone_boundaries, "store: result boundary sizes round trip and fresh mtime") {
    Store s;
    if (!open_temp(&s, "clonebnd")) return;
    static const u32 sizes[] = {
        0, 1, 511, 512, 4095, 4096, 4097, 65535, 65536, 65537, 3 * 1024 * 1024 + 17,
    };
    const u64 old_ms = 1000000000000ull;    // 2001
    Vec<char> out = {};
    for (u32 i = 0; i < ARRAY_COUNT(sizes); i++) {
        u32 sz = sizes[i];
        char name[64], src[sb::PATH_CAP], dest[sb::PATH_CAP], cached[sb::PATH_CAP], err[256];
        snprintf(name, sizeof(name), "clonebnd-src-%u.obj", i);
        test_temp_path8(name, src, sizeof(src));
        snprintf(name, sizeof(name), "clonebnd-dest-%u.obj", i);
        test_temp_path8(name, dest, sizeof(dest));
        char* obj = make_obj(src, sz, 200 + i);
        char text[64];
        snprintf(text, sizeof(text), "size=%u\n", sz);
        u32 text_len = (u32)strlen(text);
        Digest r = dg(2000 + i);

        CHECKF(store_result_put(&s, r, src, text, text_len, err, sizeof(err)), "sz=%u: %s", sz, err);
        result_file(&s, r, ".obj", cached);
        CHECK(file_set_mtime_ms(cached, old_ms));
        u64 t = 0;
        CHECK(file_mtime_ms(cached, &t) && t == old_ms);

        CHECKF(store_result_get(&s, r, dest, &out, err, sizeof(err)), "sz=%u: %s", sz, err);
        CHECKF(file_size(dest) == sz, "sz=%u got=%llu", sz, (unsigned long long)file_size(dest));
        if (sz > 0) CHECKF(file_equals(dest, obj, sz), "sz=%u content mismatch", sz);
        else CHECK(exists(dest));
        CHECK(out.data && out.count == text_len && strcmp(out.data, text) == 0);

        u64 now_unix = (now_filetime() - FT_UNIX_EPOCH) / FT_PER_MS;
        u64 dest_ms = 0, cache_ms = 0;
        CHECKF(file_mtime_ms(dest, &dest_ms) && dest_ms > old_ms && dest_ms + 60000 > now_unix,
               "sz=%u dest_ms=%llu", sz, (unsigned long long)dest_ms);
        CHECKF(file_mtime_ms(cached, &cache_ms) && cache_ms > old_ms && cache_ms + 60000 > now_unix,
               "sz=%u cache_ms=%llu", sz, (unsigned long long)cache_ms);
        free(obj);
    }
    vec_free(&out);
}

TEST(test_result_clone_cow_and_extents, "store: block clone extent sharing and copy-on-write isolation") {
    Store s;
    if (!open_temp(&s, "clonecow")) return;
    char src[sb::PATH_CAP], dest1[sb::PATH_CAP], dest2[sb::PATH_CAP], cached[sb::PATH_CAP], err[256];
    test_temp_path8("clonecow-src.obj", src, sizeof(src));
    test_temp_path8("clonecow-dest1.obj", dest1, sizeof(dest1));
    test_temp_path8("clonecow-dest2.obj", dest2, sizeof(dest2));
    const u32 sz = 256 * 1024 + 123;
    char* obj = make_obj(src, sz, 333);
    Digest r = dg(3001);
    Vec<char> out = {};

    CHECKF(store_result_put(&s, r, src, "cow\n", 4, err, sizeof(err)), "%s", err);
    result_file(&s, r, ".obj", cached);
    CHECKF(store_result_get(&s, r, dest1, &out, err, sizeof(err)), "%s", err);
    CHECK(file_equals(dest1, obj, sz));

    i64 src_lcn = 0, cache_lcn = 0, dest1_lcn = 0;
    if (CLONES_VISIBLE && s.clone_cluster > 0) {
        CHECK(first_extent_lcn(src, &src_lcn));
        CHECK(first_extent_lcn(cached, &cache_lcn));
        CHECK(first_extent_lcn(dest1, &dest1_lcn));
        CHECKF(src_lcn == cache_lcn && cache_lcn == dest1_lcn, "%lld %lld %lld", (long long)src_lcn,
               (long long)cache_lcn, (long long)dest1_lcn);
    }

    // Overwrite dest1's first 64 bytes in-place (no delete/rename) to trigger CoW.
    FILE* h = fopen(dest1, "r+b");
    CHECK(h != nullptr);
    if (h) {
        char z64[64];
        memset(z64, 'Z', sizeof(z64));
        CHECK(fwrite(z64, 1, sizeof(z64), h) == sizeof(z64));
        fclose(h);
    }

    // dest1 has the in-place mutation in [0..64) and original bytes in [64..sz).
    u32 d1_len = 0;
    char* d1 = test_read_file(dest1, &d1_len);
    CHECK(d1 && d1_len == sz);
    if (d1 && d1_len == sz) {
        bool z_ok = true;
        for (u32 i = 0; i < 64; i++) z_ok = z_ok && d1[i] == 'Z';
        CHECK(z_ok);
        CHECK(memcmp(d1 + 64, obj + 64, sz - 64) == 0);
    }
    free(d1);

    // Cached object and a subsequent get into dest2 must remain completely uncorrupted.
    CHECK(file_equals(cached, obj, sz));
    CHECKF(store_result_get(&s, r, dest2, &out, err, sizeof(err)), "%s", err);
    CHECK(file_equals(dest2, obj, sz));

    if (CLONES_VISIBLE && s.clone_cluster > 0) {
        i64 dest1_after = 0, cache_after = 0, dest2_lcn = 0;
        CHECK(first_extent_lcn(dest1, &dest1_after));
        CHECK(first_extent_lcn(cached, &cache_after));
        CHECK(first_extent_lcn(dest2, &dest2_lcn));
        CHECKF(dest1_after != cache_lcn, "%lld vs %lld", (long long)dest1_after, (long long)cache_lcn);
        CHECKF(cache_after == cache_lcn && dest2_lcn == cache_lcn, "%lld %lld %lld", (long long)cache_after,
               (long long)dest2_lcn, (long long)cache_lcn);
    }

    vec_free(&out);
    free(obj);
}

TEST(test_result_clone_env_disable, "store: SIMPBUILD_CLONE=0 disables block cloning") {
    EnvKeep keep("SIMPBUILD_CLONE");
    env_set("SIMPBUILD_CLONE", "0");
    Store s = {};
    if (open_temp(&s, "clonenv")) {
        CHECKF(s.clone_cluster == 0, "%u", s.clone_cluster);
        char src[sb::PATH_CAP], dest[sb::PATH_CAP], err[256];
        test_temp_path8("clonenv-src.obj", src, sizeof(src));
        test_temp_path8("clonenv-dest.obj", dest, sizeof(dest));
        const u32 sz = 16 * 1024 + 333;
        char* obj = make_obj(src, sz, 444);
        Digest r = dg(4001);
        Vec<char> out = {};
        CHECKF(store_result_put(&s, r, src, "off\n", 4, err, sizeof(err)), "%s", err);
        CHECKF(store_result_get(&s, r, dest, &out, err, sizeof(err)), "%s", err);
        CHECK(file_equals(dest, obj, sz));
        CHECK(out.data && strcmp(out.data, "off\n") == 0);
        vec_free(&out);
        free(obj);
    }
}

// ---- concurrency -------------------------------------------------------------------------------------------------

struct ConcCtx {
    Store* s;
    u32 index;
    const char* obj;        // shared object content
    u32 obj_size;
    char src[sb::PATH_CAP];
    char dest[sb::PATH_CAP];
    std::atomic<u32> corrupt, loads_ok, gets_ok, errors;
    char first_err[256];
};

static void conc_error(ConcCtx* c, const char* what) {
    if (++c->errors == 1) snprintf(c->first_err, sizeof(c->first_err), "%s", what);
}

static void conc_thread(void* arg) {
    ConcCtx* c = (ConcCtx*)arg;
    Vec<char> out = {};
    char err[256];
    for (u32 it = 0; it < 40; it++) {
        ManifestEntry e = make_entry(c->index * 1000 + it, 1 + it % 7, dg(c->index * 1000 + it));
        if (!store_manifest_add(c->s, dg(777), e)) conc_error(c, "manifest_add");
        free_entry(&e);
        Manifest m = {};
        if (store_manifest_load(c->s, dg(777), &m)) {
            ++c->loads_ok;
            if (m.entries.count > 16) ++c->corrupt;
            for (u32 i = 0; i < m.entries.count; i++)
                if (!entry_consistent(m.entries.data[i])) ++c->corrupt;
        }
        manifest_free(&m);
        // Everybody stores and fetches the same result.
        const char* text = "shared text\n";
        if (!store_result_put(c->s, dg(888), c->src, text, (u32)strlen(text), err, sizeof(err))) conc_error(c, err);
        if (store_result_get(c->s, dg(888), c->dest, &out, err, sizeof(err))) {
            ++c->gets_ok;
            if (strcmp(out.data, text) != 0 || !file_equals(c->dest, c->obj, c->obj_size))
                ++c->corrupt;
        } else if (err[0]) {
            conc_error(c, err);
        }
        store_log(c->s, EV_HIT, it, "concurrent");
    }
    vec_free(&out);
}

TEST(test_store_concurrent, "store: concurrent manifest_add / result put+get never read corrupt data") {
    Store s;
    if (!open_temp(&s, "conc")) return;
    const u32 N = 8;
    const u32 size = 300000;
    char shared[sb::PATH_CAP];
    test_temp_path8("conc-obj.bin", shared, sizeof(shared));
    char* obj = make_obj(shared, size, 5);
    static ConcCtx ctx[N];
    void* th[N];
    for (u32 i = 0; i < N; i++) {
        ConcCtx* c = &ctx[i];
        c->corrupt = c->loads_ok = c->gets_ok = c->errors = 0;
        c->s = &s;
        c->index = i + 1;
        c->obj = obj;
        c->obj_size = size;
        char name[64];
        snprintf(name, sizeof(name), "conc-src-%u.obj", i);
        test_temp_path8(name, c->src, sizeof(c->src));
        write_file(c->src, obj, size);
        snprintf(name, sizeof(name), "conc-dest-%u" SB_SEP "x.obj", i);
        test_temp_path8(name, c->dest, sizeof(c->dest));
        th[i] = thread_start(conc_thread, c, 0);
        CHECK(th[i] != nullptr);
    }
    for (void* t : th)
        if (t) thread_join(t);
    u32 corrupt = 0, loads = 0, gets = 0, errors = 0;
    const char* first_err = "";
    for (u32 i = 0; i < N; i++) {
        corrupt += ctx[i].corrupt;
        loads += ctx[i].loads_ok;
        gets += ctx[i].gets_ok;
        errors += ctx[i].errors;
        if (ctx[i].errors && !first_err[0]) first_err = ctx[i].first_err;
    }
    CHECKF(corrupt == 0, "corrupt reads: %u", corrupt);
    CHECKF(errors == 0, "errors: %u (%s)", errors, first_err);
    CHECKF(loads > N * 40 * 9 / 10, "loads ok: %u", loads);
    CHECKF(gets > N * 40 * 9 / 10, "gets ok: %u", gets);
    if (g_verbose) printf("    loads %u gets %u of %u\n", loads, gets, N * 40);
    Manifest m = {};
    CHECK(store_manifest_load(&s, dg(777), &m) && m.entries.count == 16);
    manifest_free(&m);
    Stats st;
    CHECK(store_stats(&s, &st));
    CHECKF(st.count[EV_HIT] == N * 40, "%llu", (unsigned long long)st.count[EV_HIT]);
    free(obj);
}

// ---- log / stats ---------------------------------------------------------------------------------------------

static u32 count_lines(const char* path) {
    u32 len = 0, n = 0;
    char* d = test_read_file(path, &len);
    for (u32 i = 0; i < len; i++) n += d[i] == '\n';
    free(d);
    return n;
}

TEST(test_store_log_stats, "store: log + stats") {
    Store s;
    if (!open_temp(&s, "log")) return;
    CHECK(strcmp(event_name(EV_PASSTHROUGH), "passthrough") == 0 && strcmp(event_name(EV_RUN), "run") == 0);
    Stats st;
    CHECK(store_stats(&s, &st));
    CHECK(st.count[EV_HIT] == 0 && st.since_unix_ms == 0 && st.objects == 0 && st.total_bytes == 0);
    store_log(&s, EV_HIT, 10, "a.cpp");
    store_log(&s, EV_HIT, 5, nullptr);
    store_log(&s, EV_MISS, 1000, "multi\nline\rdetail");
    char longd[1000];
    memset(longd, 'x', sizeof(longd) - 1);
    longd[sizeof(longd) - 1] = 0;
    store_log(&s, EV_ERROR, 1, longd);
    char lp[sb::PATH_CAP];
    store_path(&s, lp, sizeof(lp), "log" SB_SEP "events.log");
    // Garbage lines are skipped.
    {
        FILE* h = fopen(lp, "ab");
        CHECK(h != nullptr);
        if (h) {
            fputs("garbage line\n123 hit\n123 bogus 5 x\n\n99 hit 7x\n", h);
            fclose(h);
        }
    }
    store_log(&s, EV_RUN, 2, "link");
    CHECK(count_lines(lp) == 10);
    u32 len = 0;
    char* d = test_read_file(lp, &len);
    CHECK(d && strstr(d, " miss 1000 multi line detail\n"));
    CHECK(d && len < 2000);
    free(d);

    char src[sb::PATH_CAP], err[256];
    test_temp_path8("log-src.obj", src, sizeof(src));
    free(make_obj(src, 1000, 1));
    CHECK(store_result_put(&s, dg(1), src, "abc", 3, err, sizeof(err)));
    CHECK(store_result_put(&s, dg(2), src, "abc", 3, err, sizeof(err)));
    ManifestEntry e = make_entry(1, 1, dg(1));
    CHECK(store_manifest_add(&s, dg(3), e));
    free_entry(&e);

    CHECK(store_stats(&s, &st));
    CHECK(st.count[EV_HIT] == 2 && st.ms[EV_HIT] == 15);
    CHECK(st.count[EV_MISS] == 1 && st.ms[EV_MISS] == 1000);
    CHECK(st.count[EV_ERROR] == 1 && st.count[EV_RUN] == 1 && st.count[EV_PASSTHROUGH] == 0);
    u64 now_unix = (now_filetime() - FT_UNIX_EPOCH) / FT_PER_MS;
    CHECK(st.since_unix_ms > 0 && st.since_unix_ms <= now_unix && st.since_unix_ms + 60000 > now_unix);
    CHECK(st.objects == 2 && st.object_bytes == 2000);
    CHECK(st.manifests == 1);
    CHECKF(st.total_bytes > 2000 && st.total_bytes < 3000, "%llu", (unsigned long long)st.total_bytes);
}

TEST(test_store_log_rotate, "store: log rotation") {
    Store s;
    if (!open_temp(&s, "rot")) return;
    u64 saved = g_log_rotate_bytes;
    g_log_rotate_bytes = 300;
    for (u32 i = 0; i < 50; i++) store_log(&s, EV_MISS, i, "rotation test line");
    g_log_rotate_bytes = saved;
    char p0[sb::PATH_CAP], p1[sb::PATH_CAP];
    store_path(&s, p0, sizeof(p0), "log" SB_SEP "events.log");
    store_path(&s, p1, sizeof(p1), "log" SB_SEP "events.1.log");
    CHECK(exists(p1));
    CHECKF(file_size(p0) < 400 && file_size(p1) < 400, "%llu %llu", (unsigned long long)file_size(p0),
           (unsigned long long)file_size(p1));
    u32 lines = count_lines(p0) + count_lines(p1);
    CHECK(lines > 0 && lines < 50);
    Stats st;
    CHECK(store_stats(&s, &st));
    CHECKF(st.count[EV_MISS] == lines, "%llu vs %u", (unsigned long long)st.count[EV_MISS], lines);
}

// ---- trim / clear ------------------------------------------------------------------------------------------------

TEST(test_store_trim, "store: trim deletes oldest first, old temp files and manifests") {
    Store s;
    if (!open_temp(&s, "trim")) return;
    char src[sb::PATH_CAP], err[256], p[sb::PATH_CAP];
    test_temp_path8("trim-src.obj", src, sizeof(src));
    free(make_obj(src, 10000, 1));
    // Five results; result i last used at 2020 + i days. Insert in a mixed order.
    const u32 order[5] = { 3, 0, 4, 1, 2 };
    const u64 base_ms = 1577836800000ull;      // 2020-01-01
    for (u32 k = 0; k < 5; k++) {
        u32 i = order[k];
        CHECK(store_result_put(&s, dg(i), src, "out", 3, err, sizeof(err)));
        result_file(&s, dg(i), ".obj", p);
        CHECK(file_set_mtime_ms(p, base_ms + i * 86400000ull));
    }
    Stats st;
    CHECK(store_stats(&s, &st));
    u64 per = st.total_bytes / 5;
    CHECK(st.objects == 5 && per > 10000 && per < 10200);

    // Old temp file (removed), young temp file (kept), old manifest (removed), fresh manifest (kept).
    char old_tmp[sb::PATH_CAP], young_tmp[sb::PATH_CAP], old_man[sb::PATH_CAP], new_man[sb::PATH_CAP];
    store_path(&s, old_tmp, sizeof(old_tmp), "r" SB_SEP "ab" SB_SEP "crashed.obj.0123456789abcdef.tmp");
    store_path(&s, young_tmp, sizeof(young_tmp), "r" SB_SEP "ab" SB_SEP "writing.obj.0123456789abcdef.tmp");
    CHECK(write_file(old_tmp, "x", 1) && write_file(young_tmp, "y", 1));
    u64 now_unix = (now_filetime() - FT_UNIX_EPOCH) / FT_PER_MS;
    CHECK(file_set_mtime_ms(old_tmp, now_unix - 2 * 3600 * 1000));
    ManifestEntry e = make_entry(1, 1, dg(1));
    CHECK(store_manifest_add(&s, dg(50), e));
    CHECK(store_manifest_add(&s, dg(51), e));
    free_entry(&e);
    manifest_file(&s, dg(50), old_man);
    manifest_file(&s, dg(51), new_man);
    CHECK(file_set_mtime_ms(old_man, now_unix - 31ull * 86400 * 1000));

    // Nothing over the target: only the cleanup happens.
    u64 freed = store_trim(&s, ~0ull);
    CHECK(freed >= 1);
    CHECK(!exists(old_tmp) && exists(young_tmp) && !exists(old_man) && exists(new_man));
    for (u32 i = 0; i < 5; i++) {
        result_file(&s, dg(i), ".obj", p);
        CHECK(exists(p));
    }

    // Down to 3.5 results' worth: the two oldest go (with their .out).
    CHECK(store_stats(&s, &st));
    u64 target = st.total_bytes - 2 * per + per / 2;
    freed = store_trim(&s, target);
    CHECKF(freed >= 2 * per - 200 && freed <= 2 * per + 200, "%llu", (unsigned long long)freed);
    for (u32 i = 0; i < 5; i++) {
        result_file(&s, dg(i), ".obj", p);
        CHECKF(exists(p) == (i >= 2), "result %u", i);
        result_file(&s, dg(i), ".out", p);
        CHECKF(exists(p) == (i >= 2), "result %u .out", i);
    }
    CHECK(store_stats(&s, &st));
    CHECK(st.total_bytes <= target && st.objects == 3);

    // An orphan .out counts and is trimmed too.
    result_file(&s, dg(3), ".obj", p);
    CHECK(file_delete(p));
    freed = store_trim(&s, 0);
    CHECK(store_stats(&s, &st));
    CHECK(st.objects == 0);
    // Left: the young temp file and the fresh manifest (manifests only go by age).
    CHECKF(st.total_bytes == 1 + file_size(new_man), "%llu", (unsigned long long)st.total_bytes);
    result_file(&s, dg(3), ".out", p);
    CHECK(!exists(p));
}

TEST(test_store_maybe_trim, "store: maybe_trim trims when over the limit") {
    Store s;
    if (!open_temp(&s, "mtrim")) return;
    char src[sb::PATH_CAP], err[256];
    test_temp_path8("mtrim-src.obj", src, sizeof(src));
    free(make_obj(src, 10000, 1));
    for (u32 i = 0; i < 4; i++) CHECK(store_result_put(&s, dg(i), src, "", 0, err, sizeof(err)));
    u32 saved = g_trim_one_in;
    g_trim_one_in = 1;
    s.max_bytes = 1000000;
    store_maybe_trim(&s);           // under the limit: nothing
    Stats st;
    CHECK(store_stats(&s, &st) && st.objects == 4);
    s.max_bytes = 25000;
    store_maybe_trim(&s);           // over: down to 90 %
    CHECK(store_stats(&s, &st));
    CHECKF(st.objects == 2 && st.total_bytes <= 22500, "%llu %llu", (unsigned long long)st.objects,
           (unsigned long long)st.total_bytes);
    g_trim_one_in = saved;
}

TEST(test_store_clear, "store: clear") {
    Store s;
    if (!open_temp(&s, "clear")) return;
    char src[sb::PATH_CAP], err[256], p[sb::PATH_CAP];
    test_temp_path8("clear-src.obj", src, sizeof(src));
    free(make_obj(src, 1000, 1));
    CHECK(store_result_put(&s, dg(1), src, "", 0, err, sizeof(err)));
    ManifestEntry e = make_entry(1, 1, dg(1));
    CHECK(store_manifest_add(&s, dg(2), e));
    free_entry(&e);
    store_path(&s, p, sizeof(p), "tc" SB_SEP "abc");
    CHECK(write_file(p, "tc", 2));
    store_log(&s, EV_HIT, 1, "x");
    CHECKF(store_clear(&s, err, sizeof(err)), "%s", err);
    Stats st;
    CHECK(store_stats(&s, &st));
    CHECK(st.objects == 0 && st.manifests == 0 && st.total_bytes == 0);
    CHECK(st.count[EV_HIT] == 1);
    CHECK(!exists(p));
    static const char* subs[] = { "m", "r", "tc", "log" };
    for (const char* sub : subs) {
        store_path(&s, p, sizeof(p), sub);
        CHECKF(path_is_dir(p), "%s", p);
    }
    // Still usable.
    CHECK(store_result_put(&s, dg(1), src, "", 0, err, sizeof(err)));
}

TEST(test_manifest_security, "store: manifest rejects UNC, device, ctrl, zero digest, trailing garbage") {
    Store s;
    if (!open_temp(&s, "mansec")) return;
    Digest key = dg(99);
    char path[sb::PATH_CAP];
    manifest_file(&s, key, path);

    char hex[65];
    digest_hex(dg(77), hex);
    const char* zero64 = "0000000000000000000000000000000000000000000000000000000000000000";

    char c_zero_res[256], c_zero_dep[256], c_unc[256], c_dev1[256], c_dev2[256], c_ctrl[256];
    snprintf(c_zero_res, sizeof(c_zero_res), "simpbuild-manifest 1\nentry %s 0\n", zero64);
    snprintf(c_zero_dep, sizeof(c_zero_dep), "simpbuild-manifest 1\nentry %s 1\n%s <root>" SB_SEP "a.h\n", hex, zero64);
    snprintf(c_unc, sizeof(c_unc), "simpbuild-manifest 1\nentry %s 1\n%s " NETWORK_PATH "\n", hex, hex);
    snprintf(c_dev1, sizeof(c_dev1), "simpbuild-manifest 1\nentry %s 1\n%s " DEVICE_PATH "\n", hex, hex);
    snprintf(c_dev2, sizeof(c_dev2), "simpbuild-manifest 1\nentry %s 1\n%s " DEVICE_PATH2 "\n", hex, hex);
    snprintf(c_ctrl, sizeof(c_ctrl), "simpbuild-manifest 1\nentry %s 1\n%s C:\\a\x01" "b.h\n", hex, hex);

    const char* bad_cases[] = { c_zero_res, c_zero_dep, c_unc, c_dev1, c_dev2, c_ctrl };
    for (u32 i = 0; i < ARRAY_COUNT(bad_cases); i++) {
        CHECK(write_file(path, bad_cases[i], (u32)strlen(bad_cases[i])));
        Manifest m = {};
        CHECKF(!store_manifest_load(&s, key, &m) && m.entries.count == 0, "bad case %u accepted", i);
        manifest_free(&m);
    }

    // Trailing garbage past 16 valid entries must be rejected.
    Vec<char> over16 = {};
    sb::vec_append_str(&over16, "simpbuild-manifest 1\n");
    for (u32 i = 0; i < 16; i++) {
        char ehex[65], line[128];
        digest_hex(dg(200 + i), ehex);
        snprintf(line, sizeof(line), "entry %s 0\n", ehex);
        sb::vec_append_str(&over16, line);
    }
    sb::vec_append_str(&over16, "trailing garbage\n");
    CHECK(write_file(path, over16.data, over16.count));
    Manifest m = {};
    CHECK(!store_manifest_load(&s, key, &m));
    manifest_free(&m);
    vec_free(&over16);

    // store_manifest_add also rejects zero digests and unsafe dep paths.
    ManifestEntry bad = make_entry(1, 1, {});
    CHECK(!store_manifest_add(&s, key, bad));
    free_entry(&bad);

    bad = make_entry(1, 1, dg(88));
    bad.deps.data[0].id = {};
    CHECK(!store_manifest_add(&s, key, bad));
    free_entry(&bad);

    bad = make_entry(1, 1, dg(88));
    free(bad.deps.data[0].path);
    bad.deps.data[0].path = _strdup(NETWORK_PATH);
    CHECK(!store_manifest_add(&s, key, bad));
    free_entry(&bad);

    bad = make_entry(1, 1, dg(88));
    free(bad.deps.data[0].path);
    bad.deps.data[0].path = _strdup(DEVICE_PATH);
    CHECK(!store_manifest_add(&s, key, bad));
    free_entry(&bad);
}

// A link to a folder (a junction, which needs no rights, / a symlink), and removing one or an empty folder.
static bool dir_link(const char* link, const char* target) {
#ifdef _WIN32
    char cmd[sb::PATH_CAP * 2], err[256];
    RunResult r = {};
    snprintf(cmd, sizeof(cmd), "cmd.exe /c mklink /J \"%s\" \"%s\"", link, target);
    const bool ok = run_capture(cmd, nullptr, &r, err, sizeof(err)) && r.exit_code == 0;
    run_result_free(&r);
    return ok;
#else
    return symlink(target, link) == 0;
#endif
}

static bool dir_link_remove(const char* path) {
#ifdef _WIN32
    wchar_t w[sb::PATH_CAP];
    return wide_from_utf8(w, sb::PATH_CAP, path) && RemoveDirectoryW(w);
#else
    return rmdir(path) == 0 || unlink(path) == 0;
#endif
}

TEST(test_store_open_clear_security, "store: sentinel, drive-root, network/device, reparse-point safety") {
    Store s = {};
    char err[256] = "";

    // Reject drive roots, network paths, and device paths.
#ifdef _WIN32
    static const char* const refused[] = {"C:\\", "C:/", "\\\\server\\share\\cache", "\\\\.\\C:\\cache"};
#else
    static const char* const refused[] = {"/", "//", "//server/share/cache", "/dev/cache", "/proc/self/cache"};
#endif
    for (const char* dir : refused) {
        err[0] = 0;
        CHECKF(!store_open(&s, dir, err, sizeof(err)) && err[0], "%s", dir);
    }

    // store_path must not emit two separators if dir ends with one.
    Store sl = {};
    str_copy(sl.dir, sizeof(sl.dir), np("C:\\cache\\"));
    char joined[sb::PATH_CAP];
    store_path(&sl, joined, sizeof(joined), "m" SB_SEP "ab");
    CHECKF(strcmp(joined, np("C:\\cache\\m\\ab")) == 0, "%s", joined);

    // Non-empty directory without sentinel is rejected by store_open and store_clear.
    char foreign[sb::PATH_CAP], keep[sb::PATH_CAP], subkeep[sb::PATH_CAP];
    test_temp_path8("foreign", foreign, sizeof(foreign));
    snprintf(keep, sizeof(keep), "%s" SB_SEP "important.txt", foreign);
    snprintf(subkeep, sizeof(subkeep), "%s" SB_SEP "m" SB_SEP "keep.txt", foreign);
    CHECK(write_file(keep, "do not delete", 13));
    CHECK(write_file(subkeep, "keep me", 7));
    CHECK(!store_open(&s, foreign, err, sizeof(err)) && err[0]);
    CHECK(exists(keep));

    Store forged = {};
    str_copy(forged.dir, sizeof(forged.dir), foreign);
    CHECK(!store_clear(&forged, err, sizeof(err)) && err[0]);
    CHECK(exists(keep) && exists(subkeep));

    str_copy(forged.dir, sizeof(forged.dir), refused[0]);      // a root
    CHECK(!store_clear(&forged, err, sizeof(err)) && err[0]);

    // Valid open writes sentinel; stale non-64-hex file under m\ is not deleted by store_trim.
    Store ok = {};
    if (!open_temp(&ok, "sent")) return;
    char sent[sb::PATH_CAP], foreign_m[sb::PATH_CAP];
    store_path(&ok, sent, sizeof(sent), ".simpbuild-cache");
    CHECK(exists(sent));
    store_path(&ok, foreign_m, sizeof(foreign_m), "m" SB_SEP "ab" SB_SEP "not-a-manifest.txt");
    CHECK(write_file(foreign_m, "x", 1));
    u64 now_unix = (now_filetime() - FT_UNIX_EPOCH) / FT_PER_MS;
    CHECK(file_set_mtime_ms(foreign_m, now_unix - 31ull * 86400 * 1000));
    store_trim(&ok, 0);
    CHECK(exists(foreign_m));

    // Link safety: a junction / symlink in m\ or log\ must never be traversed or written into.
    char victim[sb::PATH_CAP], precious[sb::PATH_CAP], mdir[sb::PATH_CAP], ldir[sb::PATH_CAP], mab[sb::PATH_CAP];
    test_temp_path8("victim", victim, sizeof(victim));
    snprintf(precious, sizeof(precious), "%s" SB_SEP "precious.txt", victim);
    CHECK(write_file(precious, "precious", 8));
    store_path(&ok, mdir, sizeof(mdir), "m");
    store_path(&ok, ldir, sizeof(ldir), "log");
    CHECK(file_delete(foreign_m));
    // Remove empty subdirs inside m\ so m\ itself can be replaced with a link.
    store_path(&ok, mab, sizeof(mab), "m" SB_SEP "ab");
    dir_link_remove(mab);
    if (dir_link_remove(mdir) && dir_link_remove(ldir)) {
        const bool j1 = dir_link(mdir, victim), j2 = dir_link(ldir, victim);
        if (j1 && j2) {
            Store reopen = {};
            CHECK(!store_open(&reopen, ok.dir, err, sizeof(err)) && err[0]);
            CHECK(!store_clear(&ok, err, sizeof(err)) && err[0]);
            CHECK(exists(precious));
            store_log(&ok, EV_HIT, 1, "should-not-write");
            char v_log[sb::PATH_CAP];
            snprintf(v_log, sizeof(v_log), "%s" SB_SEP "events.log", victim);
            CHECK(!exists(v_log));
        }
        dir_link_remove(mdir);
        dir_link_remove(ldir);
    }
}
