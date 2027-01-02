# simpbuild — design

A build accelerator for the clang-cl + lld projects in `K:\source` (lw-github-gui, peregrine-decomp, multi-acc-ade,
sane-win-term). Phase 1 is a compiler cache + machine-wide job limit that plugs into the existing CMake + Ninja builds
as a compiler launcher. Later phases replace CMake + Ninja for these projects (§8). It also runs on Linux; §2–§10
describe Windows, §13 says what is different there.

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

Not stored (still compiled, result returned): a dependency under the root modified less than 100 ms before the compile
started (racing an editor), a source / header under the root using `__DATE__`, `__TIME__` or `__TIMESTAMP__` as a C/C++
preprocessing token (comments, string/character literals, and longer identifiers like `TOK___DATE__` are ignored), a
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
- **Passthrough**: no `-c`, several sources, `/E` `/EP` `/P` `/Zs` `-fsyntax-only`, `/Y-` and `/Yc` / `/Yu` without `/Fp` (PCH with `/Fp`: §9.2),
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

N named mutexes `Local\simpbuild-slot-<i>` (N = `SIMPBUILD_JOBS`, default = max(1, logical cores − 2); the name prefix is
`SIMPBUILD_SLOT_NAME`, default `simpbuild-slot`, so tests never share slots with real builds). A compile (miss or
passthrough) waits on all of them with `WaitForMultipleObjects` (any); an abandoned mutex (crashed holder) counts as
acquired. Every build of every worktree / agent on the machine shares the same N slots, whatever `-j` Ninja uses.
`simpbuild run -- <cmd...>` runs any command under one slot (links: CMake `RULE_LAUNCH_LINK`).

## 7. Cache layout

(Linux: §15.)

`SIMPBUILD_DIR`, default `%LOCALAPPDATA%\simpbuild`:
```
m\<2 hex>\<key1 hex>            manifest (text, format in src/cache/store.h)
r\<2 hex>\<result hex>.obj      object
r\<2 hex>\<result hex>.out      "simpbuild-result 1 <obj size> <obj sha256>" (checked on every get: a torn
                                object is a miss), then the driver's blob: output + dependency list, root → <root>
tc\<hex>                        toolchain fingerprints
log\events.log                  one line per invocation (stats source; rotated at 8 MB)
```
All writes are temp file + rename; the rename uses POSIX semantics (`FileRenameInfoEx`, NTFS/ReFS, Windows 10 1809+) so it
replaces a target another process has open, falling back to retried `MoveFileExW`. Objects are copied with a fresh
mtime (Ninja must see the output newer than its inputs); when the cache and worktree live on the same ReFS volume,
`store_result_put` and `store_result_get` clone extents via `FSCTL_DUPLICATE_EXTENTS_TO_FILE` (`FSCTL_GET_INTEGRITY_INFORMATION`
probed once in `store_open`; `SIMPBUILD_CLONE=0` disables it) and SHA-256 the cloned temp file from page cache before
renaming, falling back to streaming read+write on NTFS or across volumes. On a hit the depfile is rebuilt from the stored dependency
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

## 9. Phase 2: PCH caching

### 9.1 Key rules added after phase 1

- The root is replaced by `<root>` only inside path options (`-I` `/I` `-imsvc` `/external:I` `-isystem` `/FI` `/Fp`
  `/Yc` `/Yu`, joined or separate). Everything else is hashed verbatim: a `-D` value holding the root
  (`-DST_GUI_EXE="K:/wt1/build/x.exe"`) ends up in the object as text, so such TUs are never shared across worktrees.
  (Phase 1 replaced it everywhere: a wt2 hit returned an object naming wt1's exe. Fixed, regression test in
  `test_args.cpp`.)
- The object path as given (`/Fo`, relative to the cwd) is part of the key: it is written into the object
  (`S_OBJNAME`, relative thanks to `-fdebug-compilation-dir=.`).

### 9.2 PCH (`/Yc` `/Yu` `/Fp`, clang-cl)

A PCH embeds absolute paths and the inputs' mtimes (clang validates them on load), so `.pch` files are never cached or
shared. What is shared is everything compiled *with* one:

- **`/Yc`** (create): compiled every time like a miss (under a slot, remap flags, a depfile; not cached; logged as
  `passthrough`). The old sidecar `<pch>.sbkey` is deleted first; after success simpbuild writes a new one: one line,
  the hex of H("simpbuild-pch", key1 of this compile — same rules as any key1 — and every dependency's (path with
  `<root>`, identity) from its depfile). It is worktree-independent like any key. Written temp + rename after the
  `.pch` exists, so sidecar mtime ≥ pch mtime. A failed compile, `__DATE__` / a dependency modified < 100 ms before it, or no
  `.pch` → no sidecar.
- **`/Yu`** (use): cacheable. key1 additionally hashes the sidecar's digest. No sidecar, malformed, or older than the
  `.pch` → passthrough (`why` = "pch without simpbuild key"); no `.pch` → passthrough ("PCH not found").
- `/Fp<x>` `/Fp:<x>` `/Fp: <x>` (last wins, `.pch` appended without an extension, like clang-cl), `/Yc` `/Yu`
  (joined only: `/Yc x` makes x an input) are path options in the key and stay in the command run.
