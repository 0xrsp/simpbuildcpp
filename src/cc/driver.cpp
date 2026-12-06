// Cached compile driver (DESIGN.md §2, §3, §9.2): shared by `simpbuild cc` (standalone process) and `simpbuild build`
// (in-process worker threads sharing Store, toolchain fingerprint, file-identity table, and batched event log).
// Golden rules: never break a build (any internal failure runs the compiler as given) and never return a wrong object.
#include "cc/args.h"
#include "cmd/cmd_util.h"
#include "serve/serve.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <windows.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {

static_assert(sizeof(SRWLOCK) == sizeof(void*), "SRWLOCK must fit in void*");

constexpr u64 FILETIME_PER_SEC = 10000000ull;
constexpr u32 LOG_BATCH_FLUSH_BYTES = 16 * 1024;
const char* const KEY_ENV[4] = {"CL", "_CL_", "CCC_OVERRIDE_OPTIONS", "SOURCE_DATE_EPOCH"};
const char* const PASSTHROUGH_ENV[] = {
    "CL",
    "_CL_",
    "CCC_OVERRIDE_OPTIONS",
    "CC_PRINT_HEADERS",
    "CC_PRINT_HEADERS_FORMAT",
    "CC_PRINT_OPTIONS",
    "CC_PRINT_OPTIONS_FILE",
    "CC_LOG_DIAGNOSTICS",
    "CC_LOG_DIAGNOSTICS_FILE",
};

SRWLOCK* srw(void** p) { return (SRWLOCK*)p; }

bool read_env_vec(const char* name, Vec<char>* out, bool* is_set) {
    out->count = 0;
    if (is_set) *is_set = false;
    wchar_t wname[128];
    if (!wide_from_utf8(wname, ARRAY_COUNT(wname), name)) return false;
    SetLastError(0);
    DWORD n = GetEnvironmentVariableW(wname, nullptr, 0);
    if (n == 0) {
        if (GetLastError() == ERROR_ENVVAR_NOT_FOUND) return true;
        if (is_set) *is_set = true;
        return vec_append(out, "", 0);
    }
    if (n > 1024 * 1024) return false;
    wchar_t* wbuf = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!wbuf) return false;
    DWORD got = GetEnvironmentVariableW(wname, wbuf, n);
    if (got == 0 || got >= n) {
        free(wbuf);
        return false;
    }
    char* u = utf8_dup(wbuf);
    free(wbuf);
    if (!u) return false;
    bool ok = vec_append_str(out, u);
    free(u);
    if (ok && is_set) *is_set = true;
    return ok;
}

bool read_env_flag(const char* name) {
    Vec<char> v = {};
    bool is_set = false;
    bool ok = read_env_vec(name, &v, &is_set);
    bool on = ok && is_set && v.count > 0 && strcmp(v.data, "0") != 0;
    vec_free(&v);
    return on;
}

bool read_remap_enabled() {
    Vec<char> v = {};
    bool is_set = false;
    bool ok = read_env_vec("SIMPBUILD_REMAP", &v, &is_set);
    bool off = ok && is_set && v.data && strcmp(v.data, "0") == 0;
    vec_free(&v);
    return !off;
}

bool eval_passthrough_env(char* why, u32 cap) {
    for (const char* name : PASSTHROUGH_ENV) {
        Vec<char> v = {};
        bool is_set = false;
        bool ok = read_env_vec(name, &v, &is_set);
        bool blocked = !ok || (is_set && v.count > 0);
        vec_free(&v);
        if (blocked) {
            snprintf(why, cap, "env %s is set", name);
            return false;
        }
    }
    return true;
}

bool split_cmdline_argv(const char* cmdline, int* out_argc, char*** out_argv) {
    *out_argc = 0;
    *out_argv = nullptr;
    if (!cmdline || !cmdline[0]) return false;
    wchar_t* wcl = wide_dup(cmdline);
    if (!wcl) return false;
    int argc = 0;
    wchar_t** wargv = CommandLineToArgvW(wcl, &argc);
    free(wcl);
    if (!wargv || argc < 1) {
        if (wargv) LocalFree(wargv);
        return false;
    }
    char** argv = (char**)calloc((size_t)argc + 1, sizeof(char*));
    if (!argv) {
        LocalFree(wargv);
        return false;
    }
    for (int i = 0; i < argc; i++) {
        argv[i] = wargv[i][0] ? utf8_dup(wargv[i]) : (char*)calloc(1, 1);
        if (!argv[i]) {
            for (int k = 0; k < i; k++) free(argv[k]);
            free(argv);
            LocalFree(wargv);
            return false;
        }
    }
    LocalFree(wargv);
    *out_argc = argc;
    *out_argv = argv;
    return true;
}

void free_split_argv(int argc, char** argv) {
    if (!argv) return;
    for (int i = 0; i < argc; i++) free(argv[i]);
    free(argv);
}

struct Cc {
    u64 t0;
    u64 not_after;
    CcShared* shared;
    const CcExecReq* req;
    CcExecOut* out;

    const char* root_opt;
    int argc;
    const char* const* argv;

    char cwd[PATH_CAP];
    CcArgs args;
    bool args_ok;
    Store own_store;
    Store* store;
    bool store_ok;

    bool has_root;
    char root[PATH_CAP];            // normalized, long form (root_detect): identities, stored dep paths
    char root_sp[PATH_CAP];         // the root as the command spells it (prefix map, <root> in text)

