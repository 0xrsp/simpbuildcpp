#pragma once
// Files and folders as the cache and the executor need them: shared opens, temp file + rename over a target in use,
// block clones, listings with times, locked logs. UTF-8 paths in, system error codes out. Links (symlinks, junctions,
// other reparse points) are never followed at the last component unless it says so.
#include "sb/base.h"

namespace sb {

// ---- errors --------------------------------------------------------------------------------------------------------
// Codes are the system's (GetLastError / errno); fs_error (zc/fileio.h) turns one into text. The ones made up here:
#ifdef _WIN32
enum DiskCode : u32 {
    DISK_TOO_LONG = 206,        // ERROR_FILENAME_EXCED_RANGE
    DISK_TOO_LARGE = 223,       // ERROR_FILE_TOO_LARGE
    DISK_NO_MEMORY = 8,         // ERROR_NOT_ENOUGH_MEMORY
    DISK_FAILED = 1,            // ERROR_INVALID_FUNCTION
    DISK_REFUSED = 4393,        // ERROR_REPARSE_TAG_INVALID: a link or a folder where a plain file should be
};
#else
enum DiskCode : u32 {
#ifdef __APPLE__
    DISK_TOO_LONG = 63,         // ENAMETOOLONG
    DISK_REFUSED = 62,          // ELOOP
#else
    DISK_TOO_LONG = 36,         // ENAMETOOLONG
    DISK_REFUSED = 40,          // ELOOP
#endif
    DISK_TOO_LARGE = 27,        // EFBIG
    DISK_NO_MEMORY = 12,        // ENOMEM
    DISK_FAILED = 5,            // EIO
};
#endif
bool disk_missing(u32 code);    // no such file or folder
bool disk_gone(u32 code);       // the same, or being deleted right now
bool disk_denied(u32 code);     // no permission
bool disk_busy(u32 code);       // held by another process (disk_open_log)

// ---- what is there -------------------------------------------------------------------------------------------------
enum DiskKind : u8 { DK_MISSING, DK_FILE, DK_DIR, DK_LINK, DK_ERROR };
DiskKind disk_kind(const char* path);
// Last-write time, size, directory or not; of a link's target on Linux, of the link itself on Windows. False when
// missing.
bool disk_stat(const char* path, u64* mtime, u64* size, bool* is_dir);

struct DiskEntry {
    const char* name;           // "" when it can't be written as UTF-8 (Windows; only with DL_BAD_NAMES)
    bool is_dir;                // a folder, or a link to one
    bool is_link;
    u64 mtime, size;            // DL_TIMES only; of the link itself
    u64 links, changed;
};
enum DiskListFlags : u32 { DL_TIMES = 1, DL_BAD_NAMES = 2, DL_NAMES = 4 };      // DL_NAMES: only `name` is needed
enum DiskListResult : u8 { DL_OK, DL_STOPPED, DL_MISSING, DL_ERROR };
// Calls fn for every entry of dir (no "." / ".."), in no particular order, until it returns false (DL_STOPPED).
typedef bool (*DiskListFn)(void* user, const DiskEntry* e);
DiskListResult disk_list(const char* dir, u32 flags, DiskListFn fn, void* user);
// A listing carries the times, so one call is cheaper than a stat per file (Windows). Elsewhere each entry needs its
// own stat anyway.
#ifdef _WIN32
constexpr bool DISK_LIST_IS_CHEAPER = true;
#else
constexpr bool DISK_LIST_IS_CHEAPER = false;
#endif

// ---- removing, creating --------------------------------------------------------------------------------------------
bool disk_delete(const char* path, u32* code = nullptr);        // a plain DeleteFile / unlink
bool disk_delete_hard(const char* path);    // missing is fine; a read-only file is made writable first
// Deletes everything in dir (at most 16 levels), and dir itself when remove_self; links go, never what they point to.
// False when dir is a link or something couldn't be deleted (the rest is).
bool disk_delete_tree(const char* dir, bool remove_self);
// Creates a folder (and its parents) for this user's own data. False when it isn't a real folder afterwards; on Linux
// also when somebody else owns it or everybody can write to it (folders made here are 0700).
bool disk_create_private_dir(const char* path);

// ---- open files ----------------------------------------------------------------------------------------------------
// HANDLE on Windows, a file descriptor elsewhere: what file_write_all (zc/fileio.h) takes.
#define DISK_NONE ((void*)(intptr_t)-1)
enum DiskAccess : u32 { DISK_READ = 1, DISK_TOUCH = 2 };        // DISK_TOUCH: disk_touch will work
// An existing plain file, with every share mode (a concurrent rename-over / delete works), retrying transient errors.
void* disk_open_shared(const char* path, u32 access, u32* code);
bool disk_close(void* h);
bool disk_size(void* h, u64* size);
bool disk_read(void* h, void* buf, u32 n, u32* got);            // *got = 0: the end
bool disk_rewind(void* h);
bool disk_truncate(void* h);                                    // to nothing, writing starts at 0 again
bool disk_seek_end(void* h);
bool disk_touch(void* h, u64 filetime);                         // sets the last-write time
u32 disk_error();                                               // why the last of these failed

// A whole file (at most `max` bytes) in a malloc'd NUL-terminated buffer; null when missing / too big / unreadable.
char* disk_read_all(const char* path, u64 max, u32* len);

// ---- replacing a file ----------------------------------------------------------------------------------------------
// Creates "<target>.<16 hex>.tmp" next to the target (its folder too when missing), open for reading and writing.
// tmp8 holds PATH_CAP bytes. DISK_NONE + *code on failure.
void* disk_create_temp(const char* target, char* tmp8, u32* code);
// Closes h (always) and renames it over `to`, also while other processes have `to` open (they keep the old file).
// False + *code on failure (the caller deletes the temp file).
bool disk_move_temp(void* h, const char* tmp8, const char* to, u32* code);
// Temp file + rename. False with err set on failure (the target is untouched, the temp removed).
bool disk_write_atomic(const char* target, const void* data, u32 len, char* err, u32 cap);

// Block clones: `to` shares the blocks of `from` until one is written. The unit (bytes) of the file system holding
// `path`, 0 when it has none (ReFS; Btrfs, XFS, bcachefs).
u32 disk_clone_unit(const char* path);
bool disk_clone(void* from, u64 size, u32 unit, void* to);      // false: copy it instead (`to` may have garbage in it)

#ifdef __linux__
constexpr bool DISK_CAN_LINK = true;
#else
constexpr bool DISK_CAN_LINK = false;
#endif
bool disk_link_over(const char* from, const char* to, bool symbolic, u32* code);
bool disk_links(const char* path, u64* links);
bool disk_make_read_only(const char* path);
bool disk_read_only(void* h);
void disk_delete_read_only(const char* path);

// ---- logs ----------------------------------------------------------------------------------------------------------
// Open for appending (created when missing), shared with other appenders: every write goes to the end in one piece.
// can_rename: for disk_rename_open.
void* disk_open_append(const char* path, bool can_rename, u32* code);
// Renames the open file itself from `from` to `to` (replacing), not whatever is called `from` by now: two processes
// rotating the same log never push out the new one.
bool disk_rename_open(void* h, const char* from, const char* to);

// The build log: held by one writer at a time (disk_busy(*code) otherwise), readable by everybody.
enum DiskLogMode : u8 {
    DISK_LOG_READ,              // just read it (a dry run)
    DISK_LOG_WRITE,             // read + write, created when missing
    DISK_LOG_CLEAN,             // it must exist; nobody else, not even readers
};
void* disk_open_log(const char* path, DiskLogMode mode, u32* code);
// The log can be deleted while we still hold it, so that nobody gets in between.
#ifdef _WIN32
constexpr bool DISK_DELETE_WHILE_OPEN = false;
#else
constexpr bool DISK_DELETE_WHILE_OPEN = true;
#endif

}   // namespace sb
