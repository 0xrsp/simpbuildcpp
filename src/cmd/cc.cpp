// simpbuild cc: the compiler launcher (DESIGN.md §2, §3). Golden rules: never break a build (any internal failure
// runs the compiler exactly as given) and never return a wrong object (unsure = miss / passthrough).
#include "cmd/cmd.h"
#include "cmd/cmd_util.h"
#include "cc/args.h"
#include "cache/store.h"
#include "os/os.h"
#include "serve/serve.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

namespace sb {

namespace {

constexpr u64 FILETIME_PER_SEC = 10000000ull;
const char* const KEY_ENV[] = {"CL", "_CL_", "CCC_OVERRIDE_OPTIONS", "SOURCE_DATE_EPOCH"};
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

struct Cc {
    u64 t0;
    const char* root_opt;           // --root=<dir> (null = none)
    int argc;                       // the compiler's argv (argv[0] = compiler)
    char** argv;
    Vec<char> raw;                  // the compiler command line as given (raw tail of ours)

    char cwd[PATH_CAP];
    CcArgs args;
    bool args_ok;
    Store store;
    bool store_ok;

    bool has_root;
    char root[PATH_CAP];            // normalized, long form (root_detect): identities, stored dep paths
    char root_sp[PATH_CAP];         // the root as the command spells it (prefix map, <root> in text)

    char compiler[PATH_CAP];
    Digest toolchain;
    IdCtx ids;
    bool ids_ok;
    char src_abs[PATH_CAP];
    Digest src_id;
    u32 src_flags;
    Digest key1;

    char obj_run[PATH_CAP];         // object path given to the compiler (relative to cwd when under it)
    char obj_abs[PATH_CAP];

