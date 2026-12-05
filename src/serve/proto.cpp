// The serve pipe protocol (proto.h): record encoding / bounded decoding, the daemon's id.
#include "serve/proto.h"
#include "zc/hashmap.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

const char* const SERVE_ENV[] = {
    "PATH", "INCLUDE", "EXTERNAL_INCLUDE", "VCToolsInstallDir", "VCINSTALLDIR", "WindowsSdkDir", "WindowsSDKVersion",
    "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "SIMPBUILD_REMAP",
};
const u32 SERVE_ENV_COUNT = ARRAY_COUNT(SERVE_ENV);
static_assert(ARRAY_COUNT(SERVE_ENV) <= SERVE_ENV_MAX);

void serve_id_hex(const char* cache_dir, char out[17]) {
    // Case folded, nothing else (`simpbuild cc` runs this for every compile: no disk access, no crypto provider).
    // cc and serve both take the dir from store_open, i.e. from the same SIMPBUILD_DIR / LOCALAPPDATA.
    char lower[PATH_CAP];
    u32 n = 0;
    for (const char* p = cache_dir ? cache_dir : ""; *p && n + 1 < sizeof(lower); p++)
        lower[n++] = (*p >= 'A' && *p <= 'Z') ? (char)(*p + 32) : *p == '/' ? '\\' : *p;
    while (n > 3 && lower[n - 1] == '\\') n--;
    lower[n] = 0;
    snprintf(out, 17, "%016llx", (unsigned long long)hash64(lower, n));
}

void serve_field(Vec<char>* out, const char* s) {
    vec_append(out, "\t", 1);
    const char* run = s;
    for (const char* p = s;; p++) {
        const char* esc = nullptr;
        switch (*p) {
            case '%': esc = "%25"; break;
            case '\t': esc = "%09"; break;
            case '\n': esc = "%0A"; break;
            case '\r': esc = "%0D"; break;
            default: break;
        }
        if (!esc && *p) continue;
        vec_append(out, run, (u32)(p - run));
        if (!*p) break;
        vec_append(out, esc, 3);
        run = p + 1;
    }
}

static void field_u32(Vec<char>* out, u32 v) {
    char num[16];
    snprintf(num, sizeof(num), "%u", v);
    serve_field(out, num);
}

void serve_encode_record(Vec<char>* out, const CompileRecord* r, u32 envc, const char* const* env) {
    vec_append_str(out, "rec");
    serve_field(out, "1");
    serve_field(out, r->cwd ? r->cwd : "");
    serve_field(out, r->root ? r->root : "");
    serve_field(out, r->obj ? r->obj : "");
    u32 argc = r->argc > 0 ? (u32)r->argc : 0;
    field_u32(out, argc);
    for (u32 i = 0; i < argc; i++) serve_field(out, r->argv[i] ? r->argv[i] : "");
    field_u32(out, envc);
    for (u32 i = 0; i < envc; i++) serve_field(out, env[i]);
    field_u32(out, r->dep_count);
    for (u32 i = 0; i < r->dep_count; i++) serve_field(out, r->deps[i] ? r->deps[i] : "");
    vec_append(out, "\n", 1);
}

// ---- decoding ----------------------------------------------------------------------------------------------------

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Unescapes s[0..n) in place and NUL-terminates it. False on a bad escape or a raw control byte we never send.
static bool unescape(char* s, u32 n) {
    u32 w = 0;
    for (u32 r = 0; r < n; r++) {
        char c = s[r];
        if (c == 0 || c == '\n' || c == '\r') return false;
        if (c == '%') {
            if (n - r < 3) return false;
            int hi = hex_val(s[r + 1]), lo = hex_val(s[r + 2]);
            if (hi < 0 || lo < 0) return false;
            int v = hi * 16 + lo;
            if (v != '%' && v != '\t' && v != '\n' && v != '\r') return false;
            c = (char)v;
            r += 2;
        }
        s[w++] = c;
    }
    s[w] = 0;
    return true;
}

static bool parse_count(const char* s, u32 max, u32* out) {
    u32 v = 0, digits = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || ++digits > 9) return false;
        v = v * 10 + (u32)(*s - '0');
    }
    if (!digits || v > max) return false;
    *out = v;
    return true;
}

static bool abs_path_ok(const char* p) {
    if (!p || !p[0]) return false;
    size_t len = strlen(p);
    if (len <= 3 || len >= PATH_CAP) return false;
    if (path_has_ctrl(p) || path_is_device(p) || path_is_network(p) || !path_is_absolute(p)) return false;
    char norm[PATH_CAP];
    memcpy(norm, p, len + 1);
    path_normalize(norm);
    return strlen(norm) > 3 && !path_is_device(norm) && !path_is_network(norm);
}

