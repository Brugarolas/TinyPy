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

- `PK_ENABLE_HIR=0`: disable regional scalarization and frame compaction; the
  whole-body CFG is still used by the register emitter.
- `PK_HIR_COMPACT_FRAMES=0`: retain regional SSA/SROA, but use the previous
  canonical frame reservation. This isolates the frame-layout change.

For example, on macOS using the Homebrew LLVM toolchain:

```sh
bun run build/tinypy.build.ts --release --compiler clang \
  --toolchain-dir "$(brew --prefix llvm)/bin" --jit off --allocator mimalloc
```

To compare, copy the output executable to a separate file before rebuilding:

```sh
TINYPY_LIB_CFLAGS='-DPK_ENABLE_HIR=0' \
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
truth paths implemented in `pk_ceval_bool` (None, bool, int and float) are used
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

`PK_HIR_GLOBAL_SSA=0` disables the new SSA passes without disabling the earlier
regional SROA or frame compaction. `PK_ENABLE_HIR=0` still disables both stages.
For A/B tests, save the enabled executable before rebuilding:

```sh
TINYPY_LIB_CFLAGS='-DPK_HIR_GLOBAL_SSA=0' \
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
`PK_ENABLE_WATCHDOG=1` to avoid changing bindings visible at an intermediate
watchdog interruption. Stores to globals, closures, attributes, containers,
across source lines or across blocks are not removed. Local SSA and full memory
DSE require additional observability and materialization analysis.

## Cost and controls

`PK_HIR_OPTIMIZE=0` disables phase 4 only, retaining the phase-3 truth solver,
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
TINYPY_LIB_CFLAGS='-DPK_HIR_OPTIMIZE=0' \
  bun run build/tinypy.build.ts --release --compiler clang \
    --toolchain-dir "$(brew --prefix llvm)/bin" --jit off
sh tests_c/run_hir_tests.sh /path/to/disabled/tinypy --phase4-disabled
```

Save the enabled executable before rebuilding in the same build directory.
The real C trace probe can also be linked to the built TinyPy static library;
for Linux/system/no-JIT release:

```sh
cc -std=c11 -O2 -D_GNU_SOURCE -Iinclude tests_c/hir_trace_smoke.c \
  build-ts/release-gcc-x64/lib/libtinypy.a \
  build-ts/release-gcc-x64/lib/libxxhash.a -ldl -lm -pthread -o /tmp/hir-trace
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

Both `PK_HIR_LOCAL_SSA` and `PK_HIR_GLOBAL_EA` default to 1. Set either to 0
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
    build-ts/release-gcc-x64/lib/libtinypy.a \
    build-ts/release-gcc-x64/lib/libxxhash.a -ldl -lm -pthread -o /tmp/$test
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

`PK_HIR_GVN` defaults to 1; `PK_HIR_LICM` defaults to `!PK_ENABLE_JIT` to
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

`PK_HIR_REGALLOC` defaults to 1 (requires `PK_ENABLE_HIR` and no watchdog).
`PK_HIR_REUSE_CANONICAL` defaults to `!PK_ENABLE_JIT`: in interpreter-only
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

`PK_HIR_DIRECT_LOWER` defaults to 1 and requires `PK_ENABLE_HIR`,
`PK_HIR_GLOBAL_SSA` and `PK_HIR_OPTIMIZE`. The attempt is bounded to 512 source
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
# For a build compiled with -DPK_HIR_DIRECT_DIAGNOSTICS=1:
python3 tools/hir_direct_verify.py /path/to/tinypy --diagnostics
# For a phase 7 build or one compiled with -DPK_HIR_DIRECT_LOWER=0:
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

The direct attempt remains bounded by PK_HIR_DIRECT_MAX_OPS (default 512)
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

`PK_HIR_PARSER=0` selects the original emitter. With the opt-in
`PK_HIR_PARSER_EAGER=1`, eligible straight-line function bodies incrementally
create explicit SSA operand/result IDs as the parser emits source operations.
The independently verified graph is passed into register lowering, reusing
analysis and optimization passes. Branching bodies, special control, docstring
rewrites and unsupported/budget-exceeding seeds retain lazy lowering. No
partial seed survives compilation. Eager mode is not the default: retaining
RegCode for never-executed functions could increase memory and startup cost.
`PK_HIR_PARSER_DIAGNOSTICS=1` reports successfully consumed parser seeds.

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

