// The executor (DESIGN.md §10.5): dirty checking against <build dir>\.sb_log, parallel scheduling of the dirty edges
// (children run concurrently, output captured through one pipe each), progress output, the log and
// compile_commands.json.
//
// Log format (text, append-only, '\n' line ends; every path written once, records refer to paths by number):
//     # simpbuild log 1                         header (another version: the log is ignored and rewritten)
//     p <id> <path>                             path <id> (ids are 0, 1, 2... in order of appearance)
//     t <id> <mtime>                            the mtime (FILETIME, decimal) that following records mean for <id>
//     e <out id> <cmd hash hex> <n> <id>...     an edge ran: identified by its first output; the command hash
//                                               (SHA-256 of cmdline, rsp content, cwd) and every input (explicit,
//                                               implicit, discovered) with the mtime it had before the command ran
//     d <out id>                                the edge's record is void (written before the edge runs again)
// Loading replays the lines in order; the last `e` / `d` per edge wins. A line that doesn't parse (a torn tail
// after a crash, garbage) ends the loading: everything after it is ignored (those edges are dirty) and the log is
// rewritten before anything is appended. Also rewritten (compacted) when it is more than twice its live size.
#include "build/exec.h"
#include "cc/args.h"
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <windows.h>
#include <atomic>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {

constexpr char LOG_NAME[] = ".sb_log";
constexpr char LOG_HEADER[] = "# simpbuild log 1\n";
constexpr char COMPDB_NAME[] = "compile_commands.json";
constexpr u32 NONE = 0xFFFFFFFFu;
constexpr u32 MAX_JOBS = 256;
constexpr u32 MAX_WORKERS = 64;
constexpr u64 MAX_LOG_BYTES = 128ull * 1024 * 1024;
// Recorded for a dependency first seen after its command started and modified since: never equals a real mtime,
// so the edge runs again next time.
constexpr u64 MTIME_UNKNOWN = 1;

std::atomic<bool> g_stop;

BOOL WINAPI on_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_stop = true;
        return TRUE;    // children share the console and get it too; we wait for them
    }
    return FALSE;
}

// ---- small helpers --------------------------------------------------------------------------------------------

void append_u64(Vec<char>* out, u64 v) {
    char b[24];
    int n = snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
    vec_append(out, b, (u32)n);
}

// Last-write time of a file or directory; 0 when missing.
u64 stat_path(const char* path) {
    wchar_t w[PATH_CAP + 16];
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!path_wide_long(path, w, ARRAY_COUNT(w)) || !GetFileAttributesExW(w, GetFileExInfoStandard, &a)) return 0;
    u64 t = (u64)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
    return t > MTIME_UNKNOWN ? t : MTIME_UNKNOWN + 1;     // 0 = missing, 1 = unknown: never a real mtime
}

// True if `path` is outside `base`, too long, or has any intermediate / leaf component under `base` that is a
// reparse point (symlink / junction).
bool path_has_reparse_under(const char* base, const char* path) {
    u32 off = 0;
    if (!base || !base[0] || !path || !path_under(path, base, &off)) return true;
    const u32 plen = (u32)strlen(path);
    char cur[PATH_CAP];
    if (plen >= sizeof(cur)) return true;
    memcpy(cur, path, plen + 1);
    u32 pos = off;
    while (pos < plen) {
        u32 end = pos;
        while (end < plen && !is_sep(cur[end])) end++;
        const char saved = cur[end];
        cur[end] = 0;
        wchar_t w[PATH_CAP + 16];
        if (!path_wide_long(cur, w, ARRAY_COUNT(w))) return true;
        const DWORD attrs = GetFileAttributesW(w);
        cur[end] = saved;
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
        pos = end;
        while (pos < plen && is_sep(cur[pos])) pos++;
    }
    return false;
}

bool delete_path(const char* path, bool* failed) {
    wchar_t w[PATH_CAP + 16];
    if (!path_wide_long(path, w, ARRAY_COUNT(w))) return false;
    if (DeleteFileW(w)) return true;
    DWORD e = GetLastError();
    if (failed && e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) *failed = true;
    return false;
}

bool safe_delete_under(const char* build_dir, const char* path, bool* failed, char* err, u32 cap) {
    u32 off = 0;
    if (!build_dir[0] || !path_under(path, build_dir, &off) || off >= strlen(path)) {
        if (failed && !*failed) snprintf(err, cap, "refusing to delete path outside build dir: %s", path);
        if (failed) *failed = true;
        return false;
    }
    if (path_has_reparse_under(build_dir, path)) {
        if (failed && !*failed) snprintf(err, cap, "refusing to delete through reparse point: %s", path);
        if (failed) *failed = true;
        return false;
    }
    bool f = false;
    bool ok = delete_path(path, &f);
    if (f) {
        if (failed && !*failed) snprintf(err, cap, "can't delete %s", path);
        if (failed) *failed = true;
    }
    return ok;
}

Digest edge_hash(const Edge* e) {
    Hasher h;
    hasher_begin(&h);
    hasher_str(&h, e->cmdline ? e->cmdline : "");
    hasher_u64(&h, e->extra_cmds.count);
    for (u32 i = 0; i < e->extra_cmds.count; i++)
        hasher_str(&h, e->extra_cmds.data[i] ? e->extra_cmds.data[i] : "");
    hasher_str(&h, e->rsp ? e->rsp : "");
    hasher_str(&h, e->cwd ? e->cwd : "");
    return hasher_end(&h);
}

// Decimal / hex numbers in a log line; p advances. False when malformed.
bool parse_u64(const char** p, const char* end, u64* v) {
    const char* s = *p;
    u64 x = 0;
    u32 digits = 0;
    while (s < end && *s >= '0' && *s <= '9') {
        if (++digits > 19) return false;
        x = x * 10 + (u64)(*s - '0');
        s++;
    }
    if (!digits) return false;
    *v = x;
    *p = s;
    return true;
}

bool parse_u32(const char** p, const char* end, u32* v) {
    u64 x;
    if (!parse_u64(p, end, &x) || x >= NONE) return false;
    *v = (u32)x;
    return true;
}

bool parse_space(const char** p, const char* end) {
    if (*p >= end || **p != ' ') return false;
    (*p)++;
    return true;
}

bool write_file_if_changed(const char* path, const char* data, u32 len, char* err, u32 cap) {
    Vec<char> old = {};
    bool same = file_read(path, &old) && old.count == len && (len == 0 || memcmp(old.data, data, len) == 0);
    vec_free(&old);
    if (same) return true;
    return file_write_atomic_ex(path, data, len, ATOMIC_CREATE_DIRS, err, cap);
}

bool write_gen_files(const Graph* g, char* err, u32 cap) {
    for (u32 i = 0; i < g->gen_files.count; i++) {
        const GenFile* gf = &g->gen_files.data[i];
        u32 off = 0;
        if (!gf->path || !path_under(gf->path, g->build_dir, &off) || off >= strlen(gf->path)) {
            snprintf(err, cap, "generated file outside build dir: %s", gf->path ? gf->path : "?");
            return false;
        }
        if (path_has_reparse_under(g->build_dir, gf->path)) {
            snprintf(err, cap, "refusing to write through reparse point: %s", gf->path);
            return false;
        }
        const char* content = gf->content ? gf->content : "";
        const u32 len = (u32)strlen(content);
        Vec<char> old = {};
        const bool same = file_read(gf->path, &old) && old.count == len && (len == 0 || memcmp(old.data, content, len) == 0);
        vec_free(&old);
        if (same) continue;
        char parent[PATH_CAP];
        path_dir_of(parent, sizeof(parent), gf->path);
        if (parent[0] && !dir_create_all(parent)) {
            snprintf(err, cap, "can't create dir %s", parent);
            return false;
        }
        if (path_has_reparse_under(g->build_dir, gf->path)) {
            snprintf(err, cap, "refusing to write through reparse point: %s", gf->path);
            return false;
        }
        if (!file_write_atomic_ex(gf->path, content, len, ATOMIC_CREATE_DIRS, err, cap)) return false;
        // Backdate by 1 s so `simpbuild cc` (which skips caching files modified right before start) still caches it.
        u64 ms = 0;
        if (file_mtime_ms(gf->path, &ms) && ms > 1000) file_set_mtime_ms(gf->path, ms - 1000);
    }
    return true;
}

