# simpbuild — design

A build accelerator for the clang-cl + lld projects in `K:\source` (lw-github-gui, peregrine-decomp, multi-acc-ade,
sane-win-term). Phase 1 is a compiler cache + machine-wide job limit that plugs into the existing CMake + Ninja builds
as a compiler launcher. Later phases replace CMake + Ninja for these projects (§8).

## 1. Why (measured 2026-12-05, 16 cores)

| project | compiles | CPU (debug, full) | wall |
|---|---|---|---|
| lw-github-gui | 168 | 47 s | 7.7 s |
| sane-win-term | 115 | 82 s | 11 s |
| peregrine-decomp | 781 (+~1300 fixture steps) | 1264 s | 44 s |
| multi-acc-ade | 473 | 1028 s | 52 s |

- CMake + Ninja overhead is noise: ninja no-op 0.13–0.26 s, glob check ~0.15 s, reconfigure 0.5–1.3 s.
- A typical TU is 75–140k preprocessed lines, ~92–95 % Windows SDK + MSVC STL; parse + sema is 60–95 % of a debug
  compile. (Fix: PCH / header hygiene — project-side work, not this tool.)
- 67 git worktrees across the four repos (40 in multi-acc-ade). Every new worktree is a cold full build of code that
  has already been compiled elsewhere on this disk. **This is the waste simpbuild removes first.**
- Agents build in parallel: several `ninja -j18` at once on 16 cores thrash. A machine-wide job limit fixes that.

## 2. Phase 1: `simpbuild cc` (compiler launcher)

```
CMAKE_C_COMPILER_LAUNCHER   = simpbuild;cc
CMAKE_CXX_COMPILER_LAUNCHER = simpbuild;cc
```
Ninja then runs `simpbuild cc <clang-cl.exe> <args...>` for every compile. simpbuild:

1. Parses the clang-cl command line (§4). Anything it can't cache exactly runs **passthrough** (still under the job
   limit, never cached).
2. Finds the worktree **root** (`--root=<dir>`, else `SIMPBUILD_ROOT`, else the nearest ancestor of the cwd holding a
   `.git` dir or file), long-path form.
3. Computes the **direct key** `key1` = H(format version, toolchain fingerprint (§5), normalized args (root → `<root>`),
   cwd relative to root, source identity).
4. Looks up the **manifest** for `key1`: up to 16 entries, each a list of (dependency path, identity) + a result key.
   The first entry whose every dependency still has the recorded identity is a hit.
5. **Hit**: copy the cached object to the `/Fo` path, write the depfile (if the caller asked for one) and replay the
   compiler's output, both with `<root>` replaced by this worktree's root. No job slot is taken.
6. **Miss**: take a job slot (§6), run the compiler with the remap flags (§3) and a depfile, release the slot. On
   success read the depfile, compute every dependency's identity, store the object + normalized output + normalized
   depfile under `result = H(key1, deps)` and add the entry to the manifest. Then give the caller exactly what the
   compiler would have produced.

**File identity**: a file under the root = SHA-256 of its content (worktree-independent, small files). Outside the
root (SDK, MSVC, LLVM headers) = H(path, size, mtime) — immutable in practice, no read needed.

