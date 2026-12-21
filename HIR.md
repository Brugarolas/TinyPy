# Python HIR migration — regional SSA and whole-body CFG

Base snapshot: `d98679a875acf25d9c691e0444b7ee955a036f5c`.

## Design

The existing parser still emits the serialized compiler instruction stream.
Register lowering now constructs a transient HIR control-flow graph for the
entire reachable body. Blocks reference instruction spans instead of copying
instructions. Incoming operand slots are explicit block parameters, and edges
record fallthrough, branch and synthetic handler-entry transfers. The register
emitter walks these blocks directly. The graph and analysis arrays are owned by
its existing `FrontendArena` and released on every lowering exit.

`hir_cfg.c` owns opcode stack contracts, reachability, block construction,
verification and definite local binding. The binding solver propagates block
GEN/KEEP summaries through a deduplicated worklist; the merge is intersection.
The verifier checks operand availability (not only the net depth delta), block
coverage, edge targets, matching incoming depths and canonical stack space.
The existing conservative handling of exception regions containing DELETE_FAST
is retained; synthetic handler-entry edges are not full exceptional SSA edges.

`hir.c` implements regional SSA value IDs, non-speculative escape analysis,
scalar replacement of fresh exact tuple/list literals, projection forwarding
and dead-definition elimination. `hir_lower.inc` connects it to the existing
register emitter. Regions are bounded by source lines, blocks, and observable
operations. Unknown or escaping cases are lowered by the original instruction
emitter. No assumptions about replaceable Python dunder methods are introduced.

The CFG additionally computes the maximum number of *canonical* operand slots
needed at control-flow boundaries or explicit materialization instructions.
The register allocator reserves these slots rather than reserving the maximum
operand-stack depth in addition to block-local temporaries. This reduces
`RegCode::nregs` without changing the existing register bytecode encoding,
register optimizer, JIT ABI, serialization format or memoization analysis.

This is a transitional whole-body CFG HIR, **not yet whole-body SSA**. The
legacy instructions, local frame locations, and the virtual-stack adapter
remain until the direct frontend and lowering migration. Full exceptional
edges, effect analysis, type inference, global EA/SROA, SCCP, and eliminating
the serialized stack instruction stream are subsequent work.

## Build and A/B switches

Build normally with Clank Builder; the compiler source glob discovers the new
C files. Both optimizations are enabled by default:

- `TINYPY_ENABLE_HIR=0`: disable regional scalarization and frame compaction; the
  whole-body CFG is still used by the register emitter.
- `TINYPY_HIR_COMPACT_FRAMES=0`: retain regional SSA/SROA, but use the previous
  canonical frame reservation. This isolates the frame-layout change.

For example, on macOS using the Homebrew LLVM toolchain:

```sh
bun run build/tinypy.build.ts --release --compiler clang \
  --toolchain-dir "$(brew --prefix llvm)/bin" --jit off --allocator mimalloc
```

To compare, copy the output executable to a separate file before rebuilding:

```sh
TINYPY_LIB_CFLAGS='-DTINYPY_ENABLE_HIR=0' \
  bun run build/tinypy.build.ts --release --compiler clang \
  --toolchain-dir "$(brew --prefix llvm)/bin" --jit off --allocator mimalloc
```

On the Linux test environment, Bun was unavailable, so Clank ran under Node
22.16 with `--experimental-strip-types`. The original source also needed
`TINYPY_EXTRA_CFLAGS=-D_GNU_SOURCE` to expose `readlink` in strict C11. The
project build configuration was not changed to force this flag.

## Tests

```sh
sh tests_c/run_hir_tests.sh /absolute/path/to/tinypy
CC=clang sh tests_c/run_hir_tests.sh
python3 tools/hir_verify.py /absolute/path/to/tinypy --disabled
```

The final command is for a baseline or HIR-disabled build only; for a build
with just compact frames disabled use `--no-compact-frames` instead. The tests
use the real compiler headers and arena (only its allocation ABI is stubbed),
validate a 12,001-block graph, malformed control flow, bound-local merges,
short-circuit paths, handler seeds and the exact register-bytecode dumps.
The runtime probe checks escaping aggregates and throwing unpack operations
are retained. It also checks frame register counts (13 -> 9, 8 -> 5).

The release validation on Linux x86-64 included 185 Python test scripts
(including the new HIR regression script) and the 40 original benchmarks. GCC 14.2 release, system allocator, JIT off; GCC
14.2 release, mimalloc, JIT on; and Clang 17 release, system allocator, JIT off
were used. The existing RegVM-to-MIR target passed with GCC and JIT enabled.
Standalone HIR tests passed with GCC and Clang and with GCC ASan/UBSan.
The real HIR semantic and dump probe also passed with GC verification, forced
evacuation and allocation stress enabled. No PGO/LTO timing claims are made.

One pre-existing debug failure was reproduced in the unmodified snapshot:
`tests/155_match_patterns.py` asserts in `py_dict_len` on a `dict` subclass.
The other 184 scripts passed in debug. The legacy `tests_c/run_regvm_tests.sh`
uses stale stubs and paths and fails in both the original and updated trees;
its HIR link dependencies have been added, but its unrelated fixtures have not
been rewritten. macOS/Windows runtime validation has not been performed here.

## Focused performance probe

`tools/hir_swap_bench.py` executes 1,000,001 swaps with a result assertion.
Compare the original snapshot and the new build with identical compiler,
allocator and JIT settings. The benchmark is intentionally outside the
standard benchmark/PGO corpus. The Linux GCC 14.2 release/system/JIT-off run,
with 3 warmups per binary and 21 alternating measurements, gave internal
wall-time medians of 38.182 ms (original) and 22.017 ms (updated), about 1.73x.
This is a focused allocation-elimination microbenchmark, not a whole-suite
speedup. The register-slot reductions are static frame-layout measurements,
not measured changes in peak RSS.

# Phase 3 — normal-flow SSA, effect analysis and type facts

The new `hir_ssa.h` / `hir_ssa.c` layer constructs whole-body SSA for
**operand values** in supported normal-flow CFGs. Every operation records an
explicit opcode, immediate, operand span and result ID range. Every incoming
block slot is a fresh parameter ID, and every edge carries explicit arguments.
Stack shuffles only rename values. `FOR_ITER` defines its item only on the
success edge; chained comparison failure defines a new `False` on the taken
edge, matching RegVM (not the original comparison result). Multiple unpack
results are numbered in the order they enter the operand vector. The verifier
replays every operation and edge and checks exact value IDs, not just depth.

This is not yet a replacement for the parser's instruction stream or a complete
memory-SSA implementation. Local/global/closure locations remain mutable
memory, and arbitrary calls can observe/rebind them. No facts are inferred
from annotations, local loads, arbitrary calls, arithmetic or rich comparison
results. Exception-handler, suspension, context-manager and class-state bodies
are deliberately rejected by this optional SSA pass; they retain the existing
CFG and regional optimization path. Existing serialization, memoization,
RegVM and JIT ABI remain unchanged.

## Effects and facts

The conservative effect mask distinguishes raising, allocation, heap reads and
writes, frame reads and writes, arbitrary Python calls, control and suspension.
Unknown operations receive broad effects; allocating aggregate operations are
not generally pure. Masks describe semantic operation effects, not tracing,
watchdog, GC instrumentation, or an unrestricted license to move instructions.
Exact tag facts and finite unions of common runtime types are propagated along
normal CFG edges. Scalar truth facts are separate: `int | bool` may have known
truth even without an exact tag. The solver starts unknown and refines for at
most 16 rounds; unresolved loop facts stay conservative. Only the exact scalar
truth paths implemented in `tinypy_ceval_bool` (None, bool, int and float) are used
for transformations. General truth conversion may invoke arbitrary Python;
mutable builtin magic methods, rich comparisons, subscripts and attributes
must not be treated as pure based on a type tag alone.

The first SSA consumers are constant `NOT`, constant `POP_JUMP_IF_TRUE/FALSE`,
normal-flow dead-block removal, and deletion of the adjacent scalar literal
when it is immediately consumed by a folded instruction on the same source
line and block. The lowerer still uses the established canonical register
copies, source IP mapping and register optimizations. A folded conditional is
emitted as an unconditional jump, including when its target is the next
instruction, to preserve a source-line anchor. No speculative guards or deopt
are needed for these transformations. General SCCP, full DCE/DSE, local SSA,
exceptional SSA edges, global SROA and direct HIR emission are not implemented.

## Compilation overhead and switches

The lowerer constructs SSA only if it finds a reachable potential truth-fold
candidate, skipping ordinary local/call/comparison producers that have no
truth facts. It uses a separate transient arena, released before register
emission; only the byte-sized truth plan and optional block reachability array
survive until lowering ends. Existing per-thread arena caching still applies.
Optimization limits are 8,192 source operations, 32,768 SSA values, 65,536
operand/edge arguments and 256 operand slots. Unsupported or oversized bodies
fall back. No graph survives in a `CodeObject` or `RegCode`.

`TINYPY_HIR_GLOBAL_SSA=0` disables the new SSA passes without disabling the earlier
regional SROA or frame compaction. `TINYPY_ENABLE_HIR=0` still disables both stages.
For A/B tests, save the enabled executable before rebuilding:

```sh
TINYPY_LIB_CFLAGS='-DTINYPY_HIR_GLOBAL_SSA=0' \
  bun run build/tinypy.build.ts --release --compiler clang --jit off --allocator system
python3 tools/hir_ssa_verify.py /absolute/path/to/disabled/tinypy --disabled
```

## Validation and measurements

Linux x86-64: GCC release/system/JIT-off and GCC release/mimalloc/JIT-on
both passed all 186 Python test scripts and all 40 original benchmarks.
Clang release/system/JIT-off passed all 186 scripts. The real RegVM-to-MIR
suite passed; standalone regional HIR, CFG and SSA tests passed with GCC,
Clang and GCC ASan/UBSan. `tools/hir_ssa_verify.py` passed in enabled and
disabled builds. The new semantic script also passes CPython (the test that
patches builtin magic methods is TinyPy-specific and conditional).

Actual register dumps, comparing otherwise identical GCC release/system/JIT-off
builds with the new passes disabled/enabled:

| Probe | Before | After |
| --- | ---: | ---: |
| `hir_not_literal` | 3 instructions | 2 instructions |
| `hir_not_merge` | 8 | 8 (NOT becomes LOAD_BOOL) |
| `hir_dead_branch` | 6 | 3 |
| `hir_dead_else` | 6 | 3 |
| `hir_loop` | 17 | 14 |
| `hir_dynamic_truth` | 7 | 7 (NOT retained) |

`tools/hir_truth_bench.py` executes 1,000,001 loop iterations with constant
branches and verifies the result. Three warmups per binary and 21 alternating
measurements gave internal wall-time medians of 23.096 ms disabled and
17.129 ms enabled (25.8% less time, 1.35x). This is a focused microbenchmark,
not a whole-suite timing comparison. The executable sizes in these builds
were 1,194,624 and 1,211,416 bytes, respectively; this is file size, not RSS.
No claim is made about whole-suite speedup, RSS improvement, PGO/LTO or runtime
validation on Windows/macOS. The previously documented debug/stub issues were
not addressed by this phase.

# Phase 4: SCCP, global dead definitions and bounded dead stores

This section supersedes the phase-3 limitations concerning SCCP and global
operand liveness. The legacy source instruction stream and frame-local storage
model are still present; local variables are not yet promoted to SSA.

## Sparse conditional propagation

`hir_sccp.inc` replaces the normal-flow, all-edges truth solver with a bounded
block worklist. Each value starts at lattice bottom; dynamic definitions
produce TOP. Executable predecessor edges contribute facts to block arguments.
A loop that widens a fact can activate previously untaken edges. The analysis
publishes rewrites only after convergence; budget exhaustion or allocation
failure falls back to the conservative phase-3 analysis. The old limits on
source operations, operands and values are retained. The worklist is charged
for operations and outgoing arguments, with a bounded total visit budget.

`PyHirFact` additionally carries a known signed 64-bit integer and a bottom
flag (16 bytes on the tested x86-64 ABI, versus 6 bytes before). Facts are
transient. Exact-int invert is folded because `RBC_INVERT` has an unconditional
integer fast path. Wide results stay in the original opcode unless the new
value fits `RBC_LOAD_I16`. Identity folding follows TinyPy's `py_isidentical`:
exact disjoint tags, None/ellipsis, known booleans and known integer values.
It does not assume equality for pointers, strings or floating-point NaNs.
The solver also handles constant `and`/`or` edges, preserving the operand value
on the taken OR_POP edge rather than coercing it to a boolean. Unknown Python
operators, attribute access and arbitrary calls remain dynamic, including
builtin special methods which TinyPy permits users to replace.

## Global DCE and register lowering

`hir_opt.c` marks observable roots, traces def/use dependencies backward through
block arguments and sweeps unused pure definitions. Cyclic operand values with
no observing use can remain dead. Only executable predecessor edges contribute
liveness. Pure instructions are removed only if there is another guaranteed
executable source-line anchor on the same line and block; stack-only shuffles
have no independent observing use. Calls, allocations with observable effects,
possible exceptions, local bound checks and other dynamic operations are kept.
The lowering plan represents an eliminated SSA slot using an abstract sentinel
rather than assigning it a register. Parallel copies skip abstract dead slots;
normal emitted instructions reject dead operands. Regional scalarization is
bounded by the next planned rewrite so that the two optimizers cannot consume
each other's input or treat a dead slot as a register. The existing physical
canonical frame layout is otherwise preserved. This can eliminate temporaries
and moves, but does not yet compact all canonical slots or guarantee lower RSS.

Folded branches prune their unreachable CFG blocks. After a successful phase-4
rewrite, the register optimizer also removes forward jumps to the following
instruction when that instruction can preserve the same trace-line anchor.
Jumps across source boundaries and jumps to virtual returns remain intact.
No register-bytecode format, JIT ABI, serialization or parser change is needed.

## Conservative DSE

The first DSE implementation removes overwritten `STORE_FAST` operations in
`x = scalar; x = scalar` chains on one line and in one basic block. The two
right-hand sides must be scalar literals; there must be no intervening call,
read, control transfer, allocation, exception, or trace-line boundary. The last
store is kept, so definite-assignment facts remain valid. DSE is disabled when
`TINYPY_ENABLE_WATCHDOG=1` to avoid changing bindings visible at an intermediate
watchdog interruption. Stores to globals, closures, attributes, containers,
across source lines or across blocks are not removed. Local SSA and full memory
DSE require additional observability and materialization analysis.

## Cost and controls

`TINYPY_HIR_OPTIMIZE=0` disables phase 4 only, retaining the phase-3 truth solver,
regional SROA and frame compaction. The candidate scan avoids SSA construction
for common direct dynamic `x is None` and `not x` cases without a prospective
consumer. Graphs, facts and worklists are released before bytecode emission;
only the compact 4-byte-per-source-operation rewrite plan, block reachability
and parameter liveness are copied to the lowering arena when rewrites exist.
No new persistent runtime structure is introduced. Exceptional/suspendable
bodies continue to use the established fallback. There is no claim of global
DSE, general arithmetic folding, elimination of the legacy source stream, or
complete register liveness-based allocation.