    char compiler[PATH_CAP];
    Digest toolchain;
    IdCtx own_ids;
    IdCtx* ids;
    bool own_ids_ok;
    char src_abs[PATH_CAP];
    Digest src_id;
    u32 src_flags;
    Digest key1;

    char obj_run[PATH_CAP];         // object path given to the compiler (relative to cwd when under it)
    char obj_abs[PATH_CAP];

    char pch_abs[PATH_CAP];         // /Yc /Yu (DESIGN.md §9.2): the .pch, absolute
    char pch_key[PATH_CAP];         // its sidecar "<pch>.sbkey"
    bool prewarm;
    Vec<char*> rec_deps;            // absolute dependencies of this compile, for serve_record and in-process exec
};

u32 elapsed_ms(const Cc* c) {
    u64 d = now_ms() - c->t0;
    return d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)d;
}

void log_event(Cc* c, u8 ev, const char* detail) {
    if (!c->store_ok) return;
    if (c->shared)
        cc_shared_log(c->shared, ev, elapsed_ms(c), detail);
    else
        store_log(c->store, ev, elapsed_ms(c), detail);
}

PRINTF_FMT(3, 4) bool why_false(char* why, u32 cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
    return false;
}

PRINTF_FMT(4, 5) bool fail(Cc* c, char* why, u32 cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
    log_event(c, EV_ERROR, why);
    return false;
}

bool is_clang_cl_basename(const char* prog) {
    if (!prog || !*prog) return false;
    const char* base = prog;
    for (const char* p = prog; *p; p++)
        if (is_sep(*p) || (*p == ':' && p == prog + 1)) base = p + 1;
    return str_ieq(base, "clang-cl") || str_ieq(base, "clang-cl.exe");
}

void hash_key_env(const Cc* c, Hasher* h) {
    if (c->shared) {
        for (u32 i = 0; i < 4; i++) {
            hasher_str(h, KEY_ENV[i]);
            if (!c->shared->key_env[i].ok) {
                h->ok = false;
                return;
            }
            const bool is_set = c->shared->key_env[i].is_set;
            const Vec<char>& v = c->shared->key_env[i].val;
            hasher_u64(h, is_set ? 1 : 0);
            hasher_str_n(h, is_set && v.data ? v.data : "", is_set ? v.count : 0);
        }
        return;
    }
    for (const char* name : KEY_ENV) {
        Vec<char> v = {};
        bool is_set = false;
        hasher_str(h, name);
        if (!read_env_vec(name, &v, &is_set)) {
            h->ok = false;
            vec_free(&v);
            return;
        }
        hasher_u64(h, is_set ? 1 : 0);
        hasher_str_n(h, is_set && v.data ? v.data : "", is_set ? v.count : 0);
        vec_free(&v);
    }
}

bool resolve_compiler_path(const char* arg0, const char* cwd, char* out, u32 cap) {
    if (arg0 && strpbrk(arg0, "\\/:") && !path_is_absolute(arg0) && !path_is_network(arg0) && !path_is_device(arg0)) {
        char abs[PATH_CAP];
        path_absolute(arg0, cwd, abs, sizeof(abs));
        if (!abs[0]) return false;
        return find_program(abs, out, cap);
    }
    return find_program(arg0, out, cap);
}

bool resolve_toolchain(Cc* c, char* err, u32 cap) {
    if (c->shared) {
        CcShared* s = c->shared;
        AcquireSRWLockShared(srw(&s->tc_lock));
        if (s->tc_cached && strcmp(s->tc_arg0, c->argv[0]) == 0 && strcmp(s->tc_cwd, c->cwd) == 0) {
            str_copy(c->compiler, sizeof(c->compiler), s->tc_compiler);
            c->toolchain = s->tc_digest;
            ReleaseSRWLockShared(srw(&s->tc_lock));
            return true;
        }
        ReleaseSRWLockShared(srw(&s->tc_lock));
    }

    if (!resolve_compiler_path(c->argv[0], c->cwd, c->compiler, sizeof(c->compiler))) {
        snprintf(err, cap, "compiler not found: %s", c->argv[0]);
        return false;
    }
    if (c->prewarm &&
        (!is_clang_cl_basename(c->compiler) || path_is_network(c->compiler) || path_is_device(c->compiler))) {
        snprintf(err, cap, "prewarm: refusing compiler path %s", c->compiler);
        return false;
    }
    char tc_err[512] = "";
    if (!toolchain_fingerprint(c->store->dir, c->compiler, &c->toolchain, tc_err, sizeof(tc_err))) {
        snprintf(err, cap, "toolchain fingerprint: %s", tc_err);
        return false;
    }

    if (c->shared && strlen(c->argv[0]) < PATH_CAP) {
        CcShared* s = c->shared;
        AcquireSRWLockExclusive(srw(&s->tc_lock));
        if (!s->tc_cached) {
            str_copy(s->tc_arg0, sizeof(s->tc_arg0), c->argv[0]);
            str_copy(s->tc_cwd, sizeof(s->tc_cwd), c->cwd);
            str_copy(s->tc_compiler, sizeof(s->tc_compiler), c->compiler);
            s->tc_digest = c->toolchain;
            s->tc_cached = true;
        }
        ReleaseSRWLockExclusive(srw(&s->tc_lock));
    }
    return true;
}

bool normalize_text(const Cc* c, Vec<char>* out, const char* text, u32 len) {
    if (c->has_root)
        return text_replace_path(out, text, len, c->root_sp, ROOT_TOKEN);
    return vec_append(out, text, len);
}

