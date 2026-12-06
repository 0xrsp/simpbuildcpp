#pragma once
// Shared base of every area: digests, path helpers, raw stdout / stderr. UTF-8 everywhere; UTF-16 only at Win32 calls.
#include "zc/types.h"
#include "zc/vec.h"
#include "zc/crypto.h"
#include <string.h>

namespace sb {

constexpr u32 PATH_CAP = 1024;                  // UTF-8 path buffers (bytes, NUL included)
// Stands for the worktree root in keys and stored text. '<' can't appear in a Windows path, so it never collides.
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
inline bool is_sep(char c) { return c == '\\' || c == '/'; }
// True when `path` is `dir` itself or inside it: ASCII case-insensitive, '/' == '\', separator boundary checked
// ("C:\ab" is not under "C:\a"). *rest_off (may be null) = offset of the part after dir and its separator.
bool path_under(const char* path, const char* dir, u32* rest_off);
// In place: '/' -> '\', repeated separators collapsed (a leading "\\" of a UNC path kept), "." segments removed,
// ".." segments resolved where possible, drive letter upper-cased, no trailing separator (except "C:\").
void path_normalize(char* p);
// Appends `text` to *out with every occurrence of path `from` replaced by `to`. Matching is ASCII case-insensitive and
// treats '/' and '\' as equal; an occurrence must not be followed by a path character other than a separator
// (so root "K:\a" doesn't match inside "K:\ab"). Also matches the form with spaces escaped as "\ " (depfiles).
// out is NUL-terminated (count excludes the NUL).
bool text_replace_path(Vec<char>* out, const char* text, u32 len, const char* from, const char* to);
// Appends `s` (len bytes) to *out and keeps a NUL after the data (count excludes it). False on overflow / OOM.
bool vec_append(Vec<char>* out, const char* s, u32 len);
bool vec_append_str(Vec<char>* out, const char* s);
// Path & terminal safety helpers.
bool path_is_device(const char* p);                 // \\.\, \\?\, \??\ (either slash)
bool path_has_ctrl(const char* s);                  // any byte < 0x20 or 0x7F
bool path_is_reserved_name(const char* name);       // CON, PRN, AUX, NUL, COM1..9, LPT1..9 (ignoring ext / trailing dots)
bool path_has_reserved_component(const char* p);    // any path segment is a reserved Windows device name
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