## Validation (Linux x86-64)

- GCC Release, system allocator, JIT off: 187/187 Python scripts, 40/40 benchmarks.
- GCC Release, mimalloc, JIT on: 187/187 Python scripts, 40/40 benchmarks.
- Clang Release, system allocator, JIT off: 187/187 Python scripts.
- RegVM-to-MIR tests, C11 HIR smoke tests, Clang ASan/UBSan, and real C trace
  tests with/without JIT pass. The new semantic script also passes CPython.
- The phase-4 switch-off build passes the baseline bytecode verification.
- `tools/hir_opt_differential.py` generated 1,000 expressions and 4,000
  evaluations per comparison; both JIT and no-JIT candidates match phase 3.
- The phase-4 semantic script passed with GC stress, verification, evacuation
  and young copying enabled. Standalone HIR tests also pass with watchdog on.

Run the standalone and real-runtime probes (default watchdog configuration):

```sh
sh tests_c/run_hir_tests.sh /path/to/tinypy
python3 tools/hir_opt_differential.py /path/to/phase3/tinypy /path/to/phase4/tinypy
```

A/B build on macOS, with Homebrew LLVM, using your usual allocator and flags:

```sh
TINYPY_LIB_CFLAGS='-DTINYPY_HIR_OPTIMIZE=0' \
  bun run build/tinypy.build.ts --release --compiler clang \
    --toolchain-dir "$(brew --prefix llvm)/bin" --jit off
sh tests_c/run_hir_tests.sh /path/to/disabled/tinypy --phase4-disabled
```

Save the enabled executable before rebuilding in the same build directory.
The real C trace probe can also be linked to the built TinyPy static library;
for Linux/system/no-JIT release:

```sh
cc -std=c11 -O2 -D_GNU_SOURCE -Iinclude tests_c/hir_trace_smoke.c \
  build-system/release-gcc-x64/lib/libtinypy.a \
  build-system/release-gcc-x64/lib/libxxhash.a -ldl -lm -pthread -o /tmp/hir-trace
/tmp/hir-trace
```

`tools/hir_opt_bench.py` runs 1,000,001 loop iterations with overwritten scalar
assignments and a constant conditional expression. Three warmups and 21
alternating internal wall-time measurements on the final GCC release/system/
JIT-off builds gave medians of **36.850 ms disabled, 20.384 ms enabled**
(44.7% less time, 1.81x). An earlier run before the profitability filter gave
37.921 and 21.314 ms. This is a focused microbenchmark, not a suite speedup.
The final file sizes were 1,211,432 and 1,228,112 bytes (16,680 bytes extra,
1.38%); RSS was not measured. An exploratory suite timing run before the final
profitability changes timed out during its fifth round. The four complete
paired rounds yielded a geometric mean of 0.988x with substantial dispersion;
no reliable whole-suite speedup or absence of performance regressions has
been established. No macOS/Windows/PGO+LTO runtime validation was performed.
The previously documented debug and legacy-stub issues were not addressed.

# Phase 5 — cross-block EA/SROA and frame-version SSA

The phase-2 structural work now includes `hir_locals.c` (versioned frame
locations) and `hir_control.c` (persistent handler stacks, exceptional target
and canonical operand depth, and suspension/resumption metadata). Block
parameters and edge arguments describe local versions. A store links its new
version to an explicit operand SSA value; a delete produces an unbound
version. Calls, allocations, frame effects, suspension, new source locations
and backedges conservatively invalidate frame facts. A whole-frame clobber
shares a single descriptor; each version ID encodes its slot in six bits.
The local graph is optional and budgeted to 64 locals, 65,536 definitions and
65,536 edge arguments. Observable writes are still emitted.

The first consumer specializes a NOT immediately consuming a local whose
literal store can be proved in the same source line and block. The C byte of
LOAD_BOOL carries the source local + 1 (zero for ordinary constants). The
existing sticky trace/watchdog slow dispatch re-evaluates the actual local;
fast dispatch is unchanged. No speculative frame fact is used to delete
branches or other definitions in SCCP. General local promotion, cross-line
DSE and full exceptional value-state SSA remain future work.

For special control, structural SSA models handler-entry arguments as fresh
opaque canonical snapshot values, and a per-operation control descriptor
records the nearest active catching handler and resume site. Exception stack
transitions are independently replayed and verified. Such bodies are still
lowered by the existing emitter; they are not eligible for global SCCP/EA.
This is not yet a full optimizing exceptional CFG with per-edge SSA snapshots
of all locals and operands. Direct parser emission and full HIR lowering are
also still pending. No new persistent HIR data is kept by CodeObject or RegCode.

`hir_ea.c` walks incoming operand SSA arguments backwards from an unpack at a
block entry. It requires fresh exact tuple/list allocations of equal arity
(2–8) on all incoming paths and a unique non-escaping virtual aggregate. The
forward verifier disallows observing uses, overlapping live families and a
virtual object live on a backedge. It accepts a following same-line store as
an anchor for the removed unpack. Every allocation in an accepted family
becomes a parallel copy into a common scalar bank; the unpack projects those
slots in the original order. Disjoint families reuse the bank, and slots may
serve as normal emitter temporaries outside virtual lifetimes. On failure to
emit or verify, the lowerer retries with global EA disabled. The analysis is
bounded to eight candidate searches per body. Objects stored in observable
locals, mixed-width aggregates, unknown incoming objects, escaping returns,
partial escape/materialization, arbitrary classes and live-across-backedge
virtuals are deliberately not optimized. The existing regional and JIT EA
remain in place.

Both `TINYPY_HIR_LOCAL_SSA` and `TINYPY_HIR_GLOBAL_EA` default to 1. Set either to 0
via `TINYPY_LIB_CFLAGS` to disable it; both are subordinate to the existing
HIR/SSA optimizer switches. Structural SSA for special control is currently
used by the verifier/tests, not by normal runtime lowering. The optimized
bytecode dump can be verified with:

```sh
sh tests_c/run_hir_tests.sh /path/to/tinypy
python3 tools/hir_ea_verify.py /path/to/baseline --disabled
```

The real frontend/control and tracing tests can be linked against the Linux
GCC release system-allocator/no-JIT libraries, for example:

```sh
for test in hir_control_smoke hir_local_trace_smoke; do
  cc -std=c11 -O2 -D_GNU_SOURCE -Iinclude tests_c/$test.c \
    build-system/release-gcc-x64/lib/libtinypy.a \
    build-system/release-gcc-x64/lib/libxxhash.a -ldl -lm -pthread -o /tmp/$test
  /tmp/$test
done
/tmp/hir_control_smoke tests/*.py tests/jit/*.py
```

Validation: GCC release (system allocator, JIT off; mimalloc, JIT on) and
Clang release (system allocator, JIT off) each passed 188 scripts. The 40
benchmarks passed with both GCC builds. RegVM-to-MIR, standalone HIR tests,
ASan/UBSan, GC stress/verification/forced evacuation, CPython semantic probe,
and reentrant local tracing tests linked to both libraries passed. The
frontend structural probe visited 2,523 bodies including its own examples;
319 recognized special-control bodies were verified without rejection, with
5,554 protected operation sites and 187 resume sites. It only counts bodies
whose CFG can be constructed; this is not a proof of arbitrary bytecode.
The legacy stub-based RegVM runner remains pre-existing broken. Linux needs
`-D_GNU_SOURCE` as in previous phases; Windows/macOS and LTO/PGO have not
been tested.

The focused `tools/hir_ea_bench.py` executes 1,000,001 alternating swaps and
asserts its result. On Linux GCC release/system/no-JIT, 21 alternating
measurements after two warmups per binary gave medians of 65.296 ms (phase 4)
and 24.311 ms (phase 5). This is a targeted microbenchmark, not a suite-wide
speedup. The diamond, nested, repeated, two-family and alias probes retain
11, 11, 10, 14 and 7 registers respectively, with instruction counts falling
from 17, 23, 31, 34, 17 to 12, 16, 26, 24, 12. Peak RSS was not measured.

# Phase 6 — bounded GVN/CSE, scalar LICM and explicit control-edge state

`hir_gvn.c` adds a transient hash-consed value numbering pass over ordinary
SSA blocks. Forward joins inherit a number only if every considered incoming
edge agrees. Backedge headers receive fresh numbers. The keys are immutable
literal values (exact inline integer or binary64 payload, otherwise the same
constant-pool entry) and effect-free identity, truth negation and inversion
with known operand numbers. Floating-point keys preserve their exact bits.
Frame/global reads, arbitrary arithmetic, dynamic truth, calls and mutable
heap reads are not equated. The pass reuses an equivalent live operand in the
incoming stack prefix, without allocating a permanent common-expression
register. It requires a following guaranteed same-line dispatch to preserve
source events. Input producers made redundant by CSE are not removed by a
second DCE pass yet. The recent-key candidate filter, bounded SSA and open
addressed key table keep startup work bounded; this is not full dominator-tree
GVN or PRE.

LICM uses a bounded search of contiguous single-entry loop intervals. A
candidate must be a repeated, exact inline numeric literal immediately
consumed by a binary operation. At most one distinct literal per body is
hoisted into a stable register, initialized once at the preheader; dynamic
operators themselves remain in their original positions. Small signed
8-bit immediates are excluded to preserve existing bytecode fusion. The
emitter reuses the register bank outside the loop, snapshots any aliased
preheader operand before overwriting the pin, and excludes the pin from
allocation throughout the loop. Synthetic non-throwing preheader moves and
loads have source IP -1 and do not generate additional tracing events.
A call-heavy probe needs one additional register; other measured loop probes
retain their original frame sizes. The pass does not combine hoisting with
cross-block EA in the same body. Optional EA/GVN/LICM rewrites are discarded
and lowering retried if the first emission fails.

`TINYPY_HIR_GVN` defaults to 1; `TINYPY_HIR_LICM` defaults to `!TINYPY_ENABLE_JIT` to
preserve native immediate specialization. Both require the ordinary HIR/SSA
optimizer and are disabled with watchdog support. Explicit LICM in JIT
builds is experimental and has not been validated. GVN is enabled in the
tested JIT build. Use `TINYPY_LIB_CFLAGS` to change the switches.

The global EA pass now handles one-component tuple/list families as well as
larger equal-width families, and tolerates unrelated pure operations while
the family is virtual. It still rejects observable local stores, escaping
values and virtual objects live across backedges. General local promotion,
partial escape/materialization, arbitrary classes and broader DSE are not
implemented here.

Phase 2 now has explicit fresh state-value IDs for exceptional transfers and
resumption, with a compact implicit parameter vector: local slot reads,
canonical handler operand prefix or saved normal-SSA operand IDs, then
pending exception or sent/throwing values. `PyHirControl__edge_value` exposes
these values and their target bindings without allocating a record per slot.
The verifier independently replays the saved operand stack and ID ranges.
Handlers and suspension still use the legacy lowering; the state IDs are not
propagated through SCCP or EA, and are not a fully optimizing exceptional SSA
CFG. They are transient and no persistent runtime HIR metadata is added.

Validation on Linux x86-64: GCC release system/no-JIT, GCC release
mimalloc/JIT and Clang release system/no-JIT each passed 189 Python test
scripts; all 40 benchmarks executed successfully in both GCC builds. The
RegVM-to-MIR test, standalone GCC/Clang HIR tests, ASan/UBSan, independent
switch-off HIR tests, CPython semantic probe, real bytecode probes, local
mutation under tracing and GC stress/verification/evacuation probes passed.
The real structural frontend walk visited 2,544 bodies including its own
examples, of which 320 recognized special-control bodies passed verification
without rejection. It inspected 5,554 protected sites, 187 resume sites and
9,613 implicit edge-state values. As before, only successfully constructed
CFGs participate in this structural check.

```sh
sh tests_c/run_hir_tests.sh /path/to/tinypy
python3 tools/hir_gvn_verify.py /path/to/tinypy-no-jit
python3 tools/hir_gvn_verify.py /path/to/tinypy-jit --no-licm
```

The additional tracing test links to the real runtime using the same library
arguments as the preceding phase's tracing test. No full-suite timing, peak
RSS measurements, Windows/macOS, or PGO/LTO validation were performed.
The older stub runner's pre-existing issues remain. No remote commits made.

`tools/hir_gvn_bench.py` executes 1,000,001 iterations with a correctness
assertion. Two warmups and 21 alternating internal timings per binary gave
medians of 21.092 ms (phase 5) and 17.140 ms (phase 6), a 1.23x speedup on
this focused interpreter workload only. GCC release system/no-JIT file size
increased from 1,249,240 to 1,257,912 bytes; GCC release mimalloc/JIT increased
from 2,173,352 to 2,182,024 bytes. These are file sizes, not RSS. The same-line
literal and forward-join probes remove one load each without increasing
register counts. Single-component scalarization reduces 11 instructions to
6 and 7 registers to 6. The loop probe retains 21 static instructions and 9
registers, replacing two loads per iteration with a preheader load and copy.

# Phase 7 — late liveness and constrained register allocation

`hir_regalloc.c` runs after the original register peepholes/NOP compaction
and before static fusion hints, runtime sites, inline caches or JIT profiling
are initialized. It works on freshly emitted, unquickened register bytecode,
not on a running or cached RegCode. This is a transitional late allocator;
full direct SSA-to-register lowering remains phase 8.

The pass decodes actual register operands separately from immediate bytes
and implicit consecutive windows. Its ordinary-flow CFG includes fused
compare branches and their payload/fallthrough edges. Backward may-liveness
uses 256-bit sets and a bounded fixed point. Local slots are not renamed.
Values live across basic-block boundaries keep their original register, so
no new edge copies or changes to the interpreter/JIT entry ABI are needed.
Within each block, unconditional definitions split live intervals. In-place
operations preserve their tied source/destination; a dying MOVE input can
share its destination's color. The MOVE itself is retained to preserve source
anchors and instruction numbering. All other simultaneously touched or live
intervals interfere, including those across calls and safepoints.

A union-find groups the intervals participating in contiguous operand
windows (calls, builds, method/attribute operations, unpacking, iteration).
The original layout determines each member's relative displacement. The
group allocator finds a legal common shift, considering overlapping intervals
and fixed groups; individual unconstrained intervals are singleton groups.
An in-place call may lend the caller's dead register suffix to its callee.
For such calls live-through intervals are pinned, the window is constrained
to remain above them and `temp_base`, and the invariant is checked again
against the chosen colors. Non-lending calls do not need that constraint.
The original `inplace_calls` flags are unchanged. Zero-width windows are
normalized to an in-bank base when a smaller bank is published.

