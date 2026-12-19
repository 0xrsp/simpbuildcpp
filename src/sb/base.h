#pragma once
// Shared base of every area: digests, path helpers, raw stdout / stderr. UTF-8 everywhere; UTF-16 only at Win32 calls.
// System calls live in src/os only; what differs in plain path handling is decided by the few constants below.
#include "zc/types.h"
#include "zc/vec.h"
#include "zc/crypto.h"
#include <string.h>

namespace sb {

constexpr u32 PATH_CAP = 1024;                  // UTF-8 path buffers (bytes, NUL included)
// Stands for the worktree root in keys and stored text. '<' can't appear in a Windows path, so it never collides; on
// Linux text that has it already isn't stored (text_replace_path fails).
constexpr const char ROOT_TOKEN[] = "<root>";
constexpr u32 FORMAT_VERSION = 1;               // bump when keys or stored formats change

// ---- digests (SHA-256) ----------------------------------------------------------------------------------------
struct Digest {
    u8 b[32];
};
inline bool digest_eq(const Digest& a, const Digest& b) { return memcmp(a.b, b.b, 32) == 0; }

struct Hasher {
    BcrHash h;
    bool ok;
};
void hasher_begin(Hasher* h);
void hasher_bytes(Hasher* h, const void* p, u64 n);
void hasher_str(Hasher* h, const char* s);                  // length-prefixed: ("ab","c") != ("a","bc")
void hasher_str_n(Hasher* h, const char* s, u32 len);
void hasher_u64(Hasher* h, u64 v);
void hasher_digest(Hasher* h, const Digest& d);
Digest hasher_end(Hasher* h);                               // all-zero digest if BCrypt failed (never a valid key)
bool digest_is_zero(const Digest& d);
Digest digest_of(const void* p, u64 n);
void digest_hex(const Digest& d, char out[65]);
bool digest_parse(const char* hex, Digest* out);            // exactly 64 hex chars (upper or lower)

// ---- paths -------------------------------------------------------------------------------------------------------
// Windows paths: '\' (and '/' accepted), case-insensitive, drives, UNC, device names. Linux paths: '/' only ('\' is an
// ordinary character), exact case, one root.
#ifdef _WIN32
#define SB_SEP "\\"                             // the separator as a string literal, for formats
#define SB_EXE_EXT ".exe"                           // what a program's file name ends with
constexpr u32 PATH_ROOT_MAX = 3;                // "C:\": a path this short is a root (never a project, never cleaned)
inline bool is_sep(char c) { return c == '\\' || c == '/'; }
inline char path_fold(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
#else
#define SB_SEP "/"
#define SB_EXE_EXT ""
constexpr u32 PATH_ROOT_MAX = 1;                // "/"
inline bool is_sep(char c) { return c == '/'; }
inline char path_fold(char c) { return c; }     // the case as compared and hashed
#endif
constexpr char SEP = SB_SEP[0];
bool path_same(const char* a, const char* b);   // equal but for the case and the kind of separators (Windows)
bool path_same_n(const char* a, const char* b, u32 n);      // their first n bytes
// True when `path` is `dir` itself or inside it: compared like path_same, separator boundary checked
// ("C:\ab" is not under "C:\a"). *rest_off (may be null) = offset of the part after dir and its separator.
// Nothing is under "/" (it is nobody's project or output folder).
bool path_under(const char* path, const char* dir, u32* rest_off);
// In place: separators as SEP and repeated ones collapsed (a leading "\\" of a UNC path kept), "." segments removed,
// ".." segments resolved where possible (as text: on Linux "link/.." may be elsewhere, see path_dep in os.h), drive
// letter upper-cased, no trailing separator (except "C:\" and "/").
void path_normalize(char* p);
// Appends `text` to *out with every occurrence of path `from` replaced by `to`. Compared like path_same; an occurrence
// must not be followed by a path character other than a separator (so root "K:\a" doesn't match inside "K:\ab"), nor on
// Linux come after one (root "/a" doesn't match inside "/mnt/a"). Also matches the form with spaces escaped as "\ "
// (depfiles). out is NUL-terminated (count excludes the NUL).
bool text_replace_path(Vec<char>* out, const char* text, u32 len, const char* from, const char* to);
// Appends `s` (len bytes) to *out and keeps a NUL after the data (count excludes it). False on overflow / OOM.
bool vec_append(Vec<char>* out, const char* s, u32 len);
bool vec_append_str(Vec<char>* out, const char* s);
// Path & terminal safety helpers.
bool path_is_device(const char* p);                 // \\.\, \\?\, \??\ (either slash); Linux: in /dev, /proc, /sys
bool path_has_ctrl(const char* s);                  // any byte < 0x20 or 0x7F
bool path_is_reserved_name(const char* name);       // CON, PRN, AUX, NUL, COM1..9, LPT1..9 (ignoring ext / trailing dots)
bool path_has_reserved_component(const char* p);    // any path segment is a reserved Windows device name (Linux: never)
bool vec_append_sanitized(Vec<char>* out, const char* s, u32 len); // replaces control bytes (<0x20 except \n/\t, 0x7F) with '?'
// True when C/C++ source text [p, p + n) contains __DATE__, __TIME__, or __TIMESTAMP__ as an actual preprocessing
// token (ignoring comments, string/character literals, and longer identifiers like TOK___DATE__).
bool has_time_macro(const char* p, u32 n);

// ---- output --------------------------------------------------------------------------------------------------
// Raw bytes to our stdout / stderr handle (no CRT translation). Ninja captures these.
void out_write(const void* p, u32 n);
void err_write(const void* p, u32 n);
void err_printf(const char* fmt, ...) PRINTF_FMT(1, 2);     // "simpbuild: " prefix is the caller's job

// Monotonic milliseconds.
u64 now_ms();
// Wall clock as a Windows FILETIME value (100 ns since 1601), comparable with file mtimes.
u64 now_filetime();

}   // namespace sb
