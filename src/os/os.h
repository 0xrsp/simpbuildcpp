#pragma once
// OS-facing pieces: worktree root, file identity, toolchain fingerprint, job slots, running processes, the console.
// Files: os/disk.h, locks and threads: os/sync.h. Each has a Windows and a Linux side; nothing outside src/os calls the
// system itself.
#include "sb/base.h"
#include "os/sync.h"
#include "zc/hashmap.h"
#include "zc/strpool.h"

namespace sb {

// ---- paths / root ------------------------------------------------------------------------------------------------
bool cwd_get(char* out, u32 cap);
// The path made absolute (relative to the process cwd) and normalized; it needn't exist.
bool path_full(const char* in, char* out, u32 cap);
// path_full + 8.3 names expanded (Windows). False when the path doesn't exist.
bool path_long(const char* in, char* out, u32 cap);
// path_long with every symlink resolved (Linux; on Windows just path_long).
bool path_real(const char* in, char* out, u32 cap);
// Absolute form of `path` (relative ones joined to `base`), normalized; doesn't touch the disk.
void path_absolute(const char* path, const char* base, char* out, u32 cap);
// path_absolute for a path a compiler wrote into a depfile. On Linux ".." after a symlink leads somewhere else than the
// text says: when the two differ, out is the real path and *through_link is set (who stores the path would miss the
// link being changed). out = "" when it doesn't fit.
void path_dep(const char* path, const char* base, char* out, u32 cap, bool* through_link);
// Full path of the running program.
bool exe_path(char* out, u32 cap);
// Worktree root (DESIGN.md §2): explicit_root (may be null / "") else env SIMPBUILD_ROOT else the nearest ancestor of
// cwd (cwd itself included) containing ".git" (directory or file). Result through path_long. False when none.
bool root_detect(const char* explicit_root, const char* cwd, char* out, u32 cap);

// ---- file identity -----------------------------------------------------------------------------------------------
enum IdFlags : u32 {
    ID_CONTENT = 1,             // identity is a content hash (file under root); else H(path, size, mtime)
    ID_TIME_MACRO = 2,          // content under root mentions __DATE__ / __TIME__ / __TIMESTAMP__
    ID_TOO_NEW = 4,             // last-write time >= not_after (being edited: don't store results built from it)
};
struct IdCtx {
    const char* root;           // may be null: every file is identified by path / size / mtime
    u64 not_after;              // FILETIME (now_filetime() - 100 ms at compile start); 0 = no check
    RwLock lock;                // safe across worker threads
    HashMap memo;               // hash64 of the case-folded (path_fold) normalized path -> index into ids / flags
    Vec<Digest> ids;
    Vec<u32> flags;             // ID_CONTENT | ID_TIME_MACRO (+ internal torn flag)
    Vec<u64> mtimes;            // FILETIME observed when identified (evaluated against not_after)
    Vec<u8> ok;
    Vec<u8> valid;              // 1 = live memo entry, 0 = invalidated (re-stat/re-hash on next lookup)
    StrPool paths;              // the folded paths (a hash64 collision must never return another file's id)
    Vec<u32> path_off;          // per entry: offset in paths
};
void id_init(IdCtx* c, const char* root, u64 not_after);
void id_free(IdCtx* c);
// Invalidates cached identities for `path` or everything under `dir` (when a build step writes outputs).
void id_invalidate(IdCtx* c, const char* path);
void id_invalidate_under(IdCtx* c, const char* dir);
// Identity of an absolute, normalized path. Under root: SHA-256 of "c" + content (and the ID_TIME_MACRO scan);
// elsewhere SHA-256 of "s" + folded path + size + last-write time (Linux: + inode change time). Memoized and thread-safe. False when the file
// doesn't exist / can't be read.
bool file_identity(IdCtx* c, const char* path, Digest* out, u32* flags);
// Always uses content hashing + time-macro scanning (used for the primary source file even when SIMPBUILD_REMAP=0).
bool file_identity_content(IdCtx* c, const char* path, Digest* out, u32* flags);
// Like file_identity / file_identity_content, but checks ID_TOO_NEW against an explicit per-compile `not_after`.
bool file_identity_at(IdCtx* c, const char* path, bool force_content, u64 not_after, Digest* out, u32* flags);

// ---- toolchain -----------------------------------------------------------------------------------------------
// A bare name ("clang-cl") is searched on PATH (".exe" added when there is no extension, on Windows); a path is made
// absolute (path_long). Never in the current directory, never a script. False when not found.
bool find_program(const char* name, char* out, u32 cap);
// DESIGN.md §5. compiler: absolute path. The fingerprint is cached in <store_dir>\tc\<H(compiler path, size, mtime,
// env, spec; on Linux also the shared libraries the compiler is made of)> (text: digest line, then "<mtime> <dir>" lines for the parents and grandparents of the reported include
// dirs: a new SDK / MSVC version appears next to the used one) and recomputed when one of those mtimes changed.
// For clang-cl (gnu == false): "<compiler> -### /c /TP NUL" (/dev/null on Linux).
// For GNU-driver clang/clang++ (gnu == true): "<compiler> -### [--target=...] [--sysroot=...] [-stdlib=...]
// [--gcc-toolchain=...] -x <c|c++> -c NUL".
// Parses "-internal-isystem" / "-internal-externc-isystem" (+ -triple, -resource-dir, -isysroot,
// -fms-compatibility-version) from stderr. g_tc_runs (toolchain.cpp) counts the runs.
struct ToolchainSpec {
    bool gnu;                   // false = clang-cl; true = GNU-driver clang / clang++
    u8 lang;                    // 0 = C, 1 = C++ (used when gnu == true)
    const char* target;         // optional --target value
    const char* sysroot;        // optional --sysroot / -isysroot value
    const char* stdlib;         // optional -stdlib value
    const char* gcc_toolchain;  // optional --gcc-toolchain value
};
bool toolchain_fingerprint(const char* store_dir, const char* compiler, Digest* out, char* err, u32 cap);
bool toolchain_fingerprint_ex(const char* store_dir, const char* compiler, const ToolchainSpec* spec, Digest* out,
                              char* err, u32 cap);

#ifdef __APPLE__
// ---- Xcode (DESIGN.md §14) ----------------------------------------------------------------------------------------
// A tool ("clang", "libtool") of the Xcode or Command Line Tools in use: $DEVELOPER_DIR, else what xcode-select chose.
// False when there is none, and when $TOOLCHAINS picks another toolchain: only xcrun knows which.
bool xcode_tool(const char* name, char* out, u32 cap);
// `path` is one of the stand-ins in /usr/bin, which start xcode_tool's.
bool xcode_is_shim(const char* path);
// The macOS SDK in use, links resolved: $SDKROOT when that is a path, else the one of the same Xcode.
bool xcode_sdk(char* out, u32 cap);
#endif

// ---- job slots (DESIGN.md §6) ------------------------------------------------------------------------------------
struct Slot {
    void* h;                    // the owned mutex / locked file; null = none held
};
u32 slots_count();              // env SIMPBUILD_JOBS (1..64) else max(1, logical processor count - 2) (capped at 64)
// Waits for any of the slots_count() mutexes Local\<prefix>-<i>, prefix = env SIMPBUILD_SLOT_NAME else
// "simpbuild-slot" (WAIT_ABANDONED counts as acquired). Linux: flock on <runtime dir>/<prefix>-<i>.lock, all tried in
// turn until one is free.
// timeout_ms = 0xFFFFFFFF waits forever. False on timeout or a system error (the caller then runs without a slot).
bool slot_acquire(Slot* s, u32 timeout_ms = 0xFFFFFFFFu);
// Safe on a slot not held. Call it on the thread that acquired the slot (mutex ownership is per thread on Windows; a
// thread acquiring again while it holds a slot gets that same mutex recursively).
void slot_release(Slot* s);

// ---- processes ---------------------------------------------------------------------------------------------------
struct RunResult {
    i32 exit_code;
    Vec<char> output;           // stdout and stderr merged in the order written, NUL-terminated
};
// Runs a full command line (argv[0] included, Windows quoting on every system: cmdline_split) in cwd (null = ours) and
// captures all output (no size cap). No console window. False when it couldn't start (err filled). On Linux a child
// killed by a signal has exit code 128 + signal.
bool run_capture(const char* cmdline, const char* cwd, RunResult* r, char* err, u32 cap);
// Runs with our stdin / stdout / stderr handles inherited (no capture) and waits. False when it couldn't start.
bool run_inherit(const char* cmdline, const char* cwd, i32* exit_code, char* err, u32 cap);
void run_result_free(RunResult* r);
// A started child (the build executor runs many at once): stdout + stderr merged into one pipe, stdin NUL, our
// console shared (as run_capture). run_spawned_read to the end (on any thread; the end = every holder of the write end
// exited), run_spawned_wait, then run_spawned_close.
struct Spawned {
    void* process;              // HANDLE / pid; null once waited for (Linux)
    void* out;                  // HANDLE / descriptor + 1, read end of the output pipe
};
bool run_spawn(const char* cmdline, const char* cwd, Spawned* s, char* err, u32 cap);
u32 run_spawned_read(Spawned* s, void* buf, u32 n);     // 0 = the end
void run_spawned_stop_reading(Spawned* s);              // closes our end: a child still writing fails instead of waiting
i32 run_spawned_wait(Spawned* s);                       // waits for the child: its exit code
void run_spawned_close(Spawned* s);     // closes both handles (safe on a zeroed one)
// Windows-quoted command line from an argv (round-trips through cmdline_split).
void cmdline_from_argv(Vec<char>* out, int argc, const char* const* argv);
// Splits a command line as CommandLineToArgvW does (on Linux argv[0] too may have escapes, like the others). Appends
// malloc'd strings (free with vec_free after freeing each). False when there is nothing in it or out of memory.
bool cmdline_split(const char* cmdline, Vec<char*>* argv);
#ifdef _WIN32
// Our own arguments and the command line they come from, in UTF-8 and malloc'd (*cmdline may be null). Null, or what
// went wrong.
const char* args_get(int* argc, char*** argv, char** cmdline);
#endif

// ---- console -----------------------------------------------------------------------------------------------------
struct Console {
    bool on;                    // stdout is a console / terminal
    bool vt;                    // it understands escape sequences
    u32 width;                  // columns
    u32 mode;                   // Windows: the mode to restore
};
bool console_init(Console* c);          // c->on
void console_done(Console* c);          // restores what console_init changed
// "2026-12-05 14:03" (local time) from unix milliseconds.
void format_local_time(u64 unix_ms, char* out, u32 cap);
// fn runs (in a signal handler / on a system thread: set a flag, nothing more) on Ctrl-C instead of the end of the
// process; null = the default again. Running children get the Ctrl-C themselves.
void interrupt_catch(void (*fn)());

// ---- environment and small files ---------------------------------------------------------------------------------
// UTF-8 value of an environment variable. False when unset or (env_get) it doesn't fit in cap.
bool env_get(const char* name, char* out, u32 cap);
bool env_get_vec(const char* name, Vec<char>* out);     // replaces *out (NUL-terminated)
// The same telling "unset" (true, *is_set = false) from "can't be read" (false; also over 1 MiB).
bool env_read(const char* name, Vec<char>* out, bool* is_set);

// A path for a temp file in dir: dir\<prefix>.<pid>.<rand16>.tmp (not created).
void temp_path(char* out, u32 cap, const char* dir, const char* prefix);
// Reads a whole file (NUL-terminated, count excludes it). False when missing / unreadable / > max_bytes.
bool file_read(const char* path, Vec<char>* out);
bool file_read_capped(const char* path, u32 max_bytes, Vec<char>* out);
// Last-write time (FILETIME) and size. False when missing.
bool file_stat(const char* path, u64* mtime, u64* size);
#ifdef _WIN32
// Current user's SID string (e.g. "S-1-5-21-..."), UTF-8. False on failure.
bool os_user_sid(char* out, u32 cap);
#endif

}   // namespace sb