bool expand_dep(const Cc* c, const char* rec, char* out, u32 cap) {
    if (!rec || !rec[0] || path_has_ctrl(rec) || path_is_network(rec) || path_is_device(rec)) return false;
    u32 tl = (u32)strlen(ROOT_TOKEN);
    if (strncmp(rec, ROOT_TOKEN, tl) == 0) {
        if (!c->has_root) return false;
        const char* rest = rec + tl;
        if (*rest && !is_sep(*rest)) return false;
        int n = snprintf(out, cap, "%s%s", c->root, rest);
        if (n < 0 || (u32)n >= cap) return false;
        path_normalize(out);
        if (path_is_network(out) || path_is_device(out) || !path_under(out, c->root, nullptr)) return false;
        return true;
    }
    if (!path_is_absolute(rec)) return false;
    if (strlen(rec) >= cap) return false;
    str_copy(out, cap, rec);
    path_normalize(out);
    if (path_is_network(out) || path_is_device(out)) return false;
    return true;
}

bool record_dep(const Cc* c, const char* abs, char* out, u32 cap) {
    u32 off = 0;
    int n;
    if (c->has_root && path_under(abs, c->root, &off))
        n = abs[off] ? snprintf(out, cap, "%s\\%s", ROOT_TOKEN, abs + off) : snprintf(out, cap, "%s", ROOT_TOKEN);
    else
        n = snprintf(out, cap, "%s", abs);
    return n >= 0 && (u32)n < cap;
}

bool write_file_atomic_cc(const char* path, const void* data, u32 len) {
    char err[256];
    return file_write_atomic_ex(path, data, len, ATOMIC_CREATE_DIRS, err, sizeof(err));
}

void emit_output(Cc* c, const char* data, u32 len) {
    if (!len) return;
    if (c->req->capture_io) {
        if (c->out) vec_append(&c->out->output, data, len);
    } else {
        out_write(data, len);
    }
}

bool rec_deps_from_entry(Cc* c, const ManifestEntry& e) {
    char path[PATH_CAP];
    for (u32 i = 0; i < e.deps.count; i++) {
        if (!e.deps.data[i].path || !expand_dep(c, e.deps.data[i].path, path, sizeof(path))) return false;
        char* p = (char*)malloc(strlen(path) + 1);
        if (!p || !vec_push(&c->rec_deps, p)) {
            free(p);
            return false;
        }
        strcpy(p, path);
    }
    return e.deps.count > 0;
}

void send_record(Cc* c) {
    if (!c->rec_deps.count || !c->store_ok) return;
    CompileRecord r = {};
    r.cwd = c->cwd;
    r.root = c->has_root ? c->root : "";
    r.obj = c->args.obj;
    r.argc = c->argc;
    r.argv = c->argv;
    r.dep_count = c->rec_deps.count;
    r.deps = c->rec_deps.data;
    serve_record(c->store->dir, &r);
}

bool entry_matches(Cc* c, const ManifestEntry& e) {
    char path[PATH_CAP];
    for (u32 i = 0; i < e.deps.count; i++) {
        const DepRec& d = e.deps.data[i];
        if (!d.path || !expand_dep(c, d.path, path, sizeof(path))) return false;
        Digest id;
        u32 flags = 0;
        if (!file_identity_at(c->ids, path, false, c->not_after, &id, &flags)) return false;
        if (!digest_eq(id, d.id)) return false;
    }
    return e.deps.count > 0;
}

bool replay(Cc* c, const Vec<char>& text) {
    ResultBlob b;
    if (!blob_decode(text.data, text.count, &b)) return false;
    Vec<char> out = {};
    Vec<char> dep = {};
    Vec<char> target_esc = {};
    bool ok = true;
    if (c->has_root)
        ok = text_replace_path(&out, b.output, b.output_len, ROOT_TOKEN, c->root_sp);
    else
        ok = vec_append(&out, b.output, b.output_len);
    if (ok && !c->has_root && out.data && strstr(out.data, ROOT_TOKEN)) ok = false;
    const bool need_depfile_disk = c->args.depfile[0] && !c->req->skip_depfile_write;
    if (ok && need_depfile_disk) {
        const char* target = c->args.dep_target[0] ? c->args.dep_target : c->obj_run;
        if (c->args.dep_target[0] && c->args.dep_quote) {
            depfile_escape(&target_esc, target);
            if (!target_esc.data) ok = false;
            else target = target_esc.data;
        }
        char dep_abs[PATH_CAP];
        path_absolute(c->args.depfile, c->cwd, dep_abs, sizeof(dep_abs));
        ok = ok && dep_abs[0] &&
             depfile_from_deps(&dep, target, b.deps, b.deps_len, c->has_root ? c->root_sp : nullptr) &&
             write_file_atomic_cc(dep_abs, dep.data, dep.count);
    }
    if (ok && out.count) emit_output(c, out.data, out.count);
    vec_free(&target_esc);
    vec_free(&out);
    vec_free(&dep);
    return ok;
}

bool try_hit(Cc* c) {
    Manifest m = {};
    bool hit = false;
    if (store_manifest_load(c->store, c->key1, &m)) {
        for (u32 i = 0; i < m.entries.count && !hit; i++) {
            const ManifestEntry& e = m.entries.data[i];
            if (!entry_matches(c, e)) continue;
            Vec<char> text = {};
            char err[512] = "";
            if (store_result_get(c->store, e.result, c->obj_abs, &text, err, sizeof(err))) {
                str_list_free(&c->rec_deps);
                c->rec_deps = {};
                const bool deps_ok = rec_deps_from_entry(c, e);
                hit = (!c->req->skip_depfile_write || deps_ok) && replay(c, text);
                if (!hit) {
                    str_list_free(&c->rec_deps);
                    c->rec_deps = {};
                    file_delete(c->obj_abs);
                }
            } else if (err[0]) {
                log_event(c, EV_ERROR, err);
            }
            vec_free(&text);
        }
    }
    manifest_free(&m);
    return hit;
}