bool is_gen_file(const Graph* g, const char* path) {
    for (u32 i = 0; i < g->gen_files.count; i++)
        if (g->gen_files.data[i].path && str_ieq(g->gen_files.data[i].path, path)) return true;
    return false;
}

// ---- state ----------------------------------------------------------------------------------------------------

struct Record {
    Digest hash;
    u32 dep_off;        // into Exec::rec_nodes / rec_mtimes
    u32 dep_count;
    u32 bytes;          // size of its `e` line (compaction estimate)
    bool valid;
    bool produced;      // some dependency is an edge output (else the DFS needn't look at them)
};

enum EdgeState : u8 { ES_NEW, ES_VISITING, ES_WANTED };

struct Job {
    u32 edge;
    u64 start_ft;
    i32 exit_code;
    u32 failed_step;
    bool spawn_failed;
    char err[PATH_CAP + 128];
    Vec<char> output;
    bool have_deps;
    Vec<char*> deps;
};

struct Exec {
    Graph* g;
    const ExecOpts* o;
    ExecResult* r;
    char self[PATH_CAP];
    u32 jobs;

    // per node
    Vec<u64> mtime;             // 0 = missing
    Vec<u8> known;              // mtime stat'ed this run
    Vec<u32> stamp;             // scratch marks (stamp_gen)
    Vec<u32> log_id;            // node -> log path id (NONE)
    u32 stamp_gen;

    // per edge
    Vec<Record> recs;
    Vec<u8> state;              // EdgeState
    Vec<u8> dirty;
    Vec<u32> pending;           // unfinished dirty edges this one waits for
    Vec<u32> pos;               // DFS: next input to visit
    Vec<u32> adj_head;          // dependents: linked lists (adj_next / adj_val)
    Vec<u32> adj_next, adj_val;
    Vec<u32> edge_stamp;
    Vec<u32> heap;              // ready edges, min-heap on index (= graph order)

    // log, loaded
    Vec<u32> rec_nodes;
    Vec<u64> rec_mtimes;
    Vec<u32> id_node;           // log path id -> node
    Vec<u64> id_mtime;          // log path id -> current `t` value
    HANDLE log;                 // open for appending (null in a dry run)
    char log_path[PATH_CAP];
    Vec<char> wbuf;
    bool log_broken;            // a write failed: stop writing (edges stay dirty, which is safe)

    // dirs already created
    HashMap dirs;

    // output
    HANDLE con;                 // stdout when it is a console, else null
    DWORD con_mode;
    bool con_vt;
    bool status_open;           // a status line without its newline is on screen
    u32 width;
    u32 done;
    u64 last_status_ms;

    // in-process worker pool + shared compile cache context
    CcShared cc;
    bool cc_inited;
    SRWLOCK q_lock;
    CONDITION_VARIABLE q_work_cv;
    CONDITION_VARIABLE q_done_cv;
    Vec<Job*> todo;
    u32 todo_head;
    Vec<Job*> finished;
    bool q_shutdown;
    Vec<HANDLE> workers;
    u32 in_flight;
};

bool ensure_nodes(Exec* x) {
    const u32 n = x->g->nodes.count;
    if (x->mtime.count >= n) return true;
    if (!vec_reserve(&x->mtime, n) || !vec_reserve(&x->known, n) ||
        !vec_reserve(&x->stamp, n) || !vec_reserve(&x->log_id, n))
        return false;
    while (x->mtime.count < n) {
        x->mtime.data[x->mtime.count++] = 0;
        x->known.data[x->known.count++] = 0;
        x->stamp.data[x->stamp.count++] = 0;
        x->log_id.data[x->log_id.count++] = NONE;
    }
    return true;
}

u64 node_mtime(Exec* x, u32 n) {
    if (!ensure_nodes(x)) return stat_path(x->g->nodes.data[n].path);
    if (!x->known.data[n]) {
        x->mtime.data[n] = stat_path(x->g->nodes.data[n].path);
        x->known.data[n] = 1;
    }
    return x->mtime.data[n];
}

u64 node_restat(Exec* x, u32 n) {
    if (!ensure_nodes(x)) return stat_path(x->g->nodes.data[n].path);
    x->known.data[n] = 0;
    return node_mtime(x, n);
}

bool is_phony_node(const Exec* x, u32 n) {
    i32 p = x->g->nodes.data[n].producer;
    return p >= 0 && x->g->edges.data[p].kind == EDGE_PHONY;
}

// ---- output ---------------------------------------------------------------------------------------------------

void out_str(const char* s) { out_write(s, (u32)strlen(s)); }

void con_init(Exec* x) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    x->con = nullptr;
    if (!h || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return;
    x->con = h;
    x->con_mode = mode;
    x->con_vt = (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) ||
                SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    CONSOLE_SCREEN_BUFFER_INFO bi;
    x->width = 80;
    if (GetConsoleScreenBufferInfo(h, &bi) && bi.srWindow.Right > bi.srWindow.Left)
        x->width = (u32)(bi.srWindow.Right - bi.srWindow.Left + 1);
}

void con_done(Exec* x) {
    if (!x->con) return;
    if (x->status_open) out_str("\n");
    x->status_open = false;
    if (x->con_vt && !(x->con_mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING)) SetConsoleMode(x->con, x->con_mode);
}

void progress_text(Exec* x, u32 e, Vec<char>* out) {
    char head[48];
    snprintf(head, sizeof(head), "[%u/%u] ", x->done, x->r->total);
    vec_append_str(out, head);
    const Edge* ed = &x->g->edges.data[e];
    const char* label = ed->desc ? ed->desc : (ed->outs.count ? x->g->nodes.data[ed->outs.data[0]].path : "?");
    vec_append_sanitized(out, label, (u32)strlen(label));
}

// The overwritable status line (console without -v only), throttled during rapid bursts so ConPTY writes never stall.
void status(Exec* x, u32 e, bool force = false) {
    if (!x->con || x->o->verbose) return;
    const u64 now = now_ms();
    if (!force && x->status_open && x->done < x->r->total && now - x->last_status_ms < 25) return;
    x->last_status_ms = now;
    Vec<char> t = {};
    vec_append_str(&t, "\r");
    progress_text(x, e, &t);
    u32 max = x->width > 1 ? x->width - 1 : 1;
    if (t.count - 1 > max) {
        u32 cut = max + 1;
        while (cut > 1 && ((u8)t.data[cut] & 0xC0) == 0x80) cut--;     // not inside a UTF-8 sequence
        t.count = cut;
        t.data[cut] = 0;
    }
    if (x->con_vt) {
        vec_append_str(&t, "\x1b[K");
    } else {
        for (u32 n = t.count - 1; n < max; n++) vec_append(&t, " ", 1);
    }
    out_write(t.data, t.count);
    vec_free(&t);
    x->status_open = true;
}

// Permanent text: replaces an open status line.
void print_block(Exec* x, const char* s, u32 n) {
    if (x->status_open) {
        if (x->con_vt) {
            out_str("\r\x1b[K");
        } else {
            Vec<char> t = {};
            vec_append_str(&t, "\r");
            for (u32 i = 0; i + 1 < x->width; i++) vec_append(&t, " ", 1);
            vec_append_str(&t, "\r");
            out_write(t.data, t.count);
            vec_free(&t);
        }
        x->status_open = false;
    }
    out_write(s, n);
}

void append_output(Vec<char>* t, const Vec<char>* output) {
    if (!output->count) return;
    vec_append(t, output->data, output->count);
    if (output->data[output->count - 1] != '\n') vec_append_str(t, "\n");
}

// ---- log ------------------------------------------------------------------------------------------------------

void log_write(Exec* x) {
    if (!x->log || x->log_broken || !x->wbuf.count) {
        x->wbuf.count = 0;
        return;
    }
    if (!file_write_all(x->log, x->wbuf.data, x->wbuf.count)) {
        x->log_broken = true;
        err_printf("simpbuild: can't write %s: the build log is incomplete\n", x->log_path);
    }
    x->wbuf.count = 0;
}

// Log path id of node n, writing its `p` line when new.
u32 log_path_id(Exec* x, u32 n) {
    if (!ensure_nodes(x)) {
        x->log_broken = true;
        return NONE;
    }
    if (x->log_id.data[n] != NONE) return x->log_id.data[n];
    u32 id = x->id_node.count;
    if (!vec_push(&x->id_node, n) || !vec_push(&x->id_mtime, (u64)0)) {
        if (x->id_node.count > id) x->id_node.count = id;
        x->log_broken = true;
        return NONE;
    }
    x->log_id.data[n] = id;
    vec_append_str(&x->wbuf, "p ");
    append_u64(&x->wbuf, id);
    vec_append_str(&x->wbuf, " ");
    vec_append_str(&x->wbuf, x->g->nodes.data[n].path);
    vec_append_str(&x->wbuf, "\n");
    return id;
}

