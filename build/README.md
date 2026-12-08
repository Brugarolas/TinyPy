# Clank Builder — C/C++ build system written in TypeScript

Clank directly compiles translation units with Clang/GCC/MinGW/MSVC and links
static archives, shared libraries and executables. There is no CMake, Make,
Ninja or XMake in the build pipeline.

## Files

- `main-builder.ts` — incremental compiler, target DAG and linker.
- `src/types.ts` — typed public configuration API.
- `src/toolchains.ts` — compiler and linker discovery.
- `cli.ts` — reusable CLI flags (Bun or Node 22.16+ with type stripping).
- `tests/*.test.ts` — offline integration tests.
- `build-project.ts` — generic example project definition.

To embed Clank in another project, copy these files into `builder/`, then
write a project-specific entry point, e.g. `builder/zstd.build.ts`. The
separately provided Fire Zstd package contains a complete example.

## New in this version

### Pinned Git checkouts

```typescript
builder.addGitCheckout({
  name: 'upstream-source',
  repository: 'https://github.com/facebook/zstd.git',
  ref: 'v1.5.7',
  commit: 'f8745da6ff1ad1e7bab384bd1f9d742439278e99',
  directory: 'vendor/zstd',
});
```

Attach `tasks: ['upstream-source']` to a target to clone and verify that source
before discovering or compiling its `.c` files. The commit must be the exact
40-character hash. Existing cached checkouts are checked again on every build
for correct HEAD and clean tracked/untracked sources. No `git pull`, no shell evaluation,
and no silently updated tags. `--clean` intentionally preserves vendor trees.
To change an upstream revision, delete the existing vendored checkout and
rerun the build. `--dry-run` needs a pre-existing source checkout.

### Static-to-shared linking

```typescript
builder.addStaticLibrary('codec', {
  sources: [sourceTree('vendor/codec/src', { extensions: ['.c'] })],
  tasks: ['upstream-source'],
  includeDirs: ['vendor/codec/include'],
});

builder.addSharedLibrary('module', {
  sources: ['native/module.c'],
  dependencies: ['codec'],
});
```

The `codec` archive is linked into the `module` shared library, rather than
becoming a separate runtime dependency. On ELF/Mach-O, Clank now enables
position-independent code automatically for static dependencies of shared
libraries (unless explicitly disabled, which produces an error).

The link cache tracks *transitive* static archive changes, not just direct
libraries; if a dependency three levels deep changes, the final module
is relinked. Existing `addStaticLibrary`, `addSharedLibrary`, `--lto`,
`--jobs`, `--rebuild` and `--target` APIs are preserved.

`runBuildCli` now returns the `BuildResult | undefined`. Existing programs
that ignore its return value still work, while project entry points can
copy outputs into a package staging directory.

## Running tests

```bash
node --experimental-strip-types --test tests/*.test.ts
```

The tests cover Git checkouts, recursive static-link invalidation, static
archives into shared libraries, and (on Linux x86-64 with libzstd-dev)
linking the real Zstd static archive into the Fire native wrapper.

`node --experimental-strip-types` is a Node 22.16+ alternative to Bun; it
is not needed when executing the same TypeScript project through Bun.

## Toolchain notes

The build is *native*, not cross-compilation. For a particular OS/CPU, run
Clank with a compiler targeting that platform. An MSVC `.lib` linked into a
DLL does not need an extra Zstd DLL. An ELF `.so` produced from a PIC `.a`
likewise has no `libzstd.so` dependency. This does **not** statically link
all system libraries or the CRT; that is an independent ABI/redistribution
choice.

## TinyPy xxHash integration

`tinypy.build.ts` builds the vendored `lib/xxhash` as `libxxhash.a` (or
`xxhash.lib`) and links it transitively through `tinypy`. The wrappers in
`build/xxhash_*.c` compile the upstream implementation without editing it.

TinyPy uses XXH3-64 for strings, bytes, interned names, object identities,
tuples, integer vectors/colors, hashmap helpers and JIT code signatures.
Numeric hashes (`int`, `float`, `bool`) and Python-defined `__hash__` methods
retain their existing behavior. The old `hashmap_sip` and `hashmap_murmur`
symbols remain compatibility aliases, but now return XXH3 hashes.

SIMD selection is automatic and cached:

| Target | Selection | OS detection |
| --- | --- | --- |
| x86 / x86-64 | AVX-512, AVX2, SSE2, scalar where needed | Upstream dispatcher, CPUID and XGETBV |
| ARM64 Linux | SVE, NEON, scalar | `getauxval(AT_HWCAP)` |
| ARM64 Windows | SVE, NEON, scalar | `IsProcessorFeaturePresent` |
| ARM64 macOS | SVE if reported, NEON, scalar | `sysctlbyname` |
| Other targets | Scalar | No runtime probe |

