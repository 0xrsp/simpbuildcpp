#pragma once
// Manifests (DESIGN.md §10.2–10.4): parse *.sb files (+ imports), expand globs and variables, resolve usage
// requirements, and lower every target to graph edges with CMake-equivalent command lines.
#include "build/graph.h"

namespace sb {

struct ManifestOpts {
    const char* file;           // the top manifest (absolute)
    const char* source_root;    // -S (absolute); null = the manifest's directory
    const char* build_dir;      // -B (absolute); null = <source root>\build\sb-[<target>-]<config>
                                // (no <target> for the host's own)
    const char* config;         // "debug" / "release" / a manifest-defined one
    const char* clang_cl;       // absolute path of clang-cl.exe (or clang.exe, clang); sibling LLVM tools come from its dir
                                // (Linux: the dir of the file a link leads to)
    const char* target;         // null / "" = the host's (windows-x64, linux-x64); else e.g. "linux-x64", "android-arm64"
    const char* sysroot;        // optional Linux sysroot dir (absolute); null = none
};

// Reads the manifest and builds the whole graph into *g (graph_init'ed by the caller). False with a message
// "<file>:<line>: <what>" in err for any manifest error (unknown property, missing file of a non-glob src, unknown
// target in use / after / $(out:...), duplicate target name, glob that matches nothing is NOT an error).
// Also fills g->root, build_dir, config, defaults (every exe / dll / lib / command output), target_names / nodes.
bool manifest_load(const ManifestOpts* o, Graph* g, char* err, u32 cap);

// android-arm64, android-x64 or an *-linux-android* triple: such a build uses the NDK's compiler, not the one on PATH.
bool manifest_target_is_android(const char* target);

}   // namespace sb
