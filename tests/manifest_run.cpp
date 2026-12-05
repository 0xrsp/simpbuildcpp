// Verification helper for manifests until the executor exists (not a test):
//     simpbuild-tests.exe --sb-run <manifest> <source root> <build dir> <config> [--clang-cl <path>]
// Loads the manifest, writes compile_commands.json and the response files, then runs every edge's command line in
// dependency order, one at a time, with plain clang-cl (no `simpbuild cc`). An edge whose outputs exist, are newer
// than its inputs and whose command line is unchanged (runner.log) is skipped. Prints per-kind CPU-free wall sums.
#include "build/manifest.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include "zc/test.h"
#include <stdio.h>
#include <stdlib.h>

using namespace sb;
static constexpr u32 CAP = sb::PATH_CAP;

static bool newest_input_older(const Graph* g, const Edge* e, u64 oldest_out) {
    const Vec<u32>* lists[] = {&e->ins, &e->implicit};
    for (const Vec<u32>* l : lists)
        for (u32 i = 0; i < l->count; i++) {
            u64 mt, sz;
            if (!file_stat(g->nodes.data[l->data[i]].path, &mt, &sz) || mt > oldest_out) return false;
        }
    return true;
}

static void visit(const Graph* g, u32 e, u8* st, Vec<u32>* order) {
    if (st[e]) return;
    st[e] = 1;
    const Edge* ed = &g->edges.data[e];
    const Vec<u32>* lists[] = {&ed->ins, &ed->implicit, &ed->order_only};
    for (const Vec<u32>* l : lists)
        for (u32 i = 0; i < l->count; i++) {
            const i32 p = g->nodes.data[l->data[i]].producer;
            if (p >= 0) visit(g, (u32)p, st, order);
        }
    vec_push(order, e);
}

