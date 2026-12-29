<p align="center">
  <img src="https://github.com/Brugarolas/TinyPy/blob/master/img/logo-tinypy.png?raw=true" alt="Logo TinyPy">
</p>

# TinyPy

TinyPy is a tiny Python 3 engine with a register-based interpreter, a generational garbage collector, and an optimizing JIT made with SLJIT. It's written in C11.
It has a competitive performance, exceeding by far CPython 3.15 performance, with a much lower impact on memory and CPU usage.
Developers are able to write Python bindings via C-API or pybind11 compatible interfaces.

Its main purpose is to serve as an embedible engine, where it has a lot of potential for example on videogames, or as a very tiny Python engine.

## Supported Platforms

TinyPy should work on any platform with a C11 compiler.
These platforms are officially tested.

+ Windows x86_64
+ Linux x86_64 / ARM64
+ macOS ARM64

## Installation

You need:

+ Bun
+ NPM
+ Clang

```bash
npm run build:tinypy:pgo:gcc/clang/win
```

(Note: it will work if you compile with GCC, but it is recommended to compile with Clang because TinyPy uses `[[musttail]]` and `preserve_none`, which make alone the interpreter a 45% faster.)

Build outputs go to `build-mimalloc/` or `build-system/`, with a `-jit` suffix
when JIT is enabled. The `build/` directory contains the build scripts and sources.
ClankBuilder keeps active build locks in `.clank-lock/` beside the output directories.

### Shared library SDK

Build a shared TinyPy runtime and package it for embedding with:

```sh
npm run build:tinypy:library:mac    # macOS, Homebrew LLVM
npm run build:tinypy:library:clang  # Linux or a native Clang installation
npm run build:tinypy:library:gcc    # Native GCC
npm run build:tinypy:library:win    # Windows, MinGW
```

Each command enables `--library --package --release --lto full --jit on --pgo auto`
with mimalloc. Clank builds the instrumented shared runtime, trains it through
the CLI on the same Python corpus as executable builds, merges the profiles,
and recompiles the library with PGO. The allocator, JIT/SLJIT, xxHash and yyjson
are included in the shared runtime. Shared builds have their own
`build-mimalloc-jit-shared/` output directory.

The result is `tmp/ci-artifacts/tinypy-sdk-<os>-<cpu>-release-lto-jit-pgo.zip`,
with a companion SHA-256 checksum. The ZIP contains `tinypy.dll` on Windows,
`libtinypy.so` on Linux or `libtinypy.dylib` on macOS, Windows import libraries
and required runtime DLLs where applicable, licenses, build metadata, an embedding
example, and these five public headers with their include paths preserved:

```text
include/tinypy.h
include/tinypy/tinypy.h
include/tinypy/vmath.h
include/tinypy/export.h
include/tinypy/config.h
```

Before archiving, the packaged headers and library are used to compile and run
the example as C and C++, including a native JIT execution check. See the
[SDK embedding instructions](build/EMBEDDING.md) for link commands and memory
ownership rules. Windows consumers define `TINYPY_USE_SHARED=1` before including
`tinypy.h`.

For a build without packaging, add `--library` to the ordinary builder command.
To package again using the existing training data, replace `--pgo auto` with
`--pgo use`. `--library` supports the allocator and JIT options, while `--package`
requires release, full LTO, profile-use, JIT and mimalloc. The CLI remains a
build/training helper and is not included in the SDK ZIP. PGO training runs on
the native host; run each command on the operating system the SDK targets.

The SDK commands require the updated Clank Builder 0.6.2 or newer in
`build/package.json`. ZIP creation on GNU-tar hosts uses the `zip` command;
macOS and Windows can use their bundled BSD tar.

The [optimized library workflow](.github/workflows/optimized-libraries.yml) builds
these SDKs with native Clang and matching `llvm-profdata` on Linux x64/ARM64,
Windows x64/ARM64 (LLVM-MinGW) and macOS ARM64. Every job uses full LTO, PGO,
JIT and mimalloc, validates the embedding example as C and C++, then uploads a
ZIP and checksum as `tinypy-sdk-<platform>-<arch>-release-lto-jit-pgo`. The ZIP
includes the five public headers listed above, the shared library (`.so`, `.dll`
or `.dylib`), Windows import libraries/runtime DLLs where applicable, the example
and licenses. Validation logs are uploaded even when a build fails. The workflow
runs for relevant pull requests, pushes to `main`/`master`, `v*` tags, and manually
through GitHub Actions' **Run workflow** button.

## Features

| Name            | Example                         | Supported |
| --------------- | ------------------------------- | --------- |
| If Else         | `if..else..elif`                | ✅       |
| Loop            | `for/while/break/continue`      | ✅       |
| Function        | `def f(x,*args,y=1):`           | ✅       |
| Subclass        | `class A(B):`                   | ✅       |
| List            | `[1, 2, 'a']`                   | ✅       |
| ListComp        | `[i for i in range(5)]`         | ✅       |
| Slice           | `a[1:2], a[:2], a[1:]`          | ✅       |
| Tuple           | `(1, 2, 'a')`                   | ✅       |
| Dict            | `{'a': 1, 'b': 2}`              | ✅       |
| F-String        | `f'value is {x}'`               | ✅       |
| Unpacking       | `a, b = 1, 2`                   | ✅       |
| Star Unpacking  | `a, *b = [1, 2, 3]`             | ✅       |
| Exception       | `raise/try..except..`           | ✅       |
| Dynamic Code    | `eval()/exec()`                 | ✅       |
| Reflection      | `hasattr()/getattr()/setattr()` | ✅       |
| Attribute Hooks | `__getattribute__/__setattr__/__delattr__` | ✅ |
| In-place Hooks  | `__iadd__/__imul__/...` (including `**=` and `@=`) | ✅ |
| Finalization    | Python `__del__` during GC and VM shutdown | ✅ |
| Import          | `import/from..import`           | ✅       |
| Context Block   | `with <expr> as <id>:`          | ✅       |
| Type Annotation | `def f(a:int, b:float=1)`       | ✅       |
| Generator       | `yield i`                       | ✅       |
| Decorator       | `@cache`                        | ✅       |
| Match Case      | `match code: case 200:`         | ✅       |
| Async/Await     | `async def... await`            | ✅       |
| Destructuring   | `x, y = my_dict.values()`       | ✅       |

