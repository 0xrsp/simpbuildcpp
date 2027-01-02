# simpbuild

A compiler cache, machine-wide job limiter and build tool for `clang-cl` + `lld` projects on Windows and `clang` projects
on Linux and macOS. Use it as a compiler launcher under CMake + Ninja, or build directly from a small manifest with
`simpbuild build`.

- **Shared cache across git worktrees.** Objects are compiled worktree-independently (the root is remapped out of the
  object), so a fresh worktree reuses objects already built anywhere else on the machine.
- **Machine-wide job limit.** Every compile and link acquires one of N shared slots (`max(1, cores - 2)` by default),
  regardless of each Ninja's `-j`. Concurrent builds share the CPU instead of thrashing.
- **Safe by default.** On any internal error (unreadable cache, full disk, unrecognized flag), the compiler runs
  untouched. Cached objects are reused only when every input file matches.

Architecture and design details: [docs/DESIGN.md](docs/DESIGN.md).

## Build and install

Requires Windows x64, [LLVM](https://github.com/llvm/llvm-project/releases) (`clang-cl`, `lld-link` on `PATH`), and
MSVC headers/libraries + Windows SDK. [libzcomms](https://github.com/0xrsp/libzcomms) is a git submodule — clone with
`--recursive` or run `git submodule update --init`.

simpbuild builds itself from [simpbuild.sb](simpbuild.sb), so it needs a `simpbuild.exe` to start from, and one that
knows the manifest's `when` lines: release 0.3.1 and the `bootstrap` branch (CMake + Ninja: `cmake --preset release`,
`cmake --build --preset release`, then `build\release\simpbuild.exe`) are too old and stop with "unknown statement
'when'". From those, go through commit 731beb3, which knows `when` without using it:

```
git checkout 731beb3
git submodule update --init
simpbuild build -c release
```

Keep the `build\sb-release\simpbuild.exe` this makes (it says 0.3.1 too), go back to your branch, run
`git submodule update` again and build with that one:

```
simpbuild build -c release
build\sb-release\simpbuild-tests.exe
```

Copy `build\sb-release\simpbuild.exe` to a directory on `PATH` (it can't overwrite itself while running: rename the old
one first if the build runs from it). `simpbuild version` should print `simpbuild 0.3.1`.

### Linux

Requires clang (with the linker and C++ headers it uses; `lld` is optional). `tools/bootstrap.sh` builds simpbuild without
having one, then lets it build itself:

```
tools/bootstrap.sh
build/sb-release/simpbuild build -c release simpbuild-tests && build/sb-release/simpbuild-tests
```

Install it (this also works while builds run):

```
install -m 755 build/sb-release/simpbuild ~/.local/bin/simpbuild.new && mv ~/.local/bin/simpbuild.new ~/.local/bin/simpbuild
```

Worktrees share their objects with the cache as read-only hard links, and objects that none of them uses are compressed
([docs/DESIGN.md §15](docs/DESIGN.md)). Coming from a version without that, run `simpbuild trim` once to convert the cache, and
don't go back to the older one: it can't rebuild a linked object. `SIMPBUILD_LINKS=0` turns the links off instead. The rest of this page is written for Windows: on Linux the
default target is the machine itself, `clang` / `clang++` compiles are cached (`gcc` and `clang-cl` run uncached), and
nothing has to be told where the sources are when linking. All differences: [docs/DESIGN.md §13](docs/DESIGN.md).

### macOS

Requires Xcode or the Command Line Tools (`xcode-select --install`), macOS 11 or newer. The rest is as on Linux:

```
tools/bootstrap.sh
build/sb-release/simpbuild build -c release simpbuild-tests && build/sb-release/simpbuild-tests
```

New, and so far only compiled and linked from Linux, not run on a Mac: [docs/DESIGN.md §14](docs/DESIGN.md).

## Using with CMake

### Option 1: `cmake/simpbuild.cmake` (recommended)

Copy [cmake/simpbuild.cmake](cmake/simpbuild.cmake) into your project and include it after `project()` and before the
first target:

```cmake
project(myproj LANGUAGES C CXX)
include(cmake/simpbuild.cmake)
```

When `simpbuild` is on `PATH` (or `SIMPBUILD_EXE` is set) and `SIMPBUILD` is `ON` (default), it:

- sets `CMAKE_C_COMPILER_LAUNCHER` / `CMAKE_CXX_COMPILER_LAUNCHER` to `simpbuild;cc;--root=${CMAKE_SOURCE_DIR}`,
- adds `/PDBSOURCEPATH:${CMAKE_SOURCE_DIR}` to exe / DLL links (`lld-link`),
- wraps links and archives with `simpbuild run --` (`RULE_LAUNCH_LINK`) so they share the job limit.

Pass `-DSIMPBUILD=OFF` to disable it. If `simpbuild` is not on `PATH`, the project builds normally.

### Option 2: `CMakePresets.json` only

```json
"cacheVariables": {
  "CMAKE_C_COMPILER_LAUNCHER": "simpbuild;cc;--root=${sourceDir}",
  "CMAKE_CXX_COMPILER_LAUNCHER": "simpbuild;cc;--root=${sourceDir}",
  "CMAKE_EXE_LINKER_FLAGS_INIT": "/PDBSOURCEPATH:${sourceDir}",
  "CMAKE_SHARED_LINKER_FLAGS_INIT": "/PDBSOURCEPATH:${sourceDir}"
}
```

With this setup `simpbuild` must be on `PATH`, and link steps do not acquire a job slot (`RULE_LAUNCH_LINK` is a CMake
property, not a cache variable).

> **`/PDBSOURCEPATH` is required.** Cached objects store source paths relative to the worktree root (`src\a.cpp`), and
> the linker resolves them back to absolute paths via `/PDBSOURCEPATH`. Without it, debuggers will not find source
> files from the PDB.

## Commands

| Command | Description |
|---|---|
| `simpbuild cc [--root=<dir>] <compiler> <args...>` | Compile through the cache (invoked by CMake) |
| `simpbuild run [--] <command...>` | Run any command under one machine-wide job slot |
| `simpbuild stats` | Show cache size, hit/miss/passthrough counts, hit rate and time saved |
| `simpbuild clear` | Delete all cached objects and manifests |
| `simpbuild trim [--max-size <size>]` | Evict least-recently-used entries down to `<size>` (default: size limit) |
| `simpbuild config` | Show cache dir, limits, detected root and toolchain fingerprint |
| `simpbuild build [options] [targets]` | Build directly from a `.sb` manifest |
| `simpbuild version`, `simpbuild help` | Print version or usage |

## Building without CMake (`simpbuild build`)

Projects described by a `*.sb` manifest build with no configure step and no generated build files. The manifest is
parsed on every invocation (a few milliseconds), every compile goes through the cache and job slots, and `.sb_log` in
the build directory tracks incremental state. See [docs/DESIGN.md §10](docs/DESIGN.md) for the full manifest language
(flag sets, static libs, exes, DLLs, custom commands, globs, `public` / `private` usage requirements, and precompiled
headers).

```
simpbuild build -f projects\sane-win-term.sb -S ..\sane-win-term -c debug
simpbuild build -f projects\lw-github-gui.sb -S ..\lw-github-gui -c release lw-gh-tests
```

Key flags: `-f <sb>` manifest path, `-S <src>` source root (default: manifest directory), `-B <dir>` build directory
(default: `<src>\build\sb-<config>`), `-c <config>`, `-j N`, `-k`, `-v`, `--no-cache`, `--clean`, `--compdb`.
`compile_commands.json` is written to the build directory, and `/PDBSOURCEPATH` is added automatically. Example
manifests live in [projects/](projects).

```
lib core
    src src/core/*.cpp
    public include src
    use base_flags

exe app windows
    src src/app/*.cpp src/app/app.rc
    use core
    syslibs d3d11 dxgi
    pch <windows.h> <atomic>
```

## Environment variables

| Variable | Default | Description |
|---|---|---|
| `SIMPBUILD_DIR` | `%LOCALAPPDATA%\simpbuild`; Linux, macOS: `$XDG_CACHE_HOME/simpbuild`, else `~/.cache/simpbuild` | Cache directory |
| `SIMPBUILD_MAX_SIZE` | `20G` | Cache size limit (`512M`, `20G`, ...); auto-trims to 90% when exceeded |
| `SIMPBUILD_JOBS` | `max(1, cores - 2)` | Machine-wide job slots (`1..64`) |
| `SIMPBUILD_SLOT_NAME` | `simpbuild-slot` | Slot mutex prefix (different prefixes use separate pools) |
| `SIMPBUILD_ROOT` | auto (`.git`) | Worktree root when `--root=` is omitted |
| `SIMPBUILD_REMAP` | `1` | Set to `0` to disable root remapping (no cross-worktree sharing) |
| `SIMPBUILD_CLONE` | `1` | Set to `0` to disable Copy-on-Write block cloning (ReFS; Linux: btrfs, XFS) |
| `SIMPBUILD_LINKS` | `1` | Linux: set to `0` to copy objects instead of hard-linking them between cache and worktrees |
| `SIMPBUILD_DISABLE` | `0` | Set to `1` to bypass cache, job slots and logging |

## What is cached

A compile is cached when it compiles (`-c`) a single C/C++ source file to an object, including `/Yu` PCH consumers
(keyed on the `.sbkey` sidecar written alongside the `.pch` by `/Yc`). Everything else runs as given under a job slot
and counts as *passthrough* in `simpbuild stats`: preprocessing (`/E`, `/P`), PCH creation (`/Yc`), listings (`/FA`),
`/analyze`, multi-source compiles, `/link`, etc. Failed compiles are never cached.

Results are used but not stored when a source or header under the root:

- was modified less than 100 ms before the compile started (guarding against concurrent editor writes), or
- contains `__DATE__`, `__TIME__` or `__TIMESTAMP__`.

## Caveats

- **`clang-cl` only.** Adds clang driver options (`/clang:-ffile-prefix-map=...`, `/clang:-fdebug-compilation-dir=.`,
  `/Brepro`). `cmake/simpbuild.cmake` is a no-op for other compilers.
- **Root-relative paths in objects.** `__FILE__`, `assert` messages and debug info use root-relative paths
  (`src\a.cpp`), and `/Fo` paths under the build dir are made relative to it. `/Brepro` makes objects deterministic.
- **`/PDBSOURCEPATH` required** on every exe / DLL link (see above).
- **Cache key inputs.** Hits require matching compiler, include dirs, relevant environment variables (`INCLUDE`,
  `EXTERNAL_INCLUDE`, `CL`, `_CL_`, `CCC_OVERRIDE_OPTIONS`, Visual Studio / SDK vars), arguments, and full content
  hashes for files under the root. External headers (MSVC, Windows SDK, LLVM) are keyed by path, size and mtime.
- **Per-user trust boundary.** Do not share `SIMPBUILD_DIR` with untrusted users; anyone with write access to the cache
  can supply arbitrary objects.
