#pragma once
// clang-cl command lines (DESIGN.md §4): parse + classify, key material, the command actually run, depfiles.
#include "sb/base.h"

namespace sb {

enum CcLang : u8 { LANG_C, LANG_CXX };
enum CcPch : u8 {
    PCH_NONE,
    PCH_CREATE,                 // /Yc[hdr] + /Fp: not cacheable, but src_index / obj / depfile are filled like a
                                // cacheable command's (the driver compiles it and writes the PCH key, DESIGN.md §9.2)
    PCH_USE,                    // /Yu[hdr] + /Fp: cacheable (the driver adds the PCH key to key1)
};

struct CcArgs {
    Vec<char*> argv;            // expanded (response files inlined); argv[0] = the compiler as given. Owned (malloc).
    Vec<u8> skip;               // per argv index: 1 = output / dependency argument (see cc_hash_args, cc_run_cmdline)
    bool cacheable;
    char why[160];              // passthrough reason when !cacheable ("no -c", "/Y- (PCH)", "2 sources", ...)
    i32 src_index;              // argv index of the one source; -1 when !cacheable (unless PCH_CREATE)
    u8 lang;                    // CcLang: /Tc /TC -x c / .c = C; /Tp /TP -x c++ / anything else = C++
    char obj[PATH_CAP];         // object output as given: /Fo<x>, /Fo: <x>, -o <x>, else derived "<stem>.obj";
                                // a /Fo naming a directory (trailing separator) gets "<stem>.obj" appended
    char depfile[PATH_CAP];     // -MF value ("" = the caller asked for no depfile)
    char dep_target[PATH_CAP];  // -MT / -MQ value ("" = none given)
    bool dep_quote;             // true when -MQ was given (escape $, #, spaces in depfile target)
    bool show_includes;         // /showIncludes given (left in the run command; its output is replayed verbatim)
    bool has_time_macro_define; // a -D / /D define mentions __DATE__ / __TIME__ / __TIMESTAMP__
    u8 pch;                     // CcPch. /Yc /Yu /Fp stay in the run command and in the key (as path options)
    char pch_path[PATH_CAP];    // PCH_CREATE / PCH_USE: the .pch as clang-cl names it: the last /Fp<x> / /Fp:<x> /
                                // /Fp: <x> value, ".pch" appended when its file name has no extension; else ""
};

// Parses argv[0..argc) (argv[0] = compiler). `@file` response files are expanded (path relative to cwd; UTF-8 or
// UTF-16 LE with BOM; Windows quoting rules), recursively up to depth 8. Options may use '/' or '-'; clang driver
// options may come wrapped as /clang:<opt> or -clang:<opt> (e.g. "-clang:-MD", "-clang:-MF<file>",
// "-clang:-MT<target>"). Everything after "--" is an input. Fills `cacheable` / `why` per DESIGN.md §4, `pch` /
// `pch_path` per §9.2 (/Y-, /Yc or /Yu without /Fp, /Fp alone, both /Yc and /Yu: passthrough).
// Returns false only when a response file can't be read (err filled); everything else is a classification.
bool cc_parse(CcArgs* a, int argc, const char* const* argv, const char* cwd, char* err, u32 cap);
void cc_free(CcArgs* a);

// Adds the key material of the arguments to h: every argument except argv[0], the source, the "--" separator and
// the arguments marked in `skip` (object output, /Fd, -MD, -MF, -MT, -MQ and their separate values), in order,
// each one with `root` replaced by ROOT_TOKEN (text_replace_path). root may be null (nothing replaced).
void cc_hash_args(const CcArgs* a, const char* root, Hasher* h);

struct RunSpec {
    const char* obj;            // object path to write (/Fo<obj>)
    const char* depfile;        // always set: the caller's -MF path or a temp one
    const char* dep_target;     // -MT value
    const char* root;           // non-null: add the remap flags for this root (DESIGN.md §3)
    const char* object_name;    // non-null: also -Xclang -object-file-name=<it> right after /Fo (the object is
                                // written elsewhere but must name this path: cc --prewarm)
    bool dep_quote;             // true: emit -clang:-MQ instead of -clang:-MT
};
// Appends the command line actually run (Windows quoting, zc/proc.h cmdline_arg) to *cmdline: argv[0] and every
// argument not marked in `skip`, in their order, except that these are inserted right before "--" (or before the
// source when there is no "--"):
//     /Fo<obj>  -clang:-MD  -clang:-MF<depfile>  -clang:-MT<dep_target>
//     [/Brepro  -clang:-ffile-prefix-map=<root>\=  -clang:-gno-codeview-command-line  -clang:-fdebug-compilation-dir=.]
// so the source stays last, as CMake / Ninja put it.
void cc_run_cmdline(const CcArgs* a, const RunSpec* rs, Vec<char>* cmdline);

// Parses a Make-style depfile as clang writes it ("target: dep dep \<newline> dep"; "\ " = space, "\#" = '#',
// "$$" = '$'; CRLF or LF; several rules allowed). Appends every dependency (not the targets) as a malloc'd string,
// in order, duplicates removed. False when the text isn't a depfile.
bool depfile_parse(const char* text, u32 len, Vec<char*>* deps);
// Escapes a path for a depfile (space -> "\ ", '#' -> "\#", '$' -> "$$"), appended to *out.
void depfile_escape(Vec<char>* out, const char* path);

void str_list_free(Vec<char*>* v);  // frees every string and the vector

}   // namespace sb