// Appends the record text of an edge to wbuf.
void log_record(Exec* x, u32 out_node, const Digest& hash, const u32* nodes, const u64* mtimes, u32 n) {
    u32 out_id = log_path_id(x, out_node);
    if (out_id == NONE) return;
    Vec<u32> ids = {};
    if (!vec_reserve(&ids, n)) {
        x->log_broken = true;
        return;
    }
    for (u32 i = 0; i < n; i++) {
        u32 id = log_path_id(x, nodes[i]);
        if (id == NONE) {
            vec_free(&ids);
            return;
        }
        if (x->id_mtime.data[id] != mtimes[i]) {
            x->id_mtime.data[id] = mtimes[i];
            vec_append_str(&x->wbuf, "t ");
            append_u64(&x->wbuf, id);
            vec_append_str(&x->wbuf, " ");
            append_u64(&x->wbuf, mtimes[i]);
            vec_append_str(&x->wbuf, "\n");
        }
        vec_push(&ids, id);
    }
    char hex[65];
    digest_hex(hash, hex);
    vec_append_str(&x->wbuf, "e ");
    append_u64(&x->wbuf, out_id);
    vec_append_str(&x->wbuf, " ");
    vec_append_str(&x->wbuf, hex);
    vec_append_str(&x->wbuf, " ");
    append_u64(&x->wbuf, n);
    for (u32 i = 0; i < ids.count; i++) {
        vec_append_str(&x->wbuf, " ");
        append_u64(&x->wbuf, ids.data[i]);
    }
    vec_append_str(&x->wbuf, "\n");
    vec_free(&ids);
}

// One line of the log; false when it doesn't parse (loading stops there).
bool log_line(Exec* x, const char* s, const char* end) {
    Graph* g = x->g;
    if (end - s < 2 || s[1] != ' ') return false;
    const char kind = s[0];
    const char* p = s + 2;
    if (kind == 'p') {
        u32 id;
        if (!parse_u32(&p, end, &id) || id != x->id_node.count || !parse_space(&p, end)) return false;
        u32 len = (u32)(end - p);
        if (len == 0 || len >= PATH_CAP) return false;
        char path[PATH_CAP];
        for (u32 i = 0; i < len; i++) {
            if ((u8)p[i] < 0x20 || (u8)p[i] == 0x7F) return false;
            path[i] = p[i];
        }
        path[len] = 0;
        if (!path_is_absolute(path) || path_is_network(path) || path_is_device(path)) return false;
        u32 n = graph_node(g, path);
        if (n == ~0u || !vec_push(&x->id_node, n) || !vec_push(&x->id_mtime, (u64)0)) return false;
        return true;
    }
    if (kind == 't') {
        u32 id;
        u64 t;
        if (!parse_u32(&p, end, &id) || id >= x->id_node.count || !parse_space(&p, end) || !parse_u64(&p, end, &t) ||
            p != end)
            return false;
        x->id_mtime.data[id] = t;
        return true;
    }
    if (kind == 'e' || kind == 'd') {
        u32 out_id;
        if (!parse_u32(&p, end, &out_id) || out_id >= x->id_node.count) return false;
        const u32 out = x->id_node.data[out_id];
        const i32 ei = g->nodes.data[out].producer;
        // A record of an edge that is gone (or whose first output changed) is parsed and dropped.
        const bool live = ei >= 0 && g->edges.data[ei].outs.count && g->edges.data[ei].outs.data[0] == out &&
                          g->edges.data[ei].kind != EDGE_PHONY;
        if (kind == 'd') {
            if (p != end) return false;
            if (live) x->recs.data[ei].valid = false;
            return true;
        }
        Digest h;
        u32 n;
        if (!parse_space(&p, end) || end - p < 64) return false;
        char hex[65];
        memcpy(hex, p, 64);
        hex[64] = 0;
        p += 64;
        if (!digest_parse(hex, &h) || !parse_space(&p, end) || !parse_u32(&p, end, &n)) return false;
        if ((u64)n * 2 > (u64)(end - p)) return false;
        // The hot loop of loading (hundreds of ids per compile record): parsed in place.
        const u32 off = x->rec_nodes.count;
        if (n > 0xFFFFFFFFu - off) return false;
        if (live && (!vec_reserve(&x->rec_nodes, off + n) || !vec_reserve(&x->rec_mtimes, off + n))) return false;
        u32* rn = x->rec_nodes.data + off;
        u64* rm = x->rec_mtimes.data + off;
        const u32 ids = x->id_node.count;
        const u32* id_node = x->id_node.data;
        const u64* id_mtime = x->id_mtime.data;
        bool produced = false;
        for (u32 i = 0; i < n; i++) {
            if (p >= end || *p != ' ') return false;
            const char* d = ++p;
            u32 id = 0;
            while (p < end && (u8)(*p - '0') < 10) id = id * 10 + (u32)(*p++ - '0');
            if (p == d || p - d > 9 || id >= ids) return false;
            if (live) {
                const u32 node = id_node[id];
                rn[i] = node;
                rm[i] = id_mtime[id];
                produced |= g->nodes.data[node].producer >= 0;
            }
        }
        if (p != end) return false;
        if (live) {
            x->rec_nodes.count = off + n;
            x->rec_mtimes.count = off + n;
            Record* rc = &x->recs.data[ei];
            rc->hash = h;
            rc->dep_off = off;
            rc->dep_count = n;
            rc->bytes = (u32)(end - s) + 1;
            rc->valid = true;
            rc->produced = produced;
        }
        return true;
    }
    return false;
}

// Rewrites the log from the live records (fresh path ids).
bool log_compact(Exec* x) {
    for (u32 i = 0; i < x->log_id.count; i++) x->log_id.data[i] = NONE;
    x->id_node.count = 0;
    x->id_mtime.count = 0;
    x->wbuf.count = 0;
    vec_append_str(&x->wbuf, LOG_HEADER);
    for (u32 e = 0; e < x->recs.count; e++) {
        const Record* rc = &x->recs.data[e];
        if (!rc->valid) continue;
        log_record(x, x->g->edges.data[e].outs.data[0], rc->hash, x->rec_nodes.data + rc->dep_off,
                   x->rec_mtimes.data + rc->dep_off, rc->dep_count);
    }
    // Truncate first: a crash in the middle leaves a short log (dirty edges), never old lines after new ones.
    LARGE_INTEGER zero = {};
    bool ok = SetFilePointerEx(x->log, zero, nullptr, FILE_BEGIN) && SetEndOfFile(x->log);
    if (ok) {
        ok = file_write_all(x->log, x->wbuf.data, x->wbuf.count);
    }
    x->wbuf.count = 0;
    return ok;
}

bool read_log_handle(HANDLE h, Vec<char>* text) {
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || (u64)sz.QuadPart > MAX_LOG_BYTES) return false;
    const u32 want = (u32)sz.QuadPart;
    if (!vec_reserve(text, want + 1)) return false;
    u32 total = 0;
    while (total < want) {
        DWORD got = 0;
        if (!ReadFile(h, text->data + total, want - total, &got, nullptr) || got == 0) break;
        total += got;
    }
    text->count = total;
    text->data[total] = 0;
    return true;
}

bool handle_is_regular_file(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO tag = {};
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) return false;
    return (tag.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0;
}