With `PK_HIR_PARSER_EAGER=1`, the CFG builder consumes resolved parser source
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
`CodeObject.codes_ex` fields. `PK_HIR_PARSER=0` is no longer a supported switch;
`PK_ENABLE_HIR=0` disables optional HIR optimizations, not source HIR emission.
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
    build-ts/release-gcc-x64/lib/libtinypy.a \
    build-ts/release-gcc-x64/lib/libxxhash.a -lm -ldl -pthread \
    -o /tmp/tinypy-hir-storage
/tmp/tinypy-hir-storage tests/*.py tests/jit/*.py benchmarks/*.py
```

## Phase 11b: strict direct SSA lowering

`PK_HIR_REQUIRE_DIRECT=1` excludes the historical virtual-stack register
lowerer from the build. It requires `PK_ENABLE_HIR`, `PK_HIR_DIRECT_LOWER`,
`PK_HIR_GLOBAL_SSA` and `PK_HIR_OPTIMIZE`. If direct emission cannot represent
an input, lowering returns an explicit error instead of falling back. The
normal build retains compatibility lowering (`PK_HIR_REQUIRE_DIRECT=0`) for
inputs outside the currently verified domain. This is intentionally not an
unconditional removal of the compatibility path.

Structural SSA construction now accepts up to 32768 source operations,
131072 values and 524288 operand entries. Optional optimization retains its
smaller budgets (8192 operations, 32768 values and 65536 operand entries).
`PK_HIR_DIRECT_MAX_OPS` can lower the emitter budget; it cannot extend the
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

For validation, build with `-DPK_HIR_REQUIRE_DIRECT=1` and
`-DPK_HIR_DIRECT_DIAGNOSTICS=1`, then run:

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

The normal optimized build now defaults to `PK_HIR_REQUIRE_DIRECT=1`.
The virtual-stack RegVM emitter is excluded from that build. For diagnostic
comparisons or inputs outside the verified structural domain, explicitly set
`PK_HIR_REQUIRE_DIRECT=0`. Disabling the main HIR, direct emitter, global SSA
or HIR optimization also defaults to compatibility mode for existing A/B
configurations. Direct-only emission reports a controlled error when its
limits cannot be satisfied; this is a deliberate change in the default.

The structural operation budget defaults to 1048576 (configurable downward
with `PK_HIR_DIRECT_MAX_OPS`), with at most four times as many SSA values and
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
`PK_HIR_FRAME_DSE` (default 1) enables removal of dead, immediately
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

`PK_HIR_LOCAL_PROPAGATION` (default 1) enables a forward must-dataflow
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

`PK_HIR_ADVANCED_EA` (default 1) extends aggregate EA to exact tuples and
lists of one to eight elements with multiple SSA uses. All uses and edge
arguments are counted. The single-block, same-source-location analysis
accepts exact unpacking followed by local stores and at most one final
escaping store or return. Prior unpackings become scalar projections;
materialization at the final escaping use preserves the original type,
component order and identity. The old cross-block merge optimization
remains independently available through `PK_HIR_GLOBAL_EA`.

`PK_HIR_LOCAL_EA` defaults to `!PK_ENABLE_JIT && !PK_ENABLE_WATCHDOG`.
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
particular `PK_ENABLE_THREADS` and `PK_ENABLE_JIT`), without NDEBUG, using
the system allocator build. It checks trace-time replacement of an aggregate,
including a replacement with an incorrect unpack width, then counts heap
allocations in 1000 warmed calls per path with GC disabled. In the default
interpreter-only configuration the nonescaping cases must allocate zero
objects; the returning branch allocates one list per call.

## Phase 13B (after phase 15): special-control SCCP and SSA availability

The scalar SCCP/DCE pipeline can now optimize bodies with exceptional or
suspendable control. `PK_HIR_SPECIAL_SCCP` defaults to 1; setting it to 0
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

* `PK_HIR_VERIFY` (default: on without `NDEBUG`, off in release) gates the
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

* Three-address attribute forms (`PK_REG_THREE_ADDRESS`, default
  `!PK_ENABLE_JIT`). If C has its high bit set, the name index is B (< 256)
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
  represent unmaterialized locals before `PK_HIR_LOCAL_EA` can run with
  the JIT.