Only a strictly smaller bank is published; original code remains intact on
unknown opcodes, unsupported control, failed block constraints or exhausted
budgets. A failed block keeps its original operands; boundary values are
pinned, so independent successful blocks can still be used. Unused high slots
left by earlier peepholes can be trimmed without allocating liveness scratch.
The pairwise interference verifier and lending verifier run before rewriting
a block. The ordinary RegCode verifier still runs after the pass. Limits are
4096 words, 512 blocks, 4096 intervals per block and a bounded coloring work
budget; they are profitability limits, not new language limits. The scratch
arena is released before runtime metadata is initialized. No persistent HIR
metadata or extra instructions are added to the running VM.

`TINYPY_HIR_REGALLOC` defaults to 1 (requires `TINYPY_ENABLE_HIR` and no watchdog).
`TINYPY_HIR_REUSE_CANONICAL` defaults to `!TINYPY_ENABLE_JIT`: in interpreter-only
builds, nonlocal canonical slots can also be reused when liveness permits;
JIT builds retain their existing canonical/temporary distinction because the
native optimizer uses it to decide which values survive exits. Explicit
canonical reuse with JIT has not been validated. Exception handlers and
suspendable functions do not participate. This pass cannot rescue a body
that already exceeds the old emitter's 256-register limit. Full global
recoloring of cross-block SSA values, edge moves, spilling and eliminating
redundant coalesced MOVE dispatches remain future work.

Validation on Linux x86-64: GCC release system/no-JIT, GCC release
mimalloc/JIT and Clang release system/no-JIT each passed 190 Python scripts.
All 40 benchmarks ran successfully in both GCC builds. RegVM-to-MIR,
standalone HIR tests with GCC/Clang, 1,000 deterministic differential C
programs (984 smaller banks), explicit JIT-mode allocator tests, ASan/UBSan,
GC stress/verification/forced evacuation of the new Python test, the three
existing HIR tracing C probes, and the CPython semantic probe passed. The
first parallel run of two suites shared temporary GC-test files and caused
missing-file errors; sequential configuration runs passed all scripts.

```sh
sh tests_c/run_hir_tests.sh /path/to/tinypy
python3 tools/hir_regalloc_verify.py /path/to/phase6 /path/to/phase7
python3 tools/hir_regalloc_verify.py /path/to/phase6-jit /path/to/phase7-jit --no-canonical-reuse
```

Real no-JIT bytecode probes reduce the merge from 7 to 5 registers, the
cross-block scalar-replacement probe from 11 to 10, and closure creation
from 4 to 3, with unchanged instruction counts. On the 40 existing
benchmarks, comparing matching register dumps gives 84 lowered function
bodies, 607 -> 589 registers in the sum of their frame widths (17 smaller,
none larger; 2.97% less in this unweighted sum). These are counts of slots in
individual function layouts, not simultaneously resident frame sizes or
measurements of peak RSS. No full-suite timing, RSS, macOS, Windows or
PGO/LTO validation was performed. Phase 2's special-control optimizing SSA
and the advanced EA/DSE/GVN features from earlier phases remain unchanged.

With JIT enabled (canonical reuse off), the corresponding 84 matching
bodies total 605 -> 600 slots (5 smaller, none larger; 0.83% less), with
unchanged total instruction count within each configuration. The existing
Python differential generator also passed 4,000 evaluations per configuration
(8,000 total) against the phase 6 binaries. GCC release file sizes changed
from 1,257,912 to 1,270,408 bytes (system/no-JIT) and from 2,182,024 to
2,190,408 bytes (mimalloc/JIT).

## Phase 8: direct ordinary-flow SSA emission

The optional direct emitter (`src/interpreter/hir_direct.inc`) consumes HIR
operation operands, results and block-edge arguments by value ID. It does
not construct the compatibility emitter's virtual operand stack. Within a
block, use counts and per-register references allow last-use temporaries to
be reused, while snapshots preserve live aliases when an observable local
slot changes. Edge copies preserve the canonical entry layout, including
cyclic parallel assignments. Call argument and aggregate windows remain
contiguous; lending calls still require a dead suffix. Source IPs, the
32-bit RegVM encoding, existing peepholes, the late register allocator and
the JIT interface are unchanged.

Scalar SCCP, DCE, DSE and supported GVN rewrites are consumed by the direct
path. GVN's old stack-index rewrite is translated into a value ID before
emission. The full graph is reused if the optimization planner already built
one; otherwise `PyHirSsa__build_structural` constructs and checks the operand
graph without allocating type facts or frame SSA. The graph arena is released
before finishing register-bytecode lowering; the old virtual stack is only
allocated if compatibility lowering is required. No HIR metadata is retained
in the running VM.

`TINYPY_HIR_DIRECT_LOWER` defaults to 1 and requires `TINYPY_ENABLE_HIR`,
`TINYPY_HIR_GLOBAL_SSA` and `TINYPY_HIR_OPTIMIZE`. The attempt is bounded to 512 source
operations. Supported ordinary-flow functions include scalar operations,
local accesses, branches, short circuiting, iteration, calls and ordinary
aggregate operations. Bodies with exceptional/suspendable control,
unsupported operations (including chained comparisons and global stores),
EA/LICM plans, or potential regional aggregate scalar replacement retain the
compatibility emitter. Rejected direct attempts reset emission state before
falling back; the existing verifier and retry mechanism remain in place.
The parser still produces stack bytecode, and the serializer and CodeObject
still retain that format. This is the first direct path, not its complete
replacement. Cross-block values still use canonical locations; fully global
SSA coloring and spilling are not implemented.

With compact frames enabled, the old locals-plus-stack-depth bound is no
longer an unconditional rejection. A direct attempt can succeed if the
canonical layout fits and the actual live values fit the physical encoding.
A generated four-argument function with 505 source operations and depth 252
now lowers to 252 register instructions and five registers. Phase 7 rejects
the same source. The 256-register physical limit is unchanged.

Validation on Linux x86-64: GCC release system/no-JIT, GCC release
mimalloc/JIT and Clang release system/no-JIT passed all 191 Python scripts
in diagnostic builds. All 40 benchmarks executed successfully in both GCC
configurations. Production GCC builds passed 4,000 deterministic differential
evaluations per configuration against phase 7, and the JIT build passed the
RegVM-to-MIR test. The direct-emission verifier passed in all three diagnostic
builds, including its 14 function markers and deep-expression regression.
Standalone HIR GCC/Clang and sanitizer checks, the existing trace probes,
and the new Python test under GC stress/verification/evacuation also passed.
Sanitizers here cover the standalone HIR suite, not a fully sanitized VM.
An earlier concurrent suite run shared temporary GC-test files; sequential
runs passed. No full-suite timing, peak RSS, Windows, macOS or PGO/LTO
validation was performed. GCC release file sizes were 1,270,408 -> 1,287,160
bytes (system/no-JIT) and 2,190,408 -> 2,207,160 bytes (mimalloc/JIT).

```sh
python3 tools/hir_direct_verify.py /path/to/tinypy
# For a build compiled with -DTINYPY_HIR_DIRECT_DIAGNOSTICS=1:
python3 tools/hir_direct_verify.py /path/to/tinypy --diagnostics
# For a phase 7 build or one compiled with -DTINYPY_HIR_DIRECT_LOWER=0:
python3 tools/hir_direct_verify.py /path/to/tinypy --disabled
```

## Phase 8 extension: direct EA, LICM and special control

The direct emitter now consumes regional scalar-replacement projections,
virtual aggregate build/unpack plans, and the scalar LICM hoist plan. A
bounded regional adapter translates the existing stack-oriented analysis
plan to explicit SSA IDs before emission. This is not a replacement of the
regional optimizer itself. Global virtual aggregates keep their components
in the existing temporary scalar bank; parallel copies preserve aliases and
slots are reserved only while the virtual value is live. LICM preserves its
existing policy (disabled by default in JIT builds).

Direct emission also covers global/name stores and deletes, chained
comparisons, starred unpacking, class bodies, imports, pattern matching,
context managers, exception handlers, generators and asynchronous control.
Structural SSA construction now builds the verified control map for special
bodies. Handler entry uses the preserved canonical prefix, and suspension
uses the recorded resume operands to preserve values across the suspension.
Special-control bodies still do not participate in global speculative or
scalar optimization passes; existing no-JIT eligibility rules are unchanged.
The allocator pins class slots whose addresses are published to the VM.
The register-bytecode verifier now accepts DELETE_GLOBAL with zero value
registers, consistent with the instruction's name-only operand.

The direct attempt remains bounded by TINYPY_HIR_DIRECT_MAX_OPS (default 512)
and the structural SSA limits. Emission or verification failures preserve the
compatibility path. Diagnostic success is printed only after final bytecode
preparation succeeds. The parser and persistent CodeObject format remain
unchanged. This extension does not implement full exceptional value
optimization, global SSA coloring, spilling or removal of legacy lowering.

Validation (Linux x86-64, release, diagnostic builds): 192/192 Python scripts
with GCC system/no-JIT, GCC mimalloc/JIT and Clang system/no-JIT; 40/40 original
benchmarks with both GCC configurations; RegVM-to-MIR tests; standalone HIR
suite with GCC and Clang ASan/UBSan (including 1,000 register allocation
cases); all five previous bytecode verification tools with GCC/no-JIT and
EA/GVN checks with GCC/JIT; extended Python regression with CPython and with
GC stress, verification and evacuation in both GCC builds. The direct verifier
requires direct emission markers for 15 extended cases in addition to the
original tests and five-register deep expression. The extended regional and
global EA probes assert that no BUILD_LIST or UNPACK_SEQUENCE remains.

Across 40 benchmark processes the diagnostic baseline from phase 8 recorded
62 direct emissions (before the final-verification marker change); this
extension recorded 232 direct successes and 12 reported fallback attempts
without JIT, and 234 successes and 10 reported attempts with JIT. These count
lowering events, including module and library bodies, not unique functions;
they are not a complete census of every compatibility invocation. No timing,
RSS, fully sanitized VM, Windows, macOS or PGO/LTO results are claimed.

## Phase 9a: parser-owned source operations and memoization migration

The parser now owns a transient `PyHirParser` per compilation context. Its
16-byte `PyHirSourceOp` records carry an opcode, immediate, absolute target,
line and structured-control region. Source IDs remain stable. Branches are
patched as absolute IDs, structured loop edges are resolved on finalization,
and relative int16 offsets are checked before the compatibility projection is
published. Invalid or unrepresentable offsets produce a syntax error instead
of aborting. Function classification (including async generators) and docstring
extraction inspect source operations. Failed parser contexts release their
arenas. The default parser still emits stack-shaped operations; the legacy
projection is retained for lazy CFG/SSA construction, source IP mapping,
serialization and disassembly. This is not yet a full stack-free frontend.

`TINYPY_HIR_PARSER=0` selects the original emitter. With the opt-in
`TINYPY_HIR_PARSER_EAGER=1`, eligible straight-line function bodies incrementally
create explicit SSA operand/result IDs as the parser emits source operations.
The independently verified graph is passed into register lowering, reusing
analysis and optimization passes. Branching bodies, special control, docstring
rewrites and unsupported/budget-exceeding seeds retain lazy lowering. No
partial seed survives compilation. Eager mode is not the default: retaining
RegCode for never-executed functions could increase memory and startup cost.
`TINYPY_HIR_PARSER_DIAGNOSTICS=1` reports successfully consumed parser seeds.

### Auto-memoization

Source functions are classified in `pop_context()` before the parser HIR is
destroyed. The old recursive bytecode pass is bypassed for the new source
parser. The legacy loader/emitter reconstructs the same summary for existing
.pyc files. Eligibility, immutable constants/defaults, recursion, key and
result restrictions, JIT coordination, namespace/type version guards and
runtime validation of transitive dependencies retain their previous policy.
The summary intentionally inspects unoptimized source operations rather than
assuming a dynamic operation is pure because an optimization removed it.

`FuncDecl` stores a unique list of 16-bit indices into `code.names`; up to four
indices are inline, larger lists use one compact allocation. The runtime
resolver no longer scans bytecode. The 32-name maximum is conservative because
every unique name requires at least one entry in the existing 32-dependency
resolver. Summary allocations are released with their declaration and contain
no GC references. Nothing is serialized, so old .pyc versions remain compatible.
The measured Linux x86-64 layout is 408 -> 416 bytes for FuncDecl; there is no
additional allocation for summaries with 0--4 names.

### Verification

`tests_c/run_hir_tests.sh` checks projection, absolute forward/backward jumps,
transactional rejection of out-of-range offsets, parser-origin SSA replay and
analysis. It passes GCC, Clang and Clang ASan/UBSan. The real interpreter probe
`python3 tools/hir_parser_verify.py EXE --baseline PREVIOUS_EXE` checks actual
memo hits, transitive invalidation, inline and out-of-line dependencies, disabled
memoization and bidirectional .pyc compatibility; `--eager` additionally
requires parser-origin SSA diagnostics. The 233 test/benchmark source files
produce byte-identical .pyc output versus the saved phase-8b baseline. The
original auto_memo test records 20,098 hits from 20,189 probes for fib with
JIT enabled. The 193 tests and 40 benchmarks pass in GCC release with default
lazy lowering and with experimental eager lowering (JIT off); GCC release
with JIT also passes both suites. RegVM-to-MIR and direct-emitter regression
probes pass. These are Linux results. No general timing or RSS gain is claimed.

## Phase 9b / 10a: whole-body parser source CFG and source consumers

`hir_source.h` / `hir_source.c` now define the common source-operation view,
independent of parser ownership and SSA analysis. A compatibility adapter
exposes stable operation IDs, absolute branch targets and source locations.
The parser still publishes the legacy projection before eager lowering;
there are no additional persistent fields in CodeObject or FuncDecl.

With `TINYPY_HIR_PARSER_EAGER=1`, the CFG builder consumes resolved parser source
operations and their absolute targets and exception regions. Its verifier
checks the compatibility projection. The linear builder is still incremental;
for multi-block bodies the SSA graph is finalized once all source edges are
resolved. The source/projection equivalence check also covers unreachable
operations. The ordinary SSA verifier and direct register emitter then consume
the graph. Unsupported bodies or failed budgets retain the normal lazy path.
This is not yet a completely stack-free parser: multi-block SSA finalization
still uses a temporary operand-ID cursor, and the SSA immediate encoding and
several optimization passes still depend on the compatibility projection.
Eager mode remains opt-in because it retains RegCode for eligible functions
that might never execute. No new optimization or runtime profile assumptions
are introduced.

### Serialization and inspection

`hir_serialization.c` owns the source instruction and location sections of the
existing native-endian CodeObject 1.1 wire format. The writer emits the same
bytes from the common source-operation view in bounded batches. The reader
checks both section lengths and delimiters against the payload bounds, matches
location counts, validates opcode IDs and absolute branch targets, and only
then publishes the compatibility vectors. Errors in nested source sections
propagate to the public loader and release partially constructed declarations.
Other serialized fields still use the existing deserializer; this is not a
complete hardened loader for arbitrary untrusted .pyc files. No on-disk version
change, persistent SSA, cached RegCode, runtime cache or memo summary is added.
The memo analyzer reconstructs dependencies on load using the same source view
as the other consumers; runtime dependency validation is unchanged. The
tracing synthetic-return check and smart-exec placeholder scanner also use
that view instead of directly reading stack instructions.

