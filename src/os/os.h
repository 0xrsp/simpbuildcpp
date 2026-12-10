#pragma once
// OS-facing pieces: worktree root, file identity, toolchain fingerprint, job slots, running processes.
#include "sb/base.h"
#include "zc/hashmap.h"
#include "zc/strpool.h"

namespace sb {

// ---- paths / root ------------------------------------------------------------------------------------------------
bool cwd_get(char* out, u32 cap);
// GetFullPathNameW (relative to the process cwd) + GetLongPathNameW (8.3 names expanded) + path_normalize.
// False when the path doesn't exist.
bool path_long(const char* in, char* out, u32 cap);
// Absolute form of `path` (relative ones joined to `base`), normalized; doesn't touch the disk.
void path_absolute(const char* path, const char* base, char* out, u32 cap);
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
    void* lock;                 // SRWLOCK (zero-initialized = SRWLOCK_INIT): safe across worker threads
    HashMap memo;               // hash64 of the lower-cased normalized path -> index into ids / flags
    Vec<Digest> ids;
    Vec<u32> flags;             // ID_CONTENT | ID_TIME_MACRO (+ internal torn flag)
    Vec<u64> mtimes;            // FILETIME observed when identified (evaluated against not_after)
    Vec<u8> ok;
    Vec<u8> valid;              // 1 = live memo entry, 0 = invalidated (re-stat/re-hash on next lookup)
    StrPool paths;              // the lower-cased paths (a hash64 collision must never return another file's id)
    Vec<u32> path_off;          // per entry: offset in paths
};
void id_init(IdCtx* c, const char* root, u64 not_after);
void id_free(IdCtx* c);
// Invalidates cached identities for `path` or everything under `dir` (when a build step writes outputs).
void id_invalidate(IdCtx* c, const char* path);
void id_invalidate_under(IdCtx* c, const char* dir);
// Identity of an absolute, normalized path. Under root: SHA-256 of "c" + content (and the ID_TIME_MACRO scan);
// elsewhere SHA-256 of "s" + lower-cased path + size + last-write time. Memoized and thread-safe. False when the file
// doesn't exist / can't be read.
bool file_identity(IdCtx* c, const char* path, Digest* out, u32* flags);
// Always uses content hashing + time-macro scanning (used for the primary source file even when SIMPBUILD_REMAP=0).
bool file_identity_content(IdCtx* c, const char* path, Digest* out, u32* flags);
// Like file_identity / file_identity_content, but checks ID_TOO_NEW against an explicit per-compile `not_after`.
bool file_identity_at(IdCtx* c, const char* path, bool force_content, u64 not_after, Digest* out, u32* flags);

// ---- toolchain -----------------------------------------------------------------------------------------------
// A bare name ("clang-cl") is searched on PATH (".exe" added when there is no extension); a path is made absolute
// (path_long). False when not found.
bool find_program(const char* name, char* out, u32 cap);
// DESIGN.md §5. compiler: absolute path. The fingerprint is cached in <store_dir>\tc\<H(compiler path, size, mtime,
// env, spec)> (text: digest line, then "<mtime> <dir>" lines for the parents and grandparents of the reported include
// dirs: a new SDK / MSVC version appears next to the used one) and recomputed when one of those mtimes changed.
// For clang-cl (gnu == false): "<compiler> -### /c /TP NUL".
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

// ---- job slots (DESIGN.md §6) ------------------------------------------------------------------------------------
struct Slot {
    void* h;                    // the owned mutex; null = none held
};
u32 slots_count();              // env SIMPBUILD_JOBS (1..64) else max(1, logical processor count - 2) (capped at 64)
// Waits for any of the slots_count() mutexes Local\<prefix>-<i>, prefix = env SIMPBUILD_SLOT_NAME else
// "simpbuild-slot" (WAIT_ABANDONED counts as acquired).
// timeout_ms = 0xFFFFFFFF waits forever. False on timeout or a system error (the caller then runs without a slot).
bool slot_acquire(Slot* s, u32 timeout_ms = 0xFFFFFFFFu);
// Safe on a slot not held. Call it on the thread that acquired the slot (mutex ownership is per thread; another
// thread acquiring again while one holds a slot gets that same mutex recursively).
void slot_release(Slot* s);

// ---- processes ---------------------------------------------------------------------------------------------------
struct RunResult {
    i32 exit_code;
    Vec<char> output;           // stdout and stderr merged in the order written, NUL-terminated
};
// Runs a full command line (argv[0] included, Windows quoting) in cwd (null = ours) and captures all output (no size
// cap). No console window. False when it couldn't start (err filled).
bool run_capture(const char* cmdline, const char* cwd, RunResult* r, char* err, u32 cap);
// Runs with our stdin / stdout / stderr handles inherited (no capture) and waits. False when it couldn't start.
bool run_inherit(const char* cmdline, const char* cwd, i32* exit_code, char* err, u32 cap);
void run_result_free(RunResult* r);
// A started child (the build executor runs many at once): stdout + stderr merged into one pipe, stdin NUL, our
// console shared (as run_capture). Read `out` to EOF (on any thread; EOF = every holder of the write end exited),
// wait on `process`, then run_spawned_close.
struct Spawned {
    void* process;              // HANDLE, signaled when the child exits
    void* out;                  // HANDLE, read end of the output pipe
};
bool run_spawn(const char* cmdline, const char* cwd, Spawned* s, char* err, u32 cap);
void run_spawned_close(Spawned* s);     // closes both handles (safe on a zeroed one)
// Windows-quoted command line from an argv (round-trips through CommandLineToArgvW).
void cmdline_from_argv(Vec<char>* out, int argc, const char* const* argv);

// A path for a temp file in dir: dir\<prefix>.<pid>.<rand16>.tmp (not created).
void temp_path(char* out, u32 cap, const char* dir, const char* prefix);
// Reads a whole file (NUL-terminated, count excludes it). False when missing / unreadable / > max_bytes.
bool file_read(const char* path, Vec<char>* out);
bool file_read_capped(const char* path, u32 max_bytes, Vec<char>* out);
// Last-write time (FILETIME) and size. False when missing.
bool file_stat(const char* path, u64* mtime, u64* size);
// Owner-only SECURITY_DESCRIPTOR (D:P(A;;GA;;;<user SID>)) for named kernel objects (mutexes). Free with os_free_sd.
bool os_owner_sd(void** out_sd);
void os_free_sd(void* sd);
// Current user's SID string (e.g. "S-1-5-21-..."), UTF-8. False on failure.
bool os_user_sid(char* out, u32 cap);

}   // namespace sb
