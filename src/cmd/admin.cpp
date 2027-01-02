// Admin commands: stats, clear, trim, config.
#include "cmd/cmd.h"
#include "cmd/cmd_util.h"
#include "cache/store.h"
#include "os/disk.h"
#include "os/os.h"
#include "zc/str.h"
#include <stdarg.h>
#include <stdio.h>

namespace sb {

#ifdef _WIN32
#define CLONE_FILE_SYSTEM "ReFS"
static const char COMPILER[] = "clang-cl";
#else
#define CLONE_FILE_SYSTEM "Btrfs, XFS..."
static const char COMPILER[] = "clang++";
#endif

static PRINTF_FMT(1, 2) void out_printf(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    out_write(buf, (u32)n);
}

static bool open_store(Store* s) {
    char err[512];
    if (store_open(s, nullptr, err, sizeof(err))) return true;
    err_printf("simpbuild: cache: %s\n", err);
    return false;
}

static bool no_args(const char* cmd, int argc) {
    if (argc == 0) return true;
    err_printf("usage: simpbuild %s\n", cmd);
    return false;
}

static void format_duration(u64 ms, char* out, u32 cap) {
    if (ms < 1000)
        snprintf(out, cap, "%llu ms", (unsigned long long)ms);
    else if (ms < 120000)
        snprintf(out, cap, "%.1f s", (double)ms / 1000.0);
    else if (ms < 2ull * 3600 * 1000)
        snprintf(out, cap, "%.1f min", (double)ms / 60000.0);
    else
        snprintf(out, cap, "%.1f h", (double)ms / 3600000.0);
}

int cmd_stats(int argc, char** argv) {
    if (!no_args("stats", argc)) return 2;
    Store s;
    if (!open_store(&s)) return 1;
    Stats st = {};
    if (!store_stats(&s, &st)) {
        err_printf("simpbuild: can't read the cache statistics in %s\n", s.dir);
        return 1;
    }
    char a[64], b[64], t[64];
    format_size(st.total_bytes, a, sizeof(a));
    format_size(s.max_bytes, b, sizeof(b));
    out_printf("cache dir        %s\n", s.dir);
    out_printf("size             %s of %s (%.0f %%)\n", a, b,
               s.max_bytes ? 100.0 * (double)st.total_bytes / (double)s.max_bytes : 0.0);
    format_size(st.object_bytes, a, sizeof(a));
    out_printf("objects          %llu (%s)\n", (unsigned long long)st.objects, a);
    if (s.blobs) {
        format_size(st.linked_bytes, a, sizeof(a));
        out_printf("in worktrees     %llu (%s, not counted in the size)\n", (unsigned long long)st.linked, a);
    }
    out_printf("manifests        %llu\n", (unsigned long long)st.manifests);

    u64 hits = st.count[EV_HIT], misses = st.count[EV_MISS], nostore = st.count[EV_NOSTORE];
    u64 compiles = hits + misses + nostore;
    out_printf("hits             %llu", (unsigned long long)hits);
    if (compiles) out_printf("  (hit rate %.1f %%)", 100.0 * (double)hits / (double)compiles);
    out_printf("\n");
    out_printf("misses           %llu\n", (unsigned long long)misses);
    out_printf("not stored       %llu\n", (unsigned long long)nostore);
    out_printf("passthrough      %llu\n", (unsigned long long)st.count[EV_PASSTHROUGH]);
    out_printf("errors           %llu\n", (unsigned long long)st.count[EV_ERROR]);
    out_printf("runs             %llu\n", (unsigned long long)st.count[EV_RUN]);

    u64 avg_hit = hits ? st.ms[EV_HIT] / hits : 0;
    u64 miss_n = misses + nostore;
    u64 avg_miss = miss_n ? (st.ms[EV_MISS] + st.ms[EV_NOSTORE]) / miss_n : 0;
    if (hits) {
        format_duration(avg_hit, a, sizeof(a));
        out_printf("average hit      %s\n", a);
    }
    if (miss_n) {
        format_duration(avg_miss, a, sizeof(a));
        out_printf("average miss     %s\n", a);
    }
    if (hits && miss_n) {
        format_duration(hits * avg_miss, t, sizeof(t));
        out_printf("time saved       ~%s (hits x average miss)\n", t);
    }
    if (st.since_unix_ms) {
        format_local_time(st.since_unix_ms, a, sizeof(a));
        out_printf("since            %s\n", a);
    }
    return 0;
}

int cmd_clear(int argc, char** argv) {
    if (!no_args("clear", argc)) return 2;
    Store s;
    if (!open_store(&s)) return 1;
    char err[512];
    if (!store_clear(&s, err, sizeof(err))) {
        err_printf("simpbuild: clear: %s\n", err);
        return 1;
    }
    out_printf("cleared %s\n", s.dir);
    return 0;
}

int cmd_trim(int argc, char** argv) {
    const char* size = nullptr;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--max-size") == 0 && i + 1 < argc) {
            size = argv[++i];
        } else if (strncmp(argv[i], "--max-size=", 11) == 0) {
            size = argv[i] + 11;
        } else {
            err_printf("usage: simpbuild trim [--max-size <size>]   (size: 20G, 512M, ...)\n");
            return 2;
        }
    }
    Store s;
    if (!open_store(&s)) return 1;
    u64 target = s.max_bytes;
    if (size && !parse_size(size, &target)) {
        err_printf("simpbuild: trim: bad size '%s' (examples: 20G, 512M, 64K)\n", size);
        return 2;
    }
    if (store_has_old(&s)) out_printf("converting the objects of an older version, this can take a minute or two\n");
    store_convert(&s);
    u32 packed = 0;
    const u64 saved = store_pack_idle(&s, &packed);
    if (packed) {
        char sv[64];
        format_size(saved, sv, sizeof(sv));
        out_printf("compressed %u idle objects: saved %s\n", packed, sv);
    }
    u64 freed = store_trim(&s, target);
    char a[64], b[64];
    format_size(freed, a, sizeof(a));
    format_size(target, b, sizeof(b));
    out_printf("trimmed %s to <= %s: freed %s\n", s.dir, b, a);
    return 0;
}