bool parse_u64_exact(const char* s, u32 len, u32* pos, u64* out) {
    u32 i = *pos;
    if (i >= len || s[i] < '0' || s[i] > '9') return false;
    u64 v = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        u64 d = (u64)(s[i] - '0');
        if (v > (0xFFFFFFFFFFFFFFFFull - d) / 10ull) return false;
        v = v * 10ull + d;
        i++;
    }
    *pos = i;
    *out = v;
    return true;
}

bool pch_key_read(Cc* c, Digest* out, char* why, u32 cap) {
    u64 pch_mtime = 0, pch_size = 0, key_mtime = 0, key_size = 0;
    if (!file_stat(c->pch_abs, &pch_mtime, &pch_size)) return why_false(why, cap, "PCH not found: %s", c->pch_abs);
    if (!file_stat(c->pch_key, &key_mtime, &key_size) || key_mtime < pch_mtime || key_size < 69 || key_size > 128)
        return why_false(why, cap, "pch without simpbuild key");
    char text[132];
    const u32 n = file_read_head(c->pch_key, text, sizeof(text));
    if (n == ~0u || n != (u32)key_size || n < 69 || text[64] != ' ' || memchr(text, 0, n) != nullptr)
        return why_false(why, cap, "pch without simpbuild key");
    char hex[65];
    memcpy(hex, text, 64);
    hex[64] = 0;
    if (!digest_parse(hex, out) || digest_is_zero(*out)) return why_false(why, cap, "pch without simpbuild key");
    u32 pos = 65;
    u64 got_size = 0, got_mtime = 0;
    if (!parse_u64_exact(text, n, &pos, &got_size) || pos >= n || text[pos] != ' ')
        return why_false(why, cap, "pch without simpbuild key");
    pos++;
    if (!parse_u64_exact(text, n, &pos, &got_mtime) || pos + 1 != n || text[pos] != '\n')
        return why_false(why, cap, "pch without simpbuild key");
    if (got_size != pch_size || got_mtime != pch_mtime)
        return why_false(why, cap, "pch without simpbuild key");
    return true;
}

bool pch_key_write(Cc* c, const Digest& d, char* why, u32 cap) {
    u64 pch_mtime = 0, pch_size = 0, key_mtime = 0, key_size = 0;
    if (!file_stat(c->pch_abs, &pch_mtime, &pch_size)) return why_false(why, cap, "/Yc: no PCH written");
    char hex[65];
    digest_hex(d, hex);
    char text[128];
    int n = snprintf(text, sizeof(text), "%s %llu %llu\n", hex, (unsigned long long)pch_size,
                     (unsigned long long)pch_mtime);
    if (n < 0 || (u32)n >= sizeof(text)) return why_false(why, cap, "/Yc: PCH key format error");
    if (!write_file_atomic_cc(c->pch_key, text, (u32)n)) return why_false(why, cap, "/Yc: can't write %s", c->pch_key);
    if (!file_stat(c->pch_key, &key_mtime, &key_size) || key_mtime < pch_mtime) {
        file_delete(c->pch_key);
        return why_false(why, cap, "/Yc: PCH key older than the PCH");
    }
    return true;
}

bool key_hits(Cc* c) {
    Manifest m = {};
    bool hit = false;
    if (store_manifest_load(c->store, c->key1, &m)) {
        for (u32 i = 0; i < m.entries.count && !hit; i++) {
            const ManifestEntry& e = m.entries.data[i];
            if (!entry_matches(c, e)) continue;
            char hex[65], sub[160], obj[PATH_CAP];
            digest_hex(e.result, hex);
            snprintf(sub, sizeof(sub), "r\\%.2s\\%s.obj", hex, hex);
            store_path(c->store, obj, sizeof(obj), sub);
            hit = obj[0] && path_is_file(obj);
        }
    }
    manifest_free(&m);
    return hit;
}

