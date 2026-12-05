#pragma once
// The build graph (DESIGN.md §10.5): nodes are files, edges are commands. The manifest area builds it
// (manifest.h), the executor runs it (exec.h). Paths are absolute and normalized (path_normalize).
#include "sb/base.h"
#include "zc/hashmap.h"

namespace sb {

enum EdgeKind : u8 {
    EDGE_CC,        // a C / C++ compile: run as `simpbuild cc --root=<root> <cmdline>` (or plain with --no-cache)
    EDGE_PCH,       // the /Yc compile of a target's PCH (same as EDGE_CC for running)
    EDGE_RC,        // llvm-rc
    EDGE_LIB,       // llvm-lib
    EDGE_LINK,      // lld-link (exe / dll)
    EDGE_CMD,       // custom command
    EDGE_PHONY,     // no command: groups inputs under a name (targets)
};

struct Edge {
    u8 kind;
    char* desc;             // progress text, e.g. "CC src/app/main.cpp", "LINK sane-term.exe"
    char* cmdline;          // full Windows command line, argv[0] absolute; null for EDGE_PHONY
    Vec<char*> extra_cmds;  // additional sequential command lines (multi-run EDGE_CMD), run in cwd, stop on error
    char* cwd;              // absolute; every edge of a manifest uses the build dir
    char* source;           // EDGE_CC / EDGE_PCH: the source file (compile_commands.json "file"); else null
    char* depfile;          // absolute path the command writes (Make format) or null
    char* rspfile;          // absolute path of a response file to write before running, or null
    char* rsp;              // its content (written only when it changed)
    Vec<u32> ins;           // explicit inputs (node ids)
    Vec<u32> implicit;      // implicit inputs (rcdeps, the .pch, ...)
    Vec<u32> order_only;    // built first, but changes don't make this edge dirty
    Vec<u32> outs;          // outputs (node ids); at least one
};

struct GenFile {
    char* path;             // absolute, normalized, strictly under build_dir
    char* content;          // NUL-terminated UTF-8 content
};

struct Node {
    char* path;             // absolute, normalized
    i32 producer;           // edge index, -1 for a source file
};

struct Graph {
    char root[PATH_CAP];        // source root
    char build_dir[PATH_CAP];
    char config[32];
    Vec<Node> nodes;
    Vec<Edge> edges;
    HashMap by_path;            // hash64 of the lower-cased path -> node index (collisions resolved by comparing)
    Vec<u32> defaults;          // nodes built when no target is named
    Vec<char*> target_names;    // named targets (manifest target names) ...
    Vec<u32> target_nodes;      // ... and the node each one builds (its output, or a phony node)
    Vec<char*> manifest_files;  // every manifest file read (for messages)
    Vec<GenFile> gen_files;     // generated files (e.g. PCH headers) written by exec_build
};

void graph_init(Graph* g);
void graph_free(Graph* g);
// The node for an absolute path (normalized here), created when new.
u32 graph_node(Graph* g, const char* path);
// A new zeroed edge (pointer valid until the next graph_add_edge).
Edge* graph_add_edge(Graph* g, u8 kind);
// Sets nodes[out].producer for every output of edge `e`; false (err filled) when an output already has a producer.
bool graph_link_outputs(Graph* g, u32 e, char* err, u32 cap);
// Node of a named target, or -1.
i32 graph_find_target(const Graph* g, const char* name);
// Cycle check over ins + implicit + order_only; false (err names the cycle) when there is one.
bool graph_check(const Graph* g, char* err, u32 cap);
// compile_commands.json for every EDGE_CC / EDGE_PCH edge (directory = cwd, command = cmdline, file = source).
void graph_compdb(const Graph* g, Vec<char>* json);

}   // namespace sb
