#pragma once
// Helpers shared by the src/os files (not part of the os.h contract).
#include "sb/base.h"

namespace sb {

constexpr u32 WPATH_CAP = PATH_CAP + 16;        // UTF-16 path buffers (room for a "\\?\UNC\" prefix)

// UTF-8 path -> UTF-16 for Win32 file calls (long ones get the "\\?\" prefix). False when it doesn't fit.
bool os_wide(const char* path, wchar_t* out, u32 cap);
// One GetFileAttributesExW: last-write FILETIME, size, directory or not. False when missing.
bool os_stat(const char* path, u64* mtime, u64* size, bool* is_dir);
// UTF-8 value of an environment variable. False when unset or (env_get) it doesn't fit in cap.
bool env_get(const char* name, char* out, u32 cap);
bool env_get_vec(const char* name, Vec<char>* out);     // replaces *out (NUL-terminated)
// Reads an open file handle to its end into *out (replaced, NUL-terminated). size_hint: expected size (0 = unknown).
bool handle_read_all(void* h, u64 size_hint, Vec<char>* out);

}   // namespace sb