Python attribute hooks support inheritance, descriptors and runtime replacement.
Delegate from an override to `object.__getattribute__(self, name)`,
`object.__setattr__(self, name, value)` or `object.__delattr__(self, name)`.
An `AttributeError` from ordinary attribute access invokes `__getattr__` when
present; explicitly calling `object.__getattribute__` does not invoke it.

Augmented assignment tries the corresponding `__i*__` method before the binary
operator and its reflected fallback. A missing hook or `NotImplemented` uses the
binary operation. List `+=` and `*=` retain the original list's identity.

`__del__` follows TinyPy's tracing collector: dropping the last reference does
not call it immediately. Collection handles cycles, ignores and reports errors,
and allows resurrection without a second automatic finalization. Finalized
objects and their referents may survive until a subsequent collection. VM
shutdown finalizes a snapshot of remaining registered instances while Python
runtime resources are still available. These lifetime rules follow the
[Python data model](https://docs.python.org/3/reference/datamodel.html#object.__del__).
Serialized code now uses format major version 2; regenerate older `.pyc` files
so augmented assignments retain their distinct dispatch semantics.

## Performance

### LuaJIT (CPU Speed)

| Benchmark            | LuaJIT v2.1     | TinyPy v0.7.1 | TinyPy vs LuaJIT        |
| -------------------- | --------------- | ------------- | ----------------------- |
| binarytrees          | 450.8 ms        |  23.8 ms      | -94.7% ( 19.0x faster)  |
| coro-prime-sieve     |  67.4 ms        |  38.7 ms      | -42.6% (  1.7x faster)  |
| merkletrees          | 1.592  s        | 0.434  s      | -72.7% (  3.7x faster)  |
| nbody                |  37.1 ms        |  26.2 ms      | -29.3% (  1.4x faster)  |
| primes               | 306.2 ms        | 165.1 ms      | -46.1% (  1.9x faster)  |
| spectral-norm        |  38.2 ms        |  36.3 ms      | -5%                    |
| __TOTAL__            |                 |               |  2.7x faster            |

(The large gap in binarytrees comes from automatic memoization, one of TinyPy's optimization passes. Without it, TinyPy is still faster than LuaJIT).

Measured in MacOS M3 Max (all benchmarks are measured with `hyperfine --warmup 2`).

### Node (CPU Speed)

| Benchmark            | Node v26.15.1   | TinyPy v0.7.1 | TinyPy vs Node.         |
| -------------------- | --------------- | ------------- | ----------------------- |
| binarytrees          | 164.4 ms        |  24.2 ms      | -85.3% (  6.8x faster)  |
| coro-prime-sieve     | 240.8 ms        |  36.4 ms      | -84.9% (  6.6x faster)  |
| merkletrees          | 158.6 ms        | 424.2 ms      |+167.4% (  2.7x slower)  |
| nbody                |  68.5 ms        |  26.4 ms      | -61.4% (  2.6x faster)  |
| primes               | 191.8 ms        | 166.5 ms      | -13.2% (  1.2x faster)  |
| __TOTAL__            |                 |               |  2.2x faster            |

Measured in MacOS M3 Max (all benchmarks are measured with `hyperfine --warmup 2`).

### CPython (CPU Speed)

(Note: these are old benchmarks. TinyPy v0.5.0 and newer versions have improved performance even more)

| Benchmark            | CPython v3.15.2 | TinyPy v0.4.0 | TinyPy vs CPython       |
| -------------------- | --------------- | ------------- | ----------------------- |
| descriptors.py       |  57.3 ms        |   9.4 ms      | -91.6% ( 11.9x faster)  |
| dict_0.py            | 212.8 ms        |  79.5 ms      | -62.6% (  2.7x faster)  |
| dict_1.py            | 292.7 ms        | 123.2 ms      | -57.9% (  2.4x faster)  |
| dict_lookup.py       |  80.8 ms        |  14.5 ms      | -82.0% (  5.6x faster)  |
| escape_partial.py    | 107.6 ms        |  10.0 ms      | -90.7% ( 10.8x faster)  |
| fib.py               | 845.0 ms        |   7.1 ms      | -99.2% (118.5x faster)  |
| float_arithmetic.py  | 110.6 ms        |  13.0 ms      | -88.2% (  8.5x faster)  |
| float_branches.py    |  97.7 ms        |   9.9 ms      | -89.8% (  9.8x faster)  |
| function_0.py        | 695.2 ms        |  11.8 ms      | -98.3% ( 58.8x faster)  |
| function_1.py        | 749.8 ms        |  12.1 ms      | -98.4% ( 61.8x faster)  |
| gc_live_heap.py      | 243.6 ms        |  47.5 ms      | -80.5% (  5.1x faster)  |
| inline_branches.py   | 126.2 ms        |  10.5 ms      | -91.6% ( 12.0x faster)  |
| inline_builtins.py   |  87.4 ms        |  19.7 ms      | -77.2% (  4.4x faster)  |
| inline_expressions.py| 158.2 ms        |   9.9 ms      | -93.7% ( 15.9x faster)  |
| leaf_calls.py        | 150.8 ms        |   9.2 ms      | -93.9% ( 16.4x faster)  |
| list_sroa.py         | 121.0 ms        |   9.1 ms      | -92.5% ( 13.3x faster)  |
| loop_0_if.py         | 210.5 ms        |  11.9 ms      | -94.4% ( 17.7x faster)  |
| loop_0.py            | 134.0 ms        |  12.0 ms      | -91.0% ( 11.1x faster)  |
| loop_1.py            | 236.8 ms        |  11.7 ms      | -95.1% ( 20.2x faster)  |
| loop_2.py            | 304.9 ms        |  11.8 ms      | -96.1% ( 25.7x faster)  |
| loop_3.py            | 1.071  s        | 0.029  s      | -97.3% ( 36.5x faster)  |
| loop_4.py            | 150.2 ms        | 108.6 ms      | -27.7%                  |
| negation_float.py    | 122.3 ms        |  11.5 ms      | -90.6% ( 10.6x faster)  |
| negation_int.py      |  97.1 ms        |  10.5 ms      | -89.2% (  9.3x faster)  |
| nested_loops.py      | 135.9 ms        |  11.1 ms      | -91.8% ( 12.2x faster)  |
| numeric_redundancy.py| 179.8 ms        |  14.5 ms      | -92.0% ( 12.4x faster)  |
| primes.py            | 1.287  s        | 0.563  s      | -56.3% (  2.3x faster)  |
| recursive.py         |  19.5 ms        |   7.5 ms      | -61.5% (  2.6x faster)  |
| sequence_iteration.py|  92.9 ms        |  17.1 ms      | -81.5% (  5.4x faster)  |
| simple.py            | 101.4 ms        |  19.5 ms      | -80.7% (  5.2x faster)  |
| sort.py              |  93.0 ms        |  27.7 ms      | -70.2% (  3.4x faster)  |
| sum.py               |  20.2 ms        |   7.7 ms      | -62.1% (  2.6x faster)  |
| tuple_index.py       |  57.7 ms        |   9.8 ms      | -83.1% (  5.9x faster)  |
| vec.py               | 1.401  s        | 0.019  s      | -98.6% ( 72.6x faster)  |
| __TOTAL__            |                 |               | 9.74x faster            |

Measured in x86_64_v3 Windows 11 (all benchmarks are measured with `hyperfine --warmup 2`).

### CPython (Memory Footprint)

| Benchmark            | CPython v3.15.2 | TinyPy v0.5.0 | TinyPy vs CPython        |
| -------------------- | --------------- | ------------- | ------------------------ |
| descriptors.py       |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| dict_0.py            |   9.2 MB        |   4.9 MB      | -46.6% (  1.9x lighter)  |
| dict_1.py            |   9.1 MB        |   5.3 MB      | -41.5% (  1.7x lighter)  |
| dict_lookup.py       |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| escape_partial.py    |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| fib.py               |   8.6 MB        |   4.3 MB      | -49.2% (  2.0x lighter)  |
| float_arithmetic.py  |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| float_branches.py    |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| function_0.py        |   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| function_1.py        |   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| gc_live_heap.py      |  32.4 MB        |  26.1 MB      | -19.6%                   |
| inline_branches.py   |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| inline_builtins.py   |   8.8 MB        |   7.2 MB      | -18.1%                   |
| inline_expressions.py|   8.5 MB        |   4.9 MB      | -42.9% (  1.8x lighter)  |
| leaf_calls.py        |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| list_sroa.py         |   8.5 MB        |   4.9 MB      | -42.9% (  1.8x lighter)  |
| loop_0_if.py         |   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| loop_0.py            |   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| loop_1.py            |   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| loop_2.py            |   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| loop_3.py            |   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| loop_4.py            | 229.8 MB        | 103.9 MB      | -54.8% (  2.2x lighter)  |
| negation_float.py    |   8.6 MB        |   4.9 MB      | -43.1% (  1.8x lighter)  |
| negation_int.py      |   8.6 MB        |   4.8 MB      | -43.6% (  1.8x lighter)  |
| nested_loops.py      |   8.7 MB        |   5.0 MB      | -42.1% (  1.7x lighter)  |
| numeric_redundancy.py|   8.5 MB        |   4.8 MB      | -43.9% (  1.8x lighter)  |
| primes.py            | 183.1 MB        | 157.7 MB      | -13.9%                   |
| recursive.py         |   8.6 MB        |   5.2 MB      | -39.6% (  1.7x lighter)  |
| sequence_iteration.py|   9.0 MB        |   5.7 MB      | -36.6% (  1.6x lighter)  |
| simple.py            |   8.5 MB        |   5.3 MB      | -37.5% (  1.6x lighter)  |
| sort.py              |  13.8 MB        |   7.6 MB      | -44.7% (  1.8x lighter)  |
| sum.py               |   8.6 MB        |   5.2 MB      | -39.3% (  1.6x lighter)  |
| tuple_index.py       |   8.6 MB        |   4.8 MB      | -43.4% (  1.8x lighter)  |
| vec.py               |   8.6 MB        |   5.4 MB      | -37.4% (  1.6x lighter)  |
| __TOTAL__            |                 |               | 1.716x lighter           |

Measured in ARM64 MacOS (all benchmarks are measured with `hyperfine --warmup 2`).

### PyPy (CPU Speed)

(Note: these are old benchmarks. TinyPy v0.5.0 and newer versions have improved performance even more)

| Benchmark            | PyPy v8.1.1     | TinyPy v0.4.0 | TinyPy vs PyPy          |
| -------------------- | --------------- | ------------- | ----------------------- |
| descriptors.py       |  38.3 ms        |   9.4 ms      | -75.4% (  4.1x faster)  |
| dict_0.py            |  93.9 ms        |  79.0 ms      | -15.9%                  |
| dict_1.py            | 140.9 ms        | 123.5 ms      | -12.4%                  |
| dict_lookup.py       |  47.2 ms        |  14.2 ms      | -70.0% (  3.3x faster)  |
| escape_partial.py    |  39.1 ms        |   9.9 ms      | -74.6% (  3.9x faster)  |
| fib.py               | 117.4 ms        |   7.2 ms      | -93.9% ( 16.4x faster)  |
| float_arithmetic.py  |  42.9 ms        |  13.2 ms      | -69.2% (  3.2x faster)  |
| float_branches.py    |  40.7 ms        |  10.1 ms      | -75.3% (  4.1x faster)  |
| function_0.py        |  43.1 ms        |  12.1 ms      | -72.1% (  3.6x faster)  |
| function_1.py        |  43.8 ms        |  12.6 ms      | -71.2% (  3.5x faster)  |
| gc_live_heap.py      | 185.5 ms        |  51.0 ms      | -72.5% (  3.6x faster)  |
| inline_branches.py   |  43.3 ms        |  10.8 ms      | -75.0% (  4.0x faster)  |
| inline_builtins.py   |  58.5 ms        |  19.7 ms      | -66.4% (  3.0x faster)  |
| inline_expressions.py|  40.4 ms        |   9.8 ms      | -75.7% (  4.1x faster)  |
| leaf_calls.py        |  39.7 ms        |   9.2 ms      | -76.8% (  4.3x faster)  |
| list_sroa.py         |  39.6 ms        |   9.2 ms      | -76.7% (  4.3x faster)  |
| loop_0_if.py         |  41.7 ms        |  11.7 ms      | -71.8% (  3.6x faster)  |
| loop_0.py            |  41.0 ms        |  11.8 ms      | -71.1% (  3.5x faster)  |
| loop_1.py            |  43.2 ms        |  11.6 ms      | -73.2% (  3.7x faster)  |
| loop_2.py            |  42.7 ms        |  11.7 ms      | -72.5% (  3.6x faster)  |
| loop_3.py            |  61.1 ms        |  28.9 ms      | -52.7% (  2.1x faster)  |
| loop_4.py            | 228.5 ms        | 110.3 ms      | -51.7% (  2.1x faster)  |
| negation_float.py    |  41.0 ms        |  10.9 ms      | -73.6% (  3.8x faster)  |
| negation_int.py      |  39.9 ms        |  10.0 ms      | -75.0% (  4.0x faster)  |
| nested_loops.py      |  42.4 ms        |  11.1 ms      | -73.8% (  3.8x faster)  |
| numeric_redundancy.py|  45.0 ms        |  14.3 ms      | -68.2% (  3.1x faster)  |
| primes.py            | 563.1 ms        | 564.3 ms      | + 0.2%                  |
| recursive.py         |  36.2 ms        |   7.8 ms      | -78.4% (  4.6x faster)  |
| sequence_iteration.py|  45.4 ms        |  17.3 ms      | -62.0% (  2.6x faster)  |
| simple.py            |  53.5 ms        |  19.5 ms      | -61.2% (  2.6x faster)  |
| sort.py              |  92.5 ms        |  28.4 ms      | -69.3% (  3.3x faster)  |
| sum.py               |  37.6 ms        |   7.8 ms      | -79.2% (  4.8x faster)  |
| tuple_index.py       |  40.3 ms        |  10.0 ms      | -75.1% (  4.0x faster)  |
| vec.py               |  81.4 ms        |  19.0 ms      | -76.6% (  4.3x faster)  |
| __TOTAL__            |                 |               | 3.36x faster            |

Measured in x86_64_v3 Windows 11 (all benchmarks are measured with `hyperfine --warmup 2`).

(PyPy is considered a lot heavier than CPython, so there's no point on making a memory footprint comparative of TinyPy vs PyPy).

# TinyPy: More in-depth

**Tiny, embeddable, and fast.**

TinyPy is a lightweight, high-performance Python runtime written in C, featuring a register-based virtual machine, a multi-stage optimizing compiler, a native just-in-time compiler powered by SLJIT, and a custom generational, parallel Sticky Immix garbage collector.

TinyPy is designed to deliver excellent execution performance while maintaining a remarkably small memory footprint, low startup latency, fast compilation times, and minimal binary size.

Unlike Python implementations that primarily focus on maximizing execution throughput at the expense of runtime complexity and memory consumption, TinyPy treats performance, memory efficiency, embeddability, and implementation compactness as equally important design goals.

The result is a compact Python execution engine particularly suitable for embedded scripting, game engines, resource-constrained environments, native applications, and performance-sensitive workloads.

## Key Features

- Register-based bytecode interpreter.
- Multi-stage optimizing compiler architecture.
- High-level, SSA-based intermediate representation (HIR).
- Mid-level intermediate representation (MIR) for JIT compilation.
- Low-level intermediate representation (LIR) for native code generation.
- Native JIT compilation of hot functions and loops.
- SLJIT-powered machine code generation.
- Custom graph-coloring register allocator.
- Speculative optimization and type specialization.
- Escape analysis and scalar replacement of aggregates.
- Function, method, and constructor inlining.
- Automatic memoization of eligible pure functions.
- Optimized object allocation and attribute access.
- Generational, parallel Sticky Immix garbage collector.
- Thread-local allocation buffers (TLABs).
- Selective object evacuation.
- Compact 16-byte runtime value representation.
- Specialized memory allocators and data structures.
- SIMD-accelerated XXH3 hashing.
- Profile-guided optimization (PGO).
- Link-time optimization (LTO).
- Native foreign function interface (FFI).
- Embedding and native extension APIs.
- Support for pybind11 in compatible API scenarios.
- Interactive REPL.
- Bytecode serialization and disassembly tools.
- Cross-platform support for Windows, Linux, and macOS.
- Support for 64-bit x86 and ARM architectures.

## Design Philosophy

TinyPy is built around five fundamental principles.

### Performance

Every major component of the runtime is designed with performance in mind, from parsing and intermediate representations to bytecode dispatch, native code generation, memory allocation, and garbage collection.

Rather than relying exclusively on JIT compilation to achieve good performance, TinyPy distributes optimization opportunities across its entire execution pipeline.

This allows both interpreted and JIT-compiled code to benefit from compiler optimizations.

### Memory Efficiency

Memory consumption is a first-class optimization target.

TinyPy minimizes object sizes, interpreter frame sizes, temporary compiler allocations, runtime metadata, and the overhead associated with dynamically typed values.

Reducing memory consumption is not only beneficial for resource-constrained environments. It also improves data locality, reduces cache pressure, decreases memory bandwidth requirements, and can directly contribute to higher execution throughput on modern processors.

### Embeddability

TinyPy is designed to be integrated into existing native applications without introducing a large runtime dependency.

Its compact implementation and native interoperability facilities make it suitable as an embedded scripting engine for game engines, simulation software, desktop applications, automation tools, and other native systems.

### Fast Compilation

An optimizing compiler should not introduce excessive compilation overhead, particularly when executing short-lived scripts or dynamically compiling frequently executed code.

TinyPy uses compact intermediate representations, specialized compiler allocators, carefully selected optimization passes, and a lightweight native code generation backend to keep compilation latency low.

### Simplicity

TinyPy deliberately avoids unnecessary architectural complexity.

Its compiler and runtime are designed to remain relatively small, maintainable, and understandable without sacrificing important optimization capabilities.

Complexity is introduced where it provides measurable improvements in execution performance, memory consumption, or compilation efficiency.

## Execution Architecture

TinyPy uses a multi-stage compilation pipeline that combines high-level semantic optimizations with register-based interpretation and native JIT compilation.

```
    Python Source Code
            |
            v
       Lexer / Parser
            |
            v
            HIR
    High-Level IR + SSA
            |
    Semantic Optimizations
            |
            v
    Register-Based Bytecode
            |
            v
     Virtual Machine --------> Execution
            |
     Hot Functions / Loops
            |
            v
            MIR
      JIT Optimizations
            |
            v
            LIR
      Register Allocation
            |
            v
           SLJIT
            |
            v
      Native Machine Code
            |
            v
        CPU Execution
```

The architecture separates language-level semantics from machine-level optimizations, allowing each compiler stage to operate on an intermediate representation specifically designed for its responsibilities.

Unlike implementations that translate Python source code directly into stack-based bytecode, TinyPy introduces a dedicated high-level intermediate representation before generating executable bytecode.

Consequently, substantial optimization can take place before the interpreter begins executing a function.

## High-Level Intermediate Representation (HIR)

The HIR is TinyPy's language-aware optimizing intermediate representation.

It represents Python operations using explicit values, control-flow graphs, SSA form, and semantic information about the operations being performed.

The HIR enables optimizations that would be difficult or unnecessarily expensive to implement directly on conventional bytecode.

Its responsibilities include:

- Control-flow graph construction.
- Static single assignment form.
- Value and type analysis.
- Instruction effect analysis.
- Constant propagation and folding.
- Dead code elimination.
- Dead store elimination.
- Global value numbering.
- Loop-invariant code motion.
- Escape analysis.
- Scalar replacement of aggregates.
- Automatic memoization analysis.
- Register-oriented lowering.

By performing these optimizations before bytecode generation, TinyPy can improve execution performance even when JIT compilation is disabled or when a particular function never becomes hot enough to justify native compilation.

The HIR also provides a suitable foundation for Python-specific semantic optimizations that would otherwise be difficult to express in a lower-level JIT representation.

HIR data structures are compact and primarily transient. Temporary compiler data can be released after lowering, reducing the long-term memory cost of compilation.

## Register-Based Virtual Machine

TinyPy executes optimized register-based bytecode rather than using a conventional operand-stack interpreter.

Instructions operate directly on virtual registers, reducing the amount of implicit stack manipulation required during execution.

This architecture offers several advantages:

- Reduced bytecode dispatch overhead.
- Fewer temporary push and pop operations.
- More explicit data dependencies.
- Efficient local variable access.
- Improved register reuse.
- Smaller interpreter frames in suitable workloads.
- Better opportunities for instruction specialization.
- A more natural transition into JIT intermediate representations.

The interpreter also supports specialized bytecode instructions and superinstructions.

Superinstructions combine common instruction sequences into more efficient operations, potentially reducing dispatch overhead and redundant runtime work.

The interpreter is designed to provide good standalone performance rather than acting solely as a temporary execution tier before JIT compilation.

This is especially important for short-lived scripts, cold functions, infrequently executed code, and applications where JIT compilation is unavailable or undesirable.

## Just-In-Time Compiler

TinyPy includes a lightweight optimizing JIT compiler that translates frequently executed functions and loops into native machine code.

The JIT uses SLJIT as its machine code generation backend, avoiding the need to embed a heavyweight general-purpose compiler framework such as LLVM.

SLJIT's compact architecture allows TinyPy to generate native code while maintaining small executable sizes and low compilation latency.

TinyPy implements its own intermediate representations, optimization passes, register allocation, and Python-specific compilation logic above SLJIT.

This provides a high degree of control over the generated code without introducing a large external compiler infrastructure.

### Function and Loop Compilation

TinyPy can compile both functions and suitable hot loop regions.

Compiling loops independently allows execution to benefit from native code generation even when compiling an entire function is unnecessary or impractical.

The JIT can optimize frequently executed operations by exploiting information discovered during execution, such as observed value types and method targets.

Specialized native paths can avoid generic interpreter operations and reduce the overhead associated with dynamically typed execution.

When an optimization's assumptions no longer hold, execution must preserve Python semantics through appropriate fallback paths and runtime state synchronization.

## Mid-Level Intermediate Representation (MIR)

The MIR is the primary optimizing representation used by the JIT compiler.

Unlike the HIR, which focuses primarily on Python semantics and optimizations applicable before execution, the MIR is designed to exploit runtime information and prepare operations for efficient native execution.

The MIR provides a foundation for optimizations such as:

- Runtime type specialization.
- Speculative optimization.
- Constant propagation.
- Dead code elimination.
- Escape analysis.
- Scalar replacement of aggregates.
- Function and method inlining.
- Specialized arithmetic operations.
- Redundant operation elimination.
- Loop optimizations.
- Runtime value unboxing where possible.

Maintaining separate HIR and MIR optimization stages allows TinyPy to optimize both cold and hot code without forcing all compiler optimizations into a single representation.

The HIR can optimize a program before it runs, while the MIR can take advantage of information available specifically during JIT compilation.

## Low-Level Intermediate Representation (LIR)

The LIR represents operations close to the requirements of native machine code generation.

At this stage, high-level Python operations have been lowered into more explicit computational operations, runtime helper calls, control-flow instructions, and machine-oriented data dependencies.

The LIR is responsible for preparing optimized code for physical register allocation and final machine code emission.

Its responsibilities include:

- Low-level instruction representation.
- Physical register allocation.
- Register spill management.
- Register reload and spill rewriting.
- Machine-oriented instruction lowering.
- Low-level peephole optimizations.
- Preparation of SLJIT instructions.

By keeping architecture-specific lowering separate from higher-level optimization, TinyPy can preserve portability while maintaining control over the quality of generated native code.

## Graph-Coloring Register Allocation

TinyPy implements its own register allocator based on graph coloring.

The allocator analyzes virtual register liveness and interference relationships to determine which values can safely share physical CPU registers.

Its primary objectives are:

- Maximizing physical register utilization.
- Reducing unnecessary memory accesses.
- Minimizing register spills.
- Keeping frequently accessed values in registers.
- Reducing redundant register transfers.
- Improving the quality of generated native code.

Register allocation is particularly important for dynamically typed languages, where generic runtime representations and frequent runtime helper calls can otherwise introduce substantial memory traffic.

TinyPy's register allocator works together with type specialization, unboxing, and escape analysis to keep optimized computations in CPU registers whenever possible.

## Advanced Compiler Optimizations

TinyPy implements several advanced optimization techniques throughout its compiler pipeline.

### Sparse Conditional Constant Propagation

Sparse Conditional Constant Propagation (SCCP) analyzes constant values and control flow simultaneously.

SCCP can discover constant expressions, fold predictable branches, and identify unreachable code.

This reduces the amount of work performed during execution and exposes additional opportunities for subsequent optimization passes.

### Dead Code Elimination

Dead Code Elimination (DCE) removes instructions whose results are never used and whose execution has no observable effects.

The analysis must account for Python's dynamic semantics, including potential exceptions and operations that may invoke user-defined behavior.

Removing redundant instructions improves execution performance, reduces bytecode and native code sizes, and decreases register pressure.

### Dead Store Elimination

Dead Store Elimination (DSE) removes writes that are provably overwritten or otherwise unnecessary before their values can be observed.

This allows the compiler to reduce redundant memory operations while preserving Python's observable behavior.

### Escape Analysis

Escape analysis determines whether an allocated object can become observable outside its current optimization region.

Objects that do not escape may be eligible for allocation elimination or scalar replacement.

This is especially useful for temporary objects, short-lived containers, and objects repeatedly created inside computational loops.

Avoiding unnecessary allocations reduces both direct allocation overhead and the work performed by the garbage collector.

### Scalar Replacement of Aggregates

Scalar Replacement of Aggregates (SROA) decomposes eligible aggregate objects into their individual components.

Instead of allocating an object and subsequently reading or writing its fields, the compiler can represent those fields as independent values.

These values may remain in virtual or physical registers throughout execution.

For example, computations involving temporary vector-like objects can sometimes be transformed into primitive arithmetic operations without allocating the intermediate objects.

When an optimized object becomes observable outside the region, it may need to be materialized into a conventional runtime object.

### Function and Method Inlining

TinyPy can inline eligible Python functions and methods into their callers.

Inlining removes call overhead and exposes the function body to the surrounding optimization pipeline.

This creates additional opportunities for:

- Constant propagation across function boundaries.
- Parameter and result specialization.
- Escape analysis across calls.
- Allocation elimination.
- Redundant instruction elimination.
- Register-based execution of intermediate values.

Inlining is particularly effective for small functions, frequently called methods, constructors, and arithmetic operations implemented through Python's special methods.

### Constructor Inlining

Object construction can introduce substantial overhead in dynamic languages.

TinyPy can inline eligible constructors, including their initialization logic, into native code.

When combined with escape analysis and scalar replacement, constructor inlining can eliminate temporary object allocations entirely in suitable cases.

This is especially beneficial for workloads involving small mathematical objects and object-oriented numerical computations.

### Loop-Carried Allocation Elimination

TinyPy can optimize certain objects that remain live across loop iterations.

Instead of allocating a new object during every iteration, eligible object state can be represented as individual values throughout the loop.

The corresponding object can be materialized when required upon leaving the optimized region.

This optimization reduces allocation rates, garbage collection pressure, and pointer indirection in allocation-intensive loops.

### Loop-Invariant Code Motion

Loop-Invariant Code Motion (LICM) identifies eligible computations that produce the same result during every iteration of a loop.

When safe, these computations can be moved outside the loop.

This reduces repeated work and can simplify the resulting native code.

### Global Value Numbering

Global Value Numbering (GVN) identifies computations that produce equivalent values across the control-flow graph.

Equivalent operations can be reused rather than executed repeatedly, provided that dependencies, side effects, and Python's dynamic semantics permit the transformation.

### Register Promotion

Frequently accessed variables can be promoted from memory-backed storage into registers within optimized execution regions.

Their values can remain in registers while the region executes and be synchronized with the runtime when required.

This optimization can also benefit suitable module-level variables used inside hot loops, avoiding repeated generic global variable access.

### Specialized Iteration

TinyPy optimizes common iteration patterns, including suitable loops over integer ranges.

During native execution, a range-based loop can often be represented using primitive integer counters rather than repeatedly invoking the generic Python iteration protocol.

This substantially reduces the overhead associated with numerical loops.

## Automatic Memoization

TinyPy includes an automatic memoization optimization for eligible Python functions.

Memoization allows the runtime to cache the result of a function call and reuse it when the same function is invoked with equivalent arguments.

Unlike manually applied memoization decorators, automatic memoization is driven by compiler analysis.

The compiler identifies suitable functions whose results can safely be reused without changing observable program behavior.

Eligible functions must satisfy conservative requirements regarding purity, argument representation, mutable state, and side effects.

Automatic memoization can provide significant improvements in workloads involving repeated deterministic computations, particularly recursive algorithms and frequently repeated function calls.

The optimization is integrated into the compiler pipeline rather than being implemented exclusively as a library-level feature.

## Garbage Collection

TinyPy implements a custom generational, parallel garbage collector based on the Sticky Immix algorithm.

The collector is written in C and designed to balance allocation performance, memory efficiency, cache locality, collection throughput, and pause times.

Rather than relying on a conventional reference-counting architecture, TinyPy uses tracing garbage collection to automatically manage the lifetime of runtime objects.

### Immix Memory Organization

Immix organizes managed memory into blocks and smaller allocation lines.

This allows the collector to reuse free regions efficiently while maintaining good spatial locality for consecutively allocated objects.

The organization combines relatively inexpensive bump-pointer allocation with mechanisms for reclaiming partially occupied memory regions.

### Generational Collection

The collector exploits the generational hypothesis: many allocated objects become unreachable shortly after their creation.

Generational collection allows TinyPy to focus collection work on younger objects instead of repeatedly traversing the entire managed heap.

This is particularly valuable for Python workloads involving temporary objects, intermediate computational results, and short-lived containers.

### Sticky Immix

Sticky Immix uses persistent marking information to distinguish previously survived objects from newer allocations.

This enables efficient generational collection without requiring every surviving object to be copied into a separate generation.

The design reduces unnecessary object movement and combines generational behavior with the memory organization and allocation characteristics of Immix.

### Thread-Local Allocation Buffers

TinyPy uses thread-local allocation buffers (TLABs) to reduce synchronization overhead during object allocation.

A thread can allocate objects from its local allocation region without acquiring a global allocator lock for every allocation.

This provides a fast allocation path and reduces contention when multiple threads allocate objects concurrently.

### Parallel Collection

Garbage collection work can be distributed across multiple collector threads.

Parallel collection allows the runtime to exploit available CPU cores to reduce the duration of collection phases.

The default collector configuration uses parallel stop-the-world collection.

A concurrent collection mode is also available, but is disabled by default because parallel stop-the-world collection currently provides better overall throughput in the tested workloads.

### Selective Evacuation

The collector supports selective evacuation of objects from fragmented memory regions.

Rather than moving every surviving object during collection, TinyPy can target regions where evacuation is beneficial.

This helps control fragmentation while avoiding unnecessary copying and memory traffic.

### Collection Pauses

In measured workloads, typical observed garbage collection pauses have been approximately 0.2–0.8 milliseconds.

Actual pause times depend on heap size, object lifetime distribution, allocation rate, workload characteristics, and collector configuration.

Low collection latency is particularly important for interactive applications, games, and other latency-sensitive embedded environments.

## Memory Management and Data Locality

TinyPy applies memory-oriented optimization throughout both the runtime and compiler.

Its memory management strategy includes:

- Compact runtime object representations.
- A 16-byte dynamically typed value representation.
- Specialized allocation paths.
- Compact container layouts.
- Reduced initial dictionary capacities.
- Carefully tuned dynamic array growth policies.
- Arena allocation for temporary compiler data.
- Prompt release of temporary compilation memory.
- Reuse of allocated memory where appropriate.
- Specialized memory regions for frequently allocated objects.
- Cache-conscious data structure design.

TinyPy also makes use of mimalloc-based allocation infrastructure to improve general-purpose memory allocation efficiency.

The objective is not simply to minimize the amount of allocated memory.

Reducing the size of frequently accessed data structures allows more useful information to fit into the CPU cache, potentially reducing cache misses and improving execution throughput.

TinyPy treats memory layout and allocator behavior as integral components of runtime optimization rather than implementation details to be addressed after the compiler has been developed.

## Compact Runtime Value Representation

TinyPy uses a compact 16-byte representation for dynamically typed runtime values.

This representation balances support for Python's dynamic typing with efficient value movement, storage, and access.

Reducing the size of runtime values provides several benefits:

- Smaller interpreter frames.
- More compact arrays and containers.
- Reduced memory bandwidth consumption.
- Improved CPU cache utilization.
- Lower memory consumption across the runtime.
- Reduced overhead when transferring values between execution tiers.

Larger specialized values, such as certain vector types, can be represented using dedicated heap objects managed by the garbage collector rather than increasing the size of every runtime value.

## Hashing

TinyPy uses XXH3, a high-performance hashing algorithm with SIMD-accelerated implementations.

Hashing performance is important for dynamically typed languages because hash-based data structures are frequently used to implement dictionaries, symbol tables, runtime metadata, and optimization caches.

Efficient hashing contributes to reduced lookup overhead and improved performance in workloads that make extensive use of hash-based operations.

## Native Interoperability

TinyPy provides native interoperability facilities designed to integrate Python execution into existing C and C++ applications.

These facilities include:

- An embedding API.
- A substantial subset of the CPython C API.
- Foreign function interface support.
- Native function integration.
- Native module integration.
- Support for compatible pybind11 bindings.

Native interoperability allows host applications to expose their functionality to Python scripts without requiring the entire CPython runtime.

TinyPy is particularly suitable for applications in which Python acts as a high-level scripting layer over performance-critical native code.

The CPython C API implementation is not complete, and compatibility with existing native extensions depends on the APIs and implementation details they require.

TinyPy should not be considered a universally ABI-compatible replacement for CPython.

## Embedded Scripting

Embedded scripting is one of TinyPy's primary intended use cases.

TinyPy combines Python's expressive syntax with a small native runtime, efficient memory management, and native compilation capabilities.

Potential applications include:

- Game engine scripting.
- Gameplay logic and artificial intelligence.
- Simulation environments.
- Native application automation.
- Application configuration and customization.
- Plugin architectures.
- Domain-specific scripting environments.
- Robotics and embedded applications.
- Performance-sensitive tools.
- Native software extensibility.

Unlike a general-purpose Python distribution, TinyPy does not aim to include every external dependency or every standard library module.

Host applications can provide domain-specific functionality through native modules, bindings, and custom integration mechanisms.

This allows embedded applications to expose precisely the functionality they require without unnecessarily increasing the size or complexity of the runtime.

## Profile-Guided Optimization

TinyPy supports Profile-Guided Optimization (PGO) to optimize the native runtime itself.

PGO collects execution profiles from representative workloads and uses this information during compilation to guide optimization decisions.

Potential benefits include:

- Improved inlining decisions.
- Better branch layout.
- Improved instruction locality.
- More efficient hot-path optimization.
- Reduced instruction cache pressure.

TinyPy's PGO build process is automated through Clank Builder.

The build system can compile an instrumented version of the runtime, execute a training workload, collect profiling information, and rebuild the final optimized executable.

To validate and package that executable with Clank Builder 0.6 or newer:

```sh
bun run build/tinypy.build.ts --release --lto full --jit on --pgo auto --allocator mimalloc --package
```

Clank tests the staged executable, confirms native JIT execution, includes runtime
licenses and Windows DLLs, and writes the archive and checksum to
`tmp/ci-artifacts/`. Captured validation logs go to `tmp/ci-validation/`.
`--pgo use --package` reuses existing training data; the build result supplies the
actual profile paths, including profiles in the configuration cache.

PGO optimization applies to the runtime implementation itself, complementing the optimizations performed by TinyPy's Python compiler and JIT.

## Link-Time Optimization

TinyPy also supports Link-Time Optimization (LTO).

LTO enables the native compiler to perform optimizations across translation unit boundaries that would normally be unavailable during separate compilation.

Combined with PGO, LTO allows the native compiler to optimize the interpreter, garbage collector, compiler infrastructure, runtime helpers, and other components more effectively.

This improves the performance and, in suitable configurations, the compactness of the entire runtime.

## Performance

TinyPy aims to achieve high execution throughput without compromising memory efficiency or binary size.

In recent project-maintained benchmark results, TinyPy outperformed PyPy in all 39 tested benchmarks.

Memory consumption was also lower than PyPy across all 39 benchmarks. Compared with CPython, TinyPy never exceeded CPython's memory consumption in any of those workloads.

These results demonstrate the potential of combining:

- High-level semantic optimizations.
- Efficient register-based interpretation.
- Specialized native compilation.
- Aggressive allocation elimination.
- Compact runtime data structures.
- Cache-conscious memory organization.
- Generational garbage collection.

## Small Runtime Footprint

Despite incorporating multiple intermediate representations, an optimizing JIT compiler, a graph-coloring register allocator, native interoperability facilities, and a generational garbage collector, TinyPy maintains a compact executable.

Representative optimized builds have produced executable sizes of approximately:

| Platform | Executable Size |
|----------|----------------:|
| Linux    | 1.8 MB          |
| Windows  | 2.0 MB          |
| macOS    | 1.8 MB          |

Actual binary sizes vary depending on compiler configuration, target architecture, enabled features, and linkage options.

These sizes make TinyPy attractive for applications where distributing a larger language runtime would be undesirable.

## Platform Support

TinyPy targets modern 64-bit systems and supports the following operating systems:

- Linux.
- Windows.
- macOS.

Supported processor architectures include:

- x86-64.
- AArch64 (ARM64).

TinyPy's native code generation infrastructure is built around SLJIT, providing a portable foundation for generating machine code without dedicating an entirely separate compiler implementation to each supported platform.

The project focuses on 64-bit architectures and does not target legacy 32-bit x86 systems.

## Python Compatibility

TinyPy aims to provide broad compatibility with the Python language while maintaining a compact and embeddable implementation.

However, TinyPy is an independent Python runtime rather than a complete reimplementation of the CPython ecosystem.

Its compatibility goals prioritize the Python language itself and the functionality most relevant to embedded scripting and performance-sensitive applications.

Some CPython-specific behavior, standard library modules, native extension interfaces, and less commonly used language features may be unavailable or incomplete.

Current limitations include incomplete support for CPython's C API and arbitrary-precision integer semantics.

`try` statements support `except`, `else`, and `finally`. Cleanup handles returns and loop exits, and preserves pending state across `yield` and `await`.

Generator expressions such as `(value for value in items)` and `sum(value for value in items)` evaluate lazily, support multiple `for`/`if` clauses, and keep iteration variables in a separate scope. Asynchronous generator expressions are also supported.

TinyPy supports asynchronous Python language constructs, including `async` and `await`, but does not currently provide the complete CPython `asyncio` ecosystem.

The long-term objective is to expand compatibility without compromising the runtime's fundamental design goals.

## Relationship to Other Python Implementations

TinyPy occupies a different design space from conventional Python implementations.

CPython primarily focuses on language compatibility, ecosystem support, stability, and serving as the reference implementation of Python.

PyPy focuses heavily on dynamic language optimization through its meta-tracing JIT infrastructure.

TinyPy instead prioritizes the combination of:

- A compact native implementation.
- Low memory consumption.
- Fast register-based interpretation.
- Explicit multi-stage compiler optimization.
- Lightweight native code generation.
- Low compilation overhead.
- Native embeddability.

Its JIT compiler is explicitly designed around Python execution and uses a conventional multi-stage (MIR, LIR, and SLJIT IR) optimizing compiler architecture rather than a meta-tracing infrastructure.

TinyPy does not attempt to replace every existing Python implementation. Instead, it aims to offer a distinct alternative for applications that benefit from Python's expressiveness but require a smaller, faster, and more easily embedded runtime.

## Project Goals

TinyPy's ongoing development is guided by the following objectives:

- Deliver competitive execution performance.
- Keep the runtime and executable as small as possible.
- Minimize memory consumption and allocation overhead.
- Maintain excellent performance without requiring JIT compilation for every function.
- Reduce compilation latency.
- Preserve Python semantics during optimization.
- Expand safe high-level and runtime-driven optimizations.
- Improve native interoperability.
- Provide an efficient scripting environment for native applications.
- Remain portable across modern 64-bit platforms.
- Maintain a compact and understandable compiler architecture.

TinyPy is an exploration of how much performance can be achieved by combining careful runtime engineering, modern compiler techniques, efficient memory management, and a relentless focus on implementation efficiency.

High performance does not necessarily require a heavyweight runtime.

**TinyPy is tiny by design, fast by engineering, and embeddable by nature.**

## Acknowledgements

TinyPy would not exist without [PocketPy](https://github.com/pocketpy/pocketpy),
created by [blueloveTH](https://github.com/blueloveTH). These parts of TinyPy
come from it, used with the author's permission:

- The parser and its error reporting.
- Most of the built-in modules (`json` is TinyPy's own).
- The design of the C embedding API.

Thank you for the great work, and for your kindness and support.

TinyPy also builds on these excellent projects:

- [SLJIT](https://github.com/zherczeg/sljit): machine code generation.
- [mimalloc](https://github.com/microsoft/mimalloc): memory allocation.
- [yyjson](https://github.com/ibireme/yyjson): JSON parsing and writing.
- [xxHash](https://github.com/Cyan4973/xxHash): hashing.
