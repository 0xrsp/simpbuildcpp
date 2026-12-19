#pragma once
// clang-cl command lines (DESIGN.md §4): parse + classify, key material, the command actually run, depfiles, and the
// shared cached-compile driver used by both `simpbuild cc` and `simpbuild build`.
#include "sb/base.h"
#include "cache/store.h"
#include "os/os.h"

namespace sb {

enum CcLang : u8 { LANG_C, LANG_CXX };
enum CcFlavor : u8 {
    CC_CL,                      // clang-cl (MSVC-style driver)
    CC_GNU,                     // clang / clang++ (GNU-style driver: Linux, or cross-compiling for it)
};
enum CcPch : u8 {
    PCH_NONE,
    PCH_CREATE,                 // /Yc[hdr] + /Fp (or GNU -x c++-header -o <pch>): not cacheable, but src_index /
                                // obj / depfile are filled like a cacheable command's (compiles and writes .sbkey)
    PCH_USE,                    // /Yu[hdr] + /Fp (or GNU -include-pch <pch>): cacheable (adds PCH key to key1)
};

struct CcArgs {
    Vec<char*> argv;            // expanded (response files inlined); argv[0] = the compiler as given. Owned (malloc).
    Vec<u8> skip;               // per argv index: 1 = output / dependency argument (see cc_hash_args, cc_run_cmdline)
    u8 flavor;                  // CcFlavor
    bool cacheable;
    char why[160];              // passthrough reason when !cacheable ("no -c", "/Y- (PCH)", "2 sources", ...)
    i32 src_index;              // argv index of the one source; -1 when !cacheable (unless PCH_CREATE)
    u8 lang;                    // CcLang: /Tc /TC -x c / .c = C; /Tp /TP -x c++ / anything else = C++
    char obj[PATH_CAP];         // object output as given: /Fo<x>, /Fo: <x>, -o <x>, else derived "<stem>.obj" / ".o";
                                // CL /Fo naming a directory (trailing separator) gets "<stem>.obj" appended
    char depfile[PATH_CAP];     // -MF value ("" = the caller asked for no depfile)
    char dep_target[PATH_CAP];  // -MT / -MQ value ("" = none given)
    bool dep_quote;             // true when -MQ was given (escape $, #, spaces in depfile target)
    bool show_includes;         // /showIncludes given (left in the run command; its output is replayed verbatim)
    bool has_time_macro_define; // a -D / /D define mentions __DATE__ / __TIME__ / __TIMESTAMP__
    u8 pch;                     // CcPch. /Yc /Yu /Fp or -include-pch stay in the run command and in the key
    char pch_path[PATH_CAP];    // PCH_CREATE / PCH_USE: the .pch path as named by the compiler
    char target[128];           // CC_GNU: --target / -target value (for toolchain fingerprint)
    char sysroot[PATH_CAP];     // CC_GNU: --sysroot / -isysroot value (for toolchain fingerprint)
    char stdlib[64];            // CC_GNU: -stdlib value (for toolchain fingerprint)
    char gcc_toolchain[PATH_CAP]; // CC_GNU: --gcc-toolchain / -gcc-toolchain value
};

// Parses argv[0..argc) (argv[0] = compiler). `@file` response files are expanded (path relative to cwd; UTF-8 or
// UTF-16 LE with BOM; Windows quoting rules, on Linux GNU ones for the GNU driver), recursively up to depth 8. Options may use '/' or '-'; clang driver
// options may come wrapped as /clang:<opt> or -clang:<opt> (e.g. "-clang:-MD", "-clang:-MF<file>",
// "-clang:-MT<target>"). Everything after "--" is an input. Fills `cacheable` / `why` per DESIGN.md §4, `pch` /
// `pch_path` per §9.2 (/Y-, /Yc or /Yu without /Fp, /Fp alone, both /Yc and /Yu: passthrough).
// Returns false only when a response file can't be read (err filled); everything else is a classification.
bool cc_parse(CcArgs* a, int argc, const char* const* argv, const char* cwd, char* err, u32 cap);
void cc_free(CcArgs* a);

// Adds the key material of the arguments to h: every argument except argv[0], the source, the "--" separator and
// the arguments marked in `skip` (object output, /Fd, -MD, -MF, -MT, -MQ and their separate values), in order,
// each one with `root` replaced by ROOT_TOKEN (text_replace_path). root may be null (nothing replaced).
void cc_hash_args(const CcArgs* a, const char* root, Hasher* h);

struct RunSpec {
    const char* obj;            // object path to write (/Fo<obj>)
    const char* depfile;        // always set: the caller's -MF path or a temp one
    const char* dep_target;     // -MT value
    const char* root;           // non-null: add the remap flags for this root (DESIGN.md §3)
    bool dep_quote;             // true: emit -clang:-MQ instead of -clang:-MT
};
// Appends the command line actually run (Windows quoting, zc/proc.h cmdline_arg) to *cmdline: argv[0] and every
// argument not marked in `skip`, in their order, except that these are inserted right before "--" (or before the
// source when there is no "--"):
//     /Fo<obj>  -clang:-MD  -clang:-MF<depfile>  -clang:-MT<dep_target>
//     [/Brepro  -clang:-ffile-prefix-map=<root>\=  -clang:-gno-codeview-command-line  -clang:-fdebug-compilation-dir=.]
// so the source stays last, as CMake / Ninja put it.
void cc_run_cmdline(const CcArgs* a, const RunSpec* rs, Vec<char>* cmdline);

// Parses a Make-style depfile as clang writes it ("target: dep dep \<newline> dep"; "\ " = space, "\#" = '#',
// "$$" = '$'; CRLF or LF; several rules allowed). Appends every dependency (not the targets) as a malloc'd string,
// in order, duplicates removed. False when the text isn't a depfile.
bool depfile_parse(const char* text, u32 len, Vec<char*>* deps);
// Escapes a path for a depfile (space -> "\ ", '#' -> "\#", '$' -> "$$"), appended to *out.
void depfile_escape(Vec<char>* out, const char* path);

void str_list_free(Vec<char*>* v);  // frees every string and the vector

// ---- cached compile driver (shared by `simpbuild cc` and in-process `simpbuild build`) -----------------------

struct CcKeyEnv {
    bool ok;
    bool is_set;
    Vec<char> val;
};

struct TcCacheEntry {
    char arg0[PATH_CAP];
    char cwd[PATH_CAP];
    u8 gnu;
    u8 lang;
    char target[128];
    char sysroot[PATH_CAP];
    char stdlib[64];
    char gcc_toolchain[PATH_CAP];
    char compiler[PATH_CAP];
    Digest digest;
};

struct CcShared {
    Store store;
    bool store_ok;
    char store_err[512];
    bool disabled;                      // SIMPBUILD_DISABLE=1
    bool remap_enabled;                 // SIMPBUILD_REMAP != "0"
    bool passthrough_env_ok;
    char passthrough_env_why[160];
    CcKeyEnv key_env[4];                // CL, _CL_, CCC_OVERRIDE_OPTIONS, SOURCE_DATE_EPOCH