bool serve_compiler_ok(const char* prog) {
    if (!prog || !prog[0] || strlen(prog) >= PATH_CAP) return false;
    if (path_has_ctrl(prog) || path_is_device(prog) || path_is_network(prog)) return false;
    const char* last_sep = nullptr;
    for (const char* p = prog; *p; p++)
        if (is_sep(*p)) last_sep = p;
    if (last_sep) {
        const char* base = last_sep + 1;
        return _stricmp(base, "clang-cl.exe") == 0;
    }
    return _stricmp(prog, "clang-cl") == 0 || _stricmp(prog, "clang-cl.exe") == 0;
}

bool serve_sanitize_path_env(const char* val, Vec<char>* out) {
    out->count = 0;
    if (!vec_append(out, "", 0)) return false;
    if (!val || !val[0]) return true;
    const char* p = val;
    while (*p) {
        const char* semi = strchr(p, ';');
        size_t n = semi ? (size_t)(semi - p) : strlen(p);
        const char* s = p;
        if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
            s++;
            n -= 2;
        }
        if (n > 0 && n < PATH_CAP) {
            char entry[PATH_CAP];
            memcpy(entry, s, n);
            entry[n] = 0;
            if (!path_has_ctrl(entry) && path_is_absolute(entry) && !path_is_network(entry) &&
                !path_is_device(entry)) {
                if (out->count > 0 && !vec_append(out, ";", 1)) return false;
                if (!vec_append(out, entry, (u32)n)) return false;
            }
        }
        if (!semi) break;
        p = semi + 1;
    }
    return true;
}

bool serve_decode_record(const char* line, u32 len, RecordMsg* m) {
    *m = {};
    if (!line || len < 4 || len > SERVE_MAX_LINE || memcmp(line, "rec\t", 4) != 0) return false;
    // Field boundaries first (start offsets; field i ends at start[i + 1] - 1 or len).
    Vec<u32> start = {};
    if (!vec_push(&start, 0u)) return false;
    for (u32 i = 0; i < len; i++) {
        if (line[i] != '\t') continue;
        if (start.count > SERVE_MAX_ARGS + SERVE_MAX_ENV + SERVE_MAX_DEPS + 8 || !vec_push(&start, i + 1)) {
            vec_free(&start);
            return false;
        }
    }
    const u32 nf = start.count;
    bool ok = nf >= 9;
    // One block: the pointer arrays, then a copy of the line whose fields are unescaped in place.
    const size_t ptr_bytes = (size_t)nf * sizeof(const char*);
    char* buf = ok ? (char*)malloc(ptr_bytes + len + 1) : nullptr;
    ok = ok && buf;
    const char** f = (const char**)buf;
    char* text = buf ? buf + ptr_bytes : nullptr;
    if (ok) memcpy(text, line, len);
    for (u32 i = 0; i < nf && ok; i++) {
        u32 s = start.data[i];
        u32 e = i + 1 < nf ? start.data[i + 1] - 1 : len;
        if (e - s > SERVE_MAX_FIELD) ok = false;
        else ok = unescape(text + s, e - s);
        f[i] = text + s;
    }
    vec_free(&start);

    u32 argc = 0, envc = 0, depc = 0, at = 6;
    ok = ok && strcmp(f[1], "1") == 0 && parse_count(f[5], SERVE_MAX_ARGS, &argc) && argc >= 1;
    ok = ok && at + argc < nf && parse_count(f[at + argc], SERVE_MAX_ENV, &envc);
    if (ok) at += argc + 1;
    ok = ok && at + envc < nf && parse_count(f[at + envc], SERVE_MAX_DEPS, &depc);
    if (ok) at += envc + 1;
    ok = ok && at + depc == nf;
    ok = ok && abs_path_ok(f[2]) && (!f[3][0] || abs_path_ok(f[3])) && f[4][0] && strlen(f[4]) < PATH_CAP &&
         !path_has_ctrl(f[4]);
    ok = ok && serve_compiler_ok(f[6]);
    for (u32 i = 0; ok && i < envc; i++) {
        const char* e = f[6 + argc + 1 + i];
        const char* eq = strchr(e, '=');
        u32 nl = eq ? (u32)(eq - e) : (u32)strlen(e);
        ok = nl > 0 && nl < 128;
        for (u32 j = 0; ok && j < nl; j++)
            if ((u8)e[j] < 0x20 || (u8)e[j] == 0x7f) ok = false;
    }
    for (u32 i = 0; ok && i < depc; i++) ok = abs_path_ok(f[at + i]);
    if (!ok) {
        free(buf);
        return false;
    }
    m->buf = buf;
    m->buf_bytes = (u32)(ptr_bytes + len + 1);
    m->cwd = f[2];
    m->root = f[3];
    m->obj = f[4];
    m->argc = argc;
    m->argv = f + 6;
    m->envc = envc;
    m->env = f + 6 + argc + 1;
    m->depc = depc;
    m->deps = f + at;
    return true;
}

void record_msg_free(RecordMsg* m) {
    free(m->buf);
    *m = {};
}

}   // namespace sb
