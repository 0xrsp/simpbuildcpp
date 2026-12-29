#pragma once
// Internals of the manifest area (DESIGN.md §10.2–10.4), shared by manifest_parse.cpp (lexer / statements / imports),
// manifest_glob.cpp (globs), manifest_model.cpp (expansion, properties, usage requirements) and manifest_lower.cpp
// (graph edges). Strings live in Mf::arena; everything is freed by mf_free.
#include "build/manifest.h"
#include "zc/arena.h"

namespace sb {

struct MFile {
    const char* path;           // absolute, normalized
    const char* dir;            // its directory ($(dir))
    const char* base;           // base dir for relative paths (top: the source root; import: `base` or dir)
    u8 pkg;                     // loaded by `require` (or imported from such a file): its targets are on demand
};

// A `require`d package: the first registration of a name wins (DESIGN.md §10.2). Every `require` line of a file is
// registered when the file is read, before its statements run, so the outermost manifest decides where it lives.
struct Pkg {
    const char* name;
    const char* dir;            // absolute, normalized: the package's base dir
    const char* file;           // <dir>/<name>.sb
    u32 file_idx;               // Mf::files index of the registering file
    u32 line;                   // MLine of the registering `require`
    u8 loaded;
};

struct MTok {
    const char* s;              // unquoted text, $(...) not expanded yet
    u8 quoted;                  // was "..." / '...' (never splits into several values)
};

// One logical line: a statement (column 0) or a property line (indented), continuation lines folded in.
struct MLine {
    u32 file;                   // index into Mf::files
    u32 line;                   // 1-based line of its first physical line
    u32 tok;                    // first token in Mf::toks
    u32 ntok;
    u8 is_prop;
};

enum TargetKind : u8 { TK_FLAGS, TK_LIB, TK_EXE, TK_DLL, TK_CMD, TK_CONFIG };

enum PropKind : u8 {
    P_SRC, P_INCLUDE, P_SYSINCLUDE, P_DEFINES, P_CFLAGS, P_LDFLAGS, P_SYSLIBS, P_USE, P_AFTER, P_LINK_AFTER, P_RCDEPS,
    P_NAME, P_PCH, P_PCH_EXCLUDE, P_IN, P_OUT, P_RUN, P_CWD, P_MANUAL, P_COUNT
};

struct MProp {
    u8 kind;                    // PropKind
    u8 pub;                     // `public` prefix (flag sets: always)
    u32 line;                   // MLine index
    u32 first;                  // index of the first value token (in Mf::toks)
};

struct Item {                   // an expanded property value
    const char* s;
    u8 pub;
};

struct Use {
    u32 target;
    u8 pub;
    u32 line;                   // MLine (messages)
};

enum Lang : u8 { LANG_NONE, LANG_C, LANG_CXX, LANG_RC, LANG_OBJCXX };

struct Src {
    const char* path;           // absolute, normalized
    u8 lang;
};

struct RunCmd {                 // one `run` line of a command
    u32 first;                  // into Target::run_args
    u32 count;
};

struct Target {
    const char* name;
    u8 kind;                    // TargetKind
    u8 windows;                 // exe: /subsystem:windows
    u8 fat;                     // lib: fat archive instead of /llvmlibthin
    u8 manual;                  // opt-in target: omitted from default build (explicit target name still builds it)
    u8 out_state;               // 0 = out path not computed, 1 = computing ($(out:) cycle check), 2 = done
    u8 resolved;
    u8 pkg;                     // declared in a package file: part of the build only when `live`
    u8 live;                    // reachable from a non-package target (use / after / $(out:...)), or not a package's
    u32 decl;                   // MLine of the statement
    Vec<MProp> props;
    // Resolved (mf_resolve):
    const char* out_name;       // output base name (`name`, default the target name)
    const char* out_path;       // absolute output (lib / exe / dll / first command output)
    Vec<Item> defines, include, sysinclude, cflags, ldflags, syslibs;
    Vec<Use> uses;
    Vec<Use> afters;
    Vec<Src> srcs;
    Vec<const char*> rcdeps;    // absolute
    Vec<const char*> pch;       // header entries as written ("<windows.h>", "imgui.h")
    Vec<const char*> pch_exclude;   // absolute glob patterns
    Vec<const char*> ins, outs;     // command: absolute
    Vec<const char*> run_args;
    Vec<RunCmd> runs;
    const char* cwd;            // command: absolute or null (= build dir)
};

struct Var {
    const char* name;
    u32 line;                   // MLine of the `set`
    u32 first;                  // first value token
    u32 count;
    u8 dflt;                    // `default`: used only when no `set` of the name exists
};

struct Mf {
    const ManifestOpts* o;
    Arena arena;
    char root[PATH_CAP];
    char build[PATH_CAP];
    char config[32];
    char tools[PATH_CAP];       // directory of clang-cl / clang
    char target_slug[128];      // target option as normalized (used in default build dir: sb-<slug>-<config>)
    char target_triple[128];    // resolved LLVM triple ("x86_64-pc-windows-msvc", "x86_64-linux-gnu", ...)
    char target_os[32];         // "windows", "linux", "android" or "macos"
    char target_arch[32];       // "x64", "arm64", ...
    char target_abi[32];        // "msvc", "gnu", "musl", "bionic", ...
    char sysroot[PATH_CAP];     // normalized absolute sysroot dir ("" = none)
    bool target_is_linux;       // built with the GNU driver: Linux and Android, and macOS (mf_for_macos)
    Vec<MFile> files;
    Vec<MLine> lines;
    Vec<MTok> toks;
    Vec<Target> targets;
    Vec<Target> configs;        // config blocks, merged by name
    Vec<Var> vars;
    Vec<Pkg> pkgs;
    u32 cstd, cxxstd;
    u32 import_depth;
    u32 expand_tokens;          // cumulative variable expansion budget (tokens)
    u32 expand_bytes;           // cumulative variable expansion budget (bytes)
    bool in_import;             // expanding an import line: $(out:...) not allowed
    char* err;
    u32 cap;
};

// What a build without a target makes: programs for this machine. Its build dir has no target in its name.
#ifdef _WIN32
constexpr char HOST_TARGET[] = "windows-x64";
#elif defined(__APPLE__) && defined(__aarch64__)
constexpr char HOST_TARGET[] = "macos-arm64";
#elif defined(__APPLE__)
constexpr char HOST_TARGET[] = "macos-x64";
#elif defined(__aarch64__)
constexpr char HOST_TARGET[] = "linux-arm64";
#else
constexpr char HOST_TARGET[] = "linux-x64";
#endif

// The API level of android-arm64 and android-x64: Android 9, the first whose Bionic has getrandom.
constexpr char ANDROID_API[] = "28";

// The oldest macOS the programs of macos-arm64 and macos-x64 run on: the first one for Apple's own processors.
constexpr char MACOS_MIN[] = "11.0";
inline bool mf_for_macos(const Mf* m) { return !strcmp(m->target_os, "macos"); }

// ---- helpers (manifest_parse.cpp) --------------------------------------------------------------------------------
bool mf_valid_name(const char* s);
// Resolves target spec (null / "" = the host's, aliases like "linux-x64", or a *-linux-* triple) into m.
bool mf_init_target(Mf* m, const char* raw_target);
// Evaluates a `when <cond>` predicate against m's active target (supports OS, arch, abi, triple, aliases, and '!').
bool mf_eval_when(const Mf* m, const char* cond, bool* valid);
const char* mf_strdup(Mf* m, const char* s);
const char* mf_strndup(Mf* m, const char* s, u32 n);
// "<file>:<line>: <message>" into m->err; returns false.
bool mf_fail(Mf* m, u32 line, const char* fmt, ...) PRINTF_FMT(3, 4);
// "<message>" (no position) into m->err; returns false.
bool mf_fail_plain(Mf* m, const char* fmt, ...) PRINTF_FMT(2, 3);
i32 mf_find_target(const Mf* m, const char* name);
// Reads `path` (absolute) and everything it imports / requires. base = base dir for its relative paths; pkg = a
// package file (or imported from one).
bool mf_parse_file(Mf* m, const char* path, const char* base, u32 from_line, u8 pkg);
void mf_free(Mf* m);

// ---- globs (manifest_glob.cpp) -----------------------------------------------------------------------------------
bool glob_has_wild(const char* s);
// Match (case-insensitive ASCII on Windows) of an absolute normalized path against an absolute normalized pattern: `*` and `?`
// within one segment, a `**` segment = any number of segments (zero included).
bool glob_match(const char* pat, const char* path);
// Every existing file matching the absolute normalized pattern, appended to *out sorted (byte order) and unique.
// False (err filled) only when a path doesn't fit in PATH_CAP.
bool glob_expand(Arena* a, const char* pat, Vec<const char*>* out, char* err, u32 cap);

// ---- model (manifest_model.cpp) ----------------------------------------------------------------------------------
// Expands the tokens [first, first + count) of a line into values ($(...), multi-value variables).
bool mf_expand(Mf* m, u32 line, u32 first, u32 count, Vec<const char*>* out);
// Absolute normalized path of `s` relative to the base dir of line's file. False (err) when it doesn't fit.
bool mf_path(Mf* m, u32 line, const char* s, char* out, u32 cap);
// Marks the targets that are part of the build: every non-package target, then whatever they reach through use /
// after / $(out:...) (also through variables), transitively. Call once after parsing, before mf_resolve.
bool mf_mark_live(Mf* m);
// Computes every live target's properties (out paths, sources, flags, uses). Call once after parsing.
bool mf_resolve(Mf* m);
// Compile-side usage requirements of a target (own items, then those of its uses, transitively over public uses).
struct CompileReqs {
    Vec<const char*> defines, include, sysinclude, cflags;
};
bool mf_compile_reqs(Mf* m, u32 t, CompileReqs* r);
void compile_reqs_free(CompileReqs* r);
// Link closure of an exe / dll: the libraries to link (static libs + import libs of dlls, users before their
// dependencies), the public ldflags and syslibs of everything in the closure (the target's own first).
struct LinkReqs {
    Vec<u32> libs;              // target indices
    Vec<const char*> ldflags, syslibs;
};
bool mf_link_reqs(Mf* m, u32 t, LinkReqs* r);
void link_reqs_free(LinkReqs* r);
// Appends `s` to *v unless an equal string is already there. False on OOM.
bool push_unique(Vec<const char*>* v, const char* s);

// ---- lowering (manifest_lower.cpp) -------------------------------------------------------------------------------
bool mf_lower(Mf* m, Graph* g);

}   // namespace sb
