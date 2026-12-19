#pragma once
// Helpers shared by the src/os files (not part of the os.h contract).
#include "sb/base.h"
#ifndef _WIN32
#include <time.h>
#endif

namespace sb {

// Reads an open file handle (Windows: HANDLE, else a file descriptor) to its end into *out (replaced, NUL-terminated).
// size_hint: expected size (0 = unknown).
bool handle_read_all(void* h, u64 size_hint, Vec<char>* out);
// Different on every call, nothing more: for temp names when the system has no random numbers.
u64 os_weak_random();
// True when `path` (absolute) names a program that may be started: Windows: .exe / .com, by name; Linux: a regular file
// with execute permission that isn't a "#!" script.
bool os_is_program(const char* path);

#ifdef _WIN32
constexpr u32 WPATH_CAP = PATH_CAP + 16;        // UTF-16 path buffers (room for a "\\?\UNC\" prefix)

// UTF-8 path -> UTF-16 for Win32 file calls (long ones get the "\\?\" prefix). False when it doesn't fit.
bool os_wide(const char* path, wchar_t* out, u32 cap);
// Owner-only SECURITY_DESCRIPTOR (D:P(A;;GA;;;<user SID>)) for named kernel objects (mutexes). Free with os_free_sd.
bool os_owner_sd(void** out_sd);
void os_free_sd(void* sd);
#else
// Between a file system time and a FILETIME value (100 ns since 1601), what the whole program counts in.
constexpr u64 UNIX_EPOCH_SECONDS = 11644473600ull;      // 1970 in FILETIME seconds
inline u64 os_filetime(const timespec& t) {
    return ((u64)t.tv_sec + UNIX_EPOCH_SECONDS) * 10000000ull + (u64)t.tv_nsec / 100;
}
inline timespec os_timespec(u64 filetime) {
    timespec t;
    t.tv_sec = (time_t)(filetime / 10000000ull - UNIX_EPOCH_SECONDS);
    t.tv_nsec = (long)(filetime % 10000000ull) * 100;
    return t;
}
// Opens (creates) <runtime dir>/<name>.lock for flock; -1 on failure. The runtime dir is ours alone (0700).
int os_lock_file_open(const char* name);
#endif

}   // namespace sb