- `/Y-`, `/Yc` or `/Yu` without `/Fp`, `/Fp` alone, both `/Yc` and `/Yu` → passthrough (MSVC default-name rules
  aren't worth replicating).

Verified with clang-cl 23.1.5 (`/Yc"pch.h" /Fp<t>.pch /FIpch.h` on a generated pch.cpp, `/Yu"pch.h" /Fp<t>.pch
/FIpch.h` on a source, with the remap flags; `tests/test_pch.cpp` repeats (a)):
- (a) Two worktrees, each with its own `.pch`: the `/Yu` objects are **byte-identical** (so are the `/Yc` objects);
  the `.pch` files differ (absolute paths inside).
- (b) The `/Yu` depfile lists every header inside the PCH and the PCH's source (pch.cpp), plus the TU's own
  includes — the same list as the `/Yc` depfile + the TU. The `.pch` file itself is *not* listed (so its
  worktree-specific bytes never reach a key; the build tool must depend on it explicitly).
- (c) Stale `.pch` (a header inside it changed after `/Yc`): `/Yu` fails with "fatal error: file '...' has been
  modified since the precompiled header '...' was built" — also when only the mtime changed (same content). clang
  checks size + mtime only: same size + same mtime with other content compiles silently against the old PCH. Neither
  can make simpbuild return a wrong object: the sidecar binds the PCH's inputs (content identities), the `/Yu`
  manifest entry binds the current ones, so a hit needs the same (sidecar, dependencies) pair — the object clang
  gives for those inputs. (A hit can succeed where clang would reject a merely touched header.)

Consequences: the PCH's inputs are in every `/Yu` key twice (sidecar + depfile), harmless. Generated PCH files
(pch.h / pch.cpp) are content-identified dependencies under the root: they must not contain the root (CMake's
`cmake_pch.hxx` names project headers by absolute path, so CMake-PCH TUs are cached per worktree only) and must be
rewritten only when their content changes (a fresh mtime invalidates the `.pch`, and a dependency < 100 ms old means no
sidecar for that build).

## 10. Phase 3: `simpbuild build`

Replaces CMake + Ninja for these projects: a manifest (`*.sb`) is read on every run (no configure step, no generated
files), lowered to a graph of commands, executed with its own dependency log. Compiles go through `simpbuild cc`
(cache, slots, remap); every other command through `simpbuild run` (slots).

### 10.1 Command line

```
simpbuild build [-f <manifest>] [-S <source root>] [-B <build dir>] [-c debug|release] [-t|--target <target>]
                [--sysroot <dir>] [-j N] [-k] [-v] [-n] [--no-cache] [--clean] [--compdb] [targets...]
```
- Targets: manifest target names, or output paths (relative to the cwd). `-n` prints what would run.
- `--clean` deletes every edge output (+ depfiles, rsp files) and the log, then stops.
- `-f` default `simpbuild.sb` in the cwd. `-S` default: the manifest's directory (lets manifests live outside the
  project, e.g. `projects/sane-win-term.sb -S K:\source\sane-win-term`). `-B` default `<source>\build\sb-<config>`
  for this machine's own target, or `<source>\build\sb-<target>-<config>` when cross-compiling.
- `-t` / `--target`: target platform (default: the host's, `windows-x64` on Windows; Linux aliases `linux`, `linux-x64`, `linux-x64-musl`,
  `linux-arm64`, `linux-arm64-musl`, or any `*-linux-*` LLVM triple; `android-arm64`, `android-x64`, see 10.3). `--sysroot` (or env `SIMPBUILD_SYSROOT`):
  Linux sysroot directory passed as `--sysroot=<dir>` to `clang` / `clang++`.
- `-j` default `slots_count()` (max(1, logical cores − 2) unless `SIMPBUILD_JOBS` is set). `-k` keep going after failures.
- `--no-cache`: compile edges run clang-cl directly (still through `simpbuild run` for slots) — for benchmarks.
- Always writes `<build dir>\compile_commands.json` (when changed). `--compdb` writes it and stops.
- Output: `[done/total] <description>` lines (overwritten in place on a console, one per line when piped), the
  output of every command that printed something, `FAILED: <description>` + its command line on failure; exit 1 on
  failure. A no-op build prints `simpbuild: no work to do.`

### 10.2 Manifest language

Line based. `#` starts a comment (outside quotes). Tokens split on whitespace; a token *starting* with `"` is quoted
up to the closing `"` (with `\"` and `\\`), one starting with `'` up to the next `'` (verbatim); a quoted token never
splits into several values and must be followed by whitespace. A quote inside an unquoted token is literal, so
`X="$(root)"` defines `X` as a string. A line starting at column 0 starts a statement / block; indented lines belong
to the block above. Continuation: an indented line after a non-block statement (`set`, `import`, ...) continues it;
inside a block, a line indented deeper than the block's first property line continues the previous property line.
Blank and comment lines don't end a block.