SVE is compiled when the compiler supplies ARM SVE intrinsics (GCC 8+ or
recent Clang, including LLVM-MinGW). MSVC uses NEON/scalar. Windows SVE
detection also needs SDK headers exposing `PF_ARM_SVE_INSTRUCTIONS_AVAILABLE`;
older headers safely retain NEON/scalar. Unknown OS capabilities select scalar.
SVE code uses the runtime vector length, with no fixed vector-width assumption.
All variants produce identical hashes. SIMD mainly benefits long inputs;
XXH3 has specialized short-input paths.

Do not pass global `-march=native`, `-mavx*`, `+sve` or `/arch:AVX*` flags
when building a portable binary. Per-function target attributes isolate SIMD
implementations, but global flags can also affect the dispatcher and VM.

Run the C regression test (known answers, scalar/SIMD agreement, streaming,
unaligned inputs, seeds, concurrent first use and ARM capability selection):

```sh
bun run build/tinypy.build.ts --release --hash-test --run
```

The Python regression suite includes `tests/084_xxhash.py`. Hash values of
the migrated types change; code should not persist or hard-code them.
The binary workflow also runs the C test on every native target and, on
Linux ARM64, under QEMU with SVE disabled and with 128–2048-bit SVE vectors.
The emulated runs assert which backend was actually selected.

## Optimized GitHub Actions binaries

[`optimized-binaries.yml`](../.github/workflows/optimized-binaries.yml) builds six
native CLI packages with release optimization, full LTO,
the native JIT, mimalloc and trained PGO:

| System | CPU | GitHub runner | Compiler |
| --- | --- | --- | --- |
| Linux | x86_64 | `ubuntu-24.04` | GCC |
| Linux | ARM64 | `ubuntu-24.04-arm` | GCC |
| macOS | x86_64 | `macos-15-intel` | Homebrew LLVM 18 |
| macOS | ARM64 | `macos-15` | Homebrew LLVM 18 |
| Windows | x86_64 | `windows-2025` | LLVM-MinGW UCRT |
| Windows | ARM64 | `windows-11-arm` | LLVM-MinGW UCRT |

These are [native hosted runners](https://docs.github.com/en/actions/reference/runners/github-hosted-runners),
so each job trains PGO by executing its own target binary. Windows uses the pinned
[LLVM-MinGW 20261202 release](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261202),
with archive checksums verified before extraction. MSVC-style toolchains do not
support this builder's PGO pipeline. Clang and `llvm-profdata` come from the same
installation to avoid incompatible profile formats. Bun is pinned to 1.4.5.

The Windows CLI explicitly reserves 8 MiB of native stack on both architectures
(`-Wl,--stack,8388608`). LLVM-MinGW's 1 MiB default can overflow in nested JIT/helper
calls before Python raises `RecursionError`. This reserves virtual address space;
the initial committed stack size remains the linker default. Embedding applications
control their own executable/thread stack sizes independently of this CLI setting.

The build command is:

```sh
bun run build/tinypy.build.ts --release --lto full --jit on --pgo-train --allocator mimalloc --compiler <compiler> --toolchain-dir <native-toolchain-bin>
```

PGO runs the regression scripts, benchmarks and `tools/pgo_workload.py`, then
rebuilds using the recorded profile. Each matrix job keeps its own profiles;
profiles are not shared across architectures or cached between workflow runs.
Because training tolerates workload failures, a separate mandatory validation
step runs `tests/*.py` and `tests/jit/*.py` on the **final packaged executable**.
It also checks the executable's PE/ELF/Mach-O architecture and requires successful
native JIT execution in a smoke test. A failed validation prevents binary upload.
Failing tests print their exit code and captured output in the job log; on Windows,
the code is also shown in hexadecimal (including `STATUS_STACK_OVERFLOW`). Full
per-test results remain available in the validation artifact's `tests.json`.

Run it from **Actions → Optimized binaries (LTO + JIT + PGO) → Run workflow**.
It also runs on pushes to `main`/`master`, `v*` tags, and relevant pull requests.
Once complete, download the six artifacts from the workflow run's **Artifacts**
section. The workflow's `x64` label means x86_64. Packages are named:

```text
tinypy-<windows|macos|linux>-<x86_64|arm64>-release-lto-jit-pgo.zip     # Windows
tinypy-<windows|macos|linux>-<x86_64|arm64>-release-lto-jit-pgo.tar.gz  # Unix
```

Each package contains `tinypy[.exe]`, license notices and `build-info.json`
(commit, compiler, host, flags, test count and executable SHA-256). A separate
`.sha256` file verifies the archive. Windows packages include transitive toolchain
DLL dependencies and are tested without the compiler on `PATH`. Unix tarballs
preserve executable permissions. These are native system-linked CLI distributions,
not universally static binaries: Linux targets Ubuntu 24.04's runtime baseline,
and macOS targets the runner's SDK/deployment defaults. macOS packages are not
Developer-ID signed or notarized.

Successful binary artifacts are retained for 30 days; validation logs for 14 days.
Tags produce Actions artifacts too; this workflow does not create GitHub Releases.
