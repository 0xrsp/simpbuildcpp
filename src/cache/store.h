#pragma once
// The cache directory (DESIGN.md §7): manifests, results, event log, stats, trim, clear.
// Every write is a temp file in the same directory + MoveFileExW(MOVEFILE_REPLACE_EXISTING), so concurrent
// simpbuild processes (many per build, many builds per machine) never see half a file. Anything unreadable or
// malformed is a miss, never an error that fails a build.
#include "sb/base.h"

namespace sb {

struct Store {
    char dir[PATH_CAP];         // absolute, no trailing separator
    u64 max_bytes;
    u32 modes;
    int zlevel;
    bool may_link;
    u32 clone_cluster;          // ReFS cluster size in bytes for block cloning, or 0 when off / unsupported
};
// dir null / "" -> env SIMPBUILD_DIR, else %LOCALAPPDATA%\simpbuild. Creates it (and m\, r\, tc\, log\).
// max_bytes from env SIMPBUILD_MAX_SIZE (parse_size), default 20 GiB. Probes ReFS block-cloning unless SIMPBUILD_CLONE=0.
bool store_open(Store* s, const char* dir, char* err, u32 cap);
// out = dir\sub (sub may contain separators).
void store_path(const Store* s, char* out, u32 cap, const char* sub);

// ---- manifests: key1 -> entries ----------------------------------------------------------------------------------
struct DepRec {
    char* path;                 // as recorded ("<root>\src\x.h" or absolute); malloc'd
    Digest id;                  // file identity (os.h file_identity)
};
struct ManifestEntry {
    Vec<DepRec> deps;
    Digest result;
};
struct Manifest {
    Vec<ManifestEntry> entries; // newest first
};
// File m\<hh>\<key1 hex>, text:
//     simpbuild-manifest 1
//     entry <result hex> <dep count>
//     <identity hex> <path>                (dep count lines; path = rest of the line)
//     entry ...
// Missing / malformed / truncated -> false (and *m left empty).
bool store_manifest_load(Store* s, const Digest& key1, Manifest* m);
// Read-modify-write: e goes first, an older entry with the same result is dropped, at most 16 entries kept.
bool store_manifest_add(Store* s, const Digest& key1, const ManifestEntry& e);
void manifest_free(Manifest* m);

// ---- results -------------------------------------------------------------------------------------------------
// r\<hh>\<result hex>.out = `text` (opaque to the store), then r\<hh>\<result hex>.obj = copy of obj_path (ReFS
// block-cloned when clone_cluster > 0; SIMPBUILD_CLONE=0 disables cloning). The object is written last: an existing
// .obj means the pair is complete.
bool store_result_put(Store* s, const Digest& result, const char* obj_path, const void* text, u32 text_len, char* err,
                      u32 cap);
// Miss (false, err empty) when the .obj or .out is absent. Otherwise copies (or ReFS block-clones) the .obj to
// dest_obj (temp file in dest_obj's directory + fresh mtime + rename: Ninja / the linker never see half an object),
// reads the .out into *text (NUL-terminated) and sets the cached .obj's last-write time to now (LRU for trim).
// I/O failure -> false, err set.
bool store_result_get(Store* s, const Digest& result, const char* dest_obj, Vec<char>* text, char* err, u32 cap);

// ---- events / stats ------------------------------------------------------------------------------------------
enum Event : u8 { EV_HIT, EV_MISS, EV_PASSTHROUGH, EV_ERROR, EV_NOSTORE, EV_RUN, EV_COUNT };
const char* event_name(u8 ev);  // "hit" "miss" "passthrough" "error" "nostore" "run"
// Appends "<unix ms> <event> <duration ms> <detail>\n" to log\events.log with one WriteFile on a FILE_APPEND_DATA
// handle (concurrent writers don't interleave lines). detail: no newlines (replaced by spaces), at most 300 bytes.
// Past 8 MB the log is renamed to events.1.log (replacing the old one) and a new one started.
void store_log(Store* s, u8 ev, u32 ms, const char* detail);
// Formats one event line into *buf and flushes a batch of formatted lines in a single open + WriteFile.
void store_log_append_line(Vec<char>* buf, u8 ev, u32 ms, const char* detail);
void store_log_flush(Store* s, const char* data, u32 len);
struct Stats {
    u64 count[EV_COUNT];
    u64 ms[EV_COUNT];           // summed durations per event
    u64 objects, object_bytes;  // r\*.obj
    u64 total_bytes;            // everything under r\ and m\ (bytes)
    u64 manifests;
    u64 since_unix_ms;          // oldest event counted (0 = none)
};
// Counts events from events.1.log + events.log, and walks r\ and m\ for sizes.
bool store_stats(Store* s, Stats* st);
// Deletes the least recently used results (by .obj last-write time; .obj + .out together) until everything under r\
// and m\ is <= target_bytes; also deletes manifests not written for 30 days. Returns bytes freed.
u64 store_trim(Store* s, u64 target_bytes);
u64 store_freeze(Store* s, u64 idle_ms, u32* count);
void store_before_compile(Store* s, const char* obj);
// About every 200th call (random) checks the size and runs store_trim(s, max_bytes * 9 / 10) when over max_bytes.
// A named mutex (Local\simpbuild-trim) keeps two trims from running at once (the second just skips).
void store_maybe_trim(Store* s);
// Deletes m\, r\, tc\ contents (keeps log\).
bool store_clear(Store* s, char* err, u32 cap);

// "20G", "512M", "64K", "123" (bytes); case-insensitive; an optional trailing "B"/"iB" ("20GB", "20GiB"); 1K = 1024.
bool parse_size(const char* s, u64* out);
void format_size(u64 bytes, char* out, u32 cap);    // "1.5 GB", "312 KB", "17 B"

}   // namespace sb