Not stored (still compiled, result returned): a dependency under the root modified less than 2 s before the compile
started (racing an editor), a source / header under the root using `__DATE__`, `__TIME__` or `__TIMESTAMP__`, a
non-zero exit (errors aren't cached).

## 3. Worktree-independent objects (verified)

Added to every cached compile when a root is known:
```
/Brepro  /clang:-ffile-prefix-map=<root>\=  /clang:-gno-codeview-command-line  /clang:-fdebug-compilation-dir=.
```
Checked on clang-cl 23.1.5: the same source compiled in two worktrees gives **byte-identical** `.obj` files (no root in
CodeView file names, `S_OBJNAME`, `LF_BUILDINFO` or `__FILE__`). Source paths in the object are root-relative
(`src\a.cpp`), so the link must say where the root is:
```
/PDBSOURCEPATH:<root>        (lld-link; without it the PDB names C:\src\a.cpp)
```
`cmake/simpbuild.cmake` adds it. Side effects: `__FILE__` / `assert` text is root-relative; the `/Fo` path is made
relative to the cwd (an absolute one would land in `S_OBJNAME`). Requires the root path in the same case as the
compile command uses (taken from the source path).

Notes: clang-cl's `/Zi` == `/Z7` (debug info in the `.obj`, `/Fd` ignored), so objects are self-contained.
`/showIncludes` goes to stdout. CMake ≥ 3.29 uses `-clang:-MD -clang:-MT<obj> -clang:-MF<depfile>` (ninja
`deps = gcc`), not `/showIncludes`; both are supported.

## 4. Command line (clang-cl)

- `@file` response files are expanded (UTF-8 / UTF-16 LE with BOM, Windows quoting rules).
- **`/MD` `/MT` `/MDd` `/MTd` are the CRT choice in clang-cl**, not depfile options: dependency options exist only
  wrapped (`-clang:-MD`, `/clang:-MF<file>`, a value may also come as the next `-clang:<value>`). `-MMD` = `-MD`.
- Options start with `/` or `-`. Values may be joined (`/Fofoo.obj`, `-Ifoo`, `-imsvcfoo`) or separate (`-I foo`,
  `/Fo: foo`, `-Xclang x`, `-o foo`). `/clang:<opt>` and `-clang:<opt>` wrap a clang driver option. Everything after
  `--` is an input.
- **Cacheable**: `-c` / `/c`, exactly one C / C++ source, an object output (`/Fo`, `-o`, or the default
  `<stem>.obj`).
- **Passthrough**: no `-c`, several sources, `/E` `/EP` `/P` `/Zs` `-fsyntax-only`, `/Yc` `/Yu` `/Fp` (PCH, phase 2),
  `/FA*` `/Fa` `/Fe` `/Fm` `/Fi` `/sourceDependencies` `/doc` `/analyze` `-ftime-trace*` `--analyze` `-save-temps`
  `-fmodules*` `/link` `-MD` without `-MF`, `-M` `-MM`, `-fcrash-diagnostics-dir`, unknown `@` failures.
- Key: every argument except the compiler path (fingerprinted instead), the source (identity instead), `/Fo` / `-o`,
  `/Fd`, `-MD`, `-MF`, `-MT`, `-MQ` (all handled separately), with the root replaced by `<root>` and the
  remaining absolute cwd-relative paths kept as given.

## 5. Toolchain fingerprint

H(compiler path, size, mtime; the `-internal-isystem` dirs `clang-cl -###` reports; env `INCLUDE`
`EXTERNAL_INCLUDE` `VCToolsInstallDir` `WindowsSdkDir` `WindowsSDKVersion` `VCINSTALLDIR`). The `-###` run (~50 ms) is
cached in `<cache>\tc\`, keyed by compiler identity + env, and redone when the mtime of any parent or grandparent of
those include dirs changes (a new SDK / MSVC version appears next to the old one: `...\MSVC\<ver>\include` → watch
`...\MSVC`). Also hashed: `-triple`, `-resource-dir`, `-fms-compatibility-version`, env `CL` `_CL_` `CPATH`
`C_INCLUDE_PATH` `CPLUS_INCLUDE_PATH`. Only one process per toolchain runs `-###` at a time (named mutex
`Local\simpbuild-tc-<key>`): with an empty cache every compile of a starting build would otherwise run it at once —
measured, that alone made a cold sane-win-term build ~60 % slower than plain.

## 6. Job slots

N named mutexes `Local\simpbuild-slot-<i>` (N = `SIMPBUILD_JOBS`, default = logical cores; the name prefix is
`SIMPBUILD_SLOT_NAME`, default `simpbuild-slot`, so tests never share slots with real builds). A compile (miss or
passthrough) waits on all of them with `WaitForMultipleObjects` (any); an abandoned mutex (crashed holder) counts as
acquired. Every build of every worktree / agent on the machine shares the same N slots, whatever `-j` Ninja uses.
`simpbuild run -- <cmd...>` runs any command under one slot (links: CMake `RULE_LAUNCH_LINK`).

