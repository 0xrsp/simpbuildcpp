// Event log (log\events.log, rotated to events.1.log) and stats.
#include "cache/store_impl.h"
#include "zc/fileio.h"
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

namespace sb {

u64 g_log_rotate_bytes = 8 * 1024 * 1024;

namespace {
constexpr u32 DETAIL_MAX = 300;
constexpr u32 LOG_READ_MAX = 32 * 1024 * 1024;
const char* const EVENT_NAMES[EV_COUNT] = { "hit", "miss", "passthrough", "error", "nostore", "run", "prewarm" };
}   // namespace

const char* event_name(u8 ev) { return ev < EV_COUNT ? EVENT_NAMES[ev] : "unknown"; }

static bool is_reparse_point_w(const wchar_t* w) {
    DWORD a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

static HANDLE open_log(const wchar_t* w, bool with_delete) {
    DWORD access = FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE | (with_delete ? DELETE : 0);
    HANDLE h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    FILE_ATTRIBUTE_TAG_INFO info = {};
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof(info)) ||
        (info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        CloseHandle(h);
        SetLastError(ERROR_REPARSE_TAG_INVALID);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

static u32 format_log_line(char* line, u32 cap, u8 ev, u32 ms, const char* detail) {
    u64 ft = now_filetime();
    u64 unix_ms = ft >= FT_UNIX_EPOCH ? (ft - FT_UNIX_EPOCH) / FT_PER_MS : 0;
    int n = snprintf(line, cap, "%llu %s %u ", (unsigned long long)unix_ms, event_name(ev), ms);
    if (n < 0 || (u32)n + 2 >= cap) return 0;
    u32 len = (u32)n;
    if (detail) {
        u32 dl = (u32)strnlen(detail, DETAIL_MAX + 1);
        if (dl > DETAIL_MAX) {
            dl = DETAIL_MAX;
            while (dl > 0 && ((u8)detail[dl] & 0xC0) == 0x80) dl--;     // don't cut a UTF-8 sequence
        }
        if (len + dl + 1 >= cap) dl = cap - len - 2;
        for (u32 i = 0; i < dl; i++) {
            char c = detail[i];
            line[len++] = (c == '\n' || c == '\r') ? ' ' : c;
        }
    }
    line[len++] = '\n';
    return len;
}

void store_log_append_line(Vec<char>* buf, u8 ev, u32 ms, const char* detail) {
    char line[DETAIL_MAX + 96];
    u32 len = format_log_line(line, sizeof(line), ev, ms, detail);
    if (len) vec_append(buf, line, len);
}

void store_log_flush(Store* s, const char* data, u32 len) {
    if (!s || !data || !len) return;
    char p8[PATH_CAP], p1[PATH_CAP], log_dir[PATH_CAP];
    wchar_t w[WCAP], w1[WCAP], wroot[WCAP], wdir[WCAP];
    store_path(s, log_dir, sizeof(log_dir), "log");
    store_path(s, p8, sizeof(p8), "log\\events.log");
    store_path(s, p1, sizeof(p1), "log\\events.1.log");
    if (!log_dir[0] || !p8[0] || !p1[0] || !to_wide(s->dir, wroot) || !to_wide(log_dir, wdir) || !to_wide(p8, w) ||
        !fs_wide(p1, w1, WCAP))
        return;
    if (is_reparse_point_w(wroot) || is_reparse_point_w(wdir)) return;
    bool with_delete = true;
    HANDLE h = open_log(w, true);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_REPARSE_TAG_INVALID) return;
        if (e == ERROR_PATH_NOT_FOUND) {
            dir_create_all(log_dir);
            if (is_reparse_point_w(wdir)) return;
        } else if (e == ERROR_ACCESS_DENIED) {
            with_delete = false;
        }
        h = open_log(w, with_delete);
        if (h == INVALID_HANDLE_VALUE) return;
    }
    LARGE_INTEGER size = {};
    if (with_delete && GetFileSizeEx(h, &size) && (u64)size.QuadPart >= g_log_rotate_bytes) {
        // Rename the open file itself (not whatever has the name now): when two processes decide to rotate the same
        // full log, both rename that one file and a fresh events.log started meanwhile is never pushed out.
        if (rename_handle(h, w1, true) || rename_handle(h, w1, false)) {    // else: keep appending to the old one
            CloseHandle(h);
            h = open_log(w, false);
            if (h == INVALID_HANDLE_VALUE) return;
        }
    }
    DWORD written = 0;
    WriteFile(h, data, len, &written, nullptr);
    CloseHandle(h);
}

void store_log(Store* s, u8 ev, u32 ms, const char* detail) {
    char line[DETAIL_MAX + 96];
    u32 len = format_log_line(line, sizeof(line), ev, ms, detail);
    if (len) store_log_flush(s, line, len);
}

// ---- stats -------------------------------------------------------------------------------------------------------

static bool parse_digits(const char** p, const char* end, u32 max_digits, u64* out) {
    const char* q = *p;
    u64 v = 0;
    u32 n = 0;
    while (q < end && *q >= '0' && *q <= '9') {
        if (++n > max_digits) return false;
        v = v * 10 + (u64)(*q - '0');
        q++;
    }
    if (!n) return false;
    *p = q;
    *out = v;
    return true;
}

// "<unix ms> <event> <duration ms>[ <detail>]"; anything else is skipped.
static void count_line(const char* p, const char* end, Stats* st) {
    u64 ts = 0, ms = 0;
    if (!parse_digits(&p, end, 19, &ts) || p >= end || *p++ != ' ') return;
    const char* name = p;
    while (p < end && *p >= 'a' && *p <= 'z') p++;
    u32 name_len = (u32)(p - name);
    if (p >= end || *p++ != ' ') return;
    if (!parse_digits(&p, end, 10, &ms) || (p < end && *p != ' ')) return;
    for (u32 ev = 0; ev < EV_COUNT; ev++) {
        if (strlen(EVENT_NAMES[ev]) == name_len && memcmp(EVENT_NAMES[ev], name, name_len) == 0) {
            st->count[ev]++;
            st->ms[ev] += ms;
            if (!st->since_unix_ms || ts < st->since_unix_ms) st->since_unix_ms = ts;
            return;
        }
    }
}

static void count_log(const char* path8, Stats* st) {
    u32 len = 0;
    char* data = read_file_shared(path8, LOG_READ_MAX, &len);
    if (!data) return;
    const char* p = data;
    const char* end = data + len;
    while (p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        const char* le = nl ? nl : end;
        const char* lt = le;
        if (lt > p && lt[-1] == '\r') lt--;
        count_line(p, lt, st);
        p = nl ? nl + 1 : end;
    }
    free(data);
}

struct SizeWalk {
    Stats* st;
    bool results;
};

static void size_cb(void* user, const wchar_t* sub, const wchar_t* full, const WIN32_FIND_DATAW* fd) {
    SizeWalk* w = (SizeWalk*)user;
    u64 size = fd_size(fd);
    w->st->total_bytes += size;
    if (name_ends_with(fd->cFileName, L".tmp")) return;
    if (w->results) {
        if (name_ends_with(fd->cFileName, L".obj")) {
            w->st->objects++;
            w->st->object_bytes += size;
        }
    } else if (sub[0]) {
        w->st->manifests++;
    }
}

bool store_stats(Store* s, Stats* st) {
    memset(st, 0, sizeof(*st));
    char p[PATH_CAP];
    store_path(s, p, sizeof(p), "log\\events.1.log");
    if (p[0]) count_log(p, st);
    store_path(s, p, sizeof(p), "log\\events.log");
    if (p[0]) count_log(p, st);
    SizeWalk w = { st, true };
    store_path(s, p, sizeof(p), "r");
    if (p[0]) walk_two_levels(p, size_cb, &w);
    w.results = false;
    store_path(s, p, sizeof(p), "m");
    if (p[0]) walk_two_levels(p, size_cb, &w);
    return true;
}

}   // namespace sb