// Stores a newly compiled result using the already-parsed depfile entries `deps` (`deps_ok` = depfile was valid).
bool store_result(Cc* c, const RunResult& rr, bool dep_written, bool deps_ok, const Vec<char*>& deps, char* why, u32 cap) {
    if (c->src_flags & ID_TIME_MACRO) return why_false(why, cap, "__DATE__/__TIME__ in the source");
    if (c->args.has_time_macro_define) return why_false(why, cap, "__DATE__/__TIME__ in -D define");
    if (c->src_flags & ID_TOO_NEW) return why_false(why, cap, "source modified as the compile started");
    if (!dep_written) return why_false(why, cap, "depfile not written");
    if (!deps_ok || deps.count == 0) return why_false(why, cap, "depfile unreadable");

    ManifestEntry e = {};
    Vec<char> dep_lines = {};
    bool ok = true;
    char abs[PATH_CAP], rec[PATH_CAP];
    for (u32 i = 0; i < deps.count && ok; i++) {
        path_absolute(deps.data[i], c->cwd, abs, sizeof(abs));
        Digest id;
        u32 flags = 0;
        if (!abs[0] || !file_identity_at(c->ids, abs, false, c->not_after, &id, &flags)) {
            snprintf(why, cap, "can't identify %s", deps.data[i]);
            ok = false;
        } else if (flags & ID_TIME_MACRO) {
            snprintf(why, cap, "__DATE__/__TIME__ in %s", deps.data[i]);
            ok = false;
        } else if (flags & ID_TOO_NEW) {
            snprintf(why, cap, "%s modified as the compile started", deps.data[i]);
            ok = false;
        } else if (!record_dep(c, abs, rec, sizeof(rec)) || strchr(deps.data[i], '\n')) {
            snprintf(why, cap, "dependency path too long");
            ok = false;
        } else {
            DepRec* d = vec_push(&e.deps);
            char* p = d ? (char*)malloc(strlen(rec) + 1) : nullptr;
            if (!p) {
                if (d) e.deps.count--;
                snprintf(why, cap, "out of memory");
                ok = false;
            } else {
                strcpy(p, rec);
                d->path = p;
                d->id = id;
                if (!normalize_text(c, &dep_lines, deps.data[i], (u32)strlen(deps.data[i])) ||
                    !vec_append_str(&dep_lines, "\n")) {
                    snprintf(why, cap, "out of memory");
                    ok = false;
                }
            }
        }
    }

    if (ok) {
        Hasher h;
        hasher_begin(&h);
        hasher_str(&h, c->args.pch == PCH_CREATE ? "simpbuild-pch" : "simpbuild-result");
        hasher_digest(&h, c->key1);
        hasher_u64(&h, e.deps.count);
        for (u32 i = 0; i < e.deps.count; i++) {
            hasher_str(&h, e.deps.data[i].path);
            hasher_digest(&h, e.deps.data[i].id);
        }
        e.result = hasher_end(&h);
        if (digest_is_zero(e.result)) {
            snprintf(why, cap, "hash failed");
            ok = false;
        }
    }
    if (ok && c->args.pch == PCH_CREATE) {
        ok = pch_key_write(c, e.result, why, cap);
    } else if (ok) {
        Vec<char> out_norm = {};
        Vec<char> blob = {};
        bool out_ok = normalize_text(c, &out_norm, rr.output.data ? rr.output.data : "", rr.output.count);
        if (out_ok)
            blob_encode(&blob, out_norm.data ? out_norm.data : "", out_norm.count,
                        dep_lines.data ? dep_lines.data : "", dep_lines.count);
        char err[512] = "";
        if (!out_ok || !blob.data) {
            log_event(c, EV_ERROR, "out of memory");
        } else if (!store_result_put(c->store, e.result, c->obj_abs, blob.data, blob.count, err, sizeof(err))) {
            log_event(c, EV_ERROR, err[0] ? err : "store_result_put failed");
        } else if (!store_manifest_add(c->store, c->key1, e)) {
            log_event(c, EV_ERROR, "store_manifest_add failed");
        }
        vec_free(&out_norm);
        vec_free(&blob);
    }
    for (u32 i = 0; i < e.deps.count; i++) free(e.deps.data[i].path);
    vec_free(&e.deps);
    vec_free(&dep_lines);
    return ok;
}

bool compile(Cc* c, i32* exit_code, char* why, u32 cap) {
    char prewarm_dir[PATH_CAP] = "";
    if (c->prewarm) {
        store_path(c->store, prewarm_dir, sizeof(prewarm_dir), "tmp");
        if (!prewarm_dir[0] || !dir_create_all(prewarm_dir))
            return fail(c, why, cap, "prewarm temp dir");
    }
    char dep_abs[PATH_CAP];
    char dep_run[PATH_CAP];
    bool temp_dep = !c->args.depfile[0] || c->prewarm;
    if (temp_dep) {
        char dir[PATH_CAP];
        if (c->prewarm) {
            str_copy(dir, sizeof(dir), prewarm_dir);
        } else {
            path_dir_of(dir, sizeof(dir), c->obj_abs);
        }
        if (!dir[0]) return fail(c, why, cap, "object directory of %s", c->obj_abs);
        temp_path(dep_abs, sizeof(dep_abs), dir, "simpbuild-dep");
        if (!dep_abs[0]) return fail(c, why, cap, "temp depfile path");
        str_copy(dep_run, sizeof(dep_run), dep_abs);
    } else {
        str_copy(dep_run, sizeof(dep_run), c->args.depfile);
        path_absolute(c->args.depfile, c->cwd, dep_abs, sizeof(dep_abs));
        if (!dep_abs[0]) return fail(c, why, cap, "depfile path: %s", c->args.depfile);
        file_delete(dep_abs);
    }

    char obj_tmp[PATH_CAP] = "";
    if (c->prewarm) {
        temp_path(obj_tmp, sizeof(obj_tmp), prewarm_dir, "simpbuild-prewarm");
        if (!obj_tmp[0]) return fail(c, why, cap, "temp object path");
    }

    RunSpec rs = {};
    rs.obj = c->prewarm ? obj_tmp : c->obj_run;
    rs.object_name = c->prewarm ? c->obj_run : nullptr;
    rs.depfile = dep_run;
    rs.dep_target = c->args.dep_target[0] ? c->args.dep_target : c->obj_run;
    rs.dep_quote = c->args.dep_target[0] ? c->args.dep_quote : false;
    rs.root = c->has_root ? c->root_sp : nullptr;
    Vec<char> cmdline = {};
    cc_run_cmdline(&c->args, &rs, &cmdline);
    if (!cmdline.data) return fail(c, why, cap, "out of memory");

    Slot slot = {};
    slot_acquire(&slot);
    RunResult rr = {};
    char err[512] = "";
    bool started = run_capture(cmdline.data, c->cwd, &rr, err, sizeof(err));
    slot_release(&slot);
    vec_free(&cmdline);
    if (!started) {
        run_result_free(&rr);
        if (temp_dep) file_delete(dep_abs);
        if (obj_tmp[0]) file_delete(obj_tmp);
        return fail(c, why, cap, "can't start the compiler: %s", err);
    }

    *exit_code = rr.exit_code;
    if (c->prewarm) str_copy(c->obj_abs, sizeof(c->obj_abs), obj_tmp);
    if (rr.exit_code != 0) {
        log_event(c, c->prewarm ? EV_PREWARM : c->args.pch == PCH_CREATE ? EV_PASSTHROUGH : EV_MISS, "failed");
    } else {
        Vec<char> dtext = {};
        Vec<char*> deps = {};
        const bool dep_written = file_read(dep_abs, &dtext);
        const bool deps_ok = dep_written && depfile_parse(dtext.data, dtext.count, &deps);
        vec_free(&dtext);

        char nostore[PATH_CAP + 64] = "";
        if (store_result(c, rr, dep_written, deps_ok, deps, nostore, sizeof(nostore))) {
            if (c->args.pch == PCH_CREATE) {
                log_event(c, EV_PASSTHROUGH, "/Yc: PCH key written");
            } else {
                log_event(c, c->prewarm ? EV_PREWARM : EV_MISS, c->args.argv.data[c->args.src_index]);
                store_maybe_trim(c->store);
            }
        } else {
            log_event(c, c->prewarm ? EV_PREWARM : EV_NOSTORE, nostore);
        }

        if (!c->prewarm && deps_ok) {
            char abs[PATH_CAP];
            bool all_ok = true;
            for (u32 i = 0; i < deps.count; i++) {
                path_absolute(deps.data[i], c->cwd, abs, sizeof(abs));
                char* p = abs[0] ? (char*)malloc(strlen(abs) + 1) : nullptr;
                if (p && vec_push(&c->rec_deps, p)) {
                    strcpy(p, abs);
                } else {
                    free(p);
                    all_ok = false;
                }
            }
            if (c->req->skip_depfile_write && !temp_dep && all_ok && c->out) {
                file_delete(dep_abs);
                c->out->have_deps = true;
            }
        }
        str_list_free(&deps);
    }
    if (rr.output.count && !c->prewarm) emit_output(c, rr.output.data, rr.output.count);
    if (temp_dep) file_delete(dep_abs);
    if (obj_tmp[0]) file_delete(obj_tmp);
    run_result_free(&rr);
    return true;
}

