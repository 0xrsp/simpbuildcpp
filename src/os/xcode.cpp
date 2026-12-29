// Xcode's compiler and SDK (os.h). /usr/bin/clang, ar and the others only look at which Xcode or Command Line Tools is
// chosen and start the real one from there. What this file reads is what they read, without starting anything.
#ifdef __APPLE__
#include "os/os.h"
#include "zc/fileio.h"
#include "zc/str.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace sb {

// ".../Contents/Developer" of an Xcode, or the Command Line Tools.
static bool developer_dir(char* out, u32 cap) {
    char p[PATH_CAP];
    if (env_get("DEVELOPER_DIR", p, sizeof(p)) && p[0]) {
        // The .app itself is allowed there too.
        return (path_join(out, cap, p, "Contents/Developer") && path_is_dir(out)) ||
               (path_is_dir(p) && str_copy(out, cap, p) == strlen(p));
    }
    const ssize_t n = readlink("/var/db/xcode_select_link", p, sizeof(p) - 1);      // xcode-select --switch
    if (n > 0) {
        p[n] = 0;
        if (path_is_dir(p)) return str_copy(out, cap, p) == strlen(p);
    }
    static const char* const PLACES[] = {"/Applications/Xcode.app/Contents/Developer", "/Library/Developer/CommandLineTools"};
    for (const char* d : PLACES)
        if (path_is_dir(d)) return str_copy(out, cap, d) == strlen(d);
    return false;
}

bool xcode_tool(const char* name, char* out, u32 cap) {
    if (cap) out[0] = 0;
    char dev[PATH_CAP], rel[256], path[PATH_CAP], other[64];
    if (env_get("TOOLCHAINS", other, sizeof(other)) || !developer_dir(dev, sizeof(dev))) return false;
    static const char* const BIN[] = {"Toolchains/XcodeDefault.xctoolchain/usr/bin", "usr/bin"};
    for (const char* bin : BIN) {
        if (snprintf(rel, sizeof(rel), "%s/%s", bin, name) >= (int)sizeof(rel)) return false;
        if (path_join(path, sizeof(path), dev, rel) && find_program(path, out, cap)) return true;
    }
    return false;
}

bool xcode_is_shim(const char* path) {
    char real[PATH_CAP], dir[PATH_CAP];
    if (!path_real(path, real, sizeof(real))) return false;
    path_dir_of(dir, sizeof(dir), real);
    return !strcmp(dir, "/usr/bin");
}

bool xcode_sdk(char* out, u32 cap) {
    if (cap) out[0] = 0;
    char p[PATH_CAP], dev[PATH_CAP];
    // (SDKROOT may also be a name such as "macosx": that is the one found below.)
    if (env_get("SDKROOT", p, sizeof(p)) && p[0] == '/' && path_is_dir(p)) return path_real(p, out, cap);
    if (!developer_dir(dev, sizeof(dev))) return false;
    static const char* const SDKS[] = {"Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk", "SDKs/MacOSX.sdk"};
    // The real path: with the Command Line Tools it has the version in it, so another SDK is another command line.
    for (const char* sdk : SDKS)
        if (path_join(p, sizeof(p), dev, sdk) && path_is_dir(p)) return path_real(p, out, cap);
    return false;
}

}   // namespace sb
#endif
