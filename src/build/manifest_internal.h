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
    P_SRC, P_INCLUDE, P_SYSINCLUDE, P_DEFINES, P_CFLAGS, P_LDFLAGS, P_SYSLIBS, P_USE, P_AFTER, P_RCDEPS, P_NAME,
    P_PCH, P_PCH_EXCLUDE, P_IN, P_OUT, P_RUN, P_CWD, P_MANUAL, P_COUNT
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

enum Lang : u8 { LANG_NONE, LANG_C, LANG_CXX, LANG_RC };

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
    u8 manual;                  // opt-in target: omitted from default build (explicit target name still builds it)
    u8 out_state;               // 0 = out path not computed, 1 = computing ($(out:) cycle check), 2 = done
    u8 resolved;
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
};

struct Mf {
    const ManifestOpts* o;
    Arena arena;
    char root[PATH_CAP];
    char build[PATH_CAP];
    char config[32];
    char tools[PATH_CAP];       // directory of clang-cl
    Vec<MFile> files;
    Vec<MLine> lines;
    Vec<MTok> toks;
    Vec<Target> targets;
    Vec<Target> configs;        // config blocks, merged by name
    Vec<Var> vars;
    u32 cstd, cxxstd;
    u32 import_depth;
    bool in_import;             // expanding an import line: $(out:...) not allowed
    char* err;
    u32 cap;
};

// ---- helpers (manifest_parse.cpp) --------------------------------------------------------------------------------
const char* mf_strdup(Mf* m, const char* s);
const char* mf_strndup(Mf* m, const char* s, u32 n);
// "<file>:<line>: <message>" into m->err; returns false.
bool mf_fail(Mf* m, u32 line, const char* fmt, ...) PRINTF_FMT(3, 4);
// "<message>" (no position) into m->err; returns false.
bool mf_fail_plain(Mf* m, const char* fmt, ...) PRINTF_FMT(2, 3);
i32 mf_find_target(const Mf* m, const char* name);
// Reads `path` (absolute) and everything it imports. base = base dir for its relative paths.
bool mf_parse_file(Mf* m, const char* path, const char* base, u32 from_line);
void mf_free(Mf* m);

// ---- globs (manifest_glob.cpp) -----------------------------------------------------------------------------------
bool glob_has_wild(const char* s);
// Case-insensitive (ASCII) match of an absolute normalized path against an absolute normalized pattern: `*` and `?`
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
// Computes every target's properties (out paths, sources, flags, uses). Call once after parsing.
bool mf_resolve(Mf* m);
// Compile-side usage requirements of a target (own items, then those of its uses, transitively over public uses).
struct CompileReqs {
    Vec<const char*> defines, include, sysinclude, cflags;
};
void mf_compile_reqs(Mf* m, u32 t, CompileReqs* r);
void compile_reqs_free(CompileReqs* r);
// Link closure of an exe / dll: the libraries to link (static libs + import libs of dlls, users before their
// dependencies), the public ldflags and syslibs of everything in the closure (the target's own first).
struct LinkReqs {
    Vec<u32> libs;              // target indices
    Vec<const char*> ldflags, syslibs;
};
void mf_link_reqs(Mf* m, u32 t, LinkReqs* r);
void link_reqs_free(LinkReqs* r);
// Appends `s` to *v unless an equal string is already there.
void push_unique(Vec<const char*>* v, const char* s);

// ---- lowering (manifest_lower.cpp) -------------------------------------------------------------------------------
bool mf_lower(Mf* m, Graph* g);

}   // namespace sb