bool cc_cached(Cc* c, i32* exit_code, char* why, u32 cap) {
    char err[512] = "";
    if (c->prewarm &&
        (!is_clang_cl_basename(c->argv[0]) || path_is_network(c->argv[0]) || path_is_device(c->argv[0])))
        return why_false(why, cap, "prewarm: refusing non-compiler %s", c->argv[0]);
    if (c->req->cwd && c->req->cwd[0]) {
        if (str_copy(c->cwd, sizeof(c->cwd), c->req->cwd) != strlen(c->req->cwd))
            return why_false(why, cap, "cwd path too long");
    } else if (!cwd_get(c->cwd, sizeof(c->cwd))) {
        return why_false(why, cap, "can't read the cwd");
    }

    if (c->shared) {
        c->store = &c->shared->store;
        c->store_ok = c->shared->store_ok;
        if (!c->store_ok) return why_false(why, cap, "cache: %s", c->shared->store_err);
        if (!c->shared->passthrough_env_ok) return why_false(why, cap, "%s", c->shared->passthrough_env_why);
    } else {
        c->store = &c->own_store;
        c->store_ok = store_open(c->store, nullptr, err, sizeof(err));
        if (!c->store_ok) return why_false(why, cap, "cache: %s", err);
        if (!eval_passthrough_env(why, cap)) return false;
    }

    c->args_ok = true;
    if (!cc_parse(&c->args, c->argc, c->argv, c->cwd, err, sizeof(err)))
        return why_false(why, cap, "response file: %s", err);
    const bool pch_create = c->args.pch == PCH_CREATE;
    if ((!c->args.cacheable && !pch_create) || c->args.src_index < 0 ||
        (u32)c->args.src_index >= c->args.argv.count)
        return why_false(why, cap, "%s", c->args.why[0] ? c->args.why : "not cacheable");
    if (pch_create && c->prewarm) return why_false(why, cap, "prewarm: /Yc writes build outputs");
    if (c->args.pch != PCH_NONE) {
        path_absolute(c->args.pch_path, c->cwd, c->pch_abs, sizeof(c->pch_abs));
        int n = snprintf(c->pch_key, sizeof(c->pch_key), "%s.sbkey", c->pch_abs);
        if (!c->pch_abs[0] || n < 0 || (u32)n >= sizeof(c->pch_key))
            return why_false(why, cap, "PCH path: %s", c->args.pch_path);
        if (pch_create) file_delete(c->pch_key);
    }
    const char* src = c->args.argv.data[c->args.src_index];

    const bool remap_on = c->shared ? c->shared->remap_enabled : read_remap_enabled();
    bool shared_root_matches = false;
    if (remap_on) {
        const char* want_opt = c->root_opt ? c->root_opt : "";
        if (c->shared && strcmp(want_opt, c->shared->default_root_opt) == 0 &&
            (want_opt[0] || (c->shared->has_default_root && path_under(c->cwd, c->shared->default_root, nullptr)))) {
            c->has_root = c->shared->has_default_root;
            if (c->has_root) str_copy(c->root, sizeof(c->root), c->shared->default_root);
            shared_root_matches = true;
        } else {
            c->has_root = root_detect(c->root_opt, c->cwd, c->root, sizeof(c->root));
        }
    }
    if (c->has_root && (strlen(c->root) <= 3 || strchr(c->root, '=') != nullptr))
        c->has_root = false;
    if (c->has_root) {
        u32 n = (u32)strlen(c->root);
        while (n > 0 && is_sep(c->root[n - 1])) n--;
        if (path_is_absolute(src) && path_under(src, c->root, nullptr) && strlen(src) >= n)
            str_copy_n(c->root_sp, sizeof(c->root_sp), src, n);
        else
            str_copy(c->root_sp, sizeof(c->root_sp), c->root);
        if (strchr(c->root_sp, '=') != nullptr) c->has_root = false;
    }

    if (!resolve_toolchain(c, err, sizeof(err))) {
        if (c->prewarm && strncmp(err, "prewarm:", 8) == 0) return why_false(why, cap, "%s", err);
        return fail(c, why, cap, "%s", err);
    }

    c->not_after = now_filetime() - FILETIME_PER_SEC / 10;
    const char* id_root = c->has_root ? c->root : nullptr;
    if (c->shared && shared_root_matches &&
        ((id_root == nullptr && c->shared->ids.root == nullptr) ||
         (id_root && c->shared->ids.root && strcmp(id_root, c->shared->ids.root) == 0))) {
        c->ids = &c->shared->ids;
    } else {
        id_init(&c->own_ids, id_root, c->not_after);
        c->ids = &c->own_ids;
        c->own_ids_ok = true;
    }

    path_absolute(src, c->cwd, c->src_abs, sizeof(c->src_abs));
    if (!c->src_abs[0] || !file_identity_at(c->ids, c->src_abs, true, c->not_after, &c->src_id, &c->src_flags))
        return why_false(why, cap, "source not readable: %s", src);

    u32 off = 0;
    if (path_is_absolute(c->args.obj) && path_under(c->args.obj, c->cwd, &off) && c->args.obj[off])
        str_copy(c->obj_run, sizeof(c->obj_run), c->args.obj + off);
    else
        str_copy(c->obj_run, sizeof(c->obj_run), c->args.obj);
    path_absolute(c->args.obj, c->cwd, c->obj_abs, sizeof(c->obj_abs));
    if (!c->obj_run[0] || !c->obj_abs[0]) return fail(c, why, cap, "object path: %s", c->args.obj);

    Hasher h;
    hasher_begin(&h);
    hasher_str(&h, "simpbuild-key1");
    hasher_u64(&h, FORMAT_VERSION);
    hasher_digest(&h, c->toolchain);
    hasher_u64(&h, c->has_root ? 1 : 0);
    off = 0;
    if (c->has_root && path_under(c->cwd, c->root, &off)) {
        hasher_str(&h, "cwd-rel");
        hasher_str(&h, c->cwd + off);
    } else {
        hasher_str(&h, "cwd-abs");
        hasher_str(&h, c->cwd);
    }
    hasher_u64(&h, c->args.lang);
    cc_hash_args(&c->args, c->has_root ? c->root_sp : nullptr, &h);
    Vec<char> src_norm = {};
    if (!normalize_text(c, &src_norm, src, (u32)strlen(src)) || !src_norm.data)
        h.ok = false;
    else
        hasher_str_n(&h, src_norm.data, src_norm.count);
    vec_free(&src_norm);
    hasher_digest(&h, c->src_id);
    hasher_str(&h, c->obj_run);
    if (c->args.pch == PCH_USE) {
        Digest pch;
        if (!pch_key_read(c, &pch, why, cap)) return false;
        hasher_str(&h, "pch");
        hasher_digest(&h, pch);
    }
    hash_key_env(c, &h);
    c->key1 = hasher_end(&h);
    if (digest_is_zero(c->key1)) return fail(c, why, cap, "hash failed");
    if (pch_create) return compile(c, exit_code, why, cap);

    const bool has_tm = (c->src_flags & ID_TIME_MACRO) != 0 || c->args.has_time_macro_define;
    if (c->prewarm) {
        if (!has_tm && key_hits(c)) {
            *exit_code = 0;
            return true;
        }
        return compile(c, exit_code, why, cap);
    }
    if (!has_tm && try_hit(c)) {
        log_event(c, EV_HIT, src);
        if (c->req->skip_depfile_write && c->out && c->rec_deps.count > 0) c->out->have_deps = true;
        *exit_code = 0;
        return true;
    }
    return compile(c, exit_code, why, cap);
}