// Opens (dry run: just reads) the log and loads every record of the current graph.
bool log_load(Exec* x, char* err, u32 cap) {
    Graph* g = x->g;
    if (!path_join(x->log_path, sizeof(x->log_path), g->build_dir, LOG_NAME)) {
        snprintf(err, cap, "build dir path too long");
        return false;
    }
    Vec<char> text = {};
    if (x->o->dry_run) {
        wchar_t w[PATH_CAP + 16];
        if (path_wide_long(x->log_path, w, ARRAY_COUNT(w))) {
            HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                if (handle_is_regular_file(h)) read_log_handle(h, &text);
                CloseHandle(h);
            }
        }
    } else {
        if (!dir_create_all(g->build_dir)) {
            snprintf(err, cap, "can't create the build dir %s", g->build_dir);
            return false;
        }
        wchar_t w[PATH_CAP + 16];
        if (!path_wide_long(x->log_path, w, ARRAY_COUNT(w))) {
            snprintf(err, cap, "bad path %s", x->log_path);
            return false;
        }
        // Readers allowed, writers not: a second build in the same build dir fails here instead of mixing logs.
        HANDLE h = CreateFileW(w, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD code = GetLastError();
            if (code == ERROR_SHARING_VIOLATION)
                snprintf(err, cap, "another build is running in %s", g->build_dir);
            else
                snprintf(err, cap, "can't open %s (error %lu)", x->log_path, code);
            return false;
        }
        if (!handle_is_regular_file(h)) {
            CloseHandle(h);
            snprintf(err, cap, "refusing to open %s (reparse point or directory)", x->log_path);
            return false;
        }
        x->log = h;
        read_log_handle(h, &text);
    }

    const u32 len = text.count;
    const char* s = text.data;
    const u32 hl = (u32)strlen(LOG_HEADER);
    bool rewrite = false;
    u32 pos = 0;
    if (len == 0) {
        rewrite = true;
    } else if (len < hl || memcmp(s, LOG_HEADER, hl) != 0) {
        rewrite = true;
        pos = len;
    } else {
        pos = hl;
    }
    while (pos < len) {
        const char* nl = (const char*)memchr(s + pos, '\n', len - pos);
        if (!nl || !log_line(x, s + pos, nl)) {
            rewrite = true;
            break;
        }
        pos = (u32)(nl - s) + 1;
    }
    vec_free(&text);
    if (!ensure_nodes(x)) {
        snprintf(err, cap, "out of memory");
        return false;
    }
    for (u32 id = 0; id < x->id_node.count; id++) x->log_id.data[x->id_node.data[id]] = id;

    if (x->o->dry_run) return true;
    // Live size: the `e` lines of live records, plus a `p` and a `t` line per path they use.
    if (!rewrite) {
        u64 live = hl;
        for (u32 e = 0; e < x->recs.count; e++)
            if (x->recs.data[e].valid) live += x->recs.data[e].bytes;
        if ((u64)len > 2 * live) {
            const u32 mark = ++x->stamp_gen;
            for (u32 e = 0; e < x->recs.count; e++) {
                const Record* rc = &x->recs.data[e];
                if (!rc->valid) continue;
                u32 n0 = x->g->edges.data[e].outs.data[0];
                for (u32 i = 0; i <= rc->dep_count; i++) {
                    u32 n = i < rc->dep_count ? x->rec_nodes.data[rc->dep_off + i] : n0;
                    if (x->stamp.data[n] == mark) continue;
                    x->stamp.data[n] = mark;
                    live += 30 + strlen(g->nodes.data[n].path);
                }
            }
            rewrite = (u64)len > 2 * live;
        }
    }
    if (rewrite && !log_compact(x)) {
        snprintf(err, cap, "can't write %s", x->log_path);
        return false;
    }
    LARGE_INTEGER zero = {};
    SetFilePointerEx(x->log, zero, nullptr, FILE_END);
    return true;
}

// ---- batched stats --------------------------------------------------------------------------------------------

constexpr u32 LIST_MIN = 4;     // nodes of one directory needed before it is listed instead of stat'ed one by one

u32 name_off(const char* path) {
    u32 off = 0;
    for (u32 i = 0; path[i]; i++)
        if (path[i] == '\\') off = i + 1;
    return off;
}

u64 lower_hash(const char* s, u32 n, bool* ascii) {
    char buf[PATH_CAP];
    if (n >= PATH_CAP) n = PATH_CAP - 1;
    for (u32 i = 0; i < n; i++) {
        char c = s[i];
        if ((u8)c >= 0x80) *ascii = false;
        buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    return hash64(buf, n);
}

bool name_eq_ci(const char* a, const char* b) {
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return false;
        if (!x) return true;
    }
}

// Lists one directory and sets the mtime of the given nodes (all in it) from the listing. Nodes the listing can't
// settle (a name that isn't plain ASCII and wasn't found: case rules differ) stay unknown and get stat'ed alone.
void list_dir(Exec* x, const u32* nodes, u32 count) {
    Graph* g = x->g;
    const char* first = g->nodes.data[nodes[0]].path;
    const u32 dl = name_off(first);
    char pat[PATH_CAP + 2];
    if (dl == 0 || dl + 2 > sizeof(pat)) return;
    memcpy(pat, first, dl);
    pat[dl] = '*';
    pat[dl + 1] = 0;
    HashMap names = {};
    bool all_ascii = true;
    for (u32 i = 0; i < count; i++) {
        const char* p = g->nodes.data[nodes[i]].path;
        const u32 o = name_off(p);
        hm_put(&names, lower_hash(p + o, (u32)strlen(p + o), &all_ascii), i);   // a collision: one of them stat'ed
    }
    wchar_t w[PATH_CAP + 16];
    WIN32_FIND_DATAW fd;
    HANDLE h = path_wide_long(pat, w, ARRAY_COUNT(w))
                   ? FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH)
                   : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
            // No such directory: nothing in it exists.
            for (u32 i = 0; i < count; i++) {
                x->mtime.data[nodes[i]] = 0;
                x->known.data[nodes[i]] = 1;
            }
        }
        hm_free(&names);
        return;
    }
    u32 found = 0;
    do {
        char name[PATH_CAP];
        if (!utf8_from_wide(name, sizeof(name), fd.cFileName)) continue;
        bool ascii = true;
        u32 i;
        if (!hm_get(&names, lower_hash(name, (u32)strlen(name), &ascii), &i)) continue;
        const u32 n = nodes[i];
        const char* p = g->nodes.data[n].path;
        if (x->known.data[n] || !name_eq_ci(p + name_off(p), name)) continue;
        u64 t = (u64)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
        x->mtime.data[n] = t > MTIME_UNKNOWN ? t : MTIME_UNKNOWN + 1;
        x->known.data[n] = 1;
        found++;
    } while (found < count && FindNextFileW(h, &fd));
    const bool complete = found == count || GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    if (complete && all_ascii) {
        for (u32 i = 0; i < count; i++) {
            if (x->known.data[nodes[i]]) continue;
            x->mtime.data[nodes[i]] = 0;
            x->known.data[nodes[i]] = 1;
        }
    }
    hm_free(&names);
}

// Stats every node the dirty check may look at (edge inputs / outputs, recorded dependencies): one directory
// listing for a directory holding several of them (like ninja; a no-op build is mostly stats: ~17 us per
// GetFileAttributesExW vs. one listing per SDK include dir), the rest is stat'ed lazily.
void prefetch_stats(Exec* x) {
    Graph* g = x->g;
    if (!ensure_nodes(x)) return;
    const u32 mark = ++x->stamp_gen;
    Vec<u32> list = {};
    auto want = [&](u32 n) {
        if (x->stamp.data[n] == mark || x->known.data[n]) return;
        x->stamp.data[n] = mark;
        vec_push(&list, n);
    };
    for (u32 e = 0; e < g->edges.count; e++) {
        const Edge* ed = &g->edges.data[e];
        if (ed->kind == EDGE_PHONY) continue;
        for (u32 i = 0; i < ed->outs.count; i++) want(ed->outs.data[i]);
        for (u32 i = 0; i < ed->ins.count; i++)
            if (!is_phony_node(x, ed->ins.data[i])) want(ed->ins.data[i]);
        for (u32 i = 0; i < ed->implicit.count; i++)
            if (!is_phony_node(x, ed->implicit.data[i])) want(ed->implicit.data[i]);
        const Record* rc = &x->recs.data[e];
        if (rc->valid)
            for (u32 i = 0; i < rc->dep_count; i++) want(x->rec_nodes.data[rc->dep_off + i]);
    }
    // Group by directory: dir hash -> group; members chained through `next`.
    HashMap groups = {};
    Vec<u32> head = {}, gcount = {}, next = {};
    if (!vec_reserve(&next, list.count ? list.count : 1)) {
        vec_free(&list);
        return;
    }
    next.count = list.count;
    bool ok = true;
    for (u32 k = 0; k < list.count && ok; k++) {
        const char* p = g->nodes.data[list.data[k]].path;
        bool ascii = true;
        u64 h = lower_hash(p, name_off(p), &ascii);
        u32 gi;
        if (!hm_get(&groups, h, &gi)) {
            gi = head.count;
            if (!vec_push(&head, NONE) || !vec_push(&gcount, 0u) || !hm_put(&groups, h, gi)) {
                ok = false;
                break;
            }
        }
        next.data[k] = head.data[gi];
        head.data[gi] = k;
        gcount.data[gi]++;
    }
    Vec<u32> members = {};
    for (u32 gi = 0; ok && gi < head.count; gi++) {
        if (gcount.data[gi] < LIST_MIN) continue;
        members.count = 0;
        // Same hash, different directory (a collision): only those sharing the first one's directory are listed.
        const char* p0 = g->nodes.data[list.data[head.data[gi]]].path;
        const u32 d0 = name_off(p0);
        for (u32 k = head.data[gi]; k != NONE; k = next.data[k]) {
            const char* p = g->nodes.data[list.data[k]].path;
            if (name_off(p) == d0 && _strnicmp(p, p0, d0) == 0) vec_push(&members, list.data[k]);
        }
        if (members.count) list_dir(x, members.data, members.count);
    }
    vec_free(&members);
    vec_free(&head);
    vec_free(&gcount);
    vec_free(&next);
    hm_free(&groups);
    vec_free(&list);
}

