// simpbuild serve, the daemon (DESIGN.md §9.3): records of recent compiles (from `simpbuild cc` over the pipe), one
// recursive directory watch per root, and prewarm compiles (`simpbuild cc --prewarm`) of the records whose
// dependencies changed.
//
// Threads: the pipe server's (one per client: records, status, stop) and the engine (serve_run's thread: an I/O
// completion port for the directory watches, the prewarm job's process notifications and wake-ups). One lock guards
// everything; the engine alone touches watch handles and processes.
//
// Files: the daemon holds nothing open in watched trees but the directory handles (FILE_LIST_DIRECTORY, every share
// mode), its cwd is the cache dir, and the prewarm processes write only temp files next to the object (cc.cpp).
#include "serve/serve.h"
#include "serve/proto.h"
#include "os/os.h"
#include "zc/hashmap.h"
#include "zc/pipe.h"
#include "zc/proc.h"
#include "zc/str.h"
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {

constexpr u32 MAX_RECORDS = 20000;
constexpr u64 MAX_REC_BYTES = 128ull * 1024 * 1024;
constexpr u32 MAX_NODES = 500000;
constexpr u32 MAX_ROOTS = 256;
constexpr u32 MAX_RUNNING = 32;
constexpr u32 MAX_ERRORS = 8;
constexpr u64 DEBOUNCE_MS = 300;            // quiet time after the last relevant change
constexpr u64 SETTLE_MS = 400;              // cc stores nothing built from a file modified < 100 ms before it started
constexpr u32 OVERFLOW_BURST = 256;         // a watch buffer overflow prewarms at most this many records of the root
constexpr u32 WATCH_BUF = 64 * 1024;        // ReadDirectoryChangesW buffer per root (env SIMPBUILD_SERVE_WATCH_BUF:
                                            // tests force overflows with a small one)
constexpr u64 ROOT_RETRY_MS = 10000;        // reopen a root whose watch failed
constexpr u64 PREWARM_TIMEOUT_MS = 15 * 60 * 1000;
constexpr u32 NONE = 0xFFFFFFFFu;
constexpr ULONG_PTR KEY_WAKE = 1, KEY_JOB = 2, KEY_WATCH = 0x1000;     // KEY_WATCH + root index

const char* const IGNORED_EXT[] = {".obj", ".d", ".pch", ".tmp", ".sbkey", ".res", ".lib", ".exe", ".pdb", ".ilk"};

struct Record {
    bool live;
    bool pending;           // a dependency changed; waits for the debounce
    bool running;           // a prewarm of it runs now
    u8 queued;              // 0 = not queued, 1 = in queue, 2 = scratch mark during flush_pending
    u32 gen;                // bumped on every reuse of the slot (queue entries carry it)
    u64 key_hash;
    char* key;              // lower(cwd) "\n" lower(obj)
    RecordMsg msg;
    u32 root;               // index into roots, or NONE
    u64 recorded_ms;
    u64 changed_ms;
    Vec<u32> nodes;         // dependency nodes this record is listed in
};

struct DepNode {
    char* path;             // lower-cased absolute path
    Vec<u32> recs;
};

struct Root {
    char* path;             // normalized (null: free slot)
    char* lower;
    u32 refs;               // live records with this root
    HANDLE dir;             // the watch (INVALID_HANDLE_VALUE: not watching)
    bool io_pending;        // a ReadDirectoryChangesW is outstanding: ov / buf in use
    bool opening;           // open_watch_dir is in flight outside d->lock
    OVERLAPPED ov;
    u8* buf;
    u64 retry_ms;
    u64 overflows;
    char err[160];
};

struct QueueItem {
    u32 rec, gen;
};

struct PendingEntry {
    u32 rec, gen;
    u64 changed_ms;
};

struct Running {
    HANDLE process;
    HANDLE job;             // per-prewarm nested job (kill-on-close + TerminateJobObject kills grandchild clang-cl)
    u32 rec, gen;
    u64 start_ms;
    char what[PATH_CAP];
};

struct Daemon {
    SRWLOCK lock;
    char cache_dir[PATH_CAP];
    char self[PATH_CAP];
    HANDLE port;
    HANDLE job;
    volatile LONG stop;
    u64 started_ms;

    Vec<Record> recs;
    Vec<u32> free_recs;
    u32 live;
    u64 rec_bytes;          // total stored RecordMsg::buf_bytes across live records
    HashMap rec_map;        // key_hash -> record index
    Vec<DepNode> nodes;
    HashMap node_map;       // hash64(lower path) -> node index
    u64 node_entries;       // sum of nodes[i].recs.count
    Root* roots;            // MAX_ROOTS (fixed: OVERLAPPEDs must not move)
    u32 watch_buf;          // bytes per watch buffer
    bool roots_dirty;       // a root needs opening / closing

    Vec<QueueItem> queue;   // front = next to run
    Running running[MAX_RUNNING];
    u32 running_count;
    u32 max_running;
    u64 last_change_ms;
    bool have_pending;

    u64 n_records_in, n_bad_msgs, n_changes, n_matched, n_done, n_failed, n_started;
    char errors[MAX_ERRORS][PATH_CAP + 96];
    u32 error_next, error_count;
};

SRWLOCK g_daemon_lock = SRWLOCK_INIT;
Daemon* g_daemon;

u64 hash_key(const char* s) { return hash64_str(s); }

void lower_copy(char* out, const char* s) {
    for (; *s; s++) *out++ = (*s >= 'A' && *s <= 'Z') ? (char)(*s + 32) : *s;
    *out = 0;
}

char* lower_dup(const char* s) {
    size_t n = strlen(s);
    char* p = (char*)malloc(n + 1);
    if (p) lower_copy(p, s);
    return p;
}

PRINTF_FMT(1, 2) void say(const char* fmt, ...) {
    char buf[PATH_CAP + 256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    Vec<char> clean = {};
    if (vec_append_sanitized(&clean, buf, (u32)n)) out_write(clean.data, clean.count);
    vec_free(&clean);
}

PRINTF_FMT(2, 3) void add_error(Daemon* d, const char* fmt, ...) {
    char* e = d->errors[d->error_next];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(e, sizeof(d->errors[0]), "%02u:%02u:%02u ", t.wHour, t.wMinute, t.wSecond);
    va_list ap;
    va_start(ap, fmt);
    if (n > 0) vsnprintf(e + n, sizeof(d->errors[0]) - (u32)n, fmt, ap);
    va_end(ap);
    for (char* p = e; *p; p++) {
        u8 c = (u8)*p;
        if (c < 0x20 || c == 0x7f) *p = '?';
    }
    d->error_next = (d->error_next + 1) % MAX_ERRORS;
    if (d->error_count < MAX_ERRORS) d->error_count++;
}

void wake(Daemon* d) { PostQueuedCompletionStatus(d->port, 0, KEY_WAKE, nullptr); }

// ---- dependency index ------------------------------------------------------------------------------------------

u32 node_find(Daemon* d, const char* lower) {
    u32 i;
    if (hm_get(&d->node_map, hash64_str(lower), &i) && i < d->nodes.count && strcmp(d->nodes.data[i].path, lower) == 0)
        return i;
    return NONE;
}

int cmp_u32(const void* a, const void* b) {
    u32 x = *(const u32*)a, y = *(const u32*)b;
    return (x > y) - (x < y);
}

int cmp_pending_desc(const void* a, const void* b) {
    const PendingEntry* x = (const PendingEntry*)a;
    const PendingEntry* y = (const PendingEntry*)b;
    if (x->changed_ms != y->changed_ms) return x->changed_ms > y->changed_ms ? -1 : 1;
    return (x->rec > y->rec) - (x->rec < y->rec);
}

u32 node_get(Daemon* d, const char* lower) {
    u64 h = hash64_str(lower);
    u32 i;
    if (hm_get(&d->node_map, h, &i) && i < d->nodes.count)
        return strcmp(d->nodes.data[i].path, lower) == 0 ? i : NONE;     // a hash collision: not indexed
    if (d->nodes.count >= MAX_NODES) return NONE;
    char* p = (char*)malloc(strlen(lower) + 1);
    DepNode* n = p ? vec_push(&d->nodes) : nullptr;
    if (!n) {
        free(p);
        return NONE;
    }
    strcpy(p, lower);
    n->path = p;
    if (!hm_put(&d->node_map, h, d->nodes.count - 1)) {
        free(p);
        d->nodes.count--;
        return NONE;
    }
    return d->nodes.count - 1;
}

void unindex(Daemon* d, u32 ri) {
    Record* r = &d->recs.data[ri];
    for (u32 k = 0; k < r->nodes.count; k++) {
        DepNode* n = &d->nodes.data[r->nodes.data[k]];
        for (u32 j = 0; j < n->recs.count; j++) {
            if (n->recs.data[j] != ri) continue;
            n->recs.data[j] = n->recs.data[--n->recs.count];
            d->node_entries--;
            break;
        }
    }
    r->nodes.count = 0;
}

// Lists the record under each of its dependencies inside a known root (changes are only seen there).
// Normalizes paths so forward slashes match ReadDirectoryChangesW backslash paths; O(depc log depc) dedup.
void index_record(Daemon* d, u32 ri) {
    Record* r = &d->recs.data[ri];
    char norm[PATH_CAP];
    u32 active[MAX_ROOTS];      // its own root first
    u32 n_active = 0;
    if (r->root != NONE) active[n_active++] = r->root;
    for (u32 k = 0; k < MAX_ROOTS; k++)
        if (k != r->root && d->roots[k].path && d->roots[k].refs) active[n_active++] = k;
    r->nodes.count = 0;
    for (u32 i = 0; i < r->msg.depc; i++) {
        const char* dep = r->msg.deps[i];
        if (str_copy(norm, sizeof(norm), dep) + 1 >= sizeof(norm)) continue;
        path_normalize(norm);
        bool under = false;
        for (u32 k = 0; k < n_active && !under; k++) under = path_under(norm, d->roots[active[k]].path, nullptr);
        if (!under) continue;
        lower_copy(norm, norm);
        u32 ni = node_get(d, norm);
        if (ni == NONE) continue;
        vec_push(&r->nodes, ni);
    }
    if (r->nodes.count > 1) {
        qsort(r->nodes.data, r->nodes.count, sizeof(u32), cmp_u32);
        vec_unique(&r->nodes);
    }
    u32 kept = 0;
    for (u32 k = 0; k < r->nodes.count; k++) {
        u32 ni = r->nodes.data[k];
        if (vec_push(&d->nodes.data[ni].recs, ri)) {
            r->nodes.data[kept++] = ni;
            d->node_entries++;
        }
    }
    r->nodes.count = kept;
}

void rebuild_index(Daemon* d) {
    for (u32 i = 0; i < d->nodes.count; i++) {
        free(d->nodes.data[i].path);
        vec_free(&d->nodes.data[i].recs);
    }
    d->nodes.count = 0;
    hm_clear(&d->node_map);
    d->node_entries = 0;
    for (u32 i = 0; i < d->recs.count; i++) {
        d->recs.data[i].nodes.count = 0;
        if (d->recs.data[i].live) index_record(d, i);
    }
}

void record_free(Daemon* d, u32 ri);

bool evict_oldest(Daemon* d, u32 skip_ri) {
    u32 oldest = NONE;
    for (u32 i = 0; i < d->recs.count; i++) {
        if (i == skip_ri || !d->recs.data[i].live) continue;
        if (oldest == NONE || d->recs.data[i].recorded_ms < d->recs.data[oldest].recorded_ms) oldest = i;
    }
    if (oldest == NONE) return false;
    record_free(d, oldest);
    return true;
}

// Nodes are never freed one by one; when most of them are dead (files of removed worktrees) or the node cap is hit,
// compact (and evict oldest records if still at the cap).
void maybe_rebuild_index(Daemon* d, u32 skip_ri) {
    if (d->nodes.count >= MAX_NODES) {
        rebuild_index(d);
        if (d->nodes.count >= MAX_NODES && d->live > 1) {
            u32 target = d->live > 4 ? d->live / 4 : 1;
            for (u32 i = 0; i < target && d->live > 1; i++)
                if (!evict_oldest(d, skip_ri)) break;
            rebuild_index(d);
        }
        return;
    }
    if (d->nodes.count < 50000 || d->nodes.count < 2 * d->node_entries) return;
    rebuild_index(d);
}

// ---- records ---------------------------------------------------------------------------------------------------

u32 root_get(Daemon* d, const char* path) {
    if (!path[0]) return NONE;
    char norm[PATH_CAP];
    if (str_copy(norm, sizeof(norm), path) + 1 >= sizeof(norm)) return NONE;
    path_normalize(norm);
    char lower[PATH_CAP];
    lower_copy(lower, norm);
    u32 free_slot = NONE;
    for (u32 i = 0; i < MAX_ROOTS; i++) {
        Root* r = &d->roots[i];
        if (r->path && strcmp(r->lower, lower) == 0) return i;
        // Reusable: no record, no watch, no outstanding I/O or concurrent open_watch_dir.
        if (free_slot == NONE &&
            (!r->path || (!r->refs && r->dir == INVALID_HANDLE_VALUE && !r->io_pending && !r->opening)))
            free_slot = i;
    }
    if (free_slot == NONE) return NONE;
    Root* r = &d->roots[free_slot];
    char* p = (char*)malloc(strlen(norm) + 1);
    char* l = lower_dup(norm);
    if (!p || !l) {
        free(p);
        free(l);
        return NONE;
    }
    free(r->path);
    free(r->lower);
    free(r->buf);
    *r = {};
    r->dir = INVALID_HANDLE_VALUE;
    strcpy(p, norm);
    r->path = p;
    r->lower = l;
    d->roots_dirty = true;
    return free_slot;
}

void record_free(Daemon* d, u32 ri) {
    Record* r = &d->recs.data[ri];
    if (!r->live) return;
    unindex(d, ri);
    if (r->root != NONE && d->roots[r->root].refs && --d->roots[r->root].refs == 0) d->roots_dirty = true;
    u32 v;
    if (hm_get(&d->rec_map, r->key_hash, &v) && v == ri) hm_remove(&d->rec_map, r->key_hash);
    d->rec_bytes = d->rec_bytes >= r->msg.buf_bytes ? d->rec_bytes - r->msg.buf_bytes : 0;
    free(r->key);
    record_msg_free(&r->msg);
    r->key = nullptr;
    r->live = false;
    r->pending = false;
    r->queued = 0;
    r->gen++;
    d->live--;
    vec_push(&d->free_recs, ri);
}

// Takes ownership of *m (emptied) when it returns true.
bool record_add(Daemon* d, RecordMsg* m) {
    if (!m->argc || !serve_compiler_ok(m->argv[0])) return false;
    char cwd_norm[PATH_CAP];
    if (str_copy(cwd_norm, sizeof(cwd_norm), m->cwd) + 1 >= sizeof(cwd_norm)) return false;
    path_normalize(cwd_norm);
    size_t kl = strlen(cwd_norm) + 1 + strlen(m->obj);
    char* key = (char*)malloc(kl + 1);
    if (!key) return false;
    lower_copy(key, cwd_norm);
    size_t cl = strlen(key);
    key[cl] = '\n';
    lower_copy(key + cl + 1, m->obj);
    u64 h = hash_key(key);

    u32 ri = NONE;
    if (hm_get(&d->rec_map, h, &ri) && ri < d->recs.count && d->recs.data[ri].live) {
        if (strcmp(d->recs.data[ri].key, key) != 0) {  // 64-bit hash collision: keep the old one
            free(key);
            return false;
        }
        // Same compile again: replace its contents, keep its pending / queued / running state.
        Record* r = &d->recs.data[ri];
        u32 old_bytes = r->msg.buf_bytes;
        d->rec_bytes = d->rec_bytes >= old_bytes ? d->rec_bytes - old_bytes : 0;
        unindex(d, ri);
        if (r->root != NONE && d->roots[r->root].refs && --d->roots[r->root].refs == 0) d->roots_dirty = true;
        free(r->key);
        record_msg_free(&r->msg);
        while (d->rec_bytes + m->buf_bytes > MAX_REC_BYTES)
            if (!evict_oldest(d, ri)) break;
    } else {
        while (d->live >= MAX_RECORDS || d->rec_bytes + m->buf_bytes > MAX_REC_BYTES)
            if (!evict_oldest(d, NONE)) break;
        if (d->free_recs.count) {
            ri = d->free_recs.data[--d->free_recs.count];
        } else {
            if (!vec_push(&d->recs)) {
                free(key);
                return false;
            }
            ri = d->recs.count - 1;
        }
        Record* r = &d->recs.data[ri];
        u32 gen = r->gen;
        Vec<u32> nodes = r->nodes;
        *r = {};
        r->gen = gen + 1;
        r->nodes = nodes;
        r->nodes.count = 0;
        if (!hm_put(&d->rec_map, h, ri)) {
            free(key);
            vec_push(&d->free_recs, ri);
            return false;
        }
        r->live = true;
        d->live++;
    }
    Record* r = &d->recs.data[ri];
    r->key = key;
    r->key_hash = h;
    r->msg = *m;
    *m = {};
    d->rec_bytes += r->msg.buf_bytes;
    r->recorded_ms = now_ms();
    r->root = root_get(d, r->msg.root);
    if (r->root != NONE) d->roots[r->root].refs++;
    index_record(d, ri);
    maybe_rebuild_index(d, ri);
    d->n_records_in++;
    return true;
}

// ---- changes -------------------------------------------------------------------------------------------------------

bool ignored_change(const char* rel) {
    // Directories: build* (build outputs) and .git.
    const char* seg = rel;
    for (const char* p = rel; *p; p++) {
        if (!is_sep(*p)) continue;
        u32 n = (u32)(p - seg);
        if ((n >= 5 && _strnicmp(seg, "build", 5) == 0) || (n == 4 && _strnicmp(seg, ".git", 4) == 0)) return true;
        seg = p + 1;
    }
    const char* dot = strrchr(seg, '.');
    if (dot)
        for (const char* e : IGNORED_EXT)
            if (_stricmp(dot, e) == 0) return true;
    return false;
}

void mark_pending(Daemon* d, u32 ri, u64 now) {
    Record* r = &d->recs.data[ri];
    if (!r->live) return;
    r->pending = true;
    r->changed_ms = now;
    d->have_pending = true;
    d->last_change_ms = now;
}

void on_change(Daemon* d, u32 root, const char* rel) {
    d->n_changes++;
    if (ignored_change(rel)) return;
    char lower[PATH_CAP];
    const char* rl = d->roots[root].lower;
    size_t rn = strlen(rl);
    int n = snprintf(lower, sizeof(lower), "%s%s%s", rl, rn && is_sep(rl[rn - 1]) ? "" : "\\", rel);
    if (n < 0 || (u32)n >= sizeof(lower)) return;
    path_normalize(lower);
    lower_copy(lower, lower);
    u32 ni = node_find(d, lower);
    if (ni == NONE || !d->nodes.data[ni].recs.count) return;
    d->n_matched++;
    u64 now = now_ms();
    const DepNode* node = &d->nodes.data[ni];
    for (u32 i = 0; i < node->recs.count; i++) mark_pending(d, node->recs.data[i], now);
}

// Overflow: the root changed in ways we didn't see. Its most recently recorded records are prewarmed (a prewarm
// whose key still hits costs one process start).
void on_overflow(Daemon* d, u32 root) {
    d->roots[root].overflows++;
    Vec<u32> cand = {};
    for (u32 i = 0; i < d->recs.count; i++)
        if (d->recs.data[i].live && d->recs.data[i].root == root) vec_push(&cand, i);
    // Newest OVERFLOW_BURST by recorded_ms (partial selection).
    u32 keep = cand.count < OVERFLOW_BURST ? cand.count : OVERFLOW_BURST;
    for (u32 i = 0; i < keep; i++) {
        u32 best = i;
        for (u32 j = i + 1; j < cand.count; j++)
            if (d->recs.data[cand.data[j]].recorded_ms > d->recs.data[cand.data[best]].recorded_ms) best = j;
        u32 t = cand.data[i];
        cand.data[i] = cand.data[best];
        cand.data[best] = t;
    }
    u64 now = now_ms();
    for (u32 i = 0; i < keep; i++) mark_pending(d, cand.data[i], now);
    vec_free(&cand);
}

// ---- watches -------------------------------------------------------------------------------------------------------

void watch_close(Daemon* d, u32 i, const char* why) {
    Root* r = &d->roots[i];
    if (r->dir != INVALID_HANDLE_VALUE) {
        if (r->io_pending) CancelIoEx(r->dir, &r->ov);
        CloseHandle(r->dir);    // the cancelled read still completes on the port; buf / ov stay until then
        r->dir = INVALID_HANDLE_VALUE;
    }
    str_copy(r->err, sizeof(r->err), why ? why : "");
    if (!r->io_pending) {
        free(r->buf);
        r->buf = nullptr;
    }
}

bool watch_issue(Daemon* d, u32 i) {
    Root* r = &d->roots[i];
    r->ov = {};
    DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
    if (!ReadDirectoryChangesW(r->dir, r->buf, d->watch_buf, TRUE, filter, nullptr, &r->ov, nullptr)) {
        char e[64];
        snprintf(e, sizeof(e), "ReadDirectoryChangesW failed (%lu)", GetLastError());
        watch_close(d, i, e);
        r->retry_ms = now_ms() + ROOT_RETRY_MS;
        return false;
    }
    r->io_pending = true;
    return true;
}

// Opens and validates a local directory handle for watching. Called WITHOUT d->lock held.
// Rejects non-disk handles, non-directories, junctions resolving to UNC/network drives, and bare drive roots.
HANDLE open_watch_dir(const char* path, char* err, u32 err_cap) {
    wchar_t w[PATH_CAP + 8];
    if (!wide_from_utf8(w, ARRAY_COUNT(w), path)) {
        str_copy(err, err_cap, "path too long");
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = CreateFileW(w, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        snprintf(err, err_cap, "can't open (%lu)", GetLastError());
        return INVALID_HANDLE_VALUE;
    }
    if (GetFileType(h) != FILE_TYPE_DISK) {
        str_copy(err, err_cap, "not a disk directory");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    FILE_BASIC_INFO bi = {};
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi)) ||
        !(bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        str_copy(err, err_cap, "not a directory");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    wchar_t final_w[PATH_CAP + 16];
    DWORD fn = GetFinalPathNameByHandleW(h, final_w, ARRAY_COUNT(final_w), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (fn == 0 || fn >= ARRAY_COUNT(final_w)) {
        str_copy(err, err_cap, "can't verify path");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if (_wcsnicmp(final_w, L"\\\\?\\UNC\\", 8) == 0 || _wcsnicmp(final_w, L"\\??\\UNC\\", 8) == 0) {
        str_copy(err, err_cap, "network path");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    const wchar_t* dos = final_w;
    if (final_w[0] == L'\\' && final_w[1] == L'\\' && final_w[2] == L'?' && final_w[3] == L'\\') {
        dos = final_w + 4;
    } else if (final_w[0] == L'\\' && final_w[1] == L'\\') {
        str_copy(err, err_cap, "network path");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    bool has_drive = ((dos[0] >= L'A' && dos[0] <= L'Z') || (dos[0] >= L'a' && dos[0] <= L'z')) && dos[1] == L':';
    if (!has_drive) {
        str_copy(err, err_cap, "not a local drive");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    wchar_t drv[4] = {dos[0], L':', L'\\', 0};
    if (GetDriveTypeW(drv) == DRIVE_REMOTE) {
        str_copy(err, err_cap, "network drive");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if (wcslen(dos) <= 3) {
        str_copy(err, err_cap, "bare drive root");
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

void watch_install(Daemon* d, u32 i, HANDLE h) {
    Root* r = &d->roots[i];
    if (!CreateIoCompletionPort(h, d->port, KEY_WATCH + i, 0)) {
        snprintf(r->err, sizeof(r->err), "completion port (%lu)", GetLastError());
        CloseHandle(h);
        return;
    }
    if (!r->buf) r->buf = (u8*)malloc(d->watch_buf);
    if (!r->buf) {
        str_copy(r->err, sizeof(r->err), "out of memory");
        CloseHandle(h);
        return;
    }
    r->dir = h;
    r->err[0] = 0;
    watch_issue(d, i);
}

// A completed ReadDirectoryChangesW of root i.
void watch_done(Daemon* d, u32 i, bool ok, DWORD bytes, DWORD error) {
    Root* r = &d->roots[i];
    r->io_pending = false;
    if (r->dir == INVALID_HANDLE_VALUE) {   // closed meanwhile (cancelled)
        free(r->buf);
        r->buf = nullptr;
        return;
    }
    if (!ok && error != ERROR_NOTIFY_ENUM_DIR) {
        char e[64];
        snprintf(e, sizeof(e), "watch failed (%lu)", error);
        watch_close(d, i, e);
        r->retry_ms = now_ms() + ROOT_RETRY_MS;
        return;
    }
    if (!ok || bytes == 0) {
        on_overflow(d, i);
    } else {
        u32 off = 0;
        char name[PATH_CAP];
        const u32 name_off = (u32)offsetof(FILE_NOTIFY_INFORMATION, FileName);
        for (;;) {
            if (off > bytes || bytes - off < name_off + sizeof(wchar_t)) break;
            const FILE_NOTIFY_INFORMATION* fi = (const FILE_NOTIFY_INFORMATION*)(r->buf + off);
            u32 nb = fi->FileNameLength;
            if (nb % 2 || nb > bytes - off - name_off) break;
            if (fi->Action != FILE_ACTION_REMOVED && fi->Action != FILE_ACTION_RENAMED_OLD_NAME && nb) {
                wchar_t wn[PATH_CAP];
                u32 wl = nb / 2;
                if (wl < ARRAY_COUNT(wn)) {
                    memcpy(wn, fi->FileName, nb);
                    wn[wl] = 0;
                    if (utf8_from_wide(name, sizeof(name), wn)) on_change(d, i, name);
                }
            }
            if (!fi->NextEntryOffset || fi->NextEntryOffset > bytes - off) break;
            off += fi->NextEntryOffset;
        }
    }
    watch_issue(d, i);
}

void watches_update(Daemon* d) {
    u64 now = now_ms();
    d->roots_dirty = false;
    for (u32 i = 0; i < MAX_ROOTS && !d->stop; i++) {
        Root* r = &d->roots[i];
        if (!r->path) continue;
        if (!r->refs) {
            if (r->dir != INVALID_HANDLE_VALUE) watch_close(d, i, nullptr);
        } else if (r->dir == INVALID_HANDLE_VALUE && !r->io_pending && !r->opening &&
                   (!r->err[0] || now >= r->retry_ms)) {
            char path[PATH_CAP];
            str_copy(path, sizeof(path), r->path);
            r->opening = true;
            r->retry_ms = now + ROOT_RETRY_MS;
            ReleaseSRWLockExclusive(&d->lock);
            char err[160] = "";
            HANDLE h = open_watch_dir(path, err, sizeof(err));
            AcquireSRWLockExclusive(&d->lock);
            r->opening = false;
            if (d->stop || !r->path || !r->refs || r->dir != INVALID_HANDLE_VALUE || r->io_pending) {
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                continue;
            }
            if (h == INVALID_HANDLE_VALUE) {
                str_copy(r->err, sizeof(r->err), err);
            } else {
                watch_install(d, i, h);
            }
        }
    }
}

// ---- prewarms ------------------------------------------------------------------------------------------------------

// After the debounce: pending records go to the front of the queue, newest change first, without duplicates.
// O(N log N) sort + O(1) dedup via Record::queued.
void flush_pending(Daemon* d) {
    Vec<PendingEntry> pend = {};
    for (u32 i = 0; i < d->recs.count; i++) {
        Record* r = &d->recs.data[i];
        if (!r->live || !r->pending) continue;
        r->pending = false;
        if (vec_push(&pend, PendingEntry{i, r->gen, r->changed_ms})) r->queued = 2;
    }
    if (pend.count > 1) qsort(pend.data, pend.count, sizeof(PendingEntry), cmp_pending_desc);
    Vec<QueueItem> fresh = {};
    vec_reserve(&fresh, pend.count + d->queue.count);
    for (u32 i = 0; i < pend.count; i++) vec_push(&fresh, QueueItem{pend.data[i].rec, pend.data[i].gen});
    vec_free(&pend);
    for (u32 i = 0; i < d->queue.count; i++) {
        QueueItem q = d->queue.data[i];
        if (q.rec >= d->recs.count) continue;
        Record* r = &d->recs.data[q.rec];
        if (!r->live || r->gen != q.gen || r->queued == 2) continue;
        r->queued = 2;
        vec_push(&fresh, q);
    }
    for (u32 i = 0; i < fresh.count; i++) d->recs.data[fresh.data[i].rec].queued = 1;
    vec_free(&d->queue);
    d->queue = fresh;
    d->have_pending = false;
}

// Environment block for a prewarm: ours, with the record's SERVE_ENV entries (deduplicated, last wins, PATH
// sanitized) and SIMPBUILD_DIR = our cache dir. Returns null on any allocation / conversion failure.
wchar_t* env_block(Daemon* d, const RecordMsg* m) {
    auto name_len = [](const char* e) {
        const char* eq = strchr(e, '=');
        return eq ? (size_t)(eq - e) : strlen(e);
    };
    const char* over[SERVE_ENV_MAX + 1];
    u32 n_over = 0;
    for (u32 i = 0; i < m->envc; i++) {
        // Only the names we send: a record can't set anything else. Deduplicate (last wins).
        const char* e = m->env[i];
        for (u32 k = 0; k < SERVE_ENV_COUNT; k++) {
            size_t nl = strlen(SERVE_ENV[k]);
            if (_strnicmp(e, SERVE_ENV[k], nl) == 0 && (e[nl] == '=' || e[nl] == 0)) {
                u32 slot = n_over;
                for (u32 j = 0; j < n_over; j++) {
                    if (name_len(over[j]) == nl && _strnicmp(over[j], SERVE_ENV[k], nl) == 0) {
                        slot = j;
                        break;
                    }
                }
                if (slot == n_over) {
                    if (n_over >= SERVE_ENV_MAX) break;
                    n_over++;
                }
                over[slot] = e;
                break;
            }
        }
    }
    Vec<char> clean_path = {};
    for (u32 j = 0; j < n_over; j++) {
        if (_strnicmp(over[j], "PATH=", 5) == 0) {
            Vec<char> vals = {};
            bool pok = serve_sanitize_path_env(over[j] + 5, &vals) && vec_append_str(&clean_path, "PATH=") &&
                       vec_append(&clean_path, vals.data ? vals.data : "", vals.count);
            vec_free(&vals);
            if (!pok) {
                vec_free(&clean_path);
                return nullptr;
            }
            over[j] = clean_path.data;
            break;
        }
    }
    char dir_entry[PATH_CAP + 32];
    int dn = snprintf(dir_entry, sizeof(dir_entry), "SIMPBUILD_DIR=%s", d->cache_dir);
    if (dn < 0 || (u32)dn >= sizeof(dir_entry)) {
        vec_free(&clean_path);
        return nullptr;
    }
    over[n_over++] = dir_entry;

    Vec<wchar_t> out = {};
    wchar_t* cur = GetEnvironmentStringsW();
    if (!cur) {
        vec_free(&clean_path);
        return nullptr;
    }
    bool ok = true;
    for (const wchar_t* p = cur; *p && ok; p += wcslen(p) + 1) {
        bool replaced = false;
        if (*p != L'=') {
            const wchar_t* eq = wcschr(p, L'=');
            size_t wl = eq ? (size_t)(eq - p) : wcslen(p);
            char name[256];
            if (wl < 128) {
                wchar_t wn[128];
                memcpy(wn, p, wl * sizeof(wchar_t));
                wn[wl] = 0;
                if (utf8_from_wide(name, sizeof(name), wn)) {
                    size_t nlen = strlen(name);
                    for (u32 k = 0; k < n_over && !replaced; k++)
                        replaced = name_len(over[k]) == nlen && _strnicmp(over[k], name, nlen) == 0;
                }
            }
        }
        if (!replaced) ok = vec_append(&out, p, (u32)wcslen(p) + 1);
    }
    FreeEnvironmentStringsW(cur);
    for (u32 k = 0; k < n_over && ok; k++) {
        if (!strchr(over[k], '=')) continue;    // unset in the build: stays unset
        wchar_t* w = wide_dup(over[k]);
        if (!w) {
            ok = false;
            break;
        }
        ok = vec_append(&out, w, (u32)wcslen(w) + 1);
        free(w);
    }
    wchar_t z = 0;
    if (ok) ok = vec_append(&out, &z, 1);
    if (ok && out.count == 1) ok = vec_append(&out, &z, 1);
    vec_free(&clean_path);
    if (!ok) {
        vec_free(&out);
        return nullptr;
    }
    return out.data;
}

bool prewarm_start(Daemon* d, u32 ri) {
    Record* r = &d->recs.data[ri];
    const RecordMsg* m = &r->msg;
    if (!m->argc || !serve_compiler_ok(m->argv[0])) {
        d->n_failed++;
        add_error(d, "%s (in %s): disallowed compiler", m->obj, m->cwd);
        return false;
    }
    Vec<char> cmd = {};
    cmdline_arg(&cmd, d->self);
    cmdline_arg(&cmd, "cc");
    cmdline_arg(&cmd, "--prewarm");
    if (m->root[0]) {
        char opt[PATH_CAP + 16];
        snprintf(opt, sizeof(opt), "--root=%s", m->root);
        cmdline_arg(&cmd, opt);
    }
    cmdline_arg(&cmd, "--");
    for (u32 i = 0; i < m->argc; i++) cmdline_arg(&cmd, m->argv[i]);
    wchar_t* wcmd = cmd.data ? wide_dup(cmd.data) : nullptr;
    wchar_t* app = wide_dup(d->self);
    wchar_t* cwd = wide_dup(m->cwd);
    wchar_t* env = env_block(d, m);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    bool job_ok = false;
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        job_ok = SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li)) != 0;
    }
    bool ok = false;
    DWORD err = 0;
    PROCESS_INFORMATION pi = {};
    if (job_ok && wcmd && app && cwd && env && wcslen(wcmd) < 32767) {
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_UNICODE_ENVIRONMENT;
        ok = CreateProcessW(app, wcmd, nullptr, nullptr, FALSE, flags, env, cwd, &si, &pi) != 0;
        if (!ok) err = GetLastError();
    } else if (!job_ok) {
        err = GetLastError();
    }
    if (ok) {
        if (d->job) AssignProcessToJobObject(d->job, pi.hProcess);
        if (!AssignProcessToJobObject(job, pi.hProcess)) {
            err = GetLastError();
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            ok = false;
        }
    }
    if (ok) {
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        Running* run = &d->running[d->running_count++];
        *run = {};
        run->process = pi.hProcess;
        run->job = job;
        job = nullptr;
        run->rec = ri;
        run->gen = r->gen;
        run->start_ms = now_ms();
        snprintf(run->what, sizeof(run->what), "%s (in %s)", m->obj, m->cwd);
        r->running = true;
        d->n_started++;
        say("simpbuild serve: prewarm %s\n", run->what);
    } else {
        d->n_failed++;
        add_error(d, "%s (in %s): can't start (%lu)", m->obj, m->cwd, err);
    }
    if (job) CloseHandle(job);
    free(wcmd);
    free(app);
    free(cwd);
    free(env);
    vec_free(&cmd);
    return ok;
}

void prewarms_reap(Daemon* d, bool all_now) {
    u64 now = now_ms();
    for (u32 i = 0; i < d->running_count;) {
        Running* run = &d->running[i];
        DWORD w = WaitForSingleObject(run->process, 0);
        bool timed_out = w == WAIT_TIMEOUT && (all_now || now - run->start_ms > PREWARM_TIMEOUT_MS);
        if (w == WAIT_TIMEOUT && !timed_out) {
            i++;
            continue;
        }
        DWORD code = 1;
        if (timed_out) {
            if (run->job) TerminateJobObject(run->job, 1);
            else TerminateProcess(run->process, 1);
        } else {
            GetExitCodeProcess(run->process, &code);
        }
        if (run->job) CloseHandle(run->job);
        CloseHandle(run->process);
        u64 ms = now - run->start_ms;
        if (timed_out) {
            d->n_failed++;
            add_error(d, "%s: stopped after %llu s", run->what, (unsigned long long)(ms / 1000));
        } else if (code != 0) {
            d->n_failed++;
            add_error(d, "%s: exit %lu", run->what, code);
        } else {
            d->n_done++;
        }
        say("simpbuild serve: %s %s (%llu ms)\n", code == 0 && !timed_out ? "done" : "FAILED", run->what,
            (unsigned long long)ms);
        if (run->rec < d->recs.count && d->recs.data[run->rec].gen == run->gen) d->recs.data[run->rec].running = false;
        d->running[i] = d->running[--d->running_count];
    }
}

void prewarms_start(Daemon* d) {
    for (u32 qi = 0; qi < d->queue.count && d->running_count < d->max_running;) {
        QueueItem q = d->queue.data[qi];
        Record* r = q.rec < d->recs.count ? &d->recs.data[q.rec] : nullptr;
        if (!r || !r->live || r->gen != q.gen) {        // gone: drop
            memmove(d->queue.data + qi, d->queue.data + qi + 1, (d->queue.count - qi - 1) * sizeof(QueueItem));
            d->queue.count--;
            continue;
        }
        if (r->running) {   // runs now: again after that one
            qi++;
            continue;
        }
        memmove(d->queue.data + qi, d->queue.data + qi + 1, (d->queue.count - qi - 1) * sizeof(QueueItem));
        d->queue.count--;
        r->queued = 0;
        prewarm_start(d, q.rec);
    }
}

// ---- status ----------------------------------------------------------------------------------------------------

PRINTF_FMT(2, 3) void appendf(Vec<char>* out, const char* fmt, ...) {
    char line[PATH_CAP + 256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n > 0) vec_append_sanitized(out, line, n < (int)sizeof(line) ? (u32)n : (u32)sizeof(line) - 1);
}

void status_text(Daemon* d, Vec<char>* out) {
    u32 queued = 0;
    for (u32 i = 0; i < d->queue.count; i++) {
        QueueItem q = d->queue.data[i];
        if (q.rec < d->recs.count && d->recs.data[q.rec].live && d->recs.data[q.rec].gen == q.gen) queued++;
    }
    u32 pending = 0, watched = 0, roots = 0;
    for (u32 i = 0; i < d->recs.count; i++) pending += d->recs.data[i].live && d->recs.data[i].pending;
    for (u32 i = 0; i < MAX_ROOTS; i++) {
        if (!d->roots[i].path || !d->roots[i].refs) continue;
        roots++;
        watched += d->roots[i].dir != INVALID_HANDLE_VALUE;
    }
    appendf(out, "simpbuild serve, pid %lu, up %llu s\n", GetCurrentProcessId(),
        (unsigned long long)((now_ms() - d->started_ms) / 1000));
    appendf(out, "cache dir        %s\n", d->cache_dir);
    appendf(out, "records          %u (max %u; %llu received)\n", d->live, MAX_RECORDS,
            (unsigned long long)d->n_records_in);
    appendf(out, "watched roots    %u of %u\n", watched, roots);
    for (u32 i = 0; i < MAX_ROOTS; i++) {
        const Root* r = &d->roots[i];
        if (!r->path || !r->refs) continue;
        const bool off = r->dir == INVALID_HANDLE_VALUE;
        appendf(out, "  %s  (%u records%s%s", r->path, r->refs, off ? ", not watched: " : "", off ? r->err : "");
        if (r->overflows) appendf(out, ", overflows %llu", (unsigned long long)r->overflows);
        appendf(out, ")\n");
    }
    appendf(out, "prewarms         done %llu, failed %llu, running %u, queued %u, waiting %u (max %u at a time)\n",
        (unsigned long long)d->n_done, (unsigned long long)d->n_failed, d->running_count, queued, pending,
        d->max_running);
    appendf(out, "changes          %llu seen, %llu matched a dependency\n", (unsigned long long)d->n_changes,
        (unsigned long long)d->n_matched);
    if (d->n_bad_msgs) appendf(out, "bad messages     %llu\n", (unsigned long long)d->n_bad_msgs);
    for (u32 i = 0; i < d->running_count; i++) appendf(out, "running          %s\n", d->running[i].what);
    if (d->error_count) {
        appendf(out, "last errors\n");
        for (u32 k = 0; k < d->error_count; k++) {
            u32 i = (d->error_next + MAX_ERRORS - 1 - k) % MAX_ERRORS;
            appendf(out, "  %s\n", d->errors[i]);
        }
    }
}

// ---- pipe ------------------------------------------------------------------------------------------------------

bool line_is(const char* line, u32 len, const char* s) { return len == strlen(s) && memcmp(line, s, len) == 0; }

void on_line(void* user, void*, const char* line, u32 len, Vec<char>* reply) {
    Daemon* d = (Daemon*)user;
    if (len >= 4 && memcmp(line, "rec\t", 4) == 0) {
        RecordMsg m;
        bool ok = serve_decode_record(line, len, &m);
        AcquireSRWLockExclusive(&d->lock);
        bool new_root = false;
        if (ok) {
            ok = record_add(d, &m);
            new_root = d->roots_dirty;
        } else {
            d->n_bad_msgs++;
        }
        ReleaseSRWLockExclusive(&d->lock);
        record_msg_free(&m);
        if (new_root) wake(d);
        if (ok) vec_append(reply, "ok\n", 3);
    } else if (line_is(line, len, "ping")) {
        vec_append(reply, "ok\n", 3);
    } else if (line_is(line, len, "status")) {
        Vec<char> text = {};
        AcquireSRWLockExclusive(&d->lock);
        status_text(d, &text);
        ReleaseSRWLockExclusive(&d->lock);
        char head[24];
        int n = snprintf(head, sizeof(head), "%u\n", text.count);
        vec_append(reply, head, (u32)n);
        vec_append(reply, text.data ? text.data : "", text.count);
        vec_free(&text);
    } else if (line_is(line, len, "stop")) {
        vec_append(reply, "ok\n", 3);
        InterlockedExchange(&d->stop, 1);
        wake(d);
    } else {
        AcquireSRWLockExclusive(&d->lock);
        d->n_bad_msgs++;
        ReleaseSRWLockExclusive(&d->lock);
    }
}

BOOL WINAPI on_ctrl(DWORD) {
    AcquireSRWLockShared(&g_daemon_lock);
    Daemon* d = g_daemon;
    if (d) {
        InterlockedExchange(&d->stop, 1);
        wake(d);
    }
    ReleaseSRWLockShared(&g_daemon_lock);
    return d != nullptr;
}

// ---- engine --------------------------------------------------------------------------------------------------------

u32 engine_timeout(Daemon* d) {
    u64 t = 1000;
    if (d->have_pending) {
        u64 due = d->last_change_ms + (SETTLE_MS > DEBOUNCE_MS ? SETTLE_MS : DEBOUNCE_MS);
        u64 now = now_ms();
        t = due > now ? (due - now < t ? due - now : t) : 0;
    }
    if (d->running_count && t > 250) t = 250;   // the job's exit messages wake us too; this is the fallback
    return (u32)t;
}

void engine_tick(Daemon* d) {
    prewarms_reap(d, false);
    watches_update(d);
    u64 now = now_ms();
    if (d->have_pending && now >= d->last_change_ms + (SETTLE_MS > DEBOUNCE_MS ? SETTLE_MS : DEBOUNCE_MS))
        flush_pending(d);
    prewarms_start(d);
}

void daemon_free(Daemon* d) {
    for (u32 i = 0; i < d->recs.count; i++) {
        Record* r = &d->recs.data[i];
        free(r->key);
        record_msg_free(&r->msg);
        vec_free(&r->nodes);
    }
    vec_free(&d->recs);
    vec_free(&d->free_recs);
    for (u32 i = 0; i < d->nodes.count; i++) {
        free(d->nodes.data[i].path);
        vec_free(&d->nodes.data[i].recs);
    }
    vec_free(&d->nodes);
    hm_free(&d->rec_map);
    hm_free(&d->node_map);
    vec_free(&d->queue);
    if (d->roots) {
        for (u32 i = 0; i < MAX_ROOTS; i++) {
            free(d->roots[i].path);
            free(d->roots[i].lower);
            free(d->roots[i].buf);
        }
        free(d->roots);
    }
    free(d);
}

}   // namespace

int serve_run(const char* cache_dir, const char* self_exe) {
    wchar_t mname[128];
    serve_mutex_name(cache_dir, mname, ARRAY_COUNT(mname));
    void* sd = nullptr;
    if (!mname[0] || !os_owner_sd(&sd)) {
        err_printf("simpbuild serve: security descriptor failed\n");
        return 1;
    }
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
    HANDLE mutex = CreateMutexW(&sa, FALSE, mname);
    DWORD mutex_err = GetLastError();
    os_free_sd(sd);
    if (!mutex || mutex_err == ERROR_ALREADY_EXISTS) {
        err_printf("simpbuild serve: already running for %s\n", cache_dir);
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    Daemon* d = (Daemon*)calloc(1, sizeof(Daemon));
    Root* roots = (Root*)calloc(MAX_ROOTS, sizeof(Root));
    if (!d || !roots) {
        free(d);
        free(roots);
        CloseHandle(mutex);
        err_printf("simpbuild serve: out of memory\n");
        return 1;
    }
    d->roots = roots;
    for (u32 i = 0; i < MAX_ROOTS; i++) d->roots[i].dir = INVALID_HANDLE_VALUE;
    InitializeSRWLock(&d->lock);
    str_copy(d->cache_dir, sizeof(d->cache_dir), cache_dir);
    str_copy(d->self, sizeof(d->self), self_exe);
    d->started_ms = now_ms();
    d->watch_buf = WATCH_BUF;
    {
        wchar_t v[32];
        DWORD n = GetEnvironmentVariableW(L"SIMPBUILD_SERVE_WATCH_BUF", v, ARRAY_COUNT(v));
        if (n > 0 && n < ARRAY_COUNT(v)) {
            unsigned long b = wcstoul(v, nullptr, 10);
            if (b >= 64 && b <= WATCH_BUF) d->watch_buf = (u32)b & ~3u;
        }
    }
    u32 slots = slots_count();
    d->max_running = slots / 2 ? slots / 2 : 1;
    if (d->max_running > MAX_RUNNING) d->max_running = MAX_RUNNING;

    d->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    // Prewarms run in a job: below-normal priority for their whole tree, killed if we die.
    d->job = CreateJobObjectW(nullptr, nullptr);
    if (d->job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PRIORITY_CLASS;
        li.BasicLimitInformation.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
        SetInformationJobObject(d->job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        JOBOBJECT_ASSOCIATE_COMPLETION_PORT cp = {};
        cp.CompletionKey = (void*)KEY_JOB;
        cp.CompletionPort = d->port;
        if (d->port) SetInformationJobObject(d->job, JobObjectAssociateCompletionPortInformation, &cp, sizeof(cp));
    }

    char pname[256];
    serve_pipe_name(cache_dir, pname, sizeof(pname));
    PipeServerConfig pc = {};
    pc.name = pname;
    pc.max_clients = PIPE_MAX_CLIENTS_LIMIT;
    pc.max_line = SERVE_MAX_LINE;
    pc.user = d;
    pc.on_line = on_line;
    char err[256] = "";
    PipeServer* ps = d->port ? pipe_server_start(&pc, nullptr, 0, err, sizeof(err)) : nullptr;
    if (!ps) {
        err_printf("simpbuild serve: %s\n", err[0] ? err : "no completion port");
        if (d->job) CloseHandle(d->job);
        if (d->port) CloseHandle(d->port);
        daemon_free(d);
        CloseHandle(mutex);
        return 1;
    }
    // Hold nothing open in anyone's tree: our cwd is the cache dir.
    wchar_t wdir[PATH_CAP];
    if (wide_from_utf8(wdir, ARRAY_COUNT(wdir), cache_dir)) SetCurrentDirectoryW(wdir);
    AcquireSRWLockExclusive(&g_daemon_lock);
    g_daemon = d;
    ReleaseSRWLockExclusive(&g_daemon_lock);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    say("simpbuild serve: listening on %s (cache %s, %u prewarms at a time)\n", pname, cache_dir, d->max_running);

    while (!d->stop) {
        AcquireSRWLockExclusive(&d->lock);
        u32 timeout = engine_timeout(d);
        ReleaseSRWLockExclusive(&d->lock);
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* ov = nullptr;
        BOOL ok = GetQueuedCompletionStatus(d->port, &bytes, &key, &ov, timeout);
        DWORD e = ok ? 0 : GetLastError();
        AcquireSRWLockExclusive(&d->lock);
        if (ov && key >= KEY_WATCH && key < KEY_WATCH + MAX_ROOTS)
            watch_done(d, (u32)(key - KEY_WATCH), ok != 0, bytes, e);
        if (!d->stop) engine_tick(d);
        ReleaseSRWLockExclusive(&d->lock);
    }

    say("simpbuild serve: stopping\n");
    SetConsoleCtrlHandler(on_ctrl, FALSE);
    AcquireSRWLockExclusive(&g_daemon_lock);
    g_daemon = nullptr;
    ReleaseSRWLockExclusive(&g_daemon_lock);
    pipe_server_stop(ps);
    AcquireSRWLockExclusive(&d->lock);
    // Running prewarms get a moment to finish (they only write temp files and the cache), then the job ends them.
    for (u32 i = 0; i < 100 && d->running_count; i++) {
        ReleaseSRWLockExclusive(&d->lock);
        Sleep(100);
        AcquireSRWLockExclusive(&d->lock);
        prewarms_reap(d, false);
    }
    prewarms_reap(d, true);
    for (u32 i = 0; i < MAX_ROOTS; i++) watch_close(d, i, nullptr);
    ReleaseSRWLockExclusive(&d->lock);
    // Collect the cancelled reads before their buffers are freed.
    for (;;) {
        bool pending = false;
        for (u32 i = 0; i < MAX_ROOTS; i++) pending |= d->roots[i].io_pending;
        if (!pending) break;
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* ov = nullptr;
        BOOL ok = GetQueuedCompletionStatus(d->port, &bytes, &key, &ov, 2000);
        if (!ok && !ov) break;      // timed out: leak the buffers rather than free them under the kernel
        if (ov && key >= KEY_WATCH && key < KEY_WATCH + MAX_ROOTS) d->roots[key - KEY_WATCH].io_pending = false;
    }
    bool leak = false;
    for (u32 i = 0; i < MAX_ROOTS; i++) leak |= d->roots[i].io_pending;
    if (d->job) CloseHandle(d->job);
    CloseHandle(d->port);
    if (!leak) daemon_free(d);
    CloseHandle(mutex);
    return 0;
}

}   // namespace sb
