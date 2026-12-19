#pragma once
// Internals shared by the src/cache/*.cpp files (not part of the contract in store.h): the two-level directory walk and
// test hooks. Files are handled through os/disk.h.
#include "cache/store.h"
#include "os/disk.h"

namespace sb {

constexpr u64 FT_PER_MS = 10000;                    // FILETIME units per millisecond
constexpr u64 FT_UNIX_EPOCH = 116444736000000000ull;
constexpr u32 STORE_DIR_MAX = PATH_CAP - 192;       // room for "r\hh\<64 hex>.obj.<16 hex>.tmp" under the dir

// Test hooks (defaults: 8 MiB, 200).
extern u64 g_log_rotate_bytes;
extern u32 g_trim_one_in;

void set_err(char* err, u32 cap, const char* what, u32 code);

// Calls fn for every plain file directly in base (sub = "") and in each of its direct subdirectories (sub = its name);
// links are neither followed nor reported. full = the file's path.
typedef void (*WalkFn)(void* user, const char* sub, const char* full, const DiskEntry* e);
void walk_two_levels(const char* base, WalkFn fn, void* user);
bool name_ends_with(const char* name, const char* suffix);

}   // namespace sb
