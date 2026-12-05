# simpbuild

A compiler cache and machine-wide job limit for clang-cl + lld builds on Windows (CMake + Ninja).

- **One cache for every git worktree.** Objects are compiled worktree-independent (the root is remapped out of the
  object), so a new worktree of a project that was built anywhere else on the machine gets its objects from the cache
  instead of recompiling them.
- **Job limit across builds.** Every compile and link waits for one of N machine-wide slots (N = logical cores by
  default), whatever `-j` each Ninja uses. Several builds running at once share the CPU instead of thrashing it.
- **Safe by default.** If something internal fails (unreadable cache, full disk, an option it doesn't understand), it
  runs the compiler exactly as given. A cached result is used only when every input file still matches.

How it works: [docs/DESIGN.md](docs/DESIGN.md).

## Install

You need [LLVM](https://github.com/llvm/llvm-project/releases) (`clang-cl`, `lld-link` on `PATH`), CMake ≥ 3.29,
Ninja and the MSVC headers / libraries + Windows SDK. libzcomms is a git submodule (clone with `--recursive`, or run
`git submodule update --init`).

```
cmake --preset release
cmake --build --preset release
build\release\simpbuild-tests.exe
```

Copy `build\release\simpbuild.exe` to a directory on `PATH`. `simpbuild version` should print `simpbuild 0.1.0`.

## Enable it in a project

### With `cmake/simpbuild.cmake`

Copy [cmake/simpbuild.cmake](cmake/simpbuild.cmake) into the project and include it after `project()` and before
the first target:

```cmake
project(myproj LANGUAGES C CXX)
include(cmake/simpbuild.cmake)
```

When `simpbuild` is on `PATH` (or `SIMPBUILD_EXE` is set) and the `SIMPBUILD` option is on (the default), it:

- sets `CMAKE_C_COMPILER_LAUNCHER` / `CMAKE_CXX_COMPILER_LAUNCHER` to `simpbuild;cc;--root=${CMAKE_SOURCE_DIR}`,
- adds `/PDBSOURCEPATH:${CMAKE_SOURCE_DIR}` to exe / DLL links (lld-link),
- runs links and archives through `simpbuild run --` (`RULE_LAUNCH_LINK`), so they take a job slot too.

Configure with `-DSIMPBUILD=OFF` to build without it. Without simpbuild on `PATH`, the project builds as before.

### With CMakePresets.json only

```json
"cacheVariables": {
  "CMAKE_C_COMPILER_LAUNCHER": "simpbuild;cc;--root=${sourceDir}",
  "CMAKE_CXX_COMPILER_LAUNCHER": "simpbuild;cc;--root=${sourceDir}",
  "CMAKE_EXE_LINKER_FLAGS_INIT": "/PDBSOURCEPATH:${sourceDir}",
  "CMAKE_SHARED_LINKER_FLAGS_INIT": "/PDBSOURCEPATH:${sourceDir}"
}
```

This way simpbuild must be on `PATH` (the build fails otherwise), and links don't take a job slot (`RULE_LAUNCH_LINK`
is a CMake property, not a variable).

**`/PDBSOURCEPATH` is required.** Cached objects name their sources relative to the worktree root (`src\a.cpp`); the
linker turns them back into absolute paths (`K:\src\myproj-wt3\src\a.cpp`) with it. Without it, the PDB names
`C:\src\a.cpp` and debuggers don't find the sources.

## Commands

| command | what |
|---|---|
| `simpbuild cc [--root=<dir>] <compiler> <args...>` | compile through the cache (what CMake runs) |
| `simpbuild run [--] <command...>` | run any command under one job slot |
| `simpbuild stats` | cache size, objects, hits / misses / passthroughs, hit rate, average hit and miss time, time saved |
| `simpbuild clear` | delete every cached object and manifest |
| `simpbuild trim [--max-size <size>]` | delete the least recently used objects down to `<size>` (default: the size limit) |
| `simpbuild config` | cache dir, size limit, job slots, root of the current directory, clang-cl and its toolchain fingerprint |
| `simpbuild serve [--detach \| --stop \| --status]` | compile on save (below) |
| `simpbuild version`, `simpbuild help` | |

## Compile on save: `simpbuild serve`

```
simpbuild serve --detach      # start one in the background (does nothing if one runs)
simpbuild serve --status      # records, watched roots, prewarms done / failed / running / queued, last errors
simpbuild serve --stop
simpbuild serve               # the same daemon in the foreground (Ctrl-C stops it; prints every prewarm)
```

While it runs, every cached `simpbuild cc` (hit or miss) tells it what it compiled and what that depended on. When
you save a file one of those compiles depends on, the daemon recompiles the affected objects in the background
(`simpbuild cc --prewarm`, below-normal priority, at most half the job slots) into the cache only: your build dir is
not touched, and the next build finds them as cache hits. It starts about 2 s after the last save (results built from
files younger than that aren't stored), newest change first.

- One daemon per user and cache dir. Nothing depends on it: without it everything works as before.
- It watches the worktree roots it has seen, recursively; changes under `build*` directories and `.git`, and to
  `.obj .d .pch .tmp .sbkey .res .lib .exe .pdb .ilk` files, are ignored. It holds no file open there except the
  directory watch handles (they don't block deleting, renaming or writing anything).
- The prewarm runs with the environment variables of the build that recorded the compile (`PATH`, `INCLUDE`, `CL`,
  ...), so it computes the same key.
- Records live in memory only (latest per object, at most 20000); after a restart they come back with the next build.

## Environment

| variable | default | |
|---|---|---|
| `SIMPBUILD_DIR` | `%LOCALAPPDATA%\simpbuild` | cache directory |
| `SIMPBUILD_MAX_SIZE` | `20G` | cache size limit (`512M`, `20G`, ...); trimmed automatically to 90 % when over |
| `SIMPBUILD_JOBS` | logical cores | number of machine-wide job slots (1..64) |
| `SIMPBUILD_SLOT_NAME` | `simpbuild-slot` | name prefix of the slot mutexes (builds with different prefixes don't share slots) |
| `SIMPBUILD_ROOT` | | worktree root when there is no `--root=` (else the nearest ancestor of the build dir holding `.git`) |
| `SIMPBUILD_REMAP` | `1` | `0`: don't remap the root; objects then aren't shared across worktrees |
| `SIMPBUILD_DISABLE` | | `1`: run every command as given (no cache, no job slot, no log) |

## What is cached

A compile is cached when it is `-c` of exactly one C / C++ source to an object. Everything else runs as given (still
under a job slot) and shows as *passthrough* in `simpbuild stats`: preprocessing (`/E`, `/P`), PCH (`/Yc`, `/Yu`),
listings (`/FA`), `/analyze`, several sources, `/link`, ... Compile errors are never cached.

A result is not stored (but the compile runs and its result is used) when a source or header under the root:

- was modified less than 2 s before the compile started (an editor may still be writing it),
- uses `__DATE__`, `__TIME__` or `__TIMESTAMP__`.

## Caveats

- **clang-cl only.** The launcher adds clang driver options (`/clang:-ffile-prefix-map=...`,
  `/clang:-fdebug-compilation-dir=.`, `/Brepro`); `cmake/simpbuild.cmake` does nothing for other compilers.
- **Root-relative paths in objects.** `__FILE__`, `assert` messages and debug info name sources relative to the root
  (`src\a.cpp`), and `/Fo` paths under the build dir are passed relative to it. `/Brepro` makes objects
  deterministic (no timestamp).
- **`/PDBSOURCEPATH`** is needed on every exe / DLL link (see above).
- **The cache is trusted for correctness only through its keys.** A result is used when the compiler, its include
  directories, the environment variables `INCLUDE`, `EXTERNAL_INCLUDE`, `CL`, `_CL_`, `CCC_OVERRIDE_OPTIONS` and the
  Visual Studio / SDK ones, the arguments and the content of every source and header under the root match.
  Headers outside the root (SDK, MSVC, LLVM) are identified by path, size and modification time.
- **The cache is per user and machine.** Don't share `SIMPBUILD_DIR` with users you don't trust: anyone who can
  write to it can plant objects.