`dis.dis(fn)` retains its previous display and now scans source operations
through the adapter (jump-target marking is linear). `dis.hir(fn)` displays
structural SSA, before optimization, including block parameters, operands,
result IDs, effect masks and normal/handler edges. `dis.reg(fn)` performs a
fresh lowering into temporary RegCode and displays physical registers and
source IPs; it does not display adaptive runtime specialization or replace a
function's live cached code. Both accept function or code objects, return None,
and report unavailable graphs as RuntimeError. The raw A/B/C/sBx fields in
register dumps are alternative interpretations of the same encoded word, not
all meaningful operands of every instruction.

### Validation

On Linux x86-64, GCC release (system allocator, JIT off), GCC release
(mimalloc, JIT on), Clang release (system, JIT off), and GCC release (system,
JIT off, eager parser diagnostics enabled) each pass 194/194 Python scripts.
All 40 original benchmarks pass in both GCC default configurations and in
the eager configuration. GCC and Clang standalone HIR tests, Clang ASan/UBSan
standalone tests, and RegVM-to-MIR tests pass. The inspection regression also
passes with GC stress, verification and forced evacuation. Across all 234
source test/benchmark files, the new writer produces byte-identical .pyc files
versus the saved phase-9 baseline. The new probe checks old/new source and
loaded disassembly, parser-origin diagnostics for branches, loops, handlers
and generators, and five checksum-correct malformed source sections (root
and nested). The memo probe still checks hits, transitive invalidation and
bidirectional serialization compatibility, now also requiring parser-origin
emission for recursive/loop functions when eager diagnostics are enabled.

```sh
python3 tools/hir_inspect_verify.py EXE --baseline PHASE9_EXE
python3 tools/hir_parser_verify.py EXE --baseline PHASE9_EXE
# Add --eager to both probes for an EAGER=1, DIAGNOSTICS=1 build.
```

No timing or RSS gains are claimed. Windows, macOS, PGO/LTO, eager plus JIT
and full-VM sanitizers were not validated. Source storage, source metadata,
legacy JIT frontend and fallback lowering still require migration before
removing the persistent stack projection. The old stub-based RegVM runner
remains stale; its source list has been updated, but it is not a validation
result for this release.


## Phase 11a: compact persistent source HIR

This phase removes the original parser emitter and the `CodeObject.codes` /
`CodeObject.codes_ex` fields. `TINYPY_HIR_PARSER=0` is no longer a supported switch;
`TINYPY_ENABLE_HIR=0` disables optional HIR optimizations, not source HIR emission.
The parser and the legacy 1.1 wire decoder publish the same immutable packed
source storage. Every source word is 32 bits: an 8-bit opcode and a 24-bit
payload. Branch payloads contain absolute source IDs; other instructions retain
their 16-bit immediates. The existing relative int16 jump range is still checked
for compatibility with the wire format and transitional lowerers. A body can
contain at most 2^24 source operations in this encoding. This is separate from
the limits of the executable register bytecode.

The location map stores either exact dense `(line, region)` pairs (8 bytes) or
sorted `(start, line, region)` runs (12 bytes per run), whichever requires fewer
bytes. Both arrays are allocated at their exact logical size. GC external-growth
accounting is maintained. Source IDs remain stable across lowering and loading;
traceback, exception regions, tracing, JIT source mappings and inspection read
locations through the common accessor. The CFG can consume absolute branch
targets directly. The old 4-byte `Bytecode` pair is reconstructed by value for
transitional lowering and legacy wire serialization, not stored as a persistent
second array. Synthetic C fixtures can still supply old words for testing.

**Scope:** this is a storage migration, not the complete elimination of implicit
stack semantics. Some source opcodes remain stack-shaped and the fallback
lowerer can still use a virtual operand stack. Full SSA is transient; storing it
persistently would increase the footprint of never-executed functions. Lazy
lowering is still the default. The 1.1 .pyc format, memoization policy and RegVM
encoding remain unchanged. The next step is to remove stack-shaped source
operations and their compatibility consumers, not merely rename them.

### Storage verification

`tests_c/run_hir_tests.sh` includes packed storage regressions for absolute IDs
above 65535, dense/run choice, exact signed immediates, full-width line and region
values, backwards jumps, invalid targets and transactional rejection.
`tests_c/hir_storage_smoke.c` is a real-frontend executable linked against the
TinyPy library. It checks every source word and location, including a binary
serialization round trip, and reports summed requested buffer sizes. On Linux
x86-64, across 194 test scripts and 40 benchmark scripts, 2,742 bodies contained
145,118 operations. 2,714 bodies selected run compression; 28 selected dense
locations. Source words occupied 580,472 bytes; location buffers fell from the
old logical 1,160,944 bytes to 291,440 bytes. Combined requested storage fell
from 1,741,416 to 871,912 bytes (-49.9%). The old calculation excludes vector
capacity slack. These numbers do not measure RSS or the whole CodeObject size.

Example with a GCC release system-allocator build on Linux:

```sh
cc -std=c11 -O2 -D_GNU_SOURCE -Iinclude tests_c/hir_storage_smoke.c \
    build-system/release-gcc-x64/lib/libtinypy.a \
    build-system/release-gcc-x64/lib/libxxhash.a -lm -ldl -pthread \
    -o /tmp/tinypy-hir-storage
/tmp/tinypy-hir-storage tests/*.py tests/jit/*.py benchmarks/*.py
```

## Phase 11b: strict direct SSA lowering

`TINYPY_HIR_REQUIRE_DIRECT=1` excludes the historical virtual-stack register
lowerer from the build. It requires `TINYPY_ENABLE_HIR`, `TINYPY_HIR_DIRECT_LOWER`,
`TINYPY_HIR_GLOBAL_SSA` and `TINYPY_HIR_OPTIMIZE`. If direct emission cannot represent
an input, lowering returns an explicit error instead of falling back. The
normal build retains compatibility lowering (`TINYPY_HIR_REQUIRE_DIRECT=0`) for
inputs outside the currently verified domain. This is intentionally not an
unconditional removal of the compatibility path.

Structural SSA construction now accepts up to 32768 source operations,
131072 values and 524288 operand entries. Optional optimization retains its
smaller budgets (8192 operations, 32768 values and 65536 operand entries).
`TINYPY_HIR_DIRECT_MAX_OPS` can lower the emitter budget; it cannot extend the
structural limits. Large functions can use structural emission without paying
for optional fact analysis. The 8-bit register encoding is unchanged.

Stack cursor operations (drop, duplicate and rotate) are resolved into SSA
identity/operand mappings during graph construction. Their semantic operation
slots become operand-free NO_OPs, preserving source IDs. CFG and SSA builders
read absolute branch destinations from the packed source header instead of
round-tripping through relative legacy words. GVN rewrites carry an explicit
SSA value ID; only the optional compatibility emitter uses the old cursor
index. Dynamic branch parameters are conservatively retained when required by
canonical edge transfers. Regional scalarization is retried without its
optional plan if it cannot preserve a source observation anchor.

For validation, build with `-DTINYPY_HIR_REQUIRE_DIRECT=1` and
`-DTINYPY_HIR_DIRECT_DIAGNOSTICS=1`, then run:

```sh
python3 tools/hir_direct_verify.py EXE --diagnostics
sh tests_c/run_hir_tests.sh
```

The direct probe includes a function with 3500 assignments, a module docstring,
handlers, suspension, scalarization and a deep expression. The packed source
format and legacy 1.1 wire encoding still carry stack-shaped source operations;
parser cursor resolution and the standalone legacy JIT frontend remain.
Consequently this phase removes the historical RegVM lowerer from strict
builds, but does not yet remove all implicit-stack semantics from source or
all compatibility APIs. No additional persistent HIR fields are introduced.

## Phase 11c: default direct lowering and larger structural SSA

The normal optimized build now defaults to `TINYPY_HIR_REQUIRE_DIRECT=1`.
The virtual-stack RegVM emitter is excluded from that build. For diagnostic
comparisons or inputs outside the verified structural domain, explicitly set
`TINYPY_HIR_REQUIRE_DIRECT=0`. Disabling the main HIR, direct emitter, global SSA
or HIR optimization also defaults to compatibility mode for existing A/B
configurations. Direct-only emission reports a controlled error when its
limits cannot be satisfied; this is a deliberate change in the default.

The structural operation budget defaults to 1048576 (configurable downward
with `TINYPY_HIR_DIRECT_MAX_OPS`), with at most four times as many SSA values and
sixteen times as many operand entries. Optional optimization keeps the
previous 8192-operation, 32768-value and 65536-operand budgets. Structural
ordinary-control construction supports a temporary operand cursor of up to
65535 entries, provided canonical edge transfers and individual operand
windows fit the existing register encoding. The incremental parser cursor,
optional analysis and opaque-control cursor retain their smaller bounds.
The physical register limit and signed 16-bit register-bytecode branch
encoding are unchanged. These limits are ceilings, not eager allocations.

The direct emitter tracks live aliases in per-register intrusive lists. A
local overwrite visits its live aliases rather than scanning the entire
SSA value table. Each transient value entry occupies eight bytes (a 32-bit
use count and a packed register/link word). The operand builder can grow
its arena allocation in place where possible. No persistent fields were
added to CodeObject, FuncDecl or RegCode. The optimization and direct
emission paths read semantic source headers rather than reconstructing
legacy relative instruction words.

With diagnostics enabled, run the large-body regression separately:

```sh
python3 tools/hir_large_verify.py EXE --diagnostics
sh tests_c/run_hir_tests.sh
```

The generated tests cover 36003 and 80003 source operations, 184005
operations in a generator, deep ordinary-control expressions, and local
stores with many live aliases. The C tests also exercise large SSA IDs,
suspension operand ranges and deep structural cursors. The legacy 1.1 wire
format and packed source operations still retain stack-shaped semantics;
this is not the removal of the parser cursor or standalone legacy JIT API.
The compatibility emitter remains in the source tree as an opt-in path.

## Phase 12: compact transient HIR layout and pass lifetimes

The structural SSA operation is 16 bytes rather than 20. CFG blocks and
edges are 24 and 4 bytes rather than 32 and 8. SSA blocks and edges are 20
and 8 bytes rather than 28 and 12. C bitfields are internal data, not a
wire encoding; compile-time size and capacity assertions guard the layout.
The 256-entry per-operation operand/result limit still fits nine-bit
counts, and the structural ID budgets fit the compact handler-edge IDs.
The physical register ABI, packed source HIR and pyc 1.1 wire encoding
are unchanged.

The definite-assignment solver still computes full 64-bit local masks
on block entry. Its published output is now a bit per source operation,
set only for a proven-bound LOAD_FAST or implicit self read. This saves
63/64 of the old dense per-instruction mask table. Unknown locals,
indices >=64, and the conservative exceptional DELETE_FAST case still
require the original runtime check. Both the direct and compatibility
emitters consult the same bitmap.

The fact table is structure-of-arrays: a 32-bit lattice tag contains the
exact type, type set, truth and defined/integer flags; a separate naturally
aligned int64_t array carries known integer constants. That cold array
is not allocated when the code has no integer literal or has opaque
control. Accessors decode a PyHirFact by value; no payload is read without
its validity bit. The lattice semantics are unchanged. Only the block
parameter prefix needs temporary merge facts in the conservative solver.

Small CFG and SCCP worklists and small merge tables use fixed, bounded
native-stack storage. Larger solver scratch is released on completion.
The optimizer releases DCE, EA and GVN scratch between passes, preserving
only their plans and the graph. The lowerer discards the CFG and branch
patch maps before register-bytecode postprocessing and before an optional
retry. The per-thread arena cache chooses the smallest adequate block
instead of the first adequate block. No persistent fields were added to
CodeObject, FuncDecl or RegCode.

Reproduce the allocation probe with GCC or Clang (the same probe can be
compiled against an older checkout):

```sh
sh tools/hir_layout_measure.sh /path/to/phase11c
sh tools/hir_layout_measure.sh
sh tests_c/run_hir_tests.sh
python3 tools/hir_frontend_bench.py /path/to/old/tinypy /path/to/new/tinypy --runs 21
```

The allocation probe measures requested arena capacities including block
headers and cached blocks, not allocator bookkeeping or process RSS. CPU
time covers CFG/SSA construction, optional analysis and verification; the
probe runs one warmup and 21 samples. The separate Linux/macOS benchmark
uses an external time(1) process for per-child RSS and elapsed wall time;
its wall time includes launching the wrapper, parsing, lowering and actual
execution. Neither benchmark establishes a whole-suite performance win.
The small-body arena footprint is unchanged in the standalone probe;
large structural and branching bodies use less arena memory. No change
is made to the incomplete advanced SSA, DSE, EA, loop optimization or
source-format migration work described in earlier phases.

## Phase 13: exceptional dominance and observable frame liveness

`hir_dominance.{h,c}` builds a separate, optional control graph over the
verified source SSA. Node zero is invalid; `2*ip+1` is the point before an
operation and `2*ip+2` is its normal completion. `2*n+1` is the common exit.
There are normal, branch, completion, synthetic handler-entry, exceptional,
resume, throwing-resume and exit arcs. Every protected operation retains a
conservative exceptional arc, even if its ordinary effects look pure. A
plain yield resumes at its continuation; a throwing yield transfers to the
handler/unwind path. AWAIT and YIELD_FROM forward throwing resumes to the
iterator and can re-enter the suspension operation. The synthetic BEGIN_TRY
handler-entry arc is retained as a conservative reachability edge.

The immediate dominators use the simple Lengauer-Tarjan algorithm with
iterative DFS and link/eval path compression. Preorder/subtree intervals
make dominance queries constant time. The verifier reconstructs the graph
and compares every arc, immediate dominator and tree interval; unit tests
also compare against an independent reachability oracle on 256 generated
cyclic CFGs. A completed point does not dominate an exceptional arc from
its before point. Branch-specific result availability still requires the
ordinary SSA edge contract. The analysis is intraprocedural, not a proof of
object identity, frame stability or safe code motion across callbacks.

`hir_observe.h` classifies raw operation effects without relying on
optimistic inferred facts: source-line/entry tracing, calls, allocation/GC,
exception/traceback observation, suspension, frame accesses, watchdog
checks and return. Explicit local reads/writes are separate. Existing
frame-version SSA shares the clobber classification. Resuming at AWAIT,
YIELD_FROM or just after YIELD creates an opaque frame reload even on the
same source line. Backward `PyHirFrameLiveness__build` solves a may-liveness
bitset over the exceptional control graph for up to 64 local slots.
Potential observers use all locals; STORE_FAST and DELETE_FAST kill the old
binding only on the normal-completion arc, never on a throwing arc. This
is a conservative analysis for future dead-store elimination. It does not
remove any additional stores, nor prove that dropping a reference is safe
for GC, source events or the register ABI.