int run_passthrough_cmd(Cc* c, const char* cmdline, const char* why, bool take_slot, bool log_it) {
    if (c->req->caller_depfile_abs && c->req->caller_depfile_abs[0])
        file_delete(c->req->caller_depfile_abs);
    Slot slot = {};
    if (take_slot) slot_acquire(&slot);
    i32 code = 1;
    char err[512] = "";
    bool ok = false;
    const char* run_cwd = (c->req->cwd && c->req->cwd[0]) ? c->req->cwd : nullptr;
    if (c->req->capture_io) {
        RunResult rr = {};
        ok = run_capture(cmdline, run_cwd, &rr, err, sizeof(err));
        if (ok) {
            code = rr.exit_code;
            if (c->out && rr.output.count) vec_append(&c->out->output, rr.output.data, rr.output.count);
        } else if (c->out) {
            c->out->spawn_failed = true;
            str_copy(c->out->err, sizeof(c->out->err), err);
        }
        run_result_free(&rr);
    } else {
        ok = run_inherit(cmdline, run_cwd, &code, err, sizeof(err));
        if (!ok) {
            err_printf("simpbuild: can't run the compiler: %s\n", err);
            code = 1;
        }
    }
    if (take_slot) slot_release(&slot);
    if (log_it && c->store_ok) log_event(c, ok ? EV_PASSTHROUGH : EV_ERROR, ok ? why : err);
    return code;
}

}   // namespace