// ---- dirty check ----------------------------------------------------------------------------------------------

// The inputs the DFS walks: recorded ones only when one of them is made by an edge.
u32 edge_dfs_count(const Edge* ed, const Record* rc) {
    return ed->ins.count + ed->implicit.count + ed->order_only.count + (rc->valid && rc->produced ? rc->dep_count : 0);
}

// Input k of an edge: kind 0 = explicit / implicit, 1 = order-only, 2 = discovered (recorded).
u32 edge_input(const Exec* x, const Edge* ed, const Record* rc, u32 k, u32* kind) {
    if (k < ed->ins.count) {
        *kind = 0;
        return ed->ins.data[k];
    }
    k -= ed->ins.count;
    if (k < ed->implicit.count) {
        *kind = 0;
        return ed->implicit.data[k];
    }
    k -= ed->implicit.count;
    if (k < ed->order_only.count) {
        *kind = 1;
        return ed->order_only.data[k];
    }
    k -= ed->order_only.count;
    *kind = 2;
    return x->rec_nodes.data[rc->dep_off + k];
}

void add_dependent(Exec* x, u32 producer, u32 e) {
    vec_push(&x->adj_val, e);
    vec_push(&x->adj_next, x->adj_head.data[producer]);
    x->adj_head.data[producer] = x->adj_val.count - 1;
    x->pending.data[e]++;
}

// Decides whether edge e must run; every edge it depends on is decided already (DFS post-order).
bool finalize(Exec* x, u32 e, char* err, u32 cap) {
    Graph* g = x->g;
    const Edge* ed = &g->edges.data[e];
    const Record* rc = &x->recs.data[e];
    bool dirty = false;
    const bool phony = ed->kind == EDGE_PHONY;
    // Missing sources (no command makes them) are errors; producers' dirtiness propagates.
    for (u32 k = 0; k < ed->ins.count + ed->implicit.count + ed->order_only.count; k++) {
        u32 kind;
        u32 n = edge_input(x, ed, rc, k, &kind);
        i32 p = g->nodes.data[n].producer;
        if (p < 0) {
            if (!node_mtime(x, n)) {
                if (x->o->dry_run && is_gen_file(g, g->nodes.data[n].path)) {
                    dirty = true;
                } else {
                    snprintf(err, cap, "%s, needed by %s, is missing and no command makes it", g->nodes.data[n].path,
                             ed->desc ? ed->desc : "?");
                    return false;
                }
            }
        } else if (kind == 0 && x->dirty.data[p]) {
            dirty = true;
        }
    }
    if (!phony && !dirty) {
        if (!ed->outs.count || !rc->valid) dirty = true;
        for (u32 i = 0; i < ed->outs.count && !dirty; i++)
            if (!node_mtime(x, ed->outs.data[i])) dirty = true;
        if (!dirty) {
            // Every recorded input still has its recorded mtime; recorded producers that run make this run too.
            const u32 mark = ++x->stamp_gen;
            if (!ensure_nodes(x)) {
                snprintf(err, cap, "out of memory");
                return false;
            }
            for (u32 i = 0; i < rc->dep_count && !dirty; i++) {
                u32 n = x->rec_nodes.data[rc->dep_off + i];
                x->stamp.data[n] = mark;
                if (node_mtime(x, n) != x->rec_mtimes.data[rc->dep_off + i]) {
                    dirty = true;
                } else if (rc->produced) {
                    i32 p = g->nodes.data[n].producer;
                    if (p >= 0 && (u32)p != e && x->state.data[p] == ES_WANTED && x->dirty.data[p]) dirty = true;
                }
            }
            // A new explicit / implicit input.
            for (u32 k = 0; k < ed->ins.count + ed->implicit.count && !dirty; k++) {
                u32 kind;
                u32 n = edge_input(x, ed, rc, k, &kind);
                if (!is_phony_node(x, n) && x->stamp.data[n] != mark) dirty = true;
            }
            if (!dirty && !digest_eq(edge_hash(ed), rc->hash)) dirty = true;
        }
    }
    x->dirty.data[e] = dirty;
    if (!dirty) return true;
    // Wait for every dependency that runs (order-only and recorded ones included).
    const u32 mark = ++x->stamp_gen;
    const u32 total = edge_dfs_count(ed, rc);
    for (u32 k = 0; k < total; k++) {
        u32 kind;
        u32 n = edge_input(x, ed, rc, k, &kind);
        i32 p = g->nodes.data[n].producer;
        if (p < 0 || (u32)p == e || x->state.data[p] != ES_WANTED || !x->dirty.data[p]) continue;
        if (x->edge_stamp.data[p] == mark) continue;
        x->edge_stamp.data[p] = mark;
        add_dependent(x, (u32)p, e);
    }
    return true;
}

// Iterative DFS from the targets' producers over every input (recorded ones too: a generated header found by the
// last run waits for its generator). A cycle through graph inputs is an error; one through a recorded input
// (stale dependency information) is ignored.
bool plan(Exec* x, const u32* targets, u32 count, char* err, u32 cap) {
    Graph* g = x->g;
    Vec<u32> stack = {};
    bool ok = true;
    for (u32 t = 0; t < count && ok; t++) {
        if (targets[t] >= g->nodes.count) {
            snprintf(err, cap, "bad target node %u", targets[t]);
            ok = false;
            break;
        }
        i32 root = g->nodes.data[targets[t]].producer;
        if (root < 0) {
            if (!node_mtime(x, targets[t])) {
                snprintf(err, cap, "%s is missing and no command makes it", g->nodes.data[targets[t]].path);
                ok = false;
            }
            continue;
        }
        if (x->state.data[root] != ES_NEW) continue;
        x->state.data[root] = ES_VISITING;
        vec_push(&stack, (u32)root);
        while (stack.count && ok) {
            u32 e = stack.data[stack.count - 1];
            const Edge* ed = &g->edges.data[e];
            const Record* rc = &x->recs.data[e];
            if (x->pos.data[e] >= edge_dfs_count(ed, rc)) {
                stack.count--;
                ok = finalize(x, e, err, cap);
                x->state.data[e] = ES_WANTED;
                continue;
            }
            u32 kind;
            u32 n = edge_input(x, ed, rc, x->pos.data[e]++, &kind);
            i32 p = g->nodes.data[n].producer;
            if (p < 0 || (u32)p == e) continue;
            if (x->state.data[p] == ES_VISITING) {
                if (kind == 2) continue;
                snprintf(err, cap, "dependency cycle: %s needs %s, which needs it back", ed->desc ? ed->desc : "?",
                         g->edges.data[p].desc ? g->edges.data[p].desc : "?");
                ok = false;
            } else if (x->state.data[p] == ES_NEW) {
                x->state.data[p] = ES_VISITING;
                vec_push(&stack, (u32)p);
            }
        }
    }
    vec_free(&stack);
    return ok;
}

// ---- ready heap -----------------------------------------------------------------------------------------------

bool heap_push(Vec<u32>* h, u32 v) {
    if (!vec_push(h, v)) return false;
    u32 i = h->count - 1;
    while (i) {
        u32 p = (i - 1) / 2;
        if (h->data[p] <= h->data[i]) break;
        u32 t = h->data[p];
        h->data[p] = h->data[i];
        h->data[i] = t;
        i = p;
    }
    return true;
}