static int run_manifest(const char* file, const char* src, const char* build, const char* config, const char* cc) {
    char clang[CAP];
    if (cc)
        str_copy(clang, sizeof(clang), cc);
    else if (!find_program("clang-cl", clang, sizeof(clang))) {
        fprintf(stderr, "clang-cl not found\n");
        return 2;
    }
    ManifestOpts o = {file, src, build, config, clang};
    Graph g;
    graph_init(&g);
    char err[2048];
    const u64 t0 = now_ms();
    if (!manifest_load(&o, &g, err, sizeof(err))) {
        fprintf(stderr, "manifest: %s\n", err);
        return 2;
    }
    printf("loaded %u edges, %u nodes in %llu ms\n", g.edges.count, g.nodes.count, (unsigned long long)(now_ms() - t0));
    dir_create_all(g.build_dir);
    Vec<char> json = {};
    graph_compdb(&g, &json);
    char path[CAP];
    snprintf(path, sizeof(path), "%s\\compile_commands.json", g.build_dir);
    file_write_atomic_ex(path, json.data, json.count, ATOMIC_CREATE_DIRS, nullptr, 0);
    vec_free(&json);
    // Every edge: "<desc>\t<cmdline>\t<rsp, newlines as spaces>".
    Vec<char> dump = {};
    vec_append(&dump, "", 0);
    for (u32 i = 0; i < g.edges.count; i++) {
        const Edge* e = &g.edges.data[i];
        vec_append_str(&dump, e->desc ? e->desc : "");
        vec_append_str(&dump, "\t");
        vec_append_str(&dump, e->cmdline ? e->cmdline : "");
        vec_append_str(&dump, "\t");
        for (const char* r = e->rsp ? e->rsp : ""; *r; r++) vec_append(&dump, *r == '\n' ? " " : r, 1);
        vec_append_str(&dump, "\n");
    }
    snprintf(path, sizeof(path), "%s\\edges.txt", g.build_dir);
    file_write_atomic_ex(path, dump.data, dump.count, ATOMIC_CREATE_DIRS, nullptr, 0);
    vec_free(&dump);

    // Previous command lines: "<hex hash of cmdline> <first output>" lines.
    snprintf(path, sizeof(path), "%s\\runner.log", g.build_dir);
    Vec<char> log = {};
    file_read(path, &log);

    Vec<u32> order = {};
    u8* st = (u8*)calloc(g.edges.count + 1, 1);
    for (u32 i = 0; i < g.defaults.count; i++) {
        const i32 p = g.nodes.data[g.defaults.data[i]].producer;
        if (p >= 0) visit(&g, (u32)p, st, &order);
    }
    free(st);
    u64 kind_ms[8] = {}, kind_n[8] = {};
    u32 ran = 0, failed = 0;
    Vec<char> newlog = {};
    vec_append(&newlog, "", 0);
    u8* bad = (u8*)calloc(g.edges.count + 1, 1);       // failed, or an input's producer failed: skipped
    for (u32 k = 0; k < order.count; k++) {
        const Edge* e = &g.edges.data[order.data[k]];
        if (!e->cmdline) continue;
        const Vec<u32>* deps[] = {&e->ins, &e->implicit, &e->order_only};
        for (const Vec<u32>* l : deps)
            for (u32 i = 0; i < l->count; i++) {
                const i32 p = g.nodes.data[l->data[i]].producer;
                if (p >= 0 && bad[p]) bad[order.data[k]] = 1;
            }
        if (bad[order.data[k]]) continue;
        char hex[65];
        digest_hex(digest_of(e->cmdline, strlen(e->cmdline)), hex);
        char line[CAP + 80];
        snprintf(line, sizeof(line), "%s %s\n", hex, g.nodes.data[e->outs.data[0]].path);
        u64 oldest = ~0ull;
        bool all = true;
        for (u32 i = 0; i < e->outs.count; i++) {
            u64 mt, sz;
            if (!file_stat(g.nodes.data[e->outs.data[i]].path, &mt, &sz)) all = false;
            else if (mt < oldest) oldest = mt;
        }
        vec_append_str(&newlog, line);
        if (all && log.data && strstr(log.data, line) && newest_input_older(&g, e, oldest)) continue;
        for (u32 i = 0; i < e->outs.count; i++) {
            char d[CAP];
            path_dir_of(d, sizeof(d), g.nodes.data[e->outs.data[i]].path);
            dir_create_all(d);
        }
        if (e->rspfile) file_write_atomic_ex(e->rspfile, e->rsp, strlen(e->rsp), ATOMIC_CREATE_DIRS, nullptr, 0);
        printf("[%u/%u] %s\n", k + 1, order.count, e->desc);
        fflush(stdout);
        const u64 s = now_ms();
        RunResult r = {};
        char rerr[512];
        if (!run_capture(e->cmdline, e->cwd, &r, rerr, sizeof(rerr))) {
            printf("FAILED to start: %s\n%s\n", rerr, e->cmdline);
            failed++;
            bad[order.data[k]] = 1;
        } else {
            if (r.output.count) printf("%s", r.output.data);
            if (r.exit_code != 0) {
                printf("FAILED: %s (exit %d)\n%s\n", e->desc, r.exit_code, e->cmdline);
                failed++;
                bad[order.data[k]] = 1;
            }
        }
        run_result_free(&r);
        printf("@@ %llu %s\n", (unsigned long long)(now_ms() - s), g.nodes.data[e->outs.data[0]].path);
        kind_ms[e->kind] += now_ms() - s;
        kind_n[e->kind]++;
        ran++;
    }
    free(bad);
    file_write_atomic_ex(path, newlog.data, newlog.count, ATOMIC_CREATE_DIRS, nullptr, 0);
    static const char* const names[] = {"CC", "PCH", "RC", "LIB", "LINK", "CMD", "PHONY"};
    u64 total = 0;
    for (u32 i = 0; i < 7; i++)
        if (kind_n[i]) {
            printf("%-5s %4llu edges %8llu ms\n", names[i], (unsigned long long)kind_n[i], (unsigned long long)kind_ms[i]);
            total += kind_ms[i];
        }
    printf("ran %u of %u edges, %u failed, %llu ms\n", ran, order.count, failed, (unsigned long long)total);
    vec_free(&order);
    vec_free(&log);
    vec_free(&newlog);
    graph_free(&g);
    return failed ? 1 : 0;
}

TEST_EARLY(manifest_run_early) {
    if (argc < 6 || wcscmp(argv[1], L"--sb-run") != 0) return -1;
    char a[6][CAP] = {};
    for (int i = 2; i < argc && i < 8; i++) utf8_from_wide(a[i - 2], CAP, argv[i]);
    const char* cc = (argc >= 8 && !strcmp(a[4], "--clang-cl")) ? a[5] : nullptr;
    return run_manifest(a[0], a[1], a[2], a[3], cc);
}
