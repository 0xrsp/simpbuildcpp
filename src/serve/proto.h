#pragma once
// Internal to the serve area (and its tests): the pipe protocol between `simpbuild cc` / `serve --stop|--status` and
// the daemon. One request per line ('\n'); fields are separated by '\t'; inside a field '%', '\t', '\n' and '\r' are
// written %25 %09 %0A %0D (no other escape exists: anything else after '%' is malformed).
//
//     rec 1 <cwd> <root> <obj> <argc> <arg>... <envc> <env>... <depc> <dep>...     -> "ok\n"
//     ping                                                                         -> "ok\n"
//     status                                                                       -> "<n>\n" + n bytes of text
//     stop                                                                         -> "ok\n", then the daemon exits
//
// <env> is "NAME=value" (set, maybe empty) or "NAME" (unset) for each name of SERVE_ENV the client had: a prewarm
// runs with the environment of the build that recorded it (the key depends on it). Anything malformed, too large or
// unknown gets no reply at all (dropped); the daemon never trusts a message beyond these checks.
#include "serve/serve.h"

namespace sb {

constexpr u32 SERVE_MAX_LINE = 4u << 20;        // one request
constexpr u32 SERVE_MAX_FIELD = 32768;          // one field (a command line is at most 32767 UTF-16 units anyway)
constexpr u32 SERVE_MAX_ARGS = 4096;
constexpr u32 SERVE_MAX_ENV = 64;
constexpr u32 SERVE_MAX_DEPS = 32768;
constexpr u32 SERVE_MAX_REPLY = 1u << 20;

// Environment variables a record carries (they change the key or how the compiler is found).
extern const char* const SERVE_ENV[];
extern const u32 SERVE_ENV_COUNT;
constexpr u32 SERVE_ENV_MAX = 16;          // >= SERVE_ENV_COUNT

// "<16 hex of H(lower-cased cache dir)>": the pipe and the single-instance mutex share it.
void serve_id_hex(const char* cache_dir, char out[17]);
// Hardened single-instance mutex name: "Local\simpbuild-serve-<user sid hex>-<cache dir hex>".
void serve_mutex_name(const char* cache_dir, wchar_t* out, u32 cap);
// True when prog is an allowed compiler for prewarm (clang-cl / clang-cl.exe, no control/UNC/device paths,
// and must end with .exe when it contains a path separator).
bool serve_compiler_ok(const char* prog);
// Filters semicolon-separated PATH entries: drops empty, relative, UNC/network, device, or control-char entries.
// False only on OOM.
bool serve_sanitize_path_env(const char* val, Vec<char>* out);

// Appends '\t' + the escaped field.
void serve_field(Vec<char>* out, const char* s);
// The whole "rec" line, '\n' included. env: envc "NAME[=value]" strings.
void serve_encode_record(Vec<char>* out, const CompileRecord* r, u32 envc, const char* const* env);

// A decoded "rec" line. Every string points into buf (owned, malloc'd).
struct RecordMsg {
    char* buf;
    u32 buf_bytes;              // allocated size of buf (for daemon memory budget)
    const char* cwd;            // absolute
    const char* root;           // "" or absolute
    const char* obj;            // non-empty
    u32 argc;                   // >= 1
    const char** argv;          // these three arrays live in buf too
    u32 envc;
    const char** env;
    u32 depc;
    const char** deps;          // absolute
};
// False when malformed (bounds, counts, escapes, paths not absolute / longer than PATH_CAP, an env entry without a
// name). *m is then empty.
bool serve_decode_record(const char* line, u32 len, RecordMsg* m);
void record_msg_free(RecordMsg* m);

}   // namespace sb