`$(...)` is expanded in every token (paths come out with forward slashes): `$(root)` source root, `$(build)` build
dir, `$(config)`, `$(dir)` directory of the manifest file holding the token (for a variable: holding its `set` /
`default`), `$(target)` resolved LLVM target triple, `$(os)` (`windows` / `linux` / `android`), `$(arch)` (`x64` / `arm64` / ...),
`$(sysroot)` sysroot directory (or empty), `$(out:<target>)` output file of a target (exe / lib / dll path, a command's first `out`), `$(var)` a
variable, `$$` a `$`. A whole unquoted `$(var)` token gives one value per value of the variable; inside a longer token
the values are joined with spaces. Expansion happens after every manifest is read, so the last `set` of a name wins
everywhere, falling back to the last `default` when no `set` exists (`import` and `require` lines are expanded when
read: variables set so far, no `$(out:...)`).

Conditional prefix: `when <cond>` (optional `!` negation; matches `windows`, `linux`, `x64`, `arm64`, `msvc`, `gnu`,
`musl`, `android`, `bionic`, target aliases like `linux-x64`, or the full triple) may prefix any top-level statement (including a block,
skipping its body when inactive) or any property line inside a block (`when <cond> [public] <prop> ...`).

Top-level statements:
```
project <name>
set <var> <value...>                       # variable (later `set` wins over earlier `set` and any `default`)
default <var> <value...>                   # default value used only when no `set` of <var> exists
cstd 11 | 17                               # default 11 (project manifest only, forbidden in packages)
cxxstd 17 | 20 | 23                        # default 20 (project manifest only, forbidden in packages)
import <file.sb> [base <dir>]              # another manifest (path relative to this manifest's directory); its
                                           # relative paths resolve against <dir> (relative to this file's base dir;
                                           # default: the imported file's own directory); names are global; the same
                                           # file imported again with the same base is a no-op
require <name> <dir>                       # package manifest <dir>/<name>.sb (base = <dir>, relative to this file's
                                           # base dir): registered when the file is read before its statements run so
                                           # the outermost manifest's dir wins for diamond deps; loaded at most once;
                                           # its targets (and any it imports) are on demand — only lowered/built when
                                           # reachable from a non-package target via `use`, `after`, or `$(out:...)`
config <name>                              # adds to a configuration (debug / release are built in, see 10.3)
    <property lines>                       # include / sysinclude / defines / cflags / ldflags / syslibs, applied to
                                           # every compile / link of that config (first, before the target's)
flags <name>                               # a flag set (CMake INTERFACE library): all properties are public
lib <name> [thin|fat]                      # static library (default thin)
exe <name> [console|windows]               # executable (default console)
dll <name>                                 # DLL (+ import library)
command <name>                             # custom command
    in <files / globs...>                  # inputs (globs + !exclude supported; rebuild when they change)
    out <files...>                         # outputs (relative to the build dir)
    run <command line tokens...>           # several `run` lines run in order directly (no cmd.exe shell)
    cwd <dir>                              # default: the build dir
    after <targets...>
    manual                                 # optional (any lib/exe/dll/command): omitted from default build
```
Target properties (one per line, `public` prefix = also applies to users; flag sets are always public):
```
src <files / globs...>       # relative to the target's base dir; * and ? within a name, ** = any depth;
                             # !<glob> removes (from the whole src list of the target); .c = C, .cpp .cc .cxx =
                             # C++, .rc = resource, other files (headers) are ignored. Each glob's matches are
                             # sorted (byte order); a glob matching nothing is fine; a literal file that doesn't
                             # exist is an error unless a command outputs it (generated source)
include <dirs...>            # -I
sysinclude <dirs...>         # -imsvc (CMake SYSTEM)
defines <NAME[=value]...>    # -D
cflags <flags...>            # compile flags, in order after the config's and the used targets'
ldflags <flags...>           # link flags (exe / dll); public ones propagate to whoever links this
syslibs <names...>           # system libraries (.lib added when missing); propagate with the link closure
use <targets...>             # flag sets / libs / dlls: their public properties apply here; libs are linked
after <targets...>           # build those first: custom commands order every edge of this target (generated headers);
                             # binary targets (exe / dll / lib) order only the final lib / link / cmd edge
link-after <targets...>      # build those first, ordering only the final lib / link edge (e.g. runtime test fixtures)
rcdeps <files...>            # extra inputs of this target's .rc compiles (rc files aren't dependency-scanned)
name <base name>             # output file name (default: the target name)
pch <headers...>             # precompiled header: `<windows.h>` -> #include <windows.h>, `imgui.h` -> #include
                             # "imgui.h", in order (see 10.4)
pch-exclude <globs...>       # sources compiled without the PCH
manual                       # opt-in target: omitted from default build (still buildable by target name)
```
Usage requirements follow CMake: `use X` applies X's public properties to this target; `public use X` also passes
them on to this target's users. Order: defines / include dirs = the config's, the target's own, then each used
target's (depth first, public uses followed transitively); cflags = the config's, the used targets', then the own
(own last: they win). Duplicates are dropped (first kept), like CMake. Linking takes the transitive closure of libs
over all uses (private ones included: a static lib's dependencies must be linked by the exe; a dll passes on only its
public uses), users before their dependencies, plus every syslib in the closure and the public ldflags of everything
in it (CMake CMP0099: link options are transitive over private dependencies of static libs).

### 10.3 Lowering (what the commands look like)

CMake-equivalent flags so a migrated build compiles the same code the same way (checked against CMake 4 + Ninja for
sane-win-term and lw-github-gui: the set of defines / include dirs / flags of every compile, every rc and every link
are equal, debug and release):
- debug: compile `/DWIN32 /D_WINDOWS /Ob0 /Od /RTC1 -MTd -Zi`, link `/machine:x64 /debug /INCREMENTAL`;
  release: `/DWIN32 /D_WINDOWS /O2 /Ob2 /DNDEBUG -MT`, link `/machine:x64 /INCREMENTAL:NO`; a manifest-defined config
  gets `/DWIN32 /D_WINDOWS`, `/machine:x64` and its block. Default system libs
  `kernel32 user32 gdi32 winspool shell32 ole32 oleaut32 uuid comdlg32 advapi32`.
- compile: `<clang-cl> /nologo -TP|-TC <-D...> <-I...> <-imsvc...> <config flags> -std:c++20|-std:c11 <-MTd -Zi>
  <config cflags> <use flags, then own cflags> [pch flags] -clang:-MD -clang:-MT<obj> -clang:-MF<obj>.d /Fo<obj> -c --
  <source>`; cwd = build dir, object paths relative to it: `obj\<target>\<source path relative to root>.obj` (`..`
  → `__`; another drive: `_<drive letter>\...`). `Edge.depfile` = `<obj>.d` (absolute), `Edge.source` = the source.
- static lib: `llvm-lib /nologo /machine:x64 [/llvmlibthin /llvmlibempty] /out:<name>.lib @<rsp>` (thin by default so
  `.lib` files index `obj\...` instead of duplicating object bytes; `lib <name> fat` omits `/llvmlibthin /llvmlibempty`;
  ldflags don't apply); exe / dll: `lld-link
  /nologo @<rsp> /out:<name>.exe /pdb:<name>.pdb /subsystem:console|windows /PDBSOURCEPATH:<root> <config link flags>
  [/MANIFEST:EMBED] <ldflags> <libs> <syslibs>` (dll: `/dll /implib:<name>.lib` instead of `/subsystem`). The rsp
  (`<build>\rsp\<output file>.rsp`) lists the objects / .res files relative to the build dir, one per line, quoted
  Windows-style when needed; libs are relative to the build dir. Outputs in the build dir root (tests find
  `$(out:x)` there); a link declares the exe / dll (+ the dll's import lib) as outputs, not the pdb.
- `/MANIFEST:EMBED` unless the ldflags say `/MANIFEST` or `/MANIFEST:...`: CMake (`cmake -E vs_link_exe`) embeds the
  linker's default manifest (asInvoker) with llvm-mt; lld-link embeds the same one itself.
- rc: `llvm-rc /nologo <-D defines> -DWIN32 [-D_DEBUG] <-I includes and sysincludes> /FO <obj>.res <file.rc>`, object
  `obj\<target>\<rc path relative to root>.res`, `rcdeps` as implicit inputs, no depfile. llvm-rc preprocesses by
  itself: it runs the `clang.exe` next to it (no PATH needed) with `-DRC_INVOKED`, and resolves resource files
  relative to the .rc. Verified: byte-identical .res to CMake's `cmake -E cmake_llvm_rc` route (clang-cl -E, then
  llvm-rc on the .pp with `-I <source dir>`).
- command: each `run` line resolves its program (a bare name: searched safely on PATH without CWD; a path: relative
  to the base dir; `.exe`/`.com` only) and runs sequentially under the edge's job slot (no `cmd.exe /S /C`).
  `Edge.cwd` = `cwd` or the build dir. Description `CMD <name>`.
- Descriptions: `CC src/app/main.cpp`, `PCH <target>`, `RC src/app/gui.rc`, `LIB imgui.lib`, `LINK sane-term.exe`
  (paths relative to the root, forward slashes). `g->defaults` = every exe / dll / lib output and every command
  output; `target_names` / `target_nodes` = every target but flag sets, with its output (a command: its first `out`).
- Tools are found next to clang-cl (PATH): clang-cl, lld-link, llvm-lib, llvm-rc (and clang, clang++, llvm-ar, ld.lld
  for Linux cross-compilation).
- Linux ELF cross-compilation (`-t linux-x64` / `x86_64-linux-gnu` / `aarch64-linux-gnu` / `*-linux-musl` + optional
  `--sysroot <dir>`):
  - Outputs: `lib<name>.a` (static lib), `lib<name>.so` (shared lib, compiled with `-fPIC` and linked with `-shared`),
    `<name>` (no extension for `exe`), `obj\<target>\<rel>.o` objects. `.rc` files are rejected unless guarded with
    `when windows`.
  - Compile: `clang.exe` (C) / `clang++.exe` (C++) with `--target=<triple>`, optional `--sysroot=<dir>`, `-x c|c++`,
    `-O0 -g` (debug) / `-O2 -DNDEBUG` (release), `-std=c<N>|c++<N>`, `-isystem`, `-MD -MT <obj> -MF <obj>.d -o <obj> -c`.
    PCH: `gen\<target>\pch.h` compiled with `-x c++-header -o obj\<target>\<target>.pch`, consumed via `-include-pch`.
  - Archive: `llvm-ar rcsD [--thin] --rsp-quoting=windows <out> @<rsp>` (prior archive deleted before running so removed
    objects never linger).
  - Link: `clang.exe` (pure-C) or `clang++.exe` (any C++ TU in target or linked static libs) with `--target=<triple>`,
    optional `--sysroot=<dir>`, `-fuse-ld=lld --rsp-quoting=windows [-shared] -o <out> @<rsp> [-Wl,-rpath,$ORIGIN]
    <ldflags> <libs> <-l<syslib>>` (no Windows default syslibs).
  - `simpbuild cc` detects GNU-driver `clang` / `clang++` from `argv[0]`, parses unwrapped `-MD`/`-MF`/`-MT`/`-MQ`,
    `-o`, `-x`, `-isystem`, `-include-pch`, `--target`, `--sysroot`, `-stdlib`, `--gcc-toolchain`, fingerprints the
    target-specific `-###` include search dirs, and emits `-ffile-prefix-map` + `-fdebug-compilation-dir=.` +
    `-gno-record-gcc-switches` for byte-identical ELF `.o` files across worktrees.
- Android (`-t android-arm64` / `android-x64`): as for Linux, except
  - The compiler, lld, `llvm-ar` and the sysroot are the NDK's, from `ANDROID_NDK_HOME`; `SIMPBUILD_SYSROOT` isn't used.
  - The triple ends in the lowest API level the program runs on: 28 (Android 9), or any other written out, as in
    `-t aarch64-linux-android33`. `when android-arm64` is true for every level. 32-bit Android isn't supported.
  - `$(os)` is `android`, and **`when linux` is false**: Bionic has no `libpthread` or `librt`, and a phone has no X11.
  - Everything is compiled with `-fPIC`: an app is a `dll`, and the static libraries go into it.
  - `clang++` links `libc++_shared.so`, which an app would have to ship. Code without the C++ library says
    `ldflags -nostdlib++`.
- macOS targets (`-t macos-arm64` / `macos-x64` / `arm64-apple-macos13.0`): §14.
- Not reproduced from CMake (no effect): `/Fd` (clang-cl ignores it), `/version:0.0` (the default), `/implib:` on
  exes (nothing exported), rc preprocessing depfiles (`rcdeps` instead). Added: `/PDBSOURCEPATH` (§3).

### 10.4 PCH

`pch <headers...>` on a target: `gen\<target>\pch.h` (`#pragma once` + `#include` lines in order) and
`gen\<target>\pch.cpp` (`#include "pch.h"`), queued on the graph during manifest loading and written at the start of
`exec_build` only when their content changes (never on `-n`, `--clean`, or `--compdb`, and a fresh mtime would
invalidate the .pch); no absolute paths inside (they're content-hashed dependencies, shared across
worktrees). `pch.cpp` compiles (`EDGE_PCH`) with `/Yc<gen>\pch.h /Fpobj\<target>\<target>.pch /FI<gen>\pch.h` into
`obj\<target>\pch.cpp.obj` (archived / linked with the target's objects), outputs the object and the .pch; every other
C++ source of the target compiles with `/Yu<gen>\pch.h /Fp... /FI<gen>\pch.h`, the .pch as an implicit input (it is
not in /Yu depfiles) and order-only. `<gen>` is the absolute `<build>\gen\<target>` (clang-cl takes /Yc /Yu joined
only; with the default build dir it's under the root, so cache keys normalize it; no extra -I). C sources and
`pch-exclude` matches don't use it. Choice of headers is explicit: an automatic choice from direct includes misses the
real cost (windows.h / STL arrive through project headers) and a forced include changes what a TU sees, so it's
decided per target and verified by building (a TU that breaks with it goes into `pch-exclude`). Pitfalls met: Dear
ImGui's own sources define `IMGUI_DEFINE_MATH_OPERATORS` before `imgui.h` (no PCH for the imgui lib); a project enum
named like a wingdi.h macro (`SB_NONE`) breaks under a forced `<windows.h>`.

### 10.5 Execution

- Graph (`src/build/graph.h`): nodes = files, edges = commands with explicit / implicit / order-only inputs, outputs,
  optional depfile. Duplicate outputs or cycles → error before anything runs.
- Dirty check per edge: an output is missing; or the edge's command hash differs from the log; or any input
  (explicit, implicit, or discovered from its depfile last time) has an mtime different from the one recorded when the
  edge last ran (different, not newer: going back in git history counts). Recorded mtimes are taken *before* the
  command runs, so an edit during a compile triggers a rebuild next time.
- Log: `<build dir>\.sb_log` (text, append-only, compacted when > 2× live size). Every path is written once and
  records refer to it by number (500 compiles × 400 shared SDK headers would otherwise be 200k path lines):
  ```
  # simpbuild log 1                       header (another version: ignored, rewritten)
  p <id> <path>                           path <id> (0, 1, 2... in order)
  t <id> <mtime>                          the mtime (FILETIME, decimal) following records mean for <id>
  e <out id> <cmd hash> <n> <id>...       an edge ran: its first output, SHA-256 of cmdline + rsp + cwd, every
                                          input (explicit, implicit, from the depfile) with the current `t` value
  d <out id>                              the edge's record is void (written before it runs again: a failure or a
                                          crash that leaves an output behind can't look up to date)
  ```
  Loading replays the lines; a line that doesn't parse (torn tail, garbage) ends the loading (what follows is dirty)
  and the log is rewritten before appending. The log is opened without write sharing: a second build in the same
  build dir fails instead of mixing logs. Depfiles are read after success, folded into the log and deleted; a
  dependency first seen then and modified after the command started is recorded as "unknown" (dirty next time).
- Stats: once per node per run. Directories holding ≥ 4 needed nodes are listed once (`FindFirstFileExW`, like
  ninja) instead of `GetFileAttributesExW` per file (~17 µs each here). No-op of 500 edges × 400 shared discovered
  deps: ~4.5 ms in release (log parse ~2 ms for 0.9 MB, listings ~1 ms, dirty check ~1 ms); 27 ms with per-file
  stats.
- Scheduling: ready edges start in graph order up to `-j` (≤ 256) on a persistent worker thread pool (`≤ 64` threads)
  sharing one `CcShared` context (`Store`, toolchain fingerprint, thread-safe `IdCtx` file-identity table, and batched
  `events.log` buffer). Cache hits copy `.obj` files and pass dependency lists directly in memory without spawning any
  child process or writing/reading `.d` depfiles; misses and non-compile edges invoke `clang-cl` / `lld-link` /
  `llvm-lib` / `llvm-rc` / custom commands directly under a job slot without a wrapper `simpbuild` process; outputs are
  re-stat'ed and invalidated in `IdCtx` when an edge finishes. Recorded dependencies made by another edge (generated
  headers) are waited for too. Console status updates are throttled (~40 Hz) to avoid ConPTY write stalls. Ctrl-C: the
  children share the console and get it too; nothing new starts, running edges are waited for, the successful ones
  recorded.

### 10.6 Migration

Manifests for sane-win-term and lw-github-gui (+ libzcomms, imported with `base third_party/libzcomms`; its zc_ui uses
the importer's `imgui`) live in `projects/` here until the projects adopt them (`-S <project dir>`). Checked
(2026-12-05): every compile / rc / link command set equals CMake's (§10.3), and builds running every edge in
dependency order with plain clang-cl (a test-exe helper, removed once the executor existed) link both projects warning-free, debug and release; `sane-term-tests.exe` 100 / 100 and
`lw-gh-tests.exe` 221 / 221 pass from those builds. CMake's `zc_test_main` OBJECT library is a static lib here (lld-link
finds `wmain` in the archive). multi-acc-ade (CEF packaging) and peregrine-decomp (fixture custom commands) come later.

simpbuild itself builds from `simpbuild.sb` at the root (since 0.3.0; `require libzcomms third_party/libzcomms`,
same flags and targets as the former CMakeLists.txt, warning-free debug and release, tests pass). Starting it needs a
`simpbuild.exe` already: an installed one, or a CMake + Ninja build of the `bootstrap` branch (the last CMake
version, kept for that); on Linux `tools/bootstrap.sh` makes one (§13). Since the manifests here and in libzcomms use
`when`, release 0.3.1 and `bootstrap` can't build them directly: they build commit 731beb3, and that builds this.
A build can't replace the `simpbuild.exe` it runs from (the image is locked), so it builds into `build\sb-<config>` and installing is a copy.

PCH per target (§10.4), measured as the sum of compile times of a sequential debug build, back to back on the same
(shared) machine, plain clang-cl:

| project | without PCH | with PCH | targets with a PCH |
|---|---|---|---|
| sane-win-term | 32.6 s | 27.7 s (−15 %) | sane_core, sane_term (+ imgui.h), sane-term-tests, zc_core, zc_os, zc_net, zc_ui (+ imgui.h) |
| lw-github-gui | 54.4 s | 38.0 s (−30 %) | lw_core, lw_cli_cmds, lw-gh-gui (+ imgui.h, 5 TUs excluded), lw-gh-tests, zc_core, zc_os, zc_net, zc_ui |

Headers: `<windows.h> <atomic> <math.h> <stdio.h> <stdlib.h> <string.h>` (libzcomms: `<windows.h>` + the C headers).
Inside clang a TU gets ~4× faster (e.g. 216 → 48 ms); what remains of a ~200 ms debug compile is clang-cl process
cost. No PCH where it doesn't pay: targets with 1–4 TUs (zc_fs measured: no gain), zc_text (no `<windows.h>`), imgui
(its sources define `IMGUI_DEFINE_MATH_OPERATORS` before `imgui.h`).

### 10.7 Phase 2–3 benchmark (`tools/compare.ps1`, Debug, median of 3 runs)

| scenario | sane-win-term: cmake → sb | lw-github-gui: cmake → sb |
|---|---|---|
| `full-cold` (configure + build) | 11.55 s → 6.26 s (1.8×) | 19.12 s → 10.65 s (1.8×; quiet rep 1.2×) |
| `new-worktree` (warm cache) | 11.77 s → 3.17 s (3.7×) | 29.68 s → 5.56 s (5.3×; quiet rep 2.7×) |
| `noop` | 0.09 s → 0.02 s | 0.06 s → 0.04 s |
| `edit-cpp` (1 leaf `.cpp`) | 1.11 s → 0.64 s (1.7×) | 1.14 s → 0.67 s (1.7×; quiet rep 1.2×) |
| `edit-header` (wide header) | 3.08 s → 2.18 s (1.4×) | 9.20 s → 5.04 s (1.8×; quiet rep 1.0×) |

In-process executor + token-aware `__DATE__`/`__TIME__` scan + link-only binary `after` (`peregrine-decomp`, 756 edges,
release, warm clean rebuild):
- `-j 10`: 17.1 s → 4.9 s (3.5×)
- `-j 16`: 11.7 s → 5.0–6.0 s (~2.1×)
- `-j 20`: 12.7 s → 5.5 s (2.3×)
- Average cache hit: 15 ms → 4 ms (~550 hits complete in ~0.2 s; remaining wall time is `pg-pack-data`, `fixtures`, 4 `/Yc` PCHs, `crash.cpp`, and `lld-link`).

## 11. Code map

| dir | what |
|---|---|
| `src/sb` | shared base: digests, path helpers, stdout (`base.h`) |
| `src/cc` | clang-cl command line: parse, classify, key args, run args, depfile parsing, shared `cc` driver (`args.h`) |
| `src/cache` | store: manifests, results, event log, stats, trim, clear (`store.h`) |
| `src/os` | everything that asks the operating system: root detection, file identity, toolchain fingerprint, job slots, running processes, console, environment (`os.h`), files and folders (`disk.h`), threads and locks (`sync.h`) |
| `src/cmd` | the `simpbuild` exe: `cc`, `run`, `build`, admin commands (`cmd.h`) |
| `src/build` | manifests (`manifest.h`), the graph (`graph.h`), the executor (`exec.h`) |
| `simpbuild.sb` | this project's own build (§10.6) |
| `projects` | manifests of the migrated projects |
| `tests` | unit tests (zc_test); `test_util.h` spells paths and shell lines for the system the tests run on, `test_linux_host.cpp` covers what Linux and macOS do, `test_macos.cpp` the macOS target |
| `tools` | `bootstrap.sh` (§13), benchmarks |

## 12. Decisions

- Launcher before replacement: the worktree cache is the biggest win and needs no project migration.
- clang.exe, not libclang: process spawn is ~1–2 s of a 44 s build; in-process compiling would tie us to LLVM's C++ API.
- SHA-256 via BCrypt (libzcomms `crypto.h`): no vendored hash; ~1–2 GB/s is far below compile cost.
- Remap on by default (§3): identical objects across worktrees. `SIMPBUILD_REMAP=0` turns it off (then the key
  includes the absolute root and nothing is shared across worktrees).
- No background daemon: `simpbuild serve` (compile-on-save watcher + `cc --prewarm`) was removed as unused; in-process
  `simpbuild build` + the shared cache is fast enough without a resident process, and an in-memory file-identity
  watcher would risk stale identities before change notifications arrive.
- Security hardening (v0.2.0): `/guard:cf`, `/GUARD:CF`, `/CETCOMPAT`, `/DEPENDENTLOADFLAG:0x800`, `/Brepro`, and
  `harden_dll_search()` + `harden_process(HARDEN_DEFAULT)` in `wmain`; safe `lpApplicationName` resolution (no CWD
  exe hijacking or implicit `.bat`/`.cmd` execution) in `run_inherit`/`run_spawn`; `FILE_FLAG_OPEN_REPARSE_POINT` +
  `FileAttributeTagInfo` checks across cache reads, `events.log`, `.sb_log`, and `--clean`; `.simpbuild-cache`
  sentinel + drive-root/UNC rejection on cache dirs; owner-only DACLs on named mutexes; strict manifest `out`
  build-dir containment, `pch` header validation, variable-expansion & glob budgets, and sequential multi-`run`
  without `cmd.exe`.

## 13. Running on Linux

The same program: one set of sources, `<windows.h>` only inside `src/os` (and the tests), keys and formats as on
Windows. Checked with Debian's clang 19 (its own `clang`, the system's `ld`, no lld). Both hosts build for Linux
targets; only Windows builds for Windows.

| | Windows | Linux |
|---|---|---|
| Paths | `\` and `/`, any case, drives and UNC | `/`, as written: no case folding, no drives; a `\` is part of a name |
| File identity outside the root | path, size, mtime | + inode change time: package managers set old mtimes |
| "Modified just now" (§2) | mtime | the later of mtime and change time, for files identified by them |
| Times in logs | FILETIME | the same unit, from `st_mtim` |
| Job slots, named locks | named mutexes `Local\<name>` | `flock` on `<name>.lock` in `$XDG_RUNTIME_DIR/simpbuild`, else `/tmp/simpbuild-<uid>` (ours, 0700, or not used). All slots are tried in turn until one is free; a dead holder's lock is gone |
| Running programs | `CreateProcessW` with the command line | the line split by the same quoting rules, then `posix_spawn`; a signal becomes exit code 128 + n |
| What counts as a program | `.exe` `.com` | a regular file with execute permission that isn't a script (`#!`); never from the current directory |
| Clones of objects | ReFS `FSCTL_DUPLICATE_EXTENTS_TO_FILE` | `FICLONE` (btrfs, XFS), else a copy |
| Links in the cache | reparse points refused, owner-only ACL | `O_NOFOLLOW` + `fstat`, folders ours with 0700 |
| Ctrl-C | the running commands are waited for | the same; a second one ends simpbuild |
| Cache folder | `%LOCALAPPDATA%\simpbuild` | `$XDG_CACHE_HOME/simpbuild`, else `~/.cache/simpbuild` |
| Default target, build folder | `windows-x64`, `build\sb-<config>` | this machine's (`linux-x64`, `linux-arm64`), `build/sb-<config>` |
| LLVM tools | next to clang-cl | next to the file `clang` leads to (`/usr/lib/llvm-19/bin`), else the system's `ar` |
| Linker | `lld-link` | `-fuse-ld=lld` only with an `ld.lld`, else what clang uses by default |
| Response files | Windows quoting | GNU quoting, as clang reads them there |

What only `simpbuild cc` has to know on Linux (unsure means passthrough, as everywhere):

- **Compilers** are told by name: `clang`, `clang++`, with a target in front and / or a version behind
  (`x86_64-linux-gnu-clang++-19`). `gcc`, and `cc` / `c++`, which can be either, run uncached. So does `clang-cl`,
  whose options and absolute paths both start with `/`.
- **Toolchain fingerprint**: a distribution's clang is a small program over `libclang-cpp.so` and `libLLVM.so`, which an
  update may replace alone, so their names, sizes and times count too.
- **Environment**: `CPATH`, `C_INCLUDE_PATH`, `CPLUS_INCLUDE_PATH`, `COMPILER_PATH`, `GCC_EXEC_PREFIX`,
  `DEPENDENCIES_OUTPUT` and `SUNPRO_DEPENDENCIES` → passthrough.
- **Response files** with an empty argument, an open quote, or a vertical tab / form feed outside quotes →
  passthrough: LLVM versions read them differently.
- **Symlinks**: `a/link/../x.h` in a depfile isn't `a/x.h`. Such a path is resolved by the file system and the result
  isn't stored, since nothing would notice the link pointing elsewhere later.

**Bootstrap**: `tools/bootstrap.sh` compiles every source of simpbuild and the libzcomms areas it uses with one
`clang++` loop into `build/bootstrap/simpbuild`, which then builds the release from `simpbuild.sb`. `--check` builds
that once more with itself and without the cache: both files are identical. It needs clang and what clang needs to link
(the system's `ld`, the libstdc++ headers), nothing else.

## 14. macOS

Mostly §13: the POSIX halves of `src/os` serve both systems, and a macOS target is built with the GNU driver as a Linux one
is (`target_is_linux` in the manifest code means that driver; `mf_for_macos` tells the two apart).

**State (Dec 2026)**: written on Linux. Every source and test compiles and links for arm64 and x86_64 against macOS's libc
headers, and the command lines and the cross-compiled objects are tested on every system. Nothing has run on a Mac yet: the
first thing to do there is `tools/bootstrap.sh --check` and the tests.

| | Linux | macOS |
|---|---|---|
| Default target | `linux-x64`, `linux-arm64` | `macos-arm64`, `macos-x64`: `arm64-apple-macos11.0`, `x86_64-apple-macos11.0` |
| Oldest system a program runs on | - | the version at the end of the triple; another one: `-t arm64-apple-macos14.0` |
| `when` | `linux` | `macos`, `macos-arm64`, `macos-x64` (any version); `!windows` is both systems |
| Shared library | `lib<name>.so`, `-shared -Wl,-soname` | `lib<name>.dylib`, `-dynamiclib -Wl,-install_name,@rpath/...` |
| Found beside the program | `-Wl,-rpath,$ORIGIN` | `-Wl,-rpath,@loader_path` |
| Static library | `llvm-ar rcsD [--thin]` | on a Mac `libtool -static -D -filelist`; elsewhere `llvm-ar rcsD --format=darwin`. Never thin: Apple's linker can't read those |
| `syslibs` | `m`, `libx.so`, a path | also `Cocoa.framework` (`-framework Cocoa`), `.dylib`, `.tbd` |
| Headers and libraries | the system's, or `--sysroot` | `-isysroot <SDK>`: `--sysroot`, else `$SDKROOT`, else the SDK of the Xcode in use |
| Linker | `ld.lld` if there, else clang's own choice | on a Mac Apple's; elsewhere `ld64.lld` if there |
| Clones of objects | `FICLONE` | copied: APFS clones only into a file that doesn't exist yet |
| Locks | zero bytes are ready to use | zero bytes are refused: set up at the first use (`sync.cpp`) |
| Child processes | close-on-exec | also `POSIX_SPAWN_CLOEXEC_DEFAULT`: a pipe has no close-on-exec from the start there |

- **`/usr/bin/clang` is a stand-in** that starts the compiler of the Xcode or Command Line Tools in use and stays the same
  when those are updated. `src/os/xcode.cpp` finds that compiler the way `xcrun` does (`$DEVELOPER_DIR`, else
  `/var/db/xcode_select_link`, else the usual places) without starting anything. `build` names it in its command lines;
  `cc` leaves the command as given and puts the real compiler's path, size and time in the toolchain fingerprint. When
  it can't tell which one that is (`$TOOLCHAINS` set, nothing installed) the compile runs uncached.
- `DEVELOPER_DIR`, `SDKROOT`, `TOOLCHAINS` and `MACOSX_DEPLOYMENT_TARGET` count in the fingerprint.
- **Upper and lower case**: a Mac's disk usually ignores it, simpbuild doesn't. The same file spelled two ways is two
  files to the cache: a miss more, never a wrong object.
- **Objective-C++**: a target's `src` may name `.mm` files (macOS targets only), compiled with `-x objective-c++` and without
  the PCH. They always run uncached, as does everything with `-arch` in `simpbuild cc`: what the cache doesn't know, it
  passes through.

## 15. The cache on Linux: shared, packed objects

ext4 has no block clones, so every hit used to be another copy: 53 worktrees held 3.9 GB of objects, nearly all of them in the
cache too. On Linux the cache is laid out differently from §7 (Windows and macOS keep that one; `SIMPBUILD_LINKS=0` brings it back):

```
o\<2 hex>\<sha256>.obj          object, named by its content, read-only; a worktree's object is a hard link to it
o\<2 hex>\<sha256>.zst          the same object, packed (zstd), while no worktree links to it
r\<2 hex>\<result hex>.out      the line of §7, whose sha256 names the object, then the driver's blob, packed
m\<2 hex>\<key1 hex>            manifest, packed
```

- Only `simpbuild build` links: it compares recorded mtimes for "different", so an object older than its source is fine. Ninja
  wants it newer, so `simpbuild cc` copies. So does everything when cache and worktree are on different file systems.
- A linked object keeps its mtime for good (another one would relink the other worktrees). The `.out`'s is the LRU time.
- Objects are 0444, so nothing changes one in place for everybody. clang refuses to write over those: a read-only output is
  deleted before its command runs. An older simpbuild doesn't do that and fails with "Operation not permitted".
- `link count == 1` means idle. After an hour (ctime: the last link made or removed) it is packed, by `simpbuild trim` or in the
  1-in-200 check after a store, at most 250 ms of packing each time. A hit unpacks it again, with its old mtime.
- The size limit counts what only the cache holds: an object that a worktree links to frees nothing, so a trim leaves it.
- zstd 1.5.7 is in `third_party/zstd`, its single-file form, unchanged (BSD).
- A cache of the layout before is used as it is, object by object; `simpbuild trim` converts all of it.

Measured on six worktrees (five versions) of one project, debug, cache + objects in MB ("idle": one worktree left, then a trim):

| | six worktrees | idle |
|---|---|---|
| copies (before) | 555 | 250 |
| objects by content | 534 | 229 |
| all packed | 455 | 150 |
| by content, all packed | 447 | 142 |
| symlinks (a trim leaves them dangling, `clean` refuses them) | 203 | 190 |
| hard links | 188 | 188 |
| hard links, idle packed | 188 | 129 |
| hard links, by content | 167 | 167 |
| hard links, by content, idle packed | 167 | 116 |
| the same, manifests and `.out` packed: what is used | 143 | 91 |

A warm new worktree took 0.41-0.50 s with all of them. A real cache of 8.6 GB became 2.0 GB.
