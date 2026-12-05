# simpbuild

Build accelerator and build tool for the clang-cl + lld projects in `K:\source` (lw-github-gui, peregrine-decomp,
multi-acc-ade, sane-win-term): `simpbuild cc`, a compiler launcher for CMake + Ninja builds with a cache shared by
every git worktree on the machine and a machine-wide job limit (phase 1), PCH-aware caching and a compile-on-save
daemon `simpbuild serve` (phase 2), and `simpbuild build`, which replaces CMake + Ninja with a manifest per project
(phase 3; manifests in `projects/`). Architecture, measurements and decisions:
[docs/DESIGN.md](docs/DESIGN.md) — read it first and keep it updated. Conventions follow `K:\source\sane-win-term`.

## Git

- All work happens on `dev` (agents: their own branch / worktree, merged into `dev`). Never commit to `main` unless
  asked.
- No co-author trailers, no "Generated with" lines. Short one-line commit subjects.

## Code style

- C-style C++: plain structs + free functions, fixed arrays, `Vec<T>` (`zc/vec.h`), `malloc` with explicit ownership.
  No inheritance / virtuals, exceptions (`/EHs-c-`), RTTI, iostreams, smart pointers, STL containers.
- Fixed-width types from `zc/types.h`. UTF-8 `char` inside, UTF-16 only at Win32 calls (`zc/str.h`). Bounded buffers
  (`PATH_CAP`), never overflow: a path that doesn't fit is an error / a passthrough, not a truncation.
- Shared code comes from libzcomms (`third_party/libzcomms`, submodule): `zc/proc.h` (processes, `cmdline_arg`),
  `zc/fileio.h`, `zc/crypto.h`, `zc/hashmap.h`, `zc/str.h`, `zc/test.h`. Never edit the submodule from here.
- All code in `namespace sb`. One area per directory (`src/sb`, `src/cc`, `src/cache`, `src/os`, `src/cmd`); each
  area's public header is its contract (`base.h`, `args.h`, `store.h`, `os.h`, `cmd.h`).
- **Never break a build**: any internal failure in `simpbuild cc` (cache unreadable, disk full, unknown flag) falls
  back to running the compiler as given. Only the compiler's own exit code fails a compile.
- **Never return a wrong object**: when unsure whether a cached result is valid, it's a miss / passthrough.
- Everything read back from the cache dir is untrusted (other processes, crashes, truncation): bounded parsing,
  malformed = miss.

## Build

- `cmake --preset debug` then `cmake --build --preset debug` (or `release`). Warning-free in both.
- Tests: `build/debug/simpbuild-tests.exe [filter...] [-v]`. Tests use temp dirs only (`test_temp_path8`) and an
  explicit cache dir (never the user's `%LOCALAPPDATA%\simpbuild`).
- Areas also include `src/serve` (`serve.h`) and `src/build` (`graph.h`, `manifest.h`, `exec.h`).
- A worktree without the submodule checked out: `cmake --preset debug -DSB_ZCOMMS_DIR=K:/source/simpbuildcpp/third_party/libzcomms`.