    char pch_abs[PATH_CAP];         // /Yc /Yu (DESIGN.md §9.2): the .pch, absolute
    char pch_key[PATH_CAP];         // its sidecar "<pch>.sbkey"
    bool prewarm;                   // --prewarm (DESIGN.md §9.3): store the result, never touch the caller's outputs
    Vec<char*> rec_deps;            // absolute dependencies of this compile, for serve_record (hit or miss)
};

u32 elapsed_ms(const Cc* c) {
    u64 d = now_ms() - c->t0;
    return d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)d;
}

void log_event(Cc* c, u8 ev, const char* detail) {
    if (c->store_ok) store_log(&c->store, ev, elapsed_ms(c), detail);
}

// Sets `why` and returns false.
PRINTF_FMT(3, 4) bool why_false(char* why, u32 cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
    return false;
}

// Internal failure: logged as an error; the caller then runs the compiler as given.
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

bool check_passthrough_env(char* why, u32 cap) {
    for (const char* name : PASSTHROUGH_ENV) {
        Vec<char> v = {};
        bool is_set = false;
        bool ok = cmd_env_vec(name, &v, &is_set);
        bool blocked = !ok || (is_set && v.count > 0);
        vec_free(&v);
        if (blocked) return why_false(why, cap, "env %s is set", name);
    }
    return true;
}

void hash_env(Hasher* h, const char* name) {
    Vec<char> v = {};
    bool is_set = false;
    hasher_str(h, name);
    if (!cmd_env_vec(name, &v, &is_set)) {
        h->ok = false;
        vec_free(&v);
        return;
    }
    hasher_u64(h, is_set ? 1 : 0);
    hasher_str_n(h, is_set && v.data ? v.data : "", is_set ? v.count : 0);
    vec_free(&v);
}

// `text` with the root replaced by ROOT_TOKEN (no root: as is), appended to *out.
bool normalize_text(const Cc* c, Vec<char>* out, const char* text, u32 len) {
    if (c->has_root)
        return text_replace_path(out, text, len, c->root_sp, ROOT_TOKEN);
    return vec_append(out, text, len);
}

// Recorded dependency path -> absolute path to check now. False when it can't name a file here.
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

// Absolute dependency path -> recorded form ("<root>\..." under the root, else absolute). False when it doesn't fit.
bool record_dep(const Cc* c, const char* abs, char* out, u32 cap) {
    u32 off = 0;
    int n;
    if (c->has_root && path_under(abs, c->root, &off))
        n = abs[off] ? snprintf(out, cap, "%s\\%s", ROOT_TOKEN, abs + off) : snprintf(out, cap, "%s", ROOT_TOKEN);
    else
        n = snprintf(out, cap, "%s", abs);
    return n >= 0 && (u32)n < cap;
}

bool write_file_atomic(const char* path, const void* data, u32 len) {
    char err[256];
    return file_write_atomic_ex(path, data, len, ATOMIC_CREATE_DIRS, err, sizeof(err));
}

// ---- simpbuild serve (DESIGN.md §9.3) ---------------------------------------------------------------------------

// Dependencies of a matched manifest entry, absolute, into c->rec_deps.
void rec_deps_from_entry(Cc* c, const ManifestEntry& e) {
    char path[PATH_CAP];
    for (u32 i = 0; i < e.deps.count; i++) {
        if (!e.deps.data[i].path || !expand_dep(c, e.deps.data[i].path, path, sizeof(path))) continue;
        char* p = (char*)malloc(strlen(path) + 1);
        if (p && vec_push(&c->rec_deps, p)) strcpy(p, path);
        else free(p);
    }
}

// Dependencies from the depfile the compiler wrote, absolute, into c->rec_deps.
void rec_deps_from_depfile(Cc* c, const char* dep_abs) {
    Vec<char> text = {};
    Vec<char*> deps = {};
    if (file_read(dep_abs, &text) && depfile_parse(text.data, text.count, &deps)) {
        char abs[PATH_CAP];
        for (u32 i = 0; i < deps.count; i++) {
            path_absolute(deps.data[i], c->cwd, abs, sizeof(abs));
            char* p = abs[0] ? (char*)malloc(strlen(abs) + 1) : nullptr;
            if (p && vec_push(&c->rec_deps, p)) strcpy(p, abs);
            else free(p);
        }
    }
    str_list_free(&deps);
    vec_free(&text);
}

// Tells a running `simpbuild serve` about this compile (nothing when none runs).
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
    serve_record(c->store.dir, &r);
}

// ---- hit -------------------------------------------------------------------------------------------------------

// Every recorded dependency has its recorded identity now.
bool entry_matches(Cc* c, const ManifestEntry& e) {
    char path[PATH_CAP];
    for (u32 i = 0; i < e.deps.count; i++) {
        const DepRec& d = e.deps.data[i];
        if (!d.path || !expand_dep(c, d.path, path, sizeof(path))) return false;
        Digest id;
        u32 flags = 0;
        if (!file_identity(&c->ids, path, &id, &flags)) return false;
        if (!digest_eq(id, d.id)) return false;
    }
    return e.deps.count > 0;
}

// Gives the caller the cached result: the object is already in place (store_result_get created it with a fresh
// mtime); writes the depfile and replays the output. False = treat as a miss.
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
    if (ok && c->args.depfile[0]) {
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
             write_file_atomic(dep_abs, dep.data, dep.count);
    }
    if (ok && out.count) out_write(out.data, out.count);
    vec_free(&target_esc);
    vec_free(&out);
    vec_free(&dep);
    return ok;
}

bool try_hit(Cc* c) {
    Manifest m = {};
    bool hit = false;
    if (store_manifest_load(&c->store, c->key1, &m)) {
        for (u32 i = 0; i < m.entries.count && !hit; i++) {
            const ManifestEntry& e = m.entries.data[i];
            if (!entry_matches(c, e)) continue;
            Vec<char> text = {};
            char err[512] = "";
            if (store_result_get(&c->store, e.result, c->obj_abs, &text, err, sizeof(err))) {
                hit = replay(c, text);
                if (!hit) file_delete(c->obj_abs);
            } else if (err[0]) {
                log_event(c, EV_ERROR, err);
            }
            if (hit) rec_deps_from_entry(c, e);
            vec_free(&text);
        }
    }
    manifest_free(&m);
    return hit;
}