    bool has_default_root;
    char default_root_opt[PATH_CAP];
    char default_root[PATH_CAP];
    IdCtx ids;                          // thread-safe shared file identities

    RwLock tc_lock;                     // protects the cached toolchain lookup
    Vec<TcCacheEntry> tc_cache;

    RwLock log_lock;                    // protects the batched event log lines
    Vec<char> log_buf;
};

void cc_shared_init(CcShared* s, const char* root_opt, const char* base_cwd);
void cc_shared_log(CcShared* s, u8 ev, u32 ms, const char* detail);
void cc_shared_flush_logs(CcShared* s);
void cc_shared_free(CcShared* s);

struct CcExecReq {
    const char* root_opt;               // --root=<dir>, or null
    const char* cwd;                    // working directory (null = current process cwd)
    int argc;                           // compiler argv (0 = split raw_cmdline with cmdline_split)
    const char* const* argv;
    const char* raw_cmdline;            // raw compiler command line (for passthrough)
    const char* caller_depfile_abs;     // optional: stale depfile to delete before a real compile / passthrough
    bool capture_io;                    // true: capture output into out->output instead of inheriting stdio
    bool skip_depfile_write;            // true: return parsed dependencies in out->deps instead of leaving a depfile
};

struct CcExecOut {
    i32 exit_code;
    bool spawn_failed;
    char err[512];
    Vec<char> output;
    bool have_deps;
    Vec<char*> deps;
};

// Executes one compiler invocation (using `shared` when non-null, else standalone per-invocation state).
int cc_exec(CcShared* shared, const CcExecReq* req, CcExecOut* out);

}   // namespace sb