Exceptional edge values now expose the destination IP, the initial
canonical-copy SSA provenance (not a current-value equality), the target
operand and target frame-version parameter/reload where available. Fresh
edge-state IDs are followed by a sparse, implicit payload ID namespace:
three reserved IDs per source IP, only the applicable handler/suspension
slots are definitions. Incoming exception values bind a handler's payload
at its BEGIN_TRY site; HANDLE_EXCEPTION, EXCEPTION_MATCH, PUSH_EXCEPTION,
RE_RAISE and END_ASYNC_FOR consume it. Incoming sent/throwing values bind
suspension parameters; YIELD_RESUME consumes the preceding yield's sent
value, and AWAIT/YIELD_FROM consume sent and throwing (initial entry has
None/false). These symbolic IDs must never be used to index the ordinary
SSA fact array. The control verifier validates payload consumers during
snapshot replay. No per-payload allocation or persistent VM field is added.

`dis.flow(fn)` prints points, immediate dominators, arcs, observer masks,
live local slots and state/payload bindings. It performs analysis without
executing the target or altering active RegCode. Normal runtime lowering
continues to use the verified SSA and existing ABI. The dominance graph
and frame liveness are built on demand (inspection and tests), with the
8192-source-operation analysis budget; frame-version SSA still has its own
local/definition/argument budgets. Exceptional SSA is an explicit overlay,
not yet a fully unified value graph: canonical slots are still read from
the runtime frame and the old opaque-control flag still excludes these
bodies from SCCP, global EA and other ordinary-flow optimization passes.
No claim is made that exceptional optimization or general DSE is complete.

Reproduce the checks:

```sh
sh tests_c/run_hir_tests.sh
python3 tools/hir_flow_verify.py /path/to/tinypy --baseline /path/to/phase12/tinypy
python3 tools/hir_parser_verify.py /path/to/tinypy
```

The existing `tests_c/hir_control_smoke.c` can be linked with the real
interpreter library (system allocator) and run against `tests/*.py` and
`tests/jit/*.py` to check the control overlay on actual frontend output.

## Phase 14: frame liveness and scalar dead stores

`PyHirFrameLiveness__build_fast` reuses the operation-level control graph
and backward local liveness. Source tracing alone is not a fast-path
observer; calls, frame access, GC/allocation, backedges, suspension,
exception/exit and watchdog barriers remain conservative. Known bound
local reads and effect-free operations can refine that classification.
`TINYPY_HIR_FRAME_DSE` (default 1) enables removal of dead, immediately
consumed scalar literal stores on ordinary control flow. It excludes
opaque control, potentially aliased local reads within the block,
unsupported locals, watchdog builds, and stores without a safe replay
anchor. It is not general dead-store elimination for arbitrary RHS
expressions or heap references.

Each eliminated store has a sparse trace-replay record (original literal
source IP and register-bytecode anchor PC). The verifier checks these
records, bytecode compaction remaps their anchors, and the slow traced
interpreter reconstructs the original scalar store in source order. The
normal interpreter and JIT do not replay them. This adds one pointer to
RegCode and, only when needed, a count plus eight bytes per replay entry
(excluding allocator overhead). No new opcode or serialized field is
introduced. The ABI change requires rebuilding the interpreter and JIT
against the updated internal headers.

`TINYPY_HIR_LOCAL_PROPAGATION` (default 1) enables a forward must-dataflow
analysis of scalar truth values. It intersects facts at joins and clears
facts at possible dynamic observers. A known truth value can replace NOT
of a local with the existing trace-aware guarded boolean load. These
facts do not prune SCCP edges or eliminate the observable local slot.
General local SSA promotion, arbitrary RHS stores, and optimization of
exceptional or suspended frames remain separate work.

```sh
python3 tools/hir_frame_verify.py /path/to/tinypy --baseline /path/to/phase13/tinypy
sh tests_c/run_hir_tests.sh
```

`tests_c/hir_frame_trace_smoke.c` is a real-runtime regression test for
cross-line and repeated same-line tracing, including a callback that
modifies a merged local. Link it against the matching TinyPy library and
its dependencies with the system allocator configuration.

## Phase 15: multiple projections and guarded partial escape analysis

`TINYPY_HIR_ADVANCED_EA` (default 1) extends aggregate EA to exact tuples and
lists of one to eight elements with multiple SSA uses. All uses and edge
arguments are counted. The single-block, same-source-location analysis
accepts exact unpacking followed by local stores and at most one final
escaping store or return. Prior unpackings become scalar projections;
materialization at the final escaping use preserves the original type,
component order and identity. The old cross-block merge optimization
remains independently available through `TINYPY_HIR_GLOBAL_EA`.

`TINYPY_HIR_LOCAL_EA` defaults to `!TINYPY_ENABLE_JIT && !TINYPY_ENABLE_WATCHDOG`.
It supports a local binding created by a builtin aggregate, exact
unpacking, and a proven overwrite or return. It can eliminate allocations
inside a loop when the binding dies within each iteration. A second,
forward path-sensitive analysis permits multiple projections and selective
materialization before the first observer or escaping use, including
separate return paths in a diamond. All incoming paths at a virtual merge
must carry the same binding; mixed-state merges are rejected. The fast
path uses a pinned bank of scalar registers; the checked path constructs
the actual aggregate and performs real unpacking. The existing boolean
load encodes a special internal guard (`RBC_BOOL_VIRTUAL_GUARD`, B=2),
which is never emitted in a JIT build. A traced or opstats invocation
uses the checked path; tracing remains conservative even if a callback
turns tracing off. No new persistent object fields or serialized source
format changes are introduced. Guarded bytecode can be larger than its
unoptimized form. Explicitly enabling guarded local EA with JIT is rejected
at compile time until native frame reconstruction supports virtual locals.

The local analysis is deliberately bounded (up to 256 operations for a
partial candidate; at most eight such attempts per function). It excludes
opaque control, mixed-state joins, unsafe local aliases and virtual objects
carried through a backedge. Unknown operations materialize before executing
or reject the candidate. Arbitrary instance/class allocation elimination,
loop-carried virtual objects, conditional materialization at mixed-state
merges and native deoptimization remain separate work. The direct emitter
retries without optional rewrites when its register or alias checks fail.

```sh
python3 tools/hir_advanced_ea_verify.py /path/to/tinypy
python3 tools/hir_advanced_ea_verify.py /path/to/tinypy-jit --no-local
python3 tools/hir_advanced_ea_verify.py /path/to/phase14/tinypy --disabled
sh tests_c/run_hir_tests.sh
hyperfine --warmup 3 '/path/to/tinypy tools/hir_advanced_ea_bench.py'
```

`tests_c/hir_advanced_ea_trace_smoke.c` is a real-runtime test. Compile
with the same internal configuration as the linked TinyPy library (in
particular `TINYPY_ENABLE_THREADS` and `TINYPY_ENABLE_JIT`), without NDEBUG, using
the system allocator build. It checks trace-time replacement of an aggregate,
including a replacement with an incorrect unpack width, then counts heap
allocations in 1000 warmed calls per path with GC disabled. In the default
interpreter-only configuration the nonescaping cases must allocate zero
objects; the returning branch allocates one list per call.

## Phase 13B (after phase 15): special-control SCCP and SSA availability

The scalar SCCP/DCE pipeline can now optimize bodies with exceptional or
suspendable control. `TINYPY_HIR_SPECIAL_SCCP` defaults to 1; setting it to 0
restores the previous opaque-control optimization policy. The direct SSA
emitter and the ordinary optimization switches remain independent.

The SCCP solver seeds synthetic handler-edge values at lattice TOP. It
also consumes actual exceptional and resume operand bindings from
`PyHirControl__edge_value`: canonical handler parameters and resumed
operands receive TOP, not facts from the original registration or pre-yield
frame. Intra-block resumed operands currently share a structural operand
ID, so that ID is conservatively widened before solving. This may lose a
valid pre-suspension fact but cannot assume that a runtime snapshot equals
an earlier optimistic value. Saved operand IDs are also widened. Handler
reachability is overapproximated by the registration edge, which is never
pruned; ordinary conditional edges may be pruned after SCCP convergence.
A separate transfer budget bounds the special-control seed scan. If the
solver cannot finish, it publishes unknown facts rather than incomplete
optimistic facts.

DCE roots every canonical block parameter and every saved suspension
operand, even when no ordinary operand use is visible. The normal
BEGIN_TRY edge roots the canonical prefix's producers. Existing source
anchors are retained. The plan is accepted only after checking SSA
availability on the expanded dominance graph; lowering retains its
existing structural retry if an optional rewrite fails. Frame DSE, local
truth propagation, global EA, GVN and LICM remain disabled for these
special bodies. This avoids claiming that a scalar fact is a valid proof
for an observable local or materializable aggregate.

The frame-version SSA synthetic handler-entry arguments now have a fresh
opaque descriptor (one descriptor for all local slots), rather than
forwarding the ordinary state after BEGIN_TRY. The actual exceptional
state binds the handler's parameter namespace. No persistent VM fields
or wire-format changes are introduced.

`PyHirDom__verify_values` checks operand definitions at their consuming
program points, ordinary CFG arguments at normal completion (or before a
plain yield), the real exceptional and throwing-resume arcs, saved
suspension operands, canonical-copy provenance at handler registration,
and destination local/payload/operand bindings. Structural replay still
checks branch-specific result availability. `dis.flow()` now requires
this verifier, as does the special-control rewrite plan. It does not
assume that handler provenance is the currently stored value.

The special-state IDs are still implicit ranges in the control overlay,
not extra entries in the ordinary fact array. Frame-version SSA remains
separate. Intra-block suspension continuations still need explicit fresh
SSA merge parameters for more precise resumption facts. This is a safe
integration of scalar SCCP/DCE and availability checking, not complete
exception-aware local promotion or a general exception-aware EA pass.

Reproduce the checks (use real system-allocator builds for C integration):

```sh
sh tests_c/run_hir_tests.sh
python3 tools/hir_exception_ssa_verify.py /path/to/tinypy --baseline /path/to/v15/tinypy
python3 tools/hir_flow_verify.py /path/to/tinypy --baseline /path/to/v15/tinypy
```

`tests_c/hir_control_smoke.c` validates the expanded graph over actual
frontend output. `tests_c/hir_exception_trace_smoke.c` checks tracing
activated after lowering, modification of a handler local, and throwing
resumption into a suspended generator. Both can be linked against the
real interpreter library; include SLJIT when testing a JIT-enabled build.

## Phase 16: performance recovery, pipeline cost, 13B and three-address forms

Measured against the pre-HIR snapshot (`d98679a`) with identical clang 21
release builds on macOS arm64 (mimalloc, PGO off unless stated), the HIR
tree had regressed: no-JIT geomean +12.5% over the 40 benchmarks (simple
range loops up to +66%), and lowering a module of 3000 small functions took
4.7x longer. Every item below was measured with `hyperfine` (median, 5-15
runs) on the same machine; numbers are wall time including startup.

### Interpreter dispatch regression

Two runtime causes, not bytecode quality:

* The slow-mode preamble added to `reg_run` (trace replay of eliminated
  stores and the traced re-evaluation of `LOAD_BOOL` local truth folds) was
  inline in the dispatch loop. The extra state and the new edge back to
  `reg_loop` changed the register allocation of the whole computed-goto
  loop: `loop_0` executed exactly the same 30M instructions 47% slower. It
  now lives in one cold, out-of-line `reg_slow_prelude()`; the dispatch loop
  only switches on its result. Keep new slow-mode logic out of `reg_run`.
* The direct emitter restricted `STORE_GLOBAL x; LOAD_GLOBAL x` register
  forwarding to a single source line, so every module loop of the form
  `for i in ...: x = i` reloaded the global. It now follows the
  compatibility emitter's policy (the load immediately after the store is
  forwarded; chained loads only within one line).

### Lowering pipeline cost

* `TINYPY_HIR_VERIFY` (default: on without `NDEBUG`, off in release) gates the
  re-verification performed inside the constructors themselves: CFG verify,
  the verifying replay of `construct`, `PyHirSsa__verify` inside analysis
  and dominance construction, the control-overlay verifier and the
  special-control availability check of `PyHirOpt__plan` (an instrumented
  build confirmed it never rejected a graph over the tests, benchmarks and
  verification tools). Public verifiers remain available to tests, tools
  and `dis.flow()`; the standalone C tests build without `NDEBUG`.
* `PyHirSource__location` keeps a run hint in the `CodeObject`
  (`location_hint`, validated on every use, so a stale or racy value only
  costs the binary search). A thread-local cache was slower on macOS.
* Lowering uses `PyHirSsa__build_lean`/`analyze_lean`: the frame-version
  graph is no longer built, because its only optimizing consumer,
  `PyHirLocals__literal_source`, now scans back through the block applying
  the same clobbers. Verifying builds still build the graph and abort if the
  scan ever disagrees with it.
* The control overlay decodes each handler target once per try body
  instead of once per protected operation, and `snapshot_replay` only
  replays operand stacks when there are suspension operands to save.
* The regional scalarization adapter only replays blocks that contain a
  DROP/UNPACK directly after a regional instruction (previously any
  `POP_TOP` replayed the whole body). The direct emitter resets alias heads
  only up to the register high-water mark.

The 3000-function lowering benchmark went from 199 ms to 65 ms (base:
43 ms). The remaining gap is structural: CFG, operand SSA and direct
emission are separate passes, whereas the old emitter was a single pass.
Disabling every optional optimization only saves a further ~5 ms. The full
regression-test run is ~5% slower end to end.

### 13B: resumption identities

Saved operands stay in registers of the suspended frame. Nothing can write
them while it is suspended (the emitter copies local aliases out before
suspending), so a resumed operand is the saved value itself. SCCP no
longer widens saved suspension operands to TOP; only a resume target that
is a distinct block parameter is widened. Facts, folds and DCE now survive
`yield`/`await` (e.g. `not 7` parked across a yield folds and is removed
when dead). Exceptional edges keep their fresh TOP snapshot values.
Updated C expectation in `special_sccp`; Python coverage in
`tests/hir_exception_ssa.py` (also passes on CPython).

### 14B (copy propagation in the register backend)

TinyPy's `exec`/`eval` can rebind fast locals of the calling frame, also
through an alias (`e = exec; e("x = 3")`), so any operation that may reach a
builtin callable from this frame is a clobber of every local. Promoting
locals into SCCP facts across statements therefore needs speculation. The
copy traffic that local promotion would remove is instead removed in the
register backend, where MOVE accounted for 11-40% of all dispatched
instructions in function-heavy benchmarks:

