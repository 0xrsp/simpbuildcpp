#pragma once
// Internals shared by the src/cache/*.cpp files (not part of the contract in store.h): wide paths, temp file +
// rename with retries, shared-mode reads, the two-level directory walk, and test hooks.
#include "cache/store.h"
#include <windows.h>

namespace sb {

constexpr u32 WCAP = 2048;                          // UTF-16 path buffers for Win32 calls
constexpr u64 FT_PER_MS = 10000;                    // FILETIME units per millisecond
constexpr u64 FT_UNIX_EPOCH = 116444736000000000ull;
constexpr u32 STORE_DIR_MAX = PATH_CAP - 192;       // room for "r\hh\<64 hex>.obj.<16 hex>.tmp" under the dir

// Test hooks (defaults: 8 MiB, 200).
extern u64 g_log_rotate_bytes;
extern u32 g_trim_one_in;

// UTF-8 path -> UTF-16 ("\\?\" form when long; relative paths allowed). False when it doesn't fit / isn't UTF-8.
bool to_wide(const char* p8, wchar_t* w);
void set_err(char* err, u32 cap, const char* what, u32 code);
// MoveFileExW(REPLACE_EXISTING), retried for ~0.5 s on the transient errors Windows gives while another process
// renames over / reads / deletes the same target. *code = last error on failure.
bool move_replace(const wchar_t* from, const wchar_t* to, u32* code);
// Absolute "\\?\" form of a UTF-16 path (FILE_RENAME_INFO takes no relative names). out holds WCAP units.
bool full_path_w(const wchar_t* w, wchar_t* out);
// Renames the open file `h` (opened with DELETE access) to to_full, replacing; posix = FileRenameInfoEx with
// FILE_RENAME_FLAG_POSIX_SEMANTICS. Last error set on failure.
bool rename_handle(HANDLE h, const wchar_t* to_full, bool posix);
// Creates "<target8>.<16 hex>.tmp" (CREATE_NEW, GENERIC_WRITE | DELETE | SYNCHRONIZE) next to the target, creating
// the parent folder when it's missing. wtmp gets the temp path. INVALID_HANDLE_VALUE + *code on failure.
HANDLE create_temp(const char* target8, wchar_t* wtmp, u32* code);
// Renames an open temp handle directly over `to` (POSIX rename on the open handle, falling back to close + move_replace),
// always closing `h`. False + *code on failure (caller deletes wtmp).
bool close_and_move_temp(HANDLE h, const wchar_t* wtmp, const wchar_t* wto, u32* code);
// Temp file + rename. False with err set on failure (the target is untouched, the temp removed).
bool write_file_atomic(const char* target8, const void* data, u32 len, char* err, u32 cap);
// Opens for reading with every share mode (a concurrent rename-over / delete works), retrying transient errors.
HANDLE open_shared(const wchar_t* w, DWORD access, u32* code);
// Whole file (at most `max` bytes) into a malloc'd NUL-terminated buffer; null when missing / too big / unreadable.
char* read_file_shared(const char* p8, u64 max, u32* len);
bool delete_file_w(const wchar_t* w);

// Calls fn for every file directly in base8 (sub = L"") and in each of its direct subdirectories (sub = its name).
// full = the file's path (UTF-16, usable for Win32 calls).
typedef void (*WalkFn)(void* user, const wchar_t* sub, const wchar_t* full, const WIN32_FIND_DATAW* fd);
void walk_two_levels(const char* base8, WalkFn fn, void* user);
inline u64 fd_size(const WIN32_FIND_DATAW* fd) { return (u64)fd->nFileSizeHigh << 32 | fd->nFileSizeLow; }
inline u64 fd_mtime(const WIN32_FIND_DATAW* fd) {
    return (u64)fd->ftLastWriteTime.dwHighDateTime << 32 | fd->ftLastWriteTime.dwLowDateTime;
}
bool name_ends_with(const wchar_t* name, const wchar_t* suffix);

}   // namespace sb