int cmd_config(int argc, char** argv) {
    if (!no_args("config", argc)) return 2;
    Store s;
    if (!open_store(&s)) return 1;
    char a[64], csz[64];
    format_size(s.max_bytes, a, sizeof(a));
    out_printf("cache dir        %s\n", s.dir);
    out_printf("max size         %s\n", a);
    out_printf("hard links       %s\n", s.blobs ? "on" : DISK_CAN_LINK ? "off (SIMPBUILD_LINKS=0)" : "off (Linux only)");
    if (s.clone_cluster > 0) {
        format_size(s.clone_cluster, csz, sizeof(csz));
        out_printf("block clone      " CLONE_FILE_SYSTEM " (%s clusters)\n", csz);
    } else if (cmd_env("SIMPBUILD_CLONE", csz, sizeof(csz)) && strcmp(csz, "0") == 0) {
        out_printf("block clone      off (SIMPBUILD_CLONE=0)\n");
    } else {
        out_printf("block clone      off (not " CLONE_FILE_SYSTEM ")\n");
    }
    out_printf("job slots        %u\n", slots_count());

    char cwd[PATH_CAP], root[PATH_CAP];
    if (!cwd_get(cwd, sizeof(cwd))) cwd[0] = 0;
    if (cmd_env("SIMPBUILD_REMAP", a, sizeof(a)) && strcmp(a, "0") == 0)
        out_printf("root             (remap off: SIMPBUILD_REMAP=0)\n");
    else if (cwd[0] && root_detect(nullptr, cwd, root, sizeof(root)))
        out_printf("root             %s\n", root);
    else
        out_printf("root             (none for %s)\n", cwd);
    if (cmd_env_flag("SIMPBUILD_DISABLE")) out_printf("disabled         SIMPBUILD_DISABLE is set\n");

    char cc[PATH_CAP];
    if (!find_program(COMPILER, cc, sizeof(cc))) {
        out_printf("%-16s not found on PATH\n", COMPILER);
        return 0;
    }
    out_printf("%-16s %s\n", COMPILER, cc);
    Digest fp;
    char err[512];
    ToolchainSpec spec = {};
    spec.gnu = strcmp(COMPILER, "clang-cl") != 0;
    spec.lang = 1;
    if (toolchain_fingerprint_ex(s.dir, cc, spec.gnu ? &spec : nullptr, &fp, err, sizeof(err))) {
        char hex[65];
        digest_hex(fp, hex);
        out_printf("toolchain        %s\n", hex);
    } else {
        out_printf("toolchain        (failed: %s)\n", err);
    }
    return 0;
}

}   // namespace sb