u32 heap_pop(Vec<u32>* h) {
    u32 top = h->data[0];
    h->data[0] = h->data[--h->count];
    u32 i = 0;
    for (;;) {
        u32 l = 2 * i + 1, r = l + 1, m = i;
        if (l < h->count && h->data[l] < h->data[m]) m = l;
        if (r < h->count && h->data[r] < h->data[m]) m = r;
        if (m == i) break;
        u32 t = h->data[m];
        h->data[m] = h->data[i];
        h->data[i] = t;
        i = m;
    }
    return top;
}

// Edge e is finished successfully: its dependents may become ready.
void release_dependents(Exec* x, u32 e) {
    for (u32 k = x->adj_head.data[e]; k != NONE; k = x->adj_next.data[k]) {
        u32 d = x->adj_val.data[k];
        if (--x->pending.data[d] == 0) heap_push(&x->heap, d);
    }
}

// ---- running --------------------------------------------------------------------------------------------------

void ensure_dir_of(Exec* x, const char* path) {
    char dir[PATH_CAP];
    path_dir_of(dir, sizeof(dir), path);
    if (!dir[0]) return;
    u64 h = hash64_str(dir);
    u32 v;
    if (hm_get(&x->dirs, h, &v)) return;
    if (dir_create_all(dir)) hm_put(&x->dirs, h, 1);
}

const char* edge_step_cmd(const Edge* ed, u32 step) {
    if (step == 0) return ed->cmdline ? ed->cmdline : "";
    return (step - 1 < ed->extra_cmds.count && ed->extra_cmds.data[step - 1]) ? ed->extra_cmds.data[step - 1] : "";
}

void cmd_prog_basename(const char* cmdline, char* out, u32 cap) {
    if (!cap) return;
    out[0] = 0;
    if (!cmdline) return;
    const char* p = cmdline;
    while (*p == ' ' || *p == '\t') p++;
    const char* s = p;
    const char* e = p;
    if (*p == '"') {
        s = ++p;
        e = strchr(s, '"');
        if (!e) e = s + strlen(s);
    } else {
        while (*e && *e != ' ' && *e != '\t') e++;
    }
    const char* base = s;
    for (const char* q = s; q < e; q++)
        if (is_sep(*q)) base = q + 1;
    u32 len = (u32)(e - base);
    if (len >= cap) len = cap - 1;
    if (len) memcpy(out, base, len);
    out[len] = 0;
}

void print_failure(Exec* x, u32 e, u32 step, const Vec<char>* output, const char* why) {
    const Edge* ed = &x->g->edges.data[e];
    Vec<char> t = {};
    vec_append_str(&t, "FAILED: ");
    const char* desc = ed->desc ? ed->desc : "?";
    vec_append_sanitized(&t, desc, (u32)strlen(desc));
    vec_append_str(&t, "\n");
    vec_append_str(&t, edge_step_cmd(ed, step));
    vec_append_str(&t, "\n");
    if (output) append_output(&t, output);
    if (why) {
        vec_append_str(&t, "simpbuild: ");
        vec_append_str(&t, why);
        vec_append_str(&t, "\n");
    }
    print_block(x, t.data, t.count);
    vec_free(&t);
}

void free_job(Job* j) {
    if (!j) return;
    vec_free(&j->output);
    str_list_free(&j->deps);
    free(j);
}

void run_job(Exec* x, Job* j) {
    const Edge* ed = &x->g->edges.data[j->edge];
    const bool use_cc = (ed->kind == EDGE_CC || ed->kind == EDGE_PCH) && !x->o->no_cache;
    u32 first_run_step = 0;
    if (use_cc) {
        CcExecReq req = {};
        req.root_opt = x->g->root[0] ? x->g->root : nullptr;
        req.cwd = ed->cwd;
        req.raw_cmdline = ed->cmdline ? ed->cmdline : "";
        req.caller_depfile_abs = ed->depfile;
        req.capture_io = true;
        req.skip_depfile_write = true;
        CcExecOut co = {};
        cc_exec(&x->cc, &req, &co);
        j->exit_code = co.exit_code;
        j->spawn_failed = co.spawn_failed;
        if (co.err[0]) str_copy(j->err, sizeof(j->err), co.err);
        j->output = co.output;
        j->have_deps = co.have_deps;
        j->deps = co.deps;
        if (j->spawn_failed || j->exit_code != 0) {
            j->failed_step = 0;
            return;
        }
        first_run_step = 1;
    } else if (ed->depfile) {
        delete_path(ed->depfile, nullptr);      // a stale one must never be read as this run's
    }
    // llvm-ar updates an existing archive in place; delete any prior archive so removed objects never linger.
    if (ed->kind == EDGE_LIB && ed->outs.count > 0) {
        delete_path(x->g->nodes.data[ed->outs.data[0]].path, nullptr);
    }

    const u32 total_steps = 1 + ed->extra_cmds.count;
    for (u32 step = first_run_step; step < total_steps; step++) {
        if (step > 0 && g_stop) break;
        const char* step_cmd = edge_step_cmd(ed, step);
        const u64 t0 = now_ms();
        Slot slot = {};
        if (!x->cc.disabled) slot_acquire(&slot);
        RunResult rr = {};
        char rerr[512] = "";
        const bool started = run_capture(step_cmd, ed->cwd, &rr, rerr, sizeof(rerr));
        if (!x->cc.disabled) slot_release(&slot);

        if (!x->cc.disabled && x->cc.store_ok) {
            const u64 d = now_ms() - t0;
            const u32 ms = d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)d;
            char prog[PATH_CAP];
            cmd_prog_basename(step_cmd, prog, sizeof(prog));
            cc_shared_log(&x->cc, started ? EV_RUN : EV_ERROR, ms, started ? prog : rerr);
        }

        if (rr.output.count) {
            if (j->output.count && j->output.data[j->output.count - 1] != '\n') vec_append_str(&j->output, "\n");
            vec_append(&j->output, rr.output.data, rr.output.count);
        }
        const i32 ec = rr.exit_code;
        run_result_free(&rr);

        if (!started) {
            j->spawn_failed = true;
            j->failed_step = step;
            j->exit_code = 1;
            str_copy(j->err, sizeof(j->err), rerr);
            return;
        }
        j->exit_code = ec;
        if (ec != 0) {
            j->failed_step = step;
            return;
        }
    }
}

DWORD WINAPI worker_main(void* arg) {
    Exec* x = (Exec*)arg;
    for (;;) {
        Job* j = nullptr;
        AcquireSRWLockExclusive(&x->q_lock);
        while (x->todo_head >= x->todo.count && !x->q_shutdown) {
            SleepConditionVariableSRW(&x->q_work_cv, &x->q_lock, INFINITE, 0);
        }
        if (x->todo_head < x->todo.count) {
            j = x->todo.data[x->todo_head++];
            if (x->todo_head >= x->todo.count) {
                x->todo_head = 0;
                x->todo.count = 0;
            }
        } else if (x->q_shutdown) {
            ReleaseSRWLockExclusive(&x->q_lock);
            return 0;
        }
        ReleaseSRWLockExclusive(&x->q_lock);
        if (!j) continue;

        run_job(x, j);

        AcquireSRWLockExclusive(&x->q_lock);
        vec_push(&x->finished, j);
        ReleaseSRWLockExclusive(&x->q_lock);
        WakeConditionVariable(&x->q_done_cv);
    }
}

