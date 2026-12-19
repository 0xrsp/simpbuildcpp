#pragma once
// What the tests need from the system beyond src/os, the same on Windows and Linux; paths and commands that read the
// same in both. The only test file with <windows.h> is test_util.cpp.
#include "sb/base.h"
#include "zc/str.h"
#include <stdlib.h>
#include <string.h>

// A path, command line or expected text written the Windows way, as the host writes it: on Windows `s` itself, on
// Linux "C:\" and "K:\" become "/C/" and "/K/" (as long as before) and '\' becomes '/', except where it escapes
// something (before a space, '#', '"', '\' or a line end). Valid until 16 more calls.
const char* np(const char* s);

// A shell command doing the same on both: cmd.exe / sh.
#ifdef _WIN32
#define SH(win, posix) "cmd.exe /c " win
#define EOL "\r\n"                      // what its echo ends a line with
#else
#define SH(win, posix) "/bin/sh -c \"" posix "\""
#define EOL "\n"
#define _strdup strdup
#endif
#define SH_COPY(from, to) SH("type " from " > " to, "cat " from " > " to)
#define SH_SLEEP_COPY(from, to)                                                                                  \
    SH("ping -n 2 127.0.0.1 >nul & type " from " > " to, "sleep 1; cat " from " > " to)      // takes a second

// Paths that are refused everywhere: on another machine, a device.
#ifdef _WIN32
#define NETWORK_PATH "\\\\server\\share\\a.h"
#define DEVICE_PATH "\\\\.\\PhysicalDrive0"
#define DEVICE_PATH2 "\\??\\C:\\a.h"
#else
#define NETWORK_PATH "//server/share/a.h"
#define DEVICE_PATH "/dev/null"
#define DEVICE_PATH2 "/proc/self/environ"
#endif

u32 test_pid();
void env_set(const char* name, const char* value);      // null: unset
// Saves an environment variable on construction, restores it on destruction.
struct EnvKeep {
    char name[128];
    char* value;                // null: was unset
    explicit EnvKeep(const char* n);
    ~EnvKeep();
};

// A folder under the test's temp folder, created, spelled the way simpbuild spells it (long names).
bool test_dir(const char* name, char* out, u32 cap);
void set_mtime(const char* path, u64 filetime);         // a file or a folder
u64 unix_ms_now();
// The path of some file in dir ("" when there is none).
void any_file_in(const char* dir, char* out, u32 cap);
// Sends our stdout and stderr (and those of children that inherit them) to a file until done.
struct StdoutTo {
    void* old_out;
    void* old_err;
    void* file;
};
bool stdout_to(StdoutTo* s, const char* path);
void stdout_back(StdoutTo* s);