void cc_shared_init(CcShared* s, const char* root_opt, const char* base_cwd) {
    *s = {};
    s->disabled = read_env_flag("SIMPBUILD_DISABLE");
    s->remap_enabled = read_remap_enabled();
    s->passthrough_env_ok = eval_passthrough_env(s->passthrough_env_why, sizeof(s->passthrough_env_why));
    for (u32 i = 0; i < 4; i++) {
        s->key_env[i].ok = read_env_vec(KEY_ENV[i], &s->key_env[i].val, &s->key_env[i].is_set);
    }
    if (!s->disabled) {
        s->store_ok = store_open(&s->store, nullptr, s->store_err, sizeof(s->store_err));
    }
    if (root_opt) str_copy(s->default_root_opt, sizeof(s->default_root_opt), root_opt);
    if (s->remap_enabled) {
        char cwd[PATH_CAP] = "";
        if (base_cwd && base_cwd[0]) str_copy(cwd, sizeof(cwd), base_cwd);
        else cwd_get(cwd, sizeof(cwd));
        if (cwd[0]) s->has_default_root = root_detect(root_opt, cwd, s->default_root, sizeof(s->default_root));
        if (s->has_default_root && (strlen(s->default_root) <= 3 || strchr(s->default_root, '=') != nullptr)) {
            s->has_default_root = false;
            s->default_root[0] = 0;
        }
    }
    id_init(&s->ids, s->has_default_root ? s->default_root : nullptr, 0);
}

void cc_shared_log(CcShared* s, u8 ev, u32 ms, const char* detail) {
    if (!s || !s->store_ok) return;
    Vec<char> flush = {};
    AcquireSRWLockExclusive(srw(&s->log_lock));
    store_log_append_line(&s->log_buf, ev, ms, detail);
    if (s->log_buf.count >= LOG_BATCH_FLUSH_BYTES) {
        flush = s->log_buf;
        s->log_buf = {};
    }
    ReleaseSRWLockExclusive(srw(&s->log_lock));
    if (flush.count) {
        store_log_flush(&s->store, flush.data, flush.count);
        vec_free(&flush);
    }
}

void cc_shared_flush_logs(CcShared* s) {
    if (!s || !s->store_ok) return;
    Vec<char> flush = {};
    AcquireSRWLockExclusive(srw(&s->log_lock));
    flush = s->log_buf;
    s->log_buf = {};
    ReleaseSRWLockExclusive(srw(&s->log_lock));
    if (flush.count) {
        store_log_flush(&s->store, flush.data, flush.count);
        vec_free(&flush);
    }
}

void cc_shared_free(CcShared* s) {
    if (!s) return;
    cc_shared_flush_logs(s);
    for (u32 i = 0; i < 4; i++) vec_free(&s->key_env[i].val);
    id_free(&s->ids);
    vec_free(&s->log_buf);
}

int cc_exec(CcShared* shared, const CcExecReq* req, CcExecOut* out) {
    if (out) {
        *out = {};
        vec_append(&out->output, "", 0);
    }
    if (!req) return 2;

    int split_argc = 0;
    char** split_argv = nullptr;
    int argc = req->argc;
    const char* const* argv = req->argv;
    if (argc <= 0) {
        if (!split_cmdline_argv(req->raw_cmdline, &split_argc, &split_argv)) {
            if (out) {
                out->spawn_failed = true;
                snprintf(out->err, sizeof(out->err), "bad command line");
            }
            return 2;
        }
        argc = split_argc;
        argv = (const char* const*)split_argv;
    }

    Cc* c = (Cc*)calloc(1, sizeof(Cc));
    if (!c) {
        free_split_argv(split_argc, split_argv);
        return 2;
    }
    c->t0 = now_ms();
    c->shared = shared;
    c->req = req;
    c->out = out;
    c->root_opt = req->root_opt;
    c->argc = argc;
    c->argv = argv;
    c->prewarm = req->prewarm;

    const bool disabled = shared ? shared->disabled : read_env_flag("SIMPBUILD_DISABLE");
    int code = 0;
    if (c->prewarm) {
        i32 ec = 0;
        char why[PATH_CAP + 64] = "";
        code = !disabled && cc_cached(c, &ec, why, sizeof(why)) ? ec : 0;
    } else if (disabled) {
        code = run_passthrough_cmd(c, req->raw_cmdline, "", false, false);
    } else {
        i32 ec = 0;
        char why[PATH_CAP + 64] = "";
        if (cc_cached(c, &ec, why, sizeof(why))) {
            code = ec;
            if (ec == 0 && c->args.pch != PCH_CREATE) send_record(c);
            if (out && out->have_deps) {
                out->deps = c->rec_deps;
                c->rec_deps = {};
            }
        } else {
            code = run_passthrough_cmd(c, req->raw_cmdline, why, true, true);
        }
    }

    if (out) out->exit_code = code;
    str_list_free(&c->rec_deps);
    if (c->own_ids_ok) id_free(&c->own_ids);
    if (c->args_ok) cc_free(&c->args);
    free(c);
    free_split_argv(split_argc, split_argv);
    return code;
}

}   // namespace sb