// Starts edge e (prepares output dirs / rsp, enqueues onto worker pool). False when it couldn't start (reported).
bool start_edge(Exec* x, u32 e) {
    Graph* g = x->g;
    const Edge* ed = &g->edges.data[e];
    char err[PATH_CAP + 128] = "";
    for (u32 i = 0; i < ed->outs.count; i++) ensure_dir_of(x, g->nodes.data[ed->outs.data[i]].path);
    if (ed->depfile) ensure_dir_of(x, ed->depfile);
    if (ed->rspfile &&
        !write_file_if_changed(ed->rspfile, ed->rsp ? ed->rsp : "", ed->rsp ? (u32)strlen(ed->rsp) : 0, err,
                               sizeof(err))) {
        print_failure(x, e, 0, nullptr, err);
        return false;
    }
    // The old record is void from now on: a crash or a failure must leave this edge dirty.
    if (x->recs.data[e].valid) {
        const u32 out_id = log_path_id(x, ed->outs.data[0]);
        if (out_id != NONE) {
            vec_append_str(&x->wbuf, "d ");
            append_u64(&x->wbuf, out_id);
            vec_append_str(&x->wbuf, "\n");
            log_write(x);
        }
        x->recs.data[e].valid = false;
    }

    Job* j = (Job*)calloc(1, sizeof(Job));
    if (!j) {
        print_failure(x, e, 0, nullptr, "out of memory");
        return false;
    }
    j->edge = e;
    j->start_ft = now_filetime();

    AcquireSRWLockExclusive(&x->q_lock);
    const bool pushed = vec_push(&x->todo, j);
    ReleaseSRWLockExclusive(&x->q_lock);
    if (!pushed) {
        free_job(j);
        print_failure(x, e, 0, nullptr, "out of memory");
        return false;
    }
    x->in_flight++;
    WakeConditionVariable(&x->q_work_cv);

    if (x->o->verbose) {
        Vec<char> t = {};
        vec_append_str(&t, ed->cmdline ? ed->cmdline : "");
        vec_append_str(&t, "\n");
        for (u32 k = 0; k < ed->extra_cmds.count; k++) {
            if (ed->extra_cmds.data[k]) {
                vec_append_str(&t, ed->extra_cmds.data[k]);
                vec_append_str(&t, "\n");
            }
        }
        print_block(x, t.data, t.count);
        vec_free(&t);
    } else {
        status(x, e);
    }
    return true;
}

// Records the edge's dependencies (either already resolved in `mem_deps` or read from `ed->depfile`) in the log.
bool record_edge(Exec* x, u32 e, u64 start_ft, const Vec<char*>* mem_deps, char* why, u32 cap) {
    Graph* g = x->g;
    const Edge* ed = &g->edges.data[e];
    Vec<u32> nodes = {};
    Vec<u64> mtimes = {};
    const u32 mark = ++x->stamp_gen;
    if (!ensure_nodes(x)) {
        snprintf(why, cap, "out of memory");
        return false;
    }
    auto add = [&](u32 n, bool discovered) {
        if (n == ~0u || !ensure_nodes(x)) return;
        if (x->stamp.data[n] == mark || is_phony_node(x, n)) return;
        x->stamp.data[n] = mark;
        u64 t;
        if (x->known.data[n] && x->mtime.data[n]) {
            t = x->mtime.data[n];       // stat'ed before the command started
        } else {
            t = node_restat(x, n);
            if (discovered && t >= start_ft) t = MTIME_UNKNOWN;
        }
        vec_push(&nodes, n);
        vec_push(&mtimes, t);
    };
    for (u32 i = 0; i < ed->ins.count; i++) add(ed->ins.data[i], false);
    for (u32 i = 0; i < ed->implicit.count; i++) add(ed->implicit.data[i], false);
    bool ok = true;
    if (mem_deps) {
        for (u32 i = 0; i < mem_deps->count; i++) {
            if (mem_deps->data[i] && mem_deps->data[i][0]) add(graph_node(g, mem_deps->data[i]), true);
        }
    } else if (ed->depfile) {
        Vec<char> text = {};
        Vec<char*> deps = {};
        if (!file_read(ed->depfile, &text)) {
            snprintf(why, cap, "the command didn't write its depfile %s", ed->depfile);
            ok = false;
        } else if (!depfile_parse(text.data, text.count, &deps)) {
            snprintf(why, cap, "can't parse the depfile %s", ed->depfile);
            ok = false;
        } else {
            for (u32 i = 0; i < deps.count; i++) {
                char abs[PATH_CAP];
                path_absolute(deps.data[i], ed->cwd ? ed->cwd : g->build_dir, abs, sizeof(abs));
                if (!abs[0]) continue;
                add(graph_node(g, abs), true);
            }
            delete_path(ed->depfile, nullptr);
        }
        str_list_free(&deps);
        vec_free(&text);
    }
    if (ok && ed->outs.count) {
        log_record(x, ed->outs.data[0], edge_hash(ed), nodes.data, mtimes.data, nodes.count);
        log_write(x);
    }
    vec_free(&nodes);
    vec_free(&mtimes);
    return ok;
}

void finish_job(Exec* x, Job* j, bool* stopping) {
    Graph* g = x->g;
    const u32 e = j->edge;
    const Edge* ed = &g->edges.data[e];
    x->in_flight--;
    x->done++;

    if (j->spawn_failed) {
        x->r->failed++;
        print_failure(x, e, j->failed_step, &j->output, j->err[0] ? j->err : "can't start command");
        if (!x->o->keep_going) *stopping = true;
        free_job(j);
        return;
    }

    char why[PATH_CAP + 128] = "";
    bool ok = j->exit_code == 0;
    if (ok) {
        for (u32 i = 0; i < ed->outs.count; i++) {
            node_restat(x, ed->outs.data[i]);
            if (x->cc_inited) id_invalidate(&x->cc.ids, g->nodes.data[ed->outs.data[i]].path);
        }
        if (ed->kind == EDGE_CMD && x->cc_inited) id_invalidate_under(&x->cc.ids, g->build_dir);
        ok = record_edge(x, e, j->start_ft, j->have_deps ? &j->deps : nullptr, why, sizeof(why));
    }
    x->r->ran++;
    if (ok) {
        if (!x->con || x->o->verbose || j->output.count) {
            Vec<char> t = {};
            progress_text(x, e, &t);
            vec_append_str(&t, "\n");
            append_output(&t, &j->output);
            print_block(x, t.data, t.count);
            vec_free(&t);
        } else {
            status(x, e, x->done == x->r->total);
        }
        release_dependents(x, e);
    } else if (g_stop) {
        // Interrupted (Ctrl-C reached the child too): not reported as a failure.
        x->r->interrupted = true;
    } else {
        x->r->failed++;
        print_failure(x, e, j->failed_step, &j->output, why[0] ? why : nullptr);
        if (!x->o->keep_going) *stopping = true;
    }
    free_job(j);
}

void stop_workers(Exec* x) {
    if (x->workers.count) {
        AcquireSRWLockExclusive(&x->q_lock);
        x->q_shutdown = true;
        ReleaseSRWLockExclusive(&x->q_lock);
        WakeAllConditionVariable(&x->q_work_cv);
        for (u32 i = 0; i < x->workers.count; i++) {
            WaitForSingleObject(x->workers.data[i], INFINITE);
            CloseHandle(x->workers.data[i]);
        }
        vec_free(&x->workers);
    }
    for (u32 i = x->todo_head; i < x->todo.count; i++) free_job(x->todo.data[i]);
    for (u32 i = 0; i < x->finished.count; i++) free_job(x->finished.data[i]);
    vec_free(&x->todo);
    vec_free(&x->finished);
}

void exec_free(Exec* x) {
    stop_workers(x);
    if (x->cc_inited) {
        cc_shared_free(&x->cc);
        x->cc_inited = false;
    }
    vec_free(&x->mtime);
    vec_free(&x->known);
    vec_free(&x->stamp);
    vec_free(&x->log_id);
    vec_free(&x->recs);
    vec_free(&x->state);
    vec_free(&x->dirty);
    vec_free(&x->pending);
    vec_free(&x->pos);
    vec_free(&x->adj_head);
    vec_free(&x->adj_next);
    vec_free(&x->adj_val);
    vec_free(&x->edge_stamp);
    vec_free(&x->heap);
    vec_free(&x->rec_nodes);
    vec_free(&x->rec_mtimes);
    vec_free(&x->id_node);
    vec_free(&x->id_mtime);
    vec_free(&x->wbuf);
    hm_free(&x->dirs);
    if (x->log) CloseHandle(x->log);
    x->log = nullptr;
}

template <class T> bool vec_fill(Vec<T>* v, u32 n, T value) {
    if (!vec_reserve(v, n ? n : 1)) return false;
    for (u32 i = 0; i < n; i++) v->data[i] = value;
    v->count = n;
    return true;
}

}   // namespace

bool exec_compdb(const Graph* g, char* err, u32 cap) {
    char path[PATH_CAP];
    if (!path_join(path, sizeof(path), g->build_dir, COMPDB_NAME)) {
        snprintf(err, cap, "build dir path too long");
        return false;
    }
    Vec<char> json = {};
    graph_compdb(g, &json);
    bool ok = write_file_if_changed(path, json.data ? json.data : "", json.count, err, cap);
    vec_free(&json);
    return ok;
}