* Three-address attribute forms (`TINYPY_REG_THREE_ADDRESS`, default
  `!TINYPY_ENABLE_JIT`). If C has its high bit set, the name index is B (< 256)
  and the object is register `C & 0x7F` (< 128): `LOAD_ATTR`, `LOAD_METHOD`
  and `STORE_ATTR` name the object directly instead of copying it into the
  in-place operand or a contiguous STORE_ATTR window, and the result of a
  three-address `LOAD_ATTR` can be retargeted by a following `STORE_FAST`.
  In-place forms keep `Bx` (names below 0x8000 in these builds). Inline
  caches and quickening only rewrite the opcode byte, so all quickened
  variants keep working. The JIT build never emits or decodes them (its
  frontend and callee pattern matchers expect the in-place shapes). The late
  allocator renames the object field (fourth operand kind), the register
  verifier checks it, and `names_register` accounts for it.
* After late allocation, coalesced `MOVE r <- r` instructions are removed
  when the next instruction has the same source location (line events are
  preserved), followed by the existing NOP compaction.
* `CALL` followed by `MOVE x <- result` executes the store in the call
  handler on the fast path, like the existing FOR_* item stores.

`vec.__init__` went from 7 to 3 instructions, `__add__` from 14 to 10 and
`__eq__` from 14 to 8. No-JIT results: `vec` -10%, `primes` -9%,
`descriptors` -12%, `sort` -14%, `leaf_calls` -5%.

### Results

No-JIT (clang release, mimalloc, PGO off), 40-benchmark geomean relative to
`d98679a`: 1.132 at the start of this phase, 0.982 after it (`loop_1`
1.73 -> 0.99, `function_0` 1.20 -> 1.01, `vec` 1.10 -> 0.90, `primes`
1.12 -> 0.92, `sort` 1.00 -> 0.85). Residual +-4% differences on loops with
identical register bytecode are code-layout effects of the dispatch loop.

Production configuration (JIT on, full LTO, PGO, mimalloc): geomean 1.013
with 20 hyperfine runs; the bytecode changes of this phase do not apply to
JIT builds. `vec` and `escape_partial` read +21% there because both binaries
were bimodal (two speeds, 1.55x apart, in the snapshot as well); the cause
was a JIT register allocation problem, fixed below. `comprehension_build`
(+9%) spends the difference in mimalloc page retirement/commit (`madvise`)
with identical native code.

### JIT: loop values carried through stack slots (bimodal timings)

Diagnosis, on an M3 Max:

* Not scheduling or frequency: a C loop of the same length is unimodal and
  always on P-cores, forced E-cores run 4x slower (not 1.55x), and in a
  process alternating JIT chunks with `sorted()` only the JIT chunks slow
  down while the C work keeps its speed.
* Not code alignment: the generated code is identical across fast and slow
  processes (same size, same offset in its page; only embedded absolute
  addresses differ). The state is not even fixed per process: timing
  `calculate` in 10 consecutive chunks shows processes switching between the
  two speeds mid-run and staying in each for hundreds of milliseconds.
* Disabling ASLR (`posix_spawn` with `_POSIX_SPAWN_DISABLE_ASLR`) makes
  nearly every run fast, so the state depends on addresses, through a
  predictor rather than through layout.
* The hot loop of `escape_partial` kept `total`, the next induction value and
  the trip counter in stack slots: `str` in one iteration (or earlier in the
  same one), `ldr` in the next. A replica of the exact machine code in a
  standalone program is bimodal too (26 vs 41 ms) once its rare path calls a
  C function, as the JIT's materialization every 1024 iterations does.
  Variants of the replica isolate the trigger: moving the fuel counter into
  a register changes nothing; moving the stack-carried values into
  registers makes it unimodal and fast.

Apple cores forward a store to a later load of the same stack slot at zero
latency when a predictor says so; the rare call disturbs the predictor, and
the loop then runs on ordinary store-to-load forwarding, about 3 cycles more
per iteration, until it retrains. The values were in stack slots because they
live across that (cold) call, so the graph-coloring allocator may only give
them callee-saved registers, and native code had only S3/S4 beyond the three
reserved ones: a budget sized for x86-64.

Fix (`src/jit/native.c`): the allocator gets every callee-saved register the
target has beside the scratch ones (`TINYJIT_LIR_EXTRA_SAVED`: 7 on AArch64,
still 2 on x86-64), and the entry saves only as many as an island actually
uses (`lir_saved_count`, the allocator takes the lowest first) instead of
all-or-nothing. The `escape_partial` loop now has no stack traffic besides
the fuel poll; `vec`'s module loop went from 10 stack stores and 41 stack
loads to none.

Production build (JIT, full LTO, PGO), 40 benchmarks x 7 runs: geomean 0.986
against the build before the fix and 1.007 against `d98679a`.
`escape_partial` 4.27 -> 2.78 ms (0.90x the snapshot), `vec` 15.7 -> 14.7 ms
(0.95x), `loop_3` -4%; `primes` is unchanged under hyperfine (431 vs 433 ms).
Over 60 processes `escape_partial` stays at 26-30 ms (it was 27 or 43 in
about a third of them) and 100 timed chunks show no slow stretch; `vec` stays
at 14.5-15.3 ms (it was 15.5 or 19.7). Wider-spread benchmarks (`loop_3`,
`loop_4`, `simple`, `sum`, `ldtk_json`, `dict_iteration`, `float_divmod`)
are unimodal. Prologues save only the registers in use, so functions that do
not need the extra ones are unaffected; an epilogue grows by up to 3 `ldp`
per exit (`vec`'s module code: 3804 -> 3976 bytes). The fuel counter is still
decremented in memory: it was not a trigger, and keeping it in a register
would need a write-back at every exit.

### Tests

```sh
sh tests_c/run_hir_tests.sh            # includes three-address renaming
python3 tests/hir_three_address.py     # also passes on CPython
for t in tools/hir_*_verify.py; do python3 "$t" /path/to/tinypy; done
```

### Remaining roadmap

* 14B/14C: local value promotion and generalized DSE need speculation
  against `exec`/`eval` rebinding locals (any call or dynamic dispatch) and a
  frame-reconstruction path for traced execution beyond literal replay.
* 15B: the guarded partial EA flushes at the first dynamic operation; in
  `escape_partial`/`list_sroa` that is integer arithmetic on the induction
  variable. Treating it as pure requires knowing `i` is an int, i.e. range
  loop versioning (part of 16), plus constant-index subscript projections
  guarded on `REG_BUILTIN_TUPLE_GET`/`LIST_GET`, and mixed-state merges for
  immutable tuples (scalars stay valid after materialization).
* 15C-15E and 16 are not started. 15D needs native deoptimization able to
  represent unmaterialized locals before `TINYPY_HIR_LOCAL_EA` can run with
  the JIT.

## Phase 17: pipeline time (2026-12-17)

Benchmark: `compile_bench.py`, 3000 functions of about 110 source operations
each (loops, a try/except, unpacking, comprehension-free), each called once,
no-JIT clang release (mimalloc, PGO off), hyperfine 30 runs:

| Build | Wall time |
| --- | ---: |
| `d98679a` (before the HIR) | 44.1 ms |
| Start of this phase | 65.9 ms |
| After this phase | 55.8 ms |

The JIT build moved the same way (67.5 -> 55.4 ms; base 44.5 ms). The emitted
register bytecode is byte-for-byte identical before and after this phase for
all 177 test and benchmark scripts (`TINYPY_REGVM_DUMP=1`).

* **Lexer keywords** (`lexer_keyword`): the keyword lookup was a binary search
  over `TokenSymbols` with `c11_sv__cmp2`, which called `strlen` and
  `strncmp` on every probe: 21% of the whole run. Every keyword has at most
  eight bytes, so a name of two to eight bytes is read as a little-endian
  integer and found in a generated 64-slot linear-probing table (at most one
  extra probe). Debug builds check the table against `TokenSymbols` once.
  Big-endian hosts keep the binary search. -12% on its own.
* **Per-operation flow cache** (`PyHirCfg::flows`, `PyHirCfg__op_flow`): the
  CFG builder visits every reachable operation once and now keeps its stack
  effect (12 bytes); SSA construction, block terminators and
  `PyHirSsa__advance` read it instead of decoding the operation again. The
  builder also records `opaque_control`, which `PyHirSsa__has_opaque_control`
  rescanned twice per function. Small on its own (within noise).
* **Direct emitter**: `direct_reset` ran before every operation and scanned
  every register for live aliases (1.5M iterations here); a bitset of
  registers with live aliases (`HirDirect::live`, kept by `direct_set_head`)
  makes it four word copies. `direct_candidate` was evaluated twice.
  Single-register temporaries come from the first clear bit (`ctz`) of the
  busy bitset instead of a bit-by-bit scan.
* **Output vectors**: `code` and `source_ip` are reserved at one instruction
  per source operation instead of growing from four; `runtime_sites` is sized
  exactly and filled in place. `prepare_runtime` trims the growth slack of
  `code` and `source_ip`, which otherwise stayed allocated for the lifetime
  of the function (up to half of 8 bytes per instruction).

Remaining lowering cost (instrumented, 29 ms of the 56): direct emission
7.6 ms, SSA construction 4.6, CFG 5.0, opt plan 3.9, runtime preparation 3.4,
SCCP 2.8, control overlay 1.8. Lowering without the optimizing passes costs
24 ms, so the structural pipeline (CFG, operand SSA, emission, preparation:
about 30 passes over each function's operations, each a few ns per
operation) dominates; reaching the old single-pass cost needs fusing passes.
There is no repeated CFG or SSA construction: each function builds its CFG
and SSA once, and the optimizing retry without a rewrite plan never ran here.

### Range loop versioning needs exact local promotion first

`for i in range(n)` stores the `FOR_ITER` result into the local `i`, and the
body reads it back with `LOAD_FAST`. The SSA gives `LOAD_FAST` no facts (no
local promotion, item 14B), so versioning the loop on a `range_iterator`
guard would not make `i * 2` an int operation. Only `exec`/`eval` called
from the frame itself rebind its fast locals: trace callbacks and the
debugger's `evaluate` get a dict copy (`py_Frame_newlocals`). But any
operation that may dispatch a one-argument method (truth tests, hashing,
`__next__`, unary operators, calls) can reach `exec` bound as a method of a
`str` subclass, so the existing rule (any `CALL` effect clobbers every local)
is right. An exact promotion is still possible without speculation: a
`LOAD_FAST x` reaching a `STORE_FAST x` along a path without clobbering
operations reads the stored value. With integer facts on both operands,
`+ - * & | ^ << >>` and comparisons never dispatch in the RegVM (its int
fast paths come first), so SCCP can make them effect-free, which in turn
keeps them from clobbering. Versioning `range` loops then gives the
induction value its int fact.

## Phase 18: exact local facts and range loop versioning (2026-12-18)

Roadmap steps 1 (the exact part of 14B) and 2 (range loop versioning, part of
16). Both only run in interpreter builds without the JIT and without the
watchdog (`TINYPY_HIR_RANGE_VERSIONING`, `include/tinypy/compiler/hir_version.h`;
`-DTINYPY_HIR_RANGE_VERSIONING=0` turns it off). JIT builds emit the same code as
before.

### Local facts in SCCP

`hir_sccp.inc` (`SccpLocals`) keeps a fact per fast local at each block entry,
so `LOAD_FAST` reads the fact of the value its slot holds: the exact
promotion described at the end of phase 17. A `STORE_FAST` sets it, a
`DELETE_FAST` or an operation with a `CALL` effect (under the current facts)
clobbers it. A line boundary clobbers every local too while the frame may be
traced, because a trace callback can write locals; RegVM only raises trace
events in slow mode, which (in these builds) a frame enters only at entry or
after `CALL`, `CALL_VARGS` or `FOR_UNPACK`.

The range guard proves after the fact that the frame never ran slow, so each
state has two halves: facts with line-event clobbers (read by `LOAD_FAST`) and
facts with call clobbers only, which become the first half on the guard's
fallthrough. The analysis runs only in functions with a versioned loop and at
most 64 locals; its visits are charged to the SCCP budget.

With int facts on both operands, `+ - * // % << >> & | ^` and comparisons
never dispatch in RegVM (`//` and `%` need a known nonzero divisor, shifts fold
only for 0..63); with int-or-float facts, `+ - *` (and `/` by a known nonzero
int) and comparisons. SCCP folds them (wrapping like the VM) and gives them no
effects, so they no longer clobber locals. GVN numbers them and the
optimization plan can fold them into `LOAD_I16`/`LOAD_BOOL`.

### Range loop versioning (`src/compiler/hir_version.c`)

A `for x in range(...)` loop (FOR_ITER after GET_ITER after a positional call
of a global/nonlocal/name `range`, closed by a jump to its header, nothing
outside jumping into it) is duplicated into the source stream lowered for its
function:

    [0, h)  entry guards  fast copy of the loop  generic copy (the original)  [end, n)

The persistent `CodeObject` is not modified: lowering reads a transient view
(`PyHirVersioned`) and `version_remap` (`regbytecode.c`) maps the register
code's source IDs back through `origin` (both copies share the original
IDs; in-place call windows need both copies to allow them). If lowering the
view fails, or frame DSE produced trace replay entries, the original is
lowered instead. At most 4 loops per function, bodies of at most 160 source
operations, functions of at most 1024; inner loops of a fast copy can be
versioned again.

The guards run once per loop entry, not per iteration: the fast copy loops on
its own FOR_ITER. A failing guard jumps to the generic FOR_ITER with the
iterator. `OP_GUARD_RANGE_LOOP` passes for a builtin range iterator in a
frame that never ran slow; the FOR_ITER of the fast copy then yields exact
ints. A loop is versioned only if some binary operation of its body computes
on values derived from the induction variable and numeric literals (through
locals assigned from them, until a call).

### Numeric entry guards

An accumulator (`total += i * k`), a loop invariant or the induction variable
of an outer loop comes from before the loop, so SCCP knows nothing about it.
Before the range guard, up to four `OP_GUARD_NUMERIC_LOCAL` check that such a
local holds an int or a float; its fact becomes int-or-float on both halves.
`version_plan` picks them: locals the body reads, that it never deletes and
only assigns values derived from the induction variable, literals and the
guarded locals themselves (greatest fixpoint), and that feed a derived binary
operation. A local the body assigns must also be assigned before the loop,
otherwise the guard would only send the first entry to the generic copy.

### Encoding: no new RegVM opcode

A new `RBC_GUARD_RANGE_LOOP` case in `reg_run` slowed the interpreter even
with versioning off (`sequence_iteration` +31%), the same dispatch-loop
perturbation as in phase 16. The guards reuse `LOAD_BOOL` forms followed by
`JUMP_IF_FALSE`, only in code marked `no_jit`:

* `LOAD_BOOL A, RBC_BOOL_VIRTUAL_GUARD, C`: `!slow_checks`, and with `C` set,
  `R[C-1]` must be a `range_iterator`. Without `C` it is the local EA's
  existing virtual guard.