// ---- PCH (DESIGN.md §9.2) -------------------------------------------------------------------------------------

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

// /Yu: the digest in the .pch's sidecar ("<64hex> <pch_size> <pch_mtime>\n"). False (`why` set) when there is no
// usable one: the compile passes through.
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

// /Yc, after a successful compile: writes the sidecar (temp + rename) once the .pch exists, binding the key to the
// .pch's exact size and mtime. False (`why` set) when it couldn't (later /Yu compiles then pass through).
bool pch_key_write(Cc* c, const Digest& d, char* why, u32 cap) {
    u64 pch_mtime = 0, pch_size = 0, key_mtime = 0, key_size = 0;
    if (!file_stat(c->pch_abs, &pch_mtime, &pch_size)) return why_false(why, cap, "/Yc: no PCH written");
    char hex[65];
    digest_hex(d, hex);
    char text[128];
    int n = snprintf(text, sizeof(text), "%s %llu %llu\n", hex, (unsigned long long)pch_size,
                     (unsigned long long)pch_mtime);
    if (n < 0 || (u32)n >= sizeof(text)) return why_false(why, cap, "/Yc: PCH key format error");
    if (!write_file_atomic(c->pch_key, text, (u32)n)) return why_false(why, cap, "/Yc: can't write %s", c->pch_key);
    if (!file_stat(c->pch_key, &key_mtime, &key_size) || key_mtime < pch_mtime) {
        file_delete(c->pch_key);
        return why_false(why, cap, "/Yc: PCH key older than the PCH");
    }
    return true;
}

// --prewarm: a manifest entry matches now and its object is still in the cache.
bool key_hits(Cc* c) {
    Manifest m = {};
    bool hit = false;
    if (store_manifest_load(&c->store, c->key1, &m)) {
        for (u32 i = 0; i < m.entries.count && !hit; i++) {
            const ManifestEntry& e = m.entries.data[i];
            if (!entry_matches(c, e)) continue;
            char hex[65], sub[160], obj[PATH_CAP];
            digest_hex(e.result, hex);
            snprintf(sub, sizeof(sub), "r\\%.2s\\%s.obj", hex, hex);
            store_path(&c->store, obj, sizeof(obj), sub);
            hit = obj[0] && path_is_file(obj);
        }
    }
    manifest_free(&m);
    return hit;
}

// ---- miss ------------------------------------------------------------------------------------------------------