void exec_request_stop() { g_stop = true; }

bool exec_build(Graph* g, const ExecOpts* o, ExecResult* r, char* err, u32 cap) {
    *r = {};
    if (cap) err[0] = 0;
    if (!g->build_dir[0]) {
        snprintf(err, cap, "no build dir");
        return false;
    }
    Exec* x = (Exec*)calloc(1, sizeof(Exec));
    if (!x) {
        snprintf(err, cap, "out of memory");
        return false;
    }
    x->g = g;
    x->o = o;
    x->r = r;
    if (o->self_exe) {
        str_copy(x->self, sizeof(x->self), o->self_exe);
        path_normalize(x->self);
    } else if (!o->dry_run) {
        snprintf(err, cap, "no simpbuild exe to run commands with");
        free(x);
        return false;
    }
    x->jobs = o->jobs ? o->jobs : slots_count();
    if (x->jobs > MAX_JOBS) x->jobs = MAX_JOBS;
    g_stop = false;

    const u32 ne = g->edges.count;
    bool ok = vec_fill(&x->recs, ne, Record{}) && vec_fill(&x->state, ne, (u8)ES_NEW) &&
              vec_fill(&x->dirty, ne, (u8)0) && vec_fill(&x->pending, ne, 0u) && vec_fill(&x->pos, ne, 0u) &&
              vec_fill(&x->adj_head, ne, NONE) && vec_fill(&x->edge_stamp, ne, 0u);
    if (!ok) snprintf(err, cap, "out of memory");
    if (ok) ok = log_load(x, err, cap);
    if (ok && !o->dry_run) ok = write_gen_files(g, err, cap);
    if (ok && !o->dry_run) ok = exec_compdb(g, err, cap);
    if (ok) prefetch_stats(x);

    const u32* targets = o->targets ? o->targets : g->defaults.data;
    const u32 tcount = o->targets ? o->target_count : g->defaults.count;
    if (ok) ok = plan(x, targets, tcount, err, cap);
    if (!ok) {
        exec_free(x);
        free(x);
        return false;
    }

    for (u32 e = 0; e < ne; e++) {
        if (x->state.data[e] != ES_WANTED || !x->dirty.data[e]) continue;
        if (g->edges.data[e].kind != EDGE_PHONY) r->total++;
        if (x->pending.data[e] == 0 && !heap_push(&x->heap, e)) {
            snprintf(err, cap, "out of memory");
            exec_free(x);
            free(x);
            return false;
        }
    }
    if (r->total == 0) {
        out_str("simpbuild: no work to do.\n");
        exec_free(x);
        free(x);
        return true;
    }

    con_init(x);
    if (o->dry_run) {
        while (x->heap.count) {
            u32 e = heap_pop(&x->heap);
            const Edge* ed = &g->edges.data[e];
            if (ed->kind != EDGE_PHONY) {
                x->done++;
                Vec<char> t = {};
                progress_text(x, e, &t);
                vec_append_str(&t, "\n");
                if (o->verbose && ed->cmdline) {
                    vec_append_str(&t, ed->cmdline);
                    vec_append_str(&t, "\n");
                    for (u32 k = 0; k < ed->extra_cmds.count; k++) {
                        if (ed->extra_cmds.data[k]) {
                            vec_append_str(&t, ed->extra_cmds.data[k]);
                            vec_append_str(&t, "\n");
                        }
                    }
                }
                out_write(t.data, t.count);
                vec_free(&t);
            }
            release_dependents(x, e);
        }
        con_done(x);
        exec_free(x);
        free(x);
        return true;
    }

    cc_shared_init(&x->cc, g->root[0] ? g->root : nullptr, g->build_dir);
    x->cc_inited = true;

    u32 nworkers = x->jobs < r->total ? x->jobs : r->total;
    if (nworkers > MAX_WORKERS) nworkers = MAX_WORKERS;
    if (nworkers < 1) nworkers = 1;
    for (u32 i = 0; i < nworkers; i++) {
        HANDLE th = CreateThread(nullptr, 256 * 1024, worker_main, x, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!th || !vec_push(&x->workers, th)) {
            if (th) {
                AcquireSRWLockExclusive(&x->q_lock);
                x->q_shutdown = true;
                ReleaseSRWLockExclusive(&x->q_lock);
                WakeAllConditionVariable(&x->q_work_cv);
                WaitForSingleObject(th, INFINITE);
                CloseHandle(th);
            }
            if (x->workers.count == 0) {
                snprintf(err, cap, "can't start worker threads");
                con_done(x);
                exec_free(x);
                free(x);
                return false;
            }
            break;
        }
    }

    SetConsoleCtrlHandler(on_ctrl, TRUE);
    bool stopping = false;
    Vec<Job*> batch = {};
    for (;;) {
        if (g_stop) {
            stopping = true;
            r->interrupted = true;
        }
        while (!stopping && x->in_flight < x->jobs && x->heap.count) {
            u32 e = heap_pop(&x->heap);
            if (g->edges.data[e].kind == EDGE_PHONY) {
                release_dependents(x, e);
                continue;
            }
            if (!start_edge(x, e)) {
                x->done++;
                r->failed++;
                if (!o->keep_going) stopping = true;
            }
        }
        if (x->in_flight == 0) break;

        batch.count = 0;
        AcquireSRWLockExclusive(&x->q_lock);
        if (x->finished.count == 0) {
            SleepConditionVariableSRW(&x->q_done_cv, &x->q_lock, 25, 0);
        }
        if (x->finished.count) {
            Vec<Job*> tmp = batch;
            batch = x->finished;
            x->finished = tmp;
        }
        ReleaseSRWLockExclusive(&x->q_lock);

        for (u32 i = 0; i < batch.count; i++) {
            finish_job(x, batch.data[i], &stopping);
        }
    }
    vec_free(&batch);
    SetConsoleCtrlHandler(on_ctrl, FALSE);
    stop_workers(x);
    cc_shared_flush_logs(&x->cc);
    if (g_stop) r->interrupted = true;
    con_done(x);
    if (r->interrupted) err_printf("simpbuild: interrupted\n");
    const bool success = r->failed == 0 && !r->interrupted && r->ran == r->total;
    exec_free(x);
    free(x);
    return success;
}

bool exec_clean(Graph* g, char* err, u32 cap) {
    if (cap) err[0] = 0;
    if (!g->build_dir[0]) {
        snprintf(err, cap, "no build dir");
        return false;
    }
    char log[PATH_CAP];
    if (!path_join(log, sizeof(log), g->build_dir, LOG_NAME)) {
        snprintf(err, cap, "build dir path too long");
        return false;
    }
    // Acquire exclusive lock on .sb_log if it exists so we never race an active build.
    HANDLE hlog = INVALID_HANDLE_VALUE;
    wchar_t wlog[PATH_CAP + 16];
    if (!path_wide_long(log, wlog, ARRAY_COUNT(wlog))) {
        snprintf(err, cap, "bad path %s", log);
        return false;
    }
    hlog = CreateFileW(wlog, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hlog == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_SHARING_VIOLATION) {
            snprintf(err, cap, "another build is running in %s", g->build_dir);
            return false;
        }
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
            snprintf(err, cap, "can't open %s (error %lu)", log, code);
            return false;
        }
    } else if (!handle_is_regular_file(hlog)) {
        CloseHandle(hlog);
        snprintf(err, cap, "refusing to clean %s (reparse point or directory)", log);
        return false;
    }

    bool failed = false;
    for (u32 e = 0; e < g->edges.count; e++) {
        const Edge* ed = &g->edges.data[e];
        if (ed->kind == EDGE_PHONY) continue;
        for (u32 i = 0; i < ed->outs.count; i++) {
            const char* p = g->nodes.data[ed->outs.data[i]].path;
            safe_delete_under(g->build_dir, p, &failed, err, cap);
        }
        if (ed->depfile) safe_delete_under(g->build_dir, ed->depfile, &failed, err, cap);
        if (ed->rspfile) safe_delete_under(g->build_dir, ed->rspfile, &failed, err, cap);
    }
    if (hlog != INVALID_HANDLE_VALUE) CloseHandle(hlog);
    safe_delete_under(g->build_dir, log, &failed, err, cap);
    return !failed;
}

}   // namespace sb