* `LOAD_BOOL A, RBC_BOOL_NUMERIC_GUARD (3), C`: `R[C-1]` is an int or a float.

The virtual guard no longer enters slow mode itself when a GC callback
enabled tracing at an earlier backedge: like the backedge, it leaves that to
the next call. Guarded regions have no calls, and trace events only reach a
frame in slow mode, so no unmaterialized local can be observed either way. The
direct emitter refuses both guards inside a local EA region (a virtual local's
slot is stale).

LICM also accepts a preheader that ends in the range guard (its second
successor is the generic copy, which lies after the loop region).

### Results

Constant folding through locals works (`k = 3; m = k * 4 + 1; if m > 10:`
becomes `LOAD_I16 13` and a folded branch) and accumulators such as `t` in
`t += i * 2` keep a numeric fact. 13 benchmarks have a versioned loop, 7 with
numeric guards.

Speed, though, barely changes yet. In RegVM the int and float fast paths of
`reg_binary` come before any dispatch, so knowing the types alone saves no
instruction; it only pays off where something consumes the facts:

* no-JIT clang release: geomean of the 13 versioned benchmarks 1.001 against
  the build without numeric guards; the whole suite moves within noise
  (benchmarks whose register code is byte-identical move up to 8%).
* no-JIT PGO: the build with versioning compiled out is 4% slower over the
  whole suite, but by as much on benchmarks it does not version (`primes`
  0.916, `descriptors` 0.898): PGO layout, not the feature. Within the
  same layout (previous step) the gain was about 1%.
* JIT production (PGO, full LTO) against the previous one: geomean 0.991, no
  benchmark slower.
* Pipeline: `compile_bench.py` 54.3 -> 54.2 ms.

Tests: 200/200 in the no-JIT release, no-JIT PGO and JIT PGO builds; the
debug build fails only `155_match_patterns.py`, which also fails at HEAD.
`tests/hir_range_versioning.py` covers non-numeric accumulators (str, bool,
objects with `__add__`), type changes and `exec` inside the loop, unbound and
deleted locals, a shadowed or rebound `range`, and traced frames (the line
profiler sees every line of the generic copy).
`tests_c/hir_range_version_trace_smoke.c` enables tracing from a call inside
the fast copy and rewrites a constant local from the trace callback. Each test
fails on a build with one of the two clobbers removed from SCCP: the Python
test without the call clobber (`exec` on the same line as the use), the C test
without marking the frame as possibly traced after a call. The C integration
tests must be compiled with the library's configuration macros (from
`compile_commands.json`, e.g. `-DTINYPY_ENABLE_JIT=0`), otherwise they see a
different `VM` layout; all nine pass against the no-JIT library.

### Next

* 15B: in `escape_partial` and `list_sroa`, the arithmetic on the induction
  variable is now effect-free in the fast copy, which is what the guarded
  partial EA needed in order not to flush there.
* 16: LICM still hoists a single repeated literal. `float_arithmetic` reloads
  `0.5` and `2.0` with `LOAD_CONST` every iteration; invariant pure arithmetic
  is not hoisted.
* `remove_fallthrough_jumps` keeps a `JUMP +1` when a folded branch is on a
  different line than its target (the jump anchors the line for tracing). In
  a fast copy without calls no trace event can happen, so it could go.

## Phase 19: scalar banks in versioned loops (15B, 2026-12-18)

The guarded partial EA of phase 15 flushed at the first dynamic operation,
rejected mixed-state merges and never virtualized subscripts. Inside the fast
copy of a versioned range loop (phase 18) none of its guards are needed: the
range guard already proved the frame untraced, and until the next call no
trace event reaches it and no code that could read its locals runs. There a
tuple or list bound to a local now lives in registers.

| Benchmark (no-JIT) | Phase 18 | Phase 19 | Ratio |
| --- | ---: | ---: | ---: |
| `escape_partial`, clang release | 87.3 ms | 48.7 ms | 0.557 |
| `list_sroa`, clang release | 121.0 ms | 30.9 ms | 0.255 |
| `escape_partial`, PGO + full LTO | 81.1 ms | 42.4 ms | 0.523 |
| `list_sroa`, PGO + full LTO | 97.5 ms | 29.1 ms | 0.298 |

Every other benchmark keeps byte-identical register code (geomean of the
whole suite 0.946 in both configurations, nothing slower). The JIT build emits
the same code as before (geomean 0.993, within noise). `compile_bench.py`:
55.7 -> 56.0 ms.

`escape_partial`'s loop went from 15 dispatches and a tuple allocation per
iteration to 10 dispatches; the tuple is built only on the rare
`saved = p` path. `list_sroa`'s from 17 dispatches and a list to 7.

### SCCP: aggregate facts (`hir_sccp.inc`)

While the frame is clean (`cur_trace == 0`), up to four locals assigned by
`BUILD_TUPLE/BUILD_LIST n; STORE_FAST` (n <= 8) carry the facts of their
components. `LOAD_FAST p; <int constant>; LOAD_SUBSCR` in range gets the
component's fact and no effects; `p[k] = v` on a tracked list updates it
(effects: write heap only). A list loses its record at any other use of its
local (it may be aliased); a tuple keeps it. Calls and line events of a
possibly traced frame drop everything. `STORE_GLOBAL` no longer counts as a
call for the local-fact analysis (it writes a NameDict or a plain dict with a
str key, `Frame__setglobal`). SCCP publishes its per-block traced state
(`PyHirSsa::traced`) for escape analysis.

These facts assume builtin list and tuple subscripts and no Python code at GC
safepoints. The range guard now also requires `VM::reg_versioned`, a byte
recomputed (`RegVM__refresh_versioned`) only when the `list`, `tuple` or
`object` namespaces or the GC debug callback change. A first version called a
check function from the guard: with identical register code, benchmarks moved
by -20% to +9% (`function_0`, `negation_int`, `float_branches`), the
dispatch-loop perturbation again; reading one byte does not move anything.

`version_plan` (hir_version.c) understands tuples and lists of derived values
and their constant projections, so `total += p[0] + p[1]` guards `total`; its
walk now merges the state at forward jump targets (a call on one arm of an
`if` no longer clobbers the other arm).

### Planner (`hir_ea.c`, `plan_scalars`)

A forward analysis over the whole function tracks, per program point, whether
p's slot may hold the real binding or a stale value and whether the bank holds
its components on every path. The candidate's BUILD must be clean (SCCP).

* `p[k]` reads bank register k (`PY_HIR_SCALAR_PROJECT`; the load and the key
  are skipped); `p[k] = v` on a list moves v into it (`PY_HIR_SCALAR_STORE`,
  retargeting v's definition when possible).
* Any other use of p, or an operation that may call while the slot may be
  stale, materializes the binding into its slot first (`PY_HIR_BANK_FLUSH`),
  only where the slot is stale on every path; otherwise the candidate is
  rejected. A store to p ends the binding.
* A tuple keeps its components in the bank after materializing: `if c: saved
  = p` joins a materialized and a virtual path, and later projections still
  read registers. A list does not (an alias may change it).
* The stale slot may cross the backedge: nothing reads p before the next
  iteration rebinds it or the function returns.
* Components a list store overwrites before any read are not copied, and
  their single-use literal is not emitted.

Ops executed while the slot may be stale cannot observe it on those paths:
the stale paths start at a clean BUILD and any call on them materializes
first, so they are never traced; a traced path reaching the same point has
the real binding. The bank (`PyHirBanks`, carried in `PyHirHoist`) is
reserved from the start of the BUILD's block to its last use; regional stack
rewrites never cross it.

### Tests

* `tests/hir_scalar_banks.py`: conditional escape and identity, list stores,
  aliases, returns, `del p`, out-of-range indices (`IndexError`), reads after
  the loop, a loop-carried binding, `locals()`, `exec`, a replaced
  `tuple.__getitem__` (before the loop and from a call inside it) and a GC
  debug callback.
* `tests_c/hir_range_version_trace_smoke.c`: a call on the loop's exit path
  enables tracing; the callback reads p, which must be the real tuple.
* Removing the materialization makes both fail.
* 201/201 tests in the no-JIT and JIT release builds and both PGO builds; the
  debug build fails only `155_match_patterns.py` (also at HEAD); the nine C
  integration tests and `tests_c/run_hir_tests.sh` pass.

### Not covered

* A call anywhere on a path back to the loop header makes the whole loop
  unclean (no candidates).
* Loop-carried objects (p built before the loop, projected and rebuilt in
  it), instances (15C) and wider aggregates.
* Mixed merges need a stale slot on every path to materialize later; a
  runtime "materialized" flag would allow conditional materialization.
* Outside versioned loops the guarded forms of phase 15 are unchanged.

## Phase 19b: scalar banks across calls, after the loop and across iterations (2026-12-18)

Phase 19 left three gaps: a call anywhere in the loop disabled everything, a
binding observed where the slot may or may not be materialized (`return p`
after the loop) was rejected, and a tuple carried over from the previous
iteration (`pos = (pos[0] + 1, pos[1] + i)`) was never virtual. All three are
closed, without new dispatch-loop handlers except one `LOAD_BOOL` form.

Micro-benchmarks (no-JIT clang release; none of the repository's benchmarks
has these shapes, so their code is unchanged):

| Loop body | Phase 19 | Phase 19b | Ratio |
| --- | ---: | ---: | ---: |
| `p = (i, i * 3); total += p[0] + p[1]`, then `return total, p` | 68.3 ms | 32.1 ms | 0.47 |
| `p = (i, i + 1); total += p[0] * p[1]; out.append(total)` | 50.1 ms | 33.8 ms | 0.67 |
| `k = step(i); p = (i, i * 2); total += p[0] + p[1]` | 51.9 ms | 34.3 ms | 0.66 |
| `pos = (pos[0] + 1, pos[1] + i)` (pos built before the loop) | 62.4 ms | 25.9 ms | 0.42 |

The repository's suite keeps byte-identical register code (geomean 1.001
no-JIT PGO, 0.993 JIT PGO, 0.997 no-JIT release; `negation_float` +3.4% in the
PGO build only, with identical code: profile layout). `compile_bench.py`
within noise.

### Frame state registers and conditional materialization

A function with scalar banks that need them reserves, below the allocator's
base, a register X and one flag per binding (`PyHirBanks::state_base`); a
prologue sets them at entry (the entry block may have no predecessors, else
the lowering falls back). A flag is False while its binding is virtual: set
False by the BUILD, True by a materialization or a store to the local. Where
the slot may hold the real binding on some paths and a stale value on others,
a materialization is conditional (`JUMP_IF_TRUE flag; BUILD; flag = True`),
which allows `return p` after the loop or an escape followed by an observer.
The late register allocator keeps these and the bank registers fixed
(`RegCode::frame_state` raises its base): the hook below reads them by number.

### Lazy materialization: virtual across calls

Whatever reads a frame's locals from outside its code first calls
`RegVM__force_frame`: `py_Frame_newlocals` (locals(), debuggers, exception
dumps), `exec`/`eval`'s special locals, and `Frame__getlocal_noproxy` (trace
callbacks, C API). It sets X and builds every binding whose flag is False from
its bank. Global events that invalidate fast copies do it for every frame
(`RegVM__force_all_frames`): `py_sys_settrace`, `RegVM__refresh_versioned`
turning `reg_versioned` off (a replaced list/tuple subscript, a GC debug
callback).

The versioning pass (`version_resume`) inserts `OP_GUARD_RESUME` in the fast
copy after code that may run Python code: at statement boundaries, and inside
an expression before a read of a local the loop binds to a tuple or list, or
before such a binding's BUILD (the guard's edges carry the operands, at the
cost of copying them to their canonical slots). It is one `JUMP_IF_TRUE X` to
the same point of the generic copy, where every binding is real. Passing it
proves that since the range guard nothing inspected the frame, no exec rebound
a local, and no tracing or replaced builtin appeared. So:

* SCCP keeps a third part of the local facts and aggregate records that no
  call clobbers, restored on a resume guard's fallthrough (the range guard
  restarts it from the call-only part). Facts, including accumulators' and
  tuples' components, survive calls; the loop stays clean.