// After a successful compile: identities of every dependency, then the result + manifest entry. Returns false with
// `why` set when the result must not be stored (EV_NOSTORE), true when stored or a store error was logged.
bool store_result(Cc* c, const RunResult& rr, const char* dep_abs, char* why, u32 cap) {
    if (c->src_flags & ID_TIME_MACRO) return why_false(why, cap, "__DATE__/__TIME__ in the source");
    if (c->args.has_time_macro_define) return why_false(why, cap, "__DATE__/__TIME__ in -D define");
    if (c->src_flags & ID_TOO_NEW) return why_false(why, cap, "source modified as the compile started");
    Vec<char> dtext = {};
    if (!file_read(dep_abs, &dtext)) return why_false(why, cap, "depfile not written");
    Vec<char*> deps = {};
    bool parsed = depfile_parse(dtext.data, dtext.count, &deps);
    vec_free(&dtext);
    if (!parsed || deps.count == 0) {
        str_list_free(&deps);
        return why_false(why, cap, "depfile unreadable");
    }

    ManifestEntry e = {};
    Vec<char> dep_lines = {};
    bool ok = true;
    char abs[PATH_CAP], rec[PATH_CAP];
    for (u32 i = 0; i < deps.count && ok; i++) {
        path_absolute(deps.data[i], c->cwd, abs, sizeof(abs));
        Digest id;
        u32 flags = 0;
        if (!abs[0] || !file_identity(&c->ids, abs, &id, &flags)) {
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
    str_list_free(&deps);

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
        } else if (!store_result_put(&c->store, e.result, c->obj_abs, blob.data, blob.count, err, sizeof(err))) {
            log_event(c, EV_ERROR, err[0] ? err : "store_result_put failed");
        } else if (!store_manifest_add(&c->store, c->key1, e)) {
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

// Compiles with the remap flags and a depfile, stores the result when it may. False = couldn't run the compiler
// (the caller falls back to the command as given).
bool compile(Cc* c, i32* exit_code, char* why, u32 cap) {
    char prewarm_dir[PATH_CAP] = "";
    if (c->prewarm) {
        store_path(&c->store, prewarm_dir, sizeof(prewarm_dir), "tmp");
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
    }

    // --prewarm: the object goes to a temp file in <store.dir>\tmp but names the caller's path (S_OBJNAME),
    // as a normal compile would.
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
    bool started = run_capture(cmdline.data, nullptr, &rr, err, sizeof(err));
    slot_release(&slot);
    vec_free(&cmdline);
    if (!started) {
        run_result_free(&rr);
        if (temp_dep) file_delete(dep_abs);
        if (obj_tmp[0]) file_delete(obj_tmp);
        return fail(c, why, cap, "can't start the compiler: %s", err);
    }

    *exit_code = rr.exit_code;
    if (c->prewarm) str_copy(c->obj_abs, sizeof(c->obj_abs), obj_tmp);    // what store_result stores
    if (rr.exit_code != 0) {
        log_event(c, c->prewarm ? EV_PREWARM : c->args.pch == PCH_CREATE ? EV_PASSTHROUGH : EV_MISS, "failed");
    } else {
        char nostore[PATH_CAP + 64] = "";
        if (store_result(c, rr, dep_abs, nostore, sizeof(nostore))) {
            if (c->args.pch == PCH_CREATE) {
                log_event(c, EV_PASSTHROUGH, "/Yc: PCH key written");
            } else {
                log_event(c, c->prewarm ? EV_PREWARM : EV_MISS, c->args.argv.data[c->args.src_index]);
                store_maybe_trim(&c->store);
            }
        } else {
            log_event(c, c->prewarm ? EV_PREWARM : EV_NOSTORE, nostore);
        }
        if (!c->prewarm) rec_deps_from_depfile(c, dep_abs);
    }
    if (rr.output.count && !c->prewarm) out_write(rr.output.data, rr.output.count);
    if (temp_dep) file_delete(dep_abs);
    if (obj_tmp[0]) file_delete(obj_tmp);
    run_result_free(&rr);
    return true;
}

// ---- the cached path -------------------------------------------------------------------------------------------

// True when handled here (hit, or the compile ran: *exit_code set). False = run the command as given; `why` says
// why (already logged as EV_ERROR for internal failures).
bool cc_cached(Cc* c, i32* exit_code, char* why, u32 cap) {
    char err[512] = "";
    if (c->prewarm &&
        (!is_clang_cl_basename(c->argv[0]) || path_is_network(c->argv[0]) || path_is_device(c->argv[0])))
        return why_false(why, cap, "prewarm: refusing non-compiler %s", c->argv[0]);
    if (!cwd_get(c->cwd, sizeof(c->cwd))) return why_false(why, cap, "can't read the cwd");
    c->store_ok = store_open(&c->store, nullptr, err, sizeof(err));
    if (!c->store_ok) return why_false(why, cap, "cache: %s", err);
    if (!check_passthrough_env(why, cap)) return false;
    c->args_ok = true;
    if (!cc_parse(&c->args, c->argc, c->argv, c->cwd, err, sizeof(err)))
        return why_false(why, cap, "response file: %s", err);
    const bool pch_create = c->args.pch == PCH_CREATE;     // compiled under our flags, never cached (§9.2)
    if ((!c->args.cacheable && !pch_create) || c->args.src_index < 0 ||
        (u32)c->args.src_index >= c->args.argv.count)
        return why_false(why, cap, "%s", c->args.why[0] ? c->args.why : "not cacheable");
    // /Yc rewrites the .pch and its key in the build dir: never from a prewarm (it only ever fills the cache).
    if (pch_create && c->prewarm) return why_false(why, cap, "prewarm: /Yc writes build outputs");
    if (c->args.pch != PCH_NONE) {
        path_absolute(c->args.pch_path, c->cwd, c->pch_abs, sizeof(c->pch_abs));
        int n = snprintf(c->pch_key, sizeof(c->pch_key), "%s.sbkey", c->pch_abs);
        if (!c->pch_abs[0] || n < 0 || (u32)n >= sizeof(c->pch_key))
            return why_false(why, cap, "PCH path: %s", c->args.pch_path);
        // A new .pch is coming: its old key must not survive a failed /Yc (it's rewritten after success).
        if (pch_create) file_delete(c->pch_key);
    }
    const char* src = c->args.argv.data[c->args.src_index];     // expanded argv (response files inlined)

    // Root (DESIGN.md §2) and its spelling in this command (§3: the prefix map must match the command's paths).
    if (!(cmd_env("SIMPBUILD_REMAP", err, sizeof(err)) && strcmp(err, "0") == 0))
        c->has_root = root_detect(c->root_opt, c->cwd, c->root, sizeof(c->root));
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

    if (!find_program(c->argv[0], c->compiler, sizeof(c->compiler)))
        return fail(c, why, cap, "compiler not found: %s", c->argv[0]);
    if (c->prewarm &&
        (!is_clang_cl_basename(c->compiler) || path_is_network(c->compiler) || path_is_device(c->compiler)))
        return why_false(why, cap, "prewarm: refusing compiler path %s", c->compiler);
    if (!toolchain_fingerprint(c->store.dir, c->compiler, &c->toolchain, err, sizeof(err)))
        return fail(c, why, cap, "toolchain fingerprint: %s", err);

    // Files written after the compile started are "too new" (DESIGN.md §2). 100 ms of margin: NTFS stamps writes
    // with the clock tick (~16 ms), so a write after the start can look up to one tick older than it.
    id_init(&c->ids, c->has_root ? c->root : nullptr, now_filetime() - FILETIME_PER_SEC / 10);
    c->ids_ok = true;
    path_absolute(src, c->cwd, c->src_abs, sizeof(c->src_abs));
    if (!c->src_abs[0] || !file_identity_content(&c->ids, c->src_abs, &c->src_id, &c->src_flags))
        return why_false(why, cap, "source not readable: %s", src);

    // Object: relative to the cwd when it's under it (an absolute /Fo lands in S_OBJNAME, DESIGN.md §3).
    u32 off = 0;
    if (path_is_absolute(c->args.obj) && path_under(c->args.obj, c->cwd, &off) && c->args.obj[off])
        str_copy(c->obj_run, sizeof(c->obj_run), c->args.obj + off);
    else
        str_copy(c->obj_run, sizeof(c->obj_run), c->args.obj);
    path_absolute(c->args.obj, c->cwd, c->obj_abs, sizeof(c->obj_abs));
    if (!c->obj_run[0] || !c->obj_abs[0]) return fail(c, why, cap, "object path: %s", c->args.obj);

    // key1 (DESIGN.md §2).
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
    // The object path passed to /Fo: written verbatim into the object (S_OBJNAME, DESIGN.md §9.1).
    hasher_str(&h, c->obj_run);
    if (c->args.pch == PCH_USE) {       // what the PCH was built from (§9.2)
        Digest pch;
        if (!pch_key_read(c, &pch, why, cap)) return false;
        hasher_str(&h, "pch");
        hasher_digest(&h, pch);
    }
    for (const char* name : KEY_ENV) hash_env(&h, name);
    c->key1 = hasher_end(&h);
    if (digest_is_zero(c->key1)) return fail(c, why, cap, "hash failed");
    if (pch_create) return compile(c, exit_code, why, cap);

    const bool has_time_macro = (c->src_flags & ID_TIME_MACRO) != 0 || c->args.has_time_macro_define;
    if (c->prewarm) {
        if (!has_time_macro && key_hits(c)) {
            *exit_code = 0;
            return true;
        }
        return compile(c, exit_code, why, cap);
    }
    if (!has_time_macro && try_hit(c)) {
        log_event(c, EV_HIT, src);
        *exit_code = 0;
        return true;
    }
    return compile(c, exit_code, why, cap);
}

}   // namespace

// The command as given, under a job slot (DESIGN.md §2 passthrough). store may be null (no log).
static int run_passthrough(Store* store, const char* cmdline, u64 t0, const char* why) {
    Slot slot = {};
    slot_acquire(&slot);
    i32 code = 1;
    char err[512] = "";
    bool ok = run_inherit(cmdline, nullptr, &code, err, sizeof(err));
    slot_release(&slot);
    if (!ok) {
        err_printf("simpbuild: can't run the compiler: %s\n", err);
        code = 1;
    }
    if (store) {
        u64 d = now_ms() - t0;
        store_log(store, ok ? EV_PASSTHROUGH : EV_ERROR, d > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)d,
                  ok ? why : err);
    }
    return code;
}

int cmd_cc(int argc, char** argv) {
    Cc* c = (Cc*)calloc(1, sizeof(Cc));
    if (!c) return 2;
    c->t0 = now_ms();
    int i = 0;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else if (strncmp(argv[i], "--root=", 7) == 0)
            c->root_opt = argv[i] + 7;
        else if (strcmp(argv[i], "--prewarm") == 0)
            c->prewarm = true;
        else
            break;
    }
    if (i >= argc) {
        err_printf("usage: simpbuild cc [--root=<dir>] [--prewarm] [--] <compiler> <args...>\n");
        free(c);
        return 2;
    }
    c->argc = argc - i;
    c->argv = argv + i;
    cmd_command_tail(argc, argv, i, &c->raw);
    if (!c->raw.data) {
        free(c);
        return 2;
    }

    int code;
    if (c->prewarm) {
        // Only ever stores a result: not cacheable / internal failure / disabled = nothing to do.
        i32 ec = 0;
        char why[PATH_CAP + 64] = "";
        code = !cmd_env_flag("SIMPBUILD_DISABLE") && cc_cached(c, &ec, why, sizeof(why)) ? ec : 0;
    } else if (cmd_env_flag("SIMPBUILD_DISABLE")) {
        code = 1;
        char err[512] = "";
        i32 ec = 1;
        if (run_inherit(c->raw.data, nullptr, &ec, err, sizeof(err)))
            code = ec;
        else
            err_printf("simpbuild: can't run the compiler: %s\n", err);
    } else {
        i32 ec = 0;
        char why[PATH_CAP + 64] = "";
        if (cc_cached(c, &ec, why, sizeof(why))) {
            code = ec;
            if (ec == 0 && c->args.pch != PCH_CREATE) send_record(c);     // nothing to prewarm for a /Yc
        } else
            code = run_passthrough(c->store_ok ? &c->store : nullptr, c->raw.data, c->t0, why);
    }

    str_list_free(&c->rec_deps);
    if (c->ids_ok) id_free(&c->ids);
    if (c->args_ok) cc_free(&c->args);
    vec_free(&c->raw);
    free(c);
    return code;
}

}   // namespace sb