## 7. Cache layout

`SIMPBUILD_DIR`, default `%LOCALAPPDATA%\simpbuild`:
```
m\<2 hex>\<key1 hex>            manifest (text, format in src/cache/store.h)
r\<2 hex>\<result hex>.obj      object
r\<2 hex>\<result hex>.out      "simpbuild-result 1 <obj size> <obj sha256>" (checked on every get: a torn
                                object is a miss), then the driver's blob: output + dependency list, root → <root>
tc\<hex>                        toolchain fingerprints
log\events.log                  one line per invocation (stats source; rotated at 8 MB)
```
All writes are temp file + rename; the rename uses POSIX semantics (`FileRenameInfoEx`, NTFS, Windows 10 1809+) so it
replaces a target another process has open, falling back to retried `MoveFileExW`. Objects are copied with a fresh
mtime (Ninja must see the output newer than its inputs). On a hit the depfile is rebuilt from the stored dependency
list with the caller's `-MT` target (Ninja rejects a depfile naming another target). A hit touches the object's mtime (LRU). Size limit
`SIMPBUILD_MAX_SIZE` (default 20 GB): roughly every 200th store runs a trim to 90 % of it, oldest objects first.
Commands: `simpbuild stats | clear | trim [--max-size N] | config | version | help`.

## 8. Results (2026-12-05, `tools/bench.ps1`: two copies of the project, wt2 built after wt1 filled the cache)

| project | plain | cold (empty cache) | warm (new worktree) | tests from the warm build |
|---|---|---|---|---|
| sane-win-term (debug) | 14.1 s | 13.9 s | 4.6 s | 100 / 100 pass |
| lw-github-gui (debug) | 9.1 s | 14.8 s ¹ | 3.3 s | 205 / 205 pass |

¹ before the single `-###` fix (§5). A clean rebuild of the same tree from the cache: 1.5–2.9 s vs ~9 s. Average hit
21–88 ms (process start + header stats + object copy). PDBs of warm builds name only wt2's sources. The machine was
shared with other work: single runs vary ±30 %.

## 9. Later phases

- **Phase 2**: PCH-aware caching (`/Yu` keyed by the PCH's own key, not its bytes, so it survives worktrees); a
  link cache; a background service with an in-memory identity table (no per-compile header hashing) and file
  watching that compiles on save.
- **Phase 3**: `simpbuild build` — a small declarative manifest per project (targets, globs, flag sets, deps,
  custom commands) replacing CMake + Ninja, auto-PCH from the common include prefix, `compile_commands.json`.
  Migrate sane-win-term → lw-github-gui → multi-acc-ade → peregrine-decomp (its `cmake/*.cmake` long tail last).

## 10. Code map

| dir | what |
|---|---|
| `src/sb` | shared base: digests, path helpers, stdout (`base.h`) |
| `src/cc` | clang-cl command line: parse, classify, key args, run args, depfile / showIncludes parsing (`args.h`) |
| `src/cache` | store: manifests, results, event log, stats, trim, clear (`store.h`) |
| `src/os` | root detection, file identity, toolchain fingerprint, job slots, running processes (`os.h`) |
| `src/cmd` | the `simpbuild` exe: `cc`, `run`, admin commands (`cmd.h`) |
| `tests` | unit tests (zc_test); `tools/e2e.ps1` end-to-end on a scratch project |

## 11. Decisions

- Launcher before replacement: the worktree cache is the biggest win and needs no project migration.
- clang.exe, not libclang: process spawn is ~1–2 s of a 44 s build; in-process compiling would tie us to LLVM's C++ API.
- SHA-256 via BCrypt (libzcomms `crypto.h`): no vendored hash; ~1–2 GB/s is far below compile cost.
- Remap on by default (§3): identical objects across worktrees. `SIMPBUILD_REMAP=0` turns it off (then the key
  includes the absolute root and nothing is shared across worktrees).