* The planner lets a binding stay virtual across operations that may call
  (state `SC_UNSURE` until the next resume guard: no bank reads meanwhile,
  materializations conditional, a tuple's bank dropped if materialized then).
* `version_plan` assumes calls forget nothing in loops that get resume guards,
  so `k = step(i); p = (i, i * 2)` is still worth versioning.

Global and closure lookups (`LOAD_GLOBAL`, `LOAD_NONLOCAL`) and `STORE_GLOBAL`
never run Python code (`Frame__getglobal`, `Frame__setglobal`): SCCP, the
planner and the guard placement treat them as inert, which avoids guards in
`f(p[0])`. `LOAD_METHOD` may run a descriptor and still counts as a call.

### Tuples carried across iterations

`version_carried` finds locals assigned before the loop, read in the body by
constant subscripts and rebound only by `BUILD_TUPLE n; STORE_FAST` (at most
two). The loop entry checks each with `OP_GUARD_TUPLE_LOCAL` (between the
numeric guards and the range guard): `LOAD_BOOL A, RBC_BOOL_TUPLE_GUARD + n - 1,
slot + 1` (an exact tuple of n items, the one new `LOAD_BOOL` form), then
`UNPACK_SEQUENCE` into the bank (or temporaries) and a numeric guard per
component. SCCP's fallthrough gives the local an aggregate record of numbers;
the planner enters the loop with the real tuple in the slot and its components
in the bank, so `pos[0]` reads a register on the first iteration and the
virtual binding on the others.

### Tests

`tests/hir_scalar_banks.py` adds bindings virtual across plain calls, seen by
`locals()` and `eval` during a call, rebound by `exec`, a list mutated through
`locals()`, exceptions and recursion inside the loop, tracing started and a
GC callback installed by a call inside the loop, and carried tuples (empty
loop identity, a list or a non-numeric tuple at entry, a wider tuple, escapes,
nesting, calls). `tests_c/hir_range_version_trace_smoke.c` adds a native
function that reads the caller's `p` with `Frame__getlocal_noproxy` while it
is a scalar bank, then rebinds it. With the hook disabled or the resume guards
removed, both tests fail. 201/201 in the no-JIT and JIT release and PGO
builds; the debug build only fails `155_match_patterns.py` (also at HEAD); the
nine C integration tests pass.

### Still not covered

* Mid-expression resume guards copy the operands to canonical slots: in
  `out.append(p[0] + p[1])` the `LOAD_METHOD` forces one (two MOVEs and the
  jump), which costs about what the projections save; the allocation is still
  avoided.
* Lists are not carried across iterations (an alias may change them), nor
  tuples whose components are not numbers.
* At most four bindings per function share one bank with disjoint lifetimes.

## Phase 20: virtual instances and nested tuples (15C, 2026-12-18)

Scalar banks (phases 19 and 19b) now also hold instances of Python classes
and tuples nested inside a binding. In a versioned range loop, `p = Point(i,
i + 1)` followed by `p.x + p.y` neither calls the class nor allocates: the
fields are the construction's arguments, in registers. `seg = ((a, b), (c,
d))` keeps the four items in registers and `seg[0][1]` reads one of them.
Objects are built only where something can observe them, as before.

Micro-benchmarks (no-JIT clang release, 3M iterations; none of the
repository's benchmarks has these shapes):

| Loop body | Phase 19b | Phase 20 | Ratio |
| --- | ---: | ---: | ---: |
| `p = Point(i, i + 1); total += p.x + p.y` | 202.6 ms | 42.5 ms | 0.21 |
| the same, `if i & 1023 == 0: saved = p` | 236.4 ms | 81.3 ms | 0.34 |
| `v = Vec(i, 2); v.x = v.x * 2; v.y = v.y + v.x` | 294.3 ms | 54.8 ms | 0.19 |
| `node = Node(i)` (two constant fields, one bool tested) | 242.3 ms | 33.3 ms | 0.14 |
| `p = Point(i, i + 1); ...; out.append(total)` (a call) | 164.8 ms | 92.5 ms | 0.56 |
| `seg = ((i, i + 1), (i * 2, 3)); seg[0][1] + seg[1][0] - seg[1][1]` | 232.5 ms | 57.3 ms | 0.25 |
| `b = Body((i, i + 2), 3); (b.pos[0] + b.pos[1]) * b.mass` | 300.5 ms | 58.2 ms | 0.19 |
| `p = [(i, 1), i, 2]; p[1] = p[1] + p[2]; p[0][0] + p[1]` | 252.6 ms | 49.1 ms | 0.19 |

The repository's suite keeps identical register code (geomean 1.000 no-JIT
release, 1.001 no-JIT PGO, 1.000 JIT PGO; in the PGO build `negation_float`
+2.7% and `simple` +4% with identical code, profile layout). A first version
added a `LOAD_BOOL` form for the class guard: tiny as it was, it moved PGO
benchmarks by +4% to +7% (`numeric_redundancy`, `loop_3`, `descriptors`); the
guard now uses existing instructions only and `reg_run` is unchanged from
phase 19b. Lowering a module of 3000 small functions (none versioned) is
within 1-1.5% (noise about 1%).

### Virtual classes (`hir_class.h`, `src/interpreter/regclass.c`)

A class qualifies when constructing it runs nothing observable: a Python
class (shape-backed instances) whose `__new__` is `object.__new__` and whose
`__init__(self, a, b, ...)` (simple arguments) only stores its arguments or
int/float/bool/None constants into attributes of self, each argument into at
most one attribute, with no data descriptor for those names on the class or
its bases, no native attribute hooks and no metaclass. Such a construction can
be deferred, and redone later by calling the class with the fields' current
values.

The lowering is lazy (first call), so the globals exist: while lowering a
function the VM resolves the callee's name (`LOAD_GLOBAL` or `LOAD_NONLOCAL`,
in the function's closure, globals and builtins) and registers the class it
finds (`PyHirClass__speculate`, at most 255). Its fields are analyzed once,
from `__init__`'s source operations. A registered class has an id
(`py_TypeInfo::virtual_id`) and a builtin `__vclass_<id>__` that is the class
while it qualifies. Every change to the namespace of the class or a base
(`tinypy_type_namespace_changed`, now out of line and cold) rechecks it; one that
stops qualifying (a replaced `__init__`, a property added for a field) never
qualifies again: its builtin becomes None and every frame is forced
(`RegVM__force_all_frames`), so fast copies leave at their next resume guard.
The compiler reaches the registry through hooks the VM installs
(`PyHirClass__install`); the HIR on its own has no virtual classes.

### Guards (`hir_version.c`)

`version_ctors` finds `p = C(args)` in a loop body at a statement boundary
whose arguments run no code, where C qualifies now and the body reads a field
of p. The fast copy checks the class right before loading it: `LOAD_x C;
OP_GUARD_CTOR id` (popping the copy; failing, it jumps to the same point of
the generic copy), emitted as `LOAD_GLOBAL __vclass_<id>__; IS; JUMP_IF_FALSE`.
In a loop that runs no code at all and does not store to C (the common case)
one entry guard, between the tuple guards and the range guard, checks it once;
the constructions' guards are then covered. SCCP proves each covered guard (a
bit per entry guard, set on its fallthrough, cleared by any call or store to
that global, joined by intersection; line events need not clear it: only a
call can start tracing after the range guard), and a proven one emits
nothing, not even the load of C. The walk (`version_walk`) treats a guarded
construction as an allocation and its fields as derived values, so `total +=
p.x + p.y` gets its numeric guard and no resume guard is needed after it.

### SCCP and the planner

SCCP marks the CALL of a guarded construction an allocation (no call effect)
when nothing between the guard and the CALL may run code, and keeps an
instance record per local: the facts of the arguments. `p.f` is then a pure
projection with the argument's fact (or the constant's), `p.f = v` a heap
write that updates it. Instances are mutable, so their records and banks
follow the rules of lists, with one change for both: after a non-projection
use (an escape such as `saved = p`) a record or bank stays valid until
something may change the object (a call, or a heap write other than to a
fresh object or a global), instead of being dropped at once. That is what
lets `if c: saved = p` be followed by reads from registers.

An instance's bank is the CALL's window: class, nil slot, arguments. The
callee's load goes straight into bank register 0 (`PY_HIR_SCALAR_CLASS`), or
is skipped when nothing materializes the binding. A materialization calls the
class again (`LOAD_NIL; CALL bank` on the bank itself: calling a class never
lends its window). `RegVM__force_frame` builds the object directly
(`RegVM__class_build`, shape transitions in `__init__`'s order), since the
class may have changed by then. A constant field reads its value (an int16 or
a bool folds; others materialize); a store to one materializes first.

### Nested tuples

A tuple built for one component of a binding alone, in the same block (`((a,
b), c)`, `[(i, 1), i]`, `Body((x, y), m)`), is flattened: its items take bank
registers, its BUILD copies them there (`PY_HIR_SCALAR_INNER`), and
`seg[i][j]` or `b.pos[j]` reads one. Anything else using `seg[i]`
materializes the binding, inner tuples first. SCCP records follow the same
shape: a header with outer and flat widths, 4 bits per component for a
flattened tuple's width, then the flat facts; a projection of a flattened
component yields an exact tuple and the subscript right after it the item's
fact. `PyHirBanks::shape` and `RegFrameState::shape` describe the bank for
the emitter and `RegVM__force_frame` (which builds inner tuples in rooted VM
stack temporaries: objects may move while allocating).

### Smaller changes

* Bindings without a flag that never materialize keep only the components
  something reads (`p = (i, i + 1); total += p[0]` copies one register).
* The planner ignores the edges of branches SCCP folded (their blocks are not
  emitted), so a dead block no longer forces a materialization.
* SCCP publishes the clean blocks (`PyHirHoist::quiet`): there no line event
  can happen, so the late passes drop the `MOVE r <- r` the register
  allocator leaves and the `JUMP +1` that only anchored a line (phase 18's
  "Next").
* `is` results and bool constants count as derived values in the walk: a
  branch on them calls nothing.
* Fixed a phase 19b bug: SCCP's entry state left the third part of the local
  facts and records uninitialized (stack garbage). A release build crashed
  lowering a function with a versioned loop and a nested tuple after it
  (`tests/hir_scalar_banks.py`, `binding_after_loop`).

### Tests

`tests/hir_virtual_instances.py`: sums, field stores and swaps, conditional
escape and identity, the object after the loop, constant fields (read,
stored), new and deleted attributes, methods, the object passed to a call,
`locals()` and `exec` during the loop, exceptions in the arguments, nesting,
`__init__` replaced and a property added by a call inside the loop, the global
rebound to another class, classes that do not qualify, tracing started
midway, and a class defined after the function. Attribute order is checked
against an object the class built (TinyPy lists a shape's names from the last
one). `tests/hir_nested_banks.py`: tuples of tuples (negative indices,
escape, identity, after the loop), lists holding tuples (stores, a replaced
inner tuple), out-of-range items, a binding read while it is rebuilt,
`locals()`, `exec`, three-item inner tuples and instances with tuple
arguments. Both agree with CPython (except TinyPy's `exec` rebinding the
caller's locals). `tests_c/hir_range_version_trace_smoke.c` adds a native
function that reads and rebinds a virtual instance of its caller.

Removing the namespace hook, the instance construction in
`RegVM__force_frame` or its nested tuples each makes a test fail. All pass
under `TINYPY_GC_STRESS=1 TINYPY_GC_EVACUATE=all TINYPY_GC_YOUNG_COPY=all
TINYPY_GC_VERIFY=1`. 203/203 in the no-JIT and JIT release and PGO builds;
the debug build fails only `155_match_patterns.py` (also at HEAD). The HIR C
unit tests and 13 C integration tests pass (`reglower_smoke.c` builds legacy
code objects by hand that direct lowering no longer accepts; it failed before
too).

### Not covered

* `-x` (`NEG`) always calls `__neg__` through `tinypy_callmagic`, and no VM flag
  watches `int.__neg__`: an argument computed with it makes the construction
  an ordinary call.
* A loop with calls keeps a guard at each construction (four dispatches), and
  a binding that reaches it virtual needs a flag (one more).
* Inner lists, tuples nested two levels, instances inside tuples or other
  instances, `__init__` with defaults or keyword arguments, and instances
  carried over from before the loop are not virtual.
* Module-level code (`vec.py`) and methods that build and return instances
  (`__add__`) need inlining.

## Phase 21: loop optimizations, step 1 — LICM of every loop's literals (16, 2026-12-19)

Roadmap 16, exact optimizations only: no new speculation. Phase 6's LICM
hoisted one literal per function, and only one that appeared at least twice
in a single contiguous loop with an anchoring preheader. `float_arithmetic`
reloaded `0.5` and `2.0`, and `values[i & 255]` loaded `255`, on every
iteration.

`PyHirLicm__plan` (`hir_gvn.c`) now chooses up to `PY_HIR_HOIST_MAX` (4)
distinct literals. Candidates are int and float constants that are not small
immediates and that feed a binary operation on the same line, inside any
loop (a block within a backedge's header..latch interval). They are ranked by
uses weighted by loop depth. Each goes into its own pinned register
(`hoist_reg + k`, `PY_HIR_REUSE_HOIST` immediate k), loaded by the
function's prologue with no source location. A literal is invariant
everywhere, so the loop's shape does not matter: while loops (whose
preheader ends in a store, not an anchor), nested loops and several loops
are covered. The only condition is that no edge returns to the entry block,
so the prologue runs once. The pins sit below the allocator's base for the
whole function, which costs one frame register per literal outside the
loops too (`hir_licm_loop` 9 -> 10). Still interpreter-only
(`TINYPY_HIR_LICM`): the JIT keeps literals as immediates.

No-JIT clang release against the previous build: the 10 benchmarks whose
register code changed improved. `tuple_index` 0.81, `float_arithmetic`
0.86, `comprehension_build` 0.90, `dict_lookup` 0.90, `nested_loops` 0.92,
`negation_float` 0.93, `inline_branches` 0.94 and `inline_expressions` 0.95
(geomean of the 10: 0.92). The 30 with identical code moved within noise
(geomean 0.98). `tools/hir_gvn_verify.py` expects the new counts and frames.
It had been stale since range-loop versioning duplicated loops.

Not exact, so not done: `i // divisor` in `numeric_redundancy` cannot be
reused when `divisor` may be a float, because TinyPy lets `float.__floordiv__`
be replaced. Only int // int and int % int take the dispatch-free fast path.

## Phase 21b: value numbering across statements and algebraic identities (16, 2026-12-19)

Phase 6's GVN numbered literals and pure operators. It reused a value only
while it was still on the operand stack, and never equated two reads of a
local: in RegVM a `LOAD_FAST` is a frame alias, and a line event may rebind
it. In a *quiet* block (SCCP's `traced[b] == 0`: a fast copy after its range
guard, until a call, so no line event and no call can rebind a local),
`PyHirGvn__plan` now also follows what each fast local holds:

- A `STORE_FAST` the plan keeps records its value's number in the slot (a
  scalar bank's store, or one DSE dropped, writes nothing and forgets it).
  A `LOAD_FAST` takes the slot's number, so two reads with no store between
  them are one value. A call, a suspension or another frame write forgets
  every slot (generation counter, no clearing), and makes the rest of the
  block non-quiet.
- An operation whose number a local already holds becomes
  `PY_HIR_REUSE_LOCAL` (new rewrite kind): its result is that local's
  register, bound like a `LOAD_FAST` (the direct emitter snapshots the alias
  if the local is overwritten while it is live). `b = i * w + 3` after
  `a = i * w + 3` is `MOVE b, a`.
- Algebraic identities of operations SCCP proved dispatch-free:
  - int x with an int constant: `x + 0`, `0 + x`, `x - 0`, `x * 1`, `1 * x`,
    `x // 1`, `x | 0`, `x ^ 0`, `x & -1`, `x << 0`, `x >> 0`;
  - float x: `x * 1`, `x * 1.0`, `x / 1`, `x / 1.0`, `x - 0` and `x - 0.0`
    (`x + 0` changes `-0.0`, so it stays).

  These become `PY_HIR_REUSE_VALUE` of x. Bools, and ints with float
  constants, are excluded (the result's type differs).
- Inputs a rewrite leaves without a consumer are dropped (`DROP_VALUE`),
  recursively: literals, pure operations, and reads of a local the block
  already read or stored (so they cannot raise UnboundLocalError). Use
  counts are computed only when a rewrite first needs them.

Outside quiet blocks nothing changes. SCCP knows the types of locals only
in functions with versioned loops, and outside their fast copies only
within a line, so nothing would be gained there; JIT builds, which do not
version, have no quiet blocks.

SCCP now also treats `x / c` by a float `c` known truthy (a float literal
other than 0.0) as dispatch-free: `reg_binary` divides by any float but 0.0
without dispatch.

Not exact, so not done: `int // int` and `int % int` with an unknown
divisor. `reg_binary` sends a zero divisor to the generic path, where a
replaced `int.__floordiv__` would run (float dunders, and int ones on that
path, can be replaced in TinyPy).

Results (no-JIT clang release): no repository benchmark has these patterns
(their register code is unchanged). A loop with a repeated `i * c + d` and
identities runs 97.7 -> 84.5 ms (0.86). Lowering cost: on 3000 functions
with versioned loops, all optimized (the worst case), +1-2% after layout
noise. The same source with a padding function moved that workload by 8%
(a slow alignment of the lowering code), so single measurements of
lowering-heavy workloads need a padded control. The `tools/hir_frontend_bench.py`
workloads are unchanged.
Tests: `tests/hir_cse.py` (reuse in range loops; a local rebound, a holder
overwritten, and `exec` between two equal expressions; identities on ints
and floats with -0.0, inf, NaN and ints; bools; multi-line expressions; all
again under the line profiler).
